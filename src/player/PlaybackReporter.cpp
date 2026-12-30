#include "PlaybackReporter.h"

#include "../common/AsyncTask.h"

#include <QCoroFuture>
#include <QDateTime>

#include <algorithm>

namespace Spool {

namespace {

    constexpr int kReportRetryDelayMs = 5000;
    constexpr int kMaxStopReportAttempts = 3;
    // A later answer would interrupt what the viewer is watching by then.
    constexpr int kLookElsewhereMs = 5000;
    constexpr qint64 kWorthAskingTicks = 60 * qint64(10'000'000);
    // Every other five-second report, allowing for timer jitter.
    constexpr qint64 kStreamReachedMs = 9'000;
    constexpr qint64 kDownloadReachedMs = 30'000;
    const QString kTick = QStringLiteral("tick");
    // What is played and can be marked as watched, as in ItemTypes.js. Of sound see hasPlace.
    const QStringList kWatchable { QStringLiteral("Movie"), QStringLiteral("Episode"), QStringLiteral("Video"),
        QStringLiteral("MusicVideo") };
    // What is worth a question. Music keeps its place without one.
    const QStringList kAskedAbout { QStringLiteral("Movie"), QStringLiteral("Episode"), QStringLiteral("Video"),
        QStringLiteral("AudioBook") };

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
    m_lookTimer.setSingleShot(true);
    m_lookTimer.setInterval(kLookElsewhereMs);

