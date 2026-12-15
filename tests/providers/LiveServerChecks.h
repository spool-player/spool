#pragma once

// The bundled Jellyfin or Emby provider against a real server, end to end
// through the registry and hub: catalogue, item state, playback, the event
// socket and item actions. live-jellyfin and live-emby run it.

#include "LiveServerSession.h"
#include "cache/DatabaseManager.h"
#include "provider/PlaybackSource.h"

#include <QJsonArray>
#include <QTemporaryDir>

#include <algorithm>

namespace LiveServer {

inline int checkProvider(const Server& live)
{
    QTemporaryDir directory;
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "database opens");
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(directory.filePath(QStringLiteral("providers")));
    registry.setRuntimeEnvironment({ { "id", "spool-live-test" }, { "name", "Spool live test" }, { "app", "Spool" },
                                       { "version", "0.0.0" }, { "platform", "linux" }, { "locale", "en" } },
        {});
    registry.loadModules();
    SourceHub hub(&registry);
    QList<QPair<QString, QVariantMap>> events;
    QObject::connect(&hub, &SourceHub::accountEvent,
        [&events](const QString&, const QString& type, const QVariantMap& p) { events.append({ type, p }); });
    QCoro::waitFor(registry.restore());

    const QString accountId = signIn(registry, hub, live);

    // Catalogue.
    const auto libraries = QCoro::waitFor(hub.fetchLibraries());
    require(!libraries.empty(), "libraries are listed");
    const LibraryItem movies = libraries.front();
    std::cout << "library: " << movies.name.toStdString() << " (" << movies.collectionType.toStdString() << ")\n";
    const auto page = QCoro::waitFor(
        hub.fetchBrowsePage(BrowseDescriptor::library(movies.id, movies.collectionType), 0, 72, {}, std::nullopt));
    require(!page.items.empty() && page.totalRecordCount == int(page.items.size()), "the library has items");
    for (const MovieItem& item : page.items)
        std::cout << "  " << item.title.toStdString() << " [" << item.id.toStdString() << "]\n";
    const MovieItem details = QCoro::waitFor(hub.fetchItemDetails(page.items.front().id));
    require(details.id == page.items.front().id && !details.mediaSources.empty(), "details carry the file");
    require(QCoro::waitFor(hub.searchItems(details.title.left(3))).size() >= 1, "search finds it");
    require(!QCoro::waitFor(hub.fetchLatestItems({}, 10)).empty(), "latest items");

    // Item state round trips through the server.
    QCoro::waitFor(hub.setItemFavorite(details.id, true));
    require(QCoro::waitFor(hub.fetchItemDetails(details.id)).favorite, "favourite is saved on the server");
    QCoro::waitFor(hub.setItemFavorite(details.id, false));
    QCoro::waitFor(hub.setItemPlaybackPosition(details.id, 10'000'000));
    require(QCoro::waitFor(hub.fetchItemDetails(details.id)).resumeTicks == 10'000'000, "resume point is saved");
    require(!QCoro::waitFor(hub.fetchResumeItems()).empty(), "and the item is resumable");

    // Playback: resolve, then fetch the stream the way mpv would.
    PlaybackSource *playback = hub.playback();
    const PlaybackSession session = QCoro::waitFor(playback->resolvePlayback(details, false));
    std::cout << "playback: " << session.playMethod.toStdString() << ' ' << session.container.toStdString() << '\n';
    require(session.itemId == details.id && !session.url.isEmpty(), "playback resolves");
    QNetworkAccessManager network;
    QNetworkRequest streamRequest { QUrl(session.url) };
    for (const QByteArray& line : playback->mediaRequestHeaders().split('\n')) {
        const qsizetype colon = line.indexOf(':');
        if (colon > 0)
            streamRequest.setRawHeader(line.left(colon).trimmed(), line.mid(colon + 1).trimmed());
    }
    QNetworkReply *stream = network.get(streamRequest);
    QCoro::waitFor(qCoro(stream).waitForFinished());
    const int status = stream->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    std::cout << "stream: HTTP " << status << ", " << stream->readAll().size() << " bytes\n";
    stream->deleteLater();
    require(status == 200, "the stream is served with the session's credentials");
    QCoro::waitFor(playback->reportPlaybackStart(session, 1.0, 100, false));
    QCoro::waitFor(playback->reportPlaybackStopped(session, 20'000'000, false, 1.0));

