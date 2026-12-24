#include "platform/PlatformPlaybackSurface.h"

#include "media/MediaTypes.h"
#include "platform/NativeAppWindow.h"
#include "player/AndroidVideoPolicy.h"
#include "player/MpvCore.h"
#include "player/MpvVideoItem.h"

#include <QCoreApplication>
#include <QDebug>
#include <QHash>
#include <QJniObject>
#include <QMetaObject>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QUrl>
#include <QWaitCondition>

#include <mpv/client.h>

namespace Spool {
namespace {
    constexpr const char *kBridge = "com/sachk/spool/VideoSurfaceBridge";
    // The Android UI thread regularly blocks on the Qt thread, so waiting on
    // it is a deadlock waiting to happen. Bounded, so a surface that never
    // arrives fails the playback rather than hanging the app.
    constexpr int kSurfaceWaitMs = 3000;

    QMetaObject::Connection g_renderErrorConnection;
    // Held so the window's opaque background can be put back when direct
    // playback ends. Nothing else has both the window and the moment.
    QPointer<NativeAppWindow> g_underlaidWindow;

    struct DirectSurface {
        QMutex mutex;
        QWaitCondition arrived;
        // A global reference: the local one the callback is handed dies with
        // the JNI frame.
        QJniObject surface;
        bool present = false;
        // Counts the views shown, so that a late core hides only its own.
        quint64 view = 0;
    };

    DirectSurface& directSurface()
    {
        static DirectSurface surface;
        return surface;
    }

    QJniObject activity()
    {
        return QNativeInterface::QAndroidApplication::context();
    }

    void callBridge(const char *method)
    {
        const QJniObject context = activity();
        if (context.isValid())
            QJniObject::callStaticMethod<void>(kBridge, method, "(Landroid/app/Activity;)V", context.object<jobject>());
    }

    // The view one core draws in directly, and that core's own reference to
    // its Surface. MediaCodec may use both until the core is gone.
    class DirectView final {
    public:
        DirectView()
        {
            DirectSurface& state = directSurface();
            const QMutexLocker locker(&state.mutex);
            m_view = ++state.view;
            state.present = false;
            state.surface = QJniObject();
            // Gone already, unless its core is stuck.
            callBridge("hide");
            callBridge("show");
        }
        ~DirectView()
        {
            DirectSurface& state = directSurface();
            const QMutexLocker locker(&state.mutex);
            if (state.view == m_view)
                callBridge("hide");
        }
        Q_DISABLE_COPY_MOVE(DirectView)

        jobject waitForSurface()
        {
            DirectSurface& state = directSurface();
            const QMutexLocker locker(&state.mutex);
            if (!state.present)
                state.arrived.wait(&state.mutex, kSurfaceWaitMs);
            m_surface = state.surface;
            return m_surface.object<jobject>();
        }

