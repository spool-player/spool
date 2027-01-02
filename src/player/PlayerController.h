#pragma once

#include "../app/StreamingCachePolicy.h"
#include "../media/MediaTypes.h"
#include "../platform/MpvConfigPolicy.h"
#include "../platform/PlatformSystemProbes.h"
#include "AudioFilters.h"
#include "LinkMeter.h"
#include "MediaSegmentTracker.h"
#include "MpvLifecycle.h"
#include "MpvOptionProfile.h"
#include "PlaybackFailurePolicy.h"
#include "PlaybackPositionTracker.h"
#include "PlaybackReporter.h"
#include "PlaybackTimeline.h"
#include "PlaybackTrackState.h"
#include "QueueStall.h"
#include "RenderTargetProfile.h"

#include <QByteArray>
#include <QByteArrayList>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QHash>
#include <QMargins>
#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QSemaphore>
#include <QSslCertificate>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVariant>

#include "../common/LentFile.h"

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

struct mpv_handle;

namespace Spool {

class NativeAppWindow;
class PlaybackSource;
class TlsTrustController;
class TrickplayService;
class PlatformPerformanceSampler;

class PlayerController final : public QObject {
    Q_OBJECT
    friend struct AppleMediaControlsTestAccess;
    friend struct AppControllerTestAccess;
    friend struct PlayerControllerTestAccess;
    friend struct PlayProblemTestAccess;
    friend struct LocalCommandServerTestAccess;
    Q_PROPERTY(bool visible READ visible NOTIFY visibleChanged)
    Q_PROPERTY(bool sessionActive READ sessionActive NOTIFY sessionActiveChanged)
    Q_PROPERTY(bool fileLoaded READ fileLoaded NOTIFY playbackStateChanged)
    Q_PROPERTY(bool hdrPlayback READ hdrPlayback NOTIFY hdrPlaybackChanged)
    Q_PROPERTY(QString mediaKind READ mediaKind NOTIFY playbackStateChanged)
    Q_PROPERTY(bool paused READ paused NOTIFY playbackStateChanged)
    Q_PROPERTY(QString title READ title NOTIFY playbackStateChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY playbackStateChanged)
    Q_PROPERTY(bool buffering READ buffering NOTIFY playbackStateChanged)
    Q_PROPERTY(bool bufferingShown READ bufferingShown NOTIFY playbackStateChanged)
    Q_PROPERTY(bool seeking READ seeking NOTIFY playbackStateChanged)
    Q_PROPERTY(bool seekable READ seekable NOTIFY playbackStateChanged)
    Q_PROPERTY(bool live READ live NOTIFY playbackStateChanged)
    Q_PROPERTY(bool debugOsdVisible READ debugOsdVisible NOTIFY playbackStateChanged)
    Q_PROPERTY(QString mpvStatsPage MEMBER m_mpvStatsPage NOTIFY mpvStatsPageChanged)
    Q_PROPERTY(bool embeddedVideoOutput READ embeddedVideoOutput NOTIFY playbackStateChanged)
    Q_PROPERTY(qint64 decoderDroppedFrames READ decoderDroppedFrames NOTIFY performanceStatsChanged)
    Q_PROPERTY(qint64 outputDroppedFrames READ outputDroppedFrames NOTIFY performanceStatsChanged)
    Q_PROPERTY(qint64 delayedFrames READ delayedFrames NOTIFY performanceStatsChanged)
    Q_PROPERTY(double outputFps READ outputFps NOTIFY performanceStatsChanged)
    Q_PROPERTY(double containerFps READ containerFps NOTIFY performanceStatsChanged)
    Q_PROPERTY(QStringList subtitleTracks READ subtitleTracks NOTIFY tracksChanged)
    Q_PROPERTY(int selectedSubtitleIndex READ selectedSubtitleIndex NOTIFY tracksChanged)
    Q_PROPERTY(int secondarySubtitleIndex READ secondarySubtitleIndex NOTIFY tracksChanged)
    Q_PROPERTY(QString pictureMode READ pictureMode NOTIFY playbackStateChanged)
    // The shape of the picture on screen, or 0 where it fills whatever it is given.
    Q_PROPERTY(double videoAspect READ videoAspect NOTIFY playbackStateChanged)
    Q_PROPERTY(bool pictureModeAvailable READ pictureModeAvailable NOTIFY playbackStateChanged)
    Q_PROPERTY(QString playbackMethod READ playbackMethod NOTIFY playbackStateChanged)
    Q_PROPERTY(QString conversionExplanation READ conversionExplanation NOTIFY playbackStateChanged)
    Q_PROPERTY(QStringList audioTracks READ audioTracks NOTIFY tracksChanged)
    Q_PROPERTY(int selectedAudioIndex READ selectedAudioIndex NOTIFY tracksChanged)
    Q_PROPERTY(bool backAllowed READ backAllowed NOTIFY playbackStateChanged)
    Q_PROPERTY(QPointF bufferedRange READ bufferedRange NOTIFY bufferedRangeChanged)
    Q_PROPERTY(int cacheAheadMiB READ cacheAheadMiB NOTIFY cacheTargetChanged)
    Q_PROPERTY(int cacheBehindMiB READ cacheBehindMiB NOTIFY cacheTargetChanged)
    Q_PROPERTY(double positionSeconds READ positionSeconds NOTIFY positionChanged)
    Q_PROPERTY(double durationSeconds READ durationSeconds NOTIFY durationChanged)
    Q_PROPERTY(QVariantList chapters READ chapters NOTIFY chaptersChanged)
    Q_PROPERTY(bool hasChapters READ hasChapters NOTIFY chaptersChanged)
    Q_PROPERTY(int currentChapter READ currentChapter NOTIFY chaptersChanged)
    Q_PROPERTY(QString levellingInfo READ levellingInfo NOTIFY tracksChanged)
    Q_PROPERTY(bool audioPassthroughEnabled READ audioPassthroughEnabled NOTIFY audioPassthroughEnabledChanged)
    Q_PROPERTY(bool audioFilterBypassed READ audioFilterBypassed NOTIFY audioFilterBypassedChanged)
    Q_PROPERTY(bool toneMappingVisualizationEnabled READ toneMappingVisualizationEnabled WRITE
            setToneMappingVisualizationEnabled NOTIFY toneMappingVisualizationEnabledChanged)
    Q_PROPERTY(int audioDelayMs READ audioDelayMs WRITE setAudioDelayMs NOTIFY audioDelayMsChanged)
    Q_PROPERTY(int fileAudioDelayMs READ fileAudioDelayMs WRITE setFileAudioDelayMs NOTIFY fileAudioDelayMsChanged)
    Q_PROPERTY(int effectiveAudioDelayMs READ effectiveAudioDelayMs NOTIFY effectiveAudioDelayMsChanged)
    Q_PROPERTY(int subtitleDelayMs READ subtitleDelayMs WRITE setSubtitleDelayMs NOTIFY subtitleDelayMsChanged)
    Q_PROPERTY(QString audioOutputMode READ audioOutputMode WRITE setAudioOutputMode NOTIFY audioOutputModeChanged)
    Q_PROPERTY(int volume READ volume WRITE setVolume NOTIFY volumeChanged)
    Q_PROPERTY(bool muted READ muted WRITE setMuted NOTIFY volumeChanged)
    Q_PROPERTY(double playbackSpeed READ playbackSpeed WRITE setPlaybackSpeed NOTIFY playbackSpeedChanged)
    Q_PROPERTY(double effectivePlaybackSpeed READ effectivePlaybackSpeed NOTIFY effectivePlaybackSpeedChanged)
    Q_PROPERTY(QString activeSegmentType READ activeSegmentType NOTIFY segmentsChanged)
    Q_PROPERTY(double activeSegmentEndSeconds READ activeSegmentEndSeconds NOTIFY segmentsChanged)
    Q_PROPERTY(bool trickplayAvailable READ trickplayAvailable NOTIFY trickplayChanged)
    Q_PROPERTY(bool localPlaylist READ localPlaylist NOTIFY localPlaylistChanged)
    Q_PROPERTY(QVariantList localPlaylistEntries READ localPlaylistEntries NOTIFY localPlaylistChanged)

public:
    PlayerController(NativeAppWindow *window, PlaybackSource *api, TlsTrustController *tlsTrust,
        const QString& subtitleFontsPath, QObject *parent = nullptr);
    ~PlayerController() override;

