#include "platform/NativeAppWindow.h"
#include "platform/PlatformCapabilities.h"

#include <QCoreApplication>
#include <QExposeEvent>
#include <QJniEnvironment>
#include <QJniObject>
#include <QPointer>
#include <QResizeEvent>
#include <QStyleHints>

#include <video/out/android_overlay.h>

#include <algorithm>

namespace Spool {

struct NativeAppWindow::PlatformData {
    // Where mpv draws subtitles when the video plane is not ours to draw on.
    // MediaCodec owns that surface; this is the layer Qt already keeps above
    // it, reached by exactly the two calls the Starfish output uses on webOS.
    struct OverlayImageBuffer {
        QImage image;
        int x = 0;
        int y = 0;
    };

    explicit PlatformData(NativeAppWindow *window)
        : owner(window)
    {
    }

    NativeAppWindow *owner = nullptr;

    static uint8_t *overlayAcquire(void *data, int x, int y, int width, int height, int *stride, void **buffer)
    {
        auto *platform = static_cast<PlatformData *>(data);
        if (!platform || !platform->owner || !stride || !buffer || width <= 0 || height <= 0)
            return nullptr;
        static_assert(Q_BYTE_ORDER == Q_LITTLE_ENDIAN, "OSD direct path assumes little-endian QImage layout");
        auto *frame = new OverlayImageBuffer { QImage(width, height, QImage::Format_ARGB32_Premultiplied), x, y };
        if (frame->image.isNull()) {
            delete frame;
            return nullptr;
        }
        *stride = frame->image.bytesPerLine();
        *buffer = frame;
        return frame->image.bits();
    }

    static void overlayPresent(void *data, void *buffer, bool visible)
    {
        auto *platform = static_cast<PlatformData *>(data);
        auto *frame = static_cast<OverlayImageBuffer *>(buffer);
        if (!platform || !platform->owner) {
            delete frame;
            return;
        }
        if (!visible || !frame || frame->image.isNull()) {
            delete frame;
            platform->owner->scheduleOverlayImage({});
            return;
        }
        platform->owner->scheduleOverlayImage(std::move(frame->image), frame->x, frame->y);
        delete frame;
    }
};

NativeAppWindow::NativeAppWindow(const QString& appId, QWindow *parent)
    : QQuickView(parent)
    , m_appId(appId)
    , m_platform(std::make_unique<PlatformData>(this))
{
    setColor(Qt::black);
    setResizeMode(QQuickView::SizeRootObjectToView);
    setTitle(QStringLiteral("Spool"));
    android_overlay_set_callbacks(&PlatformData::overlayAcquire, &PlatformData::overlayPresent, m_platform.get());
    if (platformCapabilities().isTV)
        return;
    // Back may take a wider strip on one side. Read the decor insets on
    // Android's UI thread, including after a fold or a navigation mode change.
    const auto updateGestures = [this] {
        using Android = QNativeInterface::QAndroidApplication;
        if (Android::sdkVersion() < 29)
            return;
        Android::runOnAndroidMainThread([window = QPointer(this)] {
            if (!Android::isActivityContext())
                return;
            const QJniObject activity = Android::context();
            const auto decor = activity.callObjectMethod("getWindow", "()Landroid/view/Window;")
                                   .callObjectMethod("getDecorView", "()Landroid/view/View;");
            const auto insets = decor.callObjectMethod("getRootWindowInsets", "()Landroid/view/WindowInsets;");
            if (!insets.isValid())
                return;
            const auto gestures = insets.callObjectMethod("getSystemGestureInsets", "()Landroid/graphics/Insets;");
            const QPointF edges(gestures.getField<jint>("left"), gestures.getField<jint>("right"));
            QMetaObject::invokeMethod(
                qApp,
                [window, edges] {
                    if (window)
                        window->setProperty("gestureInsets", edges / window->devicePixelRatio());
                },
                Qt::QueuedConnection);
        });
    };
    connect(this, &QWindow::activeChanged, this, updateGestures);
    connect(this, &QWindow::widthChanged, this, updateGestures);
    connect(this, &QWindow::heightChanged, this, updateGestures);
    connect(this, &QWindow::safeAreaMarginsChanged, this, updateGestures);
    // The interface is dark whatever the system's theme, and so must be what
    // the clock and the gesture bar are drawn for.
    QStyleHints *hints = QGuiApplication::styleHints();
    hints->setColorScheme(Qt::ColorScheme::Dark);
    // Accessibility settings can make this longer.
    hints->setMousePressAndHoldInterval(
        QJniObject::callStaticMethod<jint>("android/view/ViewConfiguration", "getLongPressTimeout"));
}

NativeAppWindow::~NativeAppWindow()
{
    android_overlay_set_callbacks(nullptr, nullptr, nullptr);
}

void NativeAppWindow::setVideoUnderlayActive(bool active)
{
    // Black is right for everything else: it is what the launch screen hands
    // over to and what letterboxing should be. During direct playback it is
    // the one thing that would hide the video plane underneath.
    setColor(active ? QColor(0, 0, 0, 0) : Qt::black);
}

namespace {

