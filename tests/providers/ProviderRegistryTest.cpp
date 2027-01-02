#include "provider/ProviderRegistry.h"
#include "ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestStageWatchdog.h"
#include "TestWait.h"
#include "cache/DatabaseManager.h"
#include "cache/DatabaseManagerTestAccess.h"
#include "common/AsyncTask.h"
#include "common/HomeNetwork.h"
#include "platform/CredentialStore.h"
#include "provider/Provider.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QDirIterator>
#include <QHostAddress>
#include <QLocale>
#include <QNetworkProxy>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtCore/qtestsupport_core.h>

#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
#include "platform/common/CredentialStoreFileBackend.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <thread>

using namespace Spool;

namespace {

SpoolTests::StageWatchdog *stages = nullptr;

// Names the stage in progress, so a wait that never ends fails with its name.
void stage(const char *name)
{
    if (stages)
        stages->enter(name);
}

using SpoolTests::require;

void waitUntil(const std::function<bool()>& condition, const char *message)
{
    require(SpoolTests::waitForEvent(condition), message);
}

const ProviderAccount *find(const ProviderRegistry& registry, const QString& label)
{
    for (const ProviderAccount& account : registry.accountList()) {
        if (account.label == label)
            return &account;
    }
    return nullptr;
}

template <typename T> QString failure(QCoro::Task<T> task)
{
    try {
        QCoro::waitFor(std::move(task));
    } catch (const std::exception& error) {
        return QString::fromLatin1(error.what());
    }
    return {};
}

// Signs in through the fixture's login context the way its QML would.
QString signIn(ProviderRegistry& registry, const QString& key, const QString& group, const QString& origin = {},
    std::optional<QVariantMap> configuration = std::nullopt)
{
    auto *login = qobject_cast<ProviderUiContext *>(registry.beginSetup(QStringLiteral("fixture.test")));
    require(login && login->role() == QStringLiteral("login")
            && login->component().toString().endsWith(QStringLiteral("ui/Login.qml")),
        "a provider with a login screen starts setup with a login context");
    if (!origin.isEmpty())
        QCoro::waitFor(registry.allowSetupOrigin(login->sourceId(), QUrl(origin)));
    QString added;
    const auto connection
        = QObject::connect(&registry, &ProviderRegistry::accountAdded, [&added](const QString& id) { added = id; });
    const QString label = key.front().toUpper() + key.mid(1);
    login->complete({ { QStringLiteral("account"), key }, { QStringLiteral("label"), label },
        { QStringLiteral("group"), group },
        { QStringLiteral("configuration"),
            configuration.value_or(
                QVariantMap { { QStringLiteral("label"), label }, { QStringLiteral("token"), key + "-secret" } }) } });
    waitUntil([&] { return !added.isEmpty(); }, "the authenticated account is committed");
    QObject::disconnect(connection);
    require(!added.isEmpty(), "completing the login adds the account");
    waitUntil([&] { return registry.sourceRunning(added); }, "a new account starts at once");
    return added;
}

void credentialRecordRestore()
{
    stage("credential records: sign-in, fault injection and restore");
    QTemporaryDir directory;
    require(directory.isValid(), "credential record temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString installs = directory.filePath(QStringLiteral("providers"));
    DatabaseManager database;
    require(
        database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "credential record database opens");
    QCoro::waitFor(database.schemaVersionAsync());
    require(ProviderPackage::install(ProviderFixture::package(), installs).has_value(),
        "credential record fixture installs");

    struct UnavailableRecord {
        QString key;
        QString replacement;
        QString id;
        QString original;
    };
    std::vector<UnavailableRecord> unavailable {
        { QStringLiteral("missing"), {}, {}, {} },
        { QStringLiteral("malformed"), QStringLiteral("{\"token\":"), {}, {} },
        { QStringLiteral("array"), QStringLiteral("[]"), {}, {} },
    };
    QString empty;
    QString healthy;
    {
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        empty = signIn(registry, QStringLiteral("empty"), QStringLiteral("empty"), {}, QVariantMap {});
        healthy = signIn(registry, QStringLiteral("healthy"), QStringLiteral("healthy"));
        for (auto& record : unavailable)
            record.id = signIn(registry, record.key, record.key);
    }
    require(CredentialStore::load(empty) == QStringLiteral(R"({"spool.credentialVersion":1})"),
        "a login with empty configuration persists a JSON object, not an absent credential");
    for (auto& record : unavailable) {
        record.original = CredentialStore::load(record.id);
        require(QJsonDocument::fromJson(record.original.toUtf8()).isObject(),
            "faulted accounts had real saved credentials");
        if (record.replacement.isEmpty())
            CredentialStore::remove(record.id);
        else
            require(CredentialStore::save(record.id, record.replacement), "invalid credential record stored");
        require(CredentialStore::load(record.id) == record.replacement, "credential fault reaches the actual store");
    }
    const auto verifyUnavailable = [&](const ProviderRegistry& registry) {
        for (const auto& record : unavailable) {
            bool retry = false;
            for (const QVariant& value : registry.accounts()) {
                const auto row = value.toMap();
                if (row.value(QStringLiteral("id")) == record.id)
                    retry = row.value(QStringLiteral("enabled")).toBool()
                        && !row.value(QStringLiteral("needsSignIn")).toBool()
                        && row.value(QStringLiteral("issues")).toList().value(0).toMap().value(QStringLiteral("action"))
                            == QStringLiteral("retry");
            }
            require(retry && !registry.sourceRunning(record.id),
                "missing, malformed and non-object credentials keep enabled accounts stopped and offer retry");
        }
    };
    const auto verifyStoredFaults = [&] {
        for (const auto& record : unavailable)
            require(CredentialStore::load(record.id) == record.replacement,
                "changing another account never creates or replaces an unavailable credential record");
    };
    {
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        waitUntil([&] { return registry.sourceRunning(empty) && registry.sourceRunning(healthy); },
            "valid empty configuration starts its enabled source after restore");
        const QVariantList libraries = QCoro::waitFor(registry.callSource(empty, QStringLiteral("libraries")))
                                           .value(QStringLiteral("items"))
                                           .toList();
        require(libraries.size() == 1 && libraries.front().toMap().value(QStringLiteral("id")) == QStringLiteral("lib")
                && libraries.front().toMap().value(QStringLiteral("title")) == QStringLiteral("Shelf")
                && libraries.front().toMap().value(QStringLiteral("collectionType")) == QStringLiteral("movies"),
            "the restored empty configuration serves the fixture's actual public library");
        for (const auto& account : registry.accountList())
            require(account.id != empty || account.configuration.isEmpty(),
                "the version stored with a credential is not part of its configuration");
        verifyUnavailable(registry);
        for (const auto& record : unavailable)
            require(failure(registry.callSource(record.id, QStringLiteral("libraries")))
                    == QStringLiteral("source_unavailable"),
                "unavailable credentials cannot reach the source's library operation");
        registry.updateConfiguration(healthy, { { QStringLiteral("token"), QStringLiteral("updated-secret") } });
    }
    // Registry destruction drains its credential worker before inspecting the files.
    require(QJsonDocument::fromJson(CredentialStore::load(healthy).toUtf8()).object().value(QStringLiteral("token"))
            == QStringLiteral("updated-secret"),
        "a healthy account change really persisted beside the unavailable accounts");
    verifyStoredFaults();
    {
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        waitUntil([&] { return registry.sourceRunning(empty) && registry.sourceRunning(healthy); },
            "healthy sources remain independently restorable");
        verifyUnavailable(registry);
        // The credential becomes readable again, but this registry still lacks it.
        require(CredentialStore::save(unavailable.front().id, unavailable.front().original),
            "an unavailable credential is recovered in the actual store");
        registry.retryAccount(unavailable.front().id);
        waitUntil([&] { return registry.sourceRunning(unavailable.front().id); },
            "retry reads a recovered credential without restarting Spool");
        registry.removeAccount(healthy);
        waitUntil([&] { return !find(registry, QStringLiteral("Healthy")); }, "another account is actually removed");
    }
    require(CredentialStore::load(healthy).isEmpty(), "removing an account deletes its own credential");
    require(CredentialStore::load(unavailable.front().id) == unavailable.front().original,
        "removing another account never writes an empty object over recovered credentials");
    for (size_t i = 1; i < unavailable.size(); ++i)
        require(CredentialStore::load(unavailable[i].id) == unavailable[i].replacement,
            "removing another account preserves invalid credential records for recovery");
    {
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        waitUntil([&] { return registry.sourceRunning(empty) && registry.sourceRunning(unavailable.front().id); },
            "the empty and recovered credentials both start on the next restore");
        require(QCoro::waitFor(registry.callSource(unavailable.front().id, QStringLiteral("configuration")))
                    .value(QStringLiteral("configuration"))
                    .toMap()
                    .value(QStringLiteral("token"))
                == QStringLiteral("missing-secret"),
            "the recovered source receives the original credential rather than an overwritten empty configuration");
    }
}

#if !defined(SPOOL_APPLE_MOBILE) && !defined(Q_OS_IOS) && !defined(Q_OS_TVOS)
QVariantMap row(const ProviderRegistry& registry, const QString& id);

void credentialSaveFailureSurfacesError()
{
    stage("credential save failure: surface error on account");
    QTemporaryDir directory;
    require(directory.isValid(), "credential save failure temporary directory");
    const QString blockedCredentials = directory.filePath(QStringLiteral("blocked-credentials"));
    {
        QFile blocker(blockedCredentials);
        require(blocker.open(QIODevice::WriteOnly), "credential store blocker file is created");
    }
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", blockedCredentials.toUtf8());
    require(!CredentialStore::save(QStringLiteral("probe"), QStringLiteral("{}")),
        "blocked credential store path causes save() to fail");

    const QString installs = directory.filePath(QStringLiteral("providers"));
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))),
        "credential save failure database opens");
    QCoro::waitFor(database.schemaVersionAsync());
    require(ProviderPackage::install(ProviderFixture::package(), installs).has_value(),
        "credential save failure fixture installs");

    ProviderRegistry registry(&database);
    registry.setInstallDirectory(installs);
    registry.loadModules();
    QCoro::waitFor(registry.restore());

    int accountsChangedCount = 0;
    QObject::connect(&registry, &ProviderRegistry::accountsChanged, &registry, [&] { ++accountsChangedCount; });
    const QString alice = signIn(registry, QStringLiteral("alice"), QStringLiteral("server-1"));
    const QString expectedError = QStringLiteral("Spool couldn’t save this sign-in to the system credential store.");
    waitUntil([&] { return row(registry, alice).value(QStringLiteral("errorText")).toString() == expectedError; },
        "a failing credential save surfaces an account error");
    require(registry.sourceRunning(alice) && accountsChangedCount > 0 && CredentialStore::load(alice).isEmpty(),
        "a failing credential save keeps the session running while reporting that the credential was not stored");

    require(QFile::remove(blockedCredentials), "removing the blocker makes the credential store writable");
    registry.updateConfiguration(alice, { { QStringLiteral("token"), QStringLiteral("alice-saved") } });
    waitUntil([&] { return row(registry, alice).value(QStringLiteral("errorText")).toString().isEmpty(); },
        "a subsequent successful credential save clears the credential save error");
    require(QJsonDocument::fromJson(CredentialStore::load(alice).toUtf8()).object().value(QStringLiteral("token"))
            == QStringLiteral("alice-saved"),
        "the recovered credential store persists the updated configuration");
}
#endif