    bool visible() const;
    bool sessionActive() const;
    bool fileLoaded() const;
    bool hdrPlayback() const;
    QString mediaKind() const;
    bool paused() const;
    bool pauseRequested() const
    {
        return mpvPauseRequestPending() ? m_pauseCommandTarget : m_paused;
    }
    QString title() const;
    const QString& playbackItemId() const
    {
        return m_session.itemId;
    }
    QString errorText() const;
    bool buffering() const;
    // Out of data for long enough that the viewer should be told why nothing
    // moves. Not while paused, when nothing is meant to.
    bool bufferingShown() const
    {
        return m_fileLoaded && (m_buffering || m_seeking) && !m_paused && !m_bufferingNoticeTimer.isActive();
    }
    bool playbackReady() const
    {
        return m_seekDispatchReady;
    }
    QString pauseCommandState() const
    {
        return m_pauseCommandState;
    }
    std::optional<double> sampledPositionSeconds() const
    {
        if (!m_fileLoaded || m_pendingSeek || m_seeking || !m_positionTracker.hasPlaybackPosition())
            return std::nullopt;
        return m_positionTracker.position();
    }
    qint64 positionSampleAgeMs() const
    {
        return m_positionTracker.sampleAgeMs();
    }
    qint64 mpvEventAgeMs() const
    {
        return m_mpvEventClock.isValid() ? m_mpvEventClock.elapsed() : -1;
    }
    int mpvEndReason() const
    {
        return m_mpvEndReason;
    }
    int mpvEndError() const
    {
        return m_mpvEndError;
    }
    qint64 pauseRequestAgeMs() const
    {
        return m_pauseRequestClock.isValid() ? m_pauseRequestClock.elapsed() : -1;
    }
    bool seeking() const;
    bool seekable() const
    {
        return m_sessionActive && m_seekable;
    }
    bool live() const
    {
        return m_sessionActive && m_session.live;
    }
    bool debugOsdVisible() const;
    bool embeddedVideoOutput() const;
    qint64 decoderDroppedFrames() const;
    qint64 outputDroppedFrames() const;
    qint64 delayedFrames() const
    {
        return m_delayedFrames;
    }
    double outputFps() const
    {
        return m_outputFps;
    }
    double containerFps() const
    {
        return m_containerFps;
    }
    QVariantMap networkMetrics() const
    {
        QVariantMap metrics = m_networkMetrics;
        metrics.insert(QStringLiteral("memory-extra-allowance-bytes"), m_extraMemoryAllowanceBytes);
        metrics.insert(QStringLiteral("memory-committed-excess-bytes"), m_committedMemoryExcessBytes);
        for (auto it = m_streamingPerformanceMetrics.cbegin(); it != m_streamingPerformanceMetrics.cend(); ++it)
            metrics.insert(it.key(), it.value());
        return metrics;
    }
    QStringList subtitleTracks() const;
    int selectedSubtitleIndex() const;
    QStringList audioTracks() const;
    int selectedAudioIndex() const;
    SeriesTrackPreferences selectedTrackPreferences() const;
    bool backAllowed() const;
    // The file has opened and its first picture or sound is out.
    bool playbackStarted() const
    {
        return m_fileLoaded && m_seekDispatchReady;
    }
    double positionSeconds() const;
    Q_INVOKABLE void requestBufferedRange();
    QPointF bufferedRange() const
    {
        return m_bufferedRange;
    }
    int cacheAheadMiB() const
    {
        return qRound(m_activeDemuxerTarget.forwardBytes / (1024.0 * 1024));
    }
    int cacheBehindMiB() const
    {
        return qRound(m_activeDemuxerTarget.backBytes / (1024.0 * 1024));
    }
    double bufferedUntil() const
    {
        return m_sessionActive && !m_seeking && m_networkBufferSeconds > 0 ? positionSeconds() + m_networkBufferSeconds
                                                                           : 0;
    }
    double estimatedPositionSeconds() const;
    double durationSeconds() const;
    bool positionAdvancing() const;
    bool scrubbing() const
    {
        return m_scrubbing;
    }
    void setScrubbing(bool scrubbing)
    {
        m_scrubbing = scrubbing;
    }
    QVariantList chapters() const;
    bool hasChapters() const;
    int currentChapter() const;
    bool audioPassthroughEnabled() const
    {
        return m_audioPassthroughEnabled;
    }
    bool audioFilterBypassed() const
    {
        return !m_rejectedAudioFilter.isEmpty();
    }
    bool toneMappingVisualizationEnabled() const;
    int audioDelayMs() const;
    int fileAudioDelayMs() const;
    int effectiveAudioDelayMs() const;
    int subtitleDelayMs() const;
    QString audioOutputMode() const;
    int volume() const;
    bool muted() const;
    double playbackSpeed() const;
    double effectivePlaybackSpeed() const;
    QString activeSegmentType() const;
    double activeSegmentEndSeconds() const;
    std::optional<double> creditsStartSeconds() const
    {
        return m_segmentTracker.creditsStartSeconds();
    }
    void finishForUpNext();
    bool trickplayAvailable() const;
    Q_INVOKABLE void skipActiveSegment();
    Q_INVOKABLE void dismissActiveSegment();
    Q_INVOKABLE QVariantMap trickplayForSeconds(double seconds) const;
    void setTrickplayService(TrickplayService *service);
    // Tell the transport that the host is fetching other network data.
    void setBackgroundNetwork(bool active);

