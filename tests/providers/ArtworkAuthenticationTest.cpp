#include "ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/ArtworkService.h"
#include "app/TrickplayService.h"
#include "cache/DatabaseManager.h"
#include "common/StorageSpace.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QBuffer>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QImage>
#include <QQuickImageResponse>
#include <QQuickTextureFactory>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>

namespace {
using SpoolTests::require;
void waitUntil(const std::function<bool()>& condition, const char *message)
{
    require(SpoolTests::waitForEvent(condition), message);
}
QByteArray png(QColor color)
{
    QImage image(16, 16, QImage::Format_RGB32);
    image.fill(color);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    require(buffer.open(QIODevice::WriteOnly) && image.save(&buffer, "PNG"), "fixture image encodes");
    return bytes;
}
}

SPOOL_TEST_MAIN("artwork-authentication")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", "offscreen");
#endif
    QGuiApplication app(argc, argv);
    using namespace Spool;
    QTemporaryDir directory;
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath("credentials").toUtf8());
    const QByteArray aliceImage = png(Qt::green);
    const QByteArray bobImage = png(Qt::red);
    QTcpServer server;
    require(server.listen(QHostAddress::LocalHost), "protected image server listens");
    QTcpServer foreignServer;
    require(foreignServer.listen(QHostAddress::LocalHost), "foreign-origin sentinel listens");
    int foreignRequests = 0;
    QByteArray foreignRequest;
    QObject::connect(&foreignServer, &QTcpServer::newConnection, &foreignServer, [&] {
        while (auto *socket = foreignServer.nextPendingConnection()) {
            ++foreignRequests;
            // Answering before the request is read would leave nothing to check,
            // and closing then resets the connection, so Qt asks again.
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                foreignRequest += socket->readAll();
                if (!foreignRequest.endsWith("\r\n\r\n"))
                    return;
                socket->write("HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                socket->disconnectFromHost();
            });
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        }
    });
    int requests = 0;
    int unauthorized = 0;
    QByteArrayList artRequests;
    // Without repeats: following a redirect, Qt can send the request that was
    // redirected once more, if its HTTP thread has not let go of it yet.
    QSet<QByteArray> movedRequests;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        while (auto *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (socket->property("answered").toBool())
                    return;
                const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                if (!request.contains("\r\n\r\n")) {
                    socket->setProperty("request", request);
                    return;
                }
                socket->setProperty("answered", true);
                if (request.startsWith("GET /art/moved")) {
                    movedRequests.insert(request);
                    socket->write("HTTP/1.1 302 Found\r\nLocation: /art/target\r\n"
                                  "Cache-Control: public, max-age=86400\r\nContent-Length: 0\r\n"
                                  "Connection: close\r\n\r\n");
                    socket->disconnectFromHost();
                    return;
                }
                ++requests;
                if (request.startsWith("GET /redirect")) {
                    socket->write("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:"
                        + QByteArray::number(foreignServer.serverPort())
                        + "/steal\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    socket->disconnectFromHost();
                    return;
                }
                if (request.startsWith("GET /poster?X-Plex-Token=query-secret ")) {
                    socket->write(
                        "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nCache-Control: public, max-age=86400\r\n"
                        "Content-Length: "
                        + QByteArray::number(aliceImage.size()) + "\r\nConnection: close\r\n\r\n" + aliceImage);
                    socket->disconnectFromHost();
                    return;
                }
                if (request.startsWith("GET /art/"))
                    artRequests.append(request);
                const QByteArray normalized = request.toLower();
                const bool alice = normalized.contains("authorization: mediabrowser token=\"alice-secret\"");
                const bool bob = normalized.contains("authorization: mediabrowser token=\"bob-secret\"");
                const QByteArray bytes = alice ? aliceImage : bob ? bobImage : QByteArray();
                if (bytes.isEmpty())
                    ++unauthorized;
                socket->write(QByteArray(bytes.isEmpty() ? "HTTP/1.1 401 Unauthorized\r\n" : "HTTP/1.1 200 OK\r\n")
                    + "Content-Type: image/png\r\nCache-Control: public, max-age=86400\r\nContent-Length: "
                    + QByteArray::number(bytes.size()) + "\r\nConnection: close\r\n\r\n" + bytes);
                socket->disconnectFromHost();
            });
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        }
    });
    const QString origin = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    DatabaseManager database;
    require(database.initialize(directory.filePath("cache.sqlite")), "database opens");
    auto package = ProviderFixture::package();
    auto manifest = QJsonDocument::fromJson(package.files.value("manifest.json")).object();
    manifest.insert("capabilities", QJsonArray { "remoteTargets" });
    manifest.insert("origins", QJsonArray { origin });
    package.files["manifest.json"] = QJsonDocument(manifest).toJson();
    package.manifest = *ProviderManifest::parse(package.files.value("manifest.json"));
    package.files["logic/provider.mjs"] = R"JS(