void networkProfileCleanupDuringRestore()
{
    stage("network profile: seeding the saved account");
    QTemporaryDir directory;
    require(directory.isValid(), "network profile temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString installs = directory.filePath(QStringLiteral("providers"));
    require(
        ProviderPackage::install(ProviderFixture::package(), installs).has_value(), "network profile fixture installs");
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "network profile database opens");

    const QString accountsKey = QStringLiteral("providers/accounts/2");
    const QString accountId = QStringLiteral("ffeeddcc-aaaa-bbbb-cccc-0123456789ab");
    const QJsonArray accounts { QJsonObject {
        { "id", accountId }, { "module", "fixture.test" }, { "enabled", false } } };
    const QJsonObject profiles { { "old", QJsonObject { { "format", 5 } } },
        { "current", QJsonObject { { "format", 6 } } } };
    const QString saved = QString::fromUtf8(
        QJsonDocument(QJsonObject { { "format", 2 }, { "accounts", accounts }, { "networkProfiles", profiles } })
            .toJson(QJsonDocument::Compact));
    database.saveSetting(accountsKey, saved);
    require(QCoro::waitFor(database.loadSettingAsync(accountsKey)) == saved, "saved account and profiles are seeded");
    require(CredentialStore::save(accountId, QStringLiteral("{}")), "network profile fixture credential is seeded");

#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
    // Keep the real file-backed credential load suspended until the registry is about to quit.
    const QString credentialPath = CredentialStore::FileBackend::path(accountId);
    const QByteArray fifoPath = QFile::encodeName(credentialPath);
    require(QFile::remove(credentialPath) && ::mkfifo(fifoPath.constData(), 0600) == 0, "credential FIFO is created");
    stage("network profile: suspending restore at the credential read");
    auto interrupted = std::make_unique<ProviderRegistry>(&database);
    interrupted->setInstallDirectory(installs);
    interrupted->loadModules();
    auto restore = interrupted->restore();
    int writer = -1;
    // A credential worker opens the FIFO without waking this event loop: poll.
    require(QTest::qWaitFor(
                [&] {
                    if (writer == -1)
                        writer = ::open(fifoPath.constData(), O_WRONLY | O_NONBLOCK);
                    return writer != -1;
                },
                5000),
        "restore reaches the pending credential read");
    require(!interrupted->restored() && interrupted->accountList().empty(), "credential restore is suspended");
    ::close(writer);
    // Closing the probe ends the read with EOF only if the worker's open() is
    // the one the probe met. If the worker ends up blocked in open() again
    // with no writer (a restarted open on XNU, whose fifo_open does not count
    // writer generations as Linux does, or another opener that met the probe
    // first), destroying the registry waits on its credential pool forever.
    // Keep offering EOF until the registry, and with it the pool, is gone.
    stage("network profile: quitting during the suspended credential read");
    std::atomic<bool> quit = false;
    std::thread releaser([&] {
        while (!quit.load()) {
            const int eof = ::open(fifoPath.constData(), O_WRONLY | O_NONBLOCK);
            if (eof != -1)
                ::close(eof);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
    interrupted.reset();
    quit = true;
    releaser.join();
    stage("network profile: finishing the interrupted restore");
    QCoro::waitFor(std::move(restore));
    require(QCoro::waitFor(database.loadSettingAsync(accountsKey)) == saved,
        "quitting during credential restore must preserve the saved account envelope");
    require(QFile::remove(credentialPath) && CredentialStore::save(accountId, QStringLiteral("{}")),
        "credential becomes readable for the next startup");
#endif

    stage("network profile: completed restore and cleanup save");
    {
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        require(registry.accountList().size() == 1 && registry.accountList().front().id == accountId,
            "completed restore loads the saved account");
    }
    const auto cleaned
        = QJsonDocument::fromJson(QCoro::waitFor(database.loadSettingAsync(accountsKey)).toUtf8()).object();
    const auto cleanedAccounts = cleaned.value(QStringLiteral("accounts")).toArray();
    const auto cleanedProfiles = cleaned.value(QStringLiteral("networkProfiles")).toObject();
    require(cleanedAccounts.size() == 1 && cleanedAccounts.first().toObject().value(QStringLiteral("id")) == accountId,
        "the cleanup save preserves the restored account");
    require(
        cleanedProfiles.size() == 1 && cleanedProfiles.value(QStringLiteral("current")) == profiles.value("current"),
        "the cleanup save discards only the obsolete network profile");
}

QVariantMap row(const ProviderRegistry& registry, const QString& id)
{
    for (const QVariant& value : registry.accounts()) {
        if (value.toMap().value(QStringLiteral("id")) == id)
            return value.toMap();
    }
    return {};
}

// Users of one server are one profile set: one viewer runs at a time, and the
// set's startup choice survives a restart without waiting on anyone.
void profileStartupChoices()
{
    stage("startup choices");
    QTemporaryDir directory;
    require(directory.isValid(), "startup choice temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString installs = directory.filePath(QStringLiteral("providers"));
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "startup choice database opens");
    QCoro::waitFor(database.schemaVersionAsync());
    require(ProviderPackage::install(ProviderFixture::package(), installs).has_value(), "startup fixture installs");
    QString alice;
    QString bob;
    QString carol;
    {
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        alice = signIn(registry, QStringLiteral("alice"), QStringLiteral("server-1"));
        bob = signIn(registry, QStringLiteral("bob"), QStringLiteral("server-1"));
        carol = signIn(registry, QStringLiteral("carol"), QStringLiteral("server-2"));
        require(row(registry, bob).value(QStringLiteral("onboarding")).toBool()
                && row(registry, alice).value(QStringLiteral("profileSet"))
                    == row(registry, bob).value(QStringLiteral("profileSet"))
                && row(registry, carol).value(QStringLiteral("profileSet"))
                    != row(registry, bob).value(QStringLiteral("profileSet")),
            "a second viewer of one server joins that server's profile set and is asked about startup");
        require(registry.setStartupChoice(bob, QStringLiteral("ask"))
                && registry.setStartupChoice(bob, QStringLiteral("last"))
                && row(registry, bob).value(QStringLiteral("startupMode")).toString().isEmpty(),
            "last watched removes the startup override");
        require(!registry.setStartupChoice(alice, QStringLiteral("always")),
            "only the active, authorized viewer can be opened unasked");
        require(registry.setStartupChoice(bob, QStringLiteral("always"))
                && !row(registry, bob).value(QStringLiteral("onboarding")).toBool()
                && row(registry, alice).value(QStringLiteral("startupMode")) == QStringLiteral("always"),
            "the explicit startup choice belongs to the whole server");
        registry.useAccount(alice);
        waitUntil([&] { return registry.sourceRunning(alice) && !registry.sourceRunning(bob); },
            "switching viewers keeps one viewer per server");
        require(registry.setStartupChoice(carol, QStringLiteral("ask")), "another server can ask at startup");
        const QString frank = signIn(registry, QStringLiteral("frank"), QStringLiteral("server-4"), {},
            QVariantMap { { QStringLiteral("signOutDelay"), 60000 } });
        bool removedIdentityRevoked = false;
        QObject::connect(&registry, &ProviderRegistry::accountChanged, &registry, [&](const AccountTransition& change) {
            removedIdentityRevoked |= change.accountId == frank && change.data == AccountData::Forget;
        });
        registry.removeAccount(frank);
        require(row(registry, frank).value(QStringLiteral("removing")).toBool(),
            "an active profile immediately shows removal while sign-out is pending");
        require(!registry.setStartupChoice(frank, QStringLiteral("always")),
            "a removing profile cannot become the startup default");
        waitUntil([&] { return row(registry, frank).isEmpty(); }, "unresponsive sign-out settles local removal");
        require(removedIdentityRevoked, "removing a non-activation account revokes its saved queue identity too");
    }
    {
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        SourceHub hub(&registry);
        bool announced = false;
        QObject::connect(&hub, &SourceHub::sessionStarted, [&announced] { announced = true; });
        QStringList problems;
        QObject::connect(
            &registry, &ProviderRegistry::problem, [&problems](const QString& message) { problems.append(message); });
        QCoro::waitFor(registry.restore());
        waitUntil([&] { return registry.sourceRunning(bob) && announced; },
            "the pinned viewer opens instead of the last-used one, without Home waiting on the set that asks");
        require(!registry.sourceRunning(alice) && !registry.sourceRunning(carol) && registry.startupChoicePending()
                && row(registry, carol).value(QStringLiteral("connectionState")) == QStringLiteral("choose"),
            "a set that asks starts nobody until a viewer is chosen");
        registry.useAccount(carol);
        waitUntil([&] { return registry.sourceRunning(carol) && !registry.startupChoicePending(); },
            "choosing a viewer answers the startup question");

        const QString offline = registry.finishSetup({},
            { { QStringLiteral("module"), QStringLiteral("fixture.test") },
                { QStringLiteral("account"), QStringLiteral("dave") },
                { QStringLiteral("group"), QStringLiteral("server-3") },
                { QStringLiteral("label"), QStringLiteral("Dave") },
                { QStringLiteral("configuration"),
                    QVariantMap { { QStringLiteral("describeFailure"), QStringLiteral("network_error") } } } });
        waitUntil(
            [&] { return row(registry, offline).value(QStringLiteral("connectionState")) == QStringLiteral("failed"); },
            "an unreachable profile fails to open");
        require(row(registry, offline).value(QStringLiteral("errorText"))
                    == QStringLiteral("Spool could not reach the server. Check your connection and try again.")
                && problems.isEmpty(),
            "an explicit switch reports one actionable error on the profile, not a second toast");
        registry.removeAccount(offline);
        waitUntil([&] { return row(registry, offline).isEmpty(); }, "a profile that never opened can be removed");

        const QVariantMap erin { { QStringLiteral("module"), QStringLiteral("fixture.test") },
            { QStringLiteral("account"), QStringLiteral("erin") },
            { QStringLiteral("group"), QStringLiteral("server-1") },
            { QStringLiteral("label"), QStringLiteral("Erin") },
            { QStringLiteral("configuration"), QVariantMap { { QStringLiteral("describeDelay"), 60000 } } } };
        QString announcedSetup;
        QObject::connect(
            &registry, &ProviderRegistry::accountSetupStarted, [&](const QString& id) { announcedSetup = id; });
        const QString slow = registry.finishSetup({}, erin);
        std::optional<bool> finished;
        QObject::connect(&registry, &ProviderRegistry::accountSelectionFinished, [&](const QString& id, bool selected) {
            if (id == slow)
                finished = selected;
        });
        waitUntil(
            [&] { return row(registry, slow).value(QStringLiteral("pending")).toBool(); }, "the switch is pending");
        require(announcedSetup == slow && !registry.sourceRunning(slow),
            "setup opens its actionable profile before delayed activation can publish it");
        registry.cancelActivation(slow);
        waitUntil([&] { return finished.has_value(); }, "cancelling settles the pending switch");
        require(
            !*finished && registry.sourceRunning(bob) && !row(registry, slow).value(QStringLiteral("pending")).toBool(),
            "a cancelled switch keeps the current viewer of that server");
        require(registry.finishSetup({}, erin) == slow, "retrying keeps the same profile");
        waitUntil([&] { return row(registry, slow).value(QStringLiteral("pending")).toBool(); }, "a retry is pending");
        registry.removeAccount(slow);
        waitUntil([&] { return row(registry, slow).isEmpty() && registry.sourceRunning(bob); },
            "a pending profile can be removed");
    }
    {
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        require(registry.startupChoicePending() && registry.accountList().size() == 3,
            "the choice to ask persists, and removed profiles stay removed");
        registry.useAccount(alice);
        waitUntil([&] { return registry.sourceRunning(alice); }, "someone else than the pinned viewer was last");
        registry.useAccount(carol);
        waitUntil([&] { return registry.sourceRunning(carol); }, "and someone was chosen where Spool asks");
    }
    require(QDir(installs).removeRecursively(), "the source goes missing");
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(installs);
    registry.loadModules();
    SourceHub hub(&registry);
    QCoro::waitFor(registry.restore());
    require(registry.accountList().empty() && !registry.startupChoicePending(), "its accounts wait without a question");
    QCoro::waitFor(registry.install(ProviderFixture::package()));
    waitUntil([&] { return registry.sourceRunning(bob); }, "installing it again opens the pinned viewer");
    require(!registry.sourceRunning(alice) && !registry.sourceRunning(carol) && registry.startupChoicePending()
            && row(registry, carol).value(QStringLiteral("connectionState")) == QStringLiteral("choose"),
        "and asks who is watching where the viewer wants to be asked");
}

// webOS learns the set's own name after startup, and again on a rename.
void deviceNameForLaterRuntimes()
{
    stage("device name for runtimes started later");
    QTemporaryDir directory;
    require(directory.isValid(), "device name temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString installs = directory.filePath(QStringLiteral("providers"));
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "device name database opens");
    QCoro::waitFor(database.schemaVersionAsync());
    require(ProviderPackage::install(ProviderFixture::package(), installs).has_value(), "device name fixture installs");

    ProviderRegistry registry(&database);
    registry.setInstallDirectory(installs);
    registry.setRuntimeEnvironment({ { QStringLiteral("id"), QStringLiteral("device-1") },
                                       { QStringLiteral("name"), QStringLiteral("LG webOS TV") },
                                       { QStringLiteral("app"), QStringLiteral("Spool") } },
        {});
    registry.setDeviceName(QStringLiteral("Living Room"));
    require(registry.deviceId() == QStringLiteral("device-1"), "renaming the device keeps its identifier");
    registry.loadModules();
    QCoro::waitFor(registry.restore());
    const QString alice = signIn(registry, QStringLiteral("alice"), QStringLiteral("server-1"));
    const QVariantMap device = QCoro::waitFor(registry.callSource(alice, QStringLiteral("deviceIdentity")));
    require(device.value(QStringLiteral("name")) == QStringLiteral("Living Room")
            && device.value(QStringLiteral("id")) == QStringLiteral("device-1"),
        "a runtime started after the rename registers under the new name and the same identifier");
}

QStringList issueCodes(const ProviderRegistry& registry, const QString& id)
{
    QStringList codes;
    for (const QVariant& issue : row(registry, id).value(QStringLiteral("issues")).toList())
        codes.append(issue.toMap().value(QStringLiteral("code")).toString());
    return codes;
}

QVariantMap issueOf(const ProviderRegistry& registry, const QString& id, const QString& code)
{
    for (const QVariant& issue : row(registry, id).value(QStringLiteral("issues")).toList()) {
        if (issue.toMap().value(QStringLiteral("code")) == code)
            return issue.toMap();
    }
    return {};
}

QVariantMap issue(const QString& code, const QString& severity, const QString& summary, QVariantMap extra = {})
{
    extra.insert(QStringLiteral("code"), code);
    extra.insert(QStringLiteral("severity"), severity);
    extra.insert(QStringLiteral("summary"), summary);
    return extra;
}

// Accounts report their health with the `status` event, and the registry adds
// what it saw itself: catalogue reads that keep failing. Both reach the
// Accounts page through Providers.accounts[].issues.
void accountHealth()
{
    stage("account health");
    QTemporaryDir directory;
    require(directory.isValid(), "account health temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "account health database opens");
    QCoro::waitFor(database.schemaVersionAsync());
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(directory.filePath(QStringLiteral("providers")));
    registry.loadModules();
    QCoro::waitFor(registry.restore());
    auto package = ProviderFixture::package(QStringLiteral("fixture.test"), QStringLiteral("3.0.0"));
    package.files["logic/provider.mjs"] = R"JS(
export function createSource(config, sourceHost) {
    let failure = config.failure || '';
    return {
        describe() {
            if (config.earlyStatus)
                sourceHost.emit('status', config.earlyStatus);
            return sourceHost.delay(config.describeDelay || 0).then(function() { return {}; });
        },
        emitStatus(args) { sourceHost.emit('status', args.payload); return {}; },
        fail(args) { failure = args.code; return {}; },
        libraries() {
            if (failure) throw new Error(failure);
            return {items: [{id: 'lib', title: 'Shelf', collectionType: 'movies'}]};
        },
        latest() {
            if (failure) throw new Error(failure);
            return {items: [], exhausted: true};
        },
        signOut() { return {}; }
    };
}
)JS";
    QCoro::waitFor(registry.install(std::move(package)));
    int changes = 0;
    QObject::connect(&registry, &ProviderRegistry::accountsChanged, [&changes] { ++changes; });
    int started = 0;
    QObject::connect(&registry, &ProviderRegistry::sourceStarted, [&started] { ++started; });

    stage("account health: status sent while starting");
    const QVariantMap early { { QStringLiteral("issues"),
        QVariantList { issue(QStringLiteral("early_note"), QStringLiteral("info"), QStringLiteral("Started.")) } } };
    const QString alice = signIn(registry, QStringLiteral("alice"), QStringLiteral("server-1"), {},
        QVariantMap { { QStringLiteral("label"), QStringLiteral("Alice") }, { QStringLiteral("earlyStatus"), early },
            { QStringLiteral("describeDelay"), 50 } });
    waitUntil([&] { return issueCodes(registry, alice) == QStringList { QStringLiteral("early_note") }; },
        "a status sent before the account is published is kept");
    require(row(registry, alice).value(QStringLiteral("kind")) == QStringLiteral("account"),
        "an account without a server address is account-type");

    stage("account health: reports are decoded");
    // ProviderIssueTest owns the bounds; this checks the event goes through them.
    const QVariantList reported {
        issue(QStringLiteral("Bad-Code"), QStringLiteral("warning"), QStringLiteral("Bad code.")),
        issue(QStringLiteral("addons_blocked"), QStringLiteral("warning"), QStringLiteral("2 add-ons can't be used."),
            { { QStringLiteral("details"), QVariantList { QStringLiteral("Example Add-on") } },
                { QStringLiteral("action"), QStringLiteral("settings") },
                { QStringLiteral("actionLabel"), QStringLiteral("Review add-ons") } }),
    };
    QCoro::waitFor(registry.callSource(alice, QStringLiteral("emitStatus"),
        { { QStringLiteral("payload"), QVariantMap { { "issues", reported } } } }));
    waitUntil([&] { return issueCodes(registry, alice) == QStringList { QStringLiteral("addons_blocked") }; },
        "an invalid issue is dropped and a valid one is kept");
    const QVariantMap blocked = issueOf(registry, alice, QStringLiteral("addons_blocked"));
    require(blocked.value(QStringLiteral("details")).toStringList() == QStringList { QStringLiteral("Example Add-on") }
            && blocked.value(QStringLiteral("actionLabel")) == QStringLiteral("Review add-ons"),
        "a reported issue reaches the account row whole");

    stage("account health: unchanged reports are quiet");
    const QVariantMap one { { QStringLiteral("issues"),
        QVariantList { issue(QStringLiteral("only_one"), QStringLiteral("warning"), QStringLiteral("Degraded.")) } } };
    const QVariantMap two { { QStringLiteral("issues"),
        QVariantList { issue(QStringLiteral("only_two"), QStringLiteral("warning"), QStringLiteral("Degraded.")) } } };
    QCoro::waitFor(registry.callSource(alice, QStringLiteral("emitStatus"), { { QStringLiteral("payload"), one } }));
    waitUntil([&] { return issueCodes(registry, alice) == QStringList { QStringLiteral("only_one") }; },
        "a new report replaces the last");
    const int before = changes;
    QCoro::waitFor(registry.callSource(alice, QStringLiteral("emitStatus"), { { QStringLiteral("payload"), one } }));
    QCoro::waitFor(registry.callSource(alice, QStringLiteral("emitStatus"),
        { { QStringLiteral("payload"), QVariantMap { { QStringLiteral("issues"), QStringLiteral("none") } } } }));
    QCoro::waitFor(registry.callSource(alice, QStringLiteral("emitStatus"), { { QStringLiteral("payload"), two } }));
    waitUntil([&] { return issueCodes(registry, alice) == QStringList { QStringLiteral("only_two") }; },
        "the report after an unchanged one arrives");
    require(changes == before + 1, "an unchanged or malformed report changes nothing and emits nothing");
    QCoro::waitFor(registry.callSource(alice, QStringLiteral("emitStatus"),
        { { QStringLiteral("payload"), QVariantMap { { QStringLiteral("issues"), QVariantList {} } } } }));
    waitUntil([&] { return issueCodes(registry, alice).isEmpty(); }, "an empty list clears the report");

    stage("account health: cleared on stop");
    QCoro::waitFor(registry.callSource(alice, QStringLiteral("emitStatus"), { { QStringLiteral("payload"), one } }));
    waitUntil([&] { return issueCodes(registry, alice) == QStringList { QStringLiteral("only_one") }; },
        "a report before the restart");
    int restarted = started;
    registry.restartAccount(alice);
    waitUntil([&] { return started > restarted && registry.sourceRunning(alice); }, "the account restarts");
    require(issueCodes(registry, alice) == QStringList { QStringLiteral("early_note") },
        "the stopped generation's report goes, while the new one's own report stays");

    stage("account health: catalogue failures");
    const QString bob = signIn(registry, QStringLiteral("bob"), QStringLiteral("server-2"));
    QCoro::waitFor(registry.callSource(
        bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("item_not_found") } }));
    require(!failure(registry.callSource(bob, QStringLiteral("libraries"))).isEmpty(), "libraries fail");
    require(issueCodes(registry, bob) == QStringList { QStringLiteral("libraries_failing") },
        "a failing catalogue read raises an issue");
    QCoro::waitFor(registry.callSource(
        bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("request_timeout") } }));
    require(!failure(registry.callSourceMediaPage(bob, QStringLiteral("latest"), {}, 10)).isEmpty(), "latest fails");
    QVariantMap failing = issueOf(registry, bob, QStringLiteral("libraries_failing"));
    require(failing.value(QStringLiteral("severity")) == QStringLiteral("warning")
            && failing.value(QStringLiteral("summary")) == QStringLiteral("Some of this library isn’t loading.")
            && failing.value(QStringLiteral("details")).toStringList()
                == QStringList { QStringLiteral("Libraries: the server couldn’t find it."),
                    QStringLiteral("Recently added: the server took too long.") }
            && failing.value(QStringLiteral("action")) == QStringLiteral("retry"),
        "each failing operation is named in plain words");
    QCoro::waitFor(registry.callSource(bob, QStringLiteral("fail"), { { QStringLiteral("code"), QString() } }));
    QCoro::waitFor(registry.callSource(bob, QStringLiteral("libraries")));
    require(issueOf(registry, bob, QStringLiteral("libraries_failing")).value(QStringLiteral("details")).toStringList()
            == QStringList { QStringLiteral("Recently added: the server took too long.") },
        "an operation's next success forgets its failure");
    QCoro::waitFor(registry.callSourceMediaPage(bob, QStringLiteral("latest"), {}, 10));
    require(issueCodes(registry, bob).isEmpty(), "the issue goes once every operation succeeds");

    // latest and browse run once per library: one library's success must not
    // hide another's failure, nor flip the issue on and off.
    const QVariantMap libraryA { { QStringLiteral("parentId"), QStringLiteral("library-a") } };
    const QVariantMap libraryB { { QStringLiteral("parentId"), QStringLiteral("library-b") } };
    QCoro::waitFor(registry.callSource(
        bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("request_timeout") } }));
    require(!failure(registry.callSourceMediaPage(bob, QStringLiteral("latest"), libraryA, 10)).isEmpty(),
        "library A's latest fails");
    QCoro::waitFor(registry.callSource(bob, QStringLiteral("fail"), { { QStringLiteral("code"), QString() } }));
    int quiet = changes;
    QCoro::waitFor(registry.callSourceMediaPage(bob, QStringLiteral("latest"), libraryB, 10));
    require(issueCodes(registry, bob) == QStringList { QStringLiteral("libraries_failing") } && changes == quiet,
        "library B's success keeps library A's failure and emits nothing");
    QCoro::waitFor(registry.callSourceMediaPage(bob, QStringLiteral("latest"), libraryA, 10));
    require(issueCodes(registry, bob).isEmpty(), "library A's own success clears it");

    // The memory is bounded: the least recently failing library is forgotten.
    QCoro::waitFor(registry.callSource(
        bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("item_not_found") } }));
    for (int i = 0; i < 17; ++i) {
        const QVariantMap library { { QStringLiteral("parentId"), QStringLiteral("library-%1").arg(i) } };
        require(!failure(registry.callSourceMediaPage(bob, QStringLiteral("latest"), library, 10)).isEmpty(),
            "a library's latest fails");
    }
    QCoro::waitFor(registry.callSource(bob, QStringLiteral("fail"), { { QStringLiteral("code"), QString() } }));
    quiet = changes;
    QCoro::waitFor(registry.callSourceMediaPage(
        bob, QStringLiteral("latest"), { { QStringLiteral("parentId"), QStringLiteral("library-0") } }, 10));
    require(changes == quiet, "the oldest of 17 failures was already forgotten");
    for (int i = 1; i < 16; ++i)
        QCoro::waitFor(registry.callSourceMediaPage(bob, QStringLiteral("latest"),
            { { QStringLiteral("parentId"), QStringLiteral("library-%1").arg(i) } }, 10));
    require(issueCodes(registry, bob) == QStringList { QStringLiteral("libraries_failing") },
        "the newest failure is still remembered");
    QCoro::waitFor(registry.callSourceMediaPage(
        bob, QStringLiteral("latest"), { { QStringLiteral("parentId"), QStringLiteral("library-16") } }, 10));
    require(issueCodes(registry, bob).isEmpty(), "and goes on its own success");

    // Spool's own queue limit says nothing about the account.
    QCoro::waitFor(registry.callSource(
        bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("operation_limit") } }));
    require(!failure(registry.callSource(bob, QStringLiteral("libraries"))).isEmpty(), "libraries are turned away");
    require(issueCodes(registry, bob).isEmpty(), "Spool's own queue limit is not the account's health");
    QCoro::waitFor(registry.callSource(
        bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("rate_window_limit") } }));
    require(!failure(registry.callSource(bob, QStringLiteral("libraries"))).isEmpty(), "libraries hit a limit");
    require(issueOf(registry, bob, QStringLiteral("libraries_failing")).value(QStringLiteral("details")).toStringList()
            == QStringList { QStringLiteral("Libraries: the provider reported an error.") },
        "a limit Spool does not know is not called unreadable");
    QCoro::waitFor(registry.callSource(bob, QStringLiteral("fail"), { { QStringLiteral("code"), QString() } }));
    QCoro::waitFor(registry.callSource(bob, QStringLiteral("libraries")));

    QCoro::waitFor(
        registry.callSource(bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("forbidden") } }));
    require(!failure(registry.callSource(bob, QStringLiteral("libraries"))).isEmpty(), "libraries forbidden");
    require(issueOf(registry, bob, QStringLiteral("libraries_failing")).value(QStringLiteral("details")).toStringList()
            == QStringList { QStringLiteral("Libraries: this profile isn’t allowed to see it.") },
        "forbidden uses the shared permission classification in library health");
    QCoro::waitFor(registry.callSource(
        bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("too_many_requests") } }));
    require(!failure(registry.callSource(bob, QStringLiteral("libraries"))).isEmpty(), "libraries rate limited");
    require(issueOf(registry, bob, QStringLiteral("libraries_failing")).value(QStringLiteral("details")).toStringList()
            == QStringList { QStringLiteral("Libraries: the server asked Spool to slow down.") },
        "too_many_requests uses the shared rate-limited classification in library health");
    QCoro::waitFor(registry.callSource(bob, QStringLiteral("fail"), { { QStringLiteral("code"), QString() } }));
    QCoro::waitFor(registry.callSource(bob, QStringLiteral("libraries")));

    QCoro::waitFor(registry.callSource(
        bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("unavailable") } }));
    require(!failure(registry.callSource(bob, QStringLiteral("libraries"))).isEmpty(), "libraries unavailable");
    require(issueCodes(registry, bob) == QStringList { QStringLiteral("connection_failed") },
        "unavailable raises the connection failure issue");
    QCoro::waitFor(registry.callSource(bob, QStringLiteral("fail"), { { QStringLiteral("code"), QString() } }));
    QCoro::waitFor(registry.callSource(bob, QStringLiteral("libraries")));

    QCoro::waitFor(registry.callSource(
        bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("network_error") } }));
    require(!failure(registry.callSource(bob, QStringLiteral("libraries"))).isEmpty(), "libraries cannot connect");
    require(issueCodes(registry, bob) == QStringList { QStringLiteral("connection_failed") }
            && issueOf(registry, bob, QStringLiteral("connection_failed")).value(QStringLiteral("action"))
                == QStringLiteral("retry"),
        "a connection failure is its own issue and not also a library one");

    stage("account health: retry");
    QCoro::waitFor(registry.callSource(
        bob, QStringLiteral("fail"), { { QStringLiteral("code"), QStringLiteral("invalid_result") } }));
    require(!failure(registry.callSourceMediaPage(bob, QStringLiteral("latest"), {}, 10)).isEmpty(), "latest fails");
    require(issueCodes(registry, bob).contains(QStringLiteral("libraries_failing")), "a library issue to retry");
    restarted = started;
    registry.retryAccount(bob);
    require(!issueCodes(registry, bob).contains(QStringLiteral("libraries_failing")),
        "trying again forgets the remembered failures at once");
    waitUntil([&] { return started > restarted && registry.sourceRunning(bob); }, "trying again restarts the account");
    require(issueCodes(registry, bob).isEmpty(), "the restarted account starts healthy");
}

} // namespace