    Q_INVOKABLE void play(
        const Spool::PlaybackSession& session, bool startPaused = false, bool restart = false, bool parkedSeek = false);
    void playLocalFiles(const QList<QUrl>& urls, qint64 startTicks = 0, bool muted = false);
    // True when queued. localFilesLoaded reports which files mpv accepted.
    bool appendLocalFiles(const QList<QUrl>& urls);
    // Where the player gets files another app lent. They are opened already,
    // and each is handed over once.
    void setLentFiles(std::function<LentFile(const QUrl&)> take)
    {
        m_takeLentFile = std::move(take);
    }
    bool localPlaylist() const
    {
        return m_localPlaylist;
    }
    QVariantList localPlaylistEntries() const
    {
        return m_localPlaylistEntries;
    }
    void selectLocalPlaylistEntry(const QString& entryId);
    void stepLocalPlaylist(int direction);
    bool moveLocalPlaylistRange(int from, int count, int to, bool continuing = false);
    void removeLocalPlaylistEntry(const QString& entryId);
    void setMediaSegments(const QString& itemId, const std::vector<MediaSegment>& segments);
    void setAutoSkipSegments(bool intro, bool credits);
    void setGroupPlaybackActive(bool active);
    // Whether a pause is the group's, which waits for its members and goes on
    // by itself.
    void setGroupHold(std::function<bool()> held)
    {
        m_groupHold = std::move(held);
    }
    Q_INVOKABLE void togglePause();
    Q_INVOKABLE bool forwardMpvKey(int key, int modifiers, const QString& text, bool pressed, bool repeat);
    Q_INVOKABLE void releaseMpvKeys();
    Q_INVOKABLE void setPaused(bool paused);
    void pauseForInterruption();
    bool pausedForInterruption() const;
    bool takeInterruptionResume(bool permitted, bool foreground);
    Q_INVOKABLE void seekBack();
    Q_INVOKABLE void seekForward();
    Q_INVOKABLE void seek(double seconds);
    Q_INVOKABLE void seekTimeline(double seconds);
    // A group's clock putting this player right: a seek nobody asked for.
    void keepInStep(double seconds);
    // Where seek() goes when asked for this place: the last moment of a film is
    // left to play.
    double reachablePosition(double seconds) const;
    Q_INVOKABLE void previewSeekBy(double deltaSeconds);
    // Where a fresh seek gesture should start from: the target of a seek still
    // in flight, so chained gestures compound instead of cancelling out.
    Q_INVOKABLE double seekAnchorSeconds();
    // mpv's own stats page as text, for a window that has to paint it itself.
    // Asks mpv for the page; mpvStatsPage changes when it answers.
    Q_INVOKABLE void requestMpvStatsPage();
    void prepareForBackground();
    void teardownForBackground();
    void resyncForForeground();
    // Call after anything that pauses on the way out: the platform may cut the
    // network or kill the app soon, so the position goes out now.
    void reportForBackground();
    // Asked as an item ends: whether the queue moves on to its next item, so
    // the stop report can say so. Must not change anything.
    void setAdvancesAfterEnd(std::function<bool(const QString& itemId, bool autoAdvanceAllowed)> advances);
    PlaybackReporter *reporter()
    {
        return &m_reporter;
    }
    Q_INVOKABLE void toggleDebugOsd();
    Q_INVOKABLE void toggleSubtitles();
    Q_INVOKABLE void cycleSubtitles();
    Q_INVOKABLE void enableSubtitles();
    Q_INVOKABLE void selectSubtitle(int index);
    int secondarySubtitleIndex() const
    {
        return m_tracks.secondarySubtitleIndex();
    }
    Q_INVOKABLE void selectSecondarySubtitle(int index);
    // Not for a subtitle the server would have to draw into the picture.
    Q_INVOKABLE bool canBeSecondSubtitle(int index) const
    {
        return m_tracks.secondarySubtitleCommand(index).has_value();
    }
    QString pictureMode() const
    {
        return m_pictureMode;
    }
    bool pictureModeAvailable() const;
    double videoAspect() const;
    Q_INVOKABLE void setPictureMode(const QString& mode);
    QString playbackMethod() const;
    QString conversionExplanation() const;
    // Tracks the viewer chose and does not have yet, by stream number: the one
    // place that says so. A choice replaces the one of its kind; it ends when
    // it plays, when the viewer returns to what plays, or when it fails.
    const StreamChoice& awaitedTracks() const
    {
        return m_tracks.awaited();
    }
    // Keeps a choice made before its film has tracks to choose from.
    void awaitTrack(TrackKind kind, int streamIndex);
    void awaitTracks(const StreamChoice& tracks)
    {
        m_tracks.awaited() = tracks;
    }
    void forgetAwaitedTracks()
    {
        m_tracks.awaited() = {};
        m_rememberAwaitedSubtitle = true;
    }
    // What a new stream of this film should have: what is awaited, else what
    // plays, else what the server was last asked for.
    StreamChoice wantedStreams() const
    {
        return m_tracks.awaited().orElse(m_playingStreams).orElse(m_session.requestedStreams);
    }
    // The one of these subtitles that comes on by itself, as the film marks it
    // and, for some settings, as the audio stream beside it needs.
    std::optional<int> audioBySetting(const QList<MediaStreamInfo>& streams, std::optional<int> delivered) const;
    std::optional<int> subtitleBySetting(const QList<MediaStreamInfo>& streams, std::optional<int> audio) const;
    Q_INVOKABLE void selectSubtitleStreamIndex(int streamIndex);
    Q_INVOKABLE void cycleAudio();
    Q_INVOKABLE void selectAudio(int index);
    Q_INVOKABLE void selectAudioStreamIndex(int streamIndex);
    Q_INVOKABLE void nextChapter();
    Q_INVOKABLE void previousChapter();
    Q_INVOKABLE void stop();
    // A play that ended before it reached the player, such as a refused or
    // failed resolve. A session still playing is left alone.
    void reportStartFailure(const QString& message);
    Q_INVOKABLE void stopWithReason(const QString& reason, bool explicitStop = false);
    // Changing channel: reports the live session stopped, so its provider
    // closes the stream, and drops it, keeping the player up for the next
    // channel. Returns the stop report's ID (see playbackStopSettled), 0 when
    // nothing live is playing.
    quint64 releaseLiveStream();
    bool conversionEnded() const
    {
        return m_conversionEnded;
    }
    bool liveStreamReleased() const
    {
        return m_liveStreamReleased;
    }
    void setWatchedThresholdPercent(int percent);
    // Keeps progress reports truthful about the queue, repeat and shuffle
    // while the session plays.
    void setQueueState(const std::vector<PlaybackQueueItem>& queue, const QString& repeatMode, bool shuffled);
    void setAudioFilterChain(AudioFilters::ActiveChain chain);
    void setPlatformAudioRoute(
        QString id, QString description, bool defaultOnly = false, QMap<QString, QString> mixerLayouts = {});
    QString audioFilterOutput() const;
    QVariantMap audioFilterOutputs() const;
    Q_INVOKABLE void setToneMappingVisualizationEnabled(bool enabled);
    Q_INVOKABLE void setAudioDelayMs(int delayMs);
    Q_INVOKABLE void setFileAudioDelayMs(int delayMs);
    Q_INVOKABLE void setSubtitleDelayMs(int delayMs);
    Q_INVOKABLE void setAudioOutputMode(const QString& mode);
    void setAlsaBufferMs(int milliseconds);
    void setVolumeLevelling(bool enabled)
    {
        m_volumeLevelling = enabled;
    }
    QString levellingInfo() const;
    void setAudioPassthrough(const QString& mode);
    // Applies to the next thing that plays: the render options are set on a
    // fresh mpv core, and every play request builds one.
    void setRenderQuality(MpvOptionProfile::RenderQuality quality);
    void setHardwareDecoding(bool enabled)
    {
        if (m_hardwareDecoding == enabled)
            return;
        m_hardwareDecoding = enabled;
        discardPreparedMpvForOptionChange("hardware decoding change");
    }
    void setSoftwareRenderer(const QByteArray& backend)
    {
        m_softwareRenderer = backend;
    }
    // Direct output keeps video off the Qt scene graph entirely. Applies to
    // the next thing that plays, like the quality profile.
    void setDirectVideoOutput(bool direct);
    bool directVideoOutput() const
    {
        return m_directVideoOutput;
    }
    MpvOptionProfile::RenderQuality renderQuality() const
    {
        return m_renderQuality;
    }
    void loadLevels(std::optional<int> volume, std::optional<bool> muted);
    Q_INVOKABLE void setVolume(int volume);
    // A level set on the picture. It lasts while the player stays open, also
    // into the next item, and restoreLevels() puts the one before it back.
    // Anything else that sets a level is a choice to keep.
    Q_INVOKABLE void setLevelsForNow(int volume, bool muted);
    void restoreLevels();
    Q_INVOKABLE void adjustVolume(int delta);
    Q_INVOKABLE void setMuted(bool muted);
    Q_INVOKABLE void toggleMuted();
    Q_INVOKABLE void setPlaybackSpeed(double speed);
    Q_INVOKABLE double stepPlaybackSpeed(int direction);
    void setSyncPlaybackSpeed(double speed);
    void clearSyncPlaybackSpeed();
    void setSubtitlePreferences(const Spool::SubtitlePreferences& preferences);
    // What chooses tracks here. The viewer's own mpv configuration has rules of its own.
    SubtitlePreferences trackPreferences() const;
    void previewSubtitlePreferences(const Spool::SubtitlePreferences& preferences);
    Q_INVOKABLE void setSubtitleBottomClearance(int clearancePx, bool underMenu = false);
    Q_INVOKABLE void setSubtitleSideClearance(int panelWidth, const QSize& backButton);
    // What the video leaves free of the window beside or above an open panel.
    Q_INVOKABLE void setVideoInsets(int top, int right, int bottom);
    void setDemuxerBudget(StreamingCacheTarget target);
    void setBackJumpSeconds(int seconds)
    {
        m_backJumpSeconds = seconds;
    }
    void setForwardCacheSizeMiB(int sizeMiB);
    void setThreadedStreaming(bool enabled);
    void setMaxStreamingThreads(int threads);
    void setForceStreamingThreads(bool force);
    void setLogStreamingPerformance(bool enabled);
    void setMpvLogLevel(const QString& level);
    void setLogPlayerStats(bool enabled);
    void setStreamingExplore(bool enabled);
    void setManualStreamingMemory(bool enabled);
    // The system is short of memory: back to the smallest buffers for a while.
    void releaseStreamingMemory();
    void setMaxExtraStreamingMemoryMiB(int size);
    void setStreamingHttpVersion(const QString& mode);
    void setMpvConfigPolicy(const MpvConfigPolicy& policy);

signals:
    void visibleChanged();
    void sessionActiveChanged();
    void positionChanged();
    void durationChanged();
    void hdrPlaybackChanged();
    void playbackStateChanged();
    void performanceStatsChanged();
    // Raised once per playback when the opening seconds drop more frames than
    // this device can be asked to absorb. Carries what was measured so the
    // decision about what to do with it can be made, and explained, elsewhere.
    void renderQualityStrained(qint64 droppedFrames);
    void tracksChanged();
    void segmentsChanged();
    void trickplayChanged();
    void chaptersChanged();
    // Also emitted between sessions so Stop cancels pending queue negotiation.
    void stopRequested(const QString& reason);
    void playbackCheckpoint(const QString& itemId, qint64 positionTicks, qint64 durationTicks, bool watched);
    void playbackStopped(const QString& itemId, qint64 positionTicks, bool watched, bool reachedEnd, quint64 reportId,
        bool autoAdvanceAllowed);
    void watchedPersistenceRequested(const QString& itemId, quint64 reportId, qint64 deviceAtMs, bool startReported);
    void playbackStopSettled(quint64 reportId);
    void playbackStopAccepted(quint64 reportId);
    // The source ended this play, which has stopped by now: a ProviderIssue.
    void playbackEndedBySource(const QVariantMap& issue);
    // The stream ended before the item did. Emitted after playbackStopped,
    // which has already recorded the position as a resume point.
    void playbackInterrupted(
        const QString& itemId, qint64 positionTicks, bool resumable, std::optional<bool> retryMute, bool paused);
    // The film was started anew for its picture and still has none. It has
    // stopped by now.
    void pictureFailed(const QString& message, qint64 positionTicks);
    void playbackSeekInsideStream();
    void playbackSeekOutsideStream(const QString& itemId, qint64 positionTicks);
    // `httpStatus` is the answer that kept the stream from opening, or 0.
    void playbackLoadFailed(const QString& itemId, qint64 positionTicks, const QString& message,
        bool retryableCodecFailure, std::optional<bool> retryMute, bool paused, int httpStatus = 0);
    // What the viewer waits for changed: see awaitedTracks().
    void awaitedTracksChanged(TrackKind kind);
    // The server was asked for a track and sent another.
    void trackUnavailable();
    void seriesTrackPreferenceChanged(
        const SeriesTrackScope& scope, TrackKind kind, const std::optional<SeriesTrackPreference>& preference);
    void bufferedRangeChanged();
    void cacheTargetChanged();
    void audioPassthroughEnabledChanged();
    void audioFilterBypassedChanged();
    void audioFilterOutputChanged();
    void toneMappingVisualizationEnabledChanged();
    void audioDelayMsChanged();
    void fileAudioDelayMsChanged();
    void effectiveAudioDelayMsChanged();
    void subtitleDelayMsChanged();
    void audioOutputModeChanged();
    void volumeChanged();
    // Whoever asked for it: a remote, a group, a key or the page. A level
    // asked for may be the one there is, which changes nothing but is meant.
    void seekRequested();
    void volumeRequested();
    void volumeChosen(int volume);
    void muteChosen(bool muted);
    // Another title from here on, not the same one at another quality.
    void titleReplaced();
    void playbackSpeedChanged();
    void mpvStatsPageChanged();
    void effectivePlaybackSpeedChanged();
    void localPlaylistChanged();
    void localFilesLoaded(const QList<QUrl>& added, const QStringList& refused, bool opening);
    void localEntrySkipped(const QString& message);
    void localEntryEnded(const QString& entryId, qint64 positionTicks, bool completed);

public:
    // Silence active playback before application services and the render
    // surface begin shutting down. Safe to call repeatedly.
    void prepareForShutdown();

