#include "StreamingCachePolicy.h"

#include <algorithm>

namespace Spool {

namespace {

    constexpr qint64 kMiB = 1024LL * 1024;
    constexpr qint64 kMinForwardBytes = 16 * kMiB;
    constexpr qint64 kMinBackBytes = 8 * kMiB;
    constexpr qint64 kMaxManualForwardBytes = 4096 * kMiB;
    constexpr qint64 kGrowthStep = 24 * kMiB;

} // namespace

qint64 streamingMemoryAllowance(const StreamingCacheInput& input)
{
    if (!input.autoScaleEnabled || !input.availableMemoryKnown)
        return 0;
    const qint64 total = input.totalMemoryBytes;
    const qint64 reserve = input.constrainedDevice ? std::clamp(total / 8, 256 * kMiB, 512 * kMiB)
                                                   : std::clamp(total / 8, 512 * kMiB, 2048 * kMiB);
    if (input.availableMemoryBytes <= reserve)
        return 0;
    // Available RAM already excludes live packets. Credit only measured usage,
    // never a pending target or an unused grant.
    const qint64 surplus = input.availableMemoryBytes - reserve + input.residentExtraBytes;
    if (input.constrainedDevice) {
        const qint64 cap = total < 1536 * kMiB ? 48 : total < 2560 * kMiB ? 144 : 432;
        return std::min(cap * kMiB, surplus * 3 / 5);
    }
    return std::min((total < 8192 * kMiB ? 720 : 1488) * kMiB, surplus / 3);
}

StreamingCacheTarget computeStreamingCacheTarget(const StreamingCacheInput& input)
{
    const qint64 defaultForward = input.constrainedDevice ? 32 * kMiB : 64 * kMiB;
    const qint64 baseForward
        = std::clamp(input.configuredForwardBytes > 0 ? input.configuredForwardBytes : defaultForward, kMinForwardBytes,
            kMaxManualForwardBytes);
    const qint64 baseBack = std::clamp(baseForward / 2, kMinBackBytes, 128 * kMiB);
    const qint64 steps = streamingMemoryAllowance(input) / kGrowthStep;
    const qint64 forward = std::min(1024 * kMiB, baseForward + steps * 16 * kMiB);
    if (forward <= baseForward)
        return { baseForward, baseBack };
    return { forward, baseBack + (forward - baseForward) / 2 };
}

StreamingCacheTarget cacheForJump(StreamingCacheTarget budget, double bitsPerSecond, int stepSeconds)
{
    if (!(bitsPerSecond > 0))
        return budget;
    // Allow a second of margin and a typical two-second GOP before the target.
    // Cheap streams keep the whole half-share. Otherwise keep as many
    // complete jumps as fit and lend the remainder to read-ahead.
    const double bytesPerSecond = std::min(bitsPerSecond, 1.0e12) / 8;
    const auto need = [&](int jumps) { return qint64(bytesPerSecond * (jumps * stepSeconds + 3)); };
    if (need(3) <= budget.backBytes)
        return budget;
    const qint64 wanted = need(2) <= budget.backBytes ? need(2) : need(1);
    // Round up to avoid reconfiguring mpv for small changes in measured rate.
    constexpr qint64 block = 16 * kMiB;
    const qint64 back = std::min(budget.backBytes, (wanted + block - 1) / block * block);
    return { budget.forwardBytes + budget.backBytes - back, back };
}

StreamingCacheTarget StreamingCacheScaler::update(const StreamingCacheTarget& candidate)
{
    if (!m_initialized) {
        m_initialized = true;
        m_current = candidate;
        m_previousCandidate = candidate;
        return m_current;
    }

    // Memory pressure shrinks immediately; growth requires two consecutive samples.
    const qint64 nextForward = candidate.forwardBytes <= m_current.forwardBytes
        ? candidate.forwardBytes
        : std::max(m_current.forwardBytes, std::min(candidate.forwardBytes, m_previousCandidate.forwardBytes));
    const qint64 nextBack = candidate.backBytes <= m_current.backBytes
        ? candidate.backBytes
        : std::max(m_current.backBytes, std::min(candidate.backBytes, m_previousCandidate.backBytes));

    m_previousCandidate = candidate;
    m_current = { nextForward, std::min(nextBack, nextForward / 2) };
    return m_current;
}

StreamingMemoryAllocation allocateStreamingMemory(StreamingCacheTarget baseline, StreamingCacheTarget desired,
    qint64 allowanceBytes, qint64 committedCacheExtraBytes, qint64 committedCurlExtraBytes, qint64 desiredCurlBytes)
{
    const qint64 allowance = std::max<qint64>(0, allowanceBytes);
    const qint64 cacheCommitted = std::max<qint64>(0, committedCacheExtraBytes);
    const qint64 curlCommitted = std::max<qint64>(0, committedCurlExtraBytes);
    const qint64 excess = std::max<qint64>(0, cacheCommitted + curlCommitted - allowance);
    // Shrink to what still fits. Falling to the floor over a few MiB would
    // throw away the history and fill it again a moment later.
    const qint64 cacheBudget = std::max<qint64>(0, allowance - curlCommitted);
    const qint64 forwardExtra = std::max<qint64>(0, desired.forwardBytes - baseline.forwardBytes);
    const qint64 backExtra = std::max<qint64>(0, desired.backBytes - baseline.backBytes);
    const qint64 desiredExtra = forwardExtra + backExtra;
    const qint64 extra = std::min(cacheBudget, desiredExtra);
    const qint64 back = desiredExtra > 0 ? extra * backExtra / desiredExtra : 0;
    const StreamingCacheTarget target { baseline.forwardBytes + extra - back, baseline.backBytes + back };
    const qint64 remaining = std::max<qint64>(0, allowance - std::max(extra, cacheCommitted));
    return { target, excess > 0 ? 0 : std::clamp(desiredCurlBytes, qint64(0), remaining), excess };
}

void StreamingCacheScaler::reset(const StreamingCacheTarget& initial)
{
    m_initialized = true;
    m_current = initial;
    m_previousCandidate = initial;
}

} // namespace Spool
