#include "ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestStageWatchdog.h"
#include "TestWait.h"
#include "cache/DatabaseManager.h"
#include "platform/CredentialStore.h"
#include "provider/Provider.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>

#include <functional>
#include <iostream>
#include <optional>

// What the rest of the app is told, and in which order, when an account starts,
// stops, changes hands or goes. Listeners decide from this whether to keep,
// hide or delete what they hold for the account, so the sequences are exact.

using namespace Spool;

namespace {

using ProviderFixture::activationPackage;
using SpoolTests::require;

SpoolTests::StageWatchdog *stages = nullptr;

void waitUntil(const std::function<bool()>& condition, const char *message)
{
    require(SpoolTests::waitForEvent(condition), message);
}

template <typename T> void ignoreFailure(QCoro::Task<T> task)
{
    try {
        QCoro::waitFor(std::move(task));
    } catch (const std::exception&) {
    }
}

QVariantMap row(const ProviderRegistry& registry, const QString& id)
{
    for (const QVariant& value : registry.accounts()) {
        if (value.toMap().value(QStringLiteral("id")) == id)
            return value.toMap();
    }
    return {};
}

QString connectionState(const ProviderRegistry& registry, const QString& id)
{
    return row(registry, id).value(QStringLiteral("connectionState")).toString();
}

// The app's storage across launches.
struct Device {
    explicit Device(const char *scenario, const ProviderPackageContents& package = ProviderFixture::package())
    {
        stages->enter(scenario);
        require(directory.isValid(), "temporary directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "database opens");
        QCoro::waitFor(database.schemaVersionAsync());
        install(package);
    }
    void install(const ProviderPackageContents& package)
    {
        require(ProviderPackage::install(package, installs()).has_value(), "fixture installs");
    }
    QString installs() const
    {
        return directory.filePath(QStringLiteral("providers"));
    }

    QTemporaryDir directory;
    DatabaseManager database;
};

// One launch. The recorder hears the registry before the hub does, so an entry
// the hub causes follows the registry's own.
struct Launch {
    explicit Launch(Device& device)
        : registry(&device.database)
    {
        record();
        hub.emplace(&registry);
        QObject::connect(&*hub, &SourceHub::sourceAvailable, &registry,
            [this](const QString& id) { add(QStringLiteral("sourceAvailable"), id); });
        registry.setInstallDirectory(device.installs());
        registry.loadModules();
        QCoro::waitFor(registry.restore());
    }

    void record()
    {
        const auto listen = [this](auto signal, const char *name) {
            QObject::connect(
                &registry, signal, &registry, [this, name](const QString& id) { add(QLatin1StringView(name), id); });
        };
        QObject::connect(&registry, &ProviderRegistry::sourceStarted, &registry,
            [this](Provider *provider) { add(QStringLiteral("sourceStarted"), provider->id()); });
        listen(&ProviderRegistry::sourceStopped, "sourceStopped");
        listen(&ProviderRegistry::sourceRestarting, "sourceRestarting");
        listen(&ProviderRegistry::accountRemovalStarted, "accountRemovalStarted");
        listen(&ProviderRegistry::accountRemovalFailed, "accountRemovalFailed");
        listen(&ProviderRegistry::accountRemoved, "accountRemoved");
        QObject::connect(&registry, &ProviderRegistry::accountIdentityRevoked, &registry,
            [this](const QString& id, bool restarting) {
                // Playback is stopped from here, and its last report needs the source.
                require(hub->source(id) || !registry.sourceRunning(id), "revocation precedes source detachment");
                add(restarting ? QStringLiteral("accountIdentityRevoked(restarting)")
                               : QStringLiteral("accountIdentityRevoked"),
                    id);
            });
        QObject::connect(&registry, &ProviderRegistry::lastAccountRemoved, &registry,
            [this] { signalLog.append({ {}, QStringLiteral("lastAccountRemoved") }); });
        QObject::connect(&registry, &ProviderRegistry::accountOriginsRemoved, &registry,
            [this](const QList<QUrl>& removed, const QList<QUrl>& kept) {
                signalLog.append({ {},
                    QStringLiteral("accountOriginsRemoved(%1 removed, %2 kept)")
                        .arg(removed.size())
                        .arg(kept.size()) });
            });
    }

    void add(const QString& signal, const QString& id)
    {
        signalLog.append({ id, signal });
    }