    void showImmersive(QQuickView& window, bool immersive)
    {
        if (immersive)
            window.showFullScreen();
        else
            window.showMaximized();
    }

} // namespace

// The first show, after QML has finished loading. The shell states whether it
// wants the whole panel while it is still being created; showing from there
// would expose the window and deliver every queued window-system event from
// inside QML's finalize pass, to a scene that is not complete yet.
bool NativeAppWindow::prepareForUiSurface()
{
    if (!isVisible())
        showImmersive(*this, m_immersive);
    requestActivate();
    return true;
}

bool NativeAppWindow::prepareForPlaybackSurface()
{
    return prepareForUiSurface();
}

void NativeAppWindow::bringToFront()
{
    if (!isVisible())
        showImmersive(*this, m_immersive);
    requestActivate();
}

void NativeAppWindow::toggleFullScreen()
{
    setImmersive(!m_immersive);
}

// Browsing shares the screen with the system: the clock, the notifications
// and the gesture bar all stay where the user expects them, and the interface
// is inset to clear them. Only playback takes the whole panel.
void NativeAppWindow::setImmersive(bool immersive)
{
    m_immersive = immersive;
    if (isVisible())
        showImmersive(*this, immersive);
}

// Back at the top of the stack is how an Android app is left, and until now
// nothing here had anywhere to send it: the press did nothing and the only way
// out was the launcher itself. Finishing the task rather than quitting the
// process is what the system expects -- the app leaves the screen at once, and
// Android decides when to reclaim it.
void NativeAppWindow::exitToLauncher()
{
    QNativeInterface::QAndroidApplication::runOnAndroidMainThread([]() {
        QJniObject activity = QNativeInterface::QAndroidApplication::context();
        if (activity.isValid())
            activity.callMethod<void>("finishAndRemoveTask");
    });
}

namespace {

    // The app's own activity. Test bundles run under it too.
    QJniObject spoolActivity()
    {
        const QJniObject activity = QNativeInterface::QAndroidApplication::context();
        const bool ours = activity.isValid()
            && QJniEnvironment()->IsInstanceOf(
                activity.object(), QJniEnvironment().findClass("com/sachk/spool/SpoolActivity"));
        return ours ? activity : QJniObject();
    }

} // namespace

void NativeAppWindow::setBackLeavesApp(bool leaves)
{
    if (const QJniObject activity = spoolActivity(); activity.isValid())
        activity.callMethod<void>("setBackLeavesApp", "(Z)V", jboolean(leaves));
}

// What the system does with Back at the root itself, for the versions that
// leave it to the app: the task goes behind the launcher and stays as it was.
void NativeAppWindow::leaveApp()
{
    QNativeInterface::QAndroidApplication::runOnAndroidMainThread([]() {
        const QJniObject activity = QNativeInterface::QAndroidApplication::context();
        if (activity.isValid())
            activity.callMethod<jboolean>("moveTaskToBack", "(Z)Z", jboolean(true));
    });
}

void NativeAppWindow::hapticLongPress()
{
    if (const QJniObject activity = spoolActivity(); activity.isValid())
        activity.callMethod<void>("hapticLongPress");
}

bool NativeAppWindow::touchLevelsAvailable() const
{
    return true;
}

double NativeAppWindow::screenBrightness() const
{
    if (m_ownScreenBrightness >= 0)
        return m_ownScreenBrightness;
    const QJniObject activity = spoolActivity();
    return activity.isValid() ? double(activity.callMethod<jfloat>("systemBrightness")) : 0;
}

void NativeAppWindow::setScreenBrightness(double level)
{
    m_ownScreenBrightness = level < 0 ? -1 : std::min(level, 1.0);
    if (const QJniObject activity = spoolActivity(); activity.isValid())
        activity.callMethod<void>("setScreenBrightness", "(F)V", jfloat(level));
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

void NativeAppWindow::handlePlatformSurfaceCreated() { }
void NativeAppWindow::handlePlatformSurfaceAboutToBeDestroyed() { }

} // namespace Spool
