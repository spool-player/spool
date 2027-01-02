#include "StreamingCachePolicy.h"

#include <algorithm>

namespace Spool {

namespace {

    constexpr qint64 kMiB = 1024LL * 1024;
    constexpr qint64 kMinForwardBytes = 16 * kMiB;
    constexpr qint64 kMinBackBytes = 8 * kMiB;
    constexpr qint64 kMaxManualForwardBytes = 4096 * kMiB;
    constexpr qint64 kGrowthStep = 24 * kMiB;
    constexpr qint64 kCurlGrantStep = 4 * kMiB;

} // namespace

bool seekTimelineByKeyframe(bool cached, double keyframeInterval, double mediaBitsPerSecond, double bytesPerSecond)
{
    // An arbitrary click is, on average, half a group of pictures past
    // its keyframe. Keep frame accuracy if this costs half a second or less.
    return !cached && bytesPerSecond > 0 && mediaBitsPerSecond > 0 && keyframeInterval > 0
        && keyframeInterval * .5 * mediaBitsPerSecond / 8 > .5 * bytesPerSecond;
}

qint64 TvMemoryPolicy::decoderReserve(int width, int height)
{
    constexpr qint64 uhd = 3840 * 2160;
    const auto pixels = width > 0 && height > 0 ? std::min(uhd, qint64(width) * height) : uhd;
    return 200 * kMiB * pixels / uhd;
}

qint64 TvMemoryPolicy::update(qint64 nowMs, qint64 usableBytes, qint64 swapKiB, qint64 fullUs, qint64 previousAllowance,
    qint64 residentExtra, qint64 rangeBytes, qint64 decoderBytes, bool firstBatch)
{
    // Only the unused part needs backing. The decoder allocates outside our
    // process, so reserve its surfaces until playback starts.
    const qint64 room = usableBytes - decoderBytes + residentExtra;
    const qint64 covered = std::clamp(room + rangeBytes - 250 * kMiB, qint64(0), previousAllowance);
    // Range requests can cause several extra probes between one-second polls.
    // Charge at most one release per poll, even when the transport is busy.
    if (usableBytes < 270 * kMiB)
        m_recoveredMs = -1;
    // Below 200 MiB webOS can kill an app before the next poll.
    if (usableBytes < 210 * kMiB) {
        m_recovering = true;
        m_swapping = false;
        return 0;
    }
    const qint64 ms = nowMs - m_sampleMs;
    const qint64 available = std::max(covered, room - 270 * kMiB);
    if (m_sampleMs >= 0 && ms < 900) {
        // The first range request can arrive just after the opening sample.
        // Lift the nearby ceiling without advancing the pressure poll.
        return firstBatch && !m_recovering && usableBytes >= 270 * kMiB ? available : covered;
    }
    const bool low = usableBytes < 250 * kMiB;
    const bool swapping
        = low && m_sampleMs >= 0 && ms <= 2500 && m_swapKiB >= 0 && (swapKiB - m_swapKiB) * 1000 >= 4096 * ms;
    // PSI is system-wide. Only accelerate a cut after two intervals of
    // rapid paging of our own process under low usable memory.
    const bool stalled = m_fullUs >= 0 && fullUs - m_fullUs >= ms * 50;
    const bool sustained = swapping && m_swapping;
    m_sampleMs = nowMs;
    m_swapKiB = swapKiB;
    m_fullUs = fullUs;
    m_swapping = swapping;
    if (low) {
        m_recovering = true;
        const int steps = sustained ? (stalled ? 3 : 2) : 1;
        const qint64 deficit = 250 * kMiB - usableBytes;
        return std::clamp(previousAllowance - deficit - steps * kGrowthStep, qint64(0), covered);
    }
    if (usableBytes < 270 * kMiB)
        return covered;
    if (m_recovering) {
        if (m_recoveredMs < 0)
            m_recoveredMs = nowMs;
        if (nowMs - m_recoveredMs < 2000)
            return covered;
        m_recovering = false;
    }
    return available;
}

qint64 streamingMemoryAllowance(const StreamingCacheInput& input)
{
    if (!input.autoScaleEnabled || !input.availableMemoryKnown)
        return 0;
    if (input.distantFilm && input.tvAllowanceBytes >= 0)
        return input.tvAllowanceBytes;
    const qint64 total = input.totalMemoryBytes;
    const qint64 reserve = input.constrainedDevice ? std::clamp(total / 8, 256 * kMiB, 512 * kMiB)
                                                   : std::clamp(total / 8, 512 * kMiB, 2048 * kMiB);
    if (input.availableMemoryBytes <= reserve)
        return 0;
    // Available RAM already excludes live packets. Credit only measured usage,
    // never a pending target or an unused grant.
    const qint64 surplus = input.availableMemoryBytes - reserve + input.residentExtraBytes;
    if (input.constrainedDevice) {
        // Without a usable TV memory reading, a distant film on a 2 GiB
        // set can use up to 240 MiB above the packet and ring floors.
        const qint64 mid = input.distantFilm ? 240 : 144;
        const qint64 cap = total < 1536 * kMiB ? 48 : total < 2560 * kMiB ? mid : 432;
        const qint64 allowance = std::min(cap * kMiB, surplus * 3 / 5);
        return input.tvAllowanceBytes >= 0 ? std::min(allowance, input.tvAllowanceBytes) : allowance;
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
    qint64 allowanceBytes, qint64 committedCacheExtraBytes, qint64 committedCurlExtraBytes, qint64 grantedCurlBytes,
    qint64 desiredCurlBytes, qint64 requestedRangeBytes, qint64 previousRangeBytes,
    std::optional<SharedRangeUsage> shared)
{
    const qint64 allowance = std::max<qint64>(0, allowanceBytes);
    const qint64 cacheCommitted = std::max<qint64>(0, committedCacheExtraBytes);
    const qint64 curlCommitted
        = shared ? shared->rawExtraBytes + shared->socketBytes : std::max<qint64>(0, committedCurlExtraBytes);
    const qint64 excess = std::max<qint64>(0, cacheCommitted + curlCommitted - allowance);
    const auto wholeSteps = [](qint64 bytes) { return std::max<qint64>(0, bytes) / kCurlGrantStep * kCurlGrantStep; };
    // A grant pays for a whole set of ranges, so round its cost up. Only
    // automatic growth can be lent, and never more than the platform cap.
    const qint64 request = std::clamp(requestedRangeBytes, qint64(0), std::max<qint64>(0, desiredCurlBytes));
    const qint64 reserve = std::min(wholeSteps(request + kCurlGrantStep - 1), wholeSteps(allowance));
    // A single film limits outstanding ranges to unused packet space.
    // The fixed ring is already outside this extra allowance. A second
    // stream has its own queue and cannot share this film's packet limit.
    const qint64 separate = shared ? shared->socketBytes : std::max(curlCommitted, reserve);
    const qint64 cacheBudget = std::max<qint64>(0, allowance - separate);
    const qint64 forwardExtra = std::max<qint64>(0, desired.forwardBytes - baseline.forwardBytes);
    const qint64 backExtra = std::max<qint64>(0, desired.backBytes - baseline.backBytes);
    const qint64 desiredExtra = forwardExtra + backExtra;
    const qint64 extra = std::min(cacheBudget, desiredExtra);
    // While the network needs room, give up automatic history before
    // read-ahead. Keep the user's forward floor and its base history.
    const qint64 back = reserve > 0 ? std::max<qint64>(0, extra - forwardExtra)
                                    : (desiredExtra > 0 ? extra * backExtra / desiredExtra : 0);
    const StreamingCacheTarget target { baseline.forwardBytes + extra - back, baseline.backBytes + back };
    const qint64 remaining = std::max<qint64>(0, allowance - std::max(extra, cacheCommitted));
    // A full cache and the grant use the whole allowance, so any dip in free
    // memory is an excess. The allowance is itself only a part of what is free
    // beyond the reserve: half as much again, while the cache shrinks, is no
    // danger.
    qint64 grant = std::max<qint64>(0, grantedCurlBytes);
    // Trim an existing loan against live packets. The cache target includes
    // space the film has yet to fill, even while another stream reads the index.
    if (grant > allowance) {
        grant = wholeSteps(allowance - cacheCommitted);
        // The main stream can replace played packets as ranges arrive.
        // Keep its reserve through a skip while the shared pool still fits.
        if (shared && !excess)
            grant = std::max(grant, reserve);
    } else if (excess > std::max(kCurlGrantStep, allowance / 2))
        grant = std::min(grant, wholeSteps(remaining));
    else if (excess == 0) {
        // Draining requests are still charged to the cache. Their space
        // is not spare memory to grant back to the transport.
        const qint64 spare = std::min(remaining, allowance - desiredExtra);
        grant = std::max(grant, wholeSteps(spare - kCurlGrantStep));
        grant = std::max(grant, shared ? reserve : std::min(reserve, wholeSteps(remaining)));
    }
    // Return borrowed space when the request falls. Keep charging live
    // ranges above until mpv reports that they have drained.
    if (requestedRangeBytes < previousRangeBytes)
        grant = std::min(grant, std::max(reserve, wholeSteps(allowance - desiredExtra)));
    return { target, std::min(grant, wholeSteps(desiredCurlBytes)), excess };
}

void StreamingCacheScaler::reset(const StreamingCacheTarget& initial)
{
    m_initialized = true;
    m_current = initial;
    m_previousCandidate = initial;
}

} // namespace Spool
