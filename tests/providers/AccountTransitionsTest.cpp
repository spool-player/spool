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
#include "providers/local/LocalProvider.h"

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

// In the order of their enums.
QString nameOf(AccountPhase phase)
{
    static const QStringList names { "Waiting", "Off", "Choosing", "Locked", "Starting", "Running", "Failed",
        "NeedsSignIn", "Removing", "Gone" };
    return names.at(int(phase));
}

QString nameOf(AccountData data)
{
    static const QStringList names { "Keep", "Hold", "Hide", "Suspend", "Forget" };
    return names.at(int(data));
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
    // `first` may connect listeners that hear everything before the recorder.
    explicit Launch(Device& device, const std::function<void(ProviderRegistry&)>& first = {})
        : registry(&device.database)
    {
        if (first)
            first(registry);
        record();
        hub.emplace(&registry);
        QObject::connect(&*hub, &SourceHub::sourceAvailable, &registry,
            [this](const QString& id) { add(QStringLiteral("sourceAvailable"), id); });
        registry.setInstallDirectory(device.installs());
        registry.loadModules();
        QCoro::waitFor(registry.restore());
    }
    ~Launch()
    {
        closing = true;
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
        QObject::connect(&registry, &ProviderRegistry::sourceStopped, &registry, [this](const QString& id) {
            // Listeners stop playback when they suspend or forget an account,
            // and its last report needs the source.
            require(
                closing || (phases.value(id) != AccountPhase::Running && phases.value(id) != AccountPhase::Removing),
                "an account's listeners are told before its source goes");
        });
        listen(&ProviderRegistry::accountRemoved, "accountRemoved");
        QObject::connect(
            &registry, &ProviderRegistry::accountChanged, &registry, [this](const AccountTransition& change) {
                const auto& id = change.accountId;
                require(
                    change.from == phases.value(id, AccountPhase::Gone), "each transition starts where the last ended");
                require(change.to == registry.phase(id), "a transition says where the account stands");
                // Playback is stopped from here, and its last report needs the source.
                require(change.data < AccountData::Suspend || hub->source(id) || !registry.sourceRunning(id),
                    "revocation precedes source detachment");
                phases.insert(id, change.to);
                transitionLog.append({ id, change });
                addRequest(change);
            });
        QObject::connect(&registry, &ProviderRegistry::lastAccountRemoved, &registry,
            [this] { signalLog.append({ {}, QStringLiteral("lastAccountRemoved") }); });
        QObject::connect(&registry, &ProviderRegistry::accountOriginsRemoving, &registry,
            [this](const QList<QUrl>& removed, const QList<QUrl>& kept) {
                signalLog.append({ {},
                    QStringLiteral("accountOriginsRemoving(%1 removed, %2 kept)")
                        .arg(removed.size())
                        .arg(kept.size()) });
            });
    }

    void add(const QString& signal, const QString& id)
    {
        signalLog.append({ id, signal });
    }

    // What a transition asks of its listeners, by the names of the signals that
    // once asked for it, so that the log shows it between the other signals.
    void addRequest(const AccountTransition& change)
    {
        const auto& id = change.accountId;
        const bool replaced = change.to == AccountPhase::Starting || change.to == AccountPhase::Failed;
        if (change.from == AccountPhase::Removing && change.to != AccountPhase::Gone)
            add(QStringLiteral("accountRemovalFailed"), id);
        if (change.data == AccountData::Hold || (change.data == AccountData::Suspend && replaced))
            add(QStringLiteral("sourceRestarting"), id);
        if (change.data == AccountData::Hide)
            add(QStringLiteral("accountRemovalStarted"), id);
        else if (change.data == AccountData::Suspend)
            add(QStringLiteral("accountIdentityRevoked(restarting)"), id);
        else if (change.data == AccountData::Forget)
            add(QStringLiteral("accountIdentityRevoked"), id);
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

    void clear()
    {
        signalLog.clear();
        transitionLog.clear();
    }

    void expectSignals(const QStringList& expected, const char *message)
    {
        QStringList actual;
        for (const auto& [id, signal] : std::as_const(signalLog))
            actual.append(id.isEmpty() ? signal : signal + QLatin1Char(' ') + names.value(id, id));
        expect(actual, expected, message);
        signalLog.clear();
    }

    void expectTransitions(const QStringList& expected, const char *message)
    {
        QStringList actual;
        for (const auto& [id, change] : std::as_const(transitionLog)) {
            QString entry
                = QStringLiteral("%1: %2 > %3").arg(names.value(id, id), nameOf(change.from), nameOf(change.to));
            if (change.data != AccountData::Keep)
                entry += QStringLiteral(", ") + nameOf(change.data);
            actual.append(entry);
        }
        expect(actual, expected, message);
        transitionLog.clear();
        for (const QString& id : registry.keptAccountIds())
            require(registry.phase(id) == phases.value(id, AccountPhase::Gone), "no account moves unannounced");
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
    QList<QPair<QString, AccountTransition>> transitionLog;
    QHash<QString, AccountPhase> phases;
    bool closing = false;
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
        app.expectTransitions({}, "a launch without accounts says nothing");
        bob = app.signIn("bob", "server-1");
        app.expectSignals({ "sourceStarted bob", "sourceAvailable bob", "sourceAvailable bob" }, "a first sign-in");
        app.expectTransitions(
            { "bob: Gone > Off", "bob: Off > Starting", "bob: Starting > Running" }, "a first sign-in");
        alice = app.signIn("alice", "server-1");
        app.expectSignals({ "accountIdentityRevoked(restarting) bob", "sourceStopped bob", "sourceStarted alice",
                              "sourceAvailable alice", "sourceAvailable alice" },
            "signing in as another user of the server");
        app.expectTransitions({ "alice: Gone > Off", "alice: Off > Starting", "bob: Running > Off, Suspend",
                                  "alice: Starting > Running" },
            "signing in as another user of the server");
        app.registry.useAccount(bob);
        waitUntil([&] { return app.registry.sourceRunning(bob); }, "bob is chosen");
        app.expectSignals({ "accountIdentityRevoked(restarting) alice", "sourceStopped alice", "sourceStarted bob",
                              "sourceAvailable bob", "sourceAvailable bob" },
            "switching viewer on one server");
        app.expectTransitions({ "bob: Off > Starting", "alice: Running > Off, Suspend", "bob: Starting > Running" },
            "switching viewer on one server");
        app.registry.useAccount(alice);
        waitUntil([&] { return app.registry.sourceRunning(alice); }, "alice is chosen");
    }
    Launch app(device);
    app.names = { { alice, "alice" }, { bob, "bob" } };
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "the last viewer starts");
    app.expectSignals({ "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" },
        "a launch starts the viewer in use and says nothing of the other");
    app.expectTransitions({ "bob: Gone > Off", "alice: Gone > Starting", "alice: Starting > Running" },
        "a launch starts the viewer in use and says nothing of the other");
}

