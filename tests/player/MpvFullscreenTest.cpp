#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "platform/NativeAppWindow.h"
#include "player/MpvVideoItem.h"
#include "player/PlayerController.h"

#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QScreen>
#include <QSurfaceFormat>
#include <QTemporaryDir>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <tuple>
#include <vector>

#ifdef Q_OS_MACOS
#include "platform/PlatformStartup.h"

#include <QOpenGLContext>

#import <AppKit/AppKit.h>
#endif

#ifdef SPOOL_TEST_WAYLAND
#include <wayland-client-core.h>
#endif

namespace {

using SpoolTests::require;

template <typename Predicate> bool waitUntil(Predicate ready, int timeout = 5000)
{
    SpoolTests::waitForCondition(ready, timeout);
    return ready();
}

double processFor(int milliseconds)
{
    QElapsedTimer timer;
    timer.start();
    qint64 previous = 0;
    qint64 longestTurn = 0;
    waitUntil(
        [&] {
            const qint64 now = timer.nsecsElapsed();
            longestTurn = std::max(longestTurn, now - previous);
            previous = now;
            return now >= milliseconds * 1'000'000LL;
        },
        milliseconds + 1000);
    return longestTurn / 1e6;
}

#ifdef Q_OS_MACOS
// Retain native notification ordering beside the existing strict frame check.
// A configured fullscreen frame can precede AppKit's didEnter notification.
class NativeFullscreenReceipt {
public:
    explicit NativeFullscreenReceipt(Spool::NativeAppWindow& window)
        : m_window(window)
        , m_native(reinterpret_cast<NSView *>(window.winId()).window)
    {
        m_clock.start();
        NativeFullscreenReceipt *receipt = this;
        const NSNotificationName names[]
            = { NSWindowWillEnterFullScreenNotification, NSWindowDidEnterFullScreenNotification,
                  NSWindowWillExitFullScreenNotification, NSWindowDidExitFullScreenNotification };
        for (int index = 0; index < 4; ++index) {
            m_observers[index] =
                [NSNotificationCenter.defaultCenter addObserverForName:names[index]
                                                                object:m_native
                                                                 queue:nil
                                                            usingBlock:^(NSNotification *notification) {
                                                                ++receipt->m_notifications[index];
                                                                receipt->log(notification.name.UTF8String, index);
                                                            }];
        }
    }

    ~NativeFullscreenReceipt()
    {
        for (id observer : m_observers)
            [NSNotificationCenter.defaultCenter removeObserver:observer];
    }

    int steps() const
    {
        return m_notifications[0] + m_notifications[1] + m_notifications[2] + m_notifications[3];
    }

    bool settled(bool entering) const
    {
        return m_notifications[0] == m_notifications[1] && m_notifications[2] == m_notifications[3]
            && bool(m_native.styleMask & NSWindowStyleMaskFullScreen) == entering;
    }

    void log(const char *event, int direction) const
    {
        std::fprintf(stderr,
            "native fullscreen: event=%s direction=%d elapsed_ms=%lld qt_full=%d native_style_full=%d "
            "will_enter=%d did_enter=%d will_exit=%d did_exit=%d width=%d visibility=%d\n",
            event, direction, static_cast<long long>(m_clock.elapsed()), m_window.fullScreen(),
            bool(m_native.styleMask & NSWindowStyleMaskFullScreen), m_notifications[0], m_notifications[1],
            m_notifications[2], m_notifications[3], m_window.width(), int(m_window.visibility()));
    }

private:
    Spool::NativeAppWindow& m_window;
    NSWindow *m_native;
    id m_observers[4] {};
    int m_notifications[4] {};
    QElapsedTimer m_clock;
};
#endif

} // namespace

