#include "AudioSession.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "platform/NativeAppWindow.h"
#include "player/MpvCore.h"
#include "player/MpvVideoItem.h"
#include "player/PlayerController.h"

#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QThread>

#include <atomic>
#include <clocale>
#include <cstdio>
#include <memory>

// Phones and televisions own the visibility of their one window.
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE) && !defined(SPOOL_WEBOS)

using SpoolTests::require;

std::atomic<int> coresMade = 0;
std::atomic<int> coresGone = 0;
std::atomic<bool> slow = false;

// Each message is said on the thread that makes or ends the core.
void countCores(QtMsgType, const QMessageLogContext&, const QString& message)
{
    std::fprintf(stderr, "%s\n", qPrintable(message));
    if (message.contains(QLatin1String("initialized mpv mpv-version"))) {
        // The first that is slow is in time to quit, a second is too much.
        const int made = ++coresMade;
        if (slow)
            QThread::msleep(made == 3 ? 1000 : Spool::MpvCore::kQuitLimitMs);
    } else if (slow && message.contains(QLatin1String("calling mpv_terminate_destroy"))) {
        QThread::msleep(2000);
    } else if (message.contains(QLatin1String("mpv_terminate_destroy returned"))) {
        ++coresGone;
    }
}

// Quits in the middle of a film whose window shows nothing. No frame can free
// the render context then, and mpv aborts if its core goes first.
SPOOL_TEST_MAIN("player-quit-hidden")
{
    // The basic loop keeps the scene graph of a hidden window, the threaded
    // one does not.
    if (!qEnvironmentVariableIsSet("QSG_RENDER_LOOP"))
        qputenv("QSG_RENDER_LOOP", "threaded");
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    qInstallMessageHandler(countCores);
    auto app = std::make_unique<QGuiApplication>(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    QTemporaryDir configuration;
    QFile config(configuration.filePath(QStringLiteral("mpv.conf")));
    require(config.open(QIODevice::WriteOnly) && config.write("ao=null\nhwdec=no\nloop-file=inf\n") > 0,
        "the playback configuration writes");
    config.close();

    auto window = std::make_unique<Spool::NativeAppWindow>(QStringLiteral("quit-hidden-test"));
    window->resize(320, 180);
    auto video = std::make_unique<Spool::MpvVideoItem>(window->contentItem());
    video->setSize(window->size());
    auto player = std::make_unique<Spool::PlayerController>(window.get(), nullptr, nullptr, QString());
    player->setMpvConfigPolicy({ Spool::MpvConfigPolicy::Mode::Custom, configuration.path() });
    window->show();
    Spool::PlaybackSession session;
    session.itemId = QStringLiteral("quit-hidden-fixture");
    session.itemType = QStringLiteral("Movie");
    session.url = QUrl::fromLocalFile(SpoolTests::fixturePath("tests/fixtures/local-thumbnail.mkv")).toString();
    session.playMethod = QStringLiteral("DirectPlay");
    player->play(session);
    QElapsedTimer clock;
    clock.start();
    while (!player->playbackReady() && clock.elapsed() < 20000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
    require(player->playbackReady(), "the film to quit from plays");
    window->hide();
    while (window->isExposed())
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents);

    // The order in which the app quits: its page goes before its player, and
    // its window last. Waiting for a frame would run the event loop.
    bool waited = false;
    QMetaObject::invokeMethod(app.get(), [&] { waited = true; }, Qt::QueuedConnection);
    player->prepareForShutdown();
    player->teardownMpv();
    require(!waited, "a hidden window quits without waiting for a frame");
    video.reset();
    player.reset();

    // The app quits during a change of film: the next core waits for the last
    // one, which is slow to end. Another core is just being made.
    auto changing = std::make_unique<Spool::PlayerController>(window.get(), nullptr, nullptr, QString());
    changing->setMpvConfigPolicy({ Spool::MpvConfigPolicy::Mode::Custom, configuration.path() });
    changing->play(SpoolTests::audioSession(configuration.path(), QStringLiteral("last"), 60));
    while (!changing->fileLoaded())
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents);
    slow = true;
    changing->play(SpoolTests::audioSession(configuration.path(), QStringLiteral("next"), 60));
    player = std::make_unique<Spool::PlayerController>(window.get(), nullptr, nullptr, QString());
    player->play(session);
    while (coresMade < 3)
        QThread::msleep(1);
    changing->prepareForShutdown();
    player->prepareForShutdown();
    changing.reset();
    player.reset();
    window.reset();
    app.reset();
    require(coresGone == 3, "the application waits for a core that is still being made");
    require(coresMade == 3, "a core that only waits to be made is not made for an app that quits");
    return EXIT_SUCCESS;
}

namespace {

int basicLoopEntry(int argc, char **argv)
{
    qputenv("QSG_RENDER_LOOP", "basic");
    return spoolTestBody(argc, argv);
}

[[maybe_unused]] const bool basicLoopRegistered
    = ::SpoolTests::registerTest("player-quit-hidden-basic", &basicLoopEntry);

} // namespace

#endif
