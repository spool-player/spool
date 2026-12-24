#include "TestMain.h"
#include "TestRequire.h"
#include "platform/NativeAppWindow.h"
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

std::atomic<int> coresGone = 0;
std::atomic<bool> slowStart = false;

void countCoresGone(QtMsgType, const QMessageLogContext&, const QString& message)
{
    std::fprintf(stderr, "%s\n", qPrintable(message));
    coresGone += message.contains(QLatin1String("mpv_terminate_destroy returned"));
    // Said where the core is made.
    if (slowStart && message.contains(QLatin1String("initialized mpv mpv-version")))
        QThread::msleep(1000);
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
    qInstallMessageHandler(countCoresGone);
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

    // Another player quits while its core is still being made.
    slowStart = true;
    player = std::make_unique<Spool::PlayerController>(window.get(), nullptr, nullptr, QString());
    player->play(session);
    player->prepareForShutdown();
    player.reset();
    window.reset();
    app.reset();
    require(coresGone == 2, "the application waits for a core that is still being made");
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
