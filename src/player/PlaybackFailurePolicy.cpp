#include "PlaybackFailurePolicy.h"

#include <algorithm>
#include <cmath>
#include <mpv/client.h>

namespace Spool {

namespace {
    // Container and playlist durations can disagree with the last decoded
    // frame by a second or two; a real cut-off lands well before this.
    constexpr double kEndToleranceSeconds = 2.0;
    constexpr double kResumeProgressSeconds = 30.0;
    constexpr qint64 kStallTimeoutMs = 60'000;
    constexpr qint64 kMaxTickGapMs = 5'000;
    constexpr double kPositionAdvanceSeconds = 0.05;
} // namespace

bool PlaybackFailurePolicy::shouldReloadAudio(
    const QString& driver, const QByteArray& configuredDrivers, const QByteArray& device, bool muted)
{
    // The default ao list is empty. A failed query says nothing about the
    // viewer's choice, and an explicit list can itself include "null".
    return driver == QLatin1String("null") && !configuredDrivers.isNull() && configuredDrivers.isEmpty()
        && device == "auto" && !muted;
}

bool PlaybackFailurePolicy::StreamStall::update(
    qint64 nowMs, bool waiting, double positionSeconds, double demuxedUntilSeconds, qint64 receivedBytes)
{
    // Lowering the mark is not progress in itself.
    const bool arrived = demuxedUntilSeconds > m_demuxedUntil || receivedBytes > m_receivedBytes;
    // The end from before a seek stands until mpv tells the new one, up to a
    // quarter of a second. Only then may the end fall: one that comes and goes
    // later is a stream that keeps breaking off at the same place.
    if (m_endStands && demuxedUntilSeconds < m_demuxedUntil)
        m_demuxedUntil = 0.0;
    m_endStands = m_lastTickMs < 0 || (m_endStands && demuxedUntilSeconds == m_demuxedUntil);
    const bool plays = std::abs(positionSeconds - m_position) >= kPositionAdvanceSeconds;
    const bool asleep = nowMs - m_lastTickMs > kMaxTickGapMs;
    m_demuxedUntil = std::max(m_demuxedUntil, demuxedUntilSeconds);
    m_receivedBytes = std::max(m_receivedBytes, receivedBytes);
    m_position = positionSeconds;
    m_lastTickMs = nowMs;
    if (!waiting)
        m_sinceMs = -1;
    else if (m_sinceMs < 0 || arrived || plays || asleep)
        m_sinceMs = nowMs;
    return m_sinceMs >= 0 && nowMs - m_sinceMs >= kStallTimeoutMs;
}

PlaybackFailurePolicy::FileEnd PlaybackFailurePolicy::classifyFileEnd(
    bool failed, int mpvReason, double positionSeconds, double durationSeconds, bool played)
{
    if (failed)
        return FileEnd::Failed;
    if (mpvReason != MPV_END_FILE_REASON_EOF)
        return FileEnd::Stopped;
    // Without a duration there is nothing to measure against, as for a live
    // stream, so its end is taken at its word.
    if (durationSeconds <= 0.0 || (played && positionSeconds >= durationSeconds - kEndToleranceSeconds))
        return FileEnd::Completed;
    return FileEnd::Interrupted;
}

PlaybackFailurePolicy::FileEnd PlaybackFailurePolicy::classifyLiveFileEnd(bool failed, int mpvReason)
{
    if (failed)
        return FileEnd::Failed;
    return mpvReason == MPV_END_FILE_REASON_EOF ? FileEnd::Interrupted : FileEnd::Stopped;
}

bool PlaybackFailurePolicy::watchedOnStop(bool explicitStop, bool failed, bool loaded, bool hasPlaybackPosition,
    double positionSeconds, double durationSeconds, int thresholdPercent)
{
    if (!explicitStop || failed || !loaded || !hasPlaybackPosition || !std::isfinite(positionSeconds)
        || !std::isfinite(durationSeconds) || durationSeconds <= 0.0 || positionSeconds < 0.0) {
        return false;
    }
    const int percentage = std::clamp(thresholdPercent, 50, 100);
    return positionSeconds >= durationSeconds * (static_cast<double>(percentage) / 100.0);
}

bool PlaybackFailurePolicy::shouldResumeInterrupted(double startSeconds, double positionSeconds, double playedSeconds)
{
    // After a jump backwards only what has played shows that the stream works.
    return positionSeconds >= startSeconds + kResumeProgressSeconds || playedSeconds >= kResumeProgressSeconds;
}

bool PlaybackFailurePolicy::isRetryableCodecFailure(const QString& playMethod, bool failedBeforeLoad, int mpvError)
{
    if (!failedBeforeLoad
        || (playMethod != QStringLiteral("DirectPlay") && playMethod != QStringLiteral("DirectStream"))) {
        return false;
    }

    // MPV_ERROR_LOADING_FAILED is deliberately excluded: HTTP, authentication,
    // TLS, and many other transport failures collapse to that code. Only the
    // unambiguous demux/container capability errors may trigger renegotiation.
    return mpvError == MPV_ERROR_UNKNOWN_FORMAT || mpvError == MPV_ERROR_UNSUPPORTED;
}
bool PlaybackFailurePolicy::shouldStartCodecFallback(
    bool retryableCodecFailure, bool alreadyAttempted, bool syncPlayActive)
{
    return retryableCodecFailure && !alreadyAttempted && !syncPlayActive;
}

MovieItem PlaybackFailurePolicy::retryItem(const MovieItem& item, qint64 positionTicks)
{
    MovieItem retry = item;
    retry.resumeTicks = std::max<qint64>(0, positionTicks);
    return retry;
}

void PlaybackFailurePolicy::prepareFallbackSession(
    PlaybackSession& session, const std::vector<PlaybackQueueItem>& queue, const StreamChoice& streams)
{
    session.nowPlayingQueue = queue;
    session.restore(streams);
    session.codecFallback = true;
}

} // namespace Spool