    private:
        quint64 m_view = 0;
        QJniObject m_surface;
    };
}

extern "C" JNIEXPORT void JNICALL Java_com_sachk_spool_VideoSurfaceBridge_nativeSurfaceReady(
    JNIEnv *, jclass, jobject surface)
{
    DirectSurface& state = directSurface();
    const QMutexLocker locker(&state.mutex);
    state.surface = QJniObject(surface);
    state.present = state.surface.isValid();
    qInfo() << "playback surface: android video surface ready" << state.present;
    state.arrived.wakeAll();
}

extern "C" JNIEXPORT void JNICALL Java_com_sachk_spool_VideoSurfaceBridge_nativeSurfaceResized(
    JNIEnv *, jclass, jint width, jint height)
{
    qInfo() << "playback surface: android video surface" << width << "x" << height;
}

extern "C" JNIEXPORT void JNICALL Java_com_sachk_spool_VideoSurfaceBridge_nativeSurfaceLost(JNIEnv *, jclass)
{
    DirectSurface& state = directSurface();
    const QMutexLocker locker(&state.mutex);
    state.present = false;
    state.surface = QJniObject();
    qInfo() << "playback surface: android video surface lost";
}

bool platformIdleMpvPreparationEnabled()
{
    return qEnvironmentVariable("SPOOL_DISABLE_IDLE_MPV") != QLatin1String("1");
}

MpvOptionProfile::Platform platformMpvOptionProfile()
{
    return MpvOptionProfile::Platform::Android;
}

namespace {
    // MediaCodec's name for a source video codec, or empty when there is no
    // single one to ask about.
    QString mediaCodecMime(const QString& codec)
    {
        const QString name = codec.toLower();
        if (name == QLatin1String("hevc") || name == QLatin1String("h265"))
            return QStringLiteral("video/hevc");
        if (name == QLatin1String("h264") || name == QLatin1String("avc"))
            return QStringLiteral("video/avc");
        if (name == QLatin1String("av1"))
            return QStringLiteral("video/av01");
        if (name == QLatin1String("vp9"))
            return QStringLiteral("video/x-vnd.on2.vp9");
        if (name == QLatin1String("vp8"))
            return QStringLiteral("video/x-vnd.on2.vp8");
        if (name == QLatin1String("mpeg2video") || name == QLatin1String("mpeg2"))
            return QStringLiteral("video/mpeg2");
        if (name == QLatin1String("mpeg4"))
            return QStringLiteral("video/mp4v-es");
        return {};
    }

