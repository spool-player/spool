#include "MediaLength.h"

#include <QByteArray>
#include <QHash>
#include <QIODevice>
#include <QSet>
#include <QtEndian>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <optional>

namespace Spool {
namespace {
    quint64 bigEndian(QByteArrayView bytes)
    {
        quint64 value = 0;
        for (const char byte : bytes)
            value = value << 8 | uchar(byte);
        return value;
    }
    // Remembers a read that failed: what is missing then is missing here, not in the file.
    struct Reader {
        QIODevice& device;
        bool failed = false;
        qint64 size() const
        {
            return device.size();
        }
    };
    QByteArray readAt(Reader& file, qint64 position, qint64 bytes)
    {
        const qint64 there = std::min(bytes, file.size() - position);
        if (position < 0 || there <= 0)
            return {};
        const QByteArray read = file.device.seek(position) ? file.device.read(there) : QByteArray {};
        file.failed = file.failed || read.size() < there;
        return read;
    }

    // Matroska: an ID, a size and the content, nested.
    struct Element {
        quint32 id = 0;
        qint64 size = -1; // Unknown: until its parent ends.
        qsizetype header = 0;
    };
    std::optional<Element> element(QByteArrayView bytes)
    {
        if (bytes.isEmpty())
            return {};
        const int idBytes = std::countl_zero(uchar(bytes[0])) + 1;
        if (idBytes > 4 || bytes.size() <= idBytes)
            return {};
        const int sizeBytes = std::countl_zero(uchar(bytes[idBytes])) + 1;
        if (sizeBytes > 8 || bytes.size() < idBytes + sizeBytes)
            return {};
        const quint64 mask = (quint64(1) << (7 * sizeBytes)) - 1;
        const quint64 size = bigEndian(bytes.sliced(idBytes, sizeBytes)) & mask;
        return Element { quint32(bigEndian(bytes.first(idBytes))), size == mask ? -1 : qint64(size),
            idBytes + sizeBytes };
    }
    constexpr quint32 Segment = 0x18538067, Info = 0x1549a966, Cluster = 0x1f43b675, TimestampScale = 0x2ad7b1,
                      Duration = 0x4489, Timestamp = 0xe7, Checksum = 0xbf;

    // The time of a cluster that begins with these bytes, in the file's own unit.
    qint64 clusterTime(QByteArrayView bytes)
    {
        const auto cluster = element(bytes);
        if (!cluster || cluster->id != Cluster)
            return -1;
        bytes = bytes.sliced(cluster->header);
        auto child = element(bytes);
        if (child && child->id == Checksum && child->size == 4 && bytes.size() >= child->header + 4) {
            bytes = bytes.sliced(child->header + 4);
            child = element(bytes);
        }
        if (!child || child->id != Timestamp || child->size < 1 || child->size > 8
            || bytes.size() < child->header + child->size)
            return -1;
        return qint64(bigEndian(bytes.sliced(child->header, child->size)));
    }

    // Whether something between here and the end needs more bytes than there
    // are. A cluster of unknown size is looked at block by block.
    bool tornAfter(Reader& file, qint64 at, qint64 end)
    {
        // Seek head, void, checksum, tracks, cues, chapters, tags and
        // attachments, then what a cluster holds.
        static const QSet<quint32> known { Segment, Info, Cluster, Timestamp, Checksum, 0x114d9b74, 0xec, 0x1654ae6b,
            0x1c53bb6b, 0x1043a770, 0x1254c367, 0x1941a469, 0xa3, 0xa0, 0xa7, 0xab };
        for (int count = 0; at < end && count < 100'000; ++count) {
            const auto child = element(readAt(file, at, 12));
            if (!child || !known.contains(child->id))
                return false;
            at += child->header;
            if (child->size > end - at)
                return true;
            at += std::max<qint64>(0, child->size);
        }
        return false;
    }

