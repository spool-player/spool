#include "platform/PlatformPlaybackSurface.h"

#include "platform/NativeAppWindow.h"
#include "player/MpvCore.h"
#include "player/MpvVideoItem.h"

#include <QCoreApplication>
#include <QDebug>
#include <QMetaObject>
#include <QObject>

#include <mpv/client.h>

namespace Spool {
namespace {
    QMetaObject::Connection g_renderErrorConnection;
}

bool platformIdleMpvPreparationEnabled()
{
    // Asked before every play, answered and logged once.
    static const bool enabled = [] {
        const bool value = qEnvironmentVariable("SPOOL_DISABLE_IDLE_MPV") != QLatin1String("1");
        qInfo() << "player: idle mpv preparation" << (value ? "enabled" : "disabled");
        return value;
    }();
    return enabled;
}

MpvOptionProfile::Platform platformMpvOptionProfile()
{
    return MpvOptionProfile::Platform::WebOS;
}
bool platformUsesEmbeddedVideo(const PlaybackSession& session, bool)
{
    return MpvOptionProfile::useWebOSSoftwareVideo(session);
}

QString platformPlaybackBackendName(bool embeddedVideo)
{
    return embeddedVideo ? QStringLiteral("webOS OpenGL software") : QStringLiteral("webOS Starfish");
}

bool configurePlatformMpvSurface(
    MpvCore& core, NativeAppWindow& window, bool needsVideoSurface, bool embeddedVideo, QString& errorMessage)
{
    if (!needsVideoSurface || embeddedVideo)
        return true;
    mpv_handle *handle = core.handle();
    if (MpvOptionProfile::queueProperty(handle, "vo-starfish-window-id", window.windowId().toUtf8())
        && MpvOptionProfile::queueProperty(handle, "vo-starfish-window-width", QByteArray::number(window.width()))
        && MpvOptionProfile::queueProperty(handle, "vo-starfish-window-height", QByteArray::number(window.height()))) {
        return true;
    }
    errorMessage = QCoreApplication::translate("PlaybackSurface", "Failed to configure the native video surface.");
    return false;
}

bool attachPlatformMpvSurface(const std::shared_ptr<MpvCore>& core, bool needsVideoSurface, bool embeddedVideo,
    QObject& context, std::function<void(const QString&)> errorHandler, QString& errorMessage)
{
    if (!needsVideoSurface || !embeddedVideo)
        return true;
    auto *videoItem = MpvVideoItem::instance();
    if (!videoItem) {
        qCritical() << "playback surface: MpvVideoItem instance is missing";
        errorMessage = QCoreApplication::translate(
            "PlaybackSurface", "The software video surface is unavailable. Return to the library and try again.");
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
        "PlaybackSurface", "The software video renderer did not become ready. Return to the library and try again.");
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
    if (!embeddedVideo)
        return;
    if (auto *videoItem = MpvVideoItem::instance())
        videoItem->releaseMpvHandle();
}

bool platformVideoSurfaceThere()
{
    return true;
}

bool applyPlatformSubtitlePreload(
    mpv_handle *handle, const PlaybackSession& session, const QString& preferredLanguage, QString& errorMessage)
{
    const QByteArray streams = MpvOptionProfile::preloadedSubtitleStreams(session, preferredLanguage);
    if (!MpvOptionProfile::queueProperty(handle, "demuxer-preload-subtitle-streams", streams)) {
        errorMessage = QStringLiteral("libmpv rejected the subtitle preload request.");
        return false;
    }
    qInfo() << "player: requested subtitle packet preload streams="
            << (streams.isEmpty() ? QByteArrayLiteral("none") : streams) << "language=" << preferredLanguage;
    return true;
}

bool platformUsesBackgroundPlaybackPolicy()
{
    return true;
}
void platformAudioTrackChanged(int index)
{
    qInfo() << "player: webOS audio track changed" << index;
}
// Starfish is told the video's shape through its own media pipeline, so
// there is no surface here for this to reshape.
void platformVideoSizeChanged(int, int) { }

} // namespace Spool
