#include "UpNextPolicy.h"

#include <algorithm>
#include <cmath>

namespace Spool {

namespace {
    constexpr double kCountdownSeconds = 10;
}

UpNextPolicy::Countdown UpNextPolicy::update(const Playback& playback)
{
    if (m_nextEpisodeId != playback.nextEpisodeId) {
        m_nextEpisodeId = playback.nextEpisodeId;
        m_countdownStart.reset();
    }

    const double position = playback.positionSeconds;
    const double duration = playback.durationSeconds;
    const double speed = playback.speed;
    const double creditsStart = playback.creditsStartSeconds.value_or(0);
    const bool knownDuration = std::isfinite(duration) && duration > 0;
    const bool hasCredits
        = std::isfinite(creditsStart) && creditsStart > 0 && (!knownDuration || creditsStart < duration);
    if (!playback.enabled || m_nextEpisodeId.isEmpty() || m_choice || m_advanced || playback.seeking
        || !std::isfinite(position) || position < 0 || (!knownDuration && !hasCredits) || !std::isfinite(speed)
        || speed <= 0) {
        m_countdownStart.reset();
        return {};
    }

    const double endWindow = std::min(kCountdownSeconds * speed, duration / 10);
    const double endTrigger = duration - endWindow;
    const double trigger = !knownDuration ? creditsStart : hasCredits ? std::min(creditsStart, endTrigger) : endTrigger;
    if (position < trigger || (m_countdownStart && position < *m_countdownStart))
        m_countdownStart.reset();
    if (!playback.playing || position < trigger || (knownDuration && position >= duration))
        return {};

    if (!m_countdownStart) {
        m_countdownStart = position;
        m_creditsDeadline = hasCredits ? std::optional(position + kCountdownSeconds * speed) : std::nullopt;
    }

    // Follow duration corrections at natural end. Credits may end playback
    // sooner, but only when a valid cue started this countdown.
    double deadline = hasCredits ? m_creditsDeadline.value_or(duration) : duration;
    if (knownDuration)
        deadline = std::min(deadline, duration);
    const double secondsLeft = deadline - position;
    if (secondsLeft <= 0) {
        m_advanced = true;
        return { .advance = true };
    }
    return { .remainingSeconds = static_cast<int>(std::ceil(secondsLeft / speed)),
        .progress = std::clamp(1 - secondsLeft / (deadline - *m_countdownStart), 0.0, 1.0),
        .hasCredits = hasCredits };
}

void UpNextPolicy::choose(Choice choice)
{
    m_choice = choice;
    m_countdownStart.reset();
}

bool UpNextPolicy::allowsEpisodeAdvanceAtEnd() const
{
    return m_choice != Choice::Dismiss;
}

} // namespace Spool
