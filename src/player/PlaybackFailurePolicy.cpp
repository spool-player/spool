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

bool PlaybackFailurePolicy::StreamStall::update(qint64 nowMs, bool waiting, double positionSeconds, double reached)
{
    if (!waiting) {
        m_sinceMs = -1;
        return false;
    }
    // Data short of the position belongs to a seek back, and may still end
    // before what had been read ahead of it.
    const bool arrived = reached > m_reached || (reached < positionSeconds && reached != m_reached);
    const bool asleep = nowMs < m_lastTickMs || nowMs - m_lastTickMs > kMaxTickGapMs;
    m_lastTickMs = nowMs;
    if (m_sinceMs < 0 || asleep || arrived || std::abs(positionSeconds - m_position) >= kPositionAdvanceSeconds) {
        m_sinceMs = nowMs;
        m_position = positionSeconds;
        m_reached = reached;
        return false;
    }
    return nowMs - m_sinceMs >= kStallTimeoutMs;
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

bool PlaybackFailurePolicy::shouldResumeInterrupted(double startSeconds, double positionSeconds)
{
    return positionSeconds >= startSeconds + kResumeProgressSeconds;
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