    // The core ends on a worker. On quit, call before the scene graph stops
    // accepting render jobs. A replacement defers trimming past startup.
    void teardownMpv(MpvCore::Retirement reason = MpvCore::Retirement::SkipTrim);

private:
    friend struct GroupPlaybackControllerTestAccess;
    friend struct LiveTvAppTestAccess;
    friend struct PlaybackSourceSwitchTestAccess;
    QHash<int, QByteArray> m_mpvKeys;
    struct LocalFile {
        QUrl url;
        // Open already when another app lent it.
        LentFile lent;
    };
    QList<LocalFile> localFiles(const QList<QUrl>& urls) const;
    void playSession(const PlaybackSession& session, bool startPaused, const QList<LocalFile>& localFiles, bool restart,
        bool parkedSeek);
    void finishPlaySession(const PlaybackSession& session, bool startPaused, quint64 generation);
    void completePlaySessionLoad(const PlaybackSession& session, quint64 generation);
    void refreshLocalPlaylist();
    void readLocalPlaylist();
    void setLocalPlaylist(const QVariantList& playlist);
    struct PlaylistEdit {
        QByteArrayList command;
        QString entryId = {};
        QString beside = {};
        bool after = false;
        LocalFile file = {};
        bool endsBatch = false;
        bool opening = false;
    };
    QList<PlaylistEdit> m_playlistEdits;
    QList<QUrl> m_addedFiles;
    QStringList m_refusedFiles;
    void queuePlaylistEdit(PlaylistEdit edit);
    void sendPlaylistEdit();
    void playlistEditAnswered(bool accepted);
    void releaseLentFiles();
    void beginLocalEntry(qint64 entryId);
    void loadLocalFiles(const QList<LocalFile>& files, std::optional<double> start = {});
    void setMediaKind(const QString& kind);
    bool m_localPlaylist = false;
    bool m_liveStreamReleased = false;
    // The server ended the conversion this stream came from.
    bool m_conversionEnded = false;
    bool m_replacingConversion = false;
    bool m_pausedSinceOpen = false;
    quint64 m_liveStopReport = 0;
    bool m_localEntryStarted = false;
    bool m_localEntryFromList = false;
    qint64 m_localEntryId = -1;
    QVariantList m_localPlaylistEntries;
    QVariantList m_grabbedOrder;
    // mpv's own list, as it was last read.
    QVariantList m_mpvPlaylist;
    quint64 m_playlistSerial = 0;
    static void logColorDiagnostics(mpv_handle *handle);
    bool usesUserMpvConfig() const;
    void restoreSubtitleRow(int row, bool overrideSubtitleDefaults);
    void notePlayingStreams();
    void updateReportedStreamSelection(bool sendProgress);
    bool hasSeriesTrackContext() const;
    void selectTrack(TrackKind kind, int index, bool remember = true);
    bool applyTrackSelection(TrackKind kind, int index, bool overrideSubtitleDefaults);
    void requestInitialTrackList();
    void applyParsedTracks(ParsedPlaybackTracks tracks);
    void restoreInitialTrackSelection(int automaticAudio);
    void selectStream(TrackKind kind, int streamIndex);
    void settleAwaitedTrack(TrackKind kind);
    void noteChosenTrack(TrackKind kind, int index, bool remember);
    bool choosesSubtitle() const;
    std::optional<int> subtitleBySetting(const PlaybackTrackState& tracks) const;
    void chooseAudio(int row);
    void chooseSubtitle();
    enum class MpvOptionApplyMode {
        Initial,
        Runtime,
    };