void updatedSource()
{
    {
        Device device("source update");
        Launch app(device);
        const auto alice = app.signIn("alice", "server-1");
        app.clear();
        QCoro::waitFor(app.registry.install(ProviderFixture::package("fixture.test", "1.1.0")));
        waitUntil([&] { return app.registry.sourceRunning(alice); }, "the account restarts");
        app.expectSignals({ "sourceRestarting alice", "sourceStopped alice", "sourceStarted alice",
                              "sourceAvailable alice", "sourceAvailable alice" },
            "a source update");
        app.expectTransitions({ "alice: Running > Starting, Hold", "alice: Starting > Running" }, "a source update");
        app.registry.restartAccount(alice, { { "token", "new" } });
        waitUntil([&] { return !row(app.registry, alice).value("pending").toBool(); }, "the restart settles");
        app.expectSignals(
            { "sourceStopped alice", "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" },
            "new configuration replaces the source in place");
        app.expectTransitions({ "alice: Running > Starting", "alice: Starting > Running" },
            "new configuration replaces the source in place");
        app.registry.restartAccount(alice, { { "describeFailure", "network_error" } });
        waitUntil([&] { return !row(app.registry, alice).value("pending").toBool(); }, "the restart settles");
        app.expectSignals({ "sourceAvailable alice" }, "a replacement that does not start leaves the old source");
        app.expectTransitions({ "alice: Running > Starting", "alice: Starting > Running" },
            "a replacement that does not start leaves the old source");
    }
    Device device("source update with activation", activationPackage());
    Launch app(device);
    const auto open
        = app.signIn("open", "server-1", { { "identity", "open" }, { "unprotected", true } }, "fixture.activation");
    app.clear();
    QCoro::waitFor(app.registry.install(activationPackage("fixture.activation", "1.1.0")));
    waitUntil([&] { return app.registry.sourceRunning(open); }, "the account restarts");
    app.expectSignals({ "sourceRestarting open", "accountIdentityRevoked(restarting) open", "sourceStopped open",
                          "sourceStarted open", "sourceAvailable open", "sourceAvailable open" },
        "a source update revokes a viewer who may need to prove who they are");
    app.expectTransitions({ "open: Running > Starting, Suspend", "open: Starting > Running" },
        "a source update revokes a viewer who may need to prove who they are");
    const auto locked = app.signIn("locked", "server-1", { { "identity", "locked" } }, "fixture.activation");
    app.expectSignals({ "accountIdentityRevoked(restarting) open", "sourceStopped open", "sourceStarted locked",
                          "sourceAvailable locked", "sourceAvailable locked" },
        "another identity");
    app.expectTransitions({ "locked: Gone > Off", "locked: Off > Starting", "open: Running > Off, Suspend",
                              "locked: Starting > Running" },
        "another identity");
    QCoro::waitFor(app.registry.install(activationPackage("fixture.activation", "1.2.0")));
    waitUntil([&] { return connectionState(app.registry, locked) == "locked"; }, "the viewer waits for a PIN");
    app.expectSignals(
        { "sourceRestarting locked", "accountIdentityRevoked(restarting) locked", "sourceStopped locked" },
        "a source update locks a protected viewer");
    app.expectTransitions({ "locked: Running > Starting, Suspend", "locked: Starting > Locked" },
        "a source update locks a protected viewer");
    app.registry.setAccountEnabled(locked, false);
    app.expectSignals({ "accountIdentityRevoked(restarting) locked" }, "turning off a viewer who is locked");
    app.expectTransitions({ "locked: Locked > Locked, Suspend" }, "turning off a viewer who is locked");
}

