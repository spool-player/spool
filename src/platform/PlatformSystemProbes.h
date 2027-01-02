#pragma once

#include <QByteArray>
#include <QString>
#include <QtGlobal>

namespace Spool {

struct PlatformCpuProbe {
    int physicalCores = 0;
    // CPUs the kernel knows about, including any currently parked. Zero means
    // the platform cannot tell, in which case the online count stands.
    int installedCpus = 0;
    QString source;
};

struct PlatformMemoryPolicy {
    qint64 totalBytes = 0;
    qint64 fallbackBytes = 0;
    qint64 baseQmlImageDiskCacheBytes = 0;
    int artworkDivisor = 32;
    qint64 minimumArtworkBytes = 0;
    qint64 maximumArtworkBytes = 0;
    // Below this much memory, caches and the demuxer take half.
    qint64 lowMemoryBytes = 1536LL * 1024LL * 1024LL;
};

struct PlatformStreamingMemoryState {
    qint64 availableBytes = 0;
    bool available = false;
    // Physical memory where the same reading gives it. The policy's total can
    // be what was free, which a filling cache would shrink.
    qint64 totalBytes = 0;
    qint64 tvUsableBytes = -1;
    qint64 processSwapKiB = -1;
    qint64 memoryFullUs = -1;
};
PlatformStreamingMemoryState platformStreamingMemoryState();
PlatformCpuProbe platformCpuProbe(int logicalCpus);
// Linux and webOS: the probe, from the kernel's cpulists for the CPUs present
// and for the threads sharing the first core.
PlatformCpuProbe linuxCpuProbe(int logicalCpus, const QByteArray& presentCpus, const QByteArray& threadSiblings);
PlatformMemoryPolicy platformMemoryPolicy();
qint64 effectiveLinuxMemoryBytes(
    const QByteArray& meminfo, const QByteArray& cgroupV2Limit, const QByteArray& cgroupV1Limit);
QString platformProcessMemoryDiagnostics();

} // namespace Spool
