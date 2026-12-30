#pragma once

// The bundled Jellyfin or Emby provider against a real server, end to end
// through the registry and hub: catalogue, item state, playback, the event
// socket and item actions. live-jellyfin and live-emby run it.

#include "LiveServerSession.h"
#include "ProviderUnderTest.h"
#include "cache/DatabaseManager.h"
#include "provider/PlaybackSource.h"

#include <QDateTime>
#include <QJsonArray>
#include <QTemporaryDir>

#include <algorithm>
#include <memory>

namespace LiveServer {

// One Spool installation: its own database, providers and device ID. Two
// clients must not share a device ID, or the server signs the first one out.
struct Client {
    explicit Client(const char *deviceId)
    {
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "database opens");
        registryOwner = std::make_unique<ProviderRegistry>(&database);
        const QString installs = directory.filePath(QStringLiteral("providers"));
        SpoolTests::installProvidersUnderTest(database, installs);
        registryOwner->setInstallDirectory(installs);
        registryOwner->setRuntimeEnvironment({ { "id", deviceId }, { "name", "Spool live test" }, { "app", "Spool" },
                                                 { "version", "0.0.0" }, { "platform", "linux" }, { "locale", "en" } },
            {});
        registryOwner->loadModules();
        hubOwner = std::make_unique<SourceHub>(registryOwner.get());
        QObject::connect(hubOwner.get(), &SourceHub::accountEvent,
            [this](const QString&, const QString& type, const QVariantMap& p) { events.append({ type, p }); });
        QCoro::waitFor(registryOwner->restore());
    }

    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registryOwner;
    std::unique_ptr<SourceHub> hubOwner;
    QList<QPair<QString, QVariantMap>> events;
    ProviderRegistry& registry()
    {
        return *registryOwner;
    }
    SourceHub& hub()
    {
        return *hubOwner;
    }
};

// The ID of the playlist or collection titled `title`, as the add-to picker lists them.
inline QString targetNamed(SourceHub& hub, const QString& accountId, const char *kind, const QString& title)
{
    const QVariantMap targets = QCoro::waitFor(hub.call(accountId, QStringLiteral("targets"), { { "kind", kind } }));
    for (const QVariant& value : targets.value(QStringLiteral("items")).toList())
        if (value.toMap().value(QStringLiteral("title")).toString() == title)
            return value.toMap().value(QStringLiteral("id")).toString();
    return {};
}

inline bool offers(SourceHub& hub, const QString& accountId, const QString& itemId, const QString& action)
{
    const QVariantMap menu
        = QCoro::waitFor(hub.call(accountId, QStringLiteral("itemActions"), { { "itemId", itemId } }));
    const QVariantList actions = menu.value(QStringLiteral("actions")).toList();
    return std::any_of(actions.begin(), actions.end(),
        [&](const QVariant& value) { return value.toMap().value(QStringLiteral("id")).toString() == action; });
}