    MediaLength matroska(Reader& file)
    {
        MediaLength length;
        double scale = 1'000'000; // Nanoseconds.
        double promised = -1;
        qint64 at = 0;
        const qint64 size = file.size();
        const auto next = [&] { return element(readAt(file, at, 12)); };
        // Nothing but a beginning.
        const auto ended = [&] {
            length.broken = at > size - 12;
            return length;
        };
        const auto header = next();
        if (!header || header->size < 0 || header->size > size)
            return ended();
        at += header->header + header->size;
        const auto segment = next();
        if (!segment || segment->id != Segment)
            return ended();
        at += segment->header;
        length.broken = segment->size > size - at;
        const qint64 end = segment->size < 0 || length.broken ? size : at + segment->size;
        // A converter writes the header in front, so it ends at the first cluster.
        for (int count = 0; count < 64; ++count) {
            const auto child = next();
            if (!child) {
                length.broken = length.broken || at > size - 12;
                break;
            }
            if (child->id == Cluster || child->size < 0)
                break;
            if (child->size > size - at) {
                length.broken = true;
                break;
            }
            if (child->id == Info && child->size <= 64 * 1024) {
                const QByteArray info = readAt(file, at + child->header, child->size);
                for (qsizetype offset = 0; offset < info.size();) {
                    const auto entry = element(QByteArrayView(info).sliced(offset));
                    if (!entry || entry->size < 0 || entry->size > info.size() - offset - entry->header)
                        break;
                    const quint64 value = bigEndian(QByteArrayView(info).sliced(offset + entry->header, entry->size));
                    if (entry->id == TimestampScale && value > 0)
                        scale = double(value);
                    else if (entry->id == Duration && entry->size == 8)
                        promised = qFromBigEndian<double>(info.constData() + offset + entry->header);
                    else if (entry->id == Duration && entry->size == 4)
                        promised = qFromBigEndian<float>(info.constData() + offset + entry->header);
                    offset += entry->header + entry->size;
                }
            }
            at += child->header + child->size;
        }
        if (std::isfinite(promised) && promised > 0 && promised * scale < 1e18)
            length.promisedMs = qint64(promised * scale / 1e6);
        // The last cluster stands near the end, wherever the file breaks off.
        constexpr qint64 window = 4 * 1024 * 1024, overlap = 64;
        for (qint64 until = size, read = 0; until > 0 && read < 16 * window; read += window) {
            const qint64 start = std::max<qint64>(0, until - window);
            const QByteArray tail = readAt(file, start, until - start + overlap);
            for (qsizetype found = tail.size(); (found = tail.lastIndexOf("\x1f\x43\xb6\x75", found - 1)) >= 0;) {
                if (const qint64 time = clusterTime(QByteArrayView(tail).sliced(found)); time >= 0) {
                    length.reachedMs = qint64(double(time) * scale / 1e6);
                    length.broken = length.broken || tornAfter(file, start + found, end);
                    return length;
                }
                if (found == 0)
                    break;
            }
            until = start;
        }
        return length;
    }

    // MP4: boxes of a size, four letters and the content, nested.
    struct Box {
        QByteArray type;
        qint64 start = 0;
        qint64 content = 0;
        qint64 end = 0;
    };
    std::optional<Box> box(Reader& file, qint64 at, qint64 end)
    {
        const QByteArray header = readAt(file, at, 16);
        if (header.size() < 8)
            return {};
        qint64 size = qint64(bigEndian(QByteArrayView(header).first(4)));
        qint64 content = at + 8;
        if (size == 1 && header.size() == 16) {
            size = qint64(bigEndian(QByteArrayView(header).sliced(8)));
            content += 8;
        }
        if (size == 0)
            size = end - at;
        if (size < content - at || size > std::numeric_limits<qint64>::max() - at)
            return {};
        return Box { header.sliced(4, 4), at, content, at + size };
    }
    template <typename Visit> void boxes(Reader& file, qint64 at, qint64 end, Visit visit)
    {
        while (at < end) {
            const auto child = box(file, at, end);
            if (!child)
                return;
            visit(*child);
            at = child->end;
        }
    }
    // The time scale and the length that follow a "full box" with two dates.
    struct Header {
        quint32 scale = 0;
        qint64 length = 0;
    };
    Header timed(Reader& file, const Box& header)
    {
        const QByteArray bytes = readAt(file, header.content, 32);
        const bool wide = !bytes.isEmpty() && bytes[0] == 1;
        const qsizetype scale = wide ? 20 : 12;
        if (bytes.size() < scale + 12)
            return {};
        const QByteArrayView view(bytes);
        const quint64 length = bigEndian(view.sliced(scale + 4, wide ? 8 : 4));
        const bool unknown = length == (wide ? ~quint64(0) : quint64(0xffffffff));
        return { quint32(bigEndian(view.sliced(scale, 4))),
            unknown || length > (quint64(1) << 62) ? 0 : qint64(length) };
    }
    qint64 milliseconds(qint64 time, quint32 scale)
    {
        return scale && time >= 0 && time < qint64(1) << 53 ? qint64(double(time) * 1000 / scale) : -1;
    }

