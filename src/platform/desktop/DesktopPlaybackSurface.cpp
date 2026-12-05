#include "platform/PlatformPlaybackSurface.h"

#include "player/MpvVideoItem.h"

#include <QDebug>
#include <QMetaObject>
#include <QObject>
#include <QtGlobal>

namespace Spool {
namespace {
    QMetaObject::Connection g_renderErrorConnection;
}

bool platformIdleMpvPreparationEnabled()
{
    return qEnvironmentVariable("SPOOL_DISABLE_IDLE_MPV") != QLatin1String("1");
}
MpvOptionProfile::Platform platformMpvOptionProfile()
{
#if defined(Q_OS_ANDROID)
    return MpvOptionProfile::Platform::Android;
#else
    return MpvOptionProfile::Platform::Desktop;
#endif
}
bool platformUsesEmbeddedVideo(const PlaybackSession&, bool)
{
    return true;
}
QString platformPlaybackBackendName(bool)
{
#if defined(SPOOL_APPLE_MOBILE)
    return QStringLiteral("apple-mobile");
#else
    return QStringLiteral("desktop");
#endif
}

bool configurePlatformMpvSurface(mpv_handle *, NativeAppWindow&, bool, bool, QString&)
{
    return true;
}

bool attachPlatformMpvSurface(mpv_handle *handle, bool needsVideoSurface, bool, QObject& context,
    std::function<void(const QString&)> errorHandler, QString& errorMessage)
{
    if (!needsVideoSurface)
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
    videoItem->setMpvHandle(handle);
    return true;
}

void whenPlatformMpvSurfaceReady(bool needsVideoSurface, bool, QObject *context,
    std::function<void(bool ready, const QString& errorMessage)> callback)
{
    if (!callback)
        return;
    if (!needsVideoSurface) {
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

bool releasePlatformMpvSurface(bool)
{
    auto *videoItem = MpvVideoItem::instance();
    if (!videoItem)
        return true;
    return videoItem->releaseMpvHandle();
}

QString platformPreparingStatus(bool needsVideoSurface, bool)
{
    return needsVideoSurface ? QStringLiteral("Preparing libmpv...") : QStringLiteral("Preparing audio...");
}

bool applyPlatformSubtitlePreload(mpv_handle *, const PlaybackSession&, const QString&, QString&)
{
    return true;
}
bool platformUsesBackgroundPlaybackPolicy()
{
#if defined(SPOOL_APPLE_MOBILE)
    return true;
#else
    return false;
#endif
}
void platformAudioTrackChanged(int) { }
void platformVideoSizeChanged(int, int) { }

} // namespace Spool