void interruptedSource()
{
    {
        Device device("interrupted source");
        Launch app(device);
        app.signIn("bob", "server-1");
        const auto alice = app.signIn("alice", "server-1");
        app.clear();
        ignoreFailure(app.registry.callSource(alice, "spin"));
        waitUntil([&] { return !app.registry.sourceRunning(alice); }, "the watchdog stops the source");
        app.expectSignals({ "sourceRestarting alice", "sourceStopped alice" }, "an interrupted source");
        app.expectTransitions({ "alice: Running > Failed, Hold", "bob: Off > Failed" }, "an interrupted source");
        app.registry.retryAccount(alice);
        waitUntil([&] { return app.registry.sourceRunning(alice); }, "a retry starts it again");
        app.expectSignals({ "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" }, "a retry");
        app.expectTransitions(
            { "bob: Failed > Off", "alice: Failed > Starting", "alice: Starting > Running" }, "a retry");
    }
    Device device("interrupted source with activation", activationPackage());
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1", { { "identity", "alice" } }, "fixture.activation");
    app.clear();
    ignoreFailure(app.registry.callSource(alice, "hang"));
    waitUntil([&] { return !app.registry.sourceRunning(alice); }, "the watchdog stops the source");
    app.expectSignals({ "sourceRestarting alice", "accountIdentityRevoked(restarting) alice", "sourceStopped alice" },
        "an interrupted source of a protected viewer");
    app.expectTransitions({ "alice: Running > Failed, Suspend" }, "an interrupted source of a protected viewer");
}

void turnedOff()
{
    Device device("turning an account off and on");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1");
    app.clear();
    app.registry.setAccountEnabled(alice, false);
    app.expectSignals({ "accountIdentityRevoked(restarting) alice", "sourceStopped alice" }, "turning off");
    app.expectTransitions({ "alice: Running > Off, Suspend" }, "turning off");
    app.registry.setAccountEnabled(alice, false);
    app.expectSignals({}, "turning off twice");
    app.expectTransitions({}, "turning off twice");
    app.registry.setAccountEnabled(alice, true);
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "it starts again");
    app.expectSignals({ "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" }, "turning on");
    app.expectTransitions({ "alice: Off > Starting", "alice: Starting > Running" }, "turning on");
    const auto offline = app.registry.finishSetup({},
        { { "module", "fixture.test" }, { "account", "offline" }, { "group", "server-2" }, { "label", "offline" },
            { "configuration", QVariantMap { { "describeFailure", "network_error" } } } });
    app.names.insert(offline, "offline");
    waitUntil([&] { return connectionState(app.registry, offline) == "failed"; }, "its server does not answer");
    app.expectSignals({}, "a sign-in that never opens");
    app.expectTransitions({ "offline: Gone > Off", "offline: Off > Starting", "offline: Starting > Failed" },
        "a sign-in that never opens");
}