    // Remote control and change events arrive over the provider's websocket.
    {
        Admin admin(live);
        const QJsonArray sessions
            = QJsonDocument::fromJson(admin.call("GET", QStringLiteral("/Sessions?deviceId=spool-live-test"))).array();
        require(!sessions.isEmpty(), "the server lists Spool's session");
        const QJsonObject own = sessions.first().toObject();
        const QString sessionId = own.value(QStringLiteral("Id")).toString();
        const QJsonArray commands
            = own.value(QStringLiteral("Capabilities")).toObject().value(QStringLiteral("SupportedCommands")).toArray();
        require(commands.contains(QStringLiteral("DisplayMessage"))
                || own.value(QStringLiteral("SupportedCommands")).toArray().contains(QStringLiteral("DisplayMessage")),
            "Spool registered what it can be asked to do");
        admin.call(
            "POST", "/Sessions/" + sessionId + "/Message", R"({"Text":"hello from the server","TimeoutMs":1000})");
        waitUntil(
            [&] {
                return std::any_of(events.begin(), events.end(), [](const auto& e) {
                    return e.first == QStringLiteral("remote")
                        && e.second.value(QStringLiteral("command")) == QStringLiteral("message");
                });
            },
            "a message sent to the session arrives as a remote command");

        // Another client of this user marks the item a favourite: the server's
        // UserDataChanged reaches Spool as a change to that item.
        QStringList changed;
        const auto watch = QObject::connect(
            &hub, &SourceHub::contentChanged, [&changed](const QString& itemId) { changed.append(itemId); });
        admin.call("POST", "/Users/" + admin.userId + "/FavoriteItems/" + SourceHub::rawId(details.id));
        waitUntil([&] { return changed.contains(details.id); }, "a favourite set by another client refreshes the item");
        QObject::disconnect(watch);
    }

    // Group playback is Jellyfin's SyncPlay; Emby has none and must not offer it.
    require(hub.capabilities().testFlag(Provider::GroupPlayback) == !live.emby(),
        "group playback is offered exactly where the server has it");
    if (!live.emby()) {
        QCoro::waitFor(
            hub.call(accountId, QStringLiteral("groupCreate"), { { QStringLiteral("name"), QStringLiteral("Live") } }));
        waitUntil(
            [&] {
                return std::any_of(events.begin(), events.end(), [](const auto& e) {
                    return e.first == QStringLiteral("group")
                        && e.second.value(QStringLiteral("type")) == QStringLiteral("joined");
                });
            },
            "creating a group joins it over the websocket");
        const QVariantMap groups = QCoro::waitFor(hub.call(accountId, QStringLiteral("groups")));
        require(!groups.value(QStringLiteral("items")).toList().isEmpty(), "the group is listed");
        const QVariantMap clock = QCoro::waitFor(hub.call(accountId, QStringLiteral("clock")));
        require(clock.value(QStringLiteral("sent")).toLongLong() > 0, "the server clock answers");
        QCoro::waitFor(hub.call(accountId, QStringLiteral("groupLeave")));
    }

    // Item actions: a new playlist through the picker's answer.
    const QVariantMap added = QCoro::waitFor(hub.call(accountId, QStringLiteral("runItemAction"),
        { { "action", "playlist" }, { "itemId", SourceHub::rawId(details.id) }, { "itemType", "Movie" },
            { "newName", "Live test" } }));
    std::cout << "action: " << added.value(QStringLiteral("message")).toString().toStdString() << '\n';
    const QVariantMap targets
        = QCoro::waitFor(hub.call(accountId, QStringLiteral("targets"), { { "kind", "playlist" } }));
    require(!targets.value(QStringLiteral("items")).toList().isEmpty(), "the new playlist is a target");

    std::cout << "events:";
    for (const auto& event : events)
        std::cout << ' ' << event.first.toStdString() << '/'
                  << (event.second.value(QStringLiteral("type")).toString()
                         + event.second.value(QStringLiteral("command")).toString())
                         .toStdString();
    std::cout << "\nlive " << live.name.toLower().toStdString() << " ok\n";
    return 0;
}

} // namespace LiveServer
