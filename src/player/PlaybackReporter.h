#pragma once

#include "../media/MediaTypes.h"
#include "../provider/PlaybackSource.h"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QtTypes>

#include <functional>
#include <memory>

namespace Spool {

class PlaybackReporter final : public QObject {
    Q_OBJECT

public:
    explicit PlaybackReporter(PlaybackSource *api, QObject *parent = nullptr);

    void start(const PlaybackSession& session, double playbackRate, int volume, bool muted);
    bool setStreamIndexes(int audioStreamIndex, int subtitleStreamIndex);
    void reportProgress(qint64 positionTicks, bool paused, double playbackRate, int volume, bool muted);
    bool retryingProgress() const
    {
        return m_progressRetryTimer.isActive();
    }
    // Queue, repeat and shuffle stay truthful across progress reports; group
    // playback reports an empty repeat mode.
    bool setQueue(const std::vector<PlaybackQueueItem>& queue, const QString& repeatMode, bool shuffled);
    quint64 stop(qint64 positionTicks, bool failed, double playbackRate = 1.0, bool watched = false);
    // A stop report is on its way. One waiting to be retried does not count.
    bool stopInFlight() const;
    // Wait for a sent stop, or retire its retry before a newer write.
    bool deferUntilStopped(const QString& itemId, std::function<void()> write);

signals:
    void reportFailed(const QString& operation, const QString& message);
    // Emitted after this session and older same-item sessions drain, including
    // final stop attempts. A late report cannot then undo the newest played
    // mutation or restore its cleared resume position.
    void watchedPersistenceRequested(const QString& itemId, quint64 reportId);
    // A stop report reached the source, or gave up; for a live session the
    // source has closed its stream by then.
    void stopSettled(quint64 reportId);
    // The source has the stop, so its saved state now includes this session.
    void stopAccepted(quint64 reportId);

private:
    struct Report {
        PlaybackSession session;
        QPointer<PlaybackSource> context;
        quint64 id = 0;
        qint64 stopPositionTicks = 0;
        double stopPlaybackRate = 1.0;
        bool active = true;
        bool startInFlight = false;
        bool startReported = false;
        bool progressInFlight = false;
        bool stopPending = false;
        bool stopFailed = false;
        bool watched = false;
        bool stopFinished = false;
        bool stopRetryWaiting = false;
        QList<std::function<void()>> waiting;
    };
    using ReportPtr = std::shared_ptr<Report>;

    void sendStart();
    void sendProgress();
    void sendStopIfReady(const ReportPtr& report);
    void sendStop(const ReportPtr& report, int attempt);
    void finishStop(const ReportPtr& report);
    bool contextCurrent(const ReportPtr& report) const;

    QPointer<PlaybackSource> m_api;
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
};

} // namespace Spool
