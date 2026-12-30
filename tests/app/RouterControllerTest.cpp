#include "app/RouterController.h"

#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "cache/DatabaseManager.h"
#include "provider/ProviderRegistry.h"
#include "providers/local/LocalProvider.h"

#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QVariantMap>

#include <cstdlib>
#include <functional>
#include <iostream>

namespace {

using SpoolTests::require;
using SpoolTests::waitUntil;

QVariantMap storedSnapshot()
{
    return QJsonDocument::fromJson(QSettings().value(QStringLiteral("uiSession/snapshot")).toByteArray())
        .object()
        .toVariantMap();
}

int storedFocus()
{
    return storedSnapshot().value(QStringLiteral("args")).toMap().value(QStringLiteral("focusIndex"), -1).toInt();
}

// What a new launch restores after `crash` ran and the process died without a
// clean shutdown.
QVariantMap restoredAfterCrash(const std::function<void(Spool::RouterController&)>& crash)
{
    {
        Spool::RouterController crashed;
        crashed.beginSession(false);
        crash(crashed);
    }
    Spool::RouterController restarted;
    restarted.beginSession(true);
    const QVariantMap restored { { QStringLiteral("pending"), restarted.recoveryPending() },
        { QStringLiteral("route"), restarted.route() }, { QStringLiteral("args"), restarted.args() } };
    restarted.finishRecovery();
    restarted.markCleanShutdown();
    return restored;
}

// Whoever takes over begins on a page of their own, with nothing of the last
// viewer's behind it.
void viewerChanges()
{
    using namespace Spool;
    QTemporaryDir directory;
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "database opens");
    ProviderRegistry registry(&database);
    ProviderManifest manifest;
    manifest.id = QStringLiteral("fixture.native");
    manifest.name = QStringLiteral("Native");
    manifest.version = QStringLiteral("1.0.0");
    registry.addNativeModule(manifest, [&directory](const QString& source, const QVariantMap&, QObject *parent) {
        return new LocalProvider(source, { directory.path() }, parent);
    });
    registry.loadModules();
    QCoro::waitFor(registry.restore());
    const auto signIn = [&](const QString& name) {
        const auto id = registry.finishSetup({},
            { { "module", "fixture.native" }, { "account", name }, { "group", "home" }, { "label", name },
                { "configuration", QVariantMap {} } });
        waitUntil([&] { return registry.sourceRunning(id); }, "a viewer opens");
        return id;
    };
    const auto alice = signIn(QStringLiteral("alice"));
    const auto bob = signIn(QStringLiteral("bob"));

    RouterController router(QStringLiteral("home"));
    router.followAccounts(&registry);
    const auto open = [&] {
        router.reset(QStringLiteral("libraryGrid"));
        router.push(QStringLiteral("itemDetails"), { { QStringLiteral("itemId"), QStringLiteral("m1") } });
    };
    const auto lands = [&](const char *route, const char *rule) {
        waitUntil([&] { return router.route() == QLatin1StringView(route); }, rule);
        require(!router.canPop() && !storedSnapshot().value(QStringLiteral("args")).toMap().contains("itemId"),
            "nothing leads back to what the last viewer had open");
    };
    open();
    registry.useAccount(alice);
    waitUntil([&] { return registry.sourceRunning(alice); }, "alice takes over");
    lands("home", "choosing someone else opens Home");
    open();
    registry.setAccountEnabled(alice, false);
    lands("accounts", "with nobody left, Profiles and servers asks who is watching");
    open();
    registry.useAccount(bob);
    lands("home", "whoever comes next opens Home too");
    open();
    int restarts = 0;
    QObject::connect(&registry, &ProviderRegistry::sourceStarted, &registry, [&](Provider *) { ++restarts; });
    registry.restartAccount(bob);
    waitUntil([&] { return restarts == 1; }, "bob's source restarts");
    QCoreApplication::processEvents();
    require(router.route() == QStringLiteral("itemDetails"), "a source that restarts moves nobody");
    {
        auto other = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("other"));
        other.setDatabaseName(directory.filePath(QStringLiteral("cache.sqlite")));
        require(
            other.open() && QSqlQuery(other).exec(QStringLiteral("BEGIN IMMEDIATE")), "bob's removal cannot be saved");
        registry.removeAccount(bob);
        QCoreApplication::processEvents();
        require(registry.removingAccount(bob) && router.route() == QStringLiteral("itemDetails"),
            "a removal that can still fail moves nobody");
        require(QSqlQuery(other).exec(QStringLiteral("COMMIT")), "now it can");
    }
    QSqlDatabase::removeDatabase(QStringLiteral("other"));
    lands("accounts", "one that is saved asks who is watching");
}

} // namespace

