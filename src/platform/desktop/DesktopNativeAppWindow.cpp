#include "platform/NativeAppWindow.h"

#include <QDeadlineTimer>
#include <QExposeEvent>
#include <QGuiApplication>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QStyleHints>

namespace Spool {
struct NativeAppWindow::PlatformData {
#ifndef Q_OS_DARWIN
    QDeadlineTimer fullscreenDeadline;
    bool requestedFullscreen = false;
    bool retryFullscreen = false;
    bool reportedFullscreen = false;
#endif
};

NativeAppWindow::NativeAppWindow(const QString& appId, QWindow *parent)
    : QQuickView(parent)
    , m_appId(appId)
    , m_platform(std::make_unique<PlatformData>())
{
    setColor(Qt::black);
    setResizeMode(QQuickView::SizeRootObjectToView);
    setTitle(QStringLiteral("Spool"));
#if defined(SPOOL_APPLE_MOBILE)
    // iOS's own; Qt's default is most of a second.
    QGuiApplication::styleHints()->setMousePressAndHoldInterval(500);
#endif
#ifdef Q_OS_MACOS
    setFlags(flags() | Qt::ExpandedClientAreaHint | Qt::NoTitleBarBackgroundHint);
#endif

#ifndef Q_OS_DARWIN
    connect(this, &QWindow::visibilityChanged, this, [this](Visibility state) {
        auto& data = *m_platform;
        if (state != FullScreen && state != Windowed)
            data.fullscreenDeadline = QDeadlineTimer();
        if (data.reportedFullscreen == fullScreen())
            return;
        data.reportedFullscreen = fullScreen();
        // Keep mpv's observation serial current even for window-manager changes.
        emit fullScreenChanged();

        if (data.fullscreenDeadline.hasExpired() || data.reportedFullscreen == data.requestedFullscreen)
            return;
        if (!data.retryFullscreen) {
            data.fullscreenDeadline = QDeadlineTimer();
            return;
        }
        // Let Qt finish applying this configure before correcting a stale reply.
        // Retry only once so a repeated window-manager action always wins.
        QMetaObject::invokeMethod(
            this,
            [this] {
                auto& data = *m_platform;
                if (data.fullscreenDeadline.hasExpired() || fullScreen() == data.requestedFullscreen)
                    return;
                data.fullscreenDeadline = QDeadlineTimer();
                setVisibility(data.requestedFullscreen ? FullScreen : Windowed);
            },
            Qt::QueuedConnection);
    });
#endif

    // SPOOL_WINDOW_SIZE=1200x1200 opens on a shape no window manager will
    // hand you by dragging. The layout is meant to flow into any of them, and
    // this is how that gets looked at and measured rather than assumed.
#if !defined(SPOOL_APPLE_MOBILE)
    QSize initial(1280, 720);
    static const QRegularExpression geometry(QStringLiteral("^(\\d{2,5})[xX](\\d{2,5})$"));
    const QRegularExpressionMatch match = geometry.match(qEnvironmentVariable("SPOOL_WINDOW_SIZE").trimmed());
    if (match.hasMatch())
        initial = QSize(match.captured(1).toInt(), match.captured(2).toInt());
    resize(initial);
#endif
}

NativeAppWindow::~NativeAppWindow()
{
#ifndef Q_OS_DARWIN
    // QWindow can hide itself after m_platform has been destroyed.
    disconnect(this, &QWindow::visibilityChanged, this, nullptr);
#endif
}

void NativeAppWindow::setVideoUnderlayActive(bool)
{
    // Nothing to get out of the way of here.
}

bool NativeAppWindow::prepareForUiSurface()
{
    if (!isVisible())
        show();
    requestActivate();
    return true;
}

bool NativeAppWindow::prepareForPlaybackSurface()
{
    return prepareForUiSurface();
}

void NativeAppWindow::bringToFront()
{
    if (windowStates().testFlag(Qt::WindowMinimized))
        setWindowStates(windowStates() & ~Qt::WindowMinimized);
    if (!isVisible())
        show();
    raise();
    requestActivate();
}

void NativeAppWindow::toggleFullScreen()
{
#ifndef Q_OS_DARWIN
    auto& data = *m_platform;
    // Only overlapping requests can produce a reply to an earlier press.
    data.retryFullscreen = !data.fullscreenDeadline.hasExpired();
    data.requestedFullscreen = !(data.retryFullscreen ? data.requestedFullscreen : fullScreen());
    data.fullscreenDeadline.setRemainingTime(300);
    setVisibility(data.requestedFullscreen ? FullScreen : Windowed);
#else
    if (fullScreen())
        showNormal();
    else
        showFullScreen();
#endif
    requestActivate();
#ifdef Q_OS_DARWIN
    emit fullScreenChanged();
#endif
}

// The desktop window manager owns this decision; the shell only ever asks
// because Android needs it to.
void NativeAppWindow::setImmersive(bool immersive)
{
    m_immersive = immersive;
#if defined(SPOOL_APPLE_MOBILE)
    if (immersive)
        showFullScreen();
    else
        showMaximized();
#endif
}

void NativeAppWindow::exitToLauncher()
{
    close();
}

// Handset manners; nothing here has them.
void NativeAppWindow::setBackLeavesApp(bool) { }
void NativeAppWindow::leaveApp()
{
    exitToLauncher();
}
void NativeAppWindow::hapticLongPress() { }
bool NativeAppWindow::touchLevelsAvailable() const
{
    return false;
}
double NativeAppWindow::screenBrightness() const
{
    return 0;
}
void NativeAppWindow::setScreenBrightness(double) { }

QString NativeAppWindow::windowId() const
{
    return {};
}

void NativeAppWindow::exposeEvent(QExposeEvent *event)
{
    QQuickView::exposeEvent(event);
}

void NativeAppWindow::resizeEvent(QResizeEvent *event)
{
    QQuickView::resizeEvent(event);
}

void NativeAppWindow::handlePlatformSurfaceCreated()
{
#ifdef Q_OS_MACOS
    configureMacOSTitlebar();
#endif
}

void NativeAppWindow::handlePlatformSurfaceAboutToBeDestroyed() { }

} // namespace Spool