    // What a fragment takes from the film's header.
    struct Track {
        quint32 scale = 0;
        quint32 duration = 0;
        quint32 size = 0;
    };
    // The numbers of a "full box" one after the other.
    class Fields {
    public:
        explicit Fields(QByteArrayView bytes)
            : m_bytes(bytes)
        {
        }
        quint64 next(int bytes)
        {
            if (m_bytes.size() - m_at < bytes) {
                ended = true;
                return 0;
            }
            m_at += bytes;
            return bigEndian(m_bytes.sliced(m_at - bytes, bytes));
        }
        void skip(int bytes)
        {
            next(bytes);
        }
        bool ended = false;

    private:
        QByteArrayView m_bytes;
        qsizetype m_at = 0;
    };
    struct Samples {
        // Where the last one of them ends, or -1.
        qint64 endMs = -1;
        // What they need of the media after them, or -1.
        qint64 bytes = 0;
    };
    Samples samplesOf(Reader& file, const Box& fragment, const QHash<quint32, Track>& tracks)
    {
        Samples all;
        bool timed = true, sized = true;
        quint64 needed = 0; // Unsigned: a damaged file may say anything.
        boxes(file, fragment.content, fragment.end, [&](const Box& child) {
            if (child.type != "traf")
                return;
            Track track;
            quint64 begins = 0, lasts = 0, count = 0, base = quint64(fragment.start);
            bool placed = false, known = true;
            boxes(file, child.content, child.end, [&](const Box& part) {
                if (part.type != "tfhd" && part.type != "tfdt" && part.type != "trun")
                    return;
                constexpr qint64 most = 64 * 1024 * 1024;
                const QByteArray bytes = readAt(file, part.content, std::min(part.end - part.content, most));
                Fields fields(bytes);
                const auto version = fields.next(1);
                const auto flags = fields.next(3);
                if (part.type == "tfhd") {
                    track = tracks.value(quint32(fields.next(4)));
                    if (flags & 0x01)
                        base = fields.next(8);
                    if (flags & 0x02)
                        fields.skip(4);
                    if (flags & 0x08)
                        track.duration = quint32(fields.next(4));
                    if (flags & 0x10)
                        track.size = quint32(fields.next(4));
                } else if (part.type == "tfdt") {
                    begins = fields.next(version == 1 ? 8 : 4);
                    placed = true;
                } else {
                    const auto samples = fields.next(4);
                    // Media that stands before its fragment is not looked for.
                    if ((flags & 0x01) && qint64(base + quint64(qint32(fields.next(4)))) < fragment.end)
                        sized = false;
                    if (flags & 0x04)
                        fields.skip(4);
                    known = known && ((flags & 0x100) || track.duration > 0);
                    sized = sized && ((flags & 0x200) || track.size > 0);
                    count += samples;
                    if (!(flags & 0xf00)) {
                        lasts += samples * track.duration;
                        needed += samples * track.size;
                    }
                    for (quint64 sample = 0; (flags & 0xf00) && sample < samples && !fields.ended; ++sample) {
                        lasts += flags & 0x100 ? fields.next(4) : track.duration;
                        needed += flags & 0x200 ? fields.next(4) : track.size;
                        fields.skip(flags & 0x400 ? 4 : 0);
                        fields.skip(flags & 0x800 ? 4 : 0);
                    }
                }
                if (fields.ended)
                    known = sized = false;
            });
            if (count == 0)
                return;
            const qint64 end = known && placed ? milliseconds(qint64(begins + lasts), track.scale) : -1;
            timed = timed && end >= 0;
            all.endMs = std::max(all.endMs, end);
        });
        if (!timed)
            all.endMs = -1;
        all.bytes = sized ? qint64(needed) : -1;
        return all;
    }

