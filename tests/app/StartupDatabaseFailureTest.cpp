// Missing SQLite drivers must fail database startup with a user-visible
// startup error rather than allowing initialization to proceed against an
// unopened database or exiting silently before the UI can surface it.
#include "app/AppController.h"
#include "app/ArtworkService.h"
#include "app/ItemStateLedger.h"
#include "cache/DatabaseManager.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QTemporaryDir>

using namespace Spool;

namespace {

using SpoolTests::require;
using SpoolTests::waitUntil;

struct LibraryPathsGuard {
    QStringList previous = QCoreApplication::libraryPaths();
    ~LibraryPathsGuard()
    {
        QCoreApplication::setLibraryPaths(previous);
    }
};

} // namespace

SPOOL_TEST_MAIN("startup-database-failure")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "startup failure test directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());

    const QString emptyPlugins = directory.filePath(QStringLiteral("no-plugins"));
    require(QDir().mkpath(emptyPlugins), "create empty Qt plugin directory");
    LibraryPathsGuard restoreLibraryPaths;
    QCoreApplication::setLibraryPaths({ emptyPlugins });

    DatabaseManager database;
    QString initializationError;
    QObject::connect(&database, &DatabaseManager::initializationFailed, &app,
        [&](const QString& message) { initializationError = message; });
    QString recoveryMessage;
    QObject::connect(
        &database, &DatabaseManager::recoveryNotice, &app, [&](const QString& message) { recoveryMessage = message; });

    const QString dbPath = directory.filePath(QStringLiteral("missing-driver/spool.sqlite"));
    const bool started = database.initialize(dbPath);
    if (started)
        waitUntil([&] { return !initializationError.isEmpty() || !recoveryMessage.isEmpty(); },
            "database reports missing SQLite driver failure");

    require(!initializationError.isEmpty(), "missing QSQLITE driver triggers DatabaseManager::initializationFailed");
    require(recoveryMessage.isEmpty(), "missing QSQLITE driver does not emit a false recovery notice");

    ProviderRegistry registry(&database);
    ItemStateLedger ledger;
    SourceHub hub(&registry, &ledger);
    ArtworkService artwork(directory.filePath(QStringLiteral("artwork")), 0, 1024, 1, nullptr);
    NativeAppWindow window(QStringLiteral("startup-database-failure-test"));
    PlayerController player(&window, hub.playback(), nullptr, {});
    AppController controller(&database, &hub, &ledger, &artwork, &player);

    controller.initialize();
    QElapsedTimer wait;
    wait.start();
    while (wait.elapsed() < 500) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (!controller.property("startupError").toString().isEmpty() || controller.initialized())
            break;
    }

    require(!controller.property("startupError").toString().isEmpty(),
        "AppController exposes a user-visible startupError when database initialization fails");
    require(
        !controller.initialized(), "AppController refuses to finish normal initialization against a failed database");
    return 0;
}
