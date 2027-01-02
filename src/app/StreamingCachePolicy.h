#pragma once

#include <QtGlobal>

#include <optional>

namespace Spool {

struct StreamingCacheTarget {
    qint64 forwardBytes = 32LL * 1024 * 1024;
    qint64 backBytes = 16LL * 1024 * 1024;

    bool operator==(const StreamingCacheTarget& other) const = default;
};

inline constexpr int kSeekStepSeconds = 10;
bool seekTimelineByKeyframe(bool cached, double keyframeInterval, double mediaBitsPerSecond, double bytesPerSecond);
StreamingCacheTarget cacheForJump(StreamingCacheTarget budget, double bitsPerSecond, int stepSeconds);

struct StreamingCacheInput {
    qint64 totalMemoryBytes = 0;
    qint64 availableMemoryBytes = 0;
    bool availableMemoryKnown = false;
    bool constrainedDevice = false;
    bool autoScaleEnabled = true;
    // Configured user floor for forward cache (0 uses platform default floor).
    qint64 configuredForwardBytes = 0;
    qint64 residentExtraBytes = 0;
    bool distantFilm = false;
    qint64 tvAllowanceBytes = -1;
};

class TvMemoryPolicy final {
public:
    static qint64 decoderReserve(int width, int height);
    qint64 update(qint64 nowMs, qint64 usableBytes, qint64 swapKiB, qint64 fullUs, qint64 previousAllowance,
        qint64 residentExtra, qint64 rangeBytes = 0, qint64 decoderBytes = 0, bool firstBatch = false);

private:
    qint64 m_sampleMs = -1;
    qint64 m_swapKiB = -1;
    qint64 m_fullUs = -1;
    qint64 m_recoveredMs = -1;
    bool m_swapping = false;
    bool m_recovering = false;
};

// One pressure budget for both packet queues and the transport.
qint64 streamingMemoryAllowance(const StreamingCacheInput& input);
StreamingCacheTarget computeStreamingCacheTarget(const StreamingCacheInput& input);

struct StreamingMemoryAllocation {
    StreamingCacheTarget cache;
    qint64 curlGrantBytes = 0;
    qint64 committedExcessBytes = 0;
};

// When the main stream borrows unused forward cache, the grant is a
// limit on the same bytes. Only sockets need their own space.
struct SharedRangeUsage {
    qint64 rawExtraBytes;
    qint64 socketBytes;
};

// Existing commitments remain charged while a smaller limit drains. The user
// floor is separate from this shared allowance for automatic cache/curl growth.
// Every new grant makes curl plan its requests anew, so it moves in whole steps
// and seldom: the cache gives way first. Only a real shortage takes it back, at
// once, and it grows only with a step to spare. A measured range request
// can borrow automatic packet growth and returns it as the path fills.
StreamingMemoryAllocation allocateStreamingMemory(StreamingCacheTarget baseline, StreamingCacheTarget desired,
    qint64 allowanceBytes, qint64 committedCacheExtraBytes, qint64 committedCurlExtraBytes, qint64 grantedCurlBytes,
    qint64 desiredCurlBytes, qint64 requestedRangeBytes = 0, qint64 previousRangeBytes = 0,
    std::optional<SharedRangeUsage> shared = {});

// Applies pressure-safe hysteresis to live cache budget updates:
// memory pressure shrinks immediately; growth requires two consecutive samples.
class StreamingCacheScaler final {
public:
    StreamingCacheTarget update(const StreamingCacheTarget& candidate);
    void reset(const StreamingCacheTarget& initial);
    StreamingCacheTarget current() const
    {
        return m_current;
    }

private:
    bool m_initialized = false;
    StreamingCacheTarget m_current {};
    StreamingCacheTarget m_previousCandidate {};
};

} // namespace Spool