    enum class MpvRuntimeOption {
        ToneMappingVisualization,
        AudioDelay,
        SubtitleDelay,
        PlaybackSpeed,
    };

    bool ensureMpv(bool needsVideoSurface, bool embeddedVideo);
    void scheduleIdleMpvPreparation();
    void prepareIdleMpv();
    void preconnectMedia(const QUrl& origin, const QString& itemType);
    void connectIdleCore();
    void destroyIdleMpv(const char *reason);
    mpv_handle *takeIdleMpvHandle();
    struct MpvPreparation;
    struct PreparedMpvMetadata {
        StreamingCacheTarget demuxerTarget;
        int volume = 100;
        bool muted = false;
        bool volumeApplied = false;
        bool muteApplied = false;
        QByteArray audioFilter;
        QString audioFilterOutput;
        AudioFilters::ActiveChain audioFilterChain;
        QByteArray audioSpdifCodecs;
        bool toneMappingVisualization = false;
        int audioDelayMs = 0;
        int subtitleDelayMs = 0;
        double playbackSpeed = 1.0;
        SubtitlePreferences subtitlePreferences;
        SubtitleViewport subtitleViewport;
        bool subtitlesEnabled = false;
        bool hdrPlayback = false;
        bool userConfig = false;
        bool explicitProxy = false;
        QByteArray audioDevice {};
        QByteArray audioSpdif {};
    };
    // False when a core of this kind is already being built, and is kept.
    bool prepareMpvAsync(bool needsVideoSurface, bool embeddedVideo);
    static bool configureAndInitializeMpv(mpv_handle *handle, MpvPreparation& preparation);
    void observeMpvProperties(mpv_handle *handle);
    void routeLoad(QByteArrayList command, std::function<void(QByteArrayList)> submit);
    void configureTransportForLoad(QByteArrayList loadCommand);
    void submitTransportLoad(quint64 serial);
    void failTransportLoad(bool configuration);
    // Ends a load that never reached mpv as END_FILE ends a failed one: the
    // adopted core is retired, so a later play can prepare and warm one again.
    void failLoad(const QString& message);
    QString streamProblem() const;
    void refuseOpening(int status);
    void updateBackgroundNetwork();
    void updateNetworkTransport();
    void queryDemuxerUsage();
    void setBufferedRange(QPointF range);
    void updateBufferedRange(const QList<QPointF>& ranges);
    void setBuffering(bool buffering);
    bool useQueueStall() const;
    void checkBrokenStream();
    double networkMediaBitrate() const;
    void logStreamingPerformance(qint64 inputBytesPerSecond);
    void synchronizeWindowFullscreen(mpv_handle *handle);
    QByteArray desiredAudioFilter(bool passthroughEnabled) const;
    void refreshAudioFilters();
    void setRejectedAudioFilter(QByteArray filter);
    void recoverFailedAudioFilter();
    void restoreAudioTrackAfterFilterFailure();
    void selectAudioTrackAgain();
    void audioFilterReply(quint64 serial, bool accepted);
    void noteAudioOutput(const QByteArray& option, const QString& driver, const QVariantMap& devices);
    void scheduleMpvTeardown();
    void handleMpvEvent(mpv_event *event, quint64 generation, mpv_handle *handle, const QByteArray& headers);
    bool mpvPauseRequestPending() const;
    void sendMpvPauseRequest();
    void noteConversionEnded();
    void applyMpvPauseState(bool paused);
    template <typename Callback> void postMpvEvent(quint64 generation, Callback callback)
    {
        QMetaObject::invokeMethod(this, [this, generation, callback = std::move(callback)]() mutable {
            if (generation == m_mpvEventGeneration && m_sessionActive) {
                m_mpvEventClock.restart();
                callback();
            }
        });
    }
    void startProgressReporting();
    void sendProgressReport(bool paused, const QString& reason);
    void reportProgressNow(bool paused, bool checkpoint, const QString& reason);
    // Zero while unknown and for a live stream.
    qint64 knownRuntimeTicks() const;
    // Reads mpv's position first: the last observation can trail it.
    void refreshPositionThenReport(const char *cause);
    void reportRefreshedPosition();
    void emitPlaybackCheckpoint(qint64 positionTicks, bool watched);
    void stopProgressReporting(
        bool failed = false, bool reachedEnd = false, bool explicitStop = false, int httpStatus = 0);
    bool catchUp(int limitMs);
    bool readLanding();
    bool watchedOnStop(bool explicitStop, bool failed) const;
    void restoreSubtitleLayout();
    bool mpvCommand(QByteArrayList command, quint64 replyId = 0);
    bool beginSeekCommand(double targetSeconds, const QByteArray& flags);
    QByteArrayList buildSeekCommand(double targetSeconds, const QByteArray& flags) const;
    bool beginRelativeSeekCommand(double deltaSeconds);
    void stepChapter(int delta);
    void flushPendingSeek();
    void notifyPlaybackStateChanged();
    void setPositionSeconds(double seconds, bool publishImmediately = false);
    void notifyPositionChanged();
    void updateMediaSegment();
    void setSegmentPrompt(std::optional<MediaSegmentTracker::Action> prompt);
    void updateUiPositionTimer();
    bool requestMpvPositionRefresh(const char *reason);
    double clampedPosition(double seconds) const;
    bool playedSinceSeek(bool lost = false) const;
    void resetPlaybackUiState();
    void restoreSessionMute();
    void applyVolume(int volume);
    void applyMuted(bool muted);
    void resetRenderStrain();
    bool applyMpvRuntimeOption(MpvRuntimeOption option, MpvOptionApplyMode mode, mpv_handle *handle);
    bool applyMpvSubtitleOptions(MpvOptionApplyMode mode, mpv_handle *handle, bool preserveTrackSelection = false,
        const SubtitlePreferences *previousPreferences = nullptr);
    bool applyMpvRuntimeOptions(MpvOptionApplyMode mode, mpv_handle *handle);
    void discardPreparedMpvForOptionChange(const char *reason);
    void discardPreparedMpvForRuntimeOptionChange(const char *reason);
    void handleVideoRenderError(const QString& message);
    void checkPicture();
    void judgePicture(const QByteArray& answer);
    void rendererLost(const std::shared_ptr<MpvCore>& core);
    void losePicture();
    // Where to take the film up again after a failure.
    qint64 resumeTicks() const;
    void changePlaybackSpeed(double speed, bool syncOverride, bool clearSyncOverride = false);
    void updateHdrOutput(bool applySubtitleOptions);
    SubtitleViewport subtitleViewport() const;
    void updateSubtitleViewport();
    // Ask the window what it is presenting into and tell mpv, once a session
    // is under way and the scene graph therefore has a swapchain to ask.
    void updateRenderTarget();

public:
    // Both take effect on the next probe, which is the next time something
    // plays: the swapchain itself is fixed when the window is created.
    void setHdrOutputPreference(const QString& name);
    void setHdrPeakNits(int nits);

private:
    // The video's display size, tracked so a platform that shapes its own
    // video plane can be told. Both halves arrive as separate property
    // changes, so neither is acted on until the pair is complete.
    int m_videoWidth = 0;
    int m_videoHeight = 0;
    int m_videoRotation = 0;
    QMargins m_videoInsets;
    NativeAppWindow *m_window = nullptr;
    PlaybackSource *m_api = nullptr;
    TrickplayService *m_trickplay = nullptr;
    PlaybackSession m_session;
    PlaybackReporter m_reporter;
    std::function<LentFile(const QUrl&)> m_takeLentFile;
    // Files other apps lent to this session. Its core keeps them until it ends.
    std::vector<LentFile> m_lentFiles;
    MpvLifecycle m_mpvLifecycle;
    quint64 m_mpvEventGeneration = 0;
    // Owned by the mpv event thread, from START_FILE through the end hook.
    bool m_filterFailureLogged = false;
    bool m_certificateFailureLogged = false;
    int m_httpErrorLogged = 0;
    int m_retryStatus = 0;
    QElapsedTimer m_refusedSince;
    bool m_homeDeniedLogged = false;
    bool m_deferPlaylistHook = false;
    quint64 m_playGeneration = 0;
    mpv_handle *m_idleMpvHandle = nullptr;
    // The one origin this waiting core is preparing or has connected to.
    QUrl m_wantedMediaOrigin;
    // Until then its server is likely to have kept the connection open.
    QDeadlineTimer m_mediaConnectionFresh;
    // Retires a core built for a play that then never started.
    QTimer m_unclaimedCoreTimer;
    bool m_idleMpvPreparationScheduled = false;
    bool m_idleMpvPreparationEnabled = true;
    bool m_firstFramePresented = false;
    bool m_idleMpvNeedsVideoSurface = true;
    bool m_idleMpvEmbeddedVideo = false;
    std::optional<PreparedMpvMetadata> m_idleMpvMetadata;
    std::optional<PreparedMpvMetadata> m_adoptedMpvMetadata;
    std::shared_ptr<MpvPreparation> m_mpvPreparation;
    // Until the last core has unloaded; preparation waits for it.
    std::shared_future<void> m_retiringMpv;
    QDeadlineTimer m_retiringLimit;
    std::function<void()> m_mpvPreparationContinuation;
    QTimer m_progressTimer;
    quint64 m_positionRefreshSerial = 0;
    std::optional<double> m_checkpointSeconds;
    bool m_pauseReportPending = false;
    bool m_seekReportPending = false;
    std::function<bool(const QString&, bool)> m_advancesAfterEnd;
    // Where the last report said playback is paused.
    std::optional<double> m_pausedReportSeconds;
    QTimer m_playerStatsTimer;
    QTimer m_networkTimer;
    QTimer m_idleStreamingMemoryTimer;
    QVariantMap m_networkMetrics;
    QVariantMap m_streamingPerformanceMetrics;
    QUrl m_networkOrigin;
    bool m_usingSystemProxy = false;
    QByteArray m_sessionRequestHeaders;
    QByteArray m_appliedRequestHeaders;
    QVariantMap m_sessionNetworkProfile;
    QSslCertificate m_sessionTrustCertificate;
    bool m_networkQueryPending = false;
    double m_networkBufferSeconds = 0;
    double m_demuxedUntilSeconds = 0;
    qint64 m_transportEpoch = 0; // curl-transport-control playback epoch, per load
    quint64 m_transportCore = 0; // the core that was told of it
    struct PendingTransportLoad {
        quint64 coreGeneration;
        quint64 playGeneration;
        qint64 epoch;
        QByteArrayList command;
    };
    QHash<quint64, PendingTransportLoad> m_pendingTransportLoads;
    quint64 m_transportReplySerial = 0;
    double m_networkVideoBitrate = 0;
    bool m_backgroundNetwork = false;
    bool m_trickplayNetwork = false;
    double m_networkAudioBitrate = 0;
    bool m_cacheSpeedQueryPending = false;
    bool m_sessionThreadedStreaming = true;
    std::unique_ptr<PlatformPerformanceSampler> m_streamingPerformanceSampler;
    double m_previousCurlCpuSeconds = -1;
    double m_previousCurlWallSeconds = -1;
    double m_previousRingWaitSeconds = 0;
    double m_previousConsumerWaitSeconds = 0;
    QTimer m_backGuardTimer;
    QTimer m_uiPositionTimer;
    QTimer m_seekWatchdogTimer;
    QTimer m_backgroundTeardownTimer;
    bool m_inBackground = false;
    QTimer m_mpvTeardownTimer;
    void checkMpvAnswers();
    QTimer m_aliveTimer;
    std::atomic<int> m_aliveMisses { 0 };
    qint64 m_aliveCheckedMs = 0;
    // For catchUp(), from the thread that reads mpv's events.
    std::atomic<uint64_t> m_catchUpSerial { 0 };
    std::atomic<double> m_mpvSeconds { 0 };
    QSemaphore m_caughtUp;
    bool m_visible = false;
    bool m_sessionActive = false;
    bool m_fileLoaded = false;
    bool m_seekable = false;
    int m_watchedThresholdPercent = 90;
    bool m_seekDispatchReady = false;
    bool m_paused = false;
    quint64 m_pauseCommandSerial = 0;
    std::optional<std::pair<quint64, quint64>> m_interruptedPause;
    bool m_pauseCommandTarget = false;
    bool m_pauseCommandRetried = false;
    QString m_pauseCommandState;
    QElapsedTimer m_mpvEventClock;
    QElapsedTimer m_pauseRequestClock;
    bool m_buffering = false;
    LinkMeter m_linkMeter;
    QTimer m_bufferingNoticeTimer;
    QElapsedTimer m_lastStall;
    QueueStall m_queueStall;
    PlaybackFailurePolicy::StreamStall m_streamStall;
    std::function<qint64()> m_stallClock;
    bool m_seeking = false;
    bool m_mpvSeeking = false;
    bool m_waitingForData = false;
    bool m_scrubbing = false;
    bool m_pendingSeek = false;
    double m_pendingSeekTargetSeconds = 0.0;
    QByteArray m_pendingSeekFlags;
    bool m_debugOsdVisible = false;
    qint64 m_decoderDroppedFrames = 0;
    qint64 m_outputDroppedFrames = 0;
    // Frames the renderer presented late, and how fast it is actually
    // managing to put them up against how fast the file says they should
    // arrive. Dropped frames alone miss the failure that matters most: with
    // audio-synced video a renderer that cannot keep up does not drop
    // anything, it just runs slow and drags the picture behind the sound.
    qint64 m_delayedFrames = 0;
    double m_outputFps = 0.0;
    double m_containerFps = 0.0;
    MpvOptionProfile::RenderQuality m_renderQuality = MpvOptionProfile::RenderQuality::Balanced;
    bool m_directVideoOutput = false;
    bool m_hardwareDecoding = true;
    QByteArray m_softwareRenderer;
    bool m_volumeLevelling = true;
    MpvOptionProfile::Levelling m_levelling;
    Loudness m_replayGain;
    QByteArray m_audioSpdifCodecs;
    QByteArray m_mpvLogLevel;
    std::atomic<int> m_mpvLogLevelRank { 30 };
    bool m_logPlayerStats = false;
    bool m_logStreamingPerformance = false;
    MpvOptionProfile::StreamingOptions m_streamingOptions;
    MpvOptionProfile::StreamingOptions m_sessionStreamingOptions;
    qint64 m_jointExtraGrantBytes = 0;
    qint64 m_previousMemoryCandidate = 0;
    qint64 m_previousRangeRequest = 0;
    bool m_distantFilm = false;
    qint64 m_extraMemoryAllowanceBytes = 0;
    qint64 m_committedMemoryExcessBytes = 0;
    StreamingCacheScaler m_demuxerCacheScaler;
    StreamingCacheTarget m_activeDemuxerTarget { 64LL * 1024 * 1024, 32LL * 1024 * 1024 };
    QTimer m_streamingMemoryTimer;
    std::optional<StreamingCacheTarget> m_loggedDemuxerTarget;
    std::optional<StreamingCacheTarget> m_appliedDemuxerTarget;
    StreamingCacheTarget m_pendingDemuxerTarget;
    quint64 m_demuxerCacheSerial = 0;
    int m_demuxerCacheReplies = 0;
    bool m_demuxerCacheFailed = false;
    qint64 m_committedDemuxerBytes = 0;
    bool m_demuxerUsageKnown = false;
    QElapsedTimer m_memoryPressure;
    QElapsedTimer m_pressureSample;
    TvMemoryPolicy m_tvMemoryPolicy;
    bool m_demuxerUsagePending = false;
    std::atomic_bool m_bufferedRangeRequested = false;
    QPointF m_bufferedRange;
    QList<QPointF> m_seekRanges;
    double m_keyframeInterval = 0;
    std::function<PlatformStreamingMemoryState()> m_memoryProbe = platformStreamingMemoryState;
    std::function<int(mpv_handle *, quint64, const char *, qint64)> m_cachePropertyWriter;
    quint64 m_memorySampleSerial = 0;
    QObject *m_memorySamplePending = nullptr;
    bool m_memorySamplingStopped = false;
    void updateStreamingMemoryGrant();
    void updateStreamingMemoryInterval();
    void sampleStreamingMemory();
    void applyStreamingMemory(const PlatformStreamingMemoryState& memory, const PlatformMemoryPolicy& policy);
    void applyDemuxerCacheTarget(const StreamingCacheTarget& target, bool applyLive);
    int writeDemuxerCacheProperty(mpv_handle *handle, quint64 reply, const char *name, qint64 bytes);
    void writeDemuxerCacheTarget(mpv_handle *handle);
    void completeDemuxerCacheWrite(quint64 serial, int error);
    // The opening seconds are where a device that cannot keep up says so:
    // the picture is being scaled and tone-mapped from the first frame, and
    // nothing has warmed a cache yet.
    QTimer m_openingTimer;
    bool m_trimAfterStart = false;
    bool m_renderStrainReported = false;
    bool m_embeddedVideoOutput = false;
    // Whether the film has shown its picture, or was started anew to get it back.
    enum class Picture { None, Shown, Retried, Failed };
    Picture m_picture = Picture::None;
    std::weak_ptr<MpvCore> m_withoutRenderer;
    PlaybackTrackState m_tracks;
    bool m_rememberAwaitedSubtitle = true;
    std::vector<MpvOption> m_savedSubtitleLayout;
    int m_subtitleLayoutReads = 0;
    QString m_pictureMode = QStringLiteral("fit");
    QPointer<PlaybackSource> m_seriesTrackSource;
    bool m_initialTrackSelectionPending = false;
    StreamChoice m_playingStreams;
    int m_initialSubtitleAdds = 0;
    bool m_backAllowed = true;
    QString m_title;
    QString m_errorText;
    int m_mpvEndReason = -1;
    int m_mpvEndError = 0;
    QString m_mediaKind = QStringLiteral("none");
    AudioFilters::ActiveChain m_audioFilterChain;
    MpvOptionProfile::Platform m_mpvOptionPlatform;
    std::optional<QString> m_audioFilterOutputLayout;
    QString m_mpvAudioDevice;
    // As mpv last reported them.
    QByteArray m_mpvAudioDeviceOption;
    QByteArray m_mpvAudioSpdif;
    QString m_mpvAudioDriver;
    QVariantMap m_mpvAudioDevices;
    QString m_platformAudioRoute;
    QVariantMap m_platformAudioRoutes;
    QMap<QString, QString> m_platformMixerLayouts;
    bool m_followPlatformDefaultAudioRoute = false;
    bool m_audioPassthroughEnabled = false;
    QByteArray m_appliedAudioFilter;
    std::optional<QByteArray> m_pendingAudioFilter;
    bool m_audioFilterChanged = false;
    QByteArray m_rejectedAudioFilter;
    quint64 m_audioFilterSerial = 0;
    bool m_restoreAudioTrackAfterFilterFailure = false;
    qint64 m_audioFilterRetryEntry = -1;
    std::atomic_bool m_toneMappingVisualizationEnabled = false;
    std::atomic<int> m_audioDelayMs = 0;
    std::atomic<int> m_fileAudioDelayMs = 0;
    std::atomic<int> m_subtitleDelayMs = 0;
    std::atomic<int> m_volume = 100;
    std::atomic_bool m_muted = false;
    bool m_volumeKnown = false;
    bool m_muteKnown = false;
    struct MuteState {
        bool muted;
        bool known;
    };
    std::optional<MuteState> m_restoreMute;
    struct VolumeState {
        int volume;
        bool known;
    };
    std::optional<VolumeState> m_volumeBefore;
    std::optional<MuteState> m_muteBefore;
    quint64 m_volumeSerial = 0;
    // The core that has yet to answer for the last level set.
    std::optional<quint64> m_volumePendingGeneration;
    quint64 m_trackSetSerial = 0;
    double m_playbackSpeed = 1.0;
    // A Starfish fallback belongs only to the core that reported it.
    std::optional<double> m_starfishSpeed;
    quint64 m_speedSerial = 0;
    QString m_mpvStatsPage;
    double m_syncPlaybackSpeed = 1.0;
    bool m_syncPlaybackSpeedActive = false;
    QString m_audioOutputMode = QStringLiteral("auto");
    int m_alsaBufferMs = 40;
    MpvConfigPolicy m_mpvConfigPolicy;
    quint64 m_fullscreenSyncSerial = 0;
    bool m_activeUserMpvConfig = false;
    TlsTrustController *m_tlsTrust = nullptr;
    const QByteArray m_subtitleFontsPath;
    int m_backJumpSeconds = kSeekStepSeconds;
    int m_forwardCacheSizeMiB = 0;
    SubtitlePreferences m_subtitlePreferences;
    std::optional<SubtitlePreferences> m_previewSubtitlePreferences;
    int m_subtitleBottomClearance = 0;
    int m_subtitlePanelWidth = 0;
    QSize m_subtitleBackButton;
    bool m_imageSubtitle = false;
    bool m_anyImageSubtitle = false;
    bool m_subtitleUnderMenu = false;
    SubtitleViewport m_appliedSubtitleViewport;
    bool m_hdrPlayback = false;
    bool m_hdrInput = false;
    RenderTargetProfile m_renderTarget;
    HdrOutputPreference m_hdrPreference = HdrOutputPreference::Auto;
    RenderTargetOverrides m_renderTargetOverrides;
    bool m_starfishVideoOutput = false;
    QByteArray m_targetTransfer;
    PlaybackPositionTracker m_positionTracker;
    double m_notifiedDuration = 0.0;
    bool m_mpvDurationKnown = false;
    PlaybackTimeline m_timeline;
    MediaSegmentTracker m_segmentTracker;
    std::optional<MediaSegmentTracker::Action> m_segmentPrompt;
    std::optional<double> m_segmentSeekFrom;
    std::optional<double> m_forwardClickFrom;
    bool m_groupPlaybackActive = false;
    std::function<bool()> m_groupHold;
};

} // namespace Spool