    connect(&m_startRetryTimer, &QTimer::timeout, this, &PlaybackReporter::sendStart);
    connect(&m_progressRetryTimer, &QTimer::timeout, this, &PlaybackReporter::sendProgress);
    connect(&m_lookTimer, &QTimer::timeout, this, &PlaybackReporter::findNothing);
}

void PlaybackReporter::hold(const PlaybackSession& session)
{
    m_report = std::make_shared<Report>();
    m_report->session = session;
    m_report->context = m_api ? m_api->reportingContext(session.itemId) : nullptr;
    m_report->active = !m_api || m_report->context;
    m_report->kept = m_report->context && m_report->context->reportsPlayback();
    m_report->known = { .played = session.played,
        .resumeTicks = normalizedResumeTicks(session.startTimeTicks, session.runtimeTicks) };
    m_report->movedToTicks = session.startTimeTicks;
    m_report->id = ++m_nextReportId;
    if (m_held && (m_jumps || m_held->session.itemId != session.itemId))
        m_held.reset();
    if (const auto paused = m_held || m_jumps ? m_held : m_replaced) {
        // The pause goes on in a new stream, still to be compared from there.
        m_report->pausedAtMs = paused->pausedAtMs;
        m_report->takenAtMs = paused->takenAtMs;
        m_report->movedToTicks = paused->movedToTicks;
        m_report->movedAtMs = paused->movedAtMs ? paused->movedAtMs : paused->session.report.deviceAtMs;
        m_report->toldTicks = paused->toldTicks;
        setKnown(m_report, { paused->known.played, paused->known.resumeTicks, paused->session.datePlayed });
    }
}

void PlaybackReporter::start(const PlaybackSession& session, double playbackRate, int volume, bool muted)
{
    if (!session.live || !m_report)
        hold(session);
    else
        m_report->session = session;
    m_replaced.reset();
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
        if (stop->takenAtMs == stop->pausedAtMs)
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
    if (m_held) {
        if (reason != QStringLiteral("seek") && (paused || m_looking))
            return;
        const auto held = std::exchange(m_held, {});
        if (held->elsewhere) {
            setKnown(m_report, *held->elsewhere);
            emit wentOn(held->session.itemId, *held->elsewhere);
        }
    }

    if (m_report->gaveWay && paused && reason != QStringLiteral("seek") && !m_report->newPause)
        return;
    // Without a session nobody waits for a heartbeat.
    const auto& session = m_report->session;
    if (paused && reason == kTick && m_report->pausedAtMs && !session.live && session.playSessionId.isEmpty()
        && isSamePosition(positionTicks, m_report->movedToTicks))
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
    m_report->newPause = paused && (!m_report->pausedAtMs || reason == QStringLiteral("seek") || m_report->newPause);
    if (!paused || m_report->newPause) {
        m_jumps = false;
        m_report->checked.invalidate();
        m_report->elsewhere.reset();
        m_report->takenAtMs = -1;
        m_report->newJump = paused && (m_report->newJump || reason == QStringLiteral("seek"));
        // A stream that opened during a hold has yet to be announced.
        if (m_report->begun && !m_report->startReported && !m_report->startInFlight && !m_startRetryTimer.isActive()) {
            m_report->session.startTimeTicks = positionTicks;
            sendStart();
        }
    }
    if (!paused)
        m_report->pausedAtMs = 0;
    else if (!m_report->pausedAtMs || reason == QStringLiteral("seek"))
        m_report->pausedAtMs = m_pendingDetails.deviceAtMs;
    m_progressPending = true;
    const bool periodic = reason == kTick || reason == QStringLiteral("track") || reason == QStringLiteral("volume");
    noteReached(m_report, positionTicks, periodic);
    sendProgress();
}

quint64 PlaybackReporter::stop(
    qint64 positionTicks, bool failed, double playbackRate, bool watched, const QString& transition)
{
    if (transition != QStringLiteral("restart"))
        m_held.reset();
    // Until its stop is settled m_stopTails has it, and then nobody.
    const ReportPtr report = std::exchange(m_report, {});
    if (transition != QStringLiteral("restart"))
        m_replaced.reset();
    else if (report && report->pausedAtMs)
        m_replaced = report;
    if (!report || !report->active)
        return 0;

    report->active = false;
    report->stopPending = true;
    report->stopPositionTicks = positionTicks;
    // A film that never showed must not move its remembered place.
    report->stopFailed = failed || (!report->begun && !report->session.live);
    report->stopPlaybackRate = playbackRate;
    report->watched = watched;
    auto& details = report->session.report;
    details.deviceAtMs = report->pausedAtMs ? report->pausedAtMs : QDateTime::currentMSecsSinceEpoch();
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
    if (!m_report || !m_report->active || m_report->gaveWay
        || (m_report->known.resumeTicks && isSamePosition(*m_report->known.resumeTicks, m_report->movedToTicks)))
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
        if (read && !read->future().isFinished() && !report->lastStop && report->recentlyChecked()) {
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
            if (report->pausedAtMs && report->takenAtMs == report->pausedAtMs)
                report->gaveWay = true;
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
    const auto pausedAtMs = report->pausedAtMs;
    const auto looks = m_looks;
    const auto play = pastPlay(*report);
    if (m_quitting && report->recentlyChecked())
        co_return PlaybackPlace { play.known, true };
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
        if (report->toldTicks && place->held.resumeTicks && !place->held.played.value_or(false)
            && isSamePosition(*place->held.resumeTicks, *report->toldTicks)) {
            place->current = true;
            if (*place->held.resumeTicks)
                setKnown(report, place->held);
        }
        if (place->current && pausedAtMs == report->pausedAtMs && looks == m_looks)
            report->checked.start();
        else
            report->checked.invalidate();
        if (!place->current && pausedAtMs == report->pausedAtMs) {
            report->elsewhere = place->held;
            report->foundElsewhere.start();
        }
    } catch (const std::exception&) {
        report->stopReading.reset();
        if (!report->lastStop)
            throw;
    }
    report->stopReading.reset();
    if (!report->lastStop)
        co_return *place;

    const bool taken = place && (!place->current || report->takenAtMs == report->pausedAtMs);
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

void PlaybackReporter::setKnown(const ReportPtr& report, const PastPlay::Known& held)
{
    report->known = { .played = held.played, .resumeTicks = held.resumeTicks };
    report->session.datePlayed = held.datePlayed;
}

QCoro::Task<void> PlaybackReporter::giveWay(ReportPtr report, PlaybackPlace place, qint64 pausedAtMs)
{
    report->takenAtMs = pausedAtMs;
    // A jump from before is not the newest place either.
    if (report == m_report)
        m_jumps = false;
    // A silent session can time out and save its last heartbeat. End it
    // without credit. A timeline may save the offset even on failure.
    const QPointer<PlaybackReporter> guard(this);
    if (!report->session.playSessionId.isEmpty() && place.held.resumeTicks) {
        auto session = report->session;
        session.report.transition.clear();
        if (report == m_report)
            emit sessionClosed();
        co_await m_api->reportPlaybackStopped(session, *place.held.resumeTicks, true, report->stopPlaybackRate);
    }
    // Only a successful close makes the other place our starting point.
    setKnown(report, place.held);
    // An unpause or seek since the check is the newest play. Its stop counts.
    report->gaveWay = report->active || report->pausedAtMs == pausedAtMs;
    if (guard && report == m_report && report->pausedAtMs && !report->newPause)
        emit placeTaken(report->session.itemId);
}

QCoro::Task<std::optional<PlaybackReply>> PlaybackReporter::tryStop(ReportPtr report, int attempt)
{
    if (report->gaveWay && !report->newPause)
        co_return std::nullopt;
    if ((attempt > 1 || report->pausedAtMs) && m_checkPlace && report->kept && !report->session.live
        && hasPlace(report->session, report->stopPositionTicks)) {
        const QPointer<PlaybackReporter> guard(this);
        // If even the start failed, no progress went out. Compare against
        // the original place before overwriting a play that arrived since.
        const bool newPause = std::exchange(report->newPause, false);
        const auto place = co_await checkPlace(report, report->startDelivered() && newPause);
        if (report->stopFinished)
            co_return std::nullopt;
        if (!guard || !contextCurrent(report))
            throw std::runtime_error("source_changed");
        if (!place.current || report->takenAtMs == report->pausedAtMs) {
            co_await giveWay(report, place, report->pausedAtMs);
            co_return std::nullopt;
        }
        // As during its backoff, a retry ends when something newer waits.
        if (attempt > 1 && !report->waiting.isEmpty()) {
            finishStop(report);
            co_return std::nullopt;
        }
    }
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
                if (report->takenAtMs == report->pausedAtMs) {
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
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // An explicit position must match the pause, seek or stop sent to the source.
    const bool exact = report->kept && !tick;
    if (exact ? positionTicks != report->movedToTicks : !isSamePosition(positionTicks, report->movedToTicks)) {
        report->movedToTicks = positionTicks;
        // A seek can land just as playback pauses. Its position may only
        // count once the viewer leaves, long after they stopped watching. Nor
        // is a Play that was taken back newer than what was watched meanwhile.
        report->movedAtMs = report->pausedAtMs ? report->pausedAtMs : now;
    }
    // The first tick can arrive just short of the minimum resume position.
    // It must not cost the next tick its turn.
    if (tick && report->kept && !normalizedResumeTicks(positionTicks, report->session.runtimeTicks))
        return;
    const auto interval = report->kept ? kStreamReachedMs : kDownloadReachedMs;
    if (!report->movedAtMs || (tick && now - report->reachedAtMs < interval))
        return;
    report->reachedAtMs = now;
    sayReached(report);
}

void PlaybackReporter::sayReached(const ReportPtr& report)
{
    const auto& session = report->session;
    // A choice made since is the newest place, whether or not it is told yet.
    if (report->gaveWay && !report->newPause)
        return;
    const bool place = hasPlace(session, std::max(report->movedToTicks, report->stopPositionTicks));
    // Songs have only a completion, dated at the end, never a place.
    if (session.itemType == u"Audio" && !place && report->stopPending && report->watched && !report->stopFailed
        && !session.live) {
        emit reached({ session.itemId, session.report.deviceAtMs, 0, session.runtimeTicks, true, {},
                         report->startDelivered(), true },
            report->kept ? report->id : 0, session.report.deviceAtMs);
        return;
    }
    if (session.live || !place || (!report->movedAtMs && !report->watched))
        return;
    emit reached(pastPlay(*report), report->kept ? report->id : 0, report->active ? 0 : session.report.deviceAtMs);
}

PastPlay PlaybackReporter::pastPlay(const Report& report) const
{
    const auto& session = report.session;
    return { session.itemId, report.movedAtMs ? report.movedAtMs : session.report.deviceAtMs, report.movedToTicks,
        lengthOf(session), report.watched,
        { report.known.played, report.known.resumeTicks, session.datePlayed, report.stopTold,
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
        emit stopLost(
            session.itemId, report->id, report->known, ended, report->startDelivered() ? 0 : session.report.deviceAtMs);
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

std::optional<qint64> PlaybackReporter::placeToAskAbout(qint64 hereTicks, const PastPlay::Known& held)
{
    if (const qint64 ticks = held.resumeTicks.value_or(0); ticks > 0)
        return qAbs(ticks - hereTicks) >= kWorthAskingTicks ? std::optional(ticks) : std::nullopt;
    return held.played.value_or(false) ? std::optional<qint64>(0) : std::nullopt;
}

std::optional<qint64> PlaybackReporter::lookElsewhere(qint64 hereTicks)
{
    const auto paused = m_replaced ? m_replaced : m_report;
    if (m_held || !paused || (!paused->active && paused != m_replaced) || !paused->pausedAtMs || paused->newJump
        || paused->session.live || !m_lookElsewhere || !kAskedAbout.contains(paused->session.itemType))
        return std::nullopt;
    // The pause may still wait for its turn. By now it is not the newest play.
    ++m_looks;
    paused->newPause = m_progressPending = false;
    paused->checked.invalidate();
    m_progressRetryTimer.stop();
    m_jumps = false;
    if (paused->elsewhere && paused->foundElsewhere.elapsed() <= kRecentMs) {
        const auto ticks = placeToAskAbout(hereTicks, *paused->elsewhere);
        m_held = paused;
        m_looking = false;
        return ticks;
    }
    m_held = paused;
    m_looking = true;
    m_lookTimer.start();
    const auto waiting = [this, looks = m_looks] { return m_held && m_looking && looks == m_looks; };
    // An answer that is there at once must not come before Play itself.
    const auto look = [this, paused, waiting, hereTicks] {
        if (!waiting())
            return;
        Async::runScoped(
            this, m_lookElsewhere(pastPlay(*paused)),
            [this, paused, waiting, hereTicks](const PlaybackPlace& place) {
                if (!waiting())
                    return;
                // After giving way the last known place is already the other one.
                const bool taken = !place.current || paused->takenAtMs == paused->pausedAtMs;
                paused->elsewhere = taken ? std::optional(place.held) : std::nullopt;
                paused->foundElsewhere.start();
                const auto ticks = taken ? placeToAskAbout(hereTicks, place.held) : std::nullopt;
                if (!ticks)
                    return findNothing();
                m_looking = false;
                const QPointer<PlaybackReporter> guard(this);
                emit watchedElsewhere(*ticks);
                // As a paused heartbeat would, let go of the session. One that has
                // not begun is only marked, and closed if the viewer leaves.
                const auto open = guard && m_held == paused && !m_jumps ? m_report : nullptr;
                if (!open || !open->kept)
                    return;
                open->takenAtMs = open->pausedAtMs;
                if (open->gaveWay || !open->startReported || open->progressInFlight)
                    return;
                open->progressInFlight = true;
                const auto done = [this, open] {
                    open->progressInFlight = false;
                    sendStopIfReady(open);
                    sendProgress();
                };
                Async::runScoped(
                    this, giveWay(open, place, open->pausedAtMs), done, [done](const std::exception_ptr&) { done(); },
                    "giving way to another device");
            },
            [this, waiting](const std::exception_ptr&) {
                if (waiting())
                    findNothing();
            },
            "place on another device");
    };
    QMetaObject::invokeMethod(this, look, Qt::QueuedConnection);
    return std::nullopt;
}

void PlaybackReporter::findNothing()
{
    if (!looking())
        return;
    m_looking = false;
    emit nothingElsewhere();
}

void PlaybackReporter::jumps()
{
    m_looking = false;
    m_jumps = true;
}

void PlaybackReporter::takeBack()
{
    m_held.reset();
}

void PlaybackReporter::sendStart()
{
    const ReportPtr report = m_report;
    // What gave way is announced again only once the viewer goes on.
    if (m_held || !report || report->takenAtMs == report->pausedAtMs || !report->active || report->startInFlight
        || report->startReported || !contextCurrent(report))
        return;

    report->startInFlight = true;
    Async::runScoped(
        this, m_api->reportPlaybackStart(report->session, m_startPlaybackRate, m_startVolume, m_startMuted),
        [this, report](const PlaybackReply& reply) {
            report->startInFlight = false;
            report->startReported = true;
            // A short play can already be waiting on disk when its start is acknowledged.
            if (report->stopPending && report->watched && report->kept)
                sayReached(report);
            takeReply(report, reply);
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
    const bool newPause = std::exchange(report->newPause, false);
    const qint64 pausedAtMs = report->pausedAtMs;
    const quint64 looks = m_looks;
    if (paused && m_checkPlace && report->kept && !session.live && hasPlace(session, positionTicks)) {
        const QPointer<PlaybackReporter> guard(this);
        const auto place = co_await checkPlace(report, newPause);
        // Play has been pressed since, and has a look of its own.
        if (!guard || report->stopFinished || !contextCurrent(report) || looks != m_looks)
            co_return PlaybackReply {};
        if (!place.current || report->takenAtMs == pausedAtMs) {
            co_await giveWay(report, place, pausedAtMs);
            co_return PlaybackReply {};
        }
        if (newPause)
            setKnown(report, place.held);
        // An unpause or seek during the read already has its own report.
        if (report != m_report || m_progressPending)
            co_return PlaybackReply {};
    }
    auto reply = co_await m_api->reportPlaybackProgress(session, positionTicks, paused, playbackRate, volume, muted);
    report->toldTicks = positionTicks;
    co_return reply;
}

void PlaybackReporter::sendProgress()
{
    const ReportPtr report = m_report;
    if (!report || !report->active || !report->startReported || report->progressInFlight || !m_progressPending || m_held
        || !contextCurrent(report))
        return;

    if (report->gaveWay) {
        // A tick may have queued behind the close. Only actual movement
        // reopens a server session, as a continuation of the same play.
        // A conversion goes on in a new stream, which has its own start.
        if ((m_pendingPaused && !report->newPause)
            || (!report->session.playSessionId.isEmpty() && report->session.converted())) {
            m_progressPending = false;
            return;
        }
        report->gaveWay = false;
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
            report->newJump &= m_progressPending && report->newPause;
            if (const auto told = normalizedResumeTicks(positionTicks, report->session.runtimeTicks);
                told && report->kept && !(paused && m_checkPlace))
                report->known = { .resumeTicks = told };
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
            report->newJump &= m_progressPending && report->newPause;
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