void abandonedStart()
{
    Device device("starts that are given up");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1");
    app.clear();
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
    app.expectTransitions(
        { "bob: Gone > Off", "bob: Off > Starting", "bob: Starting > Off" }, "backing out of a sign-in");
    open();
    app.registry.setAccountEnabled(bob, false);
    app.expectSignals({}, "turning off a viewer who is still opening");
    app.expectTransitions(
        { "bob: Off > Starting", "bob: Starting > Off" }, "turning off a viewer who is still opening");
    open();
    app.registry.useAccount(alice);
    app.expectSignals({}, "staying with the viewer in use gives up the other");
    app.expectTransitions(
        { "bob: Off > Starting", "bob: Starting > Off" }, "staying with the viewer in use gives up the other");
    app.registry.restartAccount(alice, never);
    app.registry.cancelActivation(alice);
    app.expectSignals({ "sourceAvailable alice" }, "giving up a restart leaves the source running");
    app.expectTransitions(
        { "alice: Running > Starting", "alice: Starting > Running" }, "giving up a restart leaves the source running");
    app.registry.restartAccount(alice, never);
    app.registry.setAccountEnabled(alice, false);
    app.expectSignals(
        { "accountIdentityRevoked(restarting) alice", "sourceStopped alice" }, "turning off during a restart");
    app.expectTransitions(
        { "alice: Running > Starting", "alice: Starting > Off, Suspend" }, "turning off during a restart");
    app.registry.setAccountEnabled(alice, true);
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "alice starts again");
    app.registry.restartAccount(alice, never);
    app.clear();
    QCoro::waitFor(app.registry.install(ProviderFixture::package("fixture.test", "1.1.0")));
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "the updated source starts");
    app.expectSignals({ "sourceAvailable alice", "sourceRestarting alice", "sourceStopped alice", "sourceStarted alice",
                          "sourceAvailable alice", "sourceAvailable alice" },
        "a source update during a restart");
    app.expectTransitions(
        { "alice: Starting > Starting, Hold", "alice: Starting > Running" }, "a source update during a restart");
    app.registry.restartAccount(alice, never);
    app.registry.removeAccount(alice);
    waitUntil([&] { return row(app.registry, alice).isEmpty(); }, "alice goes");
    app.expectSignals({ "accountRemovalStarted alice", "accountIdentityRevoked alice", "sourceStopped alice",
                          "accountRemoved alice" },
        "removing an account during a restart");
    app.expectTransitions(
        { "alice: Running > Starting", "alice: Starting > Removing, Hide", "alice: Removing > Gone, Forget" },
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
    app.expectTransitions(
        { "alice: Gone > Choosing", "bob: Gone > Choosing" }, "nobody starts before the viewer is chosen");
    app.registry.useAccount(alice);
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "alice is chosen");
    app.expectSignals(
        { "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" }, "choosing who is watching");
    app.expectTransitions({ "alice: Choosing > Starting", "bob: Choosing > Off", "alice: Starting > Running" },
        "choosing who is watching");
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
    app.expectTransitions({ "a1: Gone > Off", "a1: Off > Starting", "a1: Starting > Running", "a2: Gone > Off",
                              "a2: Off > Starting", "a2: Starting > Running" },
        "one person on two servers");
    const auto b1 = app.signIn("b1", "server-1", b, module);
    app.expectSignals(
        { "accountIdentityRevoked(restarting) a1", "accountIdentityRevoked(restarting) a2", "sourceStopped a1",
            "sourceStopped a2", "sourceStarted b1", "sourceAvailable b1", "sourceAvailable b1" },
        "another identity sets the first aside everywhere");
    app.expectTransitions({ "b1: Gone > Off", "b1: Off > Starting", "a1: Running > Off, Suspend",
                              "a2: Running > Off, Suspend", "b1: Starting > Running" },
        "another identity sets the first aside everywhere");
    app.registry.useAccount(a1);
    waitUntil([&] { return app.registry.sourceRunning(a1) && app.registry.sourceRunning(a2); }, "both servers start");
    app.expectSignals(
        { "accountIdentityRevoked(restarting) b1", "sourceStopped b1", "sourceStarted a1", "sourceAvailable a1",
            "sourceAvailable a1", "sourceStarted a2", "sourceAvailable a2", "sourceAvailable a2" },
        "switching back brings the other server along");
    app.expectTransitions({ "a1: Off > Starting", "b1: Running > Off, Suspend", "a1: Starting > Running",
                              "a2: Off > Starting", "a2: Starting > Running" },
        "switching back brings the other server along");
    require(!app.registry.sourceRunning(b1), "one identity is in use");
}

void expiredSignIn()
{
    Device device("expired sign-in");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1");
    app.clear();
    ignoreFailure(app.registry.callSource(alice, "unreachable"));
    app.expectSignals({}, "a server that stops answering");
    app.expectTransitions({ "alice: Running > Failed" }, "a server that stops answering");
    ignoreFailure(app.registry.callSource(alice, "libraries"));
    app.expectSignals({ "sourceAvailable alice" }, "a server that answers again");
    app.expectTransitions({ "alice: Failed > Running" }, "a server that answers again");
    ignoreFailure(app.registry.callSource(alice, "expired"));
    app.expectSignals({}, "an expired sign-in");
    app.expectTransitions({ "alice: Running > NeedsSignIn" }, "an expired sign-in");
    require(app.signIn("alice", "server-1") == alice, "the same account signs in again");
    app.expectSignals(
        { "sourceStopped alice", "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" },
        "signing in again");
    app.expectTransitions({ "alice: NeedsSignIn > Starting", "alice: Starting > Running" }, "signing in again");
    app.registry.restartAccount(alice, { { "describeFailure", "http_401" } });
    waitUntil([&] { return !row(app.registry, alice).value("pending").toBool(); }, "the restart settles");
    app.expectSignals({}, "a restart that finds the sign-in refused");
    app.expectTransitions(
        { "alice: Running > Starting", "alice: Starting > NeedsSignIn" }, "a restart that finds the sign-in refused");
}

