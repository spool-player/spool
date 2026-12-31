#include "PlaybackReporter.h"

#include "../common/AsyncTask.h"

#include <QCoroFuture>
#include <QDateTime>

#include <algorithm>

namespace Spool {

namespace {

    constexpr int kReportRetryDelayMs = 5000;
    constexpr int kMaxStopReportAttempts = 3;
    // Every other five-second report, allowing for timer jitter.
    constexpr qint64 kStreamReachedMs = 9'000;
    constexpr qint64 kDownloadReachedMs = 30'000;
    const QString kTick = QStringLiteral("tick");
    // What is played and can be marked as watched, as in ItemTypes.js. Of sound see hasPlace.
    const QStringList kWatchable { QStringLiteral("Movie"), QStringLiteral("Episode"), QStringLiteral("Video"),
        QStringLiteral("MusicVideo") };

    qint64 lengthOf(const PlaybackSession& session)
    {
        return session.runtimeTicks > 0 ? session.runtimeTicks : session.report.runtimeTicks;
    }

    bool hasPlace(const PlaybackSession& session, qint64 positionTicks)
    {
        return kWatchable.contains(session.itemType)
            || ((session.itemType == u"Audio" || session.itemType == u"AudioBook")
                && keepsPlace(session.itemType, lengthOf(session), positionTicks));
    }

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

void PlaybackReporter::hold(const PlaybackSession& session, bool paused)
{
    m_report = std::make_shared<Report>();
    m_report->session = session;
    m_report->context = m_api ? m_api->reportingContext(session.itemId) : nullptr;
    m_report->active = !m_api || m_report->context;
    m_report->kept = m_report->context && m_report->context->reportsPlayback();
    const bool continuing
        = m_play && session.itemId == m_play->itemId && session.report.transition == QStringLiteral("restart");
    if (!continuing) {
        const auto since = m_play ? m_play->pause.since : 0;
        m_play = std::make_shared<Play>();
        m_play->itemId = session.itemId;
        // The position mapped from another account says nothing about what
        // this one holds. Only the time of the pause goes with it.
        if (paused && session.switchingSource)
            m_play->pause.since = since ? since : QDateTime::currentMSecsSinceEpoch();
        else
            m_play->known = { session.played, normalizedResumeTicks(session.startTimeTicks, session.runtimeTicks),
                session.datePlayed };
        m_play->movedToTicks = session.startTimeTicks;
    }
    m_report->play = m_play;
    m_report->id = ++m_nextReportId;
}

void PlaybackReporter::start(const PlaybackSession& session, double playbackRate, int volume, bool muted, bool paused)
{
    if (!m_report || m_report->begun)
        hold(session, paused);
    else
        m_report->session = session;
    if (!paused && m_play->pause.since)
        resume();
    m_report->begun = true;
    m_report->session.report.deviceAtMs = QDateTime::currentMSecsSinceEpoch();
    m_startPlaybackRate = playbackRate;
    m_startVolume = volume;
    m_startMuted = muted;
    m_progressPending = false;
    m_startRetryTimer.stop();
    m_progressRetryTimer.stop();
    emit started(session.itemId);
    const auto report = m_report;
    report->startInFlight = true;
    const auto begin = [this, report] {
        report->startInFlight = false;
        if (report->active && report == m_report)
            sendStart();
        else
            sendStopIfReady(report);
    };
    if (!deferUntilStopped(session.itemId, begin))
        begin();
}

bool PlaybackReporter::deferUntilStopped(const QString& itemId, std::function<void()> write)
{
    const auto stop = m_stopTails.value(itemId);
    if (!stop)
        return false;
    stop->waiting.append(std::move(write));
    if (stop->stopRetryWaiting) {
        if (stop->play->pause.taken)
            yieldStop(stop);
        else
            finishStop(stop);
    }
    return true;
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

void PlaybackReporter::reportProgress(qint64 positionTicks, bool paused, double playbackRate, int volume, bool muted,
    const QString& reason, bool buffering, qint64 runtimeTicks)
{
    if (!m_report || !m_report->active || !m_api)
        return;

    const bool seek = reason == QStringLiteral("seek");
    if (m_play->pause.taken && paused && !seek)
        return;
    // Without a session nobody waits for a heartbeat.
    const auto& session = m_report->session;
    if (paused && reason == kTick && m_play->pause.since && !session.live && session.playSessionId.isEmpty()
        && isSamePosition(positionTicks, m_play->movedToTicks))
        return;

    // A fresh snapshot supersedes the retry, even if it is another pause.
    m_progressRetryTimer.stop();
    m_pendingPositionTicks = positionTicks;
    m_pendingPaused = paused;
    m_pendingPlaybackRate = playbackRate;
    m_pendingVolume = volume;
    m_pendingMuted = muted;
    if (!m_progressPending || reason != kTick)
        m_pendingDetails.reason = reason;
    m_pendingDetails.buffering = buffering;
    m_pendingDetails.runtimeTicks = runtimeTicks;
    m_pendingDetails.deviceAtMs = QDateTime::currentMSecsSinceEpoch();
    if (m_play->pause.since && (!paused || seek)) {
        // A replacement opened silently while the other play had the place.
        if (m_play->pause.taken && !m_report->startReported)
            m_report->session.startTimeTicks = positionTicks;
        resume();
    }
    if (paused && !m_play->pause.since) {
        m_play->pause.since = m_pendingDetails.deviceAtMs;
        m_play->pause.fresh = true;
    }
    m_progressPending = true;
    const bool periodic = reason == kTick || reason == QStringLiteral("track") || reason == QStringLiteral("volume");
    noteReached(m_report, positionTicks, periodic);
    if (!m_report->startReported && !m_startRetryTimer.isActive())
        sendStart();
    else
        sendProgress();
}

quint64 PlaybackReporter::stop(
    qint64 positionTicks, bool failed, double playbackRate, bool watched, const QString& transition)
{
    // Until its stop is settled m_stopTails has it, and then nobody.
    const ReportPtr report = std::exchange(m_report, {});
    if (!report || !report->active)
        return 0;
    // Only a tuner or a conversion needs releasing before the first frame.
    if (!report->begun && !report->session.live && report->session.playMethod == u"DirectPlay")
        return 0;

    report->active = false;
    report->stopPending = true;
    report->stopPositionTicks = positionTicks;
    // A film that never showed must not move its remembered place.
    report->stopFailed = failed || (!report->begun && !report->session.live);
    report->stopPlaybackRate = playbackRate;
    report->watched = watched;
    auto& details = report->session.report;
    details.deviceAtMs = report->play->pause.since ? report->play->pause.since : QDateTime::currentMSecsSinceEpoch();
    details.transition = transition;
    m_stopTails.insert(report->session.itemId, report);
    if (report->session.itemType == u"Audio" && !hasPlace(report->session, positionTicks))
        sayReached(report);
    else
        noteReached(report, positionTicks);
    m_startRetryTimer.stop();
    m_progressRetryTimer.stop();
    m_progressPending = false;
    sendStopIfReady(report);
    return report->id;
}

void PlaybackReporter::keepPlace()
{
    if (!m_report || !m_report->active || m_play->pause.taken
        || (m_play->known.resumeTicks && isSamePosition(*m_play->known.resumeTicks, m_play->movedToTicks)))
        return;
    m_report->placeKept = true;
    sayReached(m_report);
}

bool PlaybackReporter::stopInFlight() const
{
    return std::any_of(
        m_stopTails.cbegin(), m_stopTails.cend(), [](const ReportPtr& report) { return !report->stopRetryWaiting; });
}

void PlaybackReporter::sendStopIfReady(const ReportPtr& report)
{
    if (!report->stopPending || report->startInFlight || report->progressInFlight)
        return;
    report->stopPending = false;
    if (!m_api) {
        finishStop(report);
        return;
    }
    sendStop(report, 1);
}

void PlaybackReporter::prepareForShutdown()
{
    m_quitting = true;
    // The window may already have stopped the player and begun the read.
    auto reports = m_stopTails.values();
    if (m_report)
        reports.append(m_report);
    for (const auto& report : reports) {
        const auto read = report->stopReading;
        if (read && !read->future().isFinished() && !report->lastStop && report->play->pause.recentlyChecked()) {
            read->addResult(PlaybackPlace { pastPlay(*report).known, true });
            read->finish();
        }
    }
}

void PlaybackReporter::hurryStops(const std::function<bool(const QString&)>& leaves)
{
    for (const ReportPtr& report : m_stopTails.values()) {
        if (!leaves(report->session.itemId) || (!report->stopPending && !report->stopReading))
            continue;
        if (!report->stopReading) {
            // A close that is already on its way names the other place.
            if (report->play->pause.since && report->play->pause.taken)
                report->closed = true;
            report->stopPending = false;
            sendStop(report, 1);
        }
        if (report->stopReading && !report->lastStop && contextCurrent(report)) {
            report->stopPending = false;
            report->lastStop = m_api->reserveStop(report->session, report->stopPlaybackRate);
        }
    }
}

// The old source may disappear from the hub before its check answers.
// Only its own worker can then close this session, before signing out.
QCoro::Task<PlaybackPlace> PlaybackReporter::checkPlace(ReportPtr report, bool newPause)
{
    const QPointer<PlaybackReporter> guard(this);
    const auto compared = report->play;
    auto play = pastPlay(*report);
    if (m_quitting && report->play->pause.recentlyChecked())
        co_return PlaybackPlace { play.known, true };
    // A stream's starting offset alone is no evidence that the source
    // ever held it. A failed first read leaves the order unknown.
    if (!newPause && !compared->delivered->toldTicks && !compared->pause.checked.isValid())
        play.known.resumeTicks.reset();
    auto read = std::make_shared<QPromise<PlaybackPlace>>();
    read->start();
    report->stopReading = read;
    std::optional<PlaybackPlace> place;
    try {
        m_checkPlace(play, newPause)
            .then(
                [read](PlaybackPlace answer) {
                    if (!read->future().isFinished()) {
                        read->addResult(std::move(answer));
                        read->finish();
                    }
                },
                [read](const std::exception&) {
                    if (!read->future().isFinished()) {
                        read->setException(std::current_exception());
                        read->finish();
                    }
                });
        place = co_await read->future();
        // A pause can have arrived since the place we read before it.
        if (const auto told = compared->delivered->toldTicks; told && place->held.resumeTicks
            && !place->held.played.value_or(false) && isSamePosition(*place->held.resumeTicks, *told))
            place->current = true;
        if (place->current) {
            compared->known = place->held;
            compared->pause.checked.start();
        } else
            compared->pause.checked.invalidate();
    } catch (const std::exception&) {
        compared->pause.checked.invalidate();
        report->stopReading.reset();
        if (!report->lastStop)
            throw;
    }
    report->stopReading.reset();
    if (!report->lastStop)
        co_return *place;

    const bool taken = place && (!place->current || report->play->pause.taken);
    const bool close = !place || taken;
    const auto ticks = close ? (place ? place->held.resumeTicks.value_or(0) : 0) : report->stopPositionTicks;
    bool told = false;
    try {
        if (!close || !report->session.playSessionId.isEmpty())
            co_await report->lastStop(ticks, close || report->stopFailed);
        told = true;
    } catch (const std::exception&) {
        // The outbox still holds the play if the source comes back.
    }
    if (guard && !report->stopFinished) {
        if (taken)
            yieldStop(report);
        else if (!place || !told) {
            report->stopFailed = true;
            loseStop(report);
        } else {
            report->stopTold = true;
            emit stopAccepted(report->id);
            finishStop(report);
        }
    }
    co_return PlaybackPlace {};
}

bool PlaybackReporter::contextCurrent(const ReportPtr& report) const
{
    return m_api && report->context && m_api->reportingContext(report->session.itemId) == report->context.data();
}

void PlaybackReporter::resume()
{
    // Leave an outstanding check or close with the pause it compared.
    m_play = std::make_shared<Play>(*m_play);
    m_play->pause = {};
    m_report->play = m_play;
}

QCoro::Task<void> PlaybackReporter::giveWay(ReportPtr report, PlaybackPlace place, PlayPtr play)
{
    play->pause.taken = true;
    // A silent session can time out and save its last heartbeat. End it
    // without credit. A timeline may save the offset even on failure.
    const QPointer<PlaybackReporter> guard(this);
    if (report == m_report && !report->session.playSessionId.isEmpty())
        emit sessionClosed();
    if (!report->session.playSessionId.isEmpty() && place.held.resumeTicks) {
        auto session = report->session;
        session.report.transition.clear();
        co_await m_api->reportPlaybackStopped(session, *place.held.resumeTicks, true, report->stopPlaybackRate);
    }
    // Only a successful close makes the other place our starting point.
    play->known = place.held;
    // An unpause or seek since the check is the newest play. Its stop counts.
    report->closed = report->active || report->play == play;
    if (guard && report == m_report && report->play == play)
        emit placeTaken(report->session.itemId);
}

QCoro::Task<std::optional<PlaybackReply>> PlaybackReporter::tryStop(ReportPtr report, int attempt)
{
    if (report->closed || (report->play->pause.taken && report->session.playSessionId.isEmpty()))
        co_return std::nullopt;
    if ((attempt > 1 || report->play->pause.since) && m_checkPlace && report->kept && !report->session.live
        && hasPlace(report->session, report->stopPositionTicks)) {
        const QPointer<PlaybackReporter> guard(this);
        // A queued jump counts once the play has started, even if this
        // stream is replaced before its own start. A failed start alone
        // still compares against the original place.
        const bool newPause = std::exchange(report->play->pause.fresh, false);
        const auto place = co_await checkPlace(report, report->startDelivered() && newPause);
        if (report->stopFinished)
            co_return std::nullopt;
        if (!guard || !contextCurrent(report))
            throw std::runtime_error("source_changed");
        if (!place.current || report->play->pause.taken) {
            co_await giveWay(report, place, report->play);
            co_return std::nullopt;
        }
        // As during its backoff, a retry ends when something newer waits.
        if (attempt > 1 && !report->waiting.isEmpty()) {
            finishStop(report);
            co_return std::nullopt;
        }
    }
    if (!report->startDelivered() && report->session.report.transition == u"restart")
        report->session.report.transition.clear();
    const QPointer<PlaybackReporter> guard(this);
    auto reply = co_await m_api->reportPlaybackStopped(
        report->session, report->stopPositionTicks, report->stopFailed, report->stopPlaybackRate);
    if (guard && contextCurrent(report) && !report->stopFailed && !report->waiting.empty() && m_afterStop)
        co_await m_afterStop(report->session.itemId, report->stopPositionTicks);
    co_return reply;
}

void PlaybackReporter::sendStop(const ReportPtr& report, int attempt)
{
    if (report->stopFinished)
        return;
    report->stopRetryWaiting = false;
    if (!contextCurrent(report)) {
        loseStop(report);
        return;
    }
    Async::runScoped(
        this, tryStop(report, attempt),
        [this, report](const std::optional<PlaybackReply>& reply) {
            if (report->stopFinished)
                return;
            if (!reply) {
                yieldStop(report);
                return;
            }
            takeReply(report, *reply);
            report->stopTold = true;
            if (report->kept)
                emit stopAccepted(report->id);
            finishStop(report);
        },
        [this, report, attempt](const std::exception_ptr& error) {
            if (!contextCurrent(report)) {
                loseStop(report);
                return;
            }
            qWarning() << "player: playback stop report attempt" << attempt << "failed:" << exceptionMessage(error);
            emit reportFailed(QStringLiteral("playback stop"), exceptionMessage(error));
            if (report->ended || !report->waiting.isEmpty() || attempt >= kMaxStopReportAttempts) {
                if (report->play->pause.taken) {
                    // A failed close cannot turn into a watched write, even with a restart waiting.
                    yieldStop(report);
                } else if (attempt > 1 && report->watched && m_checkPlace) {
                    // Even the read may have failed. Leave the mark to the outbox.
                    report->stopFailed = true;
                    loseStop(report);
                } else {
                    finishStop(report);
                }
                return;
            }
            report->stopRetryWaiting = true;
            QTimer::singleShot(kReportRetryDelayMs, this, [this, report, attempt]() { sendStop(report, attempt + 1); });
        },
        "playback stop report");
}

void PlaybackReporter::noteReached(const ReportPtr& report, qint64 positionTicks, bool tick)
{
    auto& play = *report->play;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // An explicit position must match the pause, seek or stop sent to the source.
    const bool exact = report->kept && !tick;
    if (exact ? positionTicks != play.movedToTicks : !isSamePosition(positionTicks, play.movedToTicks)) {
        play.movedToTicks = positionTicks;
        // A seek can land just as playback pauses. Its position may only
        // count once the viewer leaves, long after they stopped watching.
        play.movedAtMs = play.pause.since ? play.pause.since : now;
    }
    // The first tick can arrive just short of the minimum resume position.
    // It must not cost the next tick its turn.
    if (tick && report->kept && !normalizedResumeTicks(positionTicks, report->session.runtimeTicks))
        return;
    const auto interval = report->kept ? kStreamReachedMs : kDownloadReachedMs;
    if (!play.movedAtMs || (tick && now - play.reachedAtMs < interval))
        return;
    play.reachedAtMs = now;
    sayReached(report);
}

void PlaybackReporter::sayReached(const ReportPtr& report)
{
    const auto& session = report->session;
    const auto& play = *report->play;
    if (play.pause.taken)
        return;
    const bool place = hasPlace(session, std::max(play.movedToTicks, report->stopPositionTicks));
    // Songs have only a completion, dated at the end, never a place.
    if (session.itemType == u"Audio" && !place && report->stopPending && report->watched && !report->stopFailed
        && !session.live) {
        emit reached({ session.itemId, session.report.deviceAtMs, 0, session.runtimeTicks, true, {},
                         report->startDelivered(), true },
            report->kept ? report->id : 0, session.report.deviceAtMs);
        return;
    }
    if (session.live || !place || (!play.movedAtMs && !report->watched))
        return;
    emit reached(pastPlay(*report), report->kept ? report->id : 0, report->active ? 0 : session.report.deviceAtMs);
}

PastPlay PlaybackReporter::pastPlay(const Report& report) const
{
    const auto& session = report.session;
    const auto& play = *report.play;
    const auto at = play.pause.since ? play.pause.since : session.report.deviceAtMs;
    return { session.itemId, play.movedAtMs ? play.movedAtMs : at, play.movedToTicks, lengthOf(session), report.watched,
        { play.known.played, play.known.resumeTicks, play.known.datePlayed, report.stopTold,
            report.stopTold ? QDateTime::currentMSecsSinceEpoch() : 0 },
        report.startDelivered() };
}

void PlaybackReporter::yieldStop(const ReportPtr& report)
{
    // No follow-up watched write may undo the other play either.
    report->stopFailed = true;
    if (m_stopTails.value(report->session.itemId) == report)
        emit placeTaken(report->session.itemId);
    loseStop(report);
}

void PlaybackReporter::loseStop(const ReportPtr& report)
{
    const auto& session = report->session;
    UserState ended;
    // What waits for this stop is newer.
    if (!report->stopFailed && !session.live && report->waiting.isEmpty()
        && hasPlace(session, report->stopPositionTicks)) {
        if (report->watched)
            ended.played = true;
        else
            ended.resumeTicks = normalizedResumeTicks(report->stopPositionTicks, session.runtimeTicks);
    }
    if (std::exchange(report->watched, false) || report->kept)
        emit stopLost(session.itemId, report->id,
            { .played = report->play->known.played, .resumeTicks = report->play->known.resumeTicks }, ended,
            report->startDelivered() ? 0 : session.report.deviceAtMs);
    finishStop(report);
}

void PlaybackReporter::finishStop(const ReportPtr& report)
{
    if (report->stopFinished)
        return;
    report->stopFinished = true;
    if (m_stopTails.value(report->session.itemId) == report)
        m_stopTails.remove(report->session.itemId);
    if (report->watched) {
        sayReached(report);
        emit watchedPersistenceRequested(
            report->session.itemId, report->id, report->session.report.deviceAtMs, report->startDelivered());
    }
    emit stopSettled(report->id);
    for (const auto& write : std::exchange(report->waiting, {}))
        write();
}

void PlaybackReporter::takeReply(const ReportPtr& report, const PlaybackReply& reply)
{
    if (!contextCurrent(report))
        return;
    if (reply.userState)
        emit userStateReceived(
            report->session.itemId, *reply.userState, report->stopPending || report->active ? 0 : report->id);
    // A stop already under way has nothing left to end.
    if (!reply.ended || report->ended)
        return;
    report->ended = true;
    if (report == m_report && report->active) {
        m_progressPending = false;
        emit endedBySource(*reply.ended);
    }
}

QCoro::Task<std::optional<PlaybackReply>> PlaybackReporter::tryStart(ReportPtr report)
{
    const auto play = report->play;
    // A start can itself save the position. Check a new account or a
    // replacement whose previous stream could not check before closing.
    if (play->pause.since && !play->pause.fresh && !play->pause.recentlyChecked() && m_checkPlace && report->kept
        && !report->session.live && hasPlace(report->session, play->movedToTicks)) {
        const QPointer<PlaybackReporter> guard(this);
        const auto place = co_await checkPlace(report, false);
        if (!guard || !report->active || !contextCurrent(report))
            co_return std::nullopt;
        if (report->play == play && !place.current) {
            co_await giveWay(report, place, play);
            co_return std::nullopt;
        }
    }
    // The previous start may have settled while this stream waited for its stop.
    auto session = report->session;
    if (!report->startDelivered())
        session.report.transition.clear();
    co_return co_await m_api->reportPlaybackStart(session, m_startPlaybackRate, m_startVolume, m_startMuted);
}

void PlaybackReporter::sendStart()
{
    const ReportPtr report = m_report;
    if (!report || !report->active || !report->begun || report->startInFlight || report->startReported
        || !contextCurrent(report))
        return;
    if (report->play->pause.taken) {
        // No heartbeats will keep a silent conversion alive.
        if (!report->session.playSessionId.isEmpty() && report->session.converted())
            emit sessionClosed();
        return;
    }

    report->startInFlight = true;
    Async::runScoped(
        this, tryStart(report),
        [this, report](const std::optional<PlaybackReply>& reply) {
            report->startInFlight = false;
            if (!reply) {
                sendStopIfReady(report);
                if (report == m_report && report->active && !report->play->pause.taken)
                    sendStart();
                return;
            }
            report->closed = false;
            report->startReported = true;
            report->play->delivered->started = true;
            // A short play can already be waiting on disk when its start is acknowledged.
            if (report->stopPending && report->watched && report->kept)
                sayReached(report);
            takeReply(report, *reply);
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

QCoro::Task<PlaybackReply> PlaybackReporter::tryProgress(ReportPtr report, PlaybackSession session,
    qint64 positionTicks, bool paused, double playbackRate, int volume, bool muted)
{
    // A retry can be older than another play, even when the first read failed.
    const bool newPause = std::exchange(report->play->pause.fresh, false);
    const auto play = report->play;
    if (paused && m_checkPlace && report->kept && !session.live && hasPlace(session, positionTicks)) {
        const QPointer<PlaybackReporter> guard(this);
        const auto place = co_await checkPlace(report, newPause);
        if (!guard || report->stopFinished || !contextCurrent(report) || report->play != play)
            co_return PlaybackReply {};
        if (!place.current || play->pause.taken) {
            co_await giveWay(report, place, play);
            co_return PlaybackReply {};
        }
        // An unpause or seek during the read already has its own report.
        if (report != m_report || m_progressPending)
            co_return PlaybackReply {};
    }
    auto reply = co_await m_api->reportPlaybackProgress(session, positionTicks, paused, playbackRate, volume, muted);
    report->play->delivered->toldTicks = positionTicks;
    co_return reply;
}

void PlaybackReporter::sendProgress()
{
    const ReportPtr report = m_report;
    if (!report || !report->active || !report->startReported || report->progressInFlight || !m_progressPending
        || !contextCurrent(report))
        return;

    if (report->closed) {
        // A tick may have queued behind the close. Only actual movement
        // reopens a server session, as a continuation of the same play.
        // A conversion goes on in a new stream, which has its own start.
        if ((m_pendingPaused && !report->play->pause.fresh)
            || (!report->session.playSessionId.isEmpty() && report->session.converted())) {
            m_progressPending = false;
            return;
        }
        report->closed = false;
        if (!report->session.playSessionId.isEmpty()) {
            report->session.startTimeTicks = m_pendingPositionTicks;
            report->session.report = m_pendingDetails;
            report->session.report.transition = QStringLiteral("restart");
            m_startPlaybackRate = m_pendingPlaybackRate;
            m_startVolume = m_pendingVolume;
            m_startMuted = m_pendingMuted;
            report->startReported = false;
            sendStart();
            return;
        }
    }
    report->progressInFlight = true;
    m_progressPending = false;
    const qint64 positionTicks = m_pendingPositionTicks;
    const bool paused = m_pendingPaused;
    const double playbackRate = m_pendingPlaybackRate;
    const int volume = m_pendingVolume;
    const bool muted = m_pendingMuted;
    PlaybackSession session = report->session;
    session.report = m_pendingDetails;
    // The stop repeats the length the player last knew.
    if (m_pendingDetails.runtimeTicks > 0)
        report->session.report.runtimeTicks = m_pendingDetails.runtimeTicks;
    Async::runScoped(
        this, tryProgress(report, session, positionTicks, paused, playbackRate, volume, muted),
        [this, report, positionTicks, paused](const PlaybackReply& reply) {
            report->progressInFlight = false;
            if (const auto told = normalizedResumeTicks(positionTicks, report->session.runtimeTicks);
                told && report->kept && !(paused && m_checkPlace))
                report->play->known = { std::nullopt, told, report->play->known.datePlayed };
            takeReply(report, reply);
            sendStopIfReady(report);
            if (report != m_report || !report->active)
                return;
            // An older report's answer says nothing about the place yet to go.
            if (!m_progressPending && std::exchange(report->placeKept, false))
                emit placeTaken(report->session.itemId);
            sendProgress();
        },
        [this, report, reason = session.report.reason](const std::exception_ptr& error) {
            report->progressInFlight = false;
            if (report == m_report && report->active) {
                if (m_progressPending) {
                    if (m_pendingDetails.reason == kTick)
                        m_pendingDetails.reason = reason;
                    sendProgress();
                } else {
                    m_progressPending = true;
                    m_progressRetryTimer.start();
                }
            }
            qWarning() << "player: playback progress report failed:" << exceptionMessage(error);
            emit reportFailed(QStringLiteral("playback progress"), exceptionMessage(error));
            sendStopIfReady(report);
        },
        "playback progress report");
}

} // namespace Spool
