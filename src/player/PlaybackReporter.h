#pragma once

#include "../media/MediaTypes.h"
#include "../provider/PlaybackSource.h"
#include "../provider/UserItemStateSink.h"

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QPromise>
#include <QTimer>
#include <QtTypes>

#include <functional>
#include <memory>

namespace Spool {

struct PlaybackPlace {
    PastPlay::Known held;
    bool current = false;
};

class PlaybackReporter final : public QObject {
    Q_OBJECT

public:
    explicit PlaybackReporter(PlaybackSource *api, QObject *parent = nullptr);

    // A live session owns a tuner and a converted film an encoder, even before
    // the first frame.
    void hold(const PlaybackSession& session);
    void start(const PlaybackSession& session, double playbackRate, int volume, bool muted);
    bool setStreamIndexes(int audioStreamIndex, int subtitleStreamIndex);
    // `reason` is one of the contract's report reasons. A reason other than
    // the periodic "tick" reaches the source even when its report is retried
    // or overtaken by a tick.
    void reportProgress(qint64 positionTicks, bool paused, double playbackRate, int volume, bool muted,
        const QString& reason = QStringLiteral("tick"), bool buffering = false, qint64 runtimeTicks = 0);
    bool retryingProgress() const
    {
        return m_progressRetryTimer.isActive();
    }
    // Queue, repeat and shuffle stay truthful across progress reports; group
    // playback reports an empty repeat mode.
    bool setQueue(const std::vector<PlaybackQueueItem>& queue, const QString& repeatMode, bool shuffled);
    quint64 stop(qint64 positionTicks, bool failed, double playbackRate = 1.0, bool watched = false,
        const QString& transition = {});
    // At program exit a recent answer can stand in for another read.
    void prepareForShutdown();
    // The source is leaving. Hand it any last reports, including pending place checks.
    void hurryStops(const std::function<bool(const QString&)>& leaves);
    // The system may end the app from here on without another word. A place the
    // source has yet to take is handed on through reached() until it has it.
    void keepPlace();
    // A session giving way needs the source's position to close safely.
    using CheckPlace = std::function<QCoro::Task<PlaybackPlace>(PastPlay, bool)>;
    using AfterStop = std::function<QCoro::Task<void>(QString, qint64)>;
    void setCheckPlace(CheckPlace check, AfterStop afterStop = {})
    {
        m_checkPlace = std::move(check);
        m_afterStop = std::move(afterStop);
    }
    // What the source of the paused title holds now.
    using LookElsewhere = std::function<QCoro::Task<PlaybackPlace>(PastPlay)>;
    void setLookElsewhere(LookElsewhere look)
    {
        m_lookElsewhere = std::move(look);
    }
    // Play after a pause holds the reports back until it is known where the
    // title goes on. reportProgress(), which every report passes, ends the hold:
    // with the first one of the film playing on once the look is over (5 s at
    // most), or of a jump, as which a choice is reported too. No other path has
    // to remember it. An answer or a pause older than the hold counts for nothing.
    // If the source gives no answer, the film that plays on here counts as the
    // newest place.
    //
    // Returns where another device has left the title, or 0 if it was watched to
    // the end, when the last check found that just now. Else one check runs beside
    // the playback, and watchedElsewhere() or nothingElsewhere() follows.
    std::optional<qint64> lookElsewhere(qint64 hereTicks);
    bool holding() const
    {
        return m_held != nullptr;
    }
    bool looking() const
    {
        return m_held && m_looking;
    }
    // Nothing has been reported as playing since the last pause.
    bool paused() const
    {
        return m_report && m_report->pausedAtMs;
    }
    // The viewer jumps, so the answer is no longer needed.
    void jumps();
    // Paused again before the answer: as if Play had not been pressed.
    void takeBack();
    // A stop report is on its way. One waiting to be retried does not count.
    bool stopInFlight() const;
    bool holdsStop(const QString& itemId) const
    {
        return m_stopTails.contains(itemId);
    }
    // Wait for a sent stop, or retire its retry before a newer write.
    bool deferUntilStopped(const QString& itemId, std::function<void()> write);

signals:
    void reportFailed(const QString& operation, const QString& message);
    // Emitted after this session and older same-item sessions drain, including
    // final stop attempts. A late report cannot then undo the newest played
    // mutation or restore its cleared resume position.
    void watchedPersistenceRequested(const QString& itemId, quint64 reportId, qint64 deviceAtMs, bool startReported);
    // A stop report reached the source, or gave up; for a live session the
    // source has closed its stream by then.
    void stopSettled(quint64 reportId);
    // The source has the stop, so its saved state now includes this session.
    void stopAccepted(quint64 reportId);
    // The source that was told of this session is gone, and has not said that
    // it has the stop. `known`: what it held for the item, by its own word or
    // because it was told here. `ended`: what the stop would have made of
    // that, or nothing.
    void stopLost(
        const QString& itemId, quint64 reportId, const UserState& known, const UserState& ended, qint64 deviceAtMs);
    // Every 10 s for streams, 30 s for downloads, on a seek or pause and at
    // the stop. Only a source that keeps reports has a report ID.
    void reached(const Spool::PastPlay& play, quint64 reportId, qint64 stopDeviceAtMs);
    // The source has the kept place, or a later one.
    void placeTaken(const QString& itemId);
    // Where to go on from another device, or 0 if it was watched to the end.
    void watchedElsewhere(qint64 ticks);
    // The check beside the playback found nothing to ask about.
    void nothingElsewhere();
    // The viewer goes on, knowing what the source of the title held.
    void wentOn(const QString& itemId, const Spool::PastPlay::Known& held);
    // The session was closed for another play, and with it a conversion ends.
    void sessionClosed();
    void started(const QString& itemId);
    // The source says the running session is over, and why.
    void endedBySource(const QVariantMap& issue);
    // The source says what it holds for the item. `reportId` is the stop it
    // answers, or zero.
    void userStateReceived(const QString& itemId, const UserState& state, quint64 reportId);

private:
    friend struct PlayOutboxTestAccess;
    friend struct PlaybackSourceSwitchTestAccess;
    static constexpr qint64 kRecentMs = 15'000;
    struct Report {
        PlaybackSession session;
        QPointer<PlaybackSource> context;
        quint64 id = 0;
        qint64 stopPositionTicks = 0;
        // Where the play last moved to, and when. No time until it moves.
        qint64 movedToTicks = 0;
        qint64 movedAtMs = 0;
        qint64 pausedAtMs = 0;
        qint64 reachedAtMs = 0;
        double stopPlaybackRate = 1.0;
        bool active = true;
        // Its first picture or sound came.
        bool begun = false;
        // Its source keeps what is reported.
        bool kept = false;
        bool placeKept = false;
        UserState known;
        bool startInFlight = false;
        bool startReported = false;
        bool startDelivered() const
        {
            return kept && startReported;
        }
        bool progressInFlight = false;
        // A pause or jump waiting for its first attempt.
        bool newPause = false;
        // That is a jump, or a choice, which no look may ask about again.
        bool newJump = false;
        std::optional<qint64> toldTicks;
        // Another play took the place while paused. The local player stays open.
        bool gaveWay = false;
        // The pause whose place another play took.
        qint64 takenAtMs = -1;
        bool stopPending = false;
        QElapsedTimer checked;
        // What a check of this pause found instead of its own place.
        std::optional<PastPlay::Known> elsewhere;
        QElapsedTimer foundElsewhere;
        std::shared_ptr<QPromise<PlaybackPlace>> stopReading;
        bool recentlyChecked() const
        {
            return pausedAtMs && checked.isValid() && checked.elapsed() <= kRecentMs && takenAtMs != pausedAtMs;
        }
        PlaybackSource::LastStop lastStop;
        bool stopFailed = false;
        bool watched = false;
        bool stopFinished = false;
        bool stopTold = false;
        bool stopRetryWaiting = false;
        // The source ended the play, so its reports are not sent again.
        bool ended = false;
        QList<std::function<void()>> waiting;
    };
    using ReportPtr = std::shared_ptr<Report>;