    // Signs in as the provider's login screen would.
    QString signIn(const QString& name, const QString& server, QVariantMap configuration = {},
        const QString& module = QStringLiteral("fixture.test"))
    {
        auto *login = qobject_cast<ProviderUiContext *>(registry.beginSetup(module));
        require(login, "sign-in opens");
        if (configuration.contains(QStringLiteral("origin")))
            QCoro::waitFor(registry.allowSetupOrigin(
                login->sourceId(), QUrl(configuration.take(QStringLiteral("origin")).toString())));
        configuration.insert(QStringLiteral("label"), name);
        QString id;
        bool added = false;
        const auto setup = QObject::connect(
            &registry, &ProviderRegistry::accountSetupStarted, [&id](const QString& started) { id = started; });
        const auto addition = QObject::connect(&registry, &ProviderRegistry::accountAdded, [&added] { added = true; });
        login->complete({ { QStringLiteral("account"), QString(name + QLatin1Char('@') + server) },
            { QStringLiteral("group"), server }, { QStringLiteral("label"), name },
            { QStringLiteral("configuration"), configuration } });
        QObject::disconnect(setup);
        require(!id.isEmpty(), "sign-in is admitted");
        names.insert(id, name);
        waitUntil([&] { return added; }, "the new account starts");
        QObject::disconnect(addition);
        waitUntil([&] { return registry.accountSaved(id); }, "the new account is saved");
        return id;
    }

    void expectSignals(const QStringList& expected, const char *message)
    {
        QStringList actual;
        for (const auto& [id, signal] : std::as_const(signalLog))
            actual.append(id.isEmpty() ? signal : signal + QLatin1Char(' ') + names.value(id, id));
        expect(actual, expected, message);
        signalLog.clear();
    }

    static void expect(const QStringList& actual, const QStringList& expected, const char *message)
    {
        if (actual != expected)
            std::cerr << "expected:\n  " << qPrintable(expected.join(QStringLiteral("\n  "))) << "\nactual:\n  "
                      << qPrintable(actual.join(QStringLiteral("\n  "))) << '\n';
        require(actual == expected, message);
    }

