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
        require(cut.promisedMs == 7'200'000 && cut.reachedMs > 3'500'000 && cut.reachedMs < 3'700'000,
            "half a Matroska film reaches half its length");
    }
    require(is(lengthOf(matroska(7200)), 7190, -1), "a header without a length");
    // Clusters larger than what is read at once, and one across its edge.
    QByteArray heavy = matroska(20);
    heavy += QByteArray(9 * 1024 * 1024 + 17, 'm');
    require(is(lengthOf(heavy), 10, -1), "the last cluster is found far from the end");

    const QByteArray stream = fragments(7200);
    require(is(lengthOf(stream), 7190, -1), "a whole fragmented film");
    const auto cut = lengthOf(stream.first(stream.size() / 2));
    require(cut.reachedMs > 3'500'000 && cut.reachedMs < 3'700'000, "half a fragmented film");

    const QByteArray plain = indexed(7200);
    require(is(lengthOf(plain), 7200, 7200), "an ordinary MP4");
    const auto half = lengthOf(plain.first(plain.size() / 2));
    require(half.promisedMs == 7'200'000 && half.reachedMs > 3'500'000 && half.reachedMs < 3'700'000,
        "an ordinary MP4 that lacks its end");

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
    QFile real(SpoolTests::fixturePath("tests/media/fixtures/remux-h264.mp4"));
    require(real.open(QIODevice::ReadOnly) && mediaLength(real).promisedMs == 200, "a file from a real muxer");

    require(clearlyShorter(26 * 60'000, 60 * 60'000), "26 minutes of an hour");
    require(!clearlyShorter(58 * 60'000 + 1, 60 * 60'000), "less than two minutes may be credits or rounding");
    require(!clearlyShorter(294 * 60'000, 300 * 60'000), "a long film may differ by a little more");
    require(!clearlyShorter(-1, 60 * 60'000) && !clearlyShorter(1000, -1), "an unknown length is no reason");
    return 0;
}