SPOOL_TEST_MAIN("mpv-video-item-fullscreen")
{
    const bool vulkan = qgetenv("SPOOL_TEST_RENDER_API") == "vulkan";
    QQuickWindow::setGraphicsApi(vulkan ? QSGRendererInterface::Vulkan : QSGRendererInterface::OpenGL);
#ifdef Q_OS_MACOS
    // Match the app's core-profile request. Cocoa otherwise supplies legacy GL.
    QSurfaceFormat::setDefaultFormat(Spool::platformSurfaceFormat());
#else
    QSurfaceFormat format;
    format.setRenderableType(QSurfaceFormat::OpenGL);
    format.setVersion(3, 3);
    format.setAlphaBufferSize(0);
    QSurfaceFormat::setDefaultFormat(format);
#endif
    QGuiApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");

    QTemporaryDir configuration;
    require(configuration.isValid(), "fullscreen configuration directory opens");
    QFile config(configuration.filePath(QStringLiteral("mpv.conf")));
    require(config.open(QIODevice::WriteOnly) && config.write("ao=null\nhwdec=no\nloop-file=inf\n") > 0,
        "fullscreen playback configuration writes");
    config.close();
    QFile bindings(configuration.filePath(QStringLiteral("input.conf")));
    require(bindings.open(QIODevice::WriteOnly) && bindings.write("F9 set fullscreen yes\nF10 set fullscreen no\n") > 0,
        "custom fullscreen bindings write");
    bindings.close();

    QElapsedTimer syncTimer;
    double syncMs = 0;
    std::atomic<int> renderedWidth { 0 };
    std::atomic<int> swappedWidth { 0 };
    std::atomic<int> swaps { 0 };
#ifdef Q_OS_MACOS
    std::atomic<bool> coreProfile { false };
#endif
    Spool::NativeAppWindow window(QStringLiteral("fullscreen-test"));
    const QSize normalSize = window.screen()->availableSize() / 2;
    window.resize(normalSize);
    Spool::MpvVideoItem video(window.contentItem());
    video.setSize(QSizeF(window.size()));
    QObject::connect(&window, &QWindow::widthChanged, &video, [&] { video.setWidth(window.width()); });
    QObject::connect(&window, &QWindow::heightChanged, &video, [&] { video.setHeight(window.height()); });
    // Qt runs direct connections in registration order. Measure the player
    // callback independently of the window manager's synchronous work.
    QObject::connect(&window, &Spool::NativeAppWindow::fullScreenChanged, &video, [&] { syncTimer.start(); });
    Spool::PlayerController player(&window, nullptr, nullptr, {});
    QObject::connect(
        &window, &Spool::NativeAppWindow::fullScreenChanged, &video, [&] { syncMs = syncTimer.nsecsElapsed() / 1e6; });
    player.setMpvConfigPolicy({ Spool::MpvConfigPolicy::Mode::Custom, configuration.path() });

#ifdef Q_OS_MACOS
    if (!vulkan) {
        QObject::connect(
            &window, &QQuickWindow::beforeRendering, &window,
            [&] {
                if (auto *context = QOpenGLContext::currentContext())
                    coreProfile.store(context->format().profile() == QSurfaceFormat::CoreProfile);
            },
            Qt::DirectConnection);
    }
#endif
    QObject::connect(
        &window, &QQuickWindow::afterRendering, &window, [&] { renderedWidth.store(window.width()); },
        Qt::DirectConnection);
    QObject::connect(
        &window, &QQuickWindow::frameSwapped, &window,
        [&] {
            swappedWidth.store(renderedWidth.load());
            ++swaps;
        },
        Qt::DirectConnection);
    window.show();
    require(waitUntil([&] { return swaps.load() > 0; }), "native window presents its first frame");
#ifdef Q_OS_MACOS
    require(vulkan || coreProfile.load(), "fullscreen OpenGL uses a core profile");
    NativeFullscreenReceipt nativeReceipt(window);
#endif

    // A software renderer can present several old-size frames during one
    // AppKit animation. Give each new frame or native step time to finish,
    // but bound even a window that keeps drawing at the wrong size.
    const auto waitForWindow = [&](bool entering, std::optional<int> previousSwaps = {}) {
        const int fullscreenWidth = window.screen()->size().width();
        const auto progress = [&] {
            int steps = 0;
#ifdef Q_OS_MACOS
            steps = nativeReceipt.steps();
#endif
            return std::tuple(swaps.load(), window.width(), window.visibility(), steps);
        };
        auto last = progress();
        QElapsedTimer elapsed;
        elapsed.start();
        qint64 changedAt = 0;
        bool complete = false;
        SpoolTests::waitForCondition(
            [&] {
                const auto now = progress();
                if (now != last) {
                    last = now;
                    changedAt = elapsed.elapsed();
                }
                complete = window.fullScreen() == entering;
                if (previousSwaps) {
                    // Wayland decorations can alter the restored content size.
                    // Require its configured frame, not a guessed border size.
                    const bool configured = entering ? window.width() == fullscreenWidth
                                                     : window.width() > 0 && window.width() < fullscreenWidth;
                    complete &= configured && swaps.load() > *previousSwaps && swappedWidth.load() == window.width();
                }
#ifdef Q_OS_MACOS
                // A configured frame can arrive before didEnter. Do not start
                // the opposite transition while this one is still in flight.
                complete &= nativeReceipt.settled(entering);
#endif
                return complete || elapsed.elapsed() - changedAt >= 10'000;
            },
            60'000);
        if (!complete) {
#ifdef Q_OS_MACOS
            nativeReceipt.log("timeout", entering);
#endif
            std::fprintf(stderr,
                "fullscreen predicate: entering=%d actual_full=%d width=%d full_width=%d swaps=%d previous=%d "
                "swapped_width=%d exposed=%d visibility=%d elapsed_ms=%lld no_progress_ms=%lld\n",
                entering, window.fullScreen(), window.width(), fullscreenWidth, swaps.load(),
                previousSwaps.value_or(-1), swappedWidth.load(), window.isExposed(), int(window.visibility()),
                static_cast<long long>(elapsed.elapsed()), static_cast<long long>(elapsed.elapsed() - changedAt));
        }
        return complete;
    };

    bool responsive = true;
    double previousGuiTurnMs = processFor(100);
    const auto transitions = [&](const char *state) {
        for (int index = 0; index < 6; ++index) {
            const bool entering = !window.fullScreen();
            const int previousSwaps = swaps.load();
            QElapsedTimer timer;
#ifdef Q_OS_MACOS
            nativeReceipt.log("request", entering);
#endif
            timer.start();
            window.toggleFullScreen();
            const double callMs = timer.nsecsElapsed() / 1e6;
            const double playerSyncMs = syncMs;
#ifdef Q_OS_MACOS
            nativeReceipt.log("requested", entering);
#endif
            require(waitForWindow(entering, previousSwaps),
                "fullscreen transition presents a frame at the configured size");
            const double swapMs = timer.nsecsElapsed() / 1e6;
            const double guiTurnMs = processFor(100);
            // Account for scheduling stalls in the neighboring event-loop turns.
            // Allow four refresh intervals beyond that noise for queuing mpv's update.
            const double syncBudgetMs
                = std::max(previousGuiTurnMs, guiTurnMs) + 4000.0 / window.screen()->refreshRate();
            previousGuiTurnMs = guiTurnMs;
            responsive &= playerSyncMs < syncBudgetMs;
            std::fprintf(stderr,
                "fullscreen: api=%s state=%s direction=%s call_ms=%.3f swap_ms=%.3f sync_ms=%.3f sync_budget_ms=%.3f\n",
                vulkan ? "Vulkan" : "OpenGL", state, entering ? "enter" : "exit", callMs, swapMs, playerSyncMs,
                syncBudgetMs);
        }
    };
    transitions("idle");

    Spool::PlaybackSession session;
    session.itemId = QStringLiteral("fullscreen-fixture");
    session.title = session.itemId;
    session.itemType = QStringLiteral("Movie");
    session.url = QUrl::fromLocalFile(SpoolTests::fixturePath("tests/fixtures/local-thumbnail.mkv")).toString();
    session.playMethod = QStringLiteral("DirectPlay");
    player.play(session);
    require(waitUntil([&] { return player.fileLoaded(); }), "embedded video loads");
    processFor(500);
    transitions("playing");
    player.setPaused(true);
    require(waitUntil([&] { return player.paused(); }), "pause is acknowledged");
    transitions("paused");

    // Waits until the window system has answered every request made so far,
    // however busy the machine is, then lets the answers take effect.
    const auto settle = [&](int milliseconds) {
#ifdef SPOOL_TEST_WAYLAND
        if (const auto *wayland = app.nativeInterface<QNativeInterface::QWaylandApplication>()) {
            // Weston answers a fullscreen request just after the batch that
            // held it, so the second reply comes behind every such answer.
            for (int index = 0; index < 2; ++index)
                require(wl_display_roundtrip(wayland->display()) >= 0, "the compositor answers");
        }
#endif
        processFor(milliseconds);
    };

    // Older asynchronous echoes must not reverse the latest native request.
#ifdef SPOOL_TEST_WAYLAND
    // Also not when they are only seen long after it, from either state.
    const std::vector<int> delays { 0, 400, 400 };
#else
    const std::vector<int> delays { 0 };
#endif
    const bool original = window.fullScreen();
    for (const int lateBy : delays) {
        const bool before = window.fullScreen();
        for (int index = 0; index < 10; ++index) {
            window.toggleFullScreen();
            window.toggleFullScreen();
        }
#ifdef Q_OS_MACOS
        nativeReceipt.log("rapid-requested", before);
#endif
        QThread::msleep(lateBy);
        settle(500);
        require(window.fullScreen() == before, "rapid native requests preserve their final fullscreen state");
        if (lateBy) {
            // One press from here, so that the other direction has its turn.
            window.toggleFullScreen();
            settle(500);
            require(window.fullScreen() != before, "a single press after rapid ones changes the fullscreen state");
        }
    }
    require(window.fullScreen() == original, "each press counted once");
#ifdef SPOOL_TEST_WAYLAND
    // The window shows the answer to the first of two presses while the one to
    // the second is still open. A press then is the third one all the same.
    int answersBetween = 0;
    for (int attempt = 0; attempt < 6; ++attempt) {
        const auto *wayland = app.nativeInterface<QNativeInterface::QWaylandApplication>();
        if (!wayland)
            break;
        const bool before = window.fullScreen();
        window.toggleFullScreen();
        wl_display_flush(wayland->display());
        QThread::msleep(50);
        window.toggleFullScreen();
        QThread::msleep(350);
        const auto shown = [&] { return window.visibility() == QWindow::FullScreen; };
        const bool between = waitUntil([&] { return shown() != before; }, 50);
        answersBetween += between;
        const bool followsPress = window.fullScreen() == before;
        window.toggleFullScreen();
        settle(200);
        require(shown() != before && window.fullScreen() == shown(), "three presses end in the other fullscreen state");
        require(followsPress, "Escape and mpv start from the last press while its answer is open");
    }
    std::fprintf(stderr, "fullscreen: presses between two answers=%d\n", answersBetween);
#endif
    const auto press = [&](int key) {
        require(player.forwardMpvKey(key, Qt::NoModifier, {}, true, false), "custom mpv key press is dispatched");
        require(player.forwardMpvKey(key, Qt::NoModifier, {}, false, false), "custom mpv key release is dispatched");
    };
#ifdef Q_OS_MACOS
    nativeReceipt.log("binding-request", 1);
#endif
    press(Qt::Key_F9);
    require(waitForWindow(true), "custom mpv binding enters native fullscreen");
    settle(100);
    require(window.fullScreen(), "fullscreen echo does not reverse a custom mpv binding");
#ifdef Q_OS_MACOS
    nativeReceipt.log("binding-request", 0);
#endif
    press(Qt::Key_F10);
    require(waitForWindow(false), "custom mpv binding leaves native fullscreen");
    settle(100);
    require(!window.fullScreen(), "windowed echo does not reverse a custom mpv binding");

    player.stop();
    transitions("stopped");
    player.teardownMpv();
    require(responsive, "fullscreen never blocks the GUI awaiting mpv's render timeout");
    return EXIT_SUCCESS;
}

#ifndef SPOOL_TEST_OPENGL_ONLY
namespace {

int vulkanEntry(int argc, char **argv)
{
    qputenv("SPOOL_TEST_RENDER_API", "vulkan");
    return spoolTestBody(argc, argv);
}

[[maybe_unused]] const bool vulkanRegistered
    = ::SpoolTests::registerTest("mpv-video-item-fullscreen-vulkan", &vulkanEntry);

} // namespace
#endif
