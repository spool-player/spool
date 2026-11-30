#include "MediaSegmentTracker.h"

#include <algorithm>
#include <cmath>

namespace Spool {

namespace {

    constexpr double kTicksPerSecond = 10'000'000.0;

    double segmentEnd(const MediaSegment& segment, double duration)
    {
        const double end = segment.endTicks / kTicksPerSecond;
        return duration > 0.0 ? std::min(end, duration) : end;
    }

} // namespace

void MediaSegmentTracker::setSegments(std::vector<MediaSegment> segments)
{
    m_segments = sanitizeMediaSegments(std::move(segments));
}

void MediaSegmentTracker::reset()
{
    m_segments.clear();
    m_dismissed.clear();
    m_rewinds.clear();
}

void MediaSegmentTracker::setAutoSkip(bool intro, bool credits)
{
    m_autoSkipIntro = intro;
    m_autoSkipCredits = credits;
}

void MediaSegmentTracker::noteSeek(double fromSeconds, double toSeconds)
{
    if (std::isfinite(fromSeconds) && std::isfinite(toSeconds) && toSeconds < fromSeconds)
        m_rewinds.emplace_back(toSeconds, fromSeconds);
}

const MediaSegment *MediaSegmentTracker::activeSegment(double position, double duration) const
{
    if (!std::isfinite(position))
        return nullptr;

    for (const MediaSegment& segment : m_segments) {
        const double start = segment.startTicks / kTicksPerSecond;
        if (position < start)
            break;
        const double end = segmentEnd(segment, duration);
        if (position >= end)
            continue;
        // Keep overlap priority even after dismissal. A lower priority
        // segment may still become active beyond the end of this one.
        if (std::ranges::any_of(m_dismissed, [&](const auto& dismissed) { return segment.sameRange(dismissed); })
            || std::ranges::any_of(
                m_rewinds, [=](const auto& rewind) { return rewind.first < end && rewind.second >= start; }))
            return nullptr;
        return &segment;
    }
    return nullptr;
}

std::optional<MediaSegmentTracker::Action> MediaSegmentTracker::action(
    double position, double duration, bool allowAutoSkip) const
{
    const auto *segment = activeSegment(position, duration);
    if (!segment)
        return std::nullopt;

    const auto kind = segment->kind();
    const bool autoSkip = allowAutoSkip
        && ((m_autoSkipIntro && kind == MediaSegment::Kind::Intro)
            || (m_autoSkipCredits && kind == MediaSegment::Kind::Outro));
    return Action { autoSkip ? Mode::AutoSkip : Mode::Prompt, segment->type, segmentEnd(*segment, duration) };
}

void MediaSegmentTracker::dismiss(double position, double duration)
{
    if (const auto *segment = activeSegment(position, duration))
        m_dismissed.push_back(*segment);
}

std::optional<double> MediaSegmentTracker::creditsStartSeconds() const
{
    for (const auto& segment : m_segments) {
        if (segment.startTicks > 0 && segment.kind() == MediaSegment::Kind::Outro)
            return segment.startTicks / kTicksPerSecond;
    }
    return std::nullopt;
}

} // namespace Spool
