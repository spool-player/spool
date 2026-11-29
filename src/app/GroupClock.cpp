#include "GroupClock.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Spool {

namespace {

    constexpr int kMaxMeasurements = 8;
    constexpr std::int64_t kTicksPerMillisecond = 10'000;

    std::int64_t clampInt64(long double value)
    {
        if (value >= 0x1p63L)
            return std::numeric_limits<std::int64_t>::max();
        if (value <= -0x1p63L)
            return std::numeric_limits<std::int64_t>::min();
        return static_cast<std::int64_t>(value);
    }

} // namespace

double GroupClockSample::offsetMs() const
{
    return ((static_cast<long double>(serverRequestReceivedMs) - localRequestSentMs)
               + (static_cast<long double>(serverResponseSentMs) - localResponseReceivedMs))
        / 2;
}

double GroupClockSample::roundTripDelayMs() const
{
    return (static_cast<long double>(localResponseReceivedMs) - localRequestSentMs)
        - (static_cast<long double>(serverResponseSentMs) - serverRequestReceivedMs);
}

double GroupClockSample::pingMs() const
{
    return std::max(0.0, roundTripDelayMs() / 2.0);
}

void GroupClock::reset()
{
    m_measurements.clear();
    m_best = {};
    m_ready = false;
}

void GroupClock::addMeasurement(const GroupClockSample& measurement)
{
    m_measurements.push_back(measurement);
    while (m_measurements.size() > kMaxMeasurements)
        m_measurements.erase(m_measurements.begin());
    selectBestMeasurement();
}

bool GroupClock::ready() const
{
    return m_ready;
}

double GroupClock::offsetMs() const
{
    return m_ready ? m_best.offsetMs() : 0.0;
}

double GroupClock::pingMs() const
{
    return m_ready ? m_best.pingMs() : 0.0;
}

std::int64_t GroupClock::localDelayUntil(std::int64_t serverTimeMs, std::int64_t localNowMs) const
{
    const long double delay = static_cast<long double>(serverTimeMs) - localNowMs - std::round(offsetMs());
    return clampInt64(std::max(0.0L, delay));
}

std::int64_t GroupClock::serverTimeAt(std::int64_t localNowMs) const
{
    return clampInt64(static_cast<long double>(localNowMs) + std::round(offsetMs()));
}

std::int64_t GroupClock::estimatePositionTicks(
    std::int64_t positionTicks, std::int64_t serverTimeMs, std::int64_t localNowMs) const
{
    const long double elapsedMs
        = std::max(0.0L, static_cast<long double>(localNowMs) - serverTimeMs + std::round(offsetMs()));
    return clampInt64(positionTicks + elapsedMs * kTicksPerMillisecond);
}

void GroupClock::selectBestMeasurement()
{
    if (m_measurements.empty()) {
        m_ready = false;
        return;
    }

    m_best = *std::min_element(m_measurements.cbegin(), m_measurements.cend(),
        [](const GroupClockSample& left, const GroupClockSample& right) {
            return left.roundTripDelayMs() < right.roundTripDelayMs();
        });
    m_ready = true;
}

} // namespace Spool
