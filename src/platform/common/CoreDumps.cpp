#include "platform/CoreDumps.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include <algorithm>

#ifdef Q_OS_UNIX
#include <sys/resource.h>
#endif

namespace Spool::CoreDumps {

namespace {

    // An ELF core file whose mapped-file notes name this executable. The
    // notes follow the program headers, well inside the first MiB.
    bool isDumpOf(const QString& path, const QByteArray& executableName)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return false;
        const QByteArray head = file.read(1024 * 1024);
        if (head.size() < 18 || !head.startsWith("\177ELF"))
            return false;
        const auto first = static_cast<uchar>(head.at(16));
        const auto second = static_cast<uchar>(head.at(17));
        const bool littleEndian = head.at(5) == 1;
        const int type = littleEndian ? first | second << 8 : second | first << 8;
        constexpr int CoreFile = 4; // ET_CORE
        return type == CoreFile && head.contains(executableName);
    }

} // namespace

bool landInWorkingDirectory()
{
#if defined(SPOOL_WEBOS)
    return true;
#elif defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    QFile pattern(QStringLiteral("/proc/sys/kernel/core_pattern"));
    return pattern.open(QIODevice::ReadOnly) && landInWorkingDirectory(pattern.readAll());
#else
    return false;
#endif
}

bool landInWorkingDirectory(QByteArrayView corePattern)
{
    const QByteArrayView value = corePattern.trimmed();
    return !value.isEmpty() && !value.startsWith('|') && !value.startsWith('/');
}

void limit()
{
#ifdef Q_OS_UNIX
    rlimit core {};
    if (getrlimit(RLIMIT_CORE, &core) != 0)
        return;
    rlim_t wanted = qEnvironmentVariableIntValue("SPOOL_CORE_DUMPS") == 1 ? rlim_t(RetainedLimitBytes) : 0;
    if (core.rlim_max != RLIM_INFINITY)
        wanted = std::min(wanted, core.rlim_max);
    core.rlim_cur = wanted;
    setrlimit(RLIMIT_CORE, &core);
#endif
}

QStringList removeStale(const QStringList& directories, const QString& executable, qint64 limitBytes)
{
    const QFileInfo program(executable);
    if (program.fileName().isEmpty())
        return {};
    // NUL-terminated as in the notes; the parent keeps it specific ("/bin/spool")
    // without tying it to one install prefix or store path.
    QByteArray executableName
        = QFile::encodeName(QLatin1Char('/') + program.dir().dirName() + QLatin1Char('/') + program.fileName());
    executableName.append('\0');

    static const QRegularExpression dumpName(QStringLiteral("^core(\\.[0-9]+)?$"));
    QStringList searched;
    QFileInfoList dumps;
    for (const QString& directory : directories) {
        const QString canonical = QDir(directory).canonicalPath();
        if (canonical.isEmpty() || searched.contains(canonical))
            continue;
        searched.append(canonical);
        const QFileInfoList entries = QDir(canonical).entryInfoList(
            { QStringLiteral("core"), QStringLiteral("core.*") }, QDir::Files | QDir::Hidden | QDir::NoSymLinks);
        for (const QFileInfo& entry : entries) {
            if (dumpName.match(entry.fileName()).hasMatch() && isDumpOf(entry.absoluteFilePath(), executableName))
                dumps.append(entry);
        }
    }
    std::sort(dumps.begin(), dumps.end(),
        [](const QFileInfo& left, const QFileInfo& right) { return left.lastModified() > right.lastModified(); });
    QStringList removed;
    for (qsizetype index = 0; index < dumps.size(); ++index) {
        const QFileInfo& dump = dumps.at(index);
        if (index == 0 && dump.size() <= limitBytes)
            continue;
        if (QFile::remove(dump.absoluteFilePath()))
            removed.append(dump.absoluteFilePath());
    }
    return removed;
}

} // namespace Spool::CoreDumps
