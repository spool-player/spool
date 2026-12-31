#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/TrickplayDecoder.h"
#include "app/TrickplayService.h"

#include <QBuffer>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QImageReader>
#include <QPainter>
#include <QPointer>
#include <QQuickTextureFactory>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtEndian>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>

#include <cstdio>
#if defined(SPOOL_QT_BUNDLED_JPEG)
#include <QtJpeg/jpeglib.h>
#else
#include <jpeglib.h>
#endif
namespace Spool {
struct TrickplayServiceTestAccess {
    static void expireRetry(TrickplayService& service, int sheet)
    {
        auto& deadline = service.m_failedSheets[sheet];
        SpoolTests::require(deadline.remainingTime() > 0 && deadline.remainingTime() <= 15'100, "retry backs off");
        deadline = QDeadlineTimer();
    }
};
}
using namespace Spool;
namespace {
using SpoolTests::require;
template <typename Predicate> void waitUntil(Predicate predicate, const char *message = "native preview did not finish")
{
    SpoolTests::waitForCondition(predicate, 10000);
    require(predicate(), message);
}
QByteArray jpeg(const QImage& image)
{
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    require(image.save(&buffer, "JPEG", 95), "JPEG fixture encoder available");
    return bytes;
}
QByteArray jpegSampling(const QImage& image, int horizontal, int vertical)
{
    const QImage rgb = image.convertToFormat(QImage::Format_RGB888);
    jpeg_compress_struct codec {};
    jpeg_error_mgr error {};
    codec.err = jpeg_std_error(&error);
    jpeg_create_compress(&codec);
    unsigned char *data = nullptr;
    unsigned long size = 0;
    jpeg_mem_dest(&codec, &data, &size);
    codec.image_width = rgb.width();
    codec.image_height = rgb.height();
    codec.input_components = 3;
    codec.in_color_space = JCS_RGB;
    jpeg_set_defaults(&codec);
    codec.comp_info[0].h_samp_factor = horizontal;
    codec.comp_info[0].v_samp_factor = vertical;
    jpeg_set_quality(&codec, 95, TRUE);
    jpeg_start_compress(&codec, TRUE);
    while (codec.next_scanline < codec.image_height) {
        auto *row = const_cast<JSAMPLE *>(rgb.constScanLine(int(codec.next_scanline)));
        jpeg_write_scanlines(&codec, &row, 1);
    }
    jpeg_finish_compress(&codec);
    const QByteArray bytes(reinterpret_cast<const char *>(data), qsizetype(size));
    std::free(data);
    jpeg_destroy_compress(&codec);
    return bytes;
}
void word(QByteArray& bytes, qsizetype offset, quint32 value)
{
    qToLittleEndian(value, reinterpret_cast<uchar *>(bytes.data() + offset));
}
QByteArray bif(const QByteArray& first, const QByteArray& second)
{
    QByteArray bytes(88, '\0');
    bytes.replace(0, 8, QByteArray::fromHex("894249460d0a1a0a"));
    word(bytes, 12, 2);
    word(bytes, 16, 500);
    word(bytes, 64, 3);
    word(bytes, 68, 88);
    word(bytes, 72, 9);
    word(bytes, 76, 88 + first.size());
    word(bytes, 80, 0xffffffffu);
    word(bytes, 84, 88 + first.size() + second.size());
    return bytes + first + second;
}
void color(const QImage& image, QColor expected)
{
    require(!image.isNull(), "decoded real preview is not null");
    const QColor actual = image.pixelColor(image.width() / 2, image.height() / 2);
    require(std::abs(actual.red() - expected.red()) <= 5 && std::abs(actual.green() - expected.green()) <= 5
            && std::abs(actual.blue() - expected.blue()) <= 5,
        "preview selected the wrong frame color");
}
QString fixture(QTemporaryDir& directory, const char *name, const QByteArray& bytes)
{
    const QString path = directory.filePath(QLatin1String(name));
    QFile file(path);
    require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "preview fixture writes");
    return QUrl::fromLocalFile(path).toString();
}
class FixtureSource final : public ArtworkSource {
public:
    mutable int resolutions = 0;
    mutable QHash<QUrl, int> resolutionsByUrl;
    ImageResource resolveImage(const QUrl& url) const override
    {
        ++resolutions;
        ++resolutionsByUrl[url];
        return { url, {} };
    }
    QString imageUrl(const ImageRequest&) const override
    {
        return {};
    }
};
std::unique_ptr<QQuickTextureFactory> textureForSeconds(TrickplayService& service, double seconds, bool success = true)
{
    const auto descriptor = service.frame(seconds);
    require(descriptor.value("available").toBool(), "native frame descriptor available");
    const QString id = QUrl(descriptor.value("url").toString()).path().mid(1);
    std::unique_ptr<QQuickImageResponse> response(service.requestImageResponse(id));
    bool finished = false;
    QObject::connect(response.get(), &QQuickImageResponse::finished, [&] { finished = true; });
    waitUntil([&] { return finished; });
    require(response->errorString().isEmpty() == success, "native frame completion result explicit");
    if (!success)
        return {};
    std::unique_ptr<QQuickTextureFactory> texture(response->textureFactory());
    require(bool(texture), "native output creates a real texture");
    return texture;
}
QImage frame(TrickplayService& service, double seconds, bool success = true, QImage *residentTexture = nullptr)
{
    auto texture = textureForSeconds(service, seconds, success);
    if (!texture)
        return {};
    const auto descriptor = service.frame(seconds);
    const QImage image = texture->image();
    require(image.width() == descriptor.value("sheetWidth").toInt()
            && image.height() == descriptor.value("sheetHeight").toInt(),
        "texture dimensions match descriptor");
    if (residentTexture)
        *residentTexture = image;
    const QRect crop(-descriptor.value("offsetX").toInt(), -descriptor.value("offsetY").toInt(),
        descriptor.value("width").toInt(), descriptor.value("height").toInt());
    require(QRect(QPoint(), image.size()).contains(crop), "descriptor crop stays within delivered texture");
    return image.copy(crop);
}

void coordinateBoundaries()
{
    FixtureSource source;
    TrickplayService service(&source, nullptr);
    for (const QSize grid : { QSize(1, 1), QSize(1, 4), QSize(5, 1), QSize(3, 2) }) {
        TrickplayInfo info;
        info.width = 17;
        info.height = 11;
        info.tileWidth = grid.width();
        info.tileHeight = grid.height();
        const int tiles = grid.width() * grid.height();
        info.thumbnailCount = tiles * 2 + 1;
        info.intervalMs = 250;
        info.urlTemplate = "file:///unused-coordinate-{index}.jpg";
        service.setSession(info, 0);
        for (int index = 0; index < info.thumbnailCount; ++index) {
            const auto descriptor = service.frame(index * .25);
            const int tile = index % tiles;
            const QString id = QUrl(descriptor.value("url").toString()).path().section('/', -1);
            require(descriptor.value("available").toBool() && descriptor.value("frameIndex").toInt() == index
                    && descriptor.value("offsetX").toInt() == -(tile % grid.width()) * 17
                    && descriptor.value("offsetY").toInt() == -(tile / grid.width()) * 11
                    && descriptor.value("width").toInt() == 17 && descriptor.value("height").toInt() == 11
                    && descriptor.value("sheetWidth").toInt() == 17 * grid.width()
                    && descriptor.value("sheetHeight").toInt() == 11 * grid.height()
                    && id.toInt() == index / tiles * tiles,
                "every tile, row transition, sheet transition and partial last sheet has correct coordinates");
            if (index > 0)
                require(service.frame(index * .25 - .0001).value("frameIndex").toInt() == index - 1,
                    "interval boundaries select the preceding frame until the exact timestamp");
        }
        require(service.frame(-100).value("frameIndex").toInt() == 0
                && !service.frame(info.thumbnailCount * .25).value("available").toBool()
                && !service.frame(std::numeric_limits<double>::quiet_NaN()).value("available").toBool()
                && !service.frame(std::numeric_limits<double>::max()).value("available").toBool(),
            "negative timestamps clamp while end, nonfinite and overflowing timestamps are rejected");
        service.clear();
    }
    TrickplayInfo invalid;
    invalid.width = invalid.height = invalid.tileWidth = invalid.tileHeight = invalid.intervalMs = 1;
    invalid.urlTemplate = "file:///unused.jpg";
    for (int which = 0; which < 6; ++which) {
        auto info = invalid;
        if (which == 0)
            info.intervalMs = 0;
        else if (which == 1)
            info.width = 0;
        else if (which == 2)
            info.tileHeight = 0;
        else if (which == 3)
            info.width = info.height = 1025;
        else if (which == 4)
            info.tileWidth = 16385;
        else
            info.format = "unsupported";
        service.setSession(info, 0);
        require(!service.available() && !service.fetching(), "invalid descriptors never allocate or fetch images");
    }
}

void corruptDecodes()
{
    QImage image(33, 19, QImage::Format_RGB32);
    image.fill(Qt::green);
    const QByteArray encoded = jpegSampling(image, 2, 2);
    QByteArray png;
    QBuffer buffer(&png);
    require(buffer.open(QIODevice::WriteOnly) && image.save(&buffer, "PNG"), "PNG fixture encodes");
    for (const QByteArray& bytes :
        { QByteArray(), QByteArray("not an image"), encoded.first(2), encoded.first(20), png.first(16) }) {
        for (bool accurate : { false, true }) {
            QString error;
            require(!decodeTrickplayTexture(bytes, {}, image.size(), false, accurate, &error) && !error.isEmpty(),
                "empty, corrupt and header-truncated JPEG/PNG fail explicitly without a texture");
        }
    }
    for (const QRect crop : { QRect(-1, 0, 10, 10), QRect(30, 0, 10, 10), QRect(0, 18, 1, 2) }) {
        QString error;
        require(!decodeTrickplayTexture(encoded, crop, image.size(), true, false, &error) && !error.isEmpty(),
            "out-of-bounds crops are rejected before allocation");
    }
    QString error;
    require(!decodeTrickplayTexture(encoded, {}, QSize(34, 19), false, false, &error) && !error.isEmpty(),
        "header geometry must match the promised dimensions");
    const auto clipped = decodeTrickplayTexture(encoded, QRect(16, 8, 17, 11), image.size(), false, false, &error);
    require(clipped && clipped->size == QSize(17, 11) && !clipped->planar(),
        "a valid edge crop uses clipped RGB output with exact odd dimensions");
    color(clipped->image(), Qt::green);
    const auto fallback = decodeTrickplayTexture(png, {}, image.size(), false, false, &error);
    require(fallback && !fallback->planar() && fallback->rgb.format() == QImage::Format_RGB32,
        "small non-JPEG images retain the accounted RGB fallback");
    color(fallback->image(), Qt::green);
    require(trickplayTextureCost(QSize(0, 10)) == 0 && trickplayTextureCost(QSize(-1, 10)) == 0
            && trickplayTextureCost(QSize(1, 1)) == 256 && trickplayTextureCost(QSize(33, 19)) >= 33 * 19 * 4
            && trickplayTextureCost(QSize(5000, 2500)) == TrickplayDecodedByteBudget
            && trickplayTextureCost(QSize(5000, 2510)) > TrickplayDecodedByteBudget,
        "texture reservation accounts for MCU padding, invalid sizes and the exact decoded-byte budget");

    BifSequence sequence;
    require(sequence.parse(bif(encoded, encoded), &error), "backing ownership fixture parses");
    qsizetype offset = -1, length = -1;
    const QByteArray backing = sequence.frameBacking(1, &offset, &length);
    require(backing.sliced(offset, length) == encoded && sequence.frameSize(1) == image.size(),
        "BIF frame ranges reference exactly the owned JPEG bytes");
    require(!sequence.parse({}, &error) && backing.sliced(offset, length) == encoded,
        "borrowers retain backing when the sequence is reset by an invalid parse");
    require(sequence.frameBacking(-1, &offset, &length).isEmpty() && offset == 0 && length == 0
            && sequence.frameBacking(0, &offset, &length).isEmpty() && !sequence.frameSize(0).isValid(),
        "invalid or reset BIF indices return neither bytes nor dimensions");
}

std::weak_ptr<const TrickplayTexture> backingFor(TrickplayService& service, double seconds)
{
    auto factory = textureForSeconds(service, seconds);
    const auto *texture = dynamic_cast<TrickplayTextureFactory *>(factory.get());
    require(texture != nullptr, "service returns an owned decoded texture");
    return texture->texture;
}

void cacheBudget(QTemporaryDir& directory)
{
    QImage sheet(3000, 2000, QImage::Format_RGB32);
    sheet.fill(Qt::green);
    const QByteArray encoded = jpeg(sheet);
    TrickplayInfo info;
    info.width = info.height = 1000;
    info.tileWidth = 3;
    info.tileHeight = 2;
    info.intervalMs = 1000;
    info.thumbnailCount = 18;
    info.urlTemplate = fixture(directory, "budget-0.jpg", encoded);
    fixture(directory, "budget-1.jpg", encoded);
    fixture(directory, "budget-2.jpg", encoded);
    info.urlTemplate.replace("budget-0", "budget-{index}");
    FixtureSource source;
    TrickplayService service(&source, nullptr);
    service.setSession(info, 0);
    const auto first = backingFor(service, 0);
    const auto second = backingFor(service, 6);
    const QUrl speculativeUrl = QUrl::fromLocalFile(directory.filePath("budget-2.jpg"));
    waitUntil(
        [&] { return source.resolutionsByUrl.value(speculativeUrl) >= 3; }, "next sheet's speculative fetch completes");
    require(
        !first.expired() && !second.expired() && 2 * trickplayTextureCost(sheet.size()) <= TrickplayDecodedByteBudget,
        "over-budget speculation preserves both resident sheets after response/factory owners leave");
    const auto third = backingFor(service, 12);
    require((first.expired() || second.expired()) && !third.expired()
            && 3 * trickplayTextureCost(sheet.size()) > TrickplayDecodedByteBudget,
        "foreground reservation releases old decoded sheets before admitting a sheet beyond budget");
    require(QFile::remove(directory.filePath("budget-0.jpg")), "remove source to prove encoded cache reuse");
    const auto reloaded = backingFor(service, 0);
    require(!reloaded.expired(), "evicted decoded sheet reloads from the encoded cache without its source file");
    require(!third.expired(), "previous sheet stays warm while browsing");
    service.releaseMemory();
    require(third.expired() && !reloaded.expired(), "hiding controls keeps only the selected sheet");
    require(!backingFor(service, 0).expired(), "the first preview reuses the current texture");
    require(QFile::remove(directory.filePath("budget-2.jpg")), "remove the old sheet at its source");
    frame(service, 12, false); // Its compressed copy also left when controls hid.
    service.clear();
    require(first.expired() && second.expired() && third.expired() && reloaded.expired(),
        "clear releases every cache-owned decoded texture");
    service.setSession(info, 0);
    frame(service, 0, false); // clear must also have discarded the encoded bytes.
}

void teardown(QTemporaryDir& directory)
{
    FixtureSource source;
    QTcpServer server;
    require(server.listen(QHostAddress::LocalHost), "teardown server listens");
    QPointer<QTcpSocket> held;
    bool received = false;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        auto *socket = server.nextPendingConnection();
        held = socket;
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
            const QByteArray bytes = socket->property("request").toByteArray() + socket->readAll();
            socket->setProperty("request", bytes);
            received = bytes.contains("\r\n\r\n");
        });
    });
    TrickplayInfo info;
    info.width = 32;
    info.height = 18;
    info.tileWidth = info.tileHeight = info.thumbnailCount = 1;
    info.intervalMs = 1000;
    info.urlTemplate = QStringLiteral("http://127.0.0.1:%1/held.jpg").arg(server.serverPort());
    auto service = std::make_unique<TrickplayService>(&source, nullptr);
    TrickplayImageProvider provider(service.get());
    service->setSession(info, 0);
    waitUntil([&] { return received; }, "foreground reaches held server");
    const QString id = QUrl(service->frame(0).value("url").toString()).path().mid(1);
    std::unique_ptr<QQuickImageResponse> cancelled(service->requestImageResponse(id));
    int cancelledFinishes = 0;
    QObject::connect(cancelled.get(), &QQuickImageResponse::finished, [&] { ++cancelledFinishes; });
    cancelled->cancel();
    waitUntil([&] { return cancelledFinishes == 1; });
    require(cancelled->errorString() == "Cancelled" && !cancelled->textureFactory(),
        "cancelling a queued provider request finishes once without delivering a texture");
    std::unique_ptr<QQuickImageResponse> pending(service->requestImageResponse(id));
    int pendingFinishes = 0;
    QObject::connect(pending.get(), &QQuickImageResponse::finished, [&] { ++pendingFinishes; });
    // A queued marker runs after request registration, without a timing delay.
    bool registered = false;
    QMetaObject::invokeMethod(service.get(), [&] { registered = true; }, Qt::QueuedConnection);
    waitUntil([&] { return registered; });
    require(pendingFinishes == 0, "held foreground response is pending before teardown");
    QPointer<QObject> lifetime(service.get());
    service.reset();
    require(!lifetime && pendingFinishes == 1 && cancelledFinishes == 1 && !pending->errorString().isEmpty()
            && !pending->textureFactory(),
        "service teardown finishes pending responses exactly once and preserves prior cancellation");
    waitUntil([&] { return !held || held->state() == QAbstractSocket::UnconnectedState; },
        "teardown aborts the outstanding connection");
    std::unique_ptr<QQuickImageResponse> orphan(provider.requestImageResponse(id, {}));
    bool orphanFinished = false;
    QObject::connect(orphan.get(), &QQuickImageResponse::finished, [&] { orphanFinished = true; });
    waitUntil([&] { return orphanFinished; });
    require(!orphan->errorString().isEmpty() && !orphan->textureFactory(),
        "an image provider outliving its service safely rejects requests");

    QImage small(32, 18, QImage::Format_RGB32);
    small.fill(Qt::blue);
    info.urlTemplate = fixture(directory, "teardown.jpg", jpeg(small));
    service = std::make_unique<TrickplayService>(&source, nullptr);
    service->setSession(info, 0);
    auto factory = textureForSeconds(*service, 0);
    const auto *texture = dynamic_cast<TrickplayTextureFactory *>(factory.get());
    require(texture != nullptr, "teardown fixture delivers a decoded backing");
    const std::weak_ptr<const TrickplayTexture> backing = texture->texture;
    service.reset();
    color(factory->image(), Qt::blue);
    factory.reset();
    require(backing.expired(), "the last external factory releases its backing after service destruction");

    service = std::make_unique<TrickplayService>(&source, nullptr);
    service->setSession(info, 0);
    // Queue destruction before file delivery starts its decode worker, so
    // destruction precedes that worker's queued completion even on a fast CPU.
    bool destroyed = false;
    QPointer<QObject> decodingLifetime(service.get());
    QObject::connect(service.get(), &TrickplayService::fetchingChanged, [&](bool active) {
        if (!active)
            QMetaObject::invokeMethod(
                &server,
                [&] {
                    service.reset();
                    destroyed = true;
                },
                Qt::QueuedConnection);
    });
    waitUntil([&] { return destroyed; }, "service is destroyed before worker completion delivery");
    require(!decodingLifetime, "destruction joins a running decode and retires its queued completion");
}
}

