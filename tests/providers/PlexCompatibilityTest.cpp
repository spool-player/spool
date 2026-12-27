#include "ProviderCompatibilityVideo.h"
#include "TestAwait.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "app/UserItemStateController.h"
#include "cache/DatabaseManager.h"
#include "player/PlayQueueController.h"
#include "provider/PlaybackSource.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

using namespace Spool;
using SpoolTests::awaitCall;
using SpoolTests::require;

SPOOL_TEST_MAIN("plex-provider-compatibility")
{
    QCoreApplication app(argc, argv);
    const QString origin = qEnvironmentVariable("SPOOL_TEST_PLEX_ORIGIN");
    if (origin.isEmpty())
        return 77;
    const QUrl url(origin, QUrl::StrictMode);
    require(url.scheme() == QLatin1String("http") && url.authority().startsWith(QLatin1String("127.0.0.1:"))
            && url.port() > 0 && url.path().isEmpty() && !url.hasQuery() && !url.hasFragment(),
        "Plex compatibility requires an isolated loopback server");

    QTemporaryDir directory;
    require(directory.isValid(), "create a private Plex profile");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "open the private database");
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(directory.filePath(QStringLiteral("providers")));
    registry.setRuntimeEnvironment({ { "id", "spool-plex-test" }, { "name", "Spool compatibility" }, { "app", "Spool" },
                                       { "version", "0.0.0" }, { "platform", "linux" }, { "locale", "en" } },
        {});
    registry.loadModules();
    SourceHub hub(&registry);
    awaitCall("plex restore", registry.restore());

    auto *setup = qobject_cast<ProviderUiContext *>(registry.beginSetup(QStringLiteral("spool.plex")));
    require(setup, "open the bundled Plex setup context");
    awaitCall("plex allowSetupOrigin", registry.allowSetupOrigin(setup->sourceId(), url));
    const auto identity = awaitCall(
        "plex identify", registry.callSource(setup->sourceId(), QStringLiteral("identify"), { { "address", origin } }));
    const auto serverId = identity.value("id").toString();
    require(!serverId.isEmpty() && identity.value("address") == origin, "identify the exact local PMS origin");

    // The cloud linking UI is outside this fixture. Complete the saved PMS-only
    // profile shape using a synthetic marker for an unclaimed local server.
    const QVariantMap configuration { { "server", origin }, { "serverId", serverId },
        { "token", QStringLiteral("fixture-token") }, { "userId", QStringLiteral("fixture-user") },
        { "serverName", QStringLiteral("Fixture PMS") }, { "userName", QStringLiteral("Fixture viewer") },
        { "owned", true } };
    QString accountId;
    QObject::connect(&registry, &ProviderRegistry::accountAdded, &registry, [&](const QString& id) { accountId = id; });
    setup->complete({ { "account", QStringLiteral("fixture-user@") + serverId }, { "group", serverId },
        { "label", QStringLiteral("Fixture viewer") }, { "configuration", configuration } });
    QElapsedTimer timeout;
    timeout.start();
    while ((!hub.source(accountId) || !hub.source(accountId)->ready()) && timeout.elapsed() < 10000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
    require(!accountId.isEmpty() && hub.source(accountId) && hub.source(accountId)->ready(),
        "open the local PMS-only source");

    const auto libraries = awaitCall("plex fetchLibraries", hub.fetchLibraries());
    const auto movieLibraryIt = std::find_if(libraries.cbegin(), libraries.cend(),
        [](const LibraryItem& lib) { return lib.collectionType == QLatin1String("movies"); });
    require(movieLibraryIt != libraries.cend(), "list the synthetic local movie library");
    const auto page = awaitCall("plex fetchBrowsePage",
        hub.fetchBrowsePage(
            BrowseDescriptor::library(movieLibraryIt->id, movieLibraryIt->collectionType), 0, 10, {}, std::nullopt));
    require(
        page.items.size() == 1 && hub.accountOf(page.items.front().id) == accountId, "browse one scoped local movie");
    const auto item = awaitCall("plex fetchItemDetails", hub.fetchItemDetails(page.items.front().id));
    require(item.id == page.items.front().id && item.title.startsWith(QLatin1String("Synthetic Film")),
        "load the same movie details");
    bool rejected = false;
    try {
        QCoro::waitFor(hub.fetchItemDetails(hub.scoped(accountId, QStringLiteral("9999999"))));
    } catch (const std::exception&) {
        rejected = true;
    }
    require(rejected, "surface a missing item from the local server");
    if (serverId == "spool-fixture-server") {
        auto first = hub.searchItems("Synthetic");
        QEventLoop delay;
        QTimer::singleShot(80, &delay, &QEventLoop::quit);
        delay.exec();
        const auto again = awaitCall("Plex repeat after cancel", hub.searchItems("Synthetic"));
        require(!again.empty() && again.front().id == item.id, "retyping a cancelled search finds the film");
        QCoro::waitFor(std::move(first));
    }
    const auto results = awaitCall("plex searchItems", hub.searchItems(QStringLiteral("Synthetic")));
    require(!results.empty() && results.front().id == item.id, "search finds the same local movie");
    require(hub.capabilities().testFlag(Provider::UserItemState)
            && hub.capabilities().testFlag(Provider::PlaybackReporting)
            && !hub.capabilities().testFlag(Provider::GroupPlayback),
        "the PMS-only source offers state and reporting without group playback");
    awaitCall("plex setItemFavorite(true)", hub.setItemFavorite(item.id, true));
    require(awaitCall("plex fetchItemDetails(favorite)", hub.fetchItemDetails(item.id)).favorite,
        "persist the running profile's favorite state");
    awaitCall("plex setItemFavorite(false)", hub.setItemFavorite(item.id, false));
    require(!awaitCall("plex fetchItemDetails(unfavorite)", hub.fetchItemDetails(item.id)).favorite,
        "remove the favorite on the same server");

    auto *provider = hub.playback();
    const auto playback = awaitCall("plex resolvePlayback", provider->resolvePlayback(item, false));
    require(playback.itemId == item.id && playback.playMethod == QLatin1String("DirectPlay"),
        "resolve direct playback for the scoped local movie");
    require(QUrl(playback.url).adjusted(QUrl::RemovePath | QUrl::RemoveQuery) == url
            && !provider->mediaRequestHeaders().isEmpty(),
        "return the local part and use the app's media headers");
    awaitCall("plex reportPlaybackStart", provider->reportPlaybackStart(playback, 1.0, 100, false));
    ProviderCompatibility::verifyDecodedVideo(playback, provider->mediaRequestHeaders());
    awaitCall("plex reportPlaybackStopped", provider->reportPlaybackStopped(playback, 30'000'000, false, 1.0));

    const auto showLibraryIt = std::find_if(libraries.cbegin(), libraries.cend(),
        [](const LibraryItem& lib) { return lib.collectionType == QLatin1String("tvshows"); });
    if (showLibraryIt != libraries.cend()) {
        const auto showPage = awaitCall("plex fetchBrowsePage(shows)",
            hub.fetchBrowsePage(
                BrowseDescriptor::library(showLibraryIt->id, showLibraryIt->collectionType), 0, 10, {}, std::nullopt));
        require(showPage.items.size() == 1, "browse the synthetic TV show library");
        const auto seasons = awaitCall("plex fetchSeasons", hub.fetchSeasons(showPage.items.front().id));
        require(seasons.size() == 1, "fetch seasons for synthetic TV show");
        const auto episodes
            = awaitCall("plex fetchEpisodes", hub.fetchEpisodes(showPage.items.front().id, seasons.front().id));
        require(episodes.size() == 2, "Plex split episodes sharing Part.file collapse into one multi-episode entry");
        const MovieItem& multi = episodes[0];
        const MovieItem& after = episodes[1];
        // A real PMS names unmatched episodes itself; multi-episode-providers
        // pins the joined title against fixture names.
        require(multi.episodeNumber == 1 && multi.episodeNumberEnd == 2 && !multi.title.isEmpty()
                && multi.episodeCode() == QStringLiteral("S01E01\u2013E02") && !multi.mediaFileId.isEmpty()
                && !multi.mediaFileId.contains(QLatin1String("/tv/")) && multi.coveredItemIds.size() == 2
                && after.episodeNumber == 3,
            "collapsed Plex episode exposes range, joined title, opaque file identity and covered IDs");
        PlayQueueController queue(nullptr);
        require(queue.playNow(episodes, 0) && queue.count() == 2 && queue.nextUnplayedEpisode(multi).id == after.id,
            "play queue deduplicates shared-file Plex episodes and advances directly to E03");
        UserItemStateController itemState(&hub, hub.itemStates());
        itemState.recordPlaybackStopped(multi, multi.id, multi.runtimeTicks, true, after, 1);
        itemState.persistPlaybackWatched(multi.id, 1);
        QElapsedTimer watchTimer;
        watchTimer.start();
        while (watchTimer.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            const auto firstDetail = awaitCall("plex details(ep1)", hub.fetchItemDetails(multi.coveredItemIds[0]));
            const auto secondDetail = awaitCall("plex details(ep2)", hub.fetchItemDetails(multi.coveredItemIds[1]));
            if (firstDetail.played && secondDetail.played)
                break;
            QThread::msleep(10);
        }
        require(awaitCall("plex details(ep1) final", hub.fetchItemDetails(multi.coveredItemIds[0])).played
                && awaitCall("plex details(ep2) final", hub.fetchItemDetails(multi.coveredItemIds[1])).played,
            "finishing a Plex multi-episode file marks every covered episode watched");
    }
    return 0;
}
