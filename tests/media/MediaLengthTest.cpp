#include "media/MediaLength.h"
#include "MediaLengthFixture.h"
#include "TestMain.h"
#include "TestRequire.h"

#include <QBuffer>
#include <QFile>

namespace {
using namespace Spool;
using namespace MediaLengthFixture;
using SpoolTests::require;

MediaLength lengthOf(QByteArray bytes)
{
    QBuffer file(&bytes);
    require(file.open(QIODevice::ReadOnly), "a file in memory");
    return mediaLength(file);
}
// Reads up to a bad place.
class FailingDrive : public QBuffer {
public:
    FailingDrive(const QByteArray& bytes, qint64 limit)
        : m_limit(limit)
    {
        setData(bytes);
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    }

protected:
    qint64 readData(char *data, qint64 bytes) override
    {
        return pos() + bytes > m_limit ? -1 : QBuffer::readData(data, bytes);
    }

private:
    qint64 m_limit;
};
bool is(const MediaLength& length, qint64 reachedSeconds, qint64 promisedSeconds)
{
    const auto milliseconds = [](qint64 seconds) { return seconds < 0 ? -1 : seconds * 1000; };
    return length.reachedMs == milliseconds(reachedSeconds) && length.promisedMs == milliseconds(promisedSeconds);
}
} // namespace

