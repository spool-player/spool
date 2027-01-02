#include "PlaybackPositionTracker.h"

#include <QtGlobal>

#include <cmath>

namespace Spool {

void PlaybackPositionTracker::reset(double startSeconds)
{
    restart(startSeconds);
    m_confirmedSeconds = m_positionSeconds;
    m_played = m_positionSeconds <= 0.0;
    m_sought = false;
    m_parked = false;
}

void PlaybackPositionTracker::restart(double startSeconds, bool parked)
{
    m_positionSeconds = std::isfinite(startSeconds) ? qMax(0.0, startSeconds) : 0.0;
    m_durationSeconds = m_playedSeconds = 0.0;
    // The count goes on, so a late answer cannot pass for a newer seek's.
    m_startedSeeks = m_settledSeeks = m_issuedSeeks;
    // A paused seek can get its first sample only on the replacement stream.
    expectNewPosition(parked || (m_parked && !m_hasMpvPosition));
    m_positionClock.invalidate();
}

void PlaybackPositionTracker::clear()
{
    restart(0.0);
}

void PlaybackPositionTracker::accept()
{
    if (hasPlaybackPosition())
        m_confirmedSeconds = m_positionSeconds;
}

double PlaybackPositionTracker::position() const
{
    return m_positionSeconds;
}

bool PlaybackPositionTracker::canEstimatePosition() const
{
    return m_positionClock.isValid() && !seekInFlight();
}

double PlaybackPositionTracker::estimatedPosition(double playbackSpeed, bool advancing) const
{
    // A seek in flight is holding the position at its target; running the
    // clock forward from there would drift the seek bar away from the place
    // the next gesture is going to be measured from.
    if (!advancing || !canEstimatePosition() || !std::isfinite(playbackSpeed)) {
        return m_positionSeconds;
    }
    return clamp(m_positionSeconds + static_cast<double>(m_positionClock.elapsed()) * playbackSpeed / 1'000.0);
}

double PlaybackPositionTracker::duration() const
{
    return m_durationSeconds;
}

bool PlaybackPositionTracker::hasPlaybackPosition() const
{
    return m_hasMpvPosition && !seekInFlight();
}

void PlaybackPositionTracker::setDuration(double seconds)
{
    m_durationSeconds = std::isfinite(seconds) ? qMax(0.0, seconds) : 0.0;
    m_positionSeconds = clamp(m_positionSeconds);
}

double PlaybackPositionTracker::clamp(double seconds) const
{
    if (!std::isfinite(seconds))
        return m_positionSeconds;
    if (m_durationSeconds > 0.0)
        return qBound(0.0, seconds, m_durationSeconds);
    return qMax(0.0, seconds);
}

void PlaybackPositionTracker::beginSeek(double targetSeconds, bool parked)
{
    ++m_issuedSeeks;
    m_positionSeconds = clamp(targetSeconds);
    expectNewPosition(parked);
    m_positionClock.invalidate();
}

void PlaybackPositionTracker::beginBlindSeek(bool parked)
{
    ++m_issuedSeeks;
    expectNewPosition(parked);
    m_positionClock.invalidate();
}

void PlaybackPositionTracker::replaceSeek(double targetSeconds, bool parked)
{
    if (!seekInFlight()) {
        beginSeek(targetSeconds, parked);
        return;
    }
    m_positionSeconds = clamp(targetSeconds);
    expectNewPosition(parked);
    m_positionClock.invalidate();
}

void PlaybackPositionTracker::expectNewPosition(bool parked)
{
    m_parked = parked;
    m_hasMpvPosition = m_played = false;
    m_sought = true;
}

void PlaybackPositionTracker::settleSeek()
{
    m_settledSeeks = qMax(m_settledSeeks, m_startedSeeks);
}

void PlaybackPositionTracker::abandonSeeks()
{
    m_settledSeeks = m_issuedSeeks;
}

bool PlaybackPositionTracker::seekInFlight() const
{
    return m_settledSeeks < m_issuedSeeks;
}

bool PlaybackPositionTracker::update(double seconds)
{
    if (!std::isfinite(seconds) || seekInFlight())
        return false;

    const double clamped = clamp(seconds);
    m_played |= !m_sought || (m_hasMpvPosition && clamped > m_positionSeconds);
    if (m_hasMpvPosition)
        m_playedSeconds += qMax(0.0, clamped - m_positionSeconds);
    m_hasMpvPosition = true;
    m_positionClock.restart();
    const bool changed = std::abs(m_positionSeconds - clamped) >= 0.05;
    m_positionSeconds = clamped;
    // A restart can report the landing point even when no data follows.
    if (hasConfirmedPosition())
        m_confirmedSeconds = clamped;
    return changed;
}

} // namespace Spool