SPOOL_TEST_MAIN("router-controller")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("spool-tests"));
    QCoreApplication::setApplicationName(QStringLiteral("router-controller"));
    QTemporaryDir settingsDir;
    require(settingsDir.isValid(), "temporary settings directory");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());
    QSettings().clear();
    Spool::RouterController router;

    require(router.route() == QStringLiteral("login"), "initial route is login");
    router.reset(QStringLiteral("home"));
    require(router.route() == QStringLiteral("home"), "reset route");
    require(!router.canPop(), "reset clears stack");

    router.push(QStringLiteral("libraryGrid"), { { QStringLiteral("libraryId"), QStringLiteral("abc") } });
    require(router.route() == QStringLiteral("libraryGrid"), "push route");
    require(router.previousRoute() == QStringLiteral("home"), "push previous route");
    require(router.canPop(), "push creates stack frame");
    require(router.args().value(QStringLiteral("libraryId")).toString() == QStringLiteral("abc"), "push args");

    router.replace(QStringLiteral("search"));
    require(router.route() == QStringLiteral("search"), "replace route");
    require(router.previousRoute() == QStringLiteral("libraryGrid"), "replace previous route");
    require(router.canPop(), "replace keeps stack");

    router.push(QStringLiteral("itemDetails"), { { QStringLiteral("itemId"), QStringLiteral("m1") } });
    require(router.args().value(QStringLiteral("itemId")).toString() == QStringLiteral("m1"), "detail args");
    require(router.previousRoute() == QStringLiteral("search"), "detail previous route");
    router.replace(QStringLiteral("itemDetails"),
        { { QStringLiteral("itemId"), QStringLiteral("m2") },
            { QStringLiteral("returnRoute"), QStringLiteral("search") } });
    require(router.route() == QStringLiteral("itemDetails"), "detail replace route");
    require(router.args().value(QStringLiteral("itemId")).toString() == QStringLiteral("m2"), "detail replace item");
    require(router.args().value(QStringLiteral("returnRoute")).toString() == QStringLiteral("search"),
        "detail return route");
    require(router.route() == QStringLiteral("itemDetails"), "detail replace stays on details");
    require(router.previousRoute() == QStringLiteral("itemDetails"), "detail replace previous route");

    require(router.pop(QStringLiteral("home")), "pop returns stacked frame");
    require(router.route() == QStringLiteral("search"), "pop restores previous frame");
    require(router.canPop(), "first pop leaves original frame");
    require(router.pop(QStringLiteral("home")), "second pop returns stacked frame");
    require(router.route() == QStringLiteral("home"), "second pop restores home");
    require(!router.canPop(), "pop consumes stack");

    require(!router.pop(QStringLiteral("settings")), "empty pop uses fallback");
    require(router.route() == QStringLiteral("settings"), "empty pop fallback route");

    router.reset(QStringLiteral("home"));
    router.push(QStringLiteral("libraryGrid"),
        { { QStringLiteral("libraryId"), QStringLiteral("round-trip") }, { QStringLiteral("focusIndex"), 42 } });
    require(router.pop(), "back creates forward history");
    require(router.canForward(), "back enables forward navigation");
    require(router.forward(), "forward restores popped frame");
    require(router.route() == QStringLiteral("libraryGrid"), "forward restores route");
    require(router.args().value(QStringLiteral("libraryId")).toString() == QStringLiteral("round-trip"),
        "forward restores route arguments");
    require(router.args().value(QStringLiteral("focusIndex")).toInt() == 42, "forward restores focus argument");
    require(!router.canForward(), "forward consumes history");

    require(router.pop(), "second back creates invalidation candidate");
    router.push(QStringLiteral("search"));
    require(!router.canForward(), "new push invalidates forward history");
    require(!router.forward(), "empty forward history is inert");

    require(router.pop(), "back before replace invalidation");
    router.replace(QStringLiteral("settings"));
    require(!router.canForward(), "replace invalidates forward history");

    router.push(QStringLiteral("search"));
    require(router.pop(), "back before reset invalidation");
    router.reset(QStringLiteral("home"));
    require(!router.canForward(), "reset invalidates forward history");

    {
        Spool::RouterController activeSession;
        activeSession.beginSession(false);
        activeSession.reset(QStringLiteral("home"));
        activeSession.push(
            QStringLiteral("libraryGrid"), { { QStringLiteral("libraryId"), QStringLiteral("library-1") } });
        activeSession.checkpoint(
            { { QStringLiteral("focusIndex"), 742 }, { QStringLiteral("model"), QStringLiteral("must-not-persist") } });
        activeSession.requestRecoveryOnNextLaunch(QStringLiteral("memoryReclaim"));
        activeSession.markCleanShutdown();
    }

    Spool::RouterController recoveredSession;
    recoveredSession.recoverIfRequested(QStringLiteral("memoryReclaim"));
    require(recoveredSession.recoveryPending(), "requested session recovery is pending");
    require(recoveredSession.route() == QStringLiteral("libraryGrid"), "recovered route");
    require(recoveredSession.args().value(QStringLiteral("libraryId")).toString() == QStringLiteral("library-1"),
        "recovered library id");
    require(recoveredSession.args().value(QStringLiteral("focusIndex")).toInt() == 742, "recovered grid index");
    require(!recoveredSession.args().contains(QStringLiteral("model")), "runtime model is not persisted");
    require(recoveredSession.canPop(), "recovered navigation stack");
    Spool::RouterController again;
    again.recoverIfRequested(QStringLiteral("memoryReclaim"));
    require(!again.recoveryPending(), "the request is consumed before the page opens");
    recoveredSession.finishRecovery();
    require(!recoveredSession.recoveryPending(), "recovery acknowledgement clears pending state");
    recoveredSession.markCleanShutdown();
    Spool::RouterController normal;
    normal.recoverIfRequested(QStringLiteral("memoryReclaim"));
    require(!normal.recoveryPending(), "a normal close does not reopen the page");

    normal.requestRecoveryOnNextLaunch(QStringLiteral("memoryReclaim"));
    Spool::RouterController early;
    early.recoverIfRequested(QStringLiteral("memoryReclaim"));
    require(!early.recoveryPending(), "a close before session start cannot revive an earlier run");

    normal.beginSession(false);
    normal.reset(QStringLiteral("home"));
    normal.requestRecoveryOnNextLaunch(QStringLiteral("shellClose"));
    normal.markCleanShutdown();
    Spool::RouterController shellClosed;
    shellClosed.recoverIfRequested(QStringLiteral("memoryReclaim"));
    require(!shellClosed.recoveryPending(), "a shell close is not a memory reclaim");

    // A source's page reopens on the same source, not on its provider's page.
    {
        Spool::RouterController detailsSession;
        detailsSession.beginSession(false);
        detailsSession.reset(QStringLiteral("home"));
        detailsSession.push(QStringLiteral("providerDetails"),
            { { QStringLiteral("moduleId"), QStringLiteral("example.server") },
                { QStringLiteral("set"), QStringLiteral("set-media") } });
        detailsSession.requestRecoveryOnNextLaunch(QStringLiteral("memoryReclaim"));
        detailsSession.markCleanShutdown();
    }
    Spool::RouterController recoveredDetails;
    recoveredDetails.beginSession(true);
    require(recoveredDetails.route() == QStringLiteral("providerDetails")
            && recoveredDetails.args().value(QStringLiteral("moduleId")) == QStringLiteral("example.server")
            && recoveredDetails.args().value(QStringLiteral("set")) == QStringLiteral("set-media"),
        "a recovered source page keeps its provider and its source");
    recoveredDetails.finishRecovery();
    recoveredDetails.markCleanShutdown();

    {
        // A grid checkpoints its focus each time it settles; each write of the
        // settings file costs two fsyncs and a rename on the GUI thread.
        Spool::RouterController browsing;
        browsing.beginSession(false);
        browsing.reset(QStringLiteral("home"));
        browsing.push(QStringLiteral("libraryGrid"), { { QStringLiteral("libraryId"), QStringLiteral("library-2") } });
        require(storedSnapshot().value(QStringLiteral("route")) == QStringLiteral("libraryGrid") && storedFocus() < 0,
            "a pushed route is written at once");
        for (int focus = 0; focus < 50; ++focus)
            browsing.checkpoint({ { QStringLiteral("focusIndex"), focus } });
        require(storedFocus() < 0, "a run of focus checkpoints is not written one by one");
        waitUntil([] { return storedFocus() == 49; }, "the run is written together, with its last focus");

        QSettings().setValue(QStringLiteral("uiSession/snapshot"), QByteArrayLiteral("{}"));
        browsing.checkpoint({ { QStringLiteral("focusIndex"), 49 } });
        emit qGuiApp->applicationStateChanged(Qt::ApplicationSuspended);
        require(storedFocus() == 49,
            "suspending writes a waiting checkpoint, even one equal to the last written after the key changed");

        browsing.checkpoint({ { QStringLiteral("focusIndex"), 50 } });
        browsing.markCleanShutdown();
        require(storedFocus() == 50, "a clean shutdown writes a waiting checkpoint");
    }

    const QVariantMap signedOut = restoredAfterCrash([](Spool::RouterController& router) {
        router.push("itemDetails", { { "title", "Private title" } });
        require(!storedSnapshot().isEmpty(), "details were saved");
        const auto page = storedSnapshot();
        router.push("accounts");
        require(storedSnapshot() == page, "opening Profiles and servers preserves the viewer's last page");
        router.resetForViewerChange(false);
        require(!router.canPop() && !QSettings().contains("uiSession/snapshot"),
            "a real viewer change clears both history and the saved title");
    });
    require(!signedOut.value("pending").toBool(), "a crash after sign-out cannot restore the last viewer's page");

    const QVariantMap suspended = restoredAfterCrash([](Spool::RouterController& router) {
        router.push("libraryGrid", { { "browseKind", "library" }, { "browseId", "films" } });
        router.checkpoint({ { "browseSeed", "shuffled" } });
        router.checkpoint({ { "focusIndex", 73 } });
        emit qGuiApp->applicationStateChanged(Qt::ApplicationSuspended);
    });
    const auto place = suspended.value("args").toMap();
    require(place.value("browseSeed") == "shuffled" && place.value("focusIndex") == 73,
        "after suspension the grid recovers the row and its random order together");

    // Focus may lag after a crash; the route may not.
    const QVariantMap pushed = restoredAfterCrash([](Spool::RouterController& router) {
        router.reset(QStringLiteral("home"));
        router.push(
            QStringLiteral("libraryGrid"), { { QStringLiteral("libraryId"), QStringLiteral("crash-library") } });
        router.checkpoint({ { QStringLiteral("focusIndex"), 12 } });
    });
    require(pushed.value(QStringLiteral("pending")).toBool()
            && pushed.value(QStringLiteral("route")) == QStringLiteral("libraryGrid")
            && pushed.value(QStringLiteral("args")).toMap().value(QStringLiteral("libraryId"))
                == QStringLiteral("crash-library"),
        "a crash right after a push restores the pushed route");
    const QVariantMap popped = restoredAfterCrash([](Spool::RouterController& router) {
        router.reset(QStringLiteral("home"));
        router.push(
            QStringLiteral("libraryGrid"), { { QStringLiteral("libraryId"), QStringLiteral("crash-library") } });
        router.push(QStringLiteral("itemDetails"), { { QStringLiteral("itemId"), QStringLiteral("m1") } });
        router.pop();
    });
    require(popped.value(QStringLiteral("route")) == QStringLiteral("libraryGrid"),
        "a crash right after Back restores the route Back went to");
    const QVariantMap replaced = restoredAfterCrash([](Spool::RouterController& router) {
        router.reset(QStringLiteral("home"));
        router.replace(QStringLiteral("search"));
    });
    require(replaced.value(QStringLiteral("route")) == QStringLiteral("search"),
        "a crash right after a replace restores the new route");
    // Android may also close the app in an orderly way and bring it back.
    const QVariantMap closed = restoredAfterCrash([](Spool::RouterController& router) {
        router.push(QStringLiteral("itemDetails"), { { QStringLiteral("itemId"), QStringLiteral("m1") } });
        router.markCleanShutdown();
    });
    require(closed.value(QStringLiteral("route")) == QStringLiteral("itemDetails"),
        "an app the system closed comes back to its page");
    // A run that opened nothing leaves its own page, not the last one of the
    // run before.
    restoredAfterCrash(
        [](Spool::RouterController& router) { router.push("itemDetails", { { "itemId", "opened-days-ago" } }); });
    {
        Spool::RouterController started(QStringLiteral("home"));
        started.beginSession(false);
    }
    Spool::RouterController broughtBack(QStringLiteral("home"));
    broughtBack.beginSession(true);
    require(broughtBack.route() == QStringLiteral("home"), "a run that stayed on Home comes back to Home");
    require(broughtBack.recoveryPending(), "and the shell is still to open it");
    broughtBack.reset(QStringLiteral("accounts"));
    require(!broughtBack.recoveryPending(), "a page chosen meanwhile ends the wait for the old one");
    const auto navigate = [](auto action) {
        Spool::RouterController previous(QStringLiteral("home"));
        previous.beginSession(false);
        previous.push("itemDetails", { { "itemId", "missing" } });
        Spool::RouterController waiting;
        waiting.beginSession(true);
        require(waiting.recoveryPending(), "waiting for a missing source");
        action(waiting);
        require(!waiting.recoveryPending(), "navigation cancels the pending return to Home");
    };
    navigate([](auto& router) { router.push("settings"); });
    navigate([](auto& router) { router.replace("search"); });
    navigate([](auto& router) { router.pop(); });
    viewerChanges();

    return 0;
}