    void sendStart();
    void sendProgress();
    QCoro::Task<PlaybackReply> tryProgress(ReportPtr report, PlaybackSession session, qint64 positionTicks, bool paused,
        double playbackRate, int volume, bool muted);
    static void setKnown(const ReportPtr& report, const PastPlay::Known& held);
    QCoro::Task<PlaybackPlace> checkPlace(ReportPtr report, bool newPause);
    // `pausedAtMs`: when the pause began that was compared.
    QCoro::Task<void> giveWay(ReportPtr report, PlaybackPlace place, qint64 pausedAtMs);
    static std::optional<qint64> placeToAskAbout(qint64 hereTicks, const PastPlay::Known& held);
    void findNothing();
    void sendStopIfReady(const ReportPtr& report);
    void sendStop(const ReportPtr& report, int attempt);
    QCoro::Task<std::optional<PlaybackReply>> tryStop(ReportPtr report, int attempt);
    PastPlay pastPlay(const Report& report) const;
    void finishStop(const ReportPtr& report);
    void noteReached(const ReportPtr& report, qint64 positionTicks, bool tick = false);
    void sayReached(const ReportPtr& report);
    void yieldStop(const ReportPtr& report);
    void loseStop(const ReportPtr& report);
    void takeReply(const ReportPtr& report, const PlaybackReply& reply);
    bool contextCurrent(const ReportPtr& report) const;

    QPointer<PlaybackSource> m_api;
    CheckPlace m_checkPlace;
    AfterStop m_afterStop;
    LookElsewhere m_lookElsewhere;
    // The paused play whose place is not settled.
    ReportPtr m_held;
    // The paused play whose new stream has yet to begin. The pause goes on.
    ReportPtr m_replaced;
    bool m_looking = false;
    bool m_jumps = false; // and that place has not been reported yet
    quint64 m_looks = 0;
    QTimer m_lookTimer;
    bool m_quitting = false;
    ReportPtr m_report;
    quint64 m_nextReportId = 0;
    // The latest outstanding stop for each scoped item.
    QHash<QString, ReportPtr> m_stopTails;
    QTimer m_startRetryTimer;
    QTimer m_progressRetryTimer;
    qint64 m_pendingPositionTicks = 0;
    bool m_pendingPaused = false;
    double m_pendingPlaybackRate = 1.0;
    double m_startPlaybackRate = 1.0;
    int m_startVolume = 100;
    int m_pendingVolume = 100;
    bool m_startMuted = false;
    bool m_pendingMuted = false;
    bool m_progressPending = false;
    PlaybackReportDetails m_pendingDetails;
};

} // namespace Spool
