#include "MemoryBudget.h"
#include "../platform/PlatformSystemProbes.h"

#include <algorithm>

namespace Spool {

MemoryBudget MemoryBudget::detect()
{
    const PlatformMemoryPolicy policy = platformMemoryPolicy();
    const PlatformStreamingMemoryState streamingMemory = platformStreamingMemoryState();
    MemoryBudget budget;
    budget.memTotalBytes = policy.totalBytes;
    const qint64 effectiveMem = budget.memTotalBytes > 0 ? budget.memTotalBytes : policy.fallbackBytes;
    budget.lowMemory = effectiveMem < policy.lowMemoryBytes;

    budget.qmlImageDiskCacheBytes
        = budget.lowMemory ? policy.baseQmlImageDiskCacheBytes / 2 : policy.baseQmlImageDiskCacheBytes;
    budget.artworkByteCacheBytes = static_cast<int>(
        std::clamp(effectiveMem / policy.artworkDivisor, policy.minimumArtworkBytes, policy.maximumArtworkBytes));

    const qint64 physical = streamingMemory.totalBytes > 0 ? streamingMemory.totalBytes : effectiveMem;
    budget.demuxerCache = computeStreamingCacheTarget({
        .totalMemoryBytes = physical,
        .availableMemoryBytes = streamingMemory.availableBytes,
        .availableMemoryKnown = streamingMemory.available,
        .constrainedDevice = physical < policy.lowMemoryBytes,
        .autoScaleEnabled = true,
        .configuredForwardBytes = 0,
    });
    return budget;
}

} // namespace Spool