    bool hasHardwareDecoder(const MediaStreamInfo& stream)
    {
        const QString mime = mediaCodecMime(stream.codec);
        if (mime.isEmpty())
            return false;
        return QJniObject::callStaticMethod<jboolean>(kBridge, "hasHardwareDecoder",
            "(Ljava/lang/String;IILjava/lang/String;ID)Z", QJniObject::fromString(mime).object<jstring>(),
            jint(stream.width), jint(stream.height), QJniObject::fromString(stream.profile).object<jstring>(),
            jint(stream.bitDepth), jdouble(stream.frameRate));
    }
}

bool platformUsesEmbeddedVideo(const PlaybackSession& session, bool directRequested)
{
    // Embedded means "through the Qt scene graph". Direct is the opposite of
    // it and what the viewer asked for, unless the device cannot decode this
    // video in hardware: direct output would then show nothing, while the
    // rendered path decodes in software (dav1d for AV1).
    return androidUsesEmbeddedVideo(session, directRequested, hasHardwareDecoder);
}

QString platformPlaybackBackendName(bool embeddedVideo)
{
    return embeddedVideo ? QStringLiteral("libmpv OpenGL ES") : QStringLiteral("MediaCodec surface");
}

bool configurePlatformMpvSurface(
    MpvCore& core, NativeAppWindow& window, bool needsVideoSurface, bool embeddedVideo, QString& errorMessage)
{
    if (!needsVideoSurface || embeddedVideo)
        return true;

    if (!activity().isValid()) {
        errorMessage = QStringLiteral("The video surface is unavailable. Return to the library and try again.");
        return false;
    }
    const auto view = std::make_shared<DirectView>();
    core.keep(view);
    const jobject surface = view->waitForSurface();
    if (!surface) {
        qCritical() << "playback surface: android video surface did not arrive";
        errorMessage = QStringLiteral("The video surface did not become ready. Return to the library and try again.");
        return false;
    }
    mpv_handle *handle = core.handle();

    // wid is UPDATE_VO rather than fixed, so setting it here -- after
    // mpv_initialize, like webOS sets its Starfish window -- still reaches the
    // VO when it is created.
    auto wid = static_cast<int64_t>(reinterpret_cast<intptr_t>(surface));
    if (mpv_set_property(handle, "wid", MPV_FORMAT_INT64, &wid) < 0) {
        errorMessage = QStringLiteral("Failed to configure the native video surface.");
        return false;
    }
    // The video output places nothing itself -- the Java view is sized to the
    // frame and centred -- but it still has to know the window to work out
    // where subtitles belong, black bars included. In panel pixels, which is
    // what it rasterises the OSD in.
    const qreal ratio = window.devicePixelRatio() > 0 ? window.devicePixelRatio() : 1.0;
    const auto windowWidth = QByteArray::number(qRound(window.width() * ratio));
    const auto windowHeight = QByteArray::number(qRound(window.height() * ratio));
    mpv_set_property_string(handle, "vo-mediacodec-embed-window-width", windowWidth.constData());
    mpv_set_property_string(handle, "vo-mediacodec-embed-window-height", windowHeight.constData());

    // Nothing Qt paints may hide the video plane underneath it.
    window.setVideoUnderlayActive(true);
    g_underlaidWindow = &window;
    return true;
}

bool attachPlatformMpvSurface(const std::shared_ptr<MpvCore>& core, bool needsVideoSurface, bool embeddedVideo,
    QObject& context, std::function<void(const QString&)> errorHandler, QString& errorMessage)
{
    if (!needsVideoSurface || !embeddedVideo)
        return true;
    auto *videoItem = MpvVideoItem::instance();
    if (!videoItem) {
        qCritical() << "playback surface: MpvVideoItem instance is missing";
        errorMessage = QStringLiteral("The video surface is unavailable. Return to the library and try again.");
        return false;
    }
    QObject::disconnect(g_renderErrorConnection);
    g_renderErrorConnection = QObject::connect(videoItem, &MpvVideoItem::renderError, &context,
        [errorHandler = std::move(errorHandler)](const QString& message) { errorHandler(message); });
    videoItem->setMpvHandle(core);
    return true;
}

void whenPlatformMpvSurfaceReady(bool needsVideoSurface, bool embeddedVideo, QObject *context,
    std::function<void(bool ready, const QString& errorMessage)> callback)
{
    if (!callback)
        return;
    if (!needsVideoSurface || !embeddedVideo) {
        callback(true, {});
        return;
    }
    auto *videoItem = MpvVideoItem::instance();
    const QString unavailable
        = QStringLiteral("The video renderer did not become ready. Return to the library and try again.");
    if (!videoItem) {
        callback(false, unavailable);
        return;
    }
    videoItem->whenRenderContextReady(context, 5000, [callback = std::move(callback), unavailable](bool ready) {
        callback(ready, ready ? QString() : unavailable);
    });
}

void releasePlatformMpvSurface(bool embeddedVideo)
{
    if (!embeddedVideo) {
        // mpv is still running and may draw into the view until its core is
        // gone, which takes the view away. Cover it with the interface now.
        if (g_underlaidWindow) {
            g_underlaidWindow->setVideoUnderlayActive(false);
            g_underlaidWindow = nullptr;
        }
        return;
    }
    if (auto *videoItem = MpvVideoItem::instance())
        videoItem->releaseMpvHandle();
}

QString platformPreparingStatus(bool needsVideoSurface, bool embeddedVideo)
{
    if (!needsVideoSurface)
        return QStringLiteral("Preparing audio...");
    return embeddedVideo ? QStringLiteral("Preparing libmpv...") : QStringLiteral("Preparing direct playback...");
}

bool applyPlatformSubtitlePreload(mpv_handle *, const PlaybackSession&, const QString&, QString&)
{
    return true;
}

bool platformUsesBackgroundPlaybackPolicy()
{
    return false;
}

void platformAudioTrackChanged(int) { }

void platformVideoSizeChanged(int width, int height)
{
    if (!g_underlaidWindow || width <= 0 || height <= 0)
        return;
    const QJniObject context = activity();
    if (!context.isValid())
        return;
    QJniObject::callStaticMethod<void>(kBridge, "setVideoSize", "(Landroid/app/Activity;II)V",
        context.object<jobject>(), static_cast<jint>(width), static_cast<jint>(height));
}

} // namespace Spool