    // Before the registry, which still stops its sources while it is destroyed.
    QHash<QString, QString> names;
    QList<QPair<QString, QString>> signalLog;
    ProviderRegistry registry;
    std::optional<SourceHub> hub;
};

void launchAndSignIn()
{
    Device device("launch and sign-in");
    QString alice;
    QString bob;
    {
        Launch app(device);
        app.expectSignals({}, "a launch without accounts says nothing");
        bob = app.signIn("bob", "server-1");
        app.expectSignals({ "sourceStarted bob", "sourceAvailable bob", "sourceAvailable bob" }, "a first sign-in");
        alice = app.signIn("alice", "server-1");
        app.expectSignals({ "accountIdentityRevoked(restarting) bob", "sourceStopped bob", "sourceStarted alice",
                              "sourceAvailable alice", "sourceAvailable alice" },
            "signing in as another user of the server");
        app.registry.useAccount(bob);
        waitUntil([&] { return app.registry.sourceRunning(bob); }, "bob is chosen");
        app.expectSignals({ "accountIdentityRevoked(restarting) alice", "sourceStopped alice", "sourceStarted bob",
                              "sourceAvailable bob", "sourceAvailable bob" },
            "switching viewer on one server");
        app.registry.useAccount(alice);
        waitUntil([&] { return app.registry.sourceRunning(alice); }, "alice is chosen");
    }
    Launch app(device);
    app.names = { { alice, "alice" }, { bob, "bob" } };
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "the last viewer starts");
    app.expectSignals({ "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" },
        "a launch starts the viewer in use and says nothing of the other");
}

void updatedSource()
{
    {
        Device device("source update");
        Launch app(device);
        const auto alice = app.signIn("alice", "server-1");
        app.signalLog.clear();
        QCoro::waitFor(app.registry.install(ProviderFixture::package("fixture.test", "1.1.0")));
        waitUntil([&] { return app.registry.sourceRunning(alice); }, "the account restarts");
        app.expectSignals({ "sourceRestarting alice", "sourceStopped alice", "sourceStarted alice",
                              "sourceAvailable alice", "sourceAvailable alice" },
            "a source update");
        app.registry.restartAccount(alice, { { "token", "new" } });
        waitUntil([&] { return !row(app.registry, alice).value("pending").toBool(); }, "the restart settles");
        app.expectSignals(
            { "sourceStopped alice", "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" },
            "new configuration replaces the source in place");
        app.registry.restartAccount(alice, { { "describeFailure", "network_error" } });
        waitUntil([&] { return !row(app.registry, alice).value("pending").toBool(); }, "the restart settles");
        app.expectSignals({ "sourceAvailable alice" }, "a replacement that does not start leaves the old source");
    }
    Device device("source update with activation", activationPackage());
    Launch app(device);
    const auto open
        = app.signIn("open", "server-1", { { "identity", "open" }, { "unprotected", true } }, "fixture.activation");
    app.signalLog.clear();
    QCoro::waitFor(app.registry.install(activationPackage("fixture.activation", "1.1.0")));
    waitUntil([&] { return app.registry.sourceRunning(open); }, "the account restarts");
    app.expectSignals({ "sourceRestarting open", "accountIdentityRevoked(restarting) open", "sourceStopped open",
                          "sourceStarted open", "sourceAvailable open", "sourceAvailable open" },
        "a source update revokes a viewer who may need to prove who they are");
    const auto locked = app.signIn("locked", "server-1", { { "identity", "locked" } }, "fixture.activation");
    app.expectSignals({ "accountIdentityRevoked(restarting) open", "sourceStopped open", "sourceStarted locked",
                          "sourceAvailable locked", "sourceAvailable locked" },
        "another identity");
    QCoro::waitFor(app.registry.install(activationPackage("fixture.activation", "1.2.0")));
    waitUntil([&] { return connectionState(app.registry, locked) == "locked"; }, "the viewer waits for a PIN");
    app.expectSignals(
        { "sourceRestarting locked", "accountIdentityRevoked(restarting) locked", "sourceStopped locked" },
        "a source update locks a protected viewer");
    app.registry.setAccountEnabled(locked, false);
    app.expectSignals({ "accountIdentityRevoked(restarting) locked" }, "turning off a viewer who is locked");
}

void interruptedSource()
{
    {
        Device device("interrupted source");
        Launch app(device);
        app.signIn("bob", "server-1");
        const auto alice = app.signIn("alice", "server-1");
        app.signalLog.clear();
        ignoreFailure(app.registry.callSource(alice, "spin"));
        waitUntil([&] { return !app.registry.sourceRunning(alice); }, "the watchdog stops the source");
        app.expectSignals({ "sourceRestarting alice", "sourceStopped alice" }, "an interrupted source");
        app.registry.retryAccount(alice);
        waitUntil([&] { return app.registry.sourceRunning(alice); }, "a retry starts it again");
        app.expectSignals({ "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" }, "a retry");
    }
    Device device("interrupted source with activation", activationPackage());
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1", { { "identity", "alice" } }, "fixture.activation");
    app.signalLog.clear();
    ignoreFailure(app.registry.callSource(alice, "hang"));
    waitUntil([&] { return !app.registry.sourceRunning(alice); }, "the watchdog stops the source");
    app.expectSignals({ "sourceRestarting alice", "accountIdentityRevoked(restarting) alice", "sourceStopped alice" },
        "an interrupted source of a protected viewer");
}

void turnedOff()
{
    Device device("turning an account off and on");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1");
    app.signalLog.clear();
    app.registry.setAccountEnabled(alice, false);
    app.expectSignals({ "accountIdentityRevoked(restarting) alice", "sourceStopped alice" }, "turning off");
    app.registry.setAccountEnabled(alice, false);
    app.expectSignals({}, "turning off twice");
    app.registry.setAccountEnabled(alice, true);
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "it starts again");
    app.expectSignals({ "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" }, "turning on");
    const auto offline = app.registry.finishSetup({},
        { { "module", "fixture.test" }, { "account", "offline" }, { "group", "server-2" }, { "label", "offline" },
            { "configuration", QVariantMap { { "describeFailure", "network_error" } } } });
    waitUntil([&] { return connectionState(app.registry, offline) == "failed"; }, "its server does not answer");
    app.expectSignals({}, "a sign-in that never opens");
}

