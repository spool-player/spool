#include "platform/PlatformPlaybackSurface.h"

#include "media/MediaTypes.h"
#include "platform/NativeAppWindow.h"
#include "player/AndroidDirectOutput.h"
#include "player/AndroidVideoPolicy.h"
#include "player/MpvCore.h"
#include "player/MpvVideoItem.h"

#include <QCoreApplication>
#include <QDebug>
#include <QHash>
#include <QJniObject>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QThreadPool>
#include <QUrl>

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

    // The Android UI thread waits this long for mpv to let go of a surface that
    // is being taken away. Android calls it a hang after five seconds.
    constexpr int kSurfaceReleaseMs = 2000;

    class DirectView;

    struct DirectSurface : AndroidDirectOutput {
        // A global reference: the local one the callback is handed dies with
        // the JNI frame.
        QJniObject surface;
        // The latest view, so that a late core hides only its own.
        DirectView *view = nullptr;
        // Whether that view's core plays on. One that is torn down takes no
        // new surface.
        bool playing = false;
        // Tells the player whether mpv took the new surface of a film that plays.
        std::function<void(quint64 number, bool accepted)> answered;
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
    //
    // Android takes the Surface away whenever the app leaves the screen, and
    // makes another when it is back. The core closes its video output for the
    // one and opens it again for the other. That keeps the video track
    // selected. Switching the track off would throw away what is buffered of
    // it: new requests, and on a live stream no picture until the buffered
    // sound has been played.
    class DirectView final {
    public:
        explicit DirectView(MpvCore& core)
            : m_core(core.weak_from_this())
        {
            // One at a time, in the order in which Android takes and gives.
            m_switches.setMaxThreadCount(1);

            DirectSurface& state = directSurface();
            const QMutexLocker locker(&state.mutex);
            state.view = this;
            state.set(State::Closed);
            state.renew(false);
            state.playing = true;
            state.answered = {};
            state.surface = QJniObject();
            // Gone already, unless its core is stuck.
            callBridge("hide");
            callBridge("show");
        }
        ~DirectView()
        {
            DirectSurface& state = directSurface();
            const QMutexLocker locker(&state.mutex);
            if (state.view != this)
                return;
            state.view = nullptr;
            state.set(State::Closed);
            state.renew(false);
            callBridge("hide");
        }
        Q_DISABLE_COPY_MOVE(DirectView)

        // With the state locked, on the Android UI thread.
        void surfaceReady(quint64 number)
        {
            switchOutput([this, number](mpv_handle *handle) {
                DirectSurface& state = directSurface();
                {
                    const QMutexLocker locker(&state.mutex);
                    if (!state.playing || !state.setFor(number, State::Pending))
                        return;
                    m_surface = state.surface;
                }
                // wid is UPDATE_VO rather than fixed, so setting it after
                // mpv_initialize, like webOS sets its Starfish window, still
                // reaches the VO.
                auto wid = static_cast<int64_t>(reinterpret_cast<intptr_t>(m_surface.object<jobject>()));
                const bool accepted = mpv_set_property(handle, "wid", MPV_FORMAT_INT64, &wid) >= 0
                    && mpv_set_property_string(handle, "vo", m_output.constData()) >= 0;
                const QMutexLocker locker(&state.mutex);
                if (!accepted)
                    qCritical() << "playback surface: mpv refused the android video surface";
                if (state.setFor(number, accepted ? State::Open : State::Refused) && state.playing && state.answered)
                    state.answered(number, accepted);
            });
        }
        void surfaceLost()
        {
            switchOutput([this](mpv_handle *handle) {
                const bool closed = mpv_set_property_string(handle, "vo", "null") >= 0;
                DirectSurface& state = directSurface();
                const QMutexLocker locker(&state.mutex);
                if (closed && state.view == this)
                    state.set(State::Closed);
            });
        }

    private:
        using State = AndroidDirectOutput::State;

        // mpv answers when it gets to it, so the Android UI thread cannot ask.
        void switchOutput(std::function<void(mpv_handle *)> change)
        {
            m_switches.start([this, core = m_core, change = std::move(change)] {
                const auto alive = core.lock();
                if (!alive)
                    return;
                if (m_output.isEmpty()) {
                    char *output = mpv_get_property_string(alive->handle(), "vo");
                    m_output = output;
                    mpv_free(output);
                }
                change(alive->handle());
            });
        }

        const std::weak_ptr<MpvCore> m_core;
        QByteArray m_output;
        QJniObject m_surface;
        QThreadPool m_switches;
    };
}

