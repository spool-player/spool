#include "platform/CoreDumps.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QRegularExpression>
#include <QtEndian>

#include <algorithm>
#include <optional>

#ifdef Q_OS_UNIX
#include <sys/resource.h>
#endif

namespace Spool::CoreDumps {

namespace {

    // ELF constants (elf.h), spelled out so every platform builds this.
    constexpr int CoreFile = 4; // ET_CORE
    constexpr quint32 NoteSegment = 4; // PT_NOTE
    constexpr quint32 AuxiliaryVectorNote = 6; // NT_AUXV
    constexpr quint32 MappedFilesNote = 0x46494c45; // NT_FILE
    constexpr quint64 EntryPoint = 9; // AT_ENTRY
    constexpr qint64 MaximumNotesBytes = 16 * 1024 * 1024;

    // Reads the fields of one ELF file as its class and byte order lay them out.
    class ElfReader {
    public:
        ElfReader(bool wide, bool littleEndian)
            : m_wide(wide)
            , m_littleEndian(littleEndian)
        {
        }

        int wordSize() const
        {
            return m_wide ? 8 : 4;
        }

        std::optional<quint64> unsignedAt(QByteArrayView bytes, qsizetype at, int size) const
        {
            if (at < 0 || size > bytes.size() || at > bytes.size() - size)
                return std::nullopt;
            const auto *data = reinterpret_cast<const uchar *>(bytes.data() + at);
            switch (size) {
            case 2:
                return m_littleEndian ? qFromLittleEndian<quint16>(data) : qFromBigEndian<quint16>(data);
            case 4:
                return m_littleEndian ? qFromLittleEndian<quint32>(data) : qFromBigEndian<quint32>(data);
            default:
                return m_littleEndian ? qFromLittleEndian<quint64>(data) : qFromBigEndian<quint64>(data);
            }
        }

        std::optional<quint64> wordAt(QByteArrayView bytes, qsizetype at) const
        {
            return unsignedAt(bytes, at, wordSize());
        }

    private:
        bool m_wide;
        bool m_littleEndian;
    };

    struct Mapping {
        quint64 start = 0;
        quint64 end = 0;
        QByteArray file;
    };

    struct CoreNotes {
        std::optional<quint64> entry;
        QList<Mapping> mappings;
    };

    // NT_AUXV: (type, value) word pairs; AT_ENTRY is the program's entry address.
    std::optional<quint64> entryPoint(const ElfReader& elf, QByteArrayView auxv)
    {
        for (qsizetype at = 0; at + 2 * elf.wordSize() <= auxv.size(); at += 2 * elf.wordSize()) {
            if (elf.wordAt(auxv, at) == EntryPoint)
                return elf.wordAt(auxv, at + elf.wordSize());
        }
        return std::nullopt;
    }

    // NT_FILE: a count, the page size, count (start, end, file offset) words,
    // then count NUL-terminated paths in the same order.
    std::optional<QList<Mapping>> mappedFiles(const ElfReader& elf, QByteArrayView files)
    {
        const int word = elf.wordSize();
        const std::optional<quint64> count = elf.wordAt(files, 0);
        if (!count || *count > quint64(files.size()) / (3 * word))
            return std::nullopt;
        QList<Mapping> mappings;
        qsizetype name = 2 * word + qsizetype(*count) * 3 * word;
        for (quint64 index = 0; index < *count; ++index) {
            const qsizetype at = 2 * word + qsizetype(index) * 3 * word;
            const auto start = elf.wordAt(files, at);
            const auto end = elf.wordAt(files, at + word);
            const qsizetype terminator = name < files.size() ? files.sliced(name).indexOf('\0') : -1;
            if (!start || !end || terminator < 0)
                return std::nullopt;
            mappings.append({ *start, *end, files.sliced(name, terminator).toByteArray() });
            name += terminator + 1;
        }
        return mappings;
    }

    // The AT_ENTRY and NT_FILE notes of the ELF core file at path, or nothing
    // if it is not one or they cannot be read whole.
    std::optional<CoreNotes> readCoreNotes(const QString& path)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return std::nullopt;
        const QByteArray header = file.read(64);
        if (header.size() < 52 || !header.startsWith("\177ELF") || (header.at(4) != 1 && header.at(4) != 2)
            || (header.at(5) != 1 && header.at(5) != 2))
            return std::nullopt;
        const bool wide = header.at(4) == 2;
        const ElfReader elf(wide, header.at(5) == 1);
        const auto type = elf.unsignedAt(header, 16, 2);
        const auto headersAt = elf.wordAt(header, wide ? 32 : 28);
        const auto headerSize = elf.unsignedAt(header, wide ? 54 : 42, 2);
        const auto headerCount = elf.unsignedAt(header, wide ? 56 : 44, 2);
        // 0xffff (PN_XNUM) moves the count elsewhere: not worth following.
        if (type != CoreFile || !headersAt || !headerSize || !headerCount || *headerCount == 0xffff
            || *headerSize < quint64(wide ? 56 : 32) || !file.seek(qint64(*headersAt)))
            return std::nullopt;
        const QByteArray headers = file.read(qint64(*headerSize * *headerCount));
        if (headers.size() != qsizetype(*headerSize * *headerCount))
            return std::nullopt;