// Jellyfin lets playlist owners rename their playlists, and only
// administrators rename collections. A viewer who is no administrator, but
// may manage collections, checks both.
inline void checkViewerRenames(const Server& live, Admin& admin, const QString& movieId, const QString& collectionId)
{
    const QJsonObject viewer
        = QJsonDocument::fromJson(admin.call("POST", QStringLiteral("/Users/New"),
                                      R"({"Name":"spool-viewer","Password":"spool-viewer-password"})"))
              .object();
    const QString viewerId = viewer.value(QStringLiteral("Id")).toString();
    QJsonObject policy = viewer.value(QStringLiteral("Policy")).toObject();
    require(!viewerId.isEmpty() && policy.value(QStringLiteral("IsAdministrator")) == false,
        "the administrator adds a viewer who is not an administrator");
    policy.insert(QStringLiteral("EnableCollectionManagement"), true);
    admin.call("POST", "/Users/" + viewerId + "/Policy", QJsonDocument(policy).toJson(QJsonDocument::Compact));

    // The rename has stuck: no library task is left running, and both users
    // get the new name. A server that put the old one back fails here, not as
    // a collection the viewer cannot find.
    admin.waitForLibraryTasks("library tasks finish before the viewer reads the collection");
    for (const QString& user : { admin.userId, viewerId }) {
        const QString title
            = QJsonDocument::fromJson(admin.call("GET", "/Items/" + SourceHub::rawId(collectionId) + "?userId=" + user))
                  .object()
                  .value(QStringLiteral("Name"))
                  .toString();
        std::cout << "collection for " << (user == viewerId ? "the viewer" : "the administrator") << ": "
                  << title.toStdString() << '\n';
        require(title == QStringLiteral("Live saga"), "the server keeps the collection's new name for both users");
    }

    Client client("spool-live-viewer");
    SourceHub& hub = client.hub();
    const QString accountId = signIn(client.registry(), hub,
        { live.provider, live.name, live.origin, QStringLiteral("spool-viewer"),
            QStringLiteral("spool-viewer-password") });
    // The socket's arrival re-reads the user's permissions; menus opened
    // before it would be refused as permissions_changed.
    waitUntil(
        [&] {
            return std::any_of(client.events.begin(), client.events.end(), [](const auto& e) {
                return e.first == QStringLiteral("group")
                    && e.second.value(QStringLiteral("type")) == QStringLiteral("connected");
            });
        },
        "the viewer's event socket connects");
    QCoro::waitFor(hub.call(accountId, QStringLiteral("runItemAction"),
        { { "action", "playlist" }, { "itemId", movieId }, { "itemType", "Movie" }, { "newName", "Viewer list" } }));
    const QString playlist = targetNamed(hub, accountId, "playlist", QStringLiteral("Viewer list"));
    require(!playlist.isEmpty() && offers(hub, accountId, playlist, QStringLiteral("rename")),
        "a viewer may rename a playlist they made");
    QCoro::waitFor(hub.call(accountId, QStringLiteral("runItemAction"),
        { { "action", "rename" }, { "itemId", playlist }, { "itemType", "Playlist" }, { "newName", "Viewer picks" } }));
    require(targetNamed(hub, accountId, "playlist", QStringLiteral("Viewer picks")) == playlist,
        "the server renames a playlist for its owner who is not an administrator");

    require(!targetNamed(hub, accountId, "collection", QStringLiteral("Live saga")).isEmpty()
            && !offers(hub, accountId, collectionId, QStringLiteral("rename")),
        "a viewer sees the collection but is not offered to rename it");
    bool refused = false;
    try {
        QCoro::waitFor(hub.call(accountId, QStringLiteral("runItemAction"),
            { { "action", "rename" }, { "itemId", collectionId }, { "itemType", "BoxSet" }, { "newName", "Mine" } }));
    } catch (const std::exception& error) {
        refused = QString::fromUtf8(error.what()).contains(QStringLiteral("permission_denied"));
    }
    require(refused && targetNamed(hub, accountId, "collection", QStringLiteral("Live saga")) == collectionId,
        "a viewer's collection rename is refused before it reaches the server");
}