extern "C" JNIEXPORT void JNICALL Java_com_sachk_spool_VideoSurfaceBridge_nativeSurfaceReady(
    JNIEnv *, jclass, jobject surface)
{
    DirectSurface& state = directSurface();
    const QMutexLocker locker(&state.mutex);
    state.surface = QJniObject(surface);
    const quint64 number = state.renew(state.surface.isValid());
    qInfo() << "playback surface: android video surface ready" << state.surface.isValid();
    if (state.view)
        state.view->surfaceReady(number);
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
    state.surface = QJniObject();
    state.renew(false);
    if (state.view)
        state.view->surfaceLost();
    // Android takes it back when this returns.
    if (!state.waitFor(AndroidDirectOutput::State::Closed, kSurfaceReleaseMs))
        qCritical() << "playback surface: mpv still draws in the android video surface that goes";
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
        errorMessage = QCoreApplication::translate(
            "PlaybackSurface", "The video surface is unavailable. Return to the library and try again.");
        return false;
    }
    core.keep(std::make_shared<DirectView>(core));
    DirectSurface& state = directSurface();
    QMutexLocker locker(&state.mutex);
    if (!state.waitFor(AndroidDirectOutput::State::Open, kSurfaceWaitMs)) {
        qCritical() << "playback surface: android video surface did not arrive";
        errorMessage = QCoreApplication::translate(
            "PlaybackSurface", "The video surface did not become ready. Return to the library and try again.");
        return false;
    }
    locker.unlock();
    mpv_handle *handle = core.handle();

    // The video output places nothing itself -- the Java view is sized to the
    // frame and centred -- but it still has to know the window to work out
    // where subtitles belong, black bars included. In panel pixels, which is
    // what it rasterises the OSD in.
    const qreal ratio = window.devicePixelRatio() > 0 ? window.devicePixelRatio() : 1.0;
    const auto windowWidth = QByteArray::number(qRound(window.width() * ratio));
    const auto windowHeight = QByteArray::number(qRound(window.height() * ratio));
    MpvOptionProfile::queueProperty(handle, "vo-mediacodec-embed-window-width", windowWidth);
    MpvOptionProfile::queueProperty(handle, "vo-mediacodec-embed-window-height", windowHeight);

    // Nothing Qt paints may hide the video plane underneath it.
    window.setVideoUnderlayActive(true);
    g_underlaidWindow = &window;
    return true;
}

bool attachPlatformMpvSurface(const std::shared_ptr<MpvCore>& core, bool needsVideoSurface, bool embeddedVideo,
    QObject& context, std::function<void(const QString&)> errorHandler, QString& errorMessage)
{
    if (!needsVideoSurface)
        return true;
    if (!embeddedVideo) {
        DirectSurface& state = directSurface();
        const QMutexLocker locker(&state.mutex);
        state.answered = [&context, errorHandler = std::move(errorHandler)](quint64 number, bool accepted) {
            QMetaObject::invokeMethod(
                &context,
                [errorHandler, number, accepted] {
                    DirectSurface& state = directSurface();
                    QMutexLocker locker(&state.mutex);
                    if (!state.counts(number))
                        return; // The app has left again.
                    locker.unlock();
                    errorHandler(accepted ? QString() : QStringLiteral("mpv refused the video surface"));
                },
                Qt::QueuedConnection);
        };
        return true;
    }
    auto *videoItem = MpvVideoItem::instance();
    if (!videoItem) {
        qCritical() << "playback surface: MpvVideoItem instance is missing";
        errorMessage = QCoreApplication::translate(
            "PlaybackSurface", "The video surface is unavailable. Return to the library and try again.");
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
    const QString unavailable = QCoreApplication::translate(
        "PlaybackSurface", "The video renderer did not become ready. Return to the library and try again.");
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
        {
            DirectSurface& state = directSurface();
            const QMutexLocker locker(&state.mutex);
            state.playing = false;
            state.answered = {};
        }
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

bool platformVideoSurfaceThere()
{
    DirectSurface& state = directSurface();
    const QMutexLocker locker(&state.mutex);
    return !state.playing || state.surfaceThere;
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
