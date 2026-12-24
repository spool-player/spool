#pragma once

#include "player/MpvOptionProfile.h"

#include <QString>

#include <functional>
#include <memory>

class QObject;
struct mpv_handle;

namespace Spool {

class MpvCore;
class NativeAppWindow;
struct PlaybackSession;

bool platformIdleMpvPreparationEnabled();
MpvOptionProfile::Platform platformMpvOptionProfile();
// Whether video goes through the Qt scene graph. `directRequested` carries
// the viewer's choice for platforms that offer one; the rest ignore it,
// because what they can do is decided by the file, not by a setting.
bool platformUsesEmbeddedVideo(const PlaybackSession& session, bool directRequested);
QString platformPlaybackBackendName(bool embeddedVideo);

// Whatever the core draws on that is not its own, it keeps until it is gone.
bool configurePlatformMpvSurface(
    MpvCore& core, NativeAppWindow& window, bool needsVideoSurface, bool embeddedVideo, QString& errorMessage);
// For direct output, the handler also hears that mpv took a surface that came
// back while the film played: with an empty message.
bool attachPlatformMpvSurface(const std::shared_ptr<MpvCore>& core, bool needsVideoSurface, bool embeddedVideo,
    QObject& context, std::function<void(const QString&)> errorHandler, QString& errorMessage);
void whenPlatformMpvSurfaceReady(bool needsVideoSurface, bool embeddedVideo, QObject *context,
    std::function<void(bool ready, const QString& errorMessage)> callback);
void releasePlatformMpvSurface(bool embeddedVideo);
// False while the system has taken away what direct output draws on.
bool platformVideoSurfaceThere();
QString platformPreparingStatus(bool needsVideoSurface, bool embeddedVideo);
bool applyPlatformSubtitlePreload(
    mpv_handle *handle, const PlaybackSession& session, const QString& preferredLanguage, QString& errorMessage);

bool platformUsesBackgroundPlaybackPolicy();
void platformAudioTrackChanged(int index);
// The video's display size, once mpv knows it. A platform that hands the
// decoder a surface has to shape that surface itself, because the decoder
// fills whatever it is given and a mismatch stretches the picture. Ignored
// where the scene graph already letterboxes.
void platformVideoSizeChanged(int width, int height);

} // namespace Spool