void abandonedStart()
{
    Device device("starts that are given up");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1");
    app.signalLog.clear();
    const QVariantMap never { { "describeDelay", 60000 } };
    const auto open = [&] {
        const auto id = app.registry.finishSetup({},
            { { "module", "fixture.test" }, { "account", "bob" }, { "group", "server-1" }, { "label", "bob" },
                { "configuration", never } });
        app.names.insert(id, "bob");
        require(row(app.registry, id).value("pending").toBool(), "bob is opening");
        return id;
    };
    const auto bob = open();
    app.registry.cancelActivation(bob);
    app.expectSignals({}, "backing out of a sign-in");
    open();
    app.registry.setAccountEnabled(bob, false);
    app.expectSignals({}, "turning off a viewer who is still opening");
    open();
    app.registry.useAccount(alice);
    app.expectSignals({}, "staying with the viewer in use gives up the other");
    app.registry.restartAccount(alice, never);
    app.registry.cancelActivation(alice);
    app.expectSignals({ "sourceAvailable alice" }, "giving up a restart leaves the source running");
    app.registry.restartAccount(alice, never);
    app.registry.setAccountEnabled(alice, false);
    app.expectSignals(
        { "accountIdentityRevoked(restarting) alice", "sourceStopped alice" }, "turning off during a restart");
    app.registry.setAccountEnabled(alice, true);
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "alice starts again");
    app.registry.restartAccount(alice, never);
    app.signalLog.clear();
    QCoro::waitFor(app.registry.install(ProviderFixture::package("fixture.test", "1.1.0")));
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "the updated source starts");
    app.expectSignals({ "sourceAvailable alice", "sourceRestarting alice", "sourceStopped alice", "sourceStarted alice",
                          "sourceAvailable alice", "sourceAvailable alice" },
        "a source update during a restart");
    app.registry.restartAccount(alice, never);
    app.registry.removeAccount(alice);
    waitUntil([&] { return row(app.registry, alice).isEmpty(); }, "alice goes");
    app.expectSignals({ "accountRemovalStarted alice", "accountIdentityRevoked alice", "sourceStopped alice",
                          "accountRemoved alice" },
        "removing an account during a restart");
}

void askedAtLaunch()
{
    Device device("a set that asks who is watching");
    QString alice;
    QString bob;
    {
        Launch app(device);
        alice = app.signIn("alice", "server-1");
        bob = app.signIn("bob", "server-1");
        require(app.registry.setStartupChoice(bob, "ask"), "the server asks at launch");
    }
    Launch app(device);
    app.names = { { alice, "alice" }, { bob, "bob" } };
    app.expectSignals({}, "nobody starts before the viewer is chosen");
    app.registry.useAccount(alice);
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "alice is chosen");
    app.expectSignals(
        { "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" }, "choosing who is watching");
}

void changedViewer()
{
    Device device("switching identity across servers", activationPackage());
    Launch app(device);
    const auto module = QStringLiteral("fixture.activation");
    const QVariantMap a { { "identity", "a" }, { "unprotected", true } };
    const QVariantMap b { { "identity", "b" }, { "unprotected", true } };
    const auto a1 = app.signIn("a1", "server-1", a, module);
    const auto a2 = app.signIn("a2", "server-2", a, module);
    app.expectSignals({ "sourceStarted a1", "sourceAvailable a1", "sourceAvailable a1", "sourceStarted a2",
                          "sourceAvailable a2", "sourceAvailable a2" },
        "one person on two servers");
    const auto b1 = app.signIn("b1", "server-1", b, module);
    app.expectSignals(
        { "accountIdentityRevoked(restarting) a1", "accountIdentityRevoked(restarting) a2", "sourceStopped a1",
            "sourceStopped a2", "sourceStarted b1", "sourceAvailable b1", "sourceAvailable b1" },
        "another identity sets the first aside everywhere");
    app.registry.useAccount(a1);
    waitUntil([&] { return app.registry.sourceRunning(a1) && app.registry.sourceRunning(a2); }, "both servers start");
    app.expectSignals(
        { "accountIdentityRevoked(restarting) b1", "sourceStopped b1", "sourceStarted a1", "sourceAvailable a1",
            "sourceAvailable a1", "sourceStarted a2", "sourceAvailable a2", "sourceAvailable a2" },
        "switching back brings the other server along");
    require(!app.registry.sourceRunning(b1), "one identity is in use");
}

void expiredSignIn()
{
    Device device("expired sign-in");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1");
    app.signalLog.clear();
    ignoreFailure(app.registry.callSource(alice, "unreachable"));
    app.expectSignals({}, "a server that stops answering");
    ignoreFailure(app.registry.callSource(alice, "libraries"));
    app.expectSignals({ "sourceAvailable alice" }, "a server that answers again");
    ignoreFailure(app.registry.callSource(alice, "expired"));
    app.expectSignals({}, "an expired sign-in");
    require(app.signIn("alice", "server-1") == alice, "the same account signs in again");
    app.expectSignals(
        { "sourceStopped alice", "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" },
        "signing in again");
}