void removedAccount()
{
    Device device("removing accounts");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1", { { "origin", "http://127.0.0.1:9" } });
    const auto bob = app.signIn("bob", "server-1");
    const auto carol = app.signIn("carol", "server-2");
    app.clear();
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
    app.expectTransitions({ "carol: Running > Removing, Hide" }, "a removal hides the account at once");
    waitUntil([&] { return !app.registry.removingAccount(carol); }, "the removal is refused");
    app.expectSignals({ "sourceAvailable carol", "accountRemovalFailed carol" },
        "a removal that cannot be saved gives the account back");
    app.expectTransitions({ "carol: Removing > Running" }, "a removal that cannot be saved gives the account back");
    ignoreFailure(app.registry.callSource(carol, "unreachable"));
    app.clear();
    app.registry.removeAccount(carol);
    waitUntil([&] { return !app.registry.removingAccount(carol); }, "the removal is refused again");
    app.expectSignals({ "accountRemovalStarted carol", "sourceAvailable carol", "accountRemovalFailed carol" },
        "a refused removal of an account whose server does not answer");
    app.expectTransitions({ "carol: Failed > Removing, Hide", "carol: Removing > Failed" },
        "a refused removal of an account whose server does not answer");
    ignoreFailure(app.registry.callSource(carol, "libraries"));
    app.clear();
    execute("DROP TRIGGER refuse");
    app.registry.removeAccount(carol);
    waitUntil([&] { return row(app.registry, carol).isEmpty(); }, "the running account goes");
    app.expectSignals({ "accountRemovalStarted carol", "accountIdentityRevoked carol", "sourceStopped carol",
                          "accountRemoved carol" },
        "removing a running account");
    app.expectTransitions(
        { "carol: Running > Removing, Hide", "carol: Removing > Gone, Forget" }, "removing a running account");
    // An earlier sign-in of the same viewer, named only in a damaged copy.
    const QString earlier = QStringLiteral("89abcdef-0000-4000-8000-000000000001");
    app.names.insert(earlier, "earlier");
    device.database.saveSetting("providers/accounts/2/invalid/copy",
        QStringLiteral(R"({"accounts":[{"id":"%1","key":"alice@server-1","module":"fixture.test"}]})").arg(earlier));
    app.registry.removeAccount(alice);
    waitUntil([&] { return row(app.registry, alice).isEmpty(); }, "the set-aside account goes");
    app.expectSignals({ "accountRemovalStarted alice", "accountOriginsRemoving(1 removed, 0 kept)",
                          "accountIdentityRevoked alice", "accountRemoved alice", "accountRemoved earlier" },
        "removing a viewer who was set aside, and their earlier sign-in");
    app.expectTransitions({ "alice: Off > Removing, Hide", "alice: Removing > Gone, Forget" },
        "an earlier sign-in is no account that could go");
    // Queued listeners hear of an account after it is gone.
    QStringList queued;
    QObject::connect(
        &app.registry, &ProviderRegistry::accountChanged, &device.database,
        [&queued](const AccountTransition& change) {
            queued.append(
                change.accountId + QLatin1Char(' ') + nameOf(change.to) + QLatin1Char(' ') + nameOf(change.data));
        },
        Qt::QueuedConnection);
    // Someone else entirely, whom only a damaged copy still names.
    const QString stranger = QStringLiteral("89abcdef-0000-4000-8000-000000000002");
    app.names.insert(stranger, "stranger");
    device.database.saveSetting("providers/accounts/2/invalid/copy",
        QStringLiteral(R"({"accounts":[{"id":"%1","key":"eve@server-9","module":"fixture.other"}]})").arg(stranger));
    app.registry.removeAccount(bob);
    waitUntil([&] { return row(app.registry, bob).isEmpty(); }, "the last account goes");
    app.expectSignals({ "accountRemovalStarted bob", "accountIdentityRevoked bob", "sourceStopped bob",
                          "accountRemoved bob", "accountRemoved stranger", "lastAccountRemoved" },
        "removing the last account clears what damaged copies kept");
    app.expectTransitions(
        { "bob: Running > Removing, Hide", "bob: Removing > Gone, Forget" }, "removing the last account");
    waitUntil([&] { return queued.size() == 2; }, "queued listeners are told too");
    require(
        queued == QStringList { bob + " Removing Hide", bob + " Gone Forget" }, "a queued transition arrives whole");
}