#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
// A session that cannot save durable state (here a read-only file) refuses
// to add or remove an account and says why, so the account list on disk and
// the credential store never part: a removal made in the credential store
// alone would bring the account back next launch without its credential.
void unsavedSessionRefusesAccountChanges()
{
    stage("unsaved session: account changes are refused");
    if (geteuid() == 0)
        return; // File modes do not bind root.
    QTemporaryDir directory;
    require(directory.isValid(), "unsaved session temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString installs = directory.filePath(QStringLiteral("providers"));
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    require(
        ProviderPackage::install(ProviderFixture::package(), installs).has_value(), "unsaved session fixture installs");
    QString kept;
    {
        DatabaseManager database;
        require(database.initialize(cachePath), "unsaved session seed database opens");
        QCoro::waitFor(database.schemaVersionAsync());
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        kept = signIn(registry, QStringLiteral("kept"), QStringLiteral("kept"));
    }
    const QString credential = CredentialStore::load(kept);
    require(!credential.isEmpty(), "the signed-in account has a saved credential");

    QFile::setPermissions(statePath, QFileDevice::ReadOwner);
    {
        DatabaseManager database;
        require(database.initialize(cachePath), "a read-only state opens");
        QCoro::waitFor(database.schemaVersionAsync());
        require(!database.unsavedReason().isEmpty(), "a read-only state saves nothing this session");
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        waitUntil([&] { return registry.sourceRunning(kept); }, "the saved account still signs in read-only");
        QStringList problems;
        QObject::connect(&registry, &ProviderRegistry::problem,
            [&problems](const QString& message, bool) { problems.append(message); });

        registry.removeAccount(kept);
        require(problems.size() == 1 && problems.front().startsWith(QStringLiteral("Account not removed. "))
                && problems.front().endsWith(database.unsavedReason()),
            "removing an account the session cannot save is refused with the reason");
        require(find(registry, QStringLiteral("Kept")), "a refused removal keeps the account");

        auto *login = qobject_cast<ProviderUiContext *>(registry.beginSetup(QStringLiteral("fixture.test")));
        require(login, "setup still starts read-only");
        login->complete({ { QStringLiteral("account"), QStringLiteral("added") },
            { QStringLiteral("label"), QStringLiteral("Added") }, { QStringLiteral("group"), QStringLiteral("added") },
            { QStringLiteral("configuration"),
                QVariantMap { { QStringLiteral("token"), QStringLiteral("added-secret") } } } });
        require(problems.size() == 2 && problems.back().startsWith(QStringLiteral("Account not added. ")),
            "adding an account the session cannot save is refused with the reason");
        require(!find(registry, QStringLiteral("Added")) && registry.accountList().size() == 1,
            "a refused sign-in adds nothing");
    }
    require(CredentialStore::load(kept) == credential, "a refused removal leaves the credential where it was");
    QFile::setPermissions(statePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    {
        DatabaseManager database;
        require(database.initialize(cachePath), "the writable state reopens");
        QCoro::waitFor(database.schemaVersionAsync());
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        waitUntil([&] { return registry.sourceRunning(kept); },
            "next launch the account and its credential are both still there");
        require(registry.accountList().size() == 1, "and nothing refused was added");
        registry.removeAccount(kept);
        waitUntil([&] { return !find(registry, QStringLiteral("Kept")); }, "a writable session removes the account");
    }
    require(CredentialStore::load(kept).isEmpty(), "a writable removal deletes the credential");
}
#endif

#if !defined(SPOOL_APPLE_MOBILE) && !defined(Q_OS_IOS) && !defined(Q_OS_TVOS)
// Durable state stops taking writes mid-session (the volume filled, or was
// remounted read-only): the account removal that could not be saved must
// not delete the credential, so the next launch finds the account and its
// credential together. The session then refuses account changes and says why.
void failedAccountSaveKeepsTheCredential()
{
    stage("account save fails mid-session: credentials follow the account list");
    QTemporaryDir directory;
    require(directory.isValid(), "failed save temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString installs = directory.filePath(QStringLiteral("providers"));
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    require(ProviderPackage::install(ProviderFixture::package(), installs).has_value(), "failed save fixture installs");
    const auto open = [&](DatabaseManager& database, ProviderRegistry& registry) {
        require(database.initialize(cachePath), "failed save database opens");
        QCoro::waitFor(database.schemaVersionAsync());
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
    };
    QString kept;
    QString credential;
    {
        DatabaseManager database;
        ProviderRegistry registry(&database);
        open(database, registry);
        kept = signIn(registry, QStringLiteral("kept"), QStringLiteral("kept"));
        waitUntil([&] { return !CredentialStore::load(kept).isEmpty(); }, "the saved account's credential is stored");
        credential = CredentialStore::load(kept);
        QStringList notices;
        QObject::connect(
            &database, &DatabaseManager::recoveryNotice, [&notices](const QString& notice) { notices.append(notice); });
        QStringList problems;
        QObject::connect(&registry, &ProviderRegistry::problem,
            [&problems](const QString& message, bool) { problems.append(message); });

        SpoolTests::refuseDurableWrites(database, statePath);
        registry.removeAccount(kept);
        require(row(registry, kept).value("removing").toBool(), "the removal runs in the session");
        waitUntil([&] { return registry.sourceRunning(kept) && !row(registry, kept).value("removing").toBool(); },
            "a failed save brings the active profile back");
        waitUntil([&] { return !database.unsavedReason().isEmpty(); }, "the refused save stops the session saving");
        waitUntil([&] { return notices.contains(database.unsavedReason()); }, "and tells the user why");

        auto *login = qobject_cast<ProviderUiContext *>(registry.beginSetup(QStringLiteral("fixture.test")));
        require(login, "setup still starts once saving stopped");
        login->complete({ { QStringLiteral("account"), QStringLiteral("added") },
            { QStringLiteral("label"), QStringLiteral("Added") }, { QStringLiteral("group"), QStringLiteral("added") },
            { QStringLiteral("configuration"),
                QVariantMap { { QStringLiteral("token"), QStringLiteral("added-secret") } } } });
        require(!problems.isEmpty() && problems.back().startsWith(QStringLiteral("Account not added. ")),
            "a sign-in after saving stopped is refused with the reason");
    }
    require(CredentialStore::load(kept) == credential, "a removal that was not saved must keep the credential");
    {
        DatabaseManager database;
        ProviderRegistry registry(&database);
        open(database, registry);
        waitUntil([&] { return registry.sourceRunning(kept); },
            "next launch the account and its credential are both still there");
        require(registry.accountList().size() == 1, "and nothing refused was added");
        registry.removeAccount(kept);
        waitUntil([&] { return !find(registry, QStringLiteral("Kept")); }, "a saving session removes the account");
    }
    require(CredentialStore::load(kept).isEmpty(), "a saved removal deletes the credential");
}
#endif

// Of the servers a sign-in was allowed, the account keeps what it needs.
void signInKeepsWhatItNeeds()
{
    stage("sign-in: the servers an account keeps");
    QTemporaryDir directory;
    require(directory.isValid(), "sign-in servers temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath("credentials").toUtf8());
    const QUrl declared("https://declared.test"), wrong("https://wrong.test"), addon("https://addon.test"),
        media("http://media.test");
    require(ProviderPackage::install(ProviderFixture::withManifest(ProviderFixture::package(),
                                         { { "origins", QJsonArray { declared.toString() } } }),
                directory.filePath("providers"))
                .has_value(),
        "the sign-in's source installs");
    DatabaseManager database;
    require(database.initialize(directory.filePath("cache.sqlite")), "sign-in servers database");
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(directory.filePath("providers"));
    registry.loadModules();
    QCoro::waitFor(registry.restore());
    const auto signIn = [&](const QString& key, const QUrl& server) {
        auto *login = qobject_cast<ProviderUiContext *>(registry.beginSetup("fixture.test"));
        require(login, "the sign-in opens");
        QCoro::waitFor(registry.allowSetupOrigin(login->sourceId(), wrong));
        QCoro::waitFor(registry.allowSetupOrigin(login->sourceId(), server));
        QCoro::waitFor(registry.allowSetupOrigin(login->sourceId(), addon));
        auto asked = registry.allowSetupOrigin(login->sourceId(), media);
        waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "plain HTTP asks the viewer");
        registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), true);
        QCoro::waitFor(std::move(asked));
        QString added;
        const auto connection
            = QObject::connect(&registry, &ProviderRegistry::accountAdded, [&added](const QString& id) { added = id; });
        login->complete({ { "account", key }, { "label", key },
            { "configuration",
                QVariantMap { { "server", server.toString() + "/base" },
                    { "addons",
                        QVariantList { QVariantMap { { "url", addon.toString() + "/key/manifest.json" } } } } } } });
        waitUntil([&] { return !added.isEmpty() && registry.sourceRunning(added); }, "the account starts");
        QObject::disconnect(connection);
        return added;
    };
    for (const auto& server : { QUrl("https://chosen.test"), declared }) {
        const QString id = signIn("viewer-" + server.host(), server);
        require(registry.accountOriginAllowed(id, server), "the chosen server stays");
        require(!registry.accountOriginAllowed(id, wrong), "one tried before it does not");
        require(registry.accountOriginAllowed(id, addon), "what the account names as well stays");
        require(registry.accountOriginAllowed(id, media), "and so does what the viewer allowed by itself");
    }
}

// describe().detail lets a provider correct the line under a saved account's
// name that sign-in stored, without the viewer signing in again. A sign-in or
// reconnect keeps the line its own result gave.
void savedAccountDetailFollowsDescribe()
{
    stage("account detail: sign-in, reconnect and describe()");
    QTemporaryDir directory;
    require(directory.isValid(), "account detail temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString installs = directory.filePath(QStringLiteral("providers"));
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    require(
        ProviderPackage::install(ProviderFixture::package(), installs).has_value(), "account detail fixture installs");
    const auto open = [&](DatabaseManager& database, ProviderRegistry& registry) {
        require(database.initialize(cachePath), "account detail database opens");
        QCoro::waitFor(database.schemaVersionAsync());
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
    };
    const auto detailOf = [](const ProviderRegistry& registry, const QString& id) {
        for (const ProviderAccount& account : registry.accountList()) {
            if (account.id == id)
                return account.detail;
        }
        return QStringLiteral("<missing>");
    };
    const auto complete
        = [](ProviderUiContext *login, const QString& key, const QString& detail, const QVariantMap& configuration) {
              require(login, "the login context opens");
              login->complete({ { QStringLiteral("account"), key }, { QStringLiteral("label"), key },
                  { QStringLiteral("group"), key }, { QStringLiteral("detail"), detail },
                  { QStringLiteral("configuration"), configuration } });
          };
    const QString email = QStringLiteral("alex@example.com");
    const QString longLine = QString(300, QLatin1Char('x'));
    // Joiners stay: Persian and Indic words and joined emoji need them.
    const QString multiLine = QStringLiteral("  alex@e\u200Dxample.com\n2 add\u200C-ons\t(2\u202E skipped)\a\r\n");
    const QString oneLine = QStringLiteral("alex@e\u200Dxample.com 2 add\u200C-ons (2 skipped)");
    QString alex;
    QString lengthy;
    QString wrapped;
    {
        DatabaseManager database;
        ProviderRegistry registry(&database);
        open(database, registry);
        const auto signIn = [&](const QString& key, const QString& detail, const QVariantMap& configuration) {
            QString added;
            const auto connection = QObject::connect(
                &registry, &ProviderRegistry::accountAdded, [&added](const QString& id) { added = id; });
            auto *login = qobject_cast<ProviderUiContext *>(registry.beginSetup(QStringLiteral("fixture.test")));
            if (key == "alex") {
                QCoro::waitFor(registry.allowSetupOrigin(login->sourceId(), QUrl("http://127.0.0.1:9")));
                QCoro::waitFor(registry.allowSetupOrigin(login->sourceId(), QUrl("https://extra.test")));
            }
            if (key == "lengthy") {
                for (const auto *url :
                    { "https://wrong.test", "http://127.0.0.1:9", "https://remote.test", "https://relay.test" })
                    QCoro::waitFor(registry.allowSetupOrigin(login->sourceId(), QUrl(url)));
            }
            complete(login, key, detail, configuration);
            waitUntil(
                [&] { return !added.isEmpty() && registry.sourceRunning(added); }, "the signed-in account starts");
            QObject::disconnect(connection);
            return added;
        };
        alex = signIn(QStringLiteral("alex"), QStringLiteral("alex@example.com · 2 add-ons (2 skipped)"),
            { { QStringLiteral("token"), QStringLiteral("alex-secret") },
                { QStringLiteral("describeDetail"), email } });
        require(detailOf(registry, alex) == QStringLiteral("alex@example.com · 2 add-ons (2 skipped)"),
            "a sign-in keeps the line its own result gave, whatever its account describes");
        const auto connections = [](QStringList addresses) {
            QVariantList result;
            for (const auto& uri : addresses)
                result.append(QVariantMap { { "uri", uri } });
            return result;
        };
        lengthy = signIn(QStringLiteral("lengthy"), longLine,
            { { "token", "l" }, { "server", "https://remote.test" },
                { "connections",
                    connections({ "http://127.0.0.1:9", "https://remote.test:443", "https://relay.test",
                        "https://unapproved.test" }) } });
        require(registry.accountOriginAllowed(lengthy, QUrl("http://127.0.0.1:9"))
                && registry.accountOriginAllowed(lengthy, QUrl("https://remote.test"))
                && registry.accountOriginAllowed(lengthy, QUrl("https://relay.test"))
                && !registry.accountOriginAllowed(lengthy, QUrl("https://unapproved.test"))
                && !registry.accountOriginAllowed(lengthy, QUrl("https://wrong.test")),
            "a server keeps its approved home, remote and relay addresses only");
        wrapped = signIn(QStringLiteral("wrapped"), multiLine, { { QStringLiteral("token"), QStringLiteral("w") } });
        require(detailOf(registry, lengthy) == QString(256, QLatin1Char('x')), "a sign-in's line is bounded");
        require(detailOf(registry, wrapped) == oneLine,
            "a sign-in's line is one line, without control or bidi characters, keeping joiners");

        bool reconnected = false;
        const auto connection = QObject::connect(&registry, &ProviderRegistry::accountSelectionFinished,
            [&](const QString& id, bool selected) { reconnected = id == alex && selected; });
        auto *again = qobject_cast<ProviderUiContext *>(
            registry.beginSetup(QStringLiteral("fixture.test"), alex, QStringLiteral("reconnect")));
        const QUrl replacement("https://new.test");
        QCoro::waitFor(registry.allowSetupOrigin(again->sourceId(), QUrl("https://wrong.test")));
        QCoro::waitFor(registry.allowSetupOrigin(again->sourceId(), replacement));
        complete(again, QStringLiteral("alex"), QStringLiteral("Reconnected line"),
            { { QStringLiteral("server"), replacement.toString() + "/base" },
                { QStringLiteral("token"), QStringLiteral("alex-renewed") },
                { QStringLiteral("describeDetail"), email } });
        waitUntil([&] { return reconnected; }, "the reconnected account starts again");
        QObject::disconnect(connection);
        require(registry.accountOriginAllowed(alex, replacement)
                && registry.accountOriginAllowed(alex, QUrl("https://extra.test"))
                && !registry.accountOriginAllowed(alex, QUrl("https://wrong.test"))
                && !registry.accountOriginAllowed(alex, QUrl("http://127.0.0.1:9")),
            "a reconnect discards the previous address and unsuccessful attempts");
        auto *changed = qobject_cast<ProviderUiContext *>(registry.beginSetup("fixture.test", lengthy, "reconnect"));
        QCoro::waitFor(registry.allowSetupOrigin(changed->sourceId(), replacement));
        complete(changed, "lengthy", longLine,
            { { "token", "renewed" }, { "server", replacement.toString() },
                { "connections", connections({ replacement.toString(), "https://relay.test" }) } });
        waitUntil([&] { return registry.accountOriginAllowed(lengthy, replacement); }, "the changed server starts");
        require(registry.accountOriginAllowed(lengthy, QUrl("https://relay.test"))
                && !registry.accountOriginAllowed(lengthy, QUrl("https://remote.test"))
                && !registry.accountOriginAllowed(lengthy, QUrl("http://127.0.0.1:9")),
            "reconnecting drops stale alternatives and keeps the chosen server's remaining relay");
        require(detailOf(registry, alex) == QStringLiteral("Reconnected line"),
            "a reconnect keeps the line its own result gave, whatever its account describes");
    }
    {
        DatabaseManager database;
        ProviderRegistry registry(&database);
        int changes = 0;
        QObject::connect(&registry, &ProviderRegistry::accountsChanged, &registry, [&] { ++changes; });
        int started = 0;
        QObject::connect(&registry, &ProviderRegistry::sourceStarted, &registry, [&] { ++started; });
        open(database, registry);
        waitUntil(
            [&] {
                return registry.sourceRunning(alex) && registry.sourceRunning(lengthy)
                    && registry.sourceRunning(wrapped);
            },
            "the saved accounts start");
        require(detailOf(registry, alex) == email, "a saved account shows the line its provider describes now");
        require(detailOf(registry, lengthy) == QString(256, QLatin1Char('x')) && detailOf(registry, wrapped) == oneLine,
            "an account whose provider describes no line keeps the stored one");

        // Each restart reports how many account-list notices it sent.
        const auto restart = [&](const QVariant& detail) {
            const int before = started;
            changes = 0;
            registry.restartAccount(alex, { { QStringLiteral("describeDetail"), detail } });
            waitUntil([&] { return started > before && registry.sourceRunning(alex); }, "the account restarts");
            return changes;
        };
        restart(longLine);
        require(detailOf(registry, alex) == detailOf(registry, lengthy),
            "an over-long described line is bounded exactly as at sign-in");
        restart(multiLine);
        require(detailOf(registry, alex) == detailOf(registry, wrapped),
            "a multi-line described line is cleaned exactly as at sign-in");
        restart(email);
        require(detailOf(registry, alex) == email, "a restarted account takes its provider's new line");
        const int unchanged = restart(email);
        const int unnamed = restart(42);
        require(detailOf(registry, alex) == email, "a line that is not a string leaves the stored one");
        require(unchanged == unnamed, "an unchanged line sends no notice beyond the start's own");
    }
    {
        DatabaseManager database;
        ProviderRegistry registry(&database);
        open(database, registry);
        waitUntil([&] { return registry.sourceRunning(alex); }, "the saved account starts once more");
        require(detailOf(registry, alex) == email,
            "the described line was saved: it stays when the provider no longer names one");
    }
}

// Optional capabilities: what an install, an unreviewed update and a host
// update grant, and what waits for the viewer. The provider sees only what is
// granted.
void optionalCapabilityApproval()
{
    stage("optional capabilities: installs, updates, host updates and the viewer's answer");
    QTemporaryDir directory;
    require(directory.isValid(), "optional capability temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString installs = directory.filePath(QStringLiteral("providers"));
    const QString id = QStringLiteral("fixture.test");
    const QString approvals = QStringLiteral("providers/approvals/1");
    DatabaseManager database;
    require(
        database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "optional capability database opens");
    const auto package = [&](const char *version, const QJsonArray& required, const QJsonArray& optional) {
        auto contents = ProviderFixture::withManifest(ProviderFixture::package(id, QLatin1String(version)),
            { { "capabilities", required }, { "optionalCapabilities", optional } });
        contents.files["logic/provider.mjs"] = R"JS(
export function createSource(config, sourceHost) {
    const all = function(value) { return {capabilities: {search: true, liveTv: value, lanProbe: value}}; };
    return {
        describe() { return all(true); },
        state() { return {capabilities: sourceHost.capabilities}; },
        withdraw() { sourceHost.emit('capabilitiesChanged', all(false)); return {}; },
        signOut() { return {}; }
    };
}
)JS";
        return contents;
    };
    const auto open = [&](ProviderRegistry& registry) {
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
    };
    const auto seen = [](ProviderRegistry& registry, const QString& account) {
        return QCoro::waitFor(registry.callSource(account, "state")).value("capabilities").toMap().keys();
    };
    using Names = QStringList;
    QString alice;
    {
        ProviderRegistry registry(&database);
        open(registry);
        QCoro::waitFor(registry.install(
            package("1.0.0", { "search" }, { "liveTv", "fromANewerHost" }), {}, {}, 0, ProviderApproval::Viewer));
        alice = signIn(registry, QStringLiteral("alice"), QStringLiteral("server"));
        require(seen(registry, alice) == Names { "liveTv", "search" } && registry.hasCapability(alice, "liveTv"),
            "a provider the viewer installed gets the optional capabilities this host has, and only those");
        QCoro::waitFor(registry.callSource(alice, "withdraw"));
        waitUntil([&] { return !registry.hasCapability(alice, "liveTv"); }, "an optional capability is withdrawn");
        for (const QVariant& value : registry.modules()) {
            const QVariantMap row = value.toMap();
            if (row.value("id") == id)
                require(row.value("unknownCapabilities").toStringList() == Names { "fromANewerHost" }
                        && row.value("awaitingCapabilities").toStringList().isEmpty(),
                    "what this version of Spool does not have is listed, and asks for nothing");
        }

        // Nobody reviewed this update: it keeps what it had and gains nothing.
        const auto next = package("1.1.0", {}, { "search", "liveTv", "lanProbe" });
        require(registry.addedCapabilities(next.manifest) == Names { "lanProbe" },
            "an update adds the optional capabilities the installed release was not granted");
        QCoro::waitFor(registry.install(next));
        waitUntil([&] { return registry.sourceRunning(alice); }, "the updated account runs");
        require(seen(registry, alice) == Names { "liveTv", "search" }
                && registry.capabilitiesAwaitingApproval(id) == Names { "lanProbe" },
            "an unreviewed update waits for the viewer with its new capability, not with ones it already had");
        registry.declineCapabilities(id, { "lanProbe" });
        require(registry.capabilitiesAwaitingApproval(id).isEmpty() && seen(registry, alice).size() == 2,
            "a declined capability stays absent and is not asked for again");
        require(registry.addedCapabilities(package("1.2.0", {}, { "search", "lanProbe" }).manifest).isEmpty()
                && registry.addedCapabilities(package("1.2.0", { "lanProbe" }, {}).manifest) == Names { "lanProbe" },
            "a declined capability holds up no later update, until one requires it");
    }
    QCoro::waitFor(database.schemaVersionAsync());
    const QString recorded = QCoro::waitFor(database.loadSettingAsync(approvals));

    database.saveSetting(approvals, QStringLiteral("{invalid"));
    {
        ProviderRegistry registry(&database);
        int notices = 0;
        QObject::connect(&registry, &ProviderRegistry::problem, [&] { ++notices; });
        open(registry);
        waitUntil([&] { return registry.sourceRunning(alice); }, "the account runs with damaged approvals");
        require(!registry.grantedCapabilities(id).contains("lanProbe"),
            "losing the saved decision cannot turn on a declined feature");
        registry.declineCapabilities(id, { "lanProbe" });
        require(notices == 1 && QCoro::waitFor(database.loadSettingAsync(approvals)) == "{invalid",
            "unreadable approvals are reported once and left intact");
    }
    database.saveSetting(approvals, recorded);

    // A host update: the host that installed the package recorded the names it
    // knew, and liveTv was not among them.
    const QString older = QStringLiteral(R"({"fixture.test":{"approved":["search"],"declined":[]}})");
    database.saveSetting(approvals, older);
    {
        ProviderRegistry registry(&database);
        open(registry);
        waitUntil([&] { return registry.sourceRunning(alice); }, "the account runs after a host update");
        require(seen(registry, alice) == Names { "search" } && !registry.hasCapability(alice, "liveTv")
                && registry.capabilitiesAwaitingApproval(id) == Names { "liveTv", "lanProbe" },
            "a community package does not gain what the new host recognises");
        registry.approveCapabilities(id, { "liveTv", "groupPlayback" });
        waitUntil([&] { return registry.hasCapability(alice, "liveTv"); }, "approving restarts the account with it");
        require(seen(registry, alice) == Names { "liveTv", "search" }
                && registry.capabilitiesAwaitingApproval(id) == Names { "lanProbe" },
            "only the names the viewer was shown, and the package asks for, are approved");
    }
    {
        ProviderRegistry registry(&database);
        open(registry);
        require(registry.grantedCapabilities(id) == Names { "search", "liveTv" }, "an approval survives a restart");
    }
    // A read that fails says nothing about what was approved, so an install
    // in that session writes nothing over it.
    const QString approved = QCoro::waitFor(database.loadSettingAsync(approvals));
    const auto alter = [&](const QString& sql) {
        {
            auto other = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("alter"));
            other.setDatabaseName(directory.filePath(QStringLiteral("state.sqlite")));
            require(other.open(), "the approvals database opens a second time");
            QSqlQuery query(other);
            require(query.exec(sql), "the approvals database is altered");
            other.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("alter"));
    };
    alter(QStringLiteral("ALTER TABLE kv RENAME TO kv_away"));
    {
        ProviderRegistry registry(&database);
        open(registry);
        alter(QStringLiteral("ALTER TABLE kv_away RENAME TO kv"));
        QCoro::waitFor(registry.install(
            package("1.2.0", {}, { "search", "liveTv", "lanProbe" }), {}, {}, 0, ProviderApproval::Viewer));
    }
    QCoro::waitFor(database.schemaVersionAsync());
    require(QCoro::waitFor(database.loadSettingAsync(approvals)) == approved,
        "approvals that could not be read are not overwritten");
    database.saveSetting(approvals, older);
    database.saveSetting(QString(ProviderOriginsKey), QStringLiteral(R"({"fixture.test":{"channel":"official"}})"));
    {
        ProviderRegistry registry(&database);
        open(registry);
        waitUntil([&] { return registry.sourceRunning(alice); }, "the official account runs after a host update");
        require(seen(registry, alice) == Names { "lanProbe", "liveTv", "search" }
                && registry.capabilitiesAwaitingApproval(id).isEmpty(),
            "an official package gets what the new host recognises without asking");
    }
    database.saveSetting(QString(ProviderOriginsKey), QStringLiteral(R"({"fixture.test":{"channel":"community"}})"));
    database.saveSetting(approvals, QString());
    {
        ProviderRegistry registry(&database);
        open(registry);
        require(
            registry.grantedCapabilities(id).contains("liveTv") && registry.capabilitiesAwaitingApproval(id).isEmpty(),
            "an install without a record is approved for what hosts knew before there were records");
        QCoro::waitFor(registry.uninstall(id));
    }
    require(!recorded.isEmpty() && !QCoro::waitFor(database.loadSettingAsync(approvals)).contains(id),
        "removing a provider removes what was approved for it");
}

// SourceHub scopes every item ID with the first eight digits of its account's.
void newAccountsNeverShareAScope()
{
    stage("account IDs: a scope already in use is drawn again");
    QTemporaryDir directory;
    require(directory.isValid(), "account ID temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString installs = directory.filePath(QStringLiteral("providers"));
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "account ID database opens");
    require(ProviderPackage::install(ProviderFixture::package(), installs).has_value(), "account ID fixture installs");
    // An account whose source did not load comes back with its ID when the
    // source is installed again.
    const QString waiting = QStringLiteral("fe000000-0000-4000-8000-000000000000");
    database.saveSetting(QString(ProviderAccountsKey),
        QString::fromUtf8(QJsonDocument(
            QJsonObject { { "format", 2 },
                { "accounts", QJsonArray { QJsonObject { { "id", waiting }, { "module", "fixture.absent" } } } } })
                .toJson()));
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(installs);
    registry.loadModules();
    QCoro::waitFor(registry.restore());
    require(registry.keptAccountIds().contains(waiting), "the account without its source waits");
    const QString held = signIn(registry, QStringLiteral("alice"), QStringLiteral("server"));
    const auto inScope
        = [](const QString& scope) { return QUuid(scope + QStringLiteral("-0000-4000-8000-000000000001")); };
    QString free = QStringLiteral("00000000");
    for (char digit = '1'; free == ProviderRegistry::accountScope(held); ++digit)
        free.fill(QLatin1Char(digit));
    QList<QUuid> draws { inScope(ProviderRegistry::accountScope(held)), inScope(waiting.left(8)), inScope(free) };
    require(registry.newAccountId([&] { return draws.takeFirst(); }) == inScope(free).toString(QUuid::WithoutBraces)
            && draws.isEmpty(),
        "a new account never takes the scope of an existing or a waiting one");
}

SPOOL_TEST_MAIN("provider-registry")
{
    QCoreApplication app(argc, argv);
    SpoolTests::StageWatchdog watchdog("provider-registry");
    stages = &watchdog;
    stage("staging admission");
    {
        QPromise<int> staging;
        staging.start();
        auto ready = staging.future();
        staging.addResult(42);
        staging.finish();
        bool approved = true;
        int observed = 0;
        int published = 0;
        const auto publish = [&]() -> QCoro::Task<void> {
            observed = co_await Async::deferred(ready);
            if (approved)
                published = observed;
        };
        auto install = publish();
        approved = false;
        require(observed == 0, "already-finished staging returns to its caller before delivering the result");
        QCoro::waitFor(std::move(install));
        require(observed == 42 && published == 0, "already-finished staging yields before checking admission");
    }
    credentialRecordRestore();
#if !defined(SPOOL_APPLE_MOBILE) && !defined(Q_OS_IOS) && !defined(Q_OS_TVOS)
    // AppleCredentialStore uses Keychain directly on iOS/tvOS and ignores SPOOL_CREDENTIAL_STORE_DIR.
    credentialSaveFailureSurfacesError();
    failedAccountSaveKeepsTheCredential();
#endif
#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
    unsavedSessionRefusesAccountChanges();
#endif
    networkProfileCleanupDuringRestore();
    profileStartupChoices();
    deviceNameForLaterRuntimes();
    savedAccountDetailFollowsDescribe();
    signInKeepsWhatItNeeds();
    accountHealth();
    optionalCapabilityApproval();
    newAccountsNeverShareAScope();
    stage("legacy migration, sign-in and source calls");
    QTemporaryDir directory;
    require(directory.isValid(), "temporary directory");
    const QString credentials = directory.filePath(QStringLiteral("credentials"));
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", credentials.toUtf8());
    const QString installs = directory.filePath(QStringLiteral("providers"));
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "database opens");
    QCoro::waitFor(database.schemaVersionAsync());

    // Two users of one server, as the native Jellyfin client stored them.
    require(CredentialStore::save(QStringLiteral("legacy-a"), QStringLiteral("token-a"))
            && CredentialStore::save(QStringLiteral("legacy-b"), QStringLiteral("token-b")),
        "legacy tokens stored");
    {
        QSqlDatabase seed = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("legacy"));
        seed.setDatabaseName(directory.filePath(QStringLiteral("state.sqlite")));
        require(seed.open(), "durable state opens");
        QSqlQuery query(seed);
        require(query.exec(QStringLiteral("INSERT INTO profiles VALUES "
                                          "('legacy-a', 'server', 'Home', 'https://jf.invalid:8920/jf', 'ua', 'Ann', "
                                          "'', 5, 1, 0), ('legacy-b', 'server', 'Home', 'https://jf.invalid:8920/jf', "
                                          "'ub', 'Ben', '', 9, 1, 0)")),
            "legacy profiles seeded");
    }
    QSqlDatabase::removeDatabase(QStringLiteral("legacy"));

    require(ProviderPackage::install(ProviderFixture::package(), installs).has_value(), "fixture installs");
    QString alice;
    QString carol;
    {
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        const ProviderModule *jellyfin = registry.module(QStringLiteral("spool.jellyfin"));
        require(jellyfin && jellyfin->bundled && jellyfin->root.scheme() == QStringLiteral("qrc"),
            "the pinned Jellyfin package is bundled as a resource");
        const ProviderModule *fixture = registry.module(QStringLiteral("fixture.test"));
        require(fixture && !fixture->bundled && fixture->root.isLocalFile(), "installed packages are found on disk");

        QStringList problems;
        QObject::connect(
            &registry, &ProviderRegistry::problem, [&problems](const QString& message) { problems.append(message); });
        QHash<QString, QPointer<Provider>> providers;
        QObject::connect(&registry, &ProviderRegistry::sourceStarted,
            [&providers](Provider *provider) { providers.insert(provider->id(), provider); });

        QCoro::waitFor(registry.restore());
        require(registry.restored(), "restore completes");

        // One-time carry-over of the native client's sign-ins: one account per
        // user, the most recently used on each server in use.
        const ProviderAccount *ann = find(registry, QStringLiteral("Ann"));
        const ProviderAccount *ben = find(registry, QStringLiteral("Ben"));
        require(registry.accountList().size() == 2 && ann && ben, "legacy sign-ins become Jellyfin accounts");
        require(ben->module == QStringLiteral("spool.jellyfin") && ben->group == QStringLiteral("server")
                && ben->detail == QStringLiteral("Home"),
            "a migrated account keeps its server as its group");
        require(ben->enabled && !ann->enabled, "only the last user of a server is in use");
        require(ben->configuration.value(QStringLiteral("token")).toString() == QStringLiteral("token-b"),
            "the token moves into the account's configuration");
        require(ben->origins == QList<QUrl> { QUrl(QStringLiteral("https://jf.invalid:8920")) },
            "the server's origin, and nothing else, is allowed");
        for (const QString& id : { ann->id, ben->id }) {
            registry.setAccountEnabled(id, false);
            registry.removeAccount(id);
        }
        waitUntil([&] { return registry.accountList().empty(); }, "migrated accounts can be removed");

        bool denied = false;
        auto *probe = qobject_cast<ProviderUiContext *>(registry.beginSetup(QStringLiteral("fixture.test")));
        try {
            QCoro::waitFor(registry.allowSetupOrigin(probe->sourceId(), QUrl(QStringLiteral("file:///etc/passwd"))));
        } catch (const std::exception&) {
            denied = true;
        }
        require(denied, "setup may only reach HTTP(S) origins");
        HomeNetwork::setLookup([](const QString& name, QObject *, auto found) {
            QHostInfo info;
            if (name == "mixed.lan")
                info.setAddresses({ QHostAddress("192.168.1.1"), QHostAddress("203.0.113.5") });
            else if (name != "unknown.lan")
                info.setAddresses({ QHostAddress(name == "private.home" ? "192.168.1.1" : "203.0.113.5") });
            found(info);
        });
        for (const auto *name :
            { "public.test", "movies.home", "films", "unknown.lan", "movies.local", "mixed.lan", "private.home" }) {
            const QUrl url("http://" + QString::fromLatin1(name));
            std::optional<bool> allowed;
            registry.allowSetupOrigin(probe->sourceId(), url)
                .then([&] { allowed = true; }, [&](const std::exception&) { allowed = false; });
            waitUntil([&] { return allowed.has_value() || !registry.networkConsent().isEmpty(); }, "setup checks HTTP");
            if (url.host() == "private.home") {
                require(allowed == true, "a home address confirmed by DNS needs no prompt");
                continue;
            }
            require(!allowed && registry.networkConsent().value("origin") == url.toString(),
                "a package cannot grant public or unresolved HTTP before the host asks");
            registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), false);
            waitUntil([&] { return allowed.has_value(); }, "denial settles setup");
            require(!*allowed, "denial refuses the grant");
        }
        HomeNetwork::setLookup({});
        probe->close();

        alice = signIn(registry, QStringLiteral("alice"), QStringLiteral("server-1"),
            QStringLiteral("http://127.0.0.1:9/some/path"));
        require(find(registry, QStringLiteral("Alice"))->origins
                == QList<QUrl> { QUrl(QStringLiteral("http://127.0.0.1:9")) },
            "the account keeps the origin the viewer allowed during setup");
        require(QCoro::waitFor(registry.callSource(alice, QStringLiteral("configuration")))
                    .value(QStringLiteral("configuration"))
                    .toMap()
                    .value(QStringLiteral("token"))
                == QStringLiteral("alice-secret"),
            "the account runs with the configuration its login completed with");

        // Accounts on one server are alternatives; different servers show together.
        const QString bob = signIn(registry, QStringLiteral("bob"), QStringLiteral("server-1"));
        require(!find(registry, QStringLiteral("Alice"))->enabled && !registry.sourceRunning(alice),
            "using another user of a server sets the first aside");
        carol = signIn(registry, QStringLiteral("carol"), QStringLiteral("server-2"));
        require(registry.sourceRunning(bob) && registry.sourceRunning(carol), "different servers run side by side");
        require(signIn(registry, QStringLiteral("alice"), QStringLiteral("server-1")) == alice,
            "signing in again updates the existing account");
        require(registry.accountList().size() == 3 && !registry.sourceRunning(bob), "and makes it the one in use");

        require(failure(registry.callSource(carol, QStringLiteral("throws"))) == QStringLiteral("provider_error"),
            "provider error text never reaches the app");
        const int warningsBeforeFailure = problems.size();
        require(failure(registry.callSource(carol, QStringLiteral("unreachable"))) == QStringLiteral("network_error"),
            "a running provider delivers a connection failure");
        require(row(registry, carol).value(QStringLiteral("connectionState")) == QStringLiteral("failed")
                && row(registry, carol).value(QStringLiteral("running")).toBool()
                && !row(registry, carol).value(QStringLiteral("errorText")).toString().isEmpty()
                && problems.size() == warningsBeforeFailure + 1,
            "a live runtime is not reported as a healthy account after a failed connection");
        require(
            problems.last() == QStringLiteral("Spool could not reach the server. Check your connection and try again."),
            "provider toast boundaries must preserve the classified connection failure without raw account details");
        QCoro::waitFor(registry.callSource(carol, QStringLiteral("configuration")));
        require(row(registry, carol).value(QStringLiteral("connectionState")) == QStringLiteral("failed"),
            "local provider work cannot erase a connection failure");
        QCoro::waitFor(registry.callSource(carol, QStringLiteral("libraries")));
        require(row(registry, carol).value(QStringLiteral("connectionState")) == QStringLiteral("active")
                && row(registry, carol).value(QStringLiteral("errorText")).toString().isEmpty(),
            "a successful library request clears the connection failure");
        require(failure(registry.callSource(carol, QStringLiteral("expired"))) == QStringLiteral("http_401"),
            "stable error codes pass through");
        bool needsSignIn = false;
        for (const QVariant& row : registry.accounts())
            needsSignIn |= row.toMap().value(QStringLiteral("id")) == carol
                && row.toMap().value(QStringLiteral("needsSignIn")).toBool();
        require(needsSignIn && problems.contains(QStringLiteral("Sign in to Carol again")),
            "a rejected token asks for a new sign-in");
        require(failure(registry.callSource(QStringLiteral("nobody"), QStringLiteral("state")))
                == QStringLiteral("source_unavailable"),
            "unknown accounts are refused");

        QString changed;
        waitUntil([&] { return bool(providers.value(carol)); }, "the running account is announced");
        QObject::connect(
            providers.value(carol), &Provider::contentChanged, [&changed](const QString& itemId) { changed = itemId; });
        QCoro::waitFor(registry.callSource(
            carol, QStringLiteral("announce"), { { QStringLiteral("itemId"), QStringLiteral("x") } }));
        waitUntil([&] { return changed == QStringLiteral("x"); }, "events a source emits reach its provider");
    }

    stage("restart, package update and uninstall");
    // Everything above survives a restart; tokens only in the credential store.
    for (QDirIterator it(directory.path(), QDir::Files, QDirIterator::Subdirectories); it.hasNext();) {
        const QString path = it.next();
        if (path.startsWith(credentials))
            continue;
        QFile file(path);
        require(file.open(QIODevice::ReadOnly) && !file.readAll().contains("alice-secret"),
            "no token is written outside the credential store");
    }
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(installs);
    registry.loadModules();
    bool startupReady = false;
    QObject::connect(&registry, &ProviderRegistry::startupSourcesReady, &registry, [&] {
        require(registry.sourceRunning(alice) && registry.sourceRunning(carol),
            "startup readiness waits for all enabled source attempts");
        startupReady = true;
    });
    QCoro::waitFor(registry.restore());
    require(startupReady, "restore announces that sources are ready for local queue restoration");
    require(registry.accountList().size() == 3, "accounts are restored");
    const ProviderAccount *bob = find(registry, QStringLiteral("Bob"));
    require(
        bob && !bob->enabled && find(registry, QStringLiteral("Alice"))->enabled, "which one is in use is restored");
    // Started means described and handed to the app, not merely launched.
    const auto started = [&](const QString& id) {
        for (const QVariant& row : registry.accounts()) {
            if (row.toMap().value(QStringLiteral("id")) == id)
                return row.toMap().value(QStringLiteral("running")).toBool();
        }
        return false;
    };
    waitUntil([&] { return started(alice) && started(carol); }, "enabled accounts start on restore");
    require(QCoro::waitFor(registry.callSource(alice, QStringLiteral("configuration")))
                .value(QStringLiteral("configuration"))
                .toMap()
                .value(QStringLiteral("token"))
            == QStringLiteral("alice-secret"),
        "configuration comes back from the credential store");

    // A newer package replaces the module in place and restarts its accounts.
    int restarted = 0;
    QObject::connect(&registry, &ProviderRegistry::sourceStarted, [&restarted](Provider *) { ++restarted; });
    auto update = registry.install(ProviderFixture::package(QStringLiteral("fixture.test"), QStringLiteral("1.1.0")));
    require(registry.module(QStringLiteral("fixture.test"))->manifest.version == QStringLiteral("1.0.0"),
        "install returns to its caller before replacing the active package");
    QCoro::waitFor(std::move(update));
    require(registry.module(QStringLiteral("fixture.test"))->manifest.version == QStringLiteral("1.1.0"),
        "the newer version is loaded");
    waitUntil([&] { return restarted >= 2 && started(alice) && started(carol); },
        "running accounts restart on the new version");

    QCoro::waitFor(registry.uninstall(QStringLiteral("spool.jellyfin")));
    require(registry.module(QStringLiteral("spool.jellyfin")), "a bundled provider cannot be removed");
    const auto removed = registry.keptAccountIds();
    QSet<QString> revoked;
    QSet<QString> restarting;
    const auto removal
        = QObject::connect(&registry, &ProviderRegistry::accountChanged, [&](const AccountTransition& change) {
              if (change.data == AccountData::Forget)
                  revoked.insert(change.accountId);
              else if (change.data == AccountData::Hold || change.data == AccountData::Suspend)
                  restarting.insert(change.accountId);
          });
    QCoro::waitFor(registry.uninstall(QStringLiteral("fixture.test")));
    QObject::disconnect(removal);
    require(restarting.isEmpty(), "uninstall never suspends watched writes for a removed identity");
    require(revoked == removed, "uninstall revokes every account, including the disabled viewer");
    require(!registry.module(QStringLiteral("fixture.test")) && registry.accountList().empty()
            && !QDir(installs).exists(QStringLiteral("fixture.test")),
        "removing a provider removes its files and accounts");
    // Account availability is established before publication and requires a declaration.
    auto capabilitiesPackage = ProviderFixture::package(QStringLiteral("fixture.test"), QStringLiteral("2.0.0"));
    auto manifest = QJsonDocument::fromJson(capabilitiesPackage.files.value("manifest.json")).object();
    manifest.insert("capabilities",
        QJsonArray { "speedTest", "suggestions", "originGrants", "lanProbe", "playbackPreferences", "settingsStorage",
            "search", "reporting" });
    capabilitiesPackage.files["manifest.json"] = QJsonDocument(manifest).toJson();
    capabilitiesPackage.manifest = *ProviderManifest::parse(capabilitiesPackage.files.value("manifest.json"));
    capabilitiesPackage.files["logic/provider.mjs"] = R"JS(
