#include "platform/PlatformSystemProbes.h"

#include <QByteArray>
#include <QFile>
#include <QList>

#include <algorithm>

namespace Spool {
namespace {
    // CPUs named by a kernel cpulist such as "0-3" or "0,2,4-5".
    int cpuListSize(const QByteArray& list)
    {
        int count = 0;
        for (const QByteArray& range : list.trimmed().split(',')) {
            const QList<QByteArray> bounds = range.split('-');
            bool firstOk = false;
            bool lastOk = false;
            const int first = bounds.first().toInt(&firstOk);
            const int last = bounds.size() > 1 ? bounds.last().toInt(&lastOk) : first;
            if (firstOk && (bounds.size() == 1 || lastOk) && last >= first)
                count += last - first + 1;
        }
        return count;
    }

    QByteArray readAll(const char *path)
    {
        QFile file(QString::fromLatin1(path));
        return file.open(QIODevice::ReadOnly | QIODevice::Text) ? file.readAll() : QByteArray();
    }
}

PlatformCpuProbe linuxCpuProbe(int logicalCpus, const QByteArray& presentCpus, const QByteArray& threadSiblings)
{
    // Cores the kernel has, not the ones awake right now. A webOS TV parks
    // cores when idle, so `hardware_concurrency()` -- which reports what is
    // online at that instant -- can read 2 on a 4-core set. The probe runs
    // once at startup, so believing it would size the decode pool for the
    // quietest moment of the boot.
    const int siblings = std::max(1, cpuListSize(threadSiblings));
    const int installed = std::max(logicalCpus, cpuListSize(presentCpus));
    return { std::max(1, (installed + siblings - 1) / siblings), installed,
        siblings > 1 ? QStringLiteral("cpu_present+thread_siblings") : QStringLiteral("cpu_present") };
}

PlatformCpuProbe platformCpuProbe(int logicalCpus)
{
    return linuxCpuProbe(logicalCpus, readAll("/sys/devices/system/cpu/present"),
        readAll("/sys/devices/system/cpu/cpu0/topology/thread_siblings_list"));
}

} // namespace Spool