void uninstalledSource()
{
    Device device("uninstalling a source");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1");
    const auto bob = app.signIn("bob", "server-1");
    app.clear();
    QCoro::waitFor(app.registry.uninstall("fixture.test"));
    require(app.registry.keptAccountIds().isEmpty(), "its accounts go with it");
    app.expectSignals({ "accountRemovalStarted alice", "accountRemovalStarted bob", "accountIdentityRevoked alice",
                          "accountRemoved alice", "accountIdentityRevoked bob", "sourceStopped bob",
                          "accountRemoved bob", "lastAccountRemoved" },
        "uninstalling a source");
    app.expectTransitions({ "alice: Off > Removing, Hide", "bob: Running > Removing, Hide",
                              "alice: Removing > Gone, Forget", "bob: Removing > Gone, Forget" },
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
    app.expectTransitions({ "alice: Gone > Waiting", "carol: Gone > Waiting" }, "accounts whose source is missing");
    app.registry.removeAccount(carol);
    waitUntil([&] { return !app.registry.keptAccountIds().contains(carol); }, "a waiting account can go");
    app.expectSignals({ "accountRemovalStarted carol", "accountIdentityRevoked carol", "accountRemoved carol" },
        "removing a waiting account");
    app.expectTransitions(
        { "carol: Waiting > Removing, Hide", "carol: Removing > Gone, Forget" }, "removing a waiting account");
    QCoro::waitFor(app.registry.install(ProviderFixture::package()));
    waitUntil([&] { return app.registry.sourceRunning(alice); }, "the account starts once the source is back");
    app.expectSignals(
        { "sourceStarted alice", "sourceAvailable alice", "sourceAvailable alice" }, "the source comes back");
    app.expectTransitions({ "alice: Waiting > Starting", "alice: Starting > Running" }, "the source comes back");
}

// A crash takes every viewer of the source, and each is told while theirs can
// still take a last report.
void sharedCrash()
{
    Device device("a crash two running viewers share");
    Launch app(device);
    const auto alice = app.signIn("alice", "server-1");
    const auto carol = app.signIn("carol", "server-2");
    app.clear();
    ignoreFailure(app.registry.callSource(alice, "spin"));
    waitUntil([&] { return !app.registry.sourceRunning(alice) && !app.registry.sourceRunning(carol); },
        "the watchdog stops both");
    std::ranges::sort(app.transitionLog, {}, [&](const auto& entry) { return app.names.value(entry.first); });
    app.expectTransitions(
        { "alice: Running > Failed, Hold", "carol: Running > Failed, Hold" }, "a crash two running viewers share");
}

void libraryFolders()
{
    Device device("the folder selection survives a locked credential store");
    const auto add = [&](ProviderRegistry& registry) {
        ProviderManifest manifest;
        manifest.id = QStringLiteral("fixture.local");
        manifest.name = QStringLiteral("Local files");
        manifest.version = QStringLiteral("1.0.0");
        manifest.ui = { { "login", "LocalFolders.qml" }, { "settings", "LocalFolders.qml" } };
        registry.addNativeModule(
            manifest,
            [&](const QString& id, const QVariantMap& config, QObject *parent) {
                return new LocalProvider(
                    id, config.value("folders").toStringList(), parent, {}, device.directory.filePath("state"));
            },
            QUrl("qrc:/qt/qml/Spool/qml/pages/"));
    };
    QString id;
    {
        Launch app(device, add);
        id = app.registry.finishSetup({},
            { { "module", "fixture.local" }, { "account", "folders" }, { "label", "Local files" },
                { "configuration", QVariantMap { { "folders", QStringList { device.directory.path() } } } } });
        waitUntil([&] { return app.registry.accountSaved(id); }, "the folder selection is saved");
    }
    const QString saved = CredentialStore::load(id);
    require(!saved.isEmpty() && CredentialStore::remove(id), "the first read will fail");
    bool running;
    {
        Launch app(device, [&](ProviderRegistry& registry) {
            add(registry);
            QObject::connect(&registry, &ProviderRegistry::restoredChanged, &registry,
                [&] { require(CredentialStore::save(id, saved), "the store unlocks between reading and starting"); });
        });
        running = app.registry.sourceRunning(id);
        app.signIn("alice", "server-1");
    }
    require(CredentialStore::load(id) == saved, "startup and later saves never overwrite unreadable folders");
    require(!running, "an unreadable library does not open empty");
    {
        Launch recovered(device, add);
        require(recovered.registry.sourceRunning(id)
                && recovered.registry.accountList().front().configuration.value("folders").toStringList()
                    == QStringList { device.directory.path() },
            "the original folders open on the next launch");
    }

    const QStringList folders { device.directory.filePath("Films"), device.directory.filePath("Music") };
    for (const auto& folder : folders)
        require(QDir().mkpath(folder), "the selected folder exists");
    const auto choose = [&](ProviderRegistry& registry) {
        auto *settings = qobject_cast<ProviderUiContext *>(registry.openSettings(id));
        require(settings, "folder settings open even without the old record");
        settings->complete({ { "configuration", QVariantMap { { "folders", folders } } } });
    };
    for (bool enabled : { true, false }) {
        stages->enter(enabled ? "replace lost folders while on" : "replace lost folders while off");
        require(CredentialStore::remove(id), "the folder record is lost");
        {
            Launch app(device, add);
            require(app.registry.phase(id) == AccountPhase::NeedsSignIn, "the lost record needs attention");
            const auto issues = row(app.registry, id).value("issues").toList();
            require(issues.size() == 1 && issues.front().toMap().value("action") == "settings",
                "the issue offers the folder picker");
            choose(app.registry);
            require(app.registry.phase(id) == (enabled ? AccountPhase::Running : AccountPhase::Off)
                    && row(app.registry, id).value("issues").toList().isEmpty(),
                "choosing folders clears the issue and respects the account switch");
        }
        Launch restored(device, add);
        auto *settings = qobject_cast<ProviderUiContext *>(restored.registry.openSettings(id));
        require(settings && restored.registry.sourceRunning(id) == enabled
                && settings->arguments().value("configuration").toMap().value("folders").toStringList() == folders,
            "the next launch has the complete folder selection");
        settings->close();
        if (enabled)
            restored.registry.setAccountEnabled(id, false);
    }

    stages->enter("folder selection cannot be saved");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", device.directory.filePath("cache.sqlite").toUtf8());
    Launch blocked(device, add);
    choose(blocked.registry);
    waitUntil(
        [&] {
            const auto issues = row(blocked.registry, id).value("issues").toList();
            return !issues.isEmpty() && issues.front().toMap().value("code") == "folders_not_saved";
        },
        "a disabled library reports when the new folders could not be saved");
}

// Whoever is told of a start first may give it up. The source must not open.
void givenUpWhenAnnounced()
{
    Device device("a start given up as it is announced");
    int opened = 0;
    std::function<void()> giveUp;
    Launch app(device, [&](ProviderRegistry& registry) {
        ProviderManifest manifest;
        manifest.id = QStringLiteral("fixture.native");
        manifest.name = QStringLiteral("Native");
        manifest.version = QStringLiteral("1.0.0");
        registry.addNativeModule(
            manifest, [&opened, &device](const QString& source, const QVariantMap&, QObject *parent) {
                ++opened;
                return new LocalProvider(source, { device.directory.path() }, parent);
            });
        QObject::connect(&registry, &ProviderRegistry::accountChanged, &registry, [&](const AccountTransition& change) {
            if (change.to == AccountPhase::Starting && giveUp)
                std::exchange(giveUp, {})();
        });
    });
    const auto signIn = [&](const QString& name) {
        const auto id = app.registry.finishSetup({},
            { { "module", "fixture.native" }, { "account", name }, { "group", "home" }, { "label", name },
                { "configuration", QVariantMap {} } });
        app.names.insert(id, name);
        waitUntil([&] { return app.registry.accountSaved(id) && app.registry.sourceRunning(id); }, "a viewer opens");
        return id;
    };
    const auto bob = signIn("bob");
    const auto alice = signIn("alice");
    const QList<std::pair<const char *, std::function<void()>>> ways {
        { "by choosing someone else", [&] { app.registry.useAccount(alice); } },
        { "by backing out", [&] { app.registry.cancelActivation(bob); } },
        { "by turning it off", [&] { app.registry.setAccountEnabled(bob, false); } },
    };
    for (const auto& [way, act] : ways) {
        app.clear();
        opened = 0;
        giveUp = act;
        app.registry.useAccount(bob);
        waitUntil([&] { return app.registry.phase(bob) == AccountPhase::Off; }, way);
        require(!opened, way);
        require(app.registry.sourceRunning(alice), "the viewer in use stays");
        app.expectSignals({}, way);
        app.expectTransitions({ "bob: Off > Starting", "bob: Starting > Off" }, way);
    }
}

// A listener may answer a transition by changing accounts. Everybody must still
// hear one history: what happened, in order, each true while it is told, and
// each before the source it takes away has gone. The recorder checks all but
// the first, and hears everything after the listener that acts.
void listenerActs()
{
    struct Act {
        const char *scenario;
        std::function<bool(const AccountTransition&)> when;
        std::function<void(ProviderRegistry&, const QString& alice, const QString& bob, const QString& carol)> act;
        std::function<void(ProviderRegistry&, const QString& alice)> begin;
        std::function<bool(const ProviderRegistry&, const QString& alice, const QString& bob, const QString& carol)>
            settled;
    };
    const auto reaches = [](AccountPhase phase) { return [phase](const auto& change) { return change.to == phase; }; };
    const auto choose = [](ProviderRegistry& registry, const QString& alice) { registry.useAccount(alice); };
    const auto running = [](const ProviderRegistry& registry, const QString& id) {
        return registry.phase(id) == AccountPhase::Running;
    };
    // Bob watches server-1, Alice is set aside there, and Carol watches server-2.
    const QList<Act> acts {
        { "turning off a viewer who has just opened", reaches(AccountPhase::Running),
            [](auto& registry, auto& alice, auto&, auto&) { registry.setAccountEnabled(alice, false); }, choose,
            [](auto& registry, auto& alice, auto&, auto&) { return registry.phase(alice) == AccountPhase::Off; } },
        { "choosing again the viewer being set aside", reaches(AccountPhase::Off),
            [](auto& registry, auto&, auto& bob, auto&) { registry.useAccount(bob); }, choose,
            [&](auto& registry, auto& alice, auto& bob, auto&) {
                return running(registry, bob) && registry.phase(alice) == AccountPhase::Off;
            } },
        { "restarting one being set aside", reaches(AccountPhase::Off),
            [](auto& registry, auto&, auto& bob, auto&) { registry.retryAccount(bob); }, choose,
            [&](auto& registry, auto&, auto& bob, auto&) { return running(registry, bob); } },
        { "restarting another", reaches(AccountPhase::Off),
            [](auto& registry, auto&, auto&, auto& carol) { registry.restartAccount(carol); }, choose,
            [&](auto& registry, auto& alice, auto&, auto& carol) {
                return running(registry, alice) && running(registry, carol);
            } },
        { "removing the viewer being set aside", reaches(AccountPhase::Off),
            [](auto& registry, auto&, auto& bob, auto&) { registry.removeAccount(bob); }, choose,
            [&](auto& registry, auto& alice, auto& bob, auto&) {
                return running(registry, alice) && registry.phase(bob) == AccountPhase::Gone;
            } },
        { "removing the viewer being set aside, who signs in again", reaches(AccountPhase::Off),
            [](auto& registry, auto&, auto& bob, auto&) {
                registry.removeAccount(bob);
                registry.finishSetup({},
                    { { "module", "fixture.test" }, { "account", "bob@server-1" }, { "group", "server-1" },
                        { "label", "bob" }, { "configuration", QVariantMap {} } });
            },
            choose,
            [&](auto& registry, auto& alice, auto& bob, auto&) {
                return running(registry, alice) && registry.phase(bob) == AccountPhase::Gone
                    && registry.accountList().size() == 2;
            } },
        { "turning off another when one goes", reaches(AccountPhase::Gone),
            [](auto& registry, auto&, auto&, auto& carol) { registry.setAccountEnabled(carol, false); },
            [](auto& registry, auto& alice) { registry.removeAccount(alice); },
            [](auto& registry, auto& alice, auto&, auto& carol) {
                return registry.phase(alice) == AccountPhase::Gone && registry.phase(carol) == AccountPhase::Off;
            } },
        { "signing someone in when one goes", reaches(AccountPhase::Gone),
            [](auto& registry, auto&, auto&, auto&) {
                registry.finishSetup({},
                    { { "module", "fixture.test" }, { "account", "dave" }, { "group", "server-3" }, { "label", "dave" },
                        { "configuration", QVariantMap {} } });
            },
            [](auto& registry, auto& alice) { registry.removeAccount(alice); },
            [&](auto& registry, auto& alice, auto&, auto&) {
                return registry.phase(alice) == AccountPhase::Gone && registry.accountList().size() == 3
                    && running(registry, registry.accountList().back().id);
            } },
    };
    for (const Act& act : acts) {
        Device device(act.scenario);
        QString alice;
        QString bob;
        QString carol;
        std::function<void()> once;
        QList<std::pair<QString, AccountPhase>> heardFirst;
        Launch app(device, [&](ProviderRegistry& registry) {
            QObject::connect(
                &registry, &ProviderRegistry::accountChanged, &registry, [&](const AccountTransition& change) {
                    heardFirst.append({ change.accountId, change.to });
                    if (once && act.when(change))
                        std::exchange(once, {})();
                });
        });
        alice = app.signIn("alice", "server-1");
        bob = app.signIn("bob", "server-1");
        carol = app.signIn("carol", "server-2");
        app.clear();
        heardFirst.clear();
        once = [&] { act.act(app.registry, alice, bob, carol); };
        act.begin(app.registry, alice);
        waitUntil([&] { return !once && act.settled(app.registry, alice, bob, carol); }, act.scenario);
        QList<std::pair<QString, AccountPhase>> heardLast;
        for (const auto& [id, change] : std::as_const(app.transitionLog))
            heardLast.append({ id, change.to });
        require(heardFirst == heardLast, act.scenario);
        for (const auto& account : app.registry.accountList())
            require(app.registry.phase(account.id) == app.phases.value(account.id), act.scenario);
        require(app.registry.sourceRunning(bob) == bool(app.hub->source(bob))
                && app.registry.sourceRunning(carol) == bool(app.hub->source(carol)),
            "the hub holds the sources that run");
    }
}

// Signing in on hearing that the last account went does not make it any less the
// last: what only its removal clears is cleared before the new one is there.
void signInAfterTheLast()
{
    for (const bool screen : { true, false }) {
        Device device("signing in when the last account goes");
        std::function<void()> once;
        Launch app(device, [&](ProviderRegistry& registry) {
            QObject::connect(
                &registry, &ProviderRegistry::accountChanged, &registry, [&](const AccountTransition& change) {
                    if (once && change.to == AccountPhase::Gone)
                        std::exchange(once, {})();
                });
        });
        const auto alice = app.signIn("alice", "server-1");
        QPointer<ProviderUiContext> login;
        if (screen)
            login = qobject_cast<ProviderUiContext *>(app.registry.beginSetup("fixture.test"));
        app.clear();
        QString answered;
        QString started;
        QObject::connect(&app.registry, &ProviderRegistry::accountSetupStarted, &app.registry, [&](const QString& id) {
            started = id;
            app.names.insert(id, "eve");
        });
        const QVariantMap eve { { "module", "fixture.test" }, { "account", "eve" }, { "group", "server-1" },
            { "label", "eve" }, { "configuration", QVariantMap {} } };
        once = [&] {
            if (login)
                login->complete(eve);
            else
                answered = app.registry.finishSetup({}, eve);
            require(!login || login->closed(), "the login screen closes at once");
        };
        app.registry.removeAccount(alice);
        waitUntil([&] { return !started.isEmpty() && app.registry.sourceRunning(started); }, "the new account starts");
        require(screen || answered == started, "the answer names the account that was added");
        app.expectSignals({ "accountRemovalStarted alice", "accountIdentityRevoked alice", "sourceStopped alice",
                              "accountRemoved alice", "lastAccountRemoved", "sourceStarted eve", "sourceAvailable eve",
                              "sourceAvailable eve" },
            "signing in when the last account goes");
        app.expectTransitions({ "alice: Running > Removing, Hide", "alice: Removing > Gone, Forget", "eve: Gone > Off",
                                  "eve: Off > Starting", "eve: Starting > Running" },
            "signing in when the last account goes");
    }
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
        stands(registry, carol, AccountPhase::Failed, shown("failed"), "unreadable credentials");
        require(registry.credentialsUnavailable(carol), "which are named as such");
        registry.restartAccount(carol, { { "folders", QStringList { device.directory.path() } } });
        require(registry.credentialsUnavailable(carol), "settings cannot replace a missing sign-in");
    }
    require(CredentialStore::load(carol).isEmpty(), "a settings change never writes over an unreadable sign-in");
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
    libraryFolders();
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
    sharedCrash();
    givenUpWhenAnnounced();
    signInAfterTheLast();
    listenerActs();
    phases();
    return 0;
}