export function createSource(config, sourceHost) {
    let calls = 0;
    let infoCalls = 0, writes = 0, preferenceWrites = 0;
    let maximum = 64, conditional = false, document = {found:false};
    let preferences = {audioLanguage:'en', subtitleMode:'None'};
    let mediaUrl = '', mediaStreams = [];
    const offers = config.label === 'Alice' ? {speedTest: true, suggestions: true, originGrants: true,
        playbackPreferences:true, settingsStorage:true, search:true, reporting:true}
        : {speedTest: false, suggestions: true, search:true, reporting:true};
    return {
        describe() { return sourceHost.delay(30).then(function() {
            return {capabilities: config.label === 'Invalid' ? {speedTest: 'true'} : offers};
        }); },
        state() { return {calls, capabilities: sourceHost.capabilities}; },
        offers(args) { sourceHost.emit('capabilitiesChanged', {capabilities: args.capabilities}); return {}; },
        fetch(args, host) { return host.http(args.url); },
        media(args) { mediaUrl = args.url; mediaStreams = args.streams || []; return {}; },
        resolve() { return {url: mediaUrl, variantId: 'original', streams: mediaStreams}; },
        discoverMore(args, host) {
            if (args.inspect) return {ready: sourceHost.capabilities.lanProbe === true};
            return host.probeLocalHttp(args);
        },
        dataFixture(args) {
            if (args.maximum !== undefined) maximum = args.maximum;
            if (args.conditional !== undefined) conditional = args.conditional;
            if (args.document !== undefined) document = args.document;
            return {infoCalls, writes, preferenceWrites};
        },
        dataInfo() { ++infoCalls; return {maxBytes:maximum, maxDocuments:8, conditionalWrites:conditional}; },
        dataRead() { return document; },
        dataWrite(args) {
            ++writes;
            if (Object.prototype.hasOwnProperty.call(args, 'expectedRevision')) {
                const revision = document.found ? document.revision : null;
                if (args.expectedRevision !== revision) throw new Error('conflict');
            }
            document = {found:true,value:args.value};
            if (conditional) { document.revision = 'r' + writes; return {revision:document.revision}; }
            return {};
        },
        dataDelete() { ++writes; document = {found:false}; return {}; },
        preferencesRead() { return {values:preferences,writable:['audioLanguage']}; },
        preferencesWrite(args) { ++preferenceWrites; preferences.audioLanguage = args.values.audioLanguage; return {}; },
        speedTest() { ++calls; return {bitrate: 2000000, parallelRequests: 1}; },
        itemActions() { ++calls; return {actions:[]}; },
        suggestions(args, host) {
            ++calls;
            host.emit('suggestionsStarted', {});
            return host.delay(args.delay || 0).then(function() {
                return {items: [{id:'suggestion', title:'Suggested', type:'Movie'}], cursor:null, exhausted:true};
            });
        },
        activate() { ++calls; return {}; },
        signOut() { return {}; }
    };
}
)JS";
    stage("capabilities and account storage");
    QCoro::waitFor(registry.install(std::move(capabilitiesPackage)));
    SourceHub hub(&registry);
    hub.setPlaybackActive(true);
    QHash<QString, QPointer<Provider>> extendedProviders;
    QObject::connect(&registry, &ProviderRegistry::sourceStarted, &app, [&](Provider *provider) {
        extendedProviders.insert(provider->id(), provider);
        require(registry.hasCapability(provider->id(), "suggestions"),
            "effective offers exist before a source is published");
    });
    auto *draft = qobject_cast<ProviderUiContext *>(registry.beginSetup("fixture.test"));
    require(draft->capabilities().value("speedTest").toBool() && !draft->capabilities().contains("itemActions"),
        "login receives package declarations without granting live account availability");
    require(failure(registry.callSource(draft->sourceId(), "suggestions")) == "unsupported_capability",
        "drafts cannot call optional account operations");
    draft->close();
    const QString extendedAlice = signIn(registry, "alice", "capability-a");
    const QString extendedCarol = signIn(registry, "carol", "capability-c");
    require(registry.hasCapability(extendedAlice, "speedTest") && !registry.hasCapability(extendedCarol, "speedTest"),
        "accounts of one module independently offer or disable capabilities");
    require(extendedProviders[extendedAlice]->capabilities().testFlag(Provider::SpeedTest)
            && !extendedProviders[extendedCarol]->capabilities().testFlag(Provider::SpeedTest)
            && hub.capabilities().testFlag(Provider::SpeedTest),
        "effective speed testing updates account and aggregate capabilities");
    auto *accountContext = qobject_cast<ProviderUiContext *>(registry.openPicker(extendedCarol, {}));
    require(accountContext && !accountContext->capabilities().value("speedTest").toBool()
            && accountContext->capabilities().value("suggestions").toBool(),
        "account UI receives effective offers rather than package declarations");
    require(failure(registry.callSource(extendedCarol, "speedTest")) == "unsupported_capability"
            && failure(registry.callSource(extendedAlice, "itemActions")) == "unsupported_capability"
            && failure(registry.callSource(extendedAlice, "activate")) == "action_unavailable",
        "unoffered, undeclared and private operations fail before provider execution");
    require(QCoro::waitFor(registry.callSource(extendedCarol, "state")).value("calls").toInt() == 0
            && QCoro::waitFor(registry.callSource(extendedAlice, "state")).value("calls").toInt() == 0,
        "rejected calls execute no provider work");
    const auto page = QCoro::waitFor(registry.callSourceMediaPage(extendedAlice, "suggestions", {}, 10));
    require(page.items.size() == 1 && page.items.front().id == "suggestion" && page.exhausted,
        "available media operations use the typed worker decoder");

    const QString documentKey = QStringLiteral("278fca80-aaf9-4d32-8458-388836790234");
    require(QCoro::waitFor(registry.callSource(extendedAlice, "dataFixture")).value("infoCalls").toInt() == 0,
        "storage discovery is not an eager startup request");
    require(failure(registry.callSource(extendedAlice, "dataWrite", { { "key", "../settings" }, { "value", 1 } }))
                == "invalid_data"
            && QCoro::waitFor(registry.callSource(extendedAlice, "dataFixture")).value("infoCalls").toInt() == 0,
        "invalid document keys fail before optional backend discovery");
    const QVariant jsonNull = QVariant::fromValue(nullptr);
    require(failure(registry.callSource(extendedAlice, "dataWrite",
                { { "key", documentKey }, { "value", jsonNull }, { "expectedRevision", jsonNull } }))
                == "unsupported_condition"
            && QCoro::waitFor(registry.callSource(extendedAlice, "dataFixture")).value("writes").toInt() == 0,
        "the QML callSource route rejects weak-store conditions before dispatching a mutation");
    QCoro::waitFor(registry.callSource(extendedAlice, "dataWrite", { { "key", documentKey }, { "value", jsonNull } }));
    const auto storedNull = QCoro::waitFor(registry.callSource(extendedAlice, "dataRead", { { "key", documentKey } }));
    require(storedNull.value("found").toBool() && storedNull.contains("value")
            && storedNull.value("value").metaType().id() == QMetaType::Nullptr,
        "actual worker transport preserves a stored null instead of returning absence");
    require(failure(registry.callSource(
                extendedAlice, "dataWrite", { { "key", documentKey }, { "value", QString(64, QLatin1Char('x')) } }))
                == "data_too_large"
            && QCoro::waitFor(registry.callSource(extendedAlice, "dataFixture")).value("writes").toInt() == 1
            && QCoro::waitFor(registry.callSource(extendedAlice, "dataFixture")).value("infoCalls").toInt() == 1,
        "cached provider limits reject an oversized write without a mutation or repeated discovery");
    QCoro::waitFor(registry.callSource(
        extendedAlice, "dataFixture", { { "document", QVariantMap { { "found", false }, { "value", jsonNull } } } }));
    require(failure(registry.callSource(extendedAlice, "dataRead", { { "key", documentKey } }))
            == "invalid_extension_result",
        "malformed storage reads cannot masquerade as absent values");
    auto enabledOffers = registry.capabilities(extendedAlice);
    auto withoutStorage = enabledOffers;
    withoutStorage.remove("settingsStorage");
    QCoro::waitFor(registry.callSource(extendedAlice, "offers", { { "capabilities", withoutStorage } }));
    waitUntil([&] { return !registry.hasCapability(extendedAlice, "settingsStorage"); },
        "withdrawing settingsStorage reaches the registry before cache reset");
    QCoro::waitFor(registry.callSource(extendedAlice, "dataFixture",
        { { "maximum", 32 }, { "conditional", true }, { "document", QVariantMap { { "found", false } } } }));
    QCoro::waitFor(registry.callSource(extendedAlice, "offers", { { "capabilities", enabledOffers } }));
    waitUntil([&] { return registry.hasCapability(extendedAlice, "settingsStorage"); },
        "restoring settingsStorage reaches the registry before reading dataInfo");
    require(QCoro::waitFor(registry.callSource(extendedAlice, "dataInfo")).value("maxBytes").toInt() == 32
            && QCoro::waitFor(registry.callSource(extendedAlice, "dataFixture")).value("infoCalls").toInt() == 2,
        "capability loss invalidates the generation-owned storage metadata cache");
    require(QCoro::waitFor(registry.callSource(extendedAlice, "dataInfo")).value("maxDocuments").toInt() == 8
            && QCoro::waitFor(registry.callSource(extendedAlice, "dataFixture")).value("infoCalls").toInt() == 2,
        "the cached storage metadata keeps the provider's document budget");
    QCoro::waitFor(registry.callSource(
        extendedAlice, "dataWrite", { { "key", documentKey }, { "value", 1 }, { "expectedRevision", jsonNull } }));
    require(failure(registry.callSource(extendedAlice, "dataWrite",
                { { "key", documentKey }, { "value", 2 }, { "expectedRevision", jsonNull } }))
                == "conflict"
            && QCoro::waitFor(registry.callSource(extendedAlice, "dataRead", { { "key", documentKey } }))
                    .value("value")
                    .toInt()
                == 1,
        "create-if-absent reaches a real conditional backend and conflicts preserve its existing document");
    require(QCoro::waitFor(registry.callSource(extendedAlice, "preferencesRead"))
                .value("values")
                .toMap()
                .value("audioLanguage")
            == "eng",
        "actual provider preferences normalize two-letter language codes");
    require(failure(registry.callSource(
                extendedAlice, "preferencesWrite", { { "values", QVariantMap { { "subtitleMode", "Always" } } } }))
                == "preference_read_only"
            && QCoro::waitFor(registry.callSource(extendedAlice, "dataFixture")).value("preferenceWrites").toInt() == 0,
        "advertised read-only fields are enforced before invoking the provider writer");
    QCoro::waitFor(registry.callSource(
        extendedAlice, "preferencesWrite", { { "values", QVariantMap { { "audioLanguage", "fra" } } } }));
    require(QCoro::waitFor(registry.callSource(extendedAlice, "preferencesRead"))
                .value("values")
                .toMap()
                .value("audioLanguage")
            == QLocale::languageToCode(QLocale::French, QLocale::ISO639Part2),
        "a supported writable preference survives a worker read/write/read cycle");
    QCoro::waitFor(registry.callSource(extendedAlice, "offers", { { "capabilities", withoutStorage } }));
    waitUntil([&] { return !registry.hasCapability(extendedAlice, "settingsStorage"); },
        "withdrawing settingsStorage reaches the registry before updating dataFixture limits");
    QCoro::waitFor(
        registry.callSource(extendedAlice, "dataFixture", { { "maximum", 65536 }, { "conditional", false } }));
    QCoro::waitFor(registry.callSource(extendedAlice, "offers", { { "capabilities", enabledOffers } }));
    waitUntil([&] { return registry.hasCapability(extendedAlice, "settingsStorage"); },
        "restoring settingsStorage reaches the registry before writing wideDocument");
    QVariantList wideDocument;
    wideDocument.reserve(20000);
    for (int index = 0; index < 20000; ++index)
        wideDocument.append(index == 10001 ? 1e100 : 0.0);
    QCoro::waitFor(
        registry.callSource(extendedAlice, "dataWrite", { { "key", documentKey }, { "value", wideDocument } }));
    require(QCoro::waitFor(registry.callSource(extendedAlice, "dataRead", { { "key", documentKey } }))
                .value("value")
                .toList()
            == wideDocument,
        "bounded JSON documents round-trip arrays beyond catalogue row limits and all finite JSON numbers");
    const QVariantMap namedProperties { { "__proto__", QVariantMap { { "retained", true } } },
        { "constructor", "ordinary data" }, { "toString", QVariant::fromValue(nullptr) } };
    QCoro::waitFor(
        registry.callSource(extendedAlice, "dataWrite", { { "key", documentKey }, { "value", namedProperties } }));
    require(QCoro::waitFor(registry.callSource(extendedAlice, "dataRead", { { "key", documentKey } }))
                .value("value")
                .toMap()
            == namedProperties,
        "JSON object keys remain data rather than changing JavaScript prototypes");

    stage("origin consent and later account operations");
    QTcpServer local;
    require(local.listen(QHostAddress::LocalHost), "origin fixture listens on loopback only");
    int requests = 0;
    QObject::connect(&local, &QTcpServer::newConnection, &app, [&] {
        while (QTcpSocket *socket = local.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Length: 7\r\nConnection: close\r\n\r\ngranted");
                socket->disconnectFromHost();
            });
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        }
    });
    const QUrl peer(QStringLiteral("http://127.0.0.1:%1").arg(local.serverPort()));
    require(!failure(registry.callSource(extendedAlice, "fetch", { { "url", peer.toString() } })).isEmpty()
            && requests == 0,
        "unapproved account origins perform no network work");
    require(failure(registry.requestAccountOrigin(extendedCarol, peer)) == "unsupported_capability",
        "origin permission is gated on this account's effective offer");
    for (const QString& bad : { QStringLiteral("https://user:secret@example.invalid"),
             QStringLiteral("https://*.example.invalid"), QStringLiteral("file:///tmp/server"),
             QStringLiteral("https://example.invalid:999999"), QStringLiteral("server.invalid") }) {
        require(failure(registry.requestAccountOrigin(extendedAlice, QUrl(bad, QUrl::StrictMode))) == "origin_denied"
                && registry.networkConsent().isEmpty(),
            "invalid origins are rejected without prompting");
    }
    bool consentSettled = false;
    bool consentApproved = false;
    const auto askOrigin = [&](const QUrl& url, const QString& scope = QString()) {
        consentSettled = consentApproved = false;
        registry.requestAccountOrigin(extendedAlice, url, scope)
            .then([&](const QUrl&) { consentSettled = consentApproved = true; },
                [&](const std::exception&) { consentSettled = true; });
        waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "host origin prompt opens");
    };
    askOrigin(peer);
    const QString deniedId = registry.networkConsent().value("id").toString();
    registry.resolveNetworkConsent(deniedId, false);
    waitUntil([&] { return consentSettled; }, "denial settles the request");
    require(!consentApproved && find(registry, "Alice")->origins.isEmpty(),
        "denying an origin changes neither the account nor worker permissions");
    askOrigin(peer, "closing-screen");
    registry.cancelSourceScope(extendedAlice, "closing-screen");
    waitUntil([&] { return consentSettled; }, "closing the requesting scope cancels consent");
    registry.resolveNetworkConsent(deniedId, true);
    require(!consentApproved && registry.networkConsent().isEmpty(), "late approval cannot revive dismissed consent");
    askOrigin(peer, "approved-closing-screen");
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), true);
    registry.cancelSourceScope(extendedAlice, "approved-closing-screen");
    waitUntil([&] { return consentSettled; }, "closing after approval settles the pending grant");
    require(!consentApproved && find(registry, "Alice")->origins.isEmpty()
            && !failure(registry.callSource(extendedAlice, "fetch", { { "url", peer.toString() } })).isEmpty()
            && requests == 0,
        "approval cannot outlive its requesting context or authorize network access after cancellation");
    const QPointer<Provider> beforeGrant = extendedProviders[extendedAlice];
    askOrigin(peer.resolved(QUrl("/resource?private=value#fragment")));
    require(registry.networkConsent().value("origin") == peer.toString()
            && registry.networkConsent().value("account") == "Alice"
            && registry.networkConsent().value("provider") == "Fixture"
            && registry.networkConsent().value("unencrypted").toBool(),
        "the prompt names the provider, account, normalized exact origin and HTTP risk");
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), true);
    waitUntil([&] { return consentSettled; }, "approval updates the worker");
    require(consentApproved && extendedProviders[extendedAlice] == beforeGrant
            && find(registry, "Alice")->origins == QList<QUrl> { peer }
            && QCoro::waitFor(registry.callSource(extendedAlice, "state")).value("calls").toInt() == 1,
        "approval persists the exact origin without restarting or losing source state");
    require(QCoro::waitFor(registry.callSource(extendedAlice, "fetch", { { "url", peer.toString() } })).value("body")
                == "granted"
            && requests == 1,
        "existing operations can immediately use the approved worker origin");
    QCoro::waitFor(registry.requestAccountOrigin(extendedAlice, peer));
    require(registry.networkConsent().isEmpty(), "an already approved exact origin needs no new prompt");

    // allowOrigin(url, {domain: true}): what was granted comes back.
    QUrl grantedEntry;
    const auto askDomain = [&](const char *url) {
        grantedEntry = QUrl();
        registry.requestAccountOrigin(extendedAlice, QUrl(QString::fromLatin1(url)), {}, true)
            .then([&](const QUrl& entry) { grantedEntry = entry; }, [](const std::exception&) {});
        waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "a domain request opens the host prompt");
        const QVariantMap consent = registry.networkConsent();
        registry.resolveNetworkConsent(consent.value("id").toString(), true);
        waitUntil([&] { return !grantedEntry.isEmpty(); }, "an allowed domain request settles");
        return consent;
    };
    const QVariantMap domainConsent = askDomain("https://api.example-debrid.com/v1/unrestrict");
    require(domainConsent.value("kind") == "domain" && domainConsent.value("domain") == "example-debrid.com"
            && grantedEntry == QUrl("https://example-debrid.com/*")
            && registry.accountOriginAllowed(extendedAlice, QUrl("https://cdn4.example-debrid.com/f.mkv")),
        "a domain request names the registrable domain and resolves with it");
    const QVariantMap exactConsent = askDomain("https://media.example-addon.vercel.app/x");
    require(exactConsent.value("kind") == "domain" && exactConsent.value("domain") == "example-addon.vercel.app"
            && !registry.accountOriginAllowed(extendedAlice, QUrl("https://other.vercel.app/x")),
        "a domain request under a public suffix stops at the suffix's registrable label");
    const QVariantMap suffixConsent = askDomain("https://vercel.app/x");
    require(suffixConsent.value("kind") == "origin" && grantedEntry == QUrl("https://vercel.app"),
        "a domain request for a bare public suffix asks for and grants only the exact origin");
    const QVariantMap plexConsent = askDomain("https://192-168-1-20.0123abcd.plex.direct:32400/library");
    require(plexConsent.value("kind") == "origin"
            && grantedEntry == QUrl("https://192-168-1-20.0123abcd.plex.direct:32400")
            && !registry.accountOriginAllowed(extendedAlice, QUrl("https://10-0-0-7.0123abcd.plex.direct:32400/x")),
        "a per-user or wildcard-DNS namespace is granted one server at a time");
    // An exact grant for the host does not settle a later domain request.
    askOrigin(QUrl("https://media.example-exact.net/x"));
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), true);
    waitUntil([&] { return consentSettled; }, "the exact grant settles");
    const QVariantMap upgradeConsent = askDomain("https://media.example-exact.net/x");
    require(upgradeConsent.value("kind") == "domain" && grantedEntry == QUrl("https://example-exact.net/*")
            && registry.accountOriginAllowed(extendedAlice, QUrl("https://other.example-exact.net/x")),
        "a domain request on an exactly granted host still asks for and stores the domain");

    stage("playback on a media origin the account was not granted");
    // Offers follow the configured label: Dora can be granted origins, and
    // reaches only HTTPS and public hosts until she is.
    const QString dora = signIn(registry, "dora", "capability-d", {},
        QVariantMap {
            { QStringLiteral("label"), QStringLiteral("Alice") }, { QStringLiteral("token"), "dora-secret" } });
    struct Play {
        bool settled = false;
        QString error;
        QString url;
        QStringList subtitles;
    };
    const auto play = [&](const QString& account, const QString& url, const QVariantList& streams = {}) {
        QCoro::waitFor(registry.callSource(account, "media", { { "url", url }, { "streams", streams } }));
        auto result = std::make_shared<Play>();
        MovieItem item;
        item.id = SourceHub::scoped(account, QStringLiteral("film"));
        hub.playback()
            ->resolvePlayback(item, false)
            .then(
                [result](const PlaybackSession& session) {
                    result->settled = true;
                    result->url = session.url;
                    for (const MediaStreamInfo& stream : session.mediaStreams)
                        result->subtitles.append(stream.deliveryUrl);
                },
                [result](const std::exception& error) {
                    result->settled = true;
                    result->error = QString::fromLatin1(error.what());
                });
        waitUntil([&] { return result->settled || !registry.networkConsent().isEmpty(); },
            "playback either settles or asks for the media host");
        return result;
    };
    const QString mediaHost = QStringLiteral("https://media.example.invalid");
    auto asked = play(dora, mediaHost + "/film.mp4?signature=private");
    require(!asked->settled && registry.networkConsent().value("kind") == "origin"
            && registry.networkConsent().value("origin") == mediaHost
            && registry.networkConsent().value("account") == "Dora",
        "an ungranted media origin opens the host consent prompt naming that exact origin");
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), true);
    waitUntil([&] { return asked->settled; }, "allowing the media host lets the play go on");
    require(asked->error.isEmpty() && asked->url == mediaHost + "/film.mp4?signature=private"
            && find(registry, "Dora")->origins.contains(QUrl(mediaHost))
            && registry.accountOriginAllowed(dora, QUrl(mediaHost + "/other.mp4"))
            && !registry.accountOriginAllowed(extendedAlice, QUrl(mediaHost + "/other.mp4")),
        "the play resumes with the resolved URL and the grant persists for this account only");
    const auto again = play(dora, mediaHost + "/next.mp4");
    require(again->settled && again->error.isEmpty() && registry.networkConsent().isEmpty(),
        "a granted media origin plays without asking again");
    auto denied = play(dora, QStringLiteral("https://elsewhere.example.invalid/film.mp4"));
    require(!denied->settled, "each new media host asks");
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), false);
    waitUntil([&] { return denied->settled; }, "denial settles the play");
    require(denied->error == "origin_denied"
            && !find(registry, "Dora")->origins.contains(QUrl("https://elsewhere.example.invalid")),
        "a denied media host fails the play and grants nothing");
    for (const QString& refused :
        { QStringLiteral("http://plain.example.invalid/film.mp4"), QStringLiteral("https://192.168.1.20/film.mp4"),
            QStringLiteral("https://[fd00::1]/film.mp4"), QStringLiteral("https://[::ffff:10.0.0.7]/film.mp4"),
            QStringLiteral("https://localhost/film.mp4"), QStringLiteral("https://nas.local/film.mp4"),
            QStringLiteral("https://user:secret@media.example.invalid/x") }) {
        const auto result = play(dora, refused);
        require(result->settled && result->error == "origin_denied" && registry.networkConsent().isEmpty(),
            "plain HTTP, local-network hosts and malformed URLs are refused for an HTTPS account without asking");
    }
    // The manifest has no origins, and Carol cannot be granted any: a file on
    // the device has no origin to grant.
    for (const QString& account : { dora, extendedCarol }) {
        for (const QString& local : { QStringLiteral("film.wav"), QStringLiteral("media/My film.mkv"),
                 QStringLiteral("/srv/film.mkv"), QStringLiteral("file:///srv/film.mkv") }) {
            const auto result = play(account, local);
            require(result->settled && result->error.isEmpty() && result->url == local
                    && registry.networkConsent().isEmpty(),
                "a file on the device plays without an origin grant");
            require(hub.playback()->mediaOrigin().isEmpty(), "a file on the device has no network origin for mpv");
        }
    }
    for (const QString& refused : { QStringLiteral("//nas/share/film.mkv"), QStringLiteral(R"(\\nas\share\film.mkv)"),
             QStringLiteral("file://nas/share/film.mkv"), QStringLiteral("file:////nas/share/film.mkv"),
             QStringLiteral("file:///%2Fnas/share/film.mkv"), QStringLiteral("file:///%5Cnas/share/film.mkv"),
             QStringLiteral("smb://nas/share/film.mkv"), QStringLiteral("ftp://media.example.invalid/film.mkv"),
             QStringLiteral("edl://https://elsewhere.example.invalid/film.mkv"),
             QStringLiteral("concat:https://elsewhere.example.invalid/film.mkv") }) {
        const auto result = play(dora, refused);
        require(result->settled && result->error == "origin_denied" && registry.networkConsent().isEmpty(),
            "a network share or another scheme is not a file on the device");
    }
    const auto subtitle = [](const QString& url) {
        return QVariantMap { { "type", "Subtitle" }, { "codec", "srt" }, { "external", true }, { "url", url } };
    };
    const auto subtitled = play(dora, QStringLiteral("file:///srv/film.mkv"),
        { subtitle(QStringLiteral("file:///srv/film.srt")), subtitle(QStringLiteral("file:////nas/share/film.srt")),
            subtitle(QStringLiteral("https://elsewhere.example.invalid/film.srt")) });
    require(subtitled->settled && subtitled->subtitles == QStringList { QStringLiteral("file:///srv/film.srt") },
        "a file on the device loads subtitles from the device only");
    // Alice reaches a plain-HTTP loopback server, so a LAN media host may be asked about.
    auto lan = play(extendedAlice, QStringLiteral("http://192.168.1.20:8096/film.mp4"));
    require(!lan->settled && registry.networkConsent().value("origin") == "http://192.168.1.20:8096"
            && registry.networkConsent().value("unencrypted").toBool(),
        "an account on a local HTTP server is asked about a local HTTP media host");
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), false);
    waitUntil([&] { return lan->settled; }, "denying the LAN media host settles the play");
    const auto ungrantable = play(extendedCarol, mediaHost + "/film.mp4");
    require(ungrantable->settled && ungrantable->error == "origin_denied" && registry.networkConsent().isEmpty(),
        "an account that cannot be granted origins never plays an ungranted one");
    // A media host with a registrable domain is asked for once, for the
    // domain and its servers.
    auto edge = play(dora, QStringLiteral("https://edge7.cdn.example-media.net/film.mp4"));
    require(!edge->settled && registry.networkConsent().value("kind") == "domain"
            && registry.networkConsent().value("domain") == "example-media.net",
        "a media host with a registrable domain asks for the domain and its servers");
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), true);
    waitUntil([&] { return edge->settled; }, "allowing the domain lets the play go on");
    require(edge->error.isEmpty() && find(registry, "Dora")->origins.contains(QUrl("https://example-media.net/*"))
            && registry.accountOriginAllowed(dora, QUrl("https://example-media.net/x"))
            && !registry.accountOriginAllowed(dora, QUrl("http://edge7.example-media.net/x"))
            && !registry.accountOriginAllowed(dora, QUrl("https://example-media.net.evil.test/x"))
            && !registry.accountOriginAllowed(extendedAlice, QUrl("https://edge7.example-media.net/x")),
        "the domain grant covers its servers over HTTPS, for this account only");
    const auto sibling = play(dora, QStringLiteral("https://edge9.example-media.net/next.mp4"));
    require(sibling->settled && sibling->error.isEmpty() && registry.networkConsent().isEmpty(),
        "another server of a granted domain plays without asking");
    auto suffix = play(dora, QStringLiteral("https://github.io/film.mp4"));
    require(!suffix->settled && registry.networkConsent().value("kind") == "origin"
            && registry.networkConsent().value("origin") == "https://github.io",
        "a host that is itself a public suffix is only ever granted exactly");
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), false);
    waitUntil([&] { return suffix->settled; }, "denying the suffix host settles the play");
    registry.removeAccount(dora);
    waitUntil([&] { return !find(registry, QStringLiteral("Dora")); }, "the media-origin account is removed");

    stage("a name that leads into the home network");
    // A name service of the test's own: no name here leaves the process.
    QHash<QString, QString> names { { "films.outside.test", "203.0.113.7" }, { "films.evil.test", "192.168.1.1" },
        { "addon.outside.test", "203.0.113.8" }, { "nas.home.test", "192.168.1.20" } };
    QStringList lookups;
    bool parallel = false;
    std::function<void()> firstAnswer;
    HomeNetwork::setLookup([&](const QString& name, QObject *context, std::function<void(const QHostInfo&)> found) {
        lookups.append(name);
        QHostInfo info;
        if (names.contains(name))
            info.setAddresses({ QHostAddress(names.value(name)) });
        // A PAC query can finish first for either name. Hold the first
        // DNS answer until both lookups have started, in either order.
        if (!parallel) {
            if (!firstAnswer) {
                firstAnswer = [found, info] { found(info); };
                return;
            }
            parallel = lookups.contains("films.evil.test") && lookups.contains("addon.outside.test");
            QTimer::singleShot(0, context, std::exchange(firstAnswer, {}));
        }
        QTimer::singleShot(0, context, [found, info] { found(info); });
    });
    const auto answer = [&](bool approved) {
        registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), approved);
    };
    const auto refuse = [&](const std::shared_ptr<Play>& asked) {
        answer(false);
        waitUntil([&] { return asked->settled; }, "a refused film settles");
    };
    // Finn's only server is a public add-on, entered at sign-in.
    const auto approveSetup = QObject::connect(&registry, &ProviderRegistry::networkConsentChanged, [&] {
        if (registry.networkConsent().value("kind") == "signIn")
            answer(true);
    });
    const QString finn = signIn(registry, "finn", "capability-f", "http://addon.outside.test:7000",
        QVariantMap {
            { QStringLiteral("label"), QStringLiteral("Alice") }, { QStringLiteral("token"), "finn-secret" } });
    const auto stolen = play(finn, QStringLiteral("http://films.evil.test/reboot"));
    require(stolen->settled && stolen->error == "origin_denied" && registry.networkConsent().isEmpty(),
        "a name leading home is refused like the address it stands for");
    require(parallel, "the film and the account server are looked up together");
    const auto outside = play(finn, QStringLiteral("http://films.outside.test/film.mp4"));
    require(!outside->settled && !registry.networkConsent().value("leadsHome").toBool(),
        "a public plain-HTTP host is asked about as before");
    refuse(outside);
    lookups.clear();
    const auto unfound = play(finn, QStringLiteral("http://gone.test/film.mp4"));
    require(!unfound->settled && registry.networkConsent().value("origin") == "http://gone.test"
            && lookups.count("gone.test") == 1,
        "a name that cannot be looked up is asked about as before, after one lookup");
    refuse(unfound);
    registry.setOwnPlayerConfiguration(true);
    lookups.clear();
    const auto unseen = play(finn, QStringLiteral("http://films.evil.test/film.mp4"));
    require(!unseen->settled && lookups.isEmpty(), "no name is looked up beside a proxy of the player's own");
    refuse(unseen);
    registry.setOwnPlayerConfiguration(false);
    QNetworkProxy::setApplicationProxy({ QNetworkProxy::Socks5Proxy, QStringLiteral("127.0.0.1"), 9 });
    HomeNetwork::networkChanged();
    const auto proxied = play(finn, QStringLiteral("http://films.evil.test/film.mp4"));
    require(!proxied->settled && lookups.isEmpty(), "nor beside one of the system's");
    refuse(proxied);
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    HomeNetwork::networkChanged();
    // The provider's own request, as from its picker.
    bool pickerSettled = false;
    registry.requestAccountOrigin(finn, QUrl("http://films.evil.test"), {}, true)
        .then([&](const QUrl&) { pickerSettled = true; }, [&](const std::exception&) { pickerSettled = true; });
    waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "a provider's request asks");
    require(registry.networkConsent().value("leadsHome").toBool()
            && registry.networkConsent().value("origin") == "http://films.evil.test",
        "the question says that the name leads home");
    answer(false);
    waitUntil([&] { return pickerSettled; }, "the provider's request settles");
    // Gwen entered her NAS by its name. It leads home, like *.plex.direct, a
    // Tailscale name or, from inside, a dynamic DNS one.
    const QString gwen = signIn(registry, "gwen", "capability-g", "http://nas.home.test:8096",
        QVariantMap {
            { QStringLiteral("label"), QStringLiteral("Alice") }, { QStringLiteral("token"), "gwen-secret" } });
    QObject::disconnect(approveSetup);
    lookups.clear();
    const auto own = play(gwen, QStringLiteral("http://nas.home.test:8096/film.mp4"));
    require(own->settled && own->error.isEmpty() && lookups.isEmpty(),
        "the viewer's own server plays without a question or a lookup");
    std::optional<bool> picture;
    HomeNetwork::mayFetch(QUrl("http://nas.home.test:8096/a.png"), &app, [&](bool may) { picture = may; });
    require(picture == true && lookups.isEmpty(), "and shows its pictures");
    const auto second = play(gwen, QStringLiteral("http://films.evil.test/film.mp4"));
    require(
        !second->settled && registry.networkConsent().value("leadsHome").toBool() && lookups.contains("nas.home.test"),
        "an account at home by name is asked about another device there");
    refuse(second);
    lookups.clear();
    registry.networkChanged(true);
    picture.reset();
    HomeNetwork::mayFetch(QUrl("http://films.evil.test/poster"), &app, [&](bool may) { picture = may; });
    waitUntil([&] { return picture.has_value(); }, "a picture on the new network settles");
    require(!*picture && lookups.size() == 1, "a new network forgets the previous answer");
    registry.removeAccount(finn);
    registry.removeAccount(gwen);
    waitUntil([&] { return !find(registry, QStringLiteral("Finn")) && !find(registry, QStringLiteral("Gwen")); },
        "the accounts are removed");
    picture.reset();
    HomeNetwork::mayFetch(QUrl("http://nas.home.test:8096/a.png"), &app, [&](bool may) { picture = may; });
    waitUntil([&] { return picture.has_value(); }, "a picture is judged");
    require(picture == false, "a removed account's server is nobody's any more");
    // A server under the viewer's own domain, with its media on another host of
    // it. Both hosts also have an address on the internet.
    const QString hugo = signIn(registry, "hugo", "capability-h", "https://tv.example-own.net",
        QVariantMap {
            { QStringLiteral("label"), QStringLiteral("Alice") }, { QStringLiteral("token"), "hugo-secret" } });
    for (const char *url : { "https://files.example-own.net", "https://files.example-cloud.net" }) {
        registry.requestAccountOrigin(hugo, QUrl(url), {}, true)
            .then([](const QUrl&) { }, [](const std::exception&) { });
        waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "the media domain asks");
        answer(true);
        waitUntil([&] { return registry.accountOriginAllowed(hugo, QUrl(url)); }, "the media domain is approved");
    }
    bool serverAtHome = true;
    HomeNetwork::setLookup([&](const QString& name, QObject *, auto found) {
        QHostInfo info;
        QList<QHostAddress> addresses { QHostAddress("203.0.113.20") };
        if (name != "tv.example-own.net" || serverAtHome)
            addresses.append(QHostAddress("192.168.1.20"));
        info.setAddresses(addresses);
        found(info);
    });
    const auto filmGoesHome = [&](const char *url) {
        std::optional<HomeNetwork::Place> where;
        HomeNetwork::playbackHome(QUrl(url), false, &app, [&](HomeNetwork::Place place) { where = place; });
        waitUntil([&] { return where.has_value(); }, "the film's host is judged");
        return *where == HomeNetwork::Place::Home;
    };
    require(filmGoesHome("https://files.example-own.net/film"),
        "a media host in the domain of the viewer's own server at home plays from home");
    require(!filmGoesHome("https://files.example-cloud.net/film") && !filmGoesHome("http://files.example-own.net/film")
            && !filmGoesHome("https://files.example-other.net/film"),
        "an approved domain without a server of the viewer's own cannot vouch for itself");
    serverAtHome = false;
    require(!filmGoesHome("https://files.example-own.net/film"),
        "nor can one whose server stands on the internet lead a film home");
    registry.removeAccount(hugo);
    waitUntil([&] { return !find(registry, QStringLiteral("Hugo")); }, "the account with its own domain is removed");
    HomeNetwork::setLookup({});

    // Signing in again names the account's server, never a granted domain.
    const QString erin = signIn(registry, "erin", "capability-e", {},
        QVariantMap {
            { QStringLiteral("label"), QStringLiteral("Alice") }, { QStringLiteral("token"), "erin-secret" } });
    const auto serverOrigin = [&] {
        auto *again = qobject_cast<ProviderUiContext *>(
            registry.beginSetup(QStringLiteral("fixture.test"), erin, QStringLiteral("reconnect")));
        require(again, "signing in again opens setup");
        const QString origin = again->arguments().value("setupContext").toMap().value("serverOrigin").toString();
        again->close();
        return origin;
    };
    for (const auto& [url, domain] : { std::pair { "https://cdn.example-first.net/x", true },
             std::pair { "https://server.example-second.net", false } }) {
        registry.requestAccountOrigin(erin, QUrl(QString::fromLatin1(url)), {}, domain)
            .then([](const QUrl&) { }, [](const std::exception&) { });
        waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "the server origin request asks");
        registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), true);
        waitUntil([&] { return registry.accountOriginAllowed(erin, QUrl(QString::fromLatin1(url))); },
            "the server origin request is granted");
        require(serverOrigin() == (domain ? QString() : QStringLiteral("https://server.example-second.net")),
            "a granted domain is never handed to sign-in as the server");
    }
    registry.removeAccount(erin);
    waitUntil([&] { return !find(registry, QStringLiteral("Erin")); }, "the server-origin account is removed");

    stage("a provider allowed any origin plays from public HTTPS hosts");
    // `*` was approved at install for every HTTP(S) origin, with no grants
    // to ask for: public HTTPS plays, plain HTTP and the local network do not.
    auto wildcardPackage = ProviderFixture::package(QStringLiteral("fixture.wildcard"));
    auto wildcardManifest = QJsonDocument::fromJson(wildcardPackage.files.value("manifest.json")).object();
    wildcardManifest.insert("origins", QJsonArray { "*" });
    wildcardPackage.files["manifest.json"] = QJsonDocument(wildcardManifest).toJson();
    wildcardPackage.manifest = *ProviderManifest::parse(wildcardPackage.files.value("manifest.json"));
    wildcardPackage.files["logic/provider.mjs"] = R"JS(