void removedAccount()
{
    Device device("removing accounts");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1", { { "origin", "http://127.0.0.1:9" } });
    const auto bob = app.signIn("bob", "server-1");
    const auto carol = app.signIn("carol", "server-2");
    app.signalLog.clear();
    const auto execute = [&](const QString& sql) {
        {
            auto state = QSqlDatabase::addDatabase("QSQLITE", "state");
            state.setDatabaseName(device.directory.filePath("state.sqlite"));
            require(state.open(), "state database opens");
            QSqlQuery query(state);
            require(query.exec(sql), "statement runs");
        }
        QSqlDatabase::removeDatabase("state");
    };
    execute("CREATE TRIGGER refuse BEFORE UPDATE ON kv WHEN new.key = 'providers/accounts/2' "
            "BEGIN SELECT RAISE(ABORT, 'refused'); END");
    app.registry.removeAccount(carol);
    app.expectSignals({ "accountRemovalStarted carol" }, "a removal hides the account at once");
    waitUntil([&] { return !app.registry.removingAccount(carol); }, "the removal is refused");
    app.expectSignals({ "sourceAvailable carol", "accountRemovalFailed carol" },
        "a removal that cannot be saved gives the account back");
    execute("DROP TRIGGER refuse");
    app.registry.removeAccount(carol);
    waitUntil([&] { return row(app.registry, carol).isEmpty(); }, "the running account goes");
    app.expectSignals({ "accountRemovalStarted carol", "accountIdentityRevoked carol", "sourceStopped carol",
                          "accountRemoved carol" },
        "removing a running account");
    // An earlier sign-in of the same viewer, named only in a damaged copy.
    const QString earlier = QStringLiteral("89abcdef-0000-4000-8000-000000000001");
    app.names.insert(earlier, "earlier");
    device.database.saveSetting("providers/accounts/2/invalid/copy",
        QStringLiteral(R"({"accounts":[{"id":"%1","key":"alice@server-1","module":"fixture.test"}]})").arg(earlier));
    app.registry.removeAccount(alice);
    waitUntil([&] { return row(app.registry, alice).isEmpty(); }, "the set-aside account goes");
    app.expectSignals({ "accountRemovalStarted alice", "accountIdentityRevoked alice", "accountRemoved alice",
                          "accountRemoved earlier", "accountOriginsRemoved(1 removed, 0 kept)" },
        "removing a viewer who was set aside, and their earlier sign-in");
    app.registry.removeAccount(bob);
    waitUntil([&] { return row(app.registry, bob).isEmpty(); }, "the last account goes");
    app.expectSignals({ "accountRemovalStarted bob", "accountIdentityRevoked bob", "sourceStopped bob",
                          "accountRemoved bob", "lastAccountRemoved" },
        "removing the last account");
}

void uninstalledSource()
{
    Device device("uninstalling a source");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1");
    const auto bob = app.signIn("bob", "server-1");
    app.signalLog.clear();
    QCoro::waitFor(app.registry.uninstall("fixture.test"));
    require(app.registry.keptAccountIds().isEmpty(), "its accounts go with it");
    app.expectSignals({ "accountRemovalStarted alice", "accountRemovalStarted bob", "accountIdentityRevoked alice",
                          "accountRemoved alice", "accountIdentityRevoked bob", "sourceStopped bob",
                          "accountRemoved bob", "lastAccountRemoved" },
        "uninstalling a source");
}

void missingSource()
{
    Device device("a source that is missing at launch");
    QString alice;
    QString carol;
    {
        Launch app(device);
        alice = app.signIn("alice", "server-1");
        carol = app.signIn("carol", "server-2");
    }
    require(QDir(device.installs()).removeRecursively(), "the source is gone");
    Launch app(device);
    app.names = { { alice, "alice" }, { carol, "carol" } };
    require(app.registry.waitingAccounts().size() == 2, "its accounts wait");
    app.expectSignals({}, "accounts whose source is missing");
    app.registry.removeAccount(carol);
    waitUntil([&] { return !app.registry.keptAccountIds().contains(carol); }, "a waiting account can go");
    app.expectSignals({ "accountRemovalStarted carol", "accountIdentityRevoked carol", "accountRemoved carol" },
        "removing a waiting account");
    QCoro::waitFor(app.registry.install(ProviderFixture::package()));
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "the account starts once the source is back");
    app.expectSignals(
        { "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" }, "the source comes back");
}

