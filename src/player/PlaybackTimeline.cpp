#include "PlaybackTimeline.h"

#include <algorithm>

namespace Spool {

namespace {

    constexpr double kTicksPerSecond = 10000000.0;

} // namespace

void PlaybackTimeline::setSession(const PlaybackSession& session)
{
    m_originSeconds = static_cast<double>(session.timelineOriginTicks) / kTicksPerSecond;
    m_sourceDuration = static_cast<double>(session.runtimeTicks) / kTicksPerSecond;
}

void PlaybackTimeline::clear()
{
    m_originSeconds = 0.0;
    m_sourceDuration = 0.0;
}

double PlaybackTimeline::sourceSeconds(double streamSeconds) const
{
    return streamSeconds + m_originSeconds;
}

double PlaybackTimeline::streamSeconds(double sourceSeconds) const
{
    return std::max(0.0, sourceSeconds - m_originSeconds);
}

double PlaybackTimeline::sourceDuration(double streamDuration) const
{
    return m_originSeconds > 0.0 && m_sourceDuration > 0.0 ? m_sourceDuration : sourceSeconds(streamDuration);
}

bool PlaybackTimeline::containsPosition(double sourceSeconds) const
{
    return sourceSeconds >= m_originSeconds;
}

} // namespace Spool