SPOOL_TEST_MAIN("media-length")
{
    // Two hours arrive whole, and then only a part of them.
    for (const bool sized : { true, false }) {
        const QByteArray film = matroska(7200, 7200, sized);
        require(is(lengthOf(film), 7190, 7200), "a whole Matroska film");
        const auto cut = lengthOf(film.first(film.size() / 2));
        require(!lengthOf(film).broken && cut.broken, "its last cluster reaches past the end");
        require(cut.promisedMs == 7'200'000 && cut.reachedMs > 3'500'000 && cut.reachedMs < 3'700'000,
            "half a Matroska film reaches half its length");
    }
    require(is(lengthOf(matroska(7200)), 7190, -1), "a header without a length");
    // Cut between two clusters nothing is broken. Only a length can tell.
    const QByteArray film = matroska(7200, 7200);
    const auto edge = lengthOf(film.first(film.indexOf("\x1f\x43\xb6\x75", film.size() / 2)));
    require(!edge.broken && edge.reachedMs > 3'500'000 && edge.reachedMs < 3'700'000, "whole as far as it goes");
    require(lengthOf(matroska(0, 7200)).broken, "a header is no film");
    // Clusters larger than what is read at once, and one across its edge.
    QByteArray heavy = matroska(20);
    heavy += QByteArray(9 * 1024 * 1024 + 17, 'm');
    require(is(lengthOf(heavy), 10, -1), "the last cluster is found far from the end");

    const QByteArray stream = fragments(7200);
    require(is(lengthOf(stream), 7200, -1), "a whole fragmented film ends where its last sample does");
    require(!lengthOf(stream).broken, "nothing is missing");
    const auto cut = lengthOf(stream.first(stream.size() / 2));
    require(cut.broken, "a fragment reaches past the end");
    require(cut.reachedMs > 3'500'000 && cut.reachedMs < 3'700'000, "half a fragmented film");
    // A fragment counts with its media only.
    const auto last = stream.lastIndexOf("moof") - 4, media = stream.lastIndexOf("mdat") - 4;
    require(is(lengthOf(stream.first(media)), 7190, -1) && lengthOf(stream.first(media)).broken,
        "the last fragment has lost its media");
    require(is(lengthOf(stream.first(last)), 7190, -1) && !lengthOf(stream.first(last)).broken,
        "without that fragment it is whole as far as it goes");
    const QByteArray little = stream.first(media) + box("mdat", { QByteArray(300, 'm') });
    require(is(lengthOf(little), 7190, -1) && lengthOf(little).broken, "less media than its samples need");
    require(is(lengthOf(fragments(60, 60)), 60, -1), "one fragment can hold the whole film");
    require(is(lengthOf(fragments(60, 10, 20)), 60, -1), "the sound may end long before the picture");
    const QByteArray open = fragments(7200, 10, -1, false);
    require(is(lengthOf(open), -1, -1) && !lengthOf(open).broken, "samples that do not say how long they are");
    require(lengthOf(open.first(open.lastIndexOf("mdat") - 4)).broken, "but media that is missing is missing");
    // The header of such a file may name its first fragment alone.
    QByteArray first = box("ftyp", { "isom" }) + moov(10, true) + stream.mid(stream.indexOf("moof") - 4);
    require(is(lengthOf(first), 7200, -1), "the header promises nothing of the fragments");

    const QByteArray plain = indexed(7200);
    require(is(lengthOf(plain), 7200, 7200), "an ordinary MP4");
    const auto half = lengthOf(plain.first(plain.size() / 2));
    require(half.promisedMs == 7'200'000 && half.reachedMs > 3'500'000 && half.reachedMs < 3'700'000,
        "an ordinary MP4 that lacks its end");
    require(!lengthOf(plain).broken && half.broken, "the media reaches past the end");
    require(lengthOf(plain.first(plain.indexOf("mdat") - 4)).broken, "an index without media");
    require(
        lengthOf(box("ftyp", { "isom" }) + box("mdat", { QByteArray(3000, 'm') })).broken, "media without its index");
    require(lengthOf(box("ftyp", { "isom" }) + number(90000, 4) + "mdat" + QByteArray(3000, 'm')).broken,
        "media that broke off before its index");
    require(!lengthOf(plain + "some bytes that are no box").broken, "what follows a whole film breaks nothing");

    // A drive that cannot read says nothing about the film.
    for (const QByteArray& whole : { film, stream, plain }) {
        for (const qint64 limit : { qint64(0), qint64(40), qint64(300), whole.size() - 100 }) {
            FailingDrive drive(whole, limit);
            const auto length = mediaLength(drive);
            require(!length.broken, "a read error is no missing end");
            require(limit > 300 || is(length, -1, -1), "and no length");
        }
    }

    // Nothing is claimed of what is not understood, whatever the bytes.
    for (const QByteArray& other : { QByteArray(), QByteArray("fLaC"), QByteArray("\x1a\x45\xdf\xa3"),
             QByteArray("\x1a\x45\xdf\xa3\x01"), QByteArray(64, '\0'),
             QByteArray("\0\0\0\x08"
                        "ftyp",
                 8),
             QByteArray("\0\0\0\x01"
                        "ftyp\xff\xff\xff\xff\xff\xff\xff\xff",
                 16) })
        require(is(lengthOf(other), -1, -1), "an unknown length");
    for (qsizetype size = 0; size < 700; ++size) {
        lengthOf(matroska(30).first(size));
        lengthOf(stream.first(size));
        lengthOf(plain.first(size));
    }
    for (const QByteArray& other : { QByteArray(), QByteArray("fLaC"), QByteArray(64, '\0') })
        require(!lengthOf(other).broken, "a format that is not known is not broken");
    QFile real(SpoolTests::fixturePath("tests/media/fixtures/remux-h264.mp4"));
    require(real.open(QIODevice::ReadOnly) && mediaLength(real).promisedMs == 200 && !mediaLength(real).broken,
        "a file from a real muxer");

    require(clearlyShorter(26 * 60'000, 60 * 60'000), "26 minutes of an hour");
    require(!clearlyShorter(58 * 60'000 + 1, 60 * 60'000), "less than two minutes may be credits or rounding");
    require(!clearlyShorter(294 * 60'000, 300 * 60'000), "a long film may differ by a little more");
    require(clearlyShorter(24'000, 60'000), "24 seconds of a minute");
    require(clearlyShorter(10 * 60'000, 13 * 60'000), "ten minutes of thirteen");
    require(!clearlyShorter(48'000, 60'000) && !clearlyShorter(0, 15'000), "the last block begins before the end");
    require(!clearlyShorter(-1, 60 * 60'000) && !clearlyShorter(1000, -1), "an unknown length is no reason");
    return 0;
}