// Each phase, with what the pages are told of the account in it.
void phases()
{
    const auto stands = [](const ProviderRegistry& registry, const QString& id, AccountPhase phase,
                            const QVariantMap& expected, const char *message) {
        const auto actual = row(registry, id);
        bool matches = registry.phase(id) == phase && actual.isEmpty() == expected.isEmpty();
        for (auto it = expected.cbegin(); it != expected.cend(); ++it)
            matches &= actual.value(it.key()) == it.value();
        require(matches, message);
    };
    const auto shown = [](const char *state, bool pending = false, bool locked = false, bool needsSignIn = false,
                           bool removing = false) {
        return QVariantMap { { "connectionState", state }, { "pending", pending }, { "locked", locked },
            { "needsSignIn", needsSignIn }, { "removing", removing } };
    };
    Device device("phases");
    QString alice;
    QString carol;
    QString dave;
    {
        Launch app(device);
        auto& registry = app.registry;
        alice = app.signIn("alice", "server-1");
        const auto bob = app.signIn("bob", "server-1");
        carol = app.signIn("carol", "server-2");
        dave = app.signIn("dave", "server-3");
        stands(registry, "nobody", AccountPhase::Gone, {}, "an unknown ID is no account");
        stands(registry, bob, AccountPhase::Running, shown("active"), "the viewer in use");
        stands(registry, alice, AccountPhase::Off, shown("locked"), "a viewer who was set aside is not locked");
        ignoreFailure(registry.callSource(carol, "unreachable"));
        stands(registry, carol, AccountPhase::Failed, shown("failed"), "a source that lost its server");
        ignoreFailure(registry.callSource(carol, "expired"));
        stands(registry, carol, AccountPhase::NeedsSignIn, shown("failed", false, false, true), "a refused sign-in");
        registry.restartAccount(carol, { { "describeDelay", 60000 } });
        stands(registry, carol, AccountPhase::Starting, shown("starting", true, false, true),
            "trying again does not clear a refused sign-in");
        registry.cancelActivation(carol);
        stands(registry, carol, AccountPhase::NeedsSignIn, shown("failed", false, false, true), "nor does giving up");
        registry.removeAccount(bob);
        stands(registry, bob, AccountPhase::Removing, shown("active", false, false, false, true),
            "an account being removed keeps its connection state");
        waitUntil([&] { return row(registry, bob).isEmpty(); }, "the removal is saved");
        stands(registry, bob, AccountPhase::Gone, {}, "a removed account");
        ignoreFailure(registry.callSource(dave, "spin"));
        waitUntil([&] { return !registry.sourceRunning(dave); }, "the watchdog stops the source");
        stands(registry, alice, AccountPhase::Failed, shown("failed"), "a stopped source fails its other accounts too");
        require(registry.setStartupChoice(alice, "ask"), "alice's server asks who is watching");
    }
    CredentialStore::remove(carol);
    {
        ProviderRegistry registry(&device.database);
        registry.setInstallDirectory(device.installs());
        registry.loadModules();
        QObject::connect(&registry, &ProviderRegistry::restoredChanged, &registry, [&] {
            stands(
                registry, dave, AccountPhase::Starting, shown("starting"), "an account about to open is not pending");
        });
        QCoro::waitFor(registry.restore());
        stands(registry, alice, AccountPhase::Choosing, shown("choose"), "a set that asks");
        stands(
            registry, carol, AccountPhase::NeedsSignIn, shown("failed", false, false, true), "unreadable credentials");
    }
    require(QDir(device.installs()).removeRecursively(), "the source is gone");
    {
        Launch app(device);
        stands(app.registry, dave, AccountPhase::Waiting, {}, "an account without its source is not listed");
    }
    Device locking("phases of a protected viewer", activationPackage());
    Launch app(locking);
    const auto erin = app.signIn("erin", "server-1", { { "identity", "erin" } }, "fixture.activation");
    QCoro::waitFor(app.registry.install(activationPackage("fixture.activation", "1.1.0")));
    waitUntil([&] { return !row(app.registry, erin).value("pending").toBool(); }, "the update settles");
    stands(
        app.registry, erin, AccountPhase::Locked, shown("locked", false, true), "a viewer who needs a PIN is locked");
}

} // namespace

SPOOL_TEST_MAIN("account-transitions")
{
    QCoreApplication app(argc, argv);
    SpoolTests::StageWatchdog watchdog("account-transitions");
    stages = &watchdog;
    launchAndSignIn();
    updatedSource();
    interruptedSource();
    turnedOff();
    abandonedStart();
    askedAtLaunch();
    changedViewer();
    expiredSignIn();
    removedAccount();
    uninstalledSource();
    missingSource();
    phases();
    return 0;
}