        CoreNotes notes;
        bool files = false;
        for (quint64 index = 0; index < *headerCount; ++index) {
            const qsizetype at = qsizetype(index * *headerSize);
            if (elf.unsignedAt(headers, at, 4) != NoteSegment)
                continue;
            const auto offset = elf.wordAt(headers, at + (wide ? 8 : 4));
            const auto size = elf.wordAt(headers, at + (wide ? 32 : 16));
            if (!offset || !size || *size > quint64(MaximumNotesBytes) || !file.seek(qint64(*offset)))
                return std::nullopt;
            const QByteArray segment = file.read(qint64(*size));
            if (segment.size() != qsizetype(*size))
                return std::nullopt;
            // Each note: name size, descriptor size, type, then the name and
            // the descriptor, each padded to four bytes.
            for (qsizetype note = 0; note + 12 <= segment.size();) {
                const quint64 nameSize = *elf.unsignedAt(segment, note, 4);
                const quint64 descriptorSize = *elf.unsignedAt(segment, note + 4, 4);
                const quint64 noteType = *elf.unsignedAt(segment, note + 8, 4);
                const quint64 descriptorAt = quint64(note) + 12 + ((nameSize + 3) & ~quint64(3));
                if (descriptorAt + descriptorSize > quint64(segment.size()))
                    return std::nullopt;
                const QByteArrayView descriptor
                    = QByteArrayView(segment).sliced(qsizetype(descriptorAt), qsizetype(descriptorSize));
                const QByteArrayView name = QByteArrayView(segment).sliced(note + 12, qsizetype(nameSize));
                if (name == QByteArrayView("CORE", 5) && noteType == AuxiliaryVectorNote) {
                    notes.entry = entryPoint(elf, descriptor);
                } else if (name == QByteArrayView("CORE", 5) && noteType == MappedFilesNote) {
                    std::optional<QList<Mapping>> mappings = mappedFiles(elf, descriptor);
                    if (!mappings)
                        return std::nullopt;
                    notes.mappings = std::move(*mappings);
                    files = true;
                }
                note = qsizetype(descriptorAt + ((descriptorSize + 3) & ~quint64(3)));
            }
        }
        if (!notes.entry || !files)
            return std::nullopt;
        return notes;
    }

    // An ELF core file whose program, the mapped file that holds its entry
    // point, is executable itself: the same path, or that path deleted since
    // (an update replaced the binary while it ran). Anything that cannot be
    // read as such is someone else's, and stays.
    bool isDumpOf(const QString& path, const QByteArray& executable)
    {
        const std::optional<CoreNotes> notes = readCoreNotes(path);
        if (!notes)
            return false;
        return std::any_of(notes->mappings.cbegin(), notes->mappings.cend(), [&](const Mapping& mapping) {
            return mapping.start <= *notes->entry && *notes->entry < mapping.end
                && (mapping.file == executable || mapping.file == executable + " (deleted)");
        });
    }

} // namespace

QByteArray corePattern()
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    QFile pattern(QStringLiteral("/proc/sys/kernel/core_pattern"));
    if (pattern.open(QIODevice::ReadOnly))
        return pattern.readAll().trimmed();
#endif
#if defined(SPOOL_WEBOS)
    return QByteArrayLiteral("core");
#else
    return {};
#endif
}

bool landInWorkingDirectory(QByteArrayView corePattern)
{
    const QByteArrayView value = corePattern.trimmed();
    return !value.isEmpty() && !value.startsWith('|') && !value.startsWith('/');
}

bool sweepable(QByteArrayView corePattern)
{
    const QByteArrayView value = corePattern.trimmed();
    return value == QByteArrayView("core") || value == QByteArrayView("core.%p");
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
    if (!QFileInfo(executable).isAbsolute())
        return {};
    const QByteArray program = QFile::encodeName(executable);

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
            if (dumpName.match(entry.fileName()).hasMatch() && isDumpOf(entry.absoluteFilePath(), program))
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
