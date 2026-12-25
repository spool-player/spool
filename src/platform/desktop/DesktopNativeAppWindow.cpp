#include "platform/NativeAppWindow.h"

#include <QDeadlineTimer>
#include <QExposeEvent>
#include <QRegularExpression>
#include <QResizeEvent>

#ifdef Q_OS_LINUX
#include "platform/linux/WaylandFullscreen.h"
#endif

namespace Spool {
struct NativeAppWindow::PlatformData {
#ifndef Q_OS_DARWIN
    QDeadlineTimer rapidPress;
    bool requestedFullscreen = false;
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
#ifdef Q_OS_MACOS
    setFlags(flags() | Qt::ExpandedClientAreaHint | Qt::NoTitleBarBackgroundHint);
#endif

#ifndef Q_OS_DARWIN
    connect(this, &QWindow::visibilityChanged, this, [this] {
        auto& data = *m_platform;
        if (data.reportedFullscreen == fullScreen())
            return;
        data.reportedFullscreen = fullScreen();
        // Keep mpv's observation serial current even for window-manager changes.
        emit fullScreenChanged();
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
    // A press this soon follows the previous press, not what the window shows:
    // an answer to an earlier one may be on screen for a moment.
    data.requestedFullscreen = !(data.rapidPress.hasExpired() ? fullScreen() : data.requestedFullscreen);
    data.rapidPress.setRemainingTime(300);
    setVisibility(data.requestedFullscreen ? FullScreen : Windowed);
#ifdef Q_OS_LINUX
    requestWaylandFullscreen(this, data.requestedFullscreen);
#endif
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