export function createSource(config) {
    let remoteRevision = 0;
    return {
        describe: function() {
            const description = {capabilities: {remoteTargets: true}};
            if (config.artwork) description.artwork = config.artwork;
            if (config.artworkHeaders)
                description.artworkHeaders = {Authorization: 'MediaBrowser Token="' + config.token + '"'};
            return description;
        },
        remoteState: function() {
            const revision = remoteRevision++;
            const token = revision < 2 ? config.token : 'bob-secret';
            return {state:'paused', commands:['seek'], item:{id:'movie', title:'Movie'},
                preview:{width:16, height:16, columns:1, rows:1, count:1, intervalMs:1000,
                    urlTemplate:config.origin + (revision === 0 ? '/remote/{index}.png' : '/remote-alt/{index}.png'),
                    headers:{Authorization:'MediaBrowser Token="' + token + '"'}}};
        },
        resolve: function(args, host) { const result = {url: config.origin + '/video', variantId: 'edition',
            headers: {Authorization: 'MediaBrowser Token="' + config.token + '"'},
            streams: [{index: 0, type: 'Video'},
                {index: 10000, type: 'Subtitle', external: true, url: config.origin + '/subs/1.srt'},
                {index: 10001, type: 'Subtitle', external: true, url: 'https://elsewhere.invalid/2.srt'},
                {index: 2, type: 'Subtitle'}, {index: 10002, type: 'Subtitle', external: true}],
            trickplay: {width:16, height:16, columns:1, rows:1, count:1, intervalMs:1000,
                urlTemplate: config.previewUrl || config.origin + '/sheet/{index}.png'}};
            return args.itemId === 'slow' ? host.delay(50).then(function() { return result; }) : result;
        }
    };
}
)JS";
    require(ProviderPackage::install(package, directory.filePath("providers")).has_value(), "fixture installs");
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(directory.filePath("providers"));
    registry.loadModules();
    SourceHub hub(&registry);
    // A digit-only scope is a valid UUID prefix, but a bare URL hostname is
    // interpreted by Qt as an IPv4 address. Exercise that boundary every run.
    QCoro::waitFor(database.saveSettings(
        { { "providers/accounts/2", QStringLiteral(R"JSON({"accounts":[{"id":"01234567-89ab-4cde-8fab-0123456789ab",
        "module":"fixture.test","key":"alice-secret","label":"Fixture","enabled":false}]})JSON") } }));
    QCoro::waitFor(registry.restore());
    const auto add = [&](const QString& token, const QString& previewUrl = QString()) {
        const QString id = registry.finishSetup({},
            { { "module", "fixture.test" }, { "account", token }, { "label", "Fixture" },
                { "configuration",
                    QVariantMap { { "origin", origin }, { "token", token }, { "previewUrl", previewUrl } } } });
        waitUntil([&] { return registry.sourceRunning(id); }, "source activates");
        MovieItem item;
        item.id = hub.scoped(id, "movie");
        const PlaybackSession session = QCoro::waitFor(hub.playback()->resolvePlayback(item, false));
        QList<int> order;
        for (const MediaStreamInfo& stream : session.mediaStreams)
            order.append(stream.index);
        require(
            order == QList<int> { 0, 2, 10000 } && session.mediaStreams.last().deliveryUrl == origin + "/subs/1.srt",
            "subtitle files follow the file's own tracks, and only those on the stream's origin are kept");
        QString url = session.trickplay.urlTemplate;
        url.replace("{index}", "0");
        return std::pair(id, url);
    };
    auto alice = add("alice-secret");
    {
        MovieItem slow;
        slow.id = SourceHub::scoped(alice.first, QStringLiteral("slow"));
        auto outdated = hub.playback()->resolvePlayback(slow, false);
        MovieItem current;
        current.id = SourceHub::scoped(alice.first, QStringLiteral("movie"));
        const auto session = QCoro::waitFor(hub.playback()->resolvePlayback(current, false));
        bool retired = false;
        try {
            QCoro::waitFor(std::move(outdated));
        } catch (const std::exception& error) {
            retired = QByteArrayView(error.what()) == "source_changed";
        }
        QString url = session.trickplay.urlTemplate;
        url.replace("{index}", "0");
        require(retired && !hub.resolveImage(QUrl(url)).url.isEmpty(),
            "a stale same-account negotiation cannot revoke the newer playback preview");
        alice.second = std::move(url);
    }
    const auto bob = add("bob-secret");
    require(!alice.second.contains("alice-secret") && !bob.second.contains("bob-secret"),
        "preview URLs do not expose credentials to QML");
    ArtworkService artwork(directory.filePath("qml-image-cache"), 1024 * 1024, 1024 * 1024, 1, nullptr);
    artwork.setSource(&hub);
    QList<bool> fetchingTransitions;
    QObject::connect(
        &artwork, &ArtworkService::fetchingChanged, &app, [&](bool active) { fetchingTransitions.append(active); });
    int fetchNumber = 0;
    const auto fetch = [&](const QString& url, bool success) {
        ++fetchNumber;
        QElapsedTimer elapsed;
        elapsed.start();
        std::unique_ptr<QQuickImageResponse> response(
            artwork.requestImageResponse(QString::fromLatin1(QUrl::toPercentEncoding(url)), {}));
        bool finished = false;
        QObject::connect(response.get(), &QQuickImageResponse::finished, &app, [&] { finished = true; });
        // ArtworkService gives a fetch 15 s without progress and aborts it at
        // 30 s (src/app/ArtworkService.cpp, src/app/ArtworkScheduling.cpp), so
        // a slow loopback fetch on a loaded runner still finishes, and a real
        // stall ends with the service's own error below rather than a silent
        // test deadline.
        if (!SpoolTests::waitForEvent([&] { return finished; }, 35000)) {
            std::cerr << "preview " << fetchNumber << " (" << QUrl(url).scheme().toStdString()
                      << ") did not complete after " << elapsed.elapsed() << " ms requests=" << requests
                      << " unauthorized=" << unauthorized << '\n';
            std::exit(1);
        }
        if (response->errorString().isEmpty() != success)
            std::cerr << "preview request " << QUrl(url).scheme().toStdString() << " expected=" << success
                      << " error=" << response->errorString().toStdString() << " requests=" << requests
                      << " unauthorized=" << unauthorized << '\n';
        require(response->errorString().isEmpty() == success, "preview authentication result is explicit");
        if (!success)
            return QImage();
        std::unique_ptr<QQuickTextureFactory> texture(response->textureFactory());
        require(bool(texture), "authenticated preview creates a texture");
        return texture->image();
    };
    require(fetch(alice.second, true).pixelColor(8, 8) == QColor(Qt::green),
        "Alice's preview authenticates after Bob becomes active");
    require(fetch(bob.second, true).pixelColor(8, 8) == QColor(Qt::red),
        "same-URL caches cannot expose Alice's image to Bob");
    require(fetch(alice.second, true).pixelColor(8, 8) == QColor(Qt::green),
        "cached previews retain their account partition");
    require(requests == 2 && unauthorized == 0, "valid previews carry headers and reuse their own memory cache");
    require(fetchingTransitions == QList<bool> { true, false, true, false } && !artwork.fetching(),
        "network activity brackets real fetches but not a credential-partitioned memory-cache hit");
    {
        QTcpServer stalled;
        require(stalled.listen(QHostAddress::LocalHost), "stalled artwork origin listens");
        const QString root = QStringLiteral("http://127.0.0.1:%1/").arg(stalled.serverPort());
        artwork.prefetch({ root + "first.png", root + "second.png" });
        waitUntil([&] { return artwork.fetching() && stalled.hasPendingConnections(); },
            "prefetch network traffic is visible while responses are pending");
        artwork.cancelPrefetches();
        waitUntil([&] { return !artwork.fetching(); }, "aborting every prefetch releases network activity");
    }
    {
        std::unique_ptr<QQuickImageResponse> cancelled(
            artwork.requestImageResponse(QString::fromLatin1(QUrl::toPercentEncoding(alice.second)), {}));
        bool completed = false;
        QObject::connect(cancelled.get(), &QQuickImageResponse::finished, &app, [&] { completed = true; });
        cancelled->cancel();
        waitUntil([&] { return completed; }, "cancelling a queued preview still finishes the response");
        require(!cancelled->errorString().isEmpty() && requests == 2,
            "cancelled previews cannot start an authenticated request or masquerade as a decoded image");
    }
    const auto remote = QCoro::waitFor(hub.remoteState(hub.scoped(alice.first, "target"), false, "preview"));
    const auto descriptor = remote.value("preview").toMap();
    require(!descriptor.contains("headers"), "remote preview credentials never reach QML");
    QString remoteUrl = descriptor.value("urlTemplate").toString();
    remoteUrl.replace("{index}", "0");
    require(fetch(remoteUrl, true).pixelColor(8, 8) == QColor(Qt::green),
        "remote previews authenticate as their owner without selecting its local playback");
    artwork.releaseMemory(false);
    require(fetch(bob.second, true).pixelColor(8, 8) == QColor(Qt::red),
        "protected previews bypass the URL-only disk cache after memory eviction");
    TrickplayService nativeAlice(&hub, nullptr), nativeBob(&hub, nullptr);
    const auto nativeInfo = [](const QString& scoped) {
        TrickplayInfo info;
        info.width = info.height = 16;
        info.tileWidth = info.tileHeight = info.thumbnailCount = 1;
        info.intervalMs = 1000;
        info.urlTemplate = scoped;
        return info;
    };
    nativeAlice.setSession(nativeInfo(alice.second), 0);
    nativeBob.setSession(nativeInfo(bob.second), 0);
    const auto nativeFetch = [&](TrickplayService& service, bool success) {
        const QString id = QUrl(service.frame(0).value("url").toString()).path().mid(1);
        std::unique_ptr<QQuickImageResponse> response(service.requestImageResponse(id));
        bool finished = false;
        QObject::connect(response.get(), &QQuickImageResponse::finished, &app, [&] { finished = true; });
        QElapsedTimer elapsed;
        elapsed.start();
        // TrickplayService gives a frame fetch 15 s without progress and aborts
        // it at 30 s (src/app/TrickplayService.cpp), so only a hang reaches this.
        if (!SpoolTests::waitForEvent([&] { return finished; }, 35000)) {
            std::cerr << "native preview did not complete after " << elapsed.elapsed() << " ms requests=" << requests
                      << " unauthorized=" << unauthorized << '\n';
            std::exit(1);
        }
        require(response->errorString().isEmpty() == success, "native preview reports account authorization");
        if (!success)
            return QImage();
        std::unique_ptr<QQuickTextureFactory> texture(response->textureFactory());
        require(bool(texture), "native protected preview produces real frame pixels");
        return texture->image();
    };
    require(nativeFetch(nativeAlice, true).pixelColor(8, 8) == QColor(Qt::green)
            && nativeFetch(nativeBob, true).pixelColor(8, 8) == QColor(Qt::red)
            && nativeFetch(nativeAlice, true).pixelColor(8, 8) == QColor(Qt::green),
        "dedicated native frames keep same-URL credentials and decoded caches account-isolated");
    TrickplayService nativeRemote(&hub, nullptr);
    nativeRemote.setSession(nativeInfo(remoteUrl), 0);
    require(nativeFetch(nativeRemote, true).pixelColor(8, 8) == QColor(Qt::green),
        "initial remote resource produces its authenticated native frame");
    const auto changedResource = QCoro::waitFor(hub.remoteState(hub.scoped(alice.first, "target"), false, "preview"));
    QString changedUrl = changedResource.value("preview").toMap().value("urlTemplate").toString();
    changedUrl.replace("{index}", "0");
    require(changedResource.value("item") == remote.value("item") && changedUrl != remoteUrl,
        "same-item remote edition changes invalidate the scoped resource identity");
    fetch(remoteUrl, false);
    nativeFetch(nativeRemote, false);
    nativeRemote.setSession(nativeInfo(changedUrl), 0);
    require(nativeFetch(nativeRemote, true).pixelColor(8, 8) == QColor(Qt::green),
        "replacement remote resource loads rather than reusing its retired native frame");
    const auto changedAuth = QCoro::waitFor(hub.remoteState(hub.scoped(alice.first, "target"), false, "preview"));
    QString credentialUrl = changedAuth.value("preview").toMap().value("urlTemplate").toString();
    credentialUrl.replace("{index}", "0");
    require(credentialUrl != changedUrl && !credentialUrl.contains("bob-secret"),
        "header-only changes revise the opaque resource without exposing credentials");
    fetch(changedUrl, false);
    nativeFetch(nativeRemote, false);
    nativeRemote.setSession(nativeInfo(credentialUrl), 0);
    require(nativeFetch(nativeRemote, true).pixelColor(8, 8) == QColor(Qt::red),
        "same-URL remote authentication changes cannot retain previous credential-colored pixels");
    const auto unchanged = QCoro::waitFor(hub.remoteState(hub.scoped(alice.first, "target"), false, "preview"));
    require(unchanged.value("preview") == changedAuth.value("preview")
            && nativeFetch(nativeRemote, true).pixelColor(8, 8) == QColor(Qt::red),
        "unchanged remote resources preserve scoped identity and decoded cache reuse");
    remoteUrl = credentialUrl;
    hub.setVideoPreviewsEnabled(false);
    require(hub.resolveImage(QUrl(alice.second)).url.isEmpty() && hub.resolveImage(QUrl(remoteUrl)).url.isEmpty(),
        "global preview opt-out revokes local and remote protected resources already issued");
    const auto disabledRemote = QCoro::waitFor(hub.remoteState(hub.scoped(alice.first, "target"), false, "preview"));
    require(!disabledRemote.contains("preview"), "remote metadata cannot expose previews while disabled");
    hub.setVideoPreviewsEnabled(true);
    QCoro::waitFor(hub.remoteState(hub.scoped(alice.first, "target"), false, "preview"));
    const auto foreign
        = add("foreign-secret", QStringLiteral("http://127.0.0.1:%1/steal/{index}").arg(foreignServer.serverPort()));
    require(foreign.second.isEmpty(), "a provider cannot describe a preview on a foreign media origin");
    fetch(foreign.second, false);
    const auto redirected = add("redirect-secret", origin + "/redirect?index={index}");
    fetch(redirected.second, false);
    registry.removeAccount(alice.first);
    waitUntil(
        [&] { return hub.source(alice.first) == nullptr; }, "account removal completes before reusing its preview URL");
    fetch(alice.second, false);
    fetch(remoteUrl, false);
    nativeFetch(nativeAlice, false);
    nativeFetch(nativeRemote, false);
    require(requests == 10 && foreignRequests == 0,
        "foreign origins, redirects and removed accounts cannot receive credentials or cached previews");
    // A server that takes its token in the address: the poster comes back
    // from disk without a second request, and no cache file holds the token.
    const QString poster = origin + QStringLiteral("/poster?X-Plex-Token=query-secret");
    require(fetch(poster, true).pixelColor(8, 8) == QColor(Qt::green), "a poster loads with its token in the address");
    artwork.releaseMemory(false);
    require(fetch(poster, true).pixelColor(8, 8) == QColor(Qt::green) && requests == 11,
        "the poster is read from disk after memory eviction");
    int cacheFiles = 0;
    QDirIterator files(directory.filePath("qml-image-cache"), QDir::Files, QDirIterator::Subdirectories);
    while (files.hasNext()) {
        QFile file(files.next());
        require(file.open(QIODevice::ReadOnly), "a cache file opens");
        require(!file.readAll().contains("query-secret"), "no cache file holds a sign-in token");
        ++cacheFiles;
    }
    require(cacheFiles > 0, "the poster is on disk");

    // Library pictures of a source that sends its token as a header.
    const auto library = [&](const QString& token, const QString& artworkTemplate, bool withHeaders) {
        const QString id = registry.finishSetup({},
            { { "module", "fixture.test" }, { "account", token + artworkTemplate }, { "label", "Fixture" },
                { "configuration",
                    QVariantMap { { "origin", origin }, { "token", token }, { "artwork", artworkTemplate },
                        { "artworkHeaders", withHeaders } } } });
        waitUntil([&] { return registry.sourceRunning(id); }, "a library source activates");
        return id;
    };
    const auto picture = [&](const QString& account, const QString& item) {
        return hub.imageUrl({ hub.scoped(account, item), QStringLiteral("tag"), QStringLiteral("Primary"), 200 });
    };
    const QString pictures = origin + QStringLiteral("/art/{itemId}?w={width}");
    const QString plain = library("plain-secret", pictures, false);
    require(picture(plain, "film") == origin + "/art/film?w=200",
        "without artworkHeaders a picture keeps the address the template gives");
    fetch(picture(plain, "film"), false);
    require(artRequests.size() == 1 && !artRequests[0].toLower().contains("authorization"),
        "and is asked for without a header");
    const QString elsewhere = library(
        "elsewhere-secret", QStringLiteral("http://127.0.0.1:%1/art/{itemId}").arg(foreignServer.serverPort()), true);
    fetch(picture(elsewhere, "film"), false);
    require(!picture(elsewhere, "film").startsWith("spool-artwork") && foreignRequests == 1
            && foreignRequest.startsWith("GET /art/film HTTP/1.1\r\n")
            && !foreignRequest.toLower().contains("authorization") && !foreignRequest.contains("elsewhere-secret"),
        "another origin's pictures never get the account's headers");

    artRequests.clear();
    const QString ours = library("alice-secret", pictures, true);
    const QString theirs = library("bob-secret", pictures, true);
    const auto shows = [&](const QString& account, const QString& item, QColor color) {
        return fetch(picture(account, item), true).pixelColor(8, 8) == color;
    };
    require(!picture(ours, "film").contains("secret"), "a picture's address does not hold the token");
    require(shows(ours, "film", Qt::green) && shows(theirs, "film", Qt::red) && artRequests.size() == 2,
        "one address shows each account its own picture");
    require(artRequests[0].startsWith("GET /art/film?w=200 HTTP/1.1\r\n"),
        "the server sees the address as the template gives it");
    artwork.releaseMemory(false);
    require(shows(ours, "film", Qt::green) && shows(theirs, "film", Qt::red) && artRequests.size() == 2,
        "both come back from disk, each to its own account");

    // The server can see a request before the service says it is fetching, so
    // only a fetch that was seen to start and end is over.
    const auto fetchAhead = [&](const QString& url, const char *message) {
        const auto seen = fetchingTransitions.size();
        artwork.prefetch({ url });
        waitUntil([&] { return fetchingTransitions.size() == seen + 2; }, message);
    };
    fetchAhead(picture(ours, "ahead"), "a picture is fetched ahead");
    require(artRequests.size() == 3, "and asked for once");
    artwork.releaseMemory(false);
    require(shows(ours, "ahead", Qt::green) && artRequests.size() == 3, "and kept with its headers");

    // Qt keeps the redirect and its target too: both belong to the account.
    require(shows(ours, "moved", Qt::green) && movedRequests.size() == 1 && artRequests.size() == 4,
        "a picture may move within its origin");
    artwork.releaseMemory(false);
    require(shows(theirs, "moved", Qt::red) && movedRequests.size() == 2 && artRequests.size() == 5,
        "a moved picture never crosses accounts");
    fetch(origin + "/art/target", false);
    fetch(picture(plain, "film"), false);
    require(artRequests.size() == 7, "nor reaches a request without the headers");

    // QML can spell a picture's resource itself. It must not be able to put an
    // address in one: the headers would go wherever it liked on the server.
    const QString resource
        = QStringLiteral("spool-artwork://account-") + hub.scoped(ours, "film").left(8) + QStringLiteral("/image/");
    require(picture(ours, "film").startsWith(resource), "a protected picture names its account");
    const int asked = requests;
    for (const QString& address : { origin + "/private/never-from-the-template", origin + "/art/film?w=200" })
        fetch(resource
                + QString::fromLatin1(
                    address.toUtf8().toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals)),
            false);
    require(requests == asked, "an address QML made up is never asked for with the account's headers");
    for (const QString& climbing : { QStringLiteral(".."), QStringLiteral("../private/film") })
        require(picture(ours, climbing).startsWith(origin + "/art/.."),
            "an ID that climbs out of the template's path gets no headers");

    // Nor can a source's own address claim to be a picture kept for an account.
    const QString mark = QLatin1Char('#')
        + StorageSpace::DiskCachePartition::fingerprint("Authorization: MediaBrowser Token=\"alice-secret\"\n");
    artRequests.clear();
    fetchAhead(origin + "/art/unseen" + mark, "a marked address is fetched ahead");
    fetch(origin + "/art/film?w=200" + mark, false);
    require(artRequests.size() == 2 && !artRequests.join().toLower().contains("authorization"),
        "a marked address reads no account's pictures and gets no account's headers");

    QDirIterator kept(directory.filePath("qml-image-cache"), QDir::Files, QDirIterator::Subdirectories);
    while (kept.hasNext()) {
        QFile file(kept.next());
        require(file.open(QIODevice::ReadOnly), "a cache file opens");
        const QByteArray bytes = file.readAll();
        require(!bytes.contains("alice-secret") && !bytes.contains("bob-secret"), "no cache file holds a header");
    }
    return 0;
}