export function createSource() {
    let mediaUrl = '';
    return {
        describe() { return {capabilities: {suggestions: true}}; },
        media(args) { mediaUrl = args.url; return {}; },
        resolve() { return {url: mediaUrl}; },
        signOut() { return {}; }
    };
}
)JS";
    QCoro::waitFor(registry.install(std::move(wildcardPackage)));
    const QString anywhere = registry.finishSetup({},
        { { QStringLiteral("module"), QStringLiteral("fixture.wildcard") },
            { QStringLiteral("account"), QStringLiteral("default") },
            { QStringLiteral("label"), QStringLiteral("Any\u200D\n\nwhere\u200C\u00ad\ufeff\u202e") } });
    waitUntil([&] { return registry.sourceRunning(anywhere); }, "the any-origin account starts");
    const QString cleanAnywhere = QStringLiteral("Any\u200D where\u200C");
    require(find(registry, cleanAnywhere),
        "a provider's account label drops line breaks, format and bidi controls while keeping joiners");
    const auto cdn = play(anywhere, QStringLiteral("https://cdn.example.invalid/film.mp4"));
    require(cdn->settled && cdn->error.isEmpty() && cdn->url == "https://cdn.example.invalid/film.mp4"
            && registry.networkConsent().isEmpty()
            && !find(registry, cleanAnywhere)->origins.contains(QUrl("https://cdn.example.invalid")),
        "a public HTTPS host plays under `*` without asking or granting");
    for (const QString& refused :
        { QStringLiteral("http://cdn.example.invalid/film.mp4"), QStringLiteral("https://192.168.1.20/film.mp4"),
            QStringLiteral("https://nas.local./film.mp4"), QStringLiteral("https://100.101.102.103/film.mp4"),
            QStringLiteral("https://[64:ff9b::a00:7]/film.mp4") }) {
        const auto result = play(anywhere, refused);
        require(result->settled && result->error == "origin_denied" && registry.networkConsent().isEmpty(),
            "`*` does not cover plain HTTP or the local network, including CGNAT and NAT64 forms");
    }
    registry.removeAccount(anywhere);
    waitUntil([&] { return !find(registry, cleanAnywhere); }, "the any-origin account is removed");
    QCoro::waitFor(registry.uninstall(QStringLiteral("fixture.wildcard")));

    auto *lanDraft = qobject_cast<ProviderUiContext *>(registry.beginSetup("fixture.test"));
    const QString lanSource = lanDraft->sourceId();
    require(failure(registry.callSource(lanSource, "discoverMore", { { "port", 8096 }, { "path", "/" } }))
            == "discovery_denied",
        "login discovery reaches the operation host and still requires consent");
    consentSettled = consentApproved = false;
    registry.allowLanDiscovery(lanSource, "lan")
        .then([&] { consentSettled = consentApproved = true; }, [&](const std::exception&) { consentSettled = true; });
    waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "draft discovery opens host consent");
    require(registry.networkConsent().value("kind") == "lan", "LAN discovery asks for its own bounded permission");
    registry.cancelLanDiscovery(lanSource, "lan");
    waitUntil([&] { return consentSettled; }, "cancelled discovery dismisses its consent");
    require(!consentApproved && !lanDraft->closed(), "discovery cancellation preserves UDP/manual login");
    consentSettled = false;
    registry.allowLanDiscovery(lanSource, "lan")
        .then([&] { consentSettled = consentApproved = true; }, [&](const std::exception&) { consentSettled = true; });
    waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "another user search asks again");
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), true);
    waitUntil([&] { return consentSettled; }, "discovery permission reaches worker");
    require(consentApproved
            && !failure(registry.callSource(lanSource, "fetch", { { "url", peer.toString() } })).isEmpty()
            && requests == 1,
        "LAN consent never grants authenticated HTTP origins");
    require(
        QCoro::waitFor(registry.callSource(lanSource, "discoverMore", { { "inspect", true } })).value("ready").toBool(),
        "login drafts can dispatch their declared discovery operation");
    require(failure(registry.callSource(extendedAlice, "discoverMore", { { "inspect", true } }))
            == "unsupported_capability",
        "draft discovery does not enable unoffered account operations");
    require(failure(registry.allowLanDiscovery(extendedAlice, "lan")) == "unsupported_capability",
        "signed-in accounts cannot request subnet discovery");
    lanDraft->close();
    // Approved once for this provider, a later sign-in searches without asking.
    auto *laterDraft = qobject_cast<ProviderUiContext *>(registry.beginSetup("fixture.test"));
    consentSettled = consentApproved = false;
    registry.allowLanDiscovery(laterDraft->sourceId(), "lan")
        .then([&] { consentSettled = consentApproved = true; }, [&](const std::exception&) { consentSettled = true; });
    waitUntil([&] { return consentSettled; }, "a remembered approval settles without a prompt");
    require(consentApproved && registry.networkConsent().isEmpty(),
        "the same provider is not asked to search the local network twice");
    laterDraft->close();
    bool pendingStarted = false;
    bool pendingSettled = false;
    bool pendingSucceeded = false;
    QObject::connect(extendedProviders[extendedAlice], &Provider::sourceEvent, &app,
        [&](const QString& type, const QVariantMap&) { pendingStarted |= type == "suggestionsStarted"; });
    registry.callSource(extendedAlice, "suggestions", { { "delay", 10000 } })
        .then([&](QVariantMap) { pendingSettled = pendingSucceeded = true; },
            [&](const std::exception&) { pendingSettled = true; });
    waitUntil([&] { return pendingStarted; }, "optional operation begins");
    QCoro::waitFor(registry.callSource(extendedAlice, "offers", { { "capabilities", QVariantMap {} } }));
    waitUntil([&] { return pendingSettled && !registry.hasCapability(extendedAlice, "speedTest"); },
        "support loss cancels in-flight optional operations");
    require(!pendingSucceeded && !hub.capabilities().testFlag(Provider::SpeedTest)
            && !extendedProviders[extendedAlice]->capabilities().testFlag(Provider::Search)
            && !extendedProviders[extendedAlice]->capabilities().testFlag(Provider::PlaybackReporting)
            && hub.capabilities().testFlag(Provider::Search) && registry.hasCapability(extendedCarol, "suggestions"),
        "support loss hides aggregate controls without changing another account");
    const auto immutable = QCoro::waitFor(registry.callSource(extendedAlice, "state")).value("capabilities").toMap();
    require(
        immutable.value("speedTest").toBool(), "account offers never mutate the source host's package declarations");
    QCoro::waitFor(registry.callSource(extendedCarol, "offers",
        { { "capabilities",
            QVariantMap { { "suggestions", true }, { "speedTest", true }, { "itemActions", true } } } }));
    waitUntil([&] { return registry.hasCapability(extendedCarol, "speedTest"); },
        "new account offers refresh the existing provider");
    require(hub.capabilities().testFlag(Provider::SpeedTest) && !registry.hasCapability(extendedCarol, "itemActions"),
        "account offers cannot grant undeclared capabilities");
    QCoro::waitFor(registry.callSource(
        extendedCarol, "offers", { { "capabilities", QVariantMap { { "speedTest", true }, { "unknown", true } } } }));
    waitUntil([&] { return !registry.hasCapability(extendedCarol, "suggestions"); }, "a new offer map arrives");
    require(registry.hasCapability(extendedCarol, "speedTest") && !registry.hasCapability(extendedCarol, "unknown"),
        "an offer only a newer host knows is ignored and the known ones stand");
    QCoro::waitFor(registry.callSource(extendedCarol, "offers",
        { { "capabilities", QVariantMap { { "suggestions", true }, { "speedTest", true } } } }));
    waitUntil([&] { return registry.hasCapability(extendedCarol, "suggestions"); }, "and replaced in turn");
    for (const QVariant& invalidOffer : { QVariant(QVariantMap { { "suggestions", true }, { "speedTest", 1 } }),
             QVariant(QVariantList {}), QVariant(QStringLiteral("suggestions")), QVariant::fromValue(nullptr) }) {
        QCoro::waitFor(registry.callSource(extendedCarol, "offers", { { "capabilities", invalidOffer } }));
        waitUntil([&] { return !registry.hasCapability(extendedCarol, "suggestions"); },
            "malformed offers withdraw the whole account offer");
        QCoro::waitFor(registry.callSource(extendedCarol, "offers",
            { { "capabilities", QVariantMap { { "suggestions", true }, { "speedTest", true } } } }));
        waitUntil([&] { return registry.hasCapability(extendedCarol, "suggestions"); },
            "a valid replacement offer restores account availability");
    }
    registry.setAccountEnabled(extendedCarol, false);
    require(accountContext->closed() && accountContext->capabilities().isEmpty()
            && !registry.hasCapability(extendedCarol, "suggestions"),
        "stopping a source clears account support and closes its UI");
    for (const QVariant& value : registry.accounts()) {
        const auto row = value.toMap();
        if (row.value("id") == extendedCarol)
            require(row.value("connectionState") == "locked", "set-aside accounts are not reported as failed");
    }
    const QString invalid = registry.finishSetup({},
        { { "module", "fixture.test" }, { "account", "invalid" }, { "label", "Invalid" },
            { "configuration", QVariantMap { { "label", "Invalid" } } } });
    const auto stateOf = [&](const QString& id) {
        for (const QVariant& value : registry.accounts()) {
            const auto row = value.toMap();
            if (row.value("id") == id)
                return row.value("connectionState").toString();
        }
        return QString {};
    };
    registry.useAccount(invalid);
    require(stateOf(invalid) == "starting" && !registry.sourceRunning(invalid)
            && failure(registry.callSource(invalid, "state")) == "source_unavailable",
        "unpublished accounts stay starting and cannot perform account calls");
    waitUntil([&] { return stateOf(invalid) == "failed"; }, "malformed offers fail the account startup");
    require(!extendedProviders.contains(invalid) && registry.capabilities(invalid).isEmpty(),
        "invalid offers never expose a partially authorized source");
    QCoro::waitFor(
        registry.callSource(extendedAlice, "offers", { { "capabilities", QVariantMap { { "suggestions", true } } } }));
    waitUntil([&] { return registry.hasCapability(extendedAlice, "suggestions"); },
        "the existing source can re-offer a feature");
    pendingStarted = pendingSettled = pendingSucceeded = false;
    registry.callSource(extendedAlice, "suggestions", { { "delay", 10000 } })
        .then([&](QVariantMap) { pendingSettled = pendingSucceeded = true; },
            [&](const std::exception&) { pendingSettled = true; });
    waitUntil([&] { return pendingStarted; }, "operation begins before capability replacement");
    QCoro::waitFor(registry.callSource(extendedAlice, "offers", { { "capabilities", QVariantMap {} } }));
    QCoro::waitFor(
        registry.callSource(extendedAlice, "offers", { { "capabilities", QVariantMap { { "suggestions", true } } } }));
    waitUntil([&] { return pendingSettled && registry.hasCapability(extendedAlice, "suggestions"); },
        "withdrawal and immediate regrant settle the original operation");
    require(!pendingSucceeded, "regrant cannot authorize a result from before capability withdrawal");
    pendingStarted = pendingSettled = pendingSucceeded = false;
    registry.callSource(extendedAlice, "suggestions", { { "delay", 10000 } })
        .then([&](QVariantMap) { pendingSettled = pendingSucceeded = true; },
            [&](const std::exception&) { pendingSettled = true; });
    waitUntil([&] { return pendingStarted; }, "generation-owned optional operation begins");
    registry.restartAccount(extendedAlice);
    require(registry.hasCapability(extendedAlice, "suggestions"),
        "preparing a replacement keeps the current account available until commit");
    waitUntil([&] { return pendingSettled && registry.sourceRunning(extendedAlice); },
        "restart cancels old operations and establishes the new generation's offers");
    require(!pendingSucceeded && registry.hasCapability(extendedAlice, "suggestions"),
        "an old result cannot succeed against the restarted account");
    stage("bundled provider upgrade");
    {
        const QString upgradeDirectory = directory.filePath(QStringLiteral("bundle-upgrades"));
        ProviderRegistry upgraded(&database);
        upgraded.setInstallDirectory(upgradeDirectory);
        upgraded.loadModules();
        const QString id = QStringLiteral("spool.jellyfin");
        const QString bundledVersion = upgraded.module(id)->manifest.version;
        QCoro::waitFor(upgraded.install(ProviderFixture::package(id, QStringLiteral("999.0.0"))));
        require(upgraded.module(id)->manifest.version == QStringLiteral("999.0.0")
                && upgraded.module(id)->root.isLocalFile() && upgraded.module(id)->overridesBundled,
            "an independently installed update overrides the bundled provider");
        ProviderRegistry reloaded(&database);
        reloaded.setInstallDirectory(upgradeDirectory);
        reloaded.loadModules();
        require(reloaded.module(id)->manifest.version == QStringLiteral("999.0.0")
                && reloaded.module(id)->root.isLocalFile(),
            "the provider upgrade remains selected on next startup");
        QCoro::waitFor(reloaded.uninstall(id));
        require(reloaded.module(id) && reloaded.module(id)->manifest.version == bundledVersion
                && reloaded.module(id)->bundled && reloaded.module(id)->root.scheme() == QStringLiteral("qrc"),
            "removing the upgrade restores the packaged provider");
    }
    stages = nullptr;
    return 0;
}
