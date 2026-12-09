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

const QString kExecutable = QStringLiteral("/media/developer/apps/usr/palm/applications/com.sachk.spool/bin/spool");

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

void put(QByteArray& bytes, qsizetype at, quint64 value, int size)
{
    for (int index = 0; index < size; ++index)
        bytes[at + index] = char((value >> (8 * index)) & 0xff);
}

struct Mapped {
    quint64 start;
    quint64 end;
    QByteArray file;
};

// One little-endian ELF note named CORE.
QByteArray note(quint32 type, const QByteArray& descriptor)
{
    QByteArray bytes(12, '\0');
    put(bytes, 0, 5, 4);
    put(bytes, 4, quint64(descriptor.size()), 4);
    put(bytes, 8, type, 4);
    bytes += QByteArray("CORE\0\0\0\0", 8);
    bytes += descriptor;
    bytes += QByteArray((4 - descriptor.size() % 4) % 4, '\0');
    return bytes;
}

// A little-endian ELF core file of class wide (ELF64) or not (ELF32, as on
// the TV) whose auxiliary vector puts the entry point at entry and whose
// NT_FILE note maps files, padded to size bytes. With filesShort, the
// NT_FILE note claims more mappings than it holds.
QByteArray coreImage(bool wide, quint64 entry, const QList<Mapped>& files, qint64 size, bool filesShort = false)
{
    const int word = wide ? 8 : 4;
    const int headerSize = wide ? 64 : 52;
    const int programHeaderSize = wide ? 56 : 32;
    QByteArray auxv(6 * word, '\0');
    put(auxv, 0, 3, word); // AT_PHDR
    put(auxv, word, 0x400040, word);
    put(auxv, 2 * word, 9, word); // AT_ENTRY
    put(auxv, 3 * word, entry, word);
    QByteArray mapped((2 + 3 * files.size()) * word, '\0');
    put(mapped, 0, quint64(files.size()) + (filesShort ? 4 : 0), word);
    put(mapped, word, 4096, word);
    for (qsizetype index = 0; index < files.size(); ++index) {
        put(mapped, (2 + 3 * index) * word, files.at(index).start, word);
        put(mapped, (3 + 3 * index) * word, files.at(index).end, word);
    }
    for (const Mapped& file : files)
        mapped += file.file + '\0';
    const QByteArray notes = note(6, auxv) + note(0x46494c45, mapped);

    QByteArray bytes(headerSize + programHeaderSize, '\0');
    bytes.replace(0, 4, "\177ELF");
    bytes[4] = wide ? 2 : 1;
    bytes[5] = 1;
    bytes[6] = 1;
    put(bytes, 16, 4, 2); // ET_CORE
    put(bytes, 18, wide ? 0x3e : 0x28, 2);
    put(bytes, 20, 1, 4);
    put(bytes, wide ? 32 : 28, quint64(headerSize), word); // e_phoff
    put(bytes, wide ? 52 : 40, quint64(headerSize), 2);
    put(bytes, wide ? 54 : 42, quint64(programHeaderSize), 2);
    put(bytes, wide ? 56 : 44, 1, 2);
    put(bytes, headerSize, 4, 4); // PT_NOTE
    put(bytes, headerSize + (wide ? 8 : 4), quint64(bytes.size()), word);
    put(bytes, headerSize + (wide ? 32 : 16), quint64(notes.size()), word);
    bytes += notes;
    require(bytes.size() <= size, "the dump fixture should fit its size");
    bytes += QByteArray(size - bytes.size(), '\0');
    return bytes;
}

