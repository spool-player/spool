#include "platform/NativeAppWindow.h"

#include <QExposeEvent>
#include <QGuiApplication>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QStyleHints>

#include <utility>

#ifdef Q_OS_LINUX
#include "platform/linux/WaylandFullscreen.h"
#endif

namespace Spool {
struct NativeAppWindow::PlatformData {
#ifndef SPOOL_APPLE_MOBILE
    int newestRequest = 0;
    bool reportedFullscreen = false;

    static void report(NativeAppWindow *window)
    {
        if (std::exchange(window->m_platform->reportedFullscreen, window->fullScreen()) != window->fullScreen())
            // Keep mpv's observation serial current even for window-manager changes.
            emit window->fullScreenChanged();
    }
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
    // Spool also uses the tab chain for Up and Down. Cocoa's default
    // text-and-lists chain would leave buttons out of both routes.
    QGuiApplication::styleHints()->setTabFocusBehavior(Qt::TabFocusAllControls);
    setFlags(flags() | Qt::ExpandedClientAreaHint | Qt::NoTitleBarBackgroundHint);
#endif

#ifndef SPOOL_APPLE_MOBILE
    connect(this, &QWindow::visibilityChanged, this, [this] { PlatformData::report(this); });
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
#ifndef SPOOL_APPLE_MOBILE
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
    const bool wanted = !fullScreen();
    setVisibility(wanted ? FullScreen : Windowed);
#ifdef Q_OS_LINUX
    // Numbered, because an answer is lost when Qt reconnects to the compositor.
    const auto answered = [this, request = ++m_platform->newestRequest] {
        if (request == m_platform->newestRequest)
            m_openFullScreenRequest.reset();
        PlatformData::report(this);
    };
    m_openFullScreenRequest.reset();
    if (requestWaylandFullscreen(this, wanted, answered))
        m_openFullScreenRequest = wanted;
    PlatformData::report(this);
#endif
#else
    if (fullScreen())
        showNormal();
    else
        showFullScreen();
#endif
    requestActivate();
#ifdef SPOOL_APPLE_MOBILE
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
