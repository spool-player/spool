#include "platform/PlatformSystemProbes.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <cstdlib>

using namespace Spool;

namespace {
using SpoolTests::require;
}

SPOOL_TEST_MAIN("linux-cpu-topology")
{
    // A TV that has parked two of its four cores reports two online.
    const PlatformCpuProbe parked = linuxCpuProbe(2, "0-3\n", "0\n");
    require(parked.physicalCores == 4 && parked.installedCpus == 4,
        "parked cores still count towards the cores the set has");
    require(parked.source == QLatin1String("cpu_present"), "a core with one thread is reported as such");

    const PlatformCpuProbe threaded = linuxCpuProbe(8, "0-7\n", "0,4\n");
    require(threaded.physicalCores == 4 && threaded.installedCpus == 8, "two threads a core halve the physical count");
    require(threaded.source == QLatin1String("cpu_present+thread_siblings"), "a threaded core is reported as such");

    require(linuxCpuProbe(2, "0,2,4-5\n", "0\n").installedCpus == 4, "a list of CPUs and ranges is counted whole");
    require(linuxCpuProbe(6, "0-3\n", "0-1\n").physicalCores == 3,
        "the online count stands when it exceeds the present list");

    // Unreadable or malformed lists leave the count the caller already had.
    for (const QByteArray& present : { QByteArray(), QByteArray("3-1\n"), QByteArray("0-x\n"), QByteArray("cpus\n") }) {
        const PlatformCpuProbe probe = linuxCpuProbe(4, present, {});
        require(probe.physicalCores == 4 && probe.installedCpus == 4, "a list that cannot be read adds no cores");
    }
    return EXIT_SUCCESS;
}