// A dump of program: its file mapped at the entry point, a library above it.
void writeDump(const QString& path, qint64 size, int ageSeconds, const QByteArray& program, bool wide = true)
{
    writeFile(path,
        coreImage(wide, 0x401000,
            { { 0x400000, 0x480000, program }, { 0x7f0000000000, 0x7f0000100000, "/usr/lib/libc.so.6" } }, size),
        ageSeconds);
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

// The sweep knows the names "core" and "core.%p" give, and no others: a
// pattern whose names it would have to guess is limited, never swept.
void testWhichPatternsAreSwept()
{
    using Spool::CoreDumps::sweepable;
    require(sweepable(QByteArrayView("core\n")) && sweepable(QByteArrayView("core.%p")),
        "webOS's pattern and the kernel default are swept");
    require(!sweepable(QByteArrayView("core.%e.%p")) && !sweepable(QByteArrayView("crash.%p"))
            && !sweepable(QByteArrayView("cores/core")) && !sweepable(QByteArrayView("core.%t"))
            && !sweepable(QByteArrayView("|/usr/lib/systemd/systemd-coredump %P")) && !sweepable(QByteArrayView("")),
        "a pattern with other names, a subdirectory, a pipe or none is not");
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
    testWhichPatternsAreSwept();
    testLimit();
    QTemporaryDir home;
    QTemporaryDir work;
    require(home.isValid() && work.isValid(), "dump directories should exist");
    constexpr qint64 limit = 4096;
    const QByteArray spool = QFile::encodeName(kExecutable);
    const QDir homeDir(QDir(home.path()).canonicalPath());
    const QDir workDir(QDir(work.path()).canonicalPath());

    writeDump(home.filePath(QStringLiteral("core.300")), 2048, 10, spool);
    writeDump(home.filePath(QStringLiteral("core.200")), 2048, 100, spool, false);
    // The binary an update replaced while it ran.
    writeDump(work.filePath(QStringLiteral("core")), 2048, 200, spool + " (deleted)");
    // Another program that had Spool's binary mapped, and names it in memory.
    writeFile(home.filePath(QStringLiteral("core.100")),
        coreImage(true, 0x401000, { { 0x400000, 0x480000, "/usr/bin/other" }, { 0x500000, 0x580000, spool } }, 2048)
            .replace(1500, spool.size() + 1, spool + '\0'),
        5);
    // The same file name under another install.
    writeDump(home.filePath(QStringLiteral("core.150")), 2048, 6, QByteArrayLiteral("/usr/bin/spool"));
    // Notes that do not hold together.
    writeFile(home.filePath(QStringLiteral("core.450")),
        coreImage(true, 0x401000, { { 0x400000, 0x480000, spool } }, 2048, true), 7);
    writeFile(home.filePath(QStringLiteral("core.400")), QByteArrayLiteral("named like a dump, but no ELF"), 1);
    writeFile(home.filePath(QStringLiteral("core.json")), QByteArrayLiteral("{}"), 300);

    QStringList removed = Spool::CoreDumps::removeStale(
        { home.path(), work.path(), home.path() + QStringLiteral("/.") }, kExecutable, limit);
    removed.sort();
    QStringList expected { homeDir.filePath(QStringLiteral("core.200")), workDir.filePath(QStringLiteral("core")) };
    expected.sort();
    require(removed == expected, "the sweep should remove every older dump of this program, in every directory");
    require(names(home)
            == QStringList({ QStringLiteral("core.100"), QStringLiteral("core.150"), QStringLiteral("core.300"),
                QStringLiteral("core.400"), QStringLiteral("core.450"), QStringLiteral("core.json") }),
        "the newest small dump, other programs' dumps, unreadable ones and files that are not dumps should stay");
    require(names(work).isEmpty(), "an older dump in the working directory should go");

    // A newest dump over the cap goes as well, and nothing of this program is kept.
    writeDump(home.filePath(QStringLiteral("core.500")), 2 * limit, 1, spool);
    removed = Spool::CoreDumps::removeStale({ home.path() }, kExecutable, limit);
    removed.sort();
    require(removed
            == QStringList(
                { homeDir.filePath(QStringLiteral("core.300")), homeDir.filePath(QStringLiteral("core.500")) }),
        "a dump over the cap should not be kept even when it is the newest");
    require(names(home)
            == QStringList({ QStringLiteral("core.100"), QStringLiteral("core.150"), QStringLiteral("core.400"),
                QStringLiteral("core.450"), QStringLiteral("core.json") }),
        "only other programs' dumps, unreadable ones and non-dumps should remain");
    return 0;
}
