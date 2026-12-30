#pragma once

#include <QByteArray>
#include <QtEndian>

#include <initializer_list>
#include <utility>

// Small files with the times of a long film and nothing to see.
namespace MediaLengthFixture {

inline QByteArray number(quint64 value, int bytes)
{
    QByteArray result(bytes, '\0');
    for (int at = bytes - 1; at >= 0; --at, value >>= 8)
        result[at] = char(value & 0xff);
    return result;
}

// An ID, the size in eight bytes (all ones: unknown) and the content.
inline QByteArray element(const char *id, const QByteArray& content, bool sized = true)
{
    return QByteArray(id) + '\x01' + (sized ? number(quint64(content.size()), 7) : QByteArray(7, '\xff')) + content;
}

// What a converter sends as Matroska: one cluster every ten seconds.
inline QByteArray matroska(qint64 seconds, qint64 promisedSeconds = 0, bool sizedClusters = true)
{
    QByteArray info = element("\x2a\xd7\xb1", number(1'000'000, 4));
    if (promisedSeconds) {
        QByteArray duration(8, '\0');
        qToBigEndian<double>(double(promisedSeconds) * 1000, duration.data());
        info += element("\x44\x89", duration);
    }
    QByteArray segment = element("\x15\x49\xa9\x66", info);
    for (qint64 at = 0; at < seconds; at += 10)
        segment += element("\x1f\x43\xb6\x75",
            element("\xe7", number(quint64(at) * 1000, 4)) + element("\xa3", QByteArray(400, 'm')), sizedClusters);
    return element("\x1a\x45\xdf\xa3", element("\x42\x82", "matroska")) + element("\x18\x53\x80\x67", segment, false);
}

inline QByteArray box(const char *type, std::initializer_list<QByteArray> contents)
{
    QByteArray content;
    for (const auto& part : contents)
        content += part;
    return number(quint64(content.size()) + 8, 4) + type + content;
}
inline QByteArray moov(qint64 promisedSeconds, bool fragmented)
{
    const auto times = [](quint32 scale, qint64 seconds) {
        return QByteArray(12, '\0') + number(scale, 4) + number(quint64(seconds) * scale, 4) + QByteArray(80, '\0');
    };
    const auto track = [&](quint32 id, quint32 scale) {
        return box("trak",
            { box("tkhd", { QByteArray(12, '\0'), number(id, 4), QByteArray(68, '\0') }),
                box("mdia", { box("mdhd", { times(scale, 0) }) }) });
    };
    return box("moov",
        { box("mvhd", { times(1000, promisedSeconds) }), track(1, 90000), track(2, 48000),
            fragmented ? box("mvex", {}) : QByteArray {} });
}
// The same as fragmented MP4, with a picture and a sound track. Every fragment
// has one sample of each, which says how long it is, or leaves that open.
inline QByteArray fragments(qint64 seconds, qint64 each = 10, qint64 soundSeconds = -1, bool timed = true)
{
    QByteArray file = box("ftyp", { "isom", number(512, 4) }) + moov(0, true);
    for (qint64 at = 0; at < seconds; at += each) {
        const auto track = [&](quint32 id, quint32 scale) {
            const QByteArray length = timed ? number(quint64(each) * scale, 4) : QByteArray {};
            return box("traf",
                { box("tfhd", { number(0x020000, 4), number(id, 4) }),
                    box("tfdt", { QByteArray(1, '\x01'), number(0, 3), number(quint64(at) * scale, 8) }),
                    box("trun", { number(timed ? 0x300 : 0x200, 4), number(1, 4), length, number(200, 4) }) });
        };
        const bool sound = soundSeconds < 0 || at < soundSeconds;
        file += box("moof", { track(1, 90000), sound ? track(2, 48000) : QByteArray {} })
            + box("mdat", { QByteArray(sound ? 400 : 200, 'm') });
    }
    return file;
}
// An ordinary MP4 with its index in front.
inline QByteArray indexed(qint64 seconds)
{
    return box("ftyp", { "isom", number(512, 4) }) + moov(seconds, false)
        + box("mdat", { QByteArray(qsizetype(seconds) * 10, 'm') });
}

} // namespace MediaLengthFixture
