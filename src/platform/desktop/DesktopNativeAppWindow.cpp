#include "platform/NativeAppWindow.h"

#include <QExposeEvent>
#include <QGuiApplication>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QStyleHints>

namespace Spool {
struct NativeAppWindow::PlatformData { };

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

NativeAppWindow::~NativeAppWindow() = default;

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
    if (fullScreen())
        showNormal();
    else
        showFullScreen();
    requestActivate();
    emit fullScreenChanged();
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
double NativeAppWindow::mediaVolume() const
{
    return 0;
}
void NativeAppWindow::setMediaVolume(double) { }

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
