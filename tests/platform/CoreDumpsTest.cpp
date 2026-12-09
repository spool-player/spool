#include "platform/CoreDumps.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#ifdef Q_OS_UNIX
#include <sys/resource.h>
#endif

#include <algorithm>

using SpoolTests::require;

namespace {

const QByteArray kSpool = QByteArrayLiteral("/media/developer/apps/usr/palm/applications/com.sachk.spool/bin/spool");

void writeFile(const QString& path, const QByteArray& bytes, int ageSeconds)
{
    QFile file(path);
    require(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size(),
        "fixture file should be written");
    // Flush first, or closing the file would stamp the buffered write over the age.
    require(file.flush()
            && file.setFileTime(QDateTime::currentDateTime().addSecs(-ageSeconds), QFileDevice::FileModificationTime),
        "fixture age should be set");
}

// An ELF core file (little-endian, ET_CORE) whose mapped-file notes name program.
void writeDump(const QString& path, qint64 size, int ageSeconds, const QByteArray& program)
{
    QByteArray bytes(size, '\0');
    bytes.replace(0, 4, "\177ELF");
    bytes[4] = 1;
    bytes[5] = 1;
    bytes[6] = 1;
    bytes[16] = 4;
    bytes.replace(1024, program.size() + 1, program + '\0');
    writeFile(path, bytes, ageSeconds);
}

QStringList names(const QTemporaryDir& directory)
{
    return QDir(directory.path()).entryList(QDir::Files, QDir::Name);
}

// Dumps land in the working directory when core_pattern is a relative name,
// as on webOS; never for a pipe to a handler or an absolute path.
void testWhereDumpsLand()
{
    using Spool::CoreDumps::landInWorkingDirectory;
    require(landInWorkingDirectory(QByteArrayView("core\n")) && landInWorkingDirectory(QByteArrayView("core.%p")),
        "a relative core_pattern writes into the working directory");
    require(!landInWorkingDirectory(QByteArrayView("|/usr/lib/systemd/systemd-coredump %P %u %g %s %t %c %h\n"))
            && !landInWorkingDirectory(QByteArrayView("/var/crash/core.%e.%p"))
            && !landInWorkingDirectory(QByteArrayView(" \n")),
        "a pipe, an absolute path or no pattern does not");
}

// No dump unless SPOOL_CORE_DUMPS=1 asks for one, which is then capped, and
// each call follows the environment as it is now.
void testLimit()
{
#ifdef Q_OS_UNIX
    rlimit original {};
    require(getrlimit(RLIMIT_CORE, &original) == 0, "the core limit should be readable");
    const auto current = [] {
        rlimit core {};
        require(getrlimit(RLIMIT_CORE, &core) == 0, "the core limit should be readable");
        return core;
    };
    qunsetenv("SPOOL_CORE_DUMPS");
    Spool::CoreDumps::limit();
    require(current().rlim_cur == 0 && current().rlim_max == original.rlim_max,
        "by default no dump is written, and the hard limit stays");
    qputenv("SPOOL_CORE_DUMPS", "1");
    Spool::CoreDumps::limit();
    const rlim_t capped = original.rlim_max == RLIM_INFINITY
        ? rlim_t(Spool::CoreDumps::RetainedLimitBytes)
        : std::min(rlim_t(Spool::CoreDumps::RetainedLimitBytes), original.rlim_max);
    require(current().rlim_cur == capped, "an opted-in dump is capped at the retained limit");
    qputenv("SPOOL_CORE_DUMPS", "0");
    Spool::CoreDumps::limit();
    require(current().rlim_cur == 0, "opting out again stops dumps");
    qunsetenv("SPOOL_CORE_DUMPS");
    setrlimit(RLIMIT_CORE, &original);
#endif
}

} // namespace

SPOOL_TEST_MAIN("core-dumps")
{
    testWhereDumpsLand();
    testLimit();
    QTemporaryDir home;
    QTemporaryDir work;
    require(home.isValid() && work.isValid(), "dump directories should exist");
    // Installed elsewhere and under another prefix than the dumps' build.
    const QString executable = QStringLiteral("/opt/spool-0.11/bin/spool");
    constexpr qint64 limit = 4096;
    const QDir homeDir(QDir(home.path()).canonicalPath());
    const QDir workDir(QDir(work.path()).canonicalPath());

    writeDump(home.filePath(QStringLiteral("core.300")), 2048, 10, kSpool);
    writeDump(home.filePath(QStringLiteral("core.200")), 2048, 100, kSpool);
    writeDump(work.filePath(QStringLiteral("core")), 2048, 200, kSpool);
    writeDump(home.filePath(QStringLiteral("core.100")), 2048, 5, QByteArrayLiteral("/usr/bin/other"));
    writeFile(home.filePath(QStringLiteral("core.400")), QByteArrayLiteral("named like a dump, but no ELF"), 1);
    writeFile(home.filePath(QStringLiteral("core.json")), QByteArrayLiteral("{}"), 300);

    QStringList removed = Spool::CoreDumps::removeStale(
        { home.path(), work.path(), home.path() + QStringLiteral("/.") }, executable, limit);
    removed.sort();
    QStringList expected { homeDir.filePath(QStringLiteral("core.200")), workDir.filePath(QStringLiteral("core")) };
    expected.sort();
    require(removed == expected, "the sweep should remove every older dump of this program, in every directory");
    require(names(home)
            == QStringList({ QStringLiteral("core.100"), QStringLiteral("core.300"), QStringLiteral("core.400"),
                QStringLiteral("core.json") }),
        "the newest small dump, other programs' dumps and files that are not dumps should stay");
    require(names(work).isEmpty(), "an older dump in the working directory should go");

    // A newest dump over the cap goes as well, and nothing of this program is kept.
    writeDump(home.filePath(QStringLiteral("core.500")), 2 * limit, 1, kSpool);
    removed = Spool::CoreDumps::removeStale({ home.path() }, executable, limit);
    removed.sort();
    require(removed
            == QStringList(
                { homeDir.filePath(QStringLiteral("core.300")), homeDir.filePath(QStringLiteral("core.500")) }),
        "a dump over the cap should not be kept even when it is the newest");
    require(names(home)
            == QStringList({ QStringLiteral("core.100"), QStringLiteral("core.400"), QStringLiteral("core.json") }),
        "only other programs' dumps and non-dumps should remain");
    return 0;
}
