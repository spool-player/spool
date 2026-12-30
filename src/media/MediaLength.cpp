#include "MediaLength.h"

#include <QByteArray>
#include <QHash>
#include <QIODevice>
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
    QByteArray readAt(QIODevice& file, qint64 position, qint64 bytes)
    {
        return position >= 0 && position <= file.size() && file.seek(position) ? file.read(bytes) : QByteArray {};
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

    MediaLength matroska(QIODevice& file)
    {
        MediaLength length;
        double scale = 1'000'000; // Nanoseconds.
        double promised = -1;
        qint64 at = 0;
        const auto next = [&] { return element(readAt(file, at, 12)); };
        const auto header = next();
        if (!header || header->size < 0)
            return length;
        at += header->header + header->size;
        const auto segment = next();
        if (!segment || segment->id != Segment)
            return length;
        at += segment->header;
        // A converter writes the header in front, so it ends at the first cluster.
        for (int count = 0; count < 64; ++count) {
            const auto child = next();
            if (!child || child->id == Cluster || child->size < 0)
                break;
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
        for (qint64 end = file.size(), read = 0; end > 0 && read < 16 * window; read += window) {
            const qint64 start = std::max<qint64>(0, end - window);
            const QByteArray tail = readAt(file, start, end - start + overlap);
            for (qsizetype found = tail.size(); (found = tail.lastIndexOf("\x1f\x43\xb6\x75", found - 1)) >= 0;) {
                if (const qint64 time = clusterTime(QByteArrayView(tail).sliced(found)); time >= 0) {
                    length.reachedMs = qint64(double(time) * scale / 1e6);
                    return length;
                }
                if (found == 0)
                    break;
            }
            end = start;
        }
        return length;
    }

    // MP4: boxes of a size, four letters and the content, nested.
    struct Box {
        QByteArray type;
        qint64 content = 0;
        qint64 end = 0;
    };
    std::optional<Box> box(QIODevice& file, qint64 at, qint64 end)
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
        return Box { header.sliced(4, 4), content, at + size };
    }
    template <typename Visit> void boxes(QIODevice& file, qint64 at, qint64 end, Visit visit)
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
    Header timed(QIODevice& file, const Box& header)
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
        return scale ? qint64(double(time) * 1000 / scale) : -1;
    }

    MediaLength mp4(QIODevice& file)
    {
        MediaLength length;
        const qint64 size = file.size();
        QHash<quint32, quint32> scales;
        quint32 movieScale = 0;
        bool fragmented = false;
        std::optional<Box> last;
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
            scales.insert(id, scale);
        };
        boxes(file, 0, size, [&](const Box& top) {
            if (top.type == "moof" && top.end <= size)
                last = top;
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
                    fragmented = true;
                    boxes(file, child.content, child.end, [&](const Box& extends) {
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
        // A file in one piece promises all of it in front. How much of the media
        // is there says how far it plays, near enough.
        if (!fragmented && length.promisedMs >= 0)
            length.reachedMs = qint64(double(length.promisedMs) * arrived);
        if (!fragmented || !last)
            return length;
        boxes(file, last->content, last->end, [&](const Box& child) {
            if (child.type != "traf")
                return;
            quint32 id = 0;
            boxes(file, child.content, child.end, [&](const Box& part) {
                const QByteArray bytes = readAt(file, part.content, 12);
                if (part.type == "tfhd" && bytes.size() >= 8) {
                    id = quint32(bigEndian(QByteArrayView(bytes).sliced(4, 4)));
                } else if (part.type == "tfdt" && bytes.size() >= 8) {
                    const bool wide = bytes[0] == 1 && bytes.size() == 12;
                    length.reachedMs = std::max(length.reachedMs,
                        milliseconds(
                            qint64(bigEndian(QByteArrayView(bytes).sliced(4, wide ? 8 : 4))), scales.value(id)));
                }
            });
        });
        return length;
    }
} // namespace

MediaLength mediaLength(QIODevice& file)
{
    const QByteArray start = readAt(file, 0, 8);
    if (start.startsWith("\x1a\x45\xdf\xa3"))
        return matroska(file);
    return start.sliced(std::min<qsizetype>(4, start.size())) == "ftyp" ? mp4(file) : MediaLength {};
}

} // namespace Spool