SPOOL_TEST_MAIN("trickplay")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", "offscreen");
#endif
    QGuiApplication application(argc, argv);
    {
        auto retired = std::make_unique<TrickplayService>(nullptr, nullptr);
        std::unique_ptr<QQuickImageResponse> response(retired->requestImageResponse(QStringLiteral("0/0")));
        int finished = 0;
        QObject::connect(response.get(), &QQuickImageResponse::finished, &application, [&] { ++finished; });
        retired.reset();
        QCoreApplication::processEvents();
        require(finished == 1 && !response->errorString().isEmpty(),
            "a queued preview response settles when its service is destroyed");
    }
    coordinateBoundaries();
    corruptDecodes();
    QImage odd(33, 19, QImage::Format_RGB32);
    odd.fill(Qt::cyan);
    const QByteArray odd420 = jpegSampling(odd, 2, 2);
    for (bool accurate : { false, true }) {
        QString decodeError;
        const auto raw = decodeTrickplayTexture(odd420, {}, odd.size(), false, accurate, &decodeError);
        require(raw && raw->planar() && raw->size == odd.size() && decodeError.isEmpty(),
            "both JPEG transforms preserve odd visible 420 dimensions without RGB intermediate");
        for (int i = 0; i < 3; ++i) {
            const int width = i == 0 ? odd.width() : (odd.width() + 1) / 2;
            const int height = i == 0 ? odd.height() : (odd.height() + 1) / 2;
            require(
                raw->strides[i] >= width && raw->planes[i].size() >= qsizetype(height - 1) * raw->strides[i] + width,
                "raw plane backing covers every visible row including partial MCU");
        }
        const QImage reconstructed = raw->image();
        color(reconstructed, Qt::cyan);
        require(reconstructed.pixelColor(0, 0).green() > 250 && reconstructed.pixelColor(32, 18).blue() > 250,
            "partial MCU edges reconstruct real pixels");
    }
    for (const auto factors : { QSize(2, 1), QSize(1, 1) }) {
        QString decodeError;
        const auto rgb = decodeTrickplayTexture(
            jpegSampling(odd, factors.width(), factors.height()), {}, odd.size(), false, false, &decodeError);
        require(rgb && !rgb->planar() && decodeError.isEmpty(), "422 and 444 JPEGs retain a valid RGB fallback");
        color(rgb->image(), Qt::cyan);
    }
    QImage gray(33, 19, QImage::Format_Grayscale8);
    gray.fill(96);
    QString grayError;
    const auto grayTexture = decodeTrickplayTexture(jpeg(gray), {}, gray.size(), false, false, &grayError);
    require(grayTexture && !grayTexture->planar() && grayError.isEmpty(),
        "grayscale JPEG uses the RGB fallback rather than interpreting missing chroma planes");
    color(grayTexture->image(), QColor(96, 96, 96));
    QTemporaryDir directory;
    require(directory.isValid(), "preview fixtures have an isolated directory");
    cacheBudget(directory);
    teardown(directory);
    QImage green(32, 18, QImage::Format_RGB32), blue(48, 27, QImage::Format_RGB32);
    green.fill(Qt::green);
    blue.fill(Qt::blue);
    const QByteArray sequence = bif(jpeg(green), jpeg(blue));
    BifSequence parsed;
    QString error;
    require(parsed.parse(sequence, &error), "valid BIF parses");
    require(parsed.frameAt(-5) == 0 && parsed.frameAt(4.499) == 0 && parsed.frameAt(4.5) == 1
            && parsed.frameAt(100000) == 1,
        "BIF timestamps and multiplier, not uniform metadata, select frames");
    require(parsed.frameAt(std::numeric_limits<double>::quiet_NaN()) == -1
            && parsed.frameAt(std::numeric_limits<double>::infinity()) == -1,
        "nonfinite BIF times rejected");
    QByteArray defaultMultiplier = sequence;
    word(defaultMultiplier, 16, 0);
    require(parsed.parse(defaultMultiplier, &error) && parsed.frameAt(8.999) == 0 && parsed.frameAt(9) == 1,
        "zero BIF multiplier means 1000ms");
    QList<QByteArray> malformed;
    malformed << sequence.first(63) << sequence.first(87);
    for (const auto mutation :
        QList<QPair<qsizetype, quint32>> { { 0, 0 }, { 8, 1 }, { 12, 0 }, { 12, 0xffffffffu }, { 68, 87 }, { 76, 88 },
            { 72, 2 }, { 72, 3 }, { 80, 0 }, { 84, quint32(sequence.size() + 1) }, { 84, 1 } }) {
        QByteArray bytes = sequence;
        word(bytes, mutation.first, mutation.second);
        malformed.append(bytes);
    }
    for (const auto& bytes : malformed) {
        require(!parsed.parse(bytes, &error) && !error.isEmpty() && parsed.frameAt(0) == -1,
            "malformed BIF boundaries reject without retaining prior sequence");
    }
    FixtureSource source;
    TrickplayService service(&source, nullptr);
    TrickplayInfo info;
    info.format = "bif";
    info.url = fixture(directory, "index.bif", sequence);
    service.setSession(info, 4.5);
    require(!service.frame(4.5).value("available").toBool(), "BIF stays unavailable until index and dimensions load");
    {
        TrickplayService remote(&source, nullptr);
        remote.setRemote();
        remote.setWarmingAllowed(false);
        const int before = source.resolutions;
        remote.setSession(info, 0);
        require(remote.available() && source.resolutions == before, "a metered BIF waits for a drag");
        waitUntil([&] { return remote.frame(4.5).value("available").toBool(); });
        color(frame(remote, 4.5), Qt::blue);
    }
    waitUntil([&] { return service.frame(4.5).value("available").toBool(); });
    color(frame(service, 4.5), Qt::blue);
    const auto blueFrame = backingFor(service, 4.5);
    color(frame(service, 4.499), Qt::green);
    service.releaseMemory();
    require(blueFrame.expired() && service.available(), "only the decoded BIF neighbour leaves");
    color(frame(service, 4.5), Qt::blue);
    require(service.frame(4.5).value("url") == service.frame(8.7).value("url"), "BIF URL identifies discrete frame");
    const QString stale = QUrl(service.frame(4.5).value("url").toString()).path().mid(1);
    service.setEnabled(false);
    const int disabledResolutions = source.resolutions;
    require(!service.available() && !service.frame(4.5).value("available").toBool(),
        "disabled previews immediately withdraw the active frame");
    std::unique_ptr<QQuickImageResponse> staleResponse(service.requestImageResponse(stale));
    bool staleFinished = false;
    QObject::connect(staleResponse.get(), &QQuickImageResponse::finished, [&] { staleFinished = true; });
    waitUntil([&] { return staleFinished; });
    require(!staleResponse->errorString().isEmpty(), "old session cannot deliver a cached BIF image");
    require(source.resolutions == disabledResolutions, "disabled image requests never resolve a resource");
    service.setSession(info, 4.5);
    require(!service.available() && source.resolutions == disabledResolutions,
        "disabled session setup does not fetch or prefetch its BIF");
    service.setEnabled(true);
    waitUntil([&] { return service.available(); });
    color(frame(service, 4.5), Qt::blue);
    service.clear();

    QImage sheet(3200, 1800, QImage::Format_RGB32);
    QPainter painter(&sheet);
    for (int tile = 0; tile < 100; ++tile)
        painter.fillRect((tile % 10) * 320, (tile / 10) * 180, 320, 180, tile % 2 ? Qt::blue : Qt::green);
    painter.end();
    const QByteArray encoded = jpeg(sheet);
    QElapsedTimer baselineTimer;
    baselineTimer.start();
    const QImage oldSheet = QImage::fromData(encoded, "JPEG");
    const double baselineMs = baselineTimer.nsecsElapsed() / 1000000.0;
    require(oldSheet.size() == sheet.size(), "baseline decodes actual representative full sheet");
    info = {};
    info.width = 320;
    info.height = 180;
    info.tileWidth = 10;
    info.tileHeight = 10;
    info.thumbnailCount = 100;
    info.intervalMs = 1000;
    info.urlTemplate = fixture(directory, "sheet-0.jpg", encoded);
    info.urlTemplate.replace("sheet-0", "sheet-{index}");
    QElapsedTimer cold;
    cold.start();
    service.setSession(info, 0);
    QImage firstTexture;
    const QImage first = frame(service, 0, true, &firstTexture);
    const double coldMs = cold.nsecsElapsed() / 1000000.0;
    color(first, Qt::green);
    require(service.frame(0).value("url") == service.frame(99).value("url"),
        "distinct resident-sheet tiles share one texture URL");
    require(service.frame(23).value("offsetX").toInt() == -960 && service.frame(23).value("offsetY").toInt() == -360,
        "resident-sheet descriptor locates both crop axes");
    require(firstTexture.size() == sheet.size(), "resident sheet is delivered without per-tile copies");
    auto firstFactory = textureForSeconds(service, 0);
    auto *firstBacking = dynamic_cast<TrickplayTextureFactory *>(firstFactory.get());
    require(firstBacking != nullptr, "resident output exposes the decoded payload used by the renderer");
    require(!service.frame(100).value("available").toBool()
            && !service.frame(std::numeric_limits<double>::infinity()).value("available").toBool(),
        "sprite end and nonfinite positions unavailable");
    color(frame(service, -1), Qt::green);
    int warmChanges = 0;
    const auto warmConnection = QObject::connect(&service, &TrickplayService::changed, [&] { ++warmChanges; });
    QElapsedTimer warm;
    warm.start();
    for (int tile = 1; tile <= 24; ++tile) {
        auto texture = textureForSeconds(service, tile);
        auto *backing = dynamic_cast<TrickplayTextureFactory *>(texture.get());
        require(backing && backing->texture == firstBacking->texture, "warm tiles reuse immutable resident backing");
        const auto selected = service.frame(tile);
        color(firstTexture.copy(QRect(-selected.value("offsetX").toInt(), -selected.value("offsetY").toInt(),
                  selected.value("width").toInt(), selected.value("height").toInt())),
            tile % 2 ? Qt::blue : Qt::green);
    }
    const double warmMs = warm.nsecsElapsed() / 1000000.0;
    QObject::disconnect(warmConnection);
    require(warmChanges == 0, "warm offset-only selections do not invalidate the preview descriptor");
    const QByteArray output = qgetenv("SPOOL_TRICKPLAY_SMOKE_OUTPUT");
    if (!output.isEmpty())
        require(first.save(QString::fromUtf8(output), "PNG"), "smoke output frame writes");
    std::cout << "trickplay fixture: old_full_sheet_decode_ms=" << baselineMs << " native_cold_response_ms=" << coldMs
              << " native_24_distinct_warm_frames_ms=" << warmMs << " old_texture_bytes=" << oldSheet.sizeInBytes()
              << " native_texture_bytes=" << firstTexture.sizeInBytes() << " output=" << output.constData() << '\n';
    // These are measured CPU response/decode times and texture byte counts,
    // not a claim that textureFactory creation measures actual GPU upload.
    const auto fastUrl = service.frame(0).value("url");
    service.setAccurateDecoding(true);
    require(service.frame(0).value("url") != fastUrl, "accuracy changes retire old decoded generations");
    auto accurateFactory = textureForSeconds(service, 0);
    auto *accurateBacking = dynamic_cast<TrickplayTextureFactory *>(accurateFactory.get());
    require(accurateBacking && accurateBacking->texture != firstBacking->texture,
        "accuracy changes do not reuse a cached fast transform");
    color(accurateFactory->image().copy(QRect(0, 0, 320, 180)), Qt::green);
    service.setAccurateDecoding(false);

    QImage redSheet(sheet.size(), QImage::Format_RGB32);
    redSheet.fill(Qt::red);
    const QByteArray secondSheet = jpeg(redSheet);
    QTcpServer server;
    require(server.listen(QHostAddress::LocalHost), "rapid-switch fixture server listens");
    QPointer<QTcpSocket> delayed;
    int secondSheetRequests = 0;
    const auto serve = [](QTcpSocket *socket, const QByteArray& bytes) {
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: "
            + QByteArray::number(bytes.size()) + "\r\nConnection: close\r\n\r\n" + bytes);
        socket->disconnectFromHost();
    };
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        while (auto *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (socket->property("answered").toBool())
                    return;
                const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                if (!request.contains("\r\n\r\n")) {
                    socket->setProperty("request", request);
                    return;
                }
                socket->setProperty("answered", true);
                if (request.startsWith("GET /sheet/1.jpg ")) {
                    if (++secondSheetRequests == 1)
                        delayed = socket;
                    else
                        serve(socket, secondSheet);
                } else
                    serve(socket, encoded);
            });
        }
    });
    info.thumbnailCount = 200;
    info.urlTemplate = QStringLiteral("http://127.0.0.1:%1/sheet/{index}.jpg").arg(server.serverPort());
    QList<bool> fetching;
    QObject::connect(&service, &TrickplayService::fetchingChanged, [&](bool active) { fetching.append(active); });
    service.setSession(info, 0);
    color(frame(service, 0), Qt::green);
    const QString delayedId = QUrl(service.frame(100).value("url").toString()).path().mid(1);
    std::unique_ptr<QQuickImageResponse> interrupted(service.requestImageResponse(delayedId));
    bool interruptedFinished = false;
    QObject::connect(interrupted.get(), &QQuickImageResponse::finished, [&] { interruptedFinished = true; });
    waitUntil([&] { return secondSheetRequests == 1; });
    require(!fetching.isEmpty() && fetching.last(), "an in-flight preview fetch is reported as network activity");
    color(frame(service, 25), Qt::blue); // CPU-cached sheet, not a cached frame.
    waitUntil([&] { return interruptedFinished; });
    require(!interrupted->errorString().isEmpty(), "returning to a cached sheet supersedes its pending fetch");
    waitUntil([&] { return !delayed || delayed->state() == QAbstractSocket::UnconnectedState; },
        "cached-sheet return must abort the stale HTTP transfer");
    require(!fetching.last(), "an aborted preview fetch ends its network activity");
    color(frame(service, 100), Qt::red);
    color(frame(service, 26), Qt::green); // The encoded cache must not be poisoned.
    require(secondSheetRequests == 2, "cancelled sheet is fetched anew, never misfiled as another sheet");

    // Image-provider jobs may reach the service after a newer selection.
    secondSheetRequests = 0;
    service.setSession(info, 0);
    color(frame(service, 0), Qt::green);
    const QString oldId = QUrl(service.frame(0).value("url").toString()).path().mid(1);
    waitUntil([&] { return secondSheetRequests == 1; });
    const QString currentId = QUrl(service.frame(100).value("url").toString()).path().mid(1);
    std::unique_ptr<QQuickImageResponse> currentResponse(service.requestImageResponse(currentId));
    std::unique_ptr<QQuickImageResponse> lateResponse(service.requestImageResponse(oldId));
    bool currentFinished = false, lateFinished = false;
    QObject::connect(currentResponse.get(), &QQuickImageResponse::finished, [&] { currentFinished = true; });
    QObject::connect(lateResponse.get(), &QQuickImageResponse::finished, [&] { lateFinished = true; });
    waitUntil([&] { return lateFinished; });
    require(!lateResponse->errorString().isEmpty(), "late provider request cannot revive an old selection");
    require(!currentFinished && delayed && delayed->state() == QAbstractSocket::ConnectedState,
        "late provider request must not cancel the current foreground transfer");
    serve(delayed, secondSheet);
    waitUntil([&] { return currentFinished; });
    require(currentResponse->errorString().isEmpty(), "latest selection completes despite late provider delivery");
    require(!fetching.last(), "a completed preview fetch ends its network activity");
    for (qsizetype n = 1; n < fetching.size(); ++n)
        require(fetching[n] != fetching[n - 1], "network activity is reported only on changes");
    std::unique_ptr<QQuickTextureFactory> currentTexture(currentResponse->textureFactory());
    require(bool(currentTexture), "latest selection delivers its texture");
    color(currentTexture->image(), Qt::red);

    info.urlTemplate = fixture(directory, "oversized.jpg", QByteArray(32 * 1024 * 1024 + 1, '\0'));
    service.setSession(info, 0);
    frame(service, 0, false);

    // Boundary cases distinguish resident delivery from clipped JPEG fallback,
    // including sheets above the former eight-megapixel cutoff.
    for (int height : { 250, 251 }) {
        TrickplayInfo boundary;
        boundary.width = 500;
        boundary.height = height;
        boundary.tileWidth = boundary.tileHeight = 10;
        boundary.thumbnailCount = 100;
        boundary.intervalMs = 1000;
        QImage large(5000, height * 10, QImage::Format_RGB32);
        large.fill(Qt::green);
        QPainter tiles(&large);
        tiles.fillRect(4500, height * 9, 500, height, Qt::blue);
        tiles.end();
        boundary.urlTemplate = fixture(directory, height == 250 ? "boundary.jpg" : "clipped.jpg", jpeg(large));
        service.setSession(boundary, 99);
        const auto last = service.frame(99);
        const auto first = service.frame(0);
        const bool resident = height == 250;
        require((last.value("url") == first.value("url")) == resident,
            "50 decimal MB boundary chooses stable sheet URLs or clipped frame URLs");
        require(last.value("sheetWidth").toInt() == (resident ? 5000 : 500)
                && last.value("sheetHeight").toInt() == (resident ? 2500 : 251),
            "50 decimal MB boundary chooses correct texture dimensions");
        color(frame(service, 99), Qt::blue);
        color(frame(service, 0), Qt::green);
    }

    info = {};
    info.width = 32;
    info.height = 18;
    info.tileWidth = info.tileHeight = info.thumbnailCount = 1;
    info.intervalMs = 1000;
    info.urlTemplate = fixture(directory, "wrong-geometry.jpg", jpeg(blue));
    service.setSession(info, 0);
    frame(service, 0, false);
    for (const QByteArray& corrupt : { QByteArray("corrupt image"), jpeg(green).first(20) }) {
        info.urlTemplate = fixture(directory, "corrupt.jpg", corrupt);
        service.setSession(info, 0);
        frame(service, 0, false);
    }
    info.urlTemplate = fixture(directory, "recovered.jpg", jpeg(green));
    service.setSession(info, 0);
    color(frame(service, 0), Qt::green);

    QTcpServer windowServer;
    require(windowServer.listen(QHostAddress::LocalHost), "directional prefetch fixture listens");
    QImage smallSheet(64, 18, QImage::Format_RGB32);
    smallSheet.fill(Qt::red);
    const QByteArray smallBytes = jpeg(smallSheet);
    int sheetRequests[4] = {};
    QList<int> order;
    QSet<int> failures;
    QPointer<QTcpSocket> speculativeSocket;
    QObject::connect(&windowServer, &QTcpServer::newConnection, &windowServer, [&] {
        while (auto *socket = windowServer.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (socket->property("answered").toBool())
                    return;
                const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                if (!request.contains("\r\n\r\n")) {
                    socket->setProperty("request", request);
                    return;
                }
                socket->setProperty("answered", true);
                bool ok = false;
                const int sheetIndex = request.split(' ').value(1).split('/').last().split('.').first().toInt(&ok);
                require(ok && sheetIndex >= 0 && sheetIndex < 4, "prefetch never requests beyond descriptor bounds");
                ++sheetRequests[sheetIndex];
                order.append(sheetIndex);
                if (failures.contains(sheetIndex)) {
                    socket->write("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    socket->disconnectFromHost();
                } else if (sheetIndex == 1)
                    speculativeSocket = socket;
                else
                    serve(socket, smallBytes);
            });
        }
    });
    info.width = 32;
    info.height = 18;
    info.tileWidth = 2;
    info.tileHeight = 1;
    info.thumbnailCount = 8;
    info.urlTemplate = QStringLiteral("http://127.0.0.1:%1/window/{index}.jpg").arg(windowServer.serverPort());
    service.setSession(info, 0);
    color(frame(service, 0), Qt::red);
    waitUntil([&] { return sheetRequests[1] == 1; }, "hover starts one forward speculative sheet");
    color(frame(service, 6), Qt::red);
    waitUntil([&] { return !speculativeSocket || speculativeSocket->state() == QAbstractSocket::UnconnectedState; },
        "latest foreground aborts a stalled speculative transfer");
    require(sheetRequests[3] == 1, "foreground reaches latest sheet while speculation is stalled");
    const auto forward = service.frame(7);
    const auto backward = service.frame(6);
    require(forward.value("url") == backward.value("url"), "direction reversal can be offset-only");
    waitUntil([&] { return sheetRequests[2] == 1; }, "offset-only reversal prefetches backward neighbour");
    // The source is consulted at admission, fetch, fetch completion and decode
    // completion. The last consultation fences the speculative decode without
    // a fixed settling delay or changing selection (which could start more work).
    const QUrl backwardUrl(QStringLiteral("http://127.0.0.1:%1/window/2.jpg").arg(windowServer.serverPort()));
    waitUntil([&] { return source.resolutionsByUrl.value(backwardUrl) >= 4; }, "backward speculative decode completes");
    require(sheetRequests[0] == 1 && sheetRequests[1] == 1 && sheetRequests[2] == 1 && sheetRequests[3] == 1,
        "speculative completion does not walk the timeline or retry abandoned neighbours");
    service.setSession(info, 0);
    color(frame(service, 0), Qt::red);
    waitUntil([&] { return sheetRequests[1] == 2; });
    service.clear();
    waitUntil([&] { return !speculativeSocket || speculativeSocket->state() == QAbstractSocket::UnconnectedState; },
        "session clear aborts speculative transfers");
    require(!service.frame(0).value("available").toBool(), "cleared prefetch cannot revive the session");
    // Metering blocks automatic work only. Local playback can also pause
    // warm-up, without throwing away the sheets a user already downloaded.
    service.setRemote();
    service.setWarmingAllowed(false);
    order.clear();
    fetching.clear();
    service.setSession(info, 0);
    color(frame(service, 6), Qt::red);
    require(order == QList<int>({ 3 }) && fetching == QList<bool>({ true, false }),
        "only the dragged sheet loads while metered and reports its network activity");
    service.setWarmingAllowed(true);
    waitUntil([&] { return order.contains(1); });
    require(fetching.last(), "automatic loading is reported to the transport");
    service.setWarmingAllowed(false);
    require(!service.fetching() && !fetching.last(), "local playback pauses background work");
    color(frame(service, 0), Qt::red);
    color(frame(service, 6), Qt::red);
    require(order == QList<int>({ 3, 0, 1 }), "pausing leaves completed sheets resident");
    service.clear();
    service.setWarmingAllowed(true);
    // Both surfaces join the same warm-up even when the request changes mid-flight.
    order.clear();
    service.setEnabled(false);
    service.setSession(info, 0);
    require(!service.available() && !service.fetching(), "a blocked remote session stays off the network");
    service.setEnabled(true);
    color(frame(service, 0), Qt::red);
    waitUntil([&] { return order.contains(1); });
    const auto requestAt = [&](double seconds) {
        const QString id = QUrl(service.frame(seconds).value("url").toString()).path().mid(1);
        return std::unique_ptr<QQuickImageResponse>(service.requestImageResponse(id));
    };
    auto joining = requestAt(2);
    auto bar = requestAt(6);
    auto page = requestAt(7);
    int delivered = 0;
    for (auto *response : { joining.get(), bar.get(), page.get() })
        QObject::connect(response, &QQuickImageResponse::finished, [&] { ++delivered; });
    // The image-provider jobs are queued. Answer the held request after
    // they have reached the service, before the next background admission.
    QMetaObject::invokeMethod(
        &service,
        [&] {
            if (speculativeSocket && speculativeSocket->state() == QAbstractSocket::ConnectedState)
                serve(speculativeSocket, smallBytes);
        },
        Qt::QueuedConnection);
    waitUntil([&] { return delivered == 3; });
    require(joining->errorString().isEmpty(), "a drag can join the sheet already on the network");
    require(bar->errorString().isEmpty() && page->errorString().isEmpty(), "both preview surfaces receive the sheet");
    waitUntil([&] { return order.contains(2) && !service.fetching(); }, "background finishes the remaining sheet");
    color(frame(service, 2), Qt::red);
    color(frame(service, 6), Qt::red);
    color(frame(service, 8), Qt::red);
    require(order == QList<int>({ 0, 1, 3, 2 }), "one request per sheet before, during and after the drag");

    order.clear();
    service.setSession(info, 2);
    waitUntil([&] { return order.contains(1); });
    auto old = requestAt(2);
    bool retired = false;
    QObject::connect(old.get(), &QQuickImageResponse::finished, [&] { retired = true; });
    failures = { 3 };
    order.clear();
    service.setSession(info, 6);
    frame(service, 6, false);
    frame(service, 6, false);
    waitUntil([&] { return retired; });
    require(!old->errorString().isEmpty() && order.count(3) == 1,
        "title change retires old work and failures stay bounded");
    waitUntil([&] { return order.contains(1); }, "one failure still warms the next sheets");
    require(order.endsWith(1) && order.contains(0), "a failed sheet does not end warming");
    failures.clear();
    serve(speculativeSocket, smallBytes);
    waitUntil([&] { return order.contains(2) && !service.fetching(); });
    TrickplayServiceTestAccess::expireRetry(service, 3);
    color(frame(service, 6), Qt::red);
    require(order.count(3) == 2, "a new drag can retry after the delay");
    service.clear();

    order.clear();
    failures = { 0, 1, 2 };
    service.setSession(info, 0);
    waitUntil([&] { return order.size() >= 3 && !service.fetching(); }, "three failed sheets stop warm-up");
    require(order == QList<int>({ 0, 1, 2 }), "three consecutive errors stop the walk");
    failures.clear();
    color(frame(service, 6), Qt::red);
    require(order == QList<int>({ 0, 1, 2, 3 }), "a drag still works after repeated failures");
    service.networkRestored();
    waitUntil([&] { return order.count(1) == 2; });
    serve(speculativeSocket, smallBytes);
    waitUntil([&] { return order.count(2) == 2 && !service.fetching(); });
    require(order.count(3) == 1, "network recovery retries failures and keeps the successful sheet");
    service.clear();
    return 0;
}