    MediaLength mp4(Reader& file)
    {
        MediaLength length;
        const qint64 size = file.size();
        QHash<quint32, Track> tracks;
        quint32 movieScale = 0;
        bool fragmented = false;
        bool index = false, media = false, torn = false;
        struct Fragment {
            Box box;
            // How much media follows it.
            qint64 media = 0;
        };
        QList<Fragment> fragments;
        double arrived = 1;
        const auto track = [&](const Box& parent) {
            quint32 id = 0, scale = 0;
            boxes(file, parent.content, parent.end, [&](const Box& child) {
                if (child.type == "tkhd") {
                    const QByteArray bytes = readAt(file, child.content, 24);
                    const qsizetype at = !bytes.isEmpty() && bytes[0] == 1 ? 20 : 12;
                    if (bytes.size() >= at + 4)
                        id = quint32(bigEndian(QByteArrayView(bytes).sliced(at, 4)));
                } else if (child.type == "mdia") {
                    boxes(file, child.content, child.end, [&](const Box& media) {
                        if (media.type == "mdhd")
                            scale = timed(file, media).scale;
                    });
                }
            });
            tracks[id].scale = scale;
        };
        static const QSet<QByteArray> known { "ftyp", "moov", "moof", "mdat", "free", "skip", "wide", "styp", "sidx",
            "ssix", "prft", "emsg", "mfra", "udta", "meta", "uuid", "pdin" };
        boxes(file, 0, size, [&](const Box& top) {
            torn = torn || (top.end > size && known.contains(top.type));
            index = index || top.type == "moov";
            media = media || top.type == "mdat";
            if (top.type == "moof" && top.end <= size)
                fragments.append({ top });
            if (top.type == "mdat" && !fragments.isEmpty())
                fragments.last().media += std::min(top.end, size) - top.content;
            if (top.type == "mdat" && top.end > size)
                arrived = double(size - top.content) / double(top.end - top.content);
            if (top.type != "moov" || top.end > size)
                return;
            boxes(file, top.content, top.end, [&](const Box& child) {
                if (child.type == "mvhd") {
                    const Header header = timed(file, child);
                    movieScale = header.scale;
                    if (header.length > 0)
                        length.promisedMs = milliseconds(header.length, header.scale);
                } else if (child.type == "trak") {
                    track(child);
                } else if (child.type == "mvex") {
                    // The other length may be that of the first fragment alone.
                    fragmented = true;
                    length.promisedMs = -1;
                    boxes(file, child.content, child.end, [&](const Box& extends) {
                        if (extends.type == "trex") {
                            const QByteArray bytes = readAt(file, extends.content, 24);
                            Fields fields(bytes);
                            fields.skip(4);
                            Track& track = tracks[quint32(fields.next(4))];
                            fields.skip(4);
                            track.duration = quint32(fields.next(4));
                            track.size = quint32(fields.next(4));
                        }
                        const QByteArray bytes
                            = extends.type == "mehd" ? readAt(file, extends.content, 12) : QByteArray {};
                        const qsizetype wide = !bytes.isEmpty() && bytes[0] == 1 ? 8 : 4;
                        if (bytes.size() >= 4 + wide)
                            length.promisedMs
                                = milliseconds(qint64(bigEndian(QByteArrayView(bytes).sliced(4, wide))), movieScale);
                    });
                }
            });
        });
        length.broken = torn || !index || !media;
        // A file in one piece promises all of it in front. How much of the media
        // is there says how far it plays, near enough.
        if (!fragmented && length.promisedMs >= 0)
            length.reachedMs = qint64(double(length.promisedMs) * arrived);
        if (!fragmented)
            return length;
        // The last fragment whose media is there says how far the film goes.
        while (!fragments.isEmpty()) {
            const Fragment part = fragments.takeLast();
            const Samples samples = samplesOf(file, part.box, tracks);
            if (samples.bytes < 0 ? part.media > 0 : part.media >= samples.bytes) {
                if (samples.bytes == 0)
                    continue; // Nothing in it.
                length.reachedMs = samples.endMs;
                break;
            }
            length.broken = true;
        }
        return length;
    }
} // namespace

MediaLength mediaLength(QIODevice& device)
{
    Reader file { device };
    const QByteArray start = readAt(file, 0, 8);
    MediaLength length;
    if (start.startsWith("\x1a\x45\xdf\xa3"))
        length = matroska(file);
    else if (start.sliced(std::min<qsizetype>(4, start.size())) == "ftyp")
        length = mp4(file);
    return file.failed ? MediaLength {} : length;
}

} // namespace Spool
