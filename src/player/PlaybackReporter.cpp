#include "PlaybackReporter.h"

#include "../common/AsyncTask.h"

#include <algorithm>

namespace Spool {

namespace {

    constexpr int kReportRetryDelayMs = 5000;
    constexpr int kMaxStopReportAttempts = 3;

} // namespace

PlaybackReporter::PlaybackReporter(PlaybackSource *api, QObject *parent)
    : QObject(parent)
    , m_api(api)
{
    m_startRetryTimer.setSingleShot(true);
    m_startRetryTimer.setInterval(kReportRetryDelayMs);
    m_progressRetryTimer.setSingleShot(true);
    m_progressRetryTimer.setInterval(kReportRetryDelayMs);

    connect(&m_startRetryTimer, &QTimer::timeout, this, &PlaybackReporter::sendStart);
    connect(&m_progressRetryTimer, &QTimer::timeout, this, &PlaybackReporter::sendProgress);
}

void PlaybackReporter::start(const PlaybackSession& session, double playbackRate, int volume, bool muted)
{
    m_report = std::make_shared<Report>();
    m_report->session = session;
    m_report->context = m_api ? m_api->reportingContext(session.itemId) : nullptr;
    m_report->id = ++m_nextReportId;
    m_startPlaybackRate = playbackRate;
    m_startVolume = volume;
    m_startMuted = muted;
    m_progressPending = false;
    m_startRetryTimer.stop();
    m_progressRetryTimer.stop();
    sendStart();
}

bool PlaybackReporter::setStreamIndexes(int audioStreamIndex, int subtitleStreamIndex)
{
    if (!m_report || !m_report->active
        || (m_report->session.audioStreamIndex == audioStreamIndex
            && m_report->session.subtitleStreamIndex == subtitleStreamIndex)) {
        return false;
    }
    m_report->session.audioStreamIndex = audioStreamIndex;
    m_report->session.subtitleStreamIndex = subtitleStreamIndex;
    return true;
}

bool PlaybackReporter::setQueue(const std::vector<PlaybackQueueItem>& queue, const QString& repeatMode, bool shuffled)
{
    if (!m_report || !m_report->active)
        return false;
    m_report->session.nowPlayingQueue = queue;
    m_report->session.repeatMode = repeatMode;
    m_report->session.shuffled = shuffled;
    return true;
}

void PlaybackReporter::reportProgress(qint64 positionTicks, bool paused, double playbackRate, int volume, bool muted)
{
    if (!m_report || !m_report->active || !m_api)
        return;

    m_pendingPositionTicks = positionTicks;
    m_pendingPaused = paused;
    m_pendingPlaybackRate = playbackRate;
    m_pendingVolume = volume;
    m_pendingMuted = muted;
    m_progressPending = true;
    if (!m_report->progressInFlight && !m_progressRetryTimer.isActive())
        sendProgress();
}

quint64 PlaybackReporter::stop(qint64 positionTicks, bool failed, double playbackRate, bool watched)
{
    const ReportPtr report = m_report;
    if (!report || !report->active)
        return 0;

    report->active = false;
    report->stopPending = true;
    report->stopPositionTicks = positionTicks;
    report->stopFailed = failed;
    report->stopPlaybackRate = playbackRate;
    report->watched = watched;
    const ReportPtr predecessor = m_stopTails.value(report->session.itemId);
    if (predecessor) {
        report->predecessor = predecessor;
        predecessor->successor = report;
    }
    m_stopTails.insert(report->session.itemId, report);
    m_startRetryTimer.stop();
    m_progressRetryTimer.stop();
    m_progressPending = false;
    sendStopIfReady(report);
    return report->id;
}

bool PlaybackReporter::stopInFlight() const
{
    return std::any_of(m_stopTails.cbegin(), m_stopTails.cend(), [](ReportPtr report) {
        // A later stop of the same item waits for the earlier one.
        while (report->predecessor && !report->predecessor->stopFinished)
            report = report->predecessor;
        return !report->stopRetryWaiting;
    });
}

void PlaybackReporter::sendStopIfReady(const ReportPtr& report)
{
    if (!report->stopPending || report->startInFlight || report->progressInFlight
        || (report->predecessor && !report->predecessor->stopFinished))
        return;
    report->stopPending = false;
    if (!m_api) {
        finishStop(report);
        return;
    }
    sendStop(report, 1);
}

bool PlaybackReporter::contextCurrent(const ReportPtr& report) const
{
    return m_api && report->context && m_api->reportingContext(report->session.itemId) == report->context.data();
}

void PlaybackReporter::sendStop(const ReportPtr& report, int attempt)
{
    report->stopRetryWaiting = false;
    if (!contextCurrent(report)) {
        report->watched = false;
        finishStop(report);
        return;
    }
    Async::runScoped(
        this,
        m_api->reportPlaybackStopped(
            report->session, report->stopPositionTicks, report->stopFailed, report->stopPlaybackRate),
        [this, report]() {
            emit stopAccepted(report->id);
            finishStop(report);
        },
        [this, report, attempt](const std::exception_ptr& error) {
            if (!contextCurrent(report)) {
                report->watched = false;
                finishStop(report);
                return;
            }
            qWarning() << "player: playback stop report attempt" << attempt << "failed:" << exceptionMessage(error);
            emit reportFailed(QStringLiteral("playback stop"), exceptionMessage(error));
            if (attempt >= kMaxStopReportAttempts) {
                finishStop(report);
                return;
            }
            report->stopRetryWaiting = true;
            QTimer::singleShot(kReportRetryDelayMs, this, [this, report, attempt]() { sendStop(report, attempt + 1); });
        },
        "playback stop report");
}

void PlaybackReporter::finishStop(const ReportPtr& report)
{
    if (report->stopFinished)
        return;
    report->stopFinished = true;
    report->predecessor.reset();
    if (m_stopTails.value(report->session.itemId) == report)
        m_stopTails.remove(report->session.itemId);
    if (report->watched)
        emit watchedPersistenceRequested(report->session.itemId, report->id);
    emit stopSettled(report->id);
    if (const ReportPtr successor = report->successor.lock())
        sendStopIfReady(successor);
}

void PlaybackReporter::sendStart()
{
    const ReportPtr report = m_report;
    if (!report || !report->active || !m_api || report->startInFlight || report->startReported)
        return;
    if (!contextCurrent(report)) {
        report->active = false;
        return;
    }

    report->startInFlight = true;
    Async::runScoped(
        this, m_api->reportPlaybackStart(report->session, m_startPlaybackRate, m_startVolume, m_startMuted),
        [this, report]() {
            report->startInFlight = false;
            report->startReported = true;
            sendStopIfReady(report);
            if (report == m_report && report->active)
                sendProgress();
        },
        [this, report](const std::exception_ptr& error) {
            report->startInFlight = false;
            if (report == m_report && report->active)
                m_startRetryTimer.start();
            qWarning() << "player: playback start report failed:" << exceptionMessage(error);
            emit reportFailed(QStringLiteral("playback start"), exceptionMessage(error));
            sendStopIfReady(report);
        },
        "playback start report");
}

void PlaybackReporter::sendProgress()
{
    const ReportPtr report = m_report;
    if (!report || !report->active || !m_api || !report->startReported || report->progressInFlight
        || !m_progressPending)
        return;
    if (!contextCurrent(report)) {
        report->active = false;
        return;
    }

    report->progressInFlight = true;
    m_progressPending = false;
    const qint64 positionTicks = m_pendingPositionTicks;
    const bool paused = m_pendingPaused;
    const double playbackRate = m_pendingPlaybackRate;
    const int volume = m_pendingVolume;
    const bool muted = m_pendingMuted;
    Async::runScoped(
        this, m_api->reportPlaybackProgress(report->session, positionTicks, paused, playbackRate, volume, muted),
        [this, report]() {
            report->progressInFlight = false;
            sendStopIfReady(report);
            if (report == m_report && report->active)
                sendProgress();
        },
        [this, report](const std::exception_ptr& error) {
            report->progressInFlight = false;
            if (report == m_report && report->active) {
                m_progressPending = true;
                m_progressRetryTimer.start();
            }
            qWarning() << "player: playback progress report failed:" << exceptionMessage(error);
            emit reportFailed(QStringLiteral("playback progress"), exceptionMessage(error));
            sendStopIfReady(report);
        },
        "playback progress report");
}

} // namespace Spool
