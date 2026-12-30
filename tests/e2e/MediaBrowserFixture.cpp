#include "MediaBrowserFixture.h"

#include <QBuffer>
#include <QByteArrayView>
#include <QColor>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkProxy>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QWebSocket>
#include <memory>
#include <utility>

namespace AppJourney {
namespace {
    const QString userId = QStringLiteral("journey-user");
    const QString movieId = QStringLiteral("journey-movie");
    const QString episodeId = QStringLiteral("journey-episode");
    const QString multiEpisodeId = QStringLiteral("journey-multi-episode");
    const QString multiEpisodeNextId = QStringLiteral("journey-multi-episode-next");
    const QByteArray token = "journey-loopback-token";
    const QByteArray authorizationToken = "Token=\"" + token + '"';
    void respond(QTcpSocket *socket, int status, QByteArray bytes, const QByteArray& type = "application/json",
        QByteArray extra = {}, bool head = false)
    {
        QByteArray header = "HTTP/1.1 " + QByteArray::number(status)
            + " Fixture\r\nConnection: close\r\n"
              "Cache-Control: no-store\r\nContent-Type: "
            + type + "\r\nContent-Length: " + QByteArray::number(bytes.size()) + "\r\n" + extra + "\r\n";
        socket->write(header);
        if (!head)
            socket->write(bytes);
        socket->disconnectFromHost();
    }
}

MediaBrowserFixture::MediaBrowserFixture(QByteArray bytes, Flavour flavour)
    : flavour(flavour)
    , webSockets(QStringLiteral("Journey Server"), QWebSocketServer::NonSecureMode)
    , media(std::move(bytes))
{
    QImage poster(240, 360, QImage::Format_RGB32);
    poster.fill(QColor(245, 150, 20));
    for (int y = 180; y < 360; ++y)
        for (int x = 0; x < 240; ++x)
            poster.setPixelColor(x, y, QColor(180, 20, 200));
    QBuffer buffer(&artwork);
    buffer.open(QIODevice::WriteOnly);
    poster.save(&buffer, "PNG");
    server.setProxy(QNetworkProxy::NoProxy);
    QObject::connect(&server, &QTcpServer::newConnection, &server, [this] { accept(); });
    webSockets.setMaxPendingConnections(8);
    QObject::connect(&webSockets, &QWebSocketServer::newConnection, &webSockets, [this] {
        while (auto *socket = webSockets.nextPendingConnection()) {
            socket->setParent(&webSockets);
            QObject::connect(socket, &QWebSocket::disconnected, socket, &QObject::deleteLater);
            eventSockets.append(socket);
        }
    });
    server.listen(QHostAddress::LocalHost, 0);
}
QString MediaBrowserFixture::origin() const
{
    return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
}
void MediaBrowserFixture::setMedia(QByteArray bytes, const QJsonObject& codec)
{
    media = std::move(bytes);
    for (auto field = codec.begin(); field != codec.end(); ++field)
        video.insert(field.key(), field.value());
}
QJsonObject MediaBrowserFixture::source() const
{
    return { { "Id", "journey-source" }, { "Name", "Original" }, { "Container", "mkv" }, { "Protocol", "File" },
        { "VideoType", "VideoFile" }, { "RunTimeTicks", 900000000 }, { "Size", media.size() }, { "Bitrate", 128000 },
        { "SupportsDirectPlay", true }, { "SupportsDirectStream", true }, { "SupportsTranscoding", false },
        { "MediaStreams", QJsonArray { video } } };
}
QJsonObject MediaBrowserFixture::movie() const
{
    return QJsonObject { { "Id", movieId }, { "Name", "Journey Film" }, { "SortName", "Journey Film" },
        { "Type", "Movie" }, { "MediaType", "Video" }, { "IsFolder", false }, { "LocationType", "FileSystem" },
        { "RunTimeTicks", 900000000 }, { "ProductionYear", 2026 },
        { "Overview", "A finite red then green picture above a blue lower half." },
        { "Genres", QJsonArray { "Journey Genre" } }, { "ImageTags", QJsonObject { { "Primary", "journey-poster" } } },
        { "UserData", QJsonObject { { "PlaybackPositionTicks", 0 }, { "Played", false } } },
        { "MediaSources", QJsonArray { source() } } };
}
QJsonObject MediaBrowserFixture::episode() const
{
    // Let immediate refreshes race the stop, but converge before the app's
    // two-second reconciliation window closes. Held requests keep their snapshot.
    const auto ticks
        = episodeStopClock.isValid() && episodeStopClock.elapsed() < 1000 ? previousEpisodeTicks : stoppedEpisodeTicks;
    return QJsonObject { { "Id", episodeId }, { "Name", "Journey Episode" }, { "SortName", "Journey Series" },
        { "Type", "Episode" }, { "MediaType", "Video" }, { "IsFolder", false }, { "LocationType", "FileSystem" },
        { "RunTimeTicks", 900000000 }, { "ProductionYear", 2026 },
        { "Overview", "An immutable episode with finite red then green media above a blue lower half." },
        { "ImageTags", QJsonObject { { "Primary", "journey-poster" } } },
        { "UserData", QJsonObject { { "PlaybackPositionTicks", ticks }, { "Played", false } } },
        { "SeriesId", "journey-series" }, { "SeriesName", "Journey Series" }, { "SeasonId", "journey-season" },
        { "ParentIndexNumber", 1 }, { "IndexNumber", 1 }, { "MediaSources", QJsonArray { source() } } };
}
QJsonObject MediaBrowserFixture::multiEpisode() const
{
    return QJsonObject { { "Id", multiEpisodeId }, { "Name", "The Doorway (1) / The Doorway (2)" },
        { "SortName", "Multi Series 01" }, { "Type", "Episode" }, { "MediaType", "Video" }, { "IsFolder", false },
        { "LocationType", "FileSystem" }, { "RunTimeTicks", 1800000000 }, { "ProductionYear", 2026 },
        { "Overview", "A double-length premiere spanning episodes one and two." },
        { "ImageTags", QJsonObject { { "Primary", "journey-poster" } } },
        { "UserData",
            QJsonObject { { "PlaybackPositionTicks", 0 }, { "Played", playedItems.contains(multiEpisodeId) } } },
        { "SeriesId", "journey-multi-series" }, { "SeriesName", "Multi Series" },
        { "SeasonId", "journey-multi-season" }, { "ParentIndexNumber", 1 }, { "IndexNumber", 1 },
        { "IndexNumberEnd", 2 }, { "MediaSources", QJsonArray { source() } } };
}
QJsonObject MediaBrowserFixture::multiEpisodeNext() const
{
    return QJsonObject { { "Id", multiEpisodeNextId }, { "Name", "Aftermath" }, { "SortName", "Multi Series 03" },
        { "Type", "Episode" }, { "MediaType", "Video" }, { "IsFolder", false }, { "LocationType", "FileSystem" },
        { "RunTimeTicks", 900000000 }, { "ProductionYear", 2026 },
        { "Overview", "The first episode after the double premiere." },
        { "ImageTags", QJsonObject { { "Primary", "journey-poster" } } },
        { "UserData",
            QJsonObject { { "PlaybackPositionTicks", 0 }, { "Played", playedItems.contains(multiEpisodeNextId) } } },
        { "SeriesId", "journey-multi-series" }, { "SeriesName", "Multi Series" },
        { "SeasonId", "journey-multi-season" }, { "ParentIndexNumber", 1 }, { "IndexNumber", 3 },
        { "MediaSources", QJsonArray { source() } } };
}
void MediaBrowserFixture::releaseEpisodeDetails()
{
    episodeDetailsHeld = false;
    if (heldDetailsClock.isValid())
        releasedDetailsHeldMs = heldDetailsClock.elapsed();
    heldDetailsClock.invalidate();
    for (const auto& [socket, snapshot] : std::exchange(pendingDetails, decltype(pendingDetails) {})) {
        if (!socket || socket->state() != QAbstractSocket::ConnectedState)
            continue;
        socket->setProperty("heldDetails", false);
        respond(socket, 200, snapshot);
        ++detailResponses;
        ++episodeDetailResponses;
        ++releasedEpisodeDetails;
    }
}
void MediaBrowserFixture::setLibraryBrowseHeld(bool held)
{
    libraryBrowseHeld = held;
    if (!held) {
        for (const auto& [socket, snapshot] : std::exchange(pendingBrowse, decltype(pendingBrowse) {})) {
            if (socket) {
                socket->setProperty("heldBrowse", false);
                respond(socket, 200, snapshot);
            }
        }
    }
}
bool MediaBrowserFixture::sendLibraryChanged()
{
    return sendEvent({ { "MessageType", "LibraryChanged" }, { "Data", QJsonObject {} } });
}
bool MediaBrowserFixture::sendRemotePlay(qint64 positionTicks)
{
    const QJsonObject message { { "MessageType", "Play" },
        { "Data",
            QJsonObject { { "ItemIds", QJsonArray { episodeId } }, { "StartIndex", 0 },
                { "StartPositionTicks", positionTicks }, { "PlayCommand", "PlayNow" } } } };
    return sendEvent(message);
}
bool MediaBrowserFixture::sendEvent(const QJsonObject& message)
{
    const QString encoded = QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact));
    bool sent = false;
    for (const auto& socket : std::as_const(eventSockets)) {
        if (socket && socket->state() == QAbstractSocket::ConnectedState) {
            sent = socket->sendTextMessage(encoded) > 0 || sent;
        }
    }
    return sent;
}
void MediaBrowserFixture::accept()
{
    while (auto *socket = server.nextPendingConnection()) {
        // A refused request on a connection accepted before the cutoff was in
        // flight across it, not started by the offline path.
        socket->setProperty("connectedOnline", newRequestsAvailable);
        auto pending = std::make_shared<QByteArray>();
        QObject::connect(socket, &QTcpSocket::disconnected, socket, [this, socket] {
            if (socket->property("heldDetails").toBool())
                ++abandonedEpisodeDetails;
            socket->deleteLater();
        });
        QTimer::singleShot(10000, socket, [socket] {
            if (!socket->property("websocket").toBool() && !socket->property("heldDetails").toBool())
                socket->abort();
        });
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket, pending] {
            if (socket->property("handled").toBool())
                return;
            if (pending->isEmpty() && upgradeWebSocket(socket))
                return;
            *pending += socket->readAll();
            if (pending->size() > 1024 * 1024) {
                unexpected.append("oversized fixture request");
                socket->abort();
                return;
            }
            const qsizetype end = pending->indexOf("\r\n\r\n");
            if (end < 0 || socket->property("handled").toBool())
                return;
            qint64 length = 0;
            for (const auto& line : pending->left(end).split('\n')) {
                if (line.toLower().startsWith("content-length:"))
                    length = line.mid(line.indexOf(':') + 1).trimmed().toLongLong();
            }
            if (length < 0 || length > 1024 * 1024) {
                unexpected.append("invalid fixture content length");
                socket->abort();
                return;
            }
            if (pending->size() < end + 4 + length)
                return;
            socket->setProperty("handled", true);
            handle(socket, pending->left(end), pending->mid(end + 4, length));
        });
    }
}
bool MediaBrowserFixture::upgradeWebSocket(QTcpSocket *socket)
{
    const QByteArray socketPath = emby() ? "/embywebsocket" : "/socket";
    const QByteArray start = "GET " + socketPath;
    const QByteArray prefix = socket->peek(start.size());
    if (prefix.size() < start.size() && QByteArrayView(start).startsWith(prefix))
        return true; // Preserve fragmented upgrade bytes for Qt's parser.
    if (!prefix.startsWith(start))
        return false;
    const QByteArray bytes = socket->peek(64 * 1024 + 1);
    const qsizetype end = bytes.indexOf("\r\n\r\n");
    if (end < 0) {
        if (bytes.size() > 64 * 1024) {
            unexpected.append("oversized websocket handshake");
            socket->setProperty("handled", true);
            respond(socket, 400, "{}");
        }
        return true;
    }
    const auto request = bytes.left(bytes.indexOf("\r\n")).split(' ');
    if (request.size() != 3 || QUrl::fromEncoded(request[1]).path() != QLatin1String(socketPath))
        return false;
    socket->setProperty("handled", true);
    bool authenticated
        = QUrlQuery(QUrl::fromEncoded(request[1])).queryItemValue("api_key") == QString::fromLatin1(token);
    // Emby finds a socket's session from its URL only; headers do not count.
    for (const auto& line : bytes.left(end).split('\n'))
        if (!emby() && line.toLower().startsWith("authorization:"))
            authenticated = authenticated || line.contains(authorizationToken);
    if (!authenticated && emby()) {
        // Emby cannot pair such a socket with a session, so it would never
        // carry an event; refusing it tells the provider the same, sooner.
        ++unboundSockets;
        respond(socket, 401, "{}");
        return true;
    }
    if (!authenticated) {
        unexpected.append("missing authenticated websocket handshake");
        respond(socket, 401, "{}");
        return true;
    }
    ++authenticatedRequests;
    if (!newRequestsAvailable) {
        ++offlineSocketRequests;
        refuseOffline(socket, "GET", QUrl::fromEncoded(request[1]));
        return true;
    }
    socket->setProperty("websocket", true);
    // Hand off unread bytes, not a reconstructed or echoed handshake.
    QObject::disconnect(socket, nullptr, socket, nullptr);
    webSockets.handleConnection(socket);
    return true;
}
QString MediaBrowserFixture::redactedOfflineTarget(const QUrl& url)
{
    QString path = url.path();
    if (path.startsWith(QLatin1String("/Users/"))) {
        const qsizetype nextSlash = path.indexOf(QLatin1Char('/'), 7);
        const QString segment = nextSlash < 0 ? path.mid(7) : path.mid(7, nextSlash - 7);
        if (!segment.isEmpty() && segment != QLatin1String("Public")
            && segment != QLatin1String("AuthenticateByName")) {
            path = QStringLiteral("/Users/<redacted>") + (nextSlash < 0 ? QString() : path.mid(nextSlash));
        }
    }
    const QUrlQuery query(url);
    if (query.isEmpty())
        return path;
    const auto sensitiveKey = [](const QString& key) {
        QString compact = key.toLower();
        compact.remove(QLatin1Char('_'));
        compact.remove(QLatin1Char('-'));
        return compact == QLatin1String("apikey") || compact == QLatin1String("key")
            || compact.contains(QLatin1String("token")) || compact.contains(QLatin1String("secret"))
            || compact.contains(QLatin1String("password")) || compact.contains(QLatin1String("auth"))
            || compact.contains(QLatin1String("cookie")) || compact == QLatin1String("userid")
            || compact == QLatin1String("user") || compact.endsWith(QLatin1String("userid"))
            || compact == QLatin1String("deviceid") || compact == QLatin1String("device")
            || compact.endsWith(QLatin1String("deviceid")) || compact.contains(QLatin1String("clientidentifier"));
    };
    QStringList parts;
    const auto items = query.queryItems(QUrl::FullyDecoded);
    parts.reserve(items.size());
    for (const auto& [key, value] : items) {
        const bool redact = sensitiveKey(key) || value.contains(QLatin1String("://"))
            || value == QString::fromLatin1(token) || value == userId;
        parts.append(key + QLatin1Char('=') + (redact ? QStringLiteral("<redacted>") : value));
    }
    return path + QLatin1Char('?') + parts.join(QLatin1Char('&'));
}
void MediaBrowserFixture::refuseOffline(QTcpSocket *socket, const QByteArray& method, const QUrl& url)
{
    offlineRequests.append(QStringLiteral("%1 %2 at +%3 ms%4")
            .arg(QString::fromLatin1(method), redactedOfflineTarget(url))
            .arg(offlineClock.elapsed())
            .arg(socket->property("connectedOnline").toBool() ? QStringLiteral(", connected before the cutoff")
                                                              : QString()));
    respond(socket, 503, "{}");
}
void MediaBrowserFixture::handle(QTcpSocket *socket, const QByteArray& header, const QByteArray& body)
{
    const auto request = header.left(header.indexOf("\r\n")).split(' ');
    if (request.size() != 3) {
        unexpected.append("invalid HTTP request");
        respond(socket, 400, "{}");
        return;
    }
    const QByteArray method = request[0];
    const QUrl url = QUrl::fromEncoded(request[1]);
    QString path = url.path();
    // Emby serves the same API under /emby.
    if (emby() && path.startsWith(QLatin1String("/emby/")))
        path = path.mid(5);
    const QUrlQuery query(url);
    const auto json = [&](const QJsonValue& value, int status = 200) {
        const QByteArray encoded = value.isObject() ? QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact)
            : value.isArray()                       ? QJsonDocument(value.toArray()).toJson(QJsonDocument::Compact)
            : value.isBool()                        ? (value.toBool() ? QByteArray("true") : QByteArray("false"))
                                                    : QByteArray("{}");
        respond(socket, status, encoded);
    };
    if (method == "GET" && (path == "/official.json" || path == "/index.json")) {
        json(QJsonObject { { "providers", QJsonArray {} } });
        return;
    }
    if (method == "GET" && path == "/System/Info/Public") {
        if (emby())
            json(QJsonObject { { "Id", "journey-server" }, { "ServerName", "Journey Server" },
                { "Version", "4.10.2.0" }, { "ProductName", "Emby Server" } });
        else
            json(QJsonObject {
                { "Id", "journey-server" }, { "ServerName", "Journey Server" }, { "Version", "10.10.0" } });
        return;
    }
    if (method == "GET" && path == "/Users/Public") {
        json(QJsonArray {});
        return;
    }
    if (method == "GET" && path == "/QuickConnect/Enabled") {
        json(false);
        return;
    }
    if (method == "POST" && path == "/Users/AuthenticateByName") {
        const auto credentials = QJsonDocument::fromJson(body).object();
        if (credentials["Username"] != "journey" || credentials["Pw"] != "journey-password") {
            ++rejectedLogins;
            json(QJsonObject {}, 401);
        } else {
            ++successfulLogins;
            json(QJsonObject { { "AccessToken", QString::fromLatin1(token) }, { "ServerId", "journey-server" },
                { "User", QJsonObject { { "Id", userId }, { "Name", "Journey Viewer" } } } });
        }
        return;
    }
    // Jellyfin's tag-addressed artwork endpoint is public; library and media
    // endpoints below still require the actual signed-in token.
    if (method == "GET"
        && (path == "/Items/" + movieId + "/Images/Primary" || path == "/Items/" + episodeId + "/Images/Primary")
        && query.queryItemValue("tag") == "journey-poster") {
        respond(socket, 200, artwork, "image/png");
        return;
    }
    bool authenticated = false;
    bool credentials = false;
    QByteArray range;
    for (const auto& line : header.split('\n')) {
        if (line.toLower().startsWith("x-emby-token:") || line.toLower().startsWith("authorization:"))
            credentials = true;
        if (emby() && line.toLower().startsWith("x-emby-token:"))
            authenticated = line.mid(line.indexOf(':') + 1).trimmed() == token;
        if (!emby() && line.toLower().startsWith("authorization:"))
            authenticated = line.contains(authorizationToken);
        if (line.toLower().startsWith("range:"))
            range = line.mid(line.indexOf(':') + 1).trimmed();
    }
    // The player's connection ahead of a play: a server answers this for
    // anyone. With the account's credentials on it, it stays a request the
    // journey did not expect.
    if (method == "HEAD" && path == "/" && !credentials && !url.hasQuery()) {
        ++connectionsAhead;
        respond(socket, newRequestsAvailable ? 200 : 503, {}, "text/html", {}, true);
        return;
    }
    if (!authenticated) {
        unexpected.append("missing authenticated request at " + path);
        json(QJsonObject {}, 401);
        return;
    }
    ++authenticatedRequests;
    // Jellyfin's current routes name the user with userId. Its hidden
    // /Users/{id}/... aliases are refused, as a later server may drop them;
    // Emby has only that form. Both reach the one table below.
    if (!emby()) {
        const QString user = "/Users/" + userId;
        if (path.startsWith(user + '/')) {
            unexpected.append("hidden Jellyfin alias " + QString::fromLatin1(method) + path.mid(user.size()));
            json(QJsonObject {}, 404);
            return;
        }
        if (path == "/UserViews")
            path = user + "/Views";
        else if (path == "/UserItems/Resume" || path == "/Items/Latest")
            path = user + "/Items/" + path.section('/', -1);
        else if (path.startsWith("/UserPlayedItems/") || path.startsWith("/UserFavoriteItems/"))
            path = user + '/' + path.section('/', 1, 1).mid(4) + '/' + path.section('/', 2);
        else if (method == "GET" && path.startsWith("/Items/") && path.count('/') == 2 && path != "/Items/Filters")
            path = user + path;
    }
    if (method == "POST"
        && (path == "/Items/" + movieId + "/PlaybackInfo" || path == "/Items/" + episodeId + "/PlaybackInfo"))
        ++playbackNegotiations;
    if ((method == "GET" || method == "HEAD")
        && (path == "/Videos/" + movieId + "/stream" || path == "/Videos/" + episodeId + "/stream"))
        ++mediaRequests;
    if (!newRequestsAvailable) {
        if (path.startsWith("/Sessions/Playing"))
            ++offlineProgressRequests;
        if (path.startsWith("/DisplayPreferences/") || path == "/Users/" + userId)
            ++offlinePreferenceRequests;
        refuseOffline(socket, method, url);
        return;
    }
    if (path == "/socket" || path == "/embywebsocket") {
        respond(socket, 400, "{}"); // A socket request must be a real RFC6455 upgrade.
        return;
    }
    if (method == "GET" && path == "/Playback/BitrateTest") {
        // Jellyfin MediaInfoController.GetBitrateTestBytes: authenticated
        // octet-stream response, size defaults to 102400 and is 1..100000000.
        qint64 size = 102400;
        for (const auto& item : query.queryItems()) {
            if (item.first.compare("size", Qt::CaseInsensitive) != 0)
                continue;
            bool valid = false;
            size = item.second.toLongLong(&valid);
            if (!valid)
                size = 0;
            break;
        }
        if (size < 1 || size > 100000000) {
            json(QJsonObject {}, 400);
            return;
        }
        respond(socket, 200, QByteArray(size, '\0'), "application/octet-stream");
        return;
    }
    if (method == "GET" && path == "/Users/" + userId + "/Views") {
        ++authenticatedViews;
        if (!libraryListingAvailable) {
            json(QJsonObject {}, 503);
            return;
        }
        json(QJsonObject { { "Items",
                               QJsonArray { QJsonObject { { "Id", "journey-library" }, { "Name", "Journey Library" },
                                   { "CollectionType", "movies" } } } },
            { "TotalRecordCount", 1 } });
    } else if (method == "GET" && (path == "/Items" || path == "/Users/" + userId + "/Items")) {
        const bool libraryBrowse = query.queryItemValue("ParentId") == "journey-library";
        if (libraryBrowse)
            ++authenticatedBrowse;
        const bool genreBrowse = query.queryItemValue("Genres", QUrl::FullyDecoded) == "Journey Genre";
        bool playedOnly = false;
        for (const auto& parameter : query.queryItems()) {
            if (parameter.first.compare("filters", Qt::CaseInsensitive) == 0)
                playedOnly = parameter.second.split(',').contains("IsPlayed");
        }
        if (libraryBrowse && playedOnly)
            ++playedFilterRequests;
        const QStringList ids = query.queryItemValue("Ids").split(',', Qt::SkipEmptyParts);
        QJsonArray items;
        // Both immutable catalogue items are unplayed. Filtering is a server
        // response contract; selection, empty-state and focus remain app logic.
        if (!playedOnly && (ids.isEmpty() || ids.contains(movieId)))
            items.append(movie());
        if (!playedOnly && !genreBrowse && (ids.isEmpty() || ids.contains(episodeId)))
            items.append(episode());
        const auto total = items.size();
        const int offset = std::max(0, query.queryItemValue("StartIndex").toInt());
        bool limitPresent = false;
        const int requested = query.queryItemValue("Limit").toInt(&limitPresent);
        const auto limit = limitPresent ? std::max(0, requested) : total;
        QJsonArray page;
        for (qsizetype index = offset; index < total && page.size() < limit; ++index)
            page.append(items.at(index));
        const QJsonObject result { { "Items", page }, { "TotalRecordCount", total }, { "StartIndex", offset } };
        if (libraryBrowse && libraryBrowseHeld) {
            socket->setProperty("heldBrowse", true);
            pendingBrowse.append({ socket, QJsonDocument(result).toJson(QJsonDocument::Compact) });
        } else {
            json(result);
        }
    } else if (method == "GET"
        && (path == "/Users/" + userId + "/Items/" + movieId || path == "/Users/" + userId + "/Items/" + episodeId
            || path == "/Users/" + userId + "/Items/" + multiEpisodeId
            || path == "/Users/" + userId + "/Items/" + multiEpisodeNextId)) {
        ++detailRequests;
        const bool episodeRequest = path == "/Users/" + userId + "/Items/" + episodeId;
        if (episodeRequest)
            ++episodeDetailRequests;
        const QJsonObject item = episodeRequest                           ? episode()
            : path == "/Users/" + userId + "/Items/" + multiEpisodeId     ? multiEpisode()
            : path == "/Users/" + userId + "/Items/" + multiEpisodeNextId ? multiEpisodeNext()
                                                                          : movie();
        if (episodeRequest && episodeDetailsHeld) {
            socket->setProperty("heldDetails", true);
            if (pendingDetails.isEmpty())
                heldDetailsClock.start();
            pendingDetails.append({ socket, QJsonDocument(item).toJson(QJsonDocument::Compact) });
        } else {
            json(item);
            ++detailResponses;
            if (episodeRequest)
                ++episodeDetailResponses;
        }
    } else if (method == "GET" && path == "/Users/" + userId + "/Items/journey-series") {
        // A saved episode keeps the year and description of its series.
        json(QJsonObject { { "Id", "journey-series" }, { "Name", "Journey Series" }, { "Type", "Series" },
            { "ProductionYear", 2020 }, { "Overview", "A series for the journey." } });
    } else if (method == "GET" && path == "/Shows/journey-series/Episodes") {
        ++episodeRequests;
        json(QJsonObject { { "Items", QJsonArray { episode() } }, { "TotalRecordCount", 1 } });
    } else if (method == "GET" && path == "/Shows/journey-multi-series/Episodes") {
        ++episodeRequests;
        json(QJsonObject { { "Items", QJsonArray { multiEpisode(), multiEpisodeNext() } }, { "TotalRecordCount", 2 } });
    } else if (method == "GET" && path == "/Shows/journey-series/Seasons") {
        json(QJsonObject { { "Items",
                               QJsonArray { QJsonObject { { "Id", "journey-season" }, { "Name", "Season 1" },
                                   { "Type", "Season" }, { "SeriesId", "journey-series" }, { "IndexNumber", 1 } } } },
            { "TotalRecordCount", 1 } });
    } else if (method == "GET" && path == "/Items/" + movieId + "/Similar") {
        json(QJsonObject { { "Items", QJsonArray { episode() } }, { "TotalRecordCount", 1 } });
    } else if (method == "GET" && path == "/Users/" + userId + "/Items/Latest") {
        json(QJsonArray { movie(), episode() });
    } else if (method == "GET"
        && (path == "/Users/" + userId + "/Items/Resume" || path == "/Shows/NextUp"
            || path == "/MediaSegments/" + movieId
            || path == "/MediaSegments/" + episodeId
            // Jellyfin keeps skip markers for each version of a title.
            || path == "/MediaSegments/journey-source" || path == "/Videos/journey-source/AdditionalParts"
            || path == "/Items/" + episodeId + "/Similar" || path == "/Items/" + movieId + "/LocalTrailers"
            || path == "/Items/" + movieId + "/SpecialFeatures" || path == "/Items/" + episodeId + "/LocalTrailers"
            || path == "/Items/" + episodeId + "/SpecialFeatures")) {
        json(QJsonObject { { "Items", QJsonArray {} }, { "TotalRecordCount", 0 } });
    } else if (emby() && method == "GET"
        && (path == "/Users/" + userId + "/Items/" + movieId + "/LocalTrailers"
            || path == "/Users/" + userId + "/Items/" + movieId + "/SpecialFeatures"
            || path == "/Users/" + userId + "/Items/" + episodeId + "/LocalTrailers"
            || path == "/Users/" + userId + "/Items/" + episodeId + "/SpecialFeatures")) {
        // Emby serves trailers and extras per user, as bare arrays.
        json(QJsonArray {});
    } else if (method == "GET" && path == "/Items/Filters") {
        json(QJsonObject { { "Genres", QJsonArray {} }, { "Years", QJsonArray {} } });
    } else if (emby() && method == "GET"
        && (path == "/Genres" || path == "/OfficialRatings" || path == "/Tags" || path == "/Years")) {
        // Emby has no /Items/Filters; its filter choices come from these lists.
        json(QJsonObject { { "Items", QJsonArray {} }, { "TotalRecordCount", 0 } });
    } else if (method == "GET" && path == "/LiveTv/Channels") {
        // A server without a tuner, as Jellyfin answers it: the provider
        // offers Live TV only when the user can see a channel.
        json(QJsonObject { { "Items", QJsonArray() }, { "TotalRecordCount", 0 }, { "StartIndex", 0 } });
    } else if (method == "GET" && path == "/System/Endpoint") {
        json(QJsonObject { { "IsLocal", true }, { "IsInNetwork", true } });
    } else if (method == "GET" && path == "/Users/" + userId) {
        json(QJsonObject { { "Id", userId }, { "Name", "Journey Viewer" },
            { "Policy",
                QJsonObject { { "EnableContentDownloading", true }, { "EnableMediaPlayback", true },
                    { "EnableUserPreferenceAccess", true }, { "EnableVideoPlaybackTranscoding", false },
                    { "EnableAudioPlaybackTranscoding", false }, { "EnableCollectionManagement", false },
                    { "EnableContentDeletion", false }, { "EnablePlaylistAccess", false } } },
            { "Configuration",
                QJsonObject { { "AudioLanguagePreference", "" }, { "SubtitleLanguagePreference", "" },
                    { "PlayDefaultAudioTrack", true }, { "SubtitleMode", "Default" } } } });
    } else if (method == "POST"
        && (path == "/Items/" + movieId + "/PlaybackInfo" || path == "/Items/" + episodeId + "/PlaybackInfo")) {
        const auto negotiation = QJsonDocument::fromJson(body).object();
        if (negotiation["UserId"] != userId || !negotiation["EnableDirectPlay"].toBool())
            unexpected.append("invalid playback negotiation");
        json(QJsonObject { { "PlaySessionId", playSessionId }, { "MediaSources", QJsonArray { source() } } });
    } else if ((method == "GET" || method == "HEAD")
        && (path == "/Videos/" + movieId + "/stream" || path == "/Videos/" + episodeId + "/stream")) {
        qint64 first = 0;
        qint64 last = media.size() - 1;
        if (!range.isEmpty()) {
            if (!range.startsWith("bytes=") || range.contains(',')) {
                respond(socket, 416, "{}");
                return;
            }
            const auto bounds = range.mid(6).split('-');
            bool valid = false;
            if (bounds.size() != 2 || bounds[0].isEmpty()) {
                respond(socket, 416, "{}");
                return;
            }
            first = bounds[0].toLongLong(&valid);
            if (!valid || first < 0 || first >= media.size()) {
                respond(socket, 416, "{}");
                return;
            }
            if (!bounds[1].isEmpty()) {
                last = bounds[1].toLongLong(&valid);
                if (!valid || last < first) {
                    respond(socket, 416, "{}");
                    return;
                }
                last = qMin(last, qint64(media.size() - 1));
            }
        }
        const QByteArray bytes = media.mid(first, last - first + 1);
        if (method == "GET")
            mediaBytes += bytes.size();
        QByteArray extra = "Accept-Ranges: bytes\r\n";
        if (!range.isEmpty())
            extra += "Content-Range: bytes " + QByteArray::number(first) + '-' + QByteArray::number(last) + '/'
                + QByteArray::number(media.size()) + "\r\n";
        respond(socket, range.isEmpty() ? 200 : 206, bytes, "video/x-matroska", extra, method == "HEAD");
    } else if (path.startsWith("/DisplayPreferences/")) {
        if (method == "GET")
            json(documents.value(path,
                QJsonObject { { "Id", path.mid(path.lastIndexOf('/') + 1) }, { "CustomPrefs", QJsonObject {} } }));
        else if (method == "POST") {
            documents.insert(path, QJsonDocument::fromJson(body).object());
            json(QJsonObject {});
        } else {
            unexpected.append("unsupported display preference method");
            json(QJsonObject {}, 405);
        }
    } else if (method == "POST"
        && (path == "/Users/" + userId + "/PlayedItems/" + movieId
            || path == "/Users/" + userId + "/PlayedItems/" + episodeId
            || path == "/Users/" + userId + "/PlayedItems/" + multiEpisodeId
            || path == "/Users/" + userId + "/PlayedItems/" + multiEpisodeNextId)) {
        playedItems.append(path.section('/', -1));
        // Accept the real mutation but keep detail snapshots stale, as on a
        // lagging server. The product owns progress/watched reconciliation.
        json(QJsonObject {});
    } else if (method == "POST"
        && path == (emby() ? "/Users/" + userId + "/Items/" : QStringLiteral("/UserItems/")) + movieId + "/UserData") {
        savedPositions.append(QJsonDocument::fromJson(body).object()["PlaybackPositionTicks"].toInteger(-1));
        json(QJsonObject {});
    } else if (method == "POST"
        && (path == "/Sessions/Playing" || path == "/Sessions/Playing/Progress"
            || path == "/Sessions/Playing/Stopped")) {
        auto report = QJsonDocument::fromJson(body).object();
        if ((report["ItemId"] != movieId && report["ItemId"] != episodeId)
            || (report["PlaySessionId"] != playSessionId && report["PlaySessionId"] != "journey-session"))
            unexpected.append("invalid playback report identity");
        report.insert("endpoint", path);
        reports.append(report);
        json(QJsonObject {});
        // Release pre-stop snapshots after the newer stop. A details refresh
        // can already have cancelled an older request by this point.
        if (path == "/Sessions/Playing/Stopped" && report["ItemId"] == episodeId) {
            previousEpisodeTicks = stoppedEpisodeTicks;
            stoppedEpisodeTicks = report["PositionTicks"].toInteger();
            episodeStopClock.start();
            if (episodeDetailsHeld)
                releaseEpisodeDetails();
        }
    } else if (method == "POST" && (path == "/Sessions/Capabilities/Full" || path == "/Sessions/Logout")) {
        json(QJsonObject {});
    } else {
        // Unknown traffic is a failure, never a generic success fallback.
        unexpected.append(QString::fromLatin1(method) + ' ' + path);
        json(QJsonObject {}, 404);
    }
}
}