inline int checkProvider(const Server& live)
{
    Client client("spool-live-test");
    ProviderRegistry& registry = client.registry();
    SourceHub& hub = client.hub();
    QList<QPair<QString, QVariantMap>>& events = client.events;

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
    QCoro::waitFor(hub.setItemPlayed(details.id, true));
    require(QCoro::waitFor(hub.fetchItemDetails(details.id)).played, "played state is saved on the server");
    QCoro::waitFor(hub.setItemPlayed(details.id, false));
    require(!QCoro::waitFor(hub.fetchItemDetails(details.id)).played, "and cleared");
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

        const auto send = [&](const QVariantMap& action) {
            QCoro::waitFor(hub.call(accountId, QStringLiteral("groupSend"), action));
        };
        // Whether a group event matching `match` arrived after `from`.
        const auto since = [&](qsizetype from, const std::function<bool(const QVariantMap&)>& match) {
            for (qsizetype i = from; i < events.size(); ++i)
                if (events.at(i).first == QStringLiteral("group") && match(events.at(i).second))
                    return true;
            return false;
        };
        const auto state = [](const char *name) {
            return [name](const QVariantMap& e) {
                return e.value(QStringLiteral("type")) == QStringLiteral("state")
                    && e.value(QStringLiteral("state")) == QLatin1String(name);
            };
        };

        // The group's repeat and shuffle modes come back to every member with its queue.
        qsizetype mark = events.size();
        send({ { "action", "repeat" }, { "mode", "RepeatAll" } });
        waitUntil(
            [&] {
                return since(mark, [](const QVariantMap& e) {
                    return e.value(QStringLiteral("type")) == QStringLiteral("queue")
                        && e.value(QStringLiteral("repeatMode")) == QStringLiteral("RepeatAll");
                });
            },
            "the group's repeat mode is set");
        mark = events.size();
        send({ { "action", "shuffle" }, { "value", true } });
        waitUntil(
            [&] {
                return since(mark, [](const QVariantMap& e) {
                    return e.value(QStringLiteral("type")) == QStringLiteral("queue")
                        && e.value(QStringLiteral("shuffled")).toBool();
                });
            },
            "the group's queue is shuffled");

        // Don't wait for me: a member that buffers stops holding the group up.
        mark = events.size();
        send({ { "action", "setQueue" }, { "itemIds", QStringList { details.id } }, { "index", 0 },
            { "positionTicks", "0" } });
        QString entry;
        waitUntil(
            [&] {
                for (qsizetype i = mark; i < events.size() && entry.isEmpty(); ++i) {
                    const QVariantList items = events.at(i).second.value(QStringLiteral("items")).toList();
                    if (events.at(i).first == QStringLiteral("group") && !items.isEmpty())
                        entry = items.first().toMap().value(QStringLiteral("entryId")).toString();
                }
                return !entry.isEmpty();
            },
            "the group's new queue arrives");
        const auto report = [&](bool buffering) {
            send({ { "action", "buffering" }, { "buffering", buffering }, { "playing", buffering },
                { "positionTicks", "0" }, { "entryId", entry }, { "at", QDateTime::currentMSecsSinceEpoch() } });
        };
        mark = events.size();
        report(false);
        waitUntil([&] { return since(mark, state("Playing")); }, "the group plays once its only member is ready");
        mark = events.size();
        report(true);
        waitUntil([&] { return since(mark, state("Waiting")); }, "a buffering member makes the group wait");
        mark = events.size();
        send({ { "action", "ignoreWait" }, { "value", true } });
        waitUntil(
            [&] { return since(mark, state("Playing")); }, "told not to wait for that member, the group plays on");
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

    if (!live.emby()) {
        // An administrator renames a collection; a viewer may not. Jellyfin
        // adds a Collections library with a server's first collection and
        // scans it. The scan loads that collection afresh while the refresh
        // queued on creating it still holds the original, and whichever saves
        // last wins, so a rename can be undone. The first collection only
        // brings the library up; the one renamed is made after the scan.
        Admin admin(live);
        const auto collect = [&](const char *name) {
            QCoro::waitFor(hub.call(accountId, QStringLiteral("runItemAction"),
                { { "action", "collection" }, { "itemId", SourceHub::rawId(details.id) }, { "itemType", "Movie" },
                    { "newName", name } }));
        };
        if (!admin.hasLibrary(QStringLiteral("boxsets"))) {
            const QString scanBefore = admin.libraryTasks().lastScan;
            collect("Live shelf");
            admin.waitForLibraryTasks("the scan the first collection starts finishes", scanBefore);
        }
        collect("Live box");
        const QString collection = targetNamed(hub, accountId, "collection", QStringLiteral("Live box"));
        require(!collection.isEmpty() && offers(hub, accountId, collection, QStringLiteral("rename")),
            "an administrator may rename a collection");
        QCoro::waitFor(hub.call(accountId, QStringLiteral("runItemAction"),
            { { "action", "rename" }, { "itemId", collection }, { "itemType", "BoxSet" },
                { "newName", "Live saga" } }));
        require(targetNamed(hub, accountId, "collection", QStringLiteral("Live saga")) == collection,
            "the server renames the collection");
        checkViewerRenames(live, admin, SourceHub::rawId(details.id), collection);
    }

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
