#include "../e2e/MediaBrowserFixture.h"
#include "TestAwait.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/ItemStateLedger.h"
#include "app/UserItemStateController.h"
#include "cache/DatabaseManager.h"
#include "player/PlayQueueController.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QUrl>
#include <QUrlQuery>

#include <iostream>
#include <string>

using namespace Spool;
using SpoolTests::awaitCall;
using SpoolTests::require;

namespace {

void waitFor(const std::function<bool()>& condition, const char *message)
{
    require(SpoolTests::waitForEvent(condition), message);
}

QVariantMap accountRow(const ProviderRegistry& registry, const QString& accountId)
{
    if (accountId.isEmpty())
        return {};
    for (const QVariant& entry : registry.accounts()) {
        const QVariantMap map = entry.toMap();
        if (map.value(QStringLiteral("id")).toString() == accountId)
            return map;
    }
    return {};
}

QString completeSetupAndWaitReady(ProviderRegistry& registry, SourceHub& hub, ProviderUiContext *setup,
    const QVariantMap& result, const QString& moduleId, const char *readyMessage)
{
    QString pendingAccountId;
    QString accountId;
    bool selectionFailed = false;
    QStringList problems;
    QString providerError;

    const QMetaObject::Connection connections[] = {
        QObject::connect(&registry, &ProviderRegistry::accountSetupStarted, &registry,
            [&](const QString& id) { pendingAccountId = id; }),
        QObject::connect(&registry, &ProviderRegistry::accountAdded, &registry,
            [&](const QString& id) {
                if (pendingAccountId.isEmpty() || id == pendingAccountId)
                    accountId = id;
            }),
        QObject::connect(&registry, &ProviderRegistry::accountSelectionFinished, &registry,
            [&](const QString& id, bool selected) {
                if ((pendingAccountId.isEmpty() || id == pendingAccountId) && !selected)
                    selectionFailed = true;
            }),
        QObject::connect(&registry, &ProviderRegistry::problem, &registry,
            [&](const QString& message, bool) { problems.append(message); }),
        QObject::connect(&hub, &Provider::errorOccurred, &hub,
            [&](const QString& message) {
                if (providerError.isEmpty())
                    providerError = message;
            }),
        // Wake waitForEvent immediately when startup commits or fails.
        QObject::connect(&registry, &ProviderRegistry::sourceStarted, &registry, [](Provider *) {}),
        QObject::connect(&registry, &ProviderRegistry::accountsChanged, &registry, [] {}),
    };
    const auto disconnectAll = qScopeGuard([&] {
        for (const auto& connection : connections)
            QObject::disconnect(connection);
    });

    QElapsedTimer elapsed;
    elapsed.start();
    setup->complete(result);

    if (pendingAccountId.isEmpty()) {
        std::cerr << readyMessage << " rejected before setup started"
                  << (problems.isEmpty() ? std::string() : ": " + problems.join(QStringLiteral("; ")).toStdString())
                  << '\n';
        require(false, readyMessage);
    }

    const auto isReady
        = [&] { return !accountId.isEmpty() && hub.source(accountId) && hub.source(accountId)->ready(); };
    const auto hasFailed = [&] {
        if (selectionFailed || !problems.isEmpty() || !providerError.isEmpty())
            return true;
        if (const ProviderModule *mod = registry.module(moduleId); mod && mod->failed)
            return true;
        const QVariantMap row = accountRow(registry, pendingAccountId);
        const QString state = row.value(QStringLiteral("connectionState")).toString();
        return state == QLatin1String("failed") || state == QLatin1String("locked")
            || !row.value(QStringLiteral("errorText")).toString().isEmpty();
    };

    const bool settled = SpoolTests::waitForEvent([&] { return isReady() || hasFailed(); });
    if (isReady())
        return accountId;

    const QVariantMap row = accountRow(registry, pendingAccountId);
    const QString state = row.value(QStringLiteral("connectionState")).toString();
    const QString errorText = row.value(QStringLiteral("errorText")).toString();
    const ProviderModule *mod = registry.module(moduleId);
    const bool moduleFailed = mod && mod->failed;
    std::cerr << readyMessage << (settled ? " failed" : " timed out") << " after " << elapsed.elapsed()
              << " ms (state=" << (state.isEmpty() ? "missing" : state.toStdString())
              << ", accountAdded=" << (!accountId.isEmpty() ? "true" : "false")
              << ", hasSource=" << (hub.source(pendingAccountId) != nullptr ? "true" : "false")
              << ", moduleFailed=" << (moduleFailed ? "true" : "false") << ')';
    if (!errorText.isEmpty())
        std::cerr << " errorText=" << errorText.toStdString();
    if (!providerError.isEmpty())
        std::cerr << " providerError=" << providerError.toStdString();
    if (!problems.isEmpty())
        std::cerr << " problems=" << problems.join(QStringLiteral("; ")).toStdString();
    std::cerr << '\n';
    require(false, readyMessage);
    return {};
}

class PlexMultiEpisodeFixture final {
public:
    PlexMultiEpisodeFixture()
    {
        QObject::connect(&m_server, &QTcpServer::newConnection, &m_server, [this] {
            while (QTcpSocket *socket = m_server.nextPendingConnection())
                accept(socket);
        });
        require(m_server.listen(QHostAddress::LocalHost, 0), "start loopback Plex multi-episode fixture");
    }

    QString origin() const
    {
        return QStringLiteral("http://127.0.0.1:%1").arg(m_server.serverPort());
    }

    QSet<QString> scrobbled;

private:
    static void respondJson(QTcpSocket *socket, int status, const QJsonObject& mediaContainer)
    {
        const QByteArray payload = QJsonDocument(
            QJsonObject { { QStringLiteral("MediaContainer"),
                mediaContainer } }).toJson(QJsonDocument::Compact);
        const QByteArray statusText = status == 200 ? "OK" : status == 401 ? "Unauthorized" : "Not Found";
        socket->write("HTTP/1.1 " + QByteArray::number(status) + ' ' + statusText
            + "\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(payload.size())
            + "\r\nConnection: close\r\n\r\n" + payload);
        socket->disconnectFromHost();
    }

    QJsonObject episodeJson(
        const QString& key, int index, const QString& title, int partId, const QString& file, int durationMs) const
    {
        return QJsonObject {
            { QStringLiteral("ratingKey"), key },
            { QStringLiteral("type"), QStringLiteral("episode") },
            { QStringLiteral("title"), title },
            { QStringLiteral("index"), index },
            { QStringLiteral("parentIndex"), 1 },
            { QStringLiteral("parentRatingKey"), QStringLiteral("11") },
            { QStringLiteral("grandparentRatingKey"), QStringLiteral("10") },
            { QStringLiteral("grandparentTitle"), QStringLiteral("Split Series") },
            { QStringLiteral("duration"), durationMs },
            { QStringLiteral("viewCount"), scrobbled.contains(key) ? 1 : 0 },
            { QStringLiteral("Media"),
                QJsonArray { QJsonObject {
                    { QStringLiteral("id"), partId },
                    { QStringLiteral("container"), QStringLiteral("mkv") },
                    { QStringLiteral("videoCodec"), QStringLiteral("h264") },
                    { QStringLiteral("bitrate"), 500 },
                    { QStringLiteral("width"), 1280 },
                    { QStringLiteral("height"), 720 },
                    { QStringLiteral("duration"), durationMs },
                    { QStringLiteral("Part"),
                        QJsonArray { QJsonObject {
                            { QStringLiteral("id"), partId },
                            { QStringLiteral("key"), QStringLiteral("/library/parts/%1/ep.mkv").arg(partId) },
                            { QStringLiteral("file"), file },
                            { QStringLiteral("size"), 1024000 },
                            { QStringLiteral("container"), QStringLiteral("mkv") },
                        } } },
                } } },
        };
    }

    void accept(QTcpSocket *socket)
    {
        auto buffer = std::make_shared<QByteArray>();
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket, buffer] {
            buffer->append(socket->readAll());
            const qsizetype headerEnd = buffer->indexOf("\r\n\r\n");
            if (headerEnd < 0)
                return;
            const QList<QByteArray> lines = buffer->left(headerEnd).split('\n');
            const QList<QByteArray> requestLine = lines.value(0).trimmed().split(' ');
            const QUrl target(QString::fromLatin1(requestLine.value(1)));
            const QString path = target.path();
            const QUrlQuery query(target);

            QByteArray token;
            for (int i = 1; i < lines.size(); ++i) {
                const QByteArray line = lines[i].trimmed();
                const qsizetype colon = line.indexOf(':');
                if (colon > 0 && line.left(colon).toLower() == "x-plex-token")
                    token = line.mid(colon + 1).trimmed();
            }

            const QJsonObject machine {
                { QStringLiteral("machineIdentifier"), QStringLiteral("plex-multi-fixture") },
                { QStringLiteral("version"), QStringLiteral("1.43.5.11079-b3b13e506") },
                { QStringLiteral("claimed"), false },
            };
            if (path == QLatin1String("/identity")) {
                respondJson(socket, 200, machine);
                return;
            }
            if (token != "fixture-token") {
                respondJson(socket, 401, {});
                return;
            }
            if (path == QLatin1String("/")) {
                respondJson(socket, 200, machine);
                return;
            }
            if (path == QLatin1String("/library/sections")) {
                respondJson(socket, 200,
                    { { QStringLiteral("Directory"),
                        QJsonArray { QJsonObject { { QStringLiteral("key"), QStringLiteral("2") },
                            { QStringLiteral("type"), QStringLiteral("show") },
                            { QStringLiteral("title"), QStringLiteral("TV Shows") } } } } });
                return;
            }
            const QJsonObject ep1 = episodeJson(QStringLiteral("101"), 1, QStringLiteral("Part One"), 101,
                QStringLiteral("/tv/Split Series/Show - S01E01-E02.mkv"), 2700000);
            const QJsonObject ep2 = episodeJson(QStringLiteral("102"), 2, QStringLiteral("Part Two"), 102,
                QStringLiteral("/tv/Split Series/Show - S01E01-E02.mkv"), 2700000);
            const QJsonObject ep3 = episodeJson(QStringLiteral("103"), 3, QStringLiteral("Aftermath"), 103,
                QStringLiteral("/tv/Split Series/Show - S01E03.mkv"), 1350000);
            if (path == QLatin1String("/library/metadata/11/children")
                || path == QLatin1String("/library/metadata/10/allLeaves")) {
                respondJson(socket, 200,
                    { { QStringLiteral("size"), 3 }, { QStringLiteral("totalSize"), 3 },
                        { QStringLiteral("Metadata"), QJsonArray { ep1, ep2, ep3 } } });
                return;
            }
            if (path == QLatin1String("/library/recentlyAdded")) {
                respondJson(socket, 200,
                    { { QStringLiteral("size"), 3 }, { QStringLiteral("totalSize"), 3 },
                        { QStringLiteral("Metadata"), QJsonArray { ep3, ep2, ep1 } } });
                return;
            }
            if (path == QLatin1String("/hubs/search")) {
                respondJson(socket, 200,
                    { { QStringLiteral("Hub"),
                        QJsonArray { QJsonObject { { QStringLiteral("type"), QStringLiteral("episode") },
                            { QStringLiteral("Metadata"), QJsonArray { ep1, ep2 } } } } } });
                return;
            }
            if (path == QLatin1String("/library/metadata/101")) {
                respondJson(socket, 200,
                    { { QStringLiteral("size"), 1 }, { QStringLiteral("totalSize"), 1 },
                        { QStringLiteral("Metadata"), QJsonArray { ep1 } } });
                return;
            }
            if (path == QLatin1String("/library/metadata/102")) {
                respondJson(socket, 200,
                    { { QStringLiteral("size"), 1 }, { QStringLiteral("totalSize"), 1 },
                        { QStringLiteral("Metadata"), QJsonArray { ep2 } } });
                return;
            }
            if (path == QLatin1String("/library/metadata/103")) {
                respondJson(socket, 200,
                    { { QStringLiteral("size"), 1 }, { QStringLiteral("totalSize"), 1 },
                        { QStringLiteral("Metadata"), QJsonArray { ep3 } } });
                return;
            }
            if (path == QLatin1String("/:/scrobble")) {
                scrobbled.insert(query.queryItemValue(QStringLiteral("key")));
                respondJson(socket, 200, {});
                return;
            }
            if (path == QLatin1String("/:/unscrobble")) {
                scrobbled.remove(query.queryItemValue(QStringLiteral("key")));
                respondJson(socket, 200, {});
                return;
            }
            respondJson(socket, 404, {});
        });
    }

    QTcpServer m_server;
};

// The same multi-episode library through the Jellyfin and the Emby provider.
void testMediaBrowserMultiEpisode(
    ProviderRegistry& registry, SourceHub& hub, AppJourney::MediaBrowserFixture::Flavour flavour)
{
    const bool emby = flavour == AppJourney::MediaBrowserFixture::Flavour::Emby;
    const QString provider = emby ? QStringLiteral("spool.emby") : QStringLiteral("spool.jellyfin");
    const QString name = emby ? QStringLiteral("Emby") : QStringLiteral("Jellyfin");
    const auto check = [&name](bool value, const char *message) {
        require(value, (name + QLatin1Char(' ') + QLatin1String(message)).toUtf8().constData());
    };
    AppJourney::MediaBrowserFixture fixture(QByteArray(1024, '\0'), flavour);
    check(fixture.listening(), "multi-episode fixture starts");
    const QUrl originUrl(fixture.origin(), QUrl::StrictMode);

    auto *setup = qobject_cast<ProviderUiContext *>(registry.beginSetup(provider));
    check(setup, "setup context opens");
    awaitCall("allowSetupOrigin", registry.allowSetupOrigin(setup->sourceId(), originUrl));
    const auto auth = awaitCall("login",
        registry.callSource(setup->sourceId(), QStringLiteral("authenticate"),
            { { QStringLiteral("server"), fixture.origin() }, { QStringLiteral("username"), QStringLiteral("journey") },
                { QStringLiteral("password"), QStringLiteral("journey-password") } }));
    check(!auth.value(QStringLiteral("account")).toString().isEmpty(), "signs in to the fixture");

    // Deliver any queued host.emit('configuration', ...) from authenticate
    // before finishSetup snapshots draft.pendingConfiguration.
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    const QString accountId = completeSetupAndWaitReady(registry, hub, setup, auth, provider, "source becomes ready");

    const auto episodes = awaitCall(
        "fetchEpisodes(multi)", hub.fetchEpisodes(hub.scoped(accountId, QStringLiteral("journey-multi-series"))));
    check(episodes.size() == 2, "multi-episode series returns E1-E2 and E3");
    const MovieItem& doubleEp = episodes[0];
    const MovieItem& ep3 = episodes[1];
    check(doubleEp.episodeNumber == 1 && doubleEp.episodeNumberEnd == 2
            && doubleEp.episodeCode() == QStringLiteral("S01E01\u2013E02")
            && doubleEp.subtitle() == QStringLiteral("S01:E01\u2013E02")
            && doubleEp.title == QStringLiteral("The Doorway")
            && itemDisplaySubtitle(doubleEp) == QStringLiteral("S01:E01\u2013E02 · The Doorway")
            && ep3.episodeNumber == 3 && ep3.episodeNumberEnd == 0,
        "provider parses IndexNumberEnd into Spool episode range labels");

    PlayQueueController queue(nullptr);
    check(queue.playNow(episodes, 0) && queue.nextUnplayedEpisode(doubleEp).id == ep3.id,
        "multi-episode item advances directly to E03");
    // The player OSD reads "<series> · <episodeCode>" and the title off the
    // current queue entry.
    const QVariantMap playing = queue.currentEntry();
    check(playing.value(QStringLiteral("episodeCode")).toString() == QStringLiteral("S01E01\u2013E02")
            && playing.value(QStringLiteral("episodeNumberEnd")).toInt() == 2
            && playing.value(QStringLiteral("title")).toString() == QStringLiteral("The Doorway")
            && !playing.value(QStringLiteral("genericEpisodeTitle")).toBool(),
        "multi-episode queue entry carries the range code and shared title to the player");

    ItemStateLedger ledger;
    UserItemStateController itemState(&hub, &ledger, nullptr, nullptr, nullptr, nullptr);
    itemState.recordPlaybackStopped(doubleEp, doubleEp.id, doubleEp.runtimeTicks, true, ep3, 7);
    itemState.persistPlaybackWatched(doubleEp.id, 7);
    waitFor([&] { return fixture.playedItems.contains(QStringLiteral("journey-multi-episode")); },
        "finishing the multi-episode file marks the ranged item watched");
    SpoolTests::waitUntil([&] { return registry.inFlightOperations() == 0; }, "watched write settles before teardown");
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    check(fixture.unexpected.isEmpty(), "multi-episode flow generated no unexpected server requests");
    // Stop the source and its websocket before tearing down the fixture and
    // starting the next provider's test.
    registry.setAccountEnabled(accountId, false);
}

void testPlexMultiEpisode(ProviderRegistry& registry, SourceHub& hub)
{
    PlexMultiEpisodeFixture fixture;
    const QUrl originUrl(fixture.origin(), QUrl::StrictMode);

    auto *setup = qobject_cast<ProviderUiContext *>(registry.beginSetup(QStringLiteral("spool.plex")));
    require(setup, "open bundled Plex setup context");
    awaitCall("plex allowSetupOrigin", registry.allowSetupOrigin(setup->sourceId(), originUrl));
    const auto identity = awaitCall("plex identify",
        registry.callSource(
            setup->sourceId(), QStringLiteral("identify"), { { QStringLiteral("address"), fixture.origin() } }));
    const QString serverId = identity.value(QStringLiteral("id")).toString();
    require(!serverId.isEmpty(), "identify local Plex multi-episode fixture");

    const QVariantMap configuration { { QStringLiteral("server"), fixture.origin() },
        { QStringLiteral("serverId"), serverId }, { QStringLiteral("token"), QStringLiteral("fixture-token") },
        { QStringLiteral("userId"), QStringLiteral("fixture-user") },
        { QStringLiteral("serverName"), QStringLiteral("Plex Multi Fixture") },
        { QStringLiteral("userName"), QStringLiteral("Fixture viewer") }, { QStringLiteral("owned"), true } };
    const QString accountId = completeSetupAndWaitReady(registry, hub, setup,
        { { QStringLiteral("account"), QStringLiteral("fixture-user@") + serverId },
            { QStringLiteral("group"), serverId }, { QStringLiteral("label"), QStringLiteral("Fixture viewer") },
            { QStringLiteral("configuration"), configuration } },
        QStringLiteral("spool.plex"), "Plex source becomes ready");

    // Verify raw split items produce identical opaque mediaFileId (without leaking Part.file).
    const MovieItem rawEp1
        = awaitCall("plex details(101)", hub.fetchItemDetails(hub.scoped(accountId, QStringLiteral("101"))));
    const MovieItem rawEp2
        = awaitCall("plex details(102)", hub.fetchItemDetails(hub.scoped(accountId, QStringLiteral("102"))));
    const MovieItem rawEp3
        = awaitCall("plex details(103)", hub.fetchItemDetails(hub.scoped(accountId, QStringLiteral("103"))));
    require(!rawEp1.mediaFileId.isEmpty() && rawEp1.mediaFileId == rawEp2.mediaFileId
            && rawEp1.mediaFileId != rawEp3.mediaFileId && !rawEp1.mediaFileId.contains(QLatin1String("/tv/")),
        "bundled Plex provider emits identical opaque mediaFileId for split episodes sharing Part.file");

    // Verify SourceHub collapses split episodes into one S01E01-E02 entry.
    const auto episodes = awaitCall("plex fetchEpisodes(10, 11)",
        hub.fetchEpisodes(hub.scoped(accountId, QStringLiteral("10")), hub.scoped(accountId, QStringLiteral("11"))));
    require(episodes.size() == 2, "Plex split episodes sharing Part.file collapse into one range entry");
    const MovieItem& merged = episodes[0];
    const MovieItem& ep3 = episodes[1];
    require(merged.episodeNumber == 1 && merged.episodeNumberEnd == 2
            && merged.title == QStringLiteral("Part One / Part Two")
            && merged.episodeCode() == QStringLiteral("S01E01\u2013E02")
            && merged.coveredItemIds == QStringList({ rawEp1.id, rawEp2.id }) && ep3.id == rawEp3.id,
        "collapsed Plex entry exposes merged range, joined title and both covered ratingKeys");

    // Recently Added and search list a split file once, covering both items,
    // so marking that row watched reaches both.
    const auto latest = awaitCall("plex fetchLatestItems", hub.fetchLatestItems({}, 10));
    const auto found = awaitCall("plex searchItems", hub.searchItems(QStringLiteral("Part"), 10));
    require(latest.size() == 2 && latest[1].coveredItemIds == QStringList({ rawEp1.id, rawEp2.id }),
        "Recently Added lists a split Plex file once, covering both items");
    require(found.size() == 1 && found[0].coveredItemIds == QStringList({ rawEp1.id, rawEp2.id }),
        "search lists a split Plex file once, covering both items");

    // Verify PlayQueueController deduplicates even if raw uncollapsed Plex items are passed directly.
    PlayQueueController queue(nullptr);
    require(queue.playNow({ rawEp1, rawEp2, rawEp3 }, 1) && queue.count() == 2 && queue.currentIndex() == 0
            && queue.nextUnplayedEpisode(queue.currentItem()).id == rawEp3.id,
        "queue collapses raw Plex split items, starts on the merged file and advances to E03");

    // Verify finishing playback scrobbles BOTH covered ratingKeys on the Plex server.
    ItemStateLedger ledger;
    UserItemStateController itemState(&hub, &ledger, nullptr, nullptr, nullptr, nullptr);
    itemState.recordPlaybackStopped(merged, merged.id, merged.runtimeTicks, true, ep3, 9);
    itemState.persistPlaybackWatched(merged.id, 9);
    waitFor([&] { return fixture.scrobbled == QSet<QString> { QStringLiteral("101"), QStringLiteral("102") }; },
        "finishing a Plex multi-episode file scrobbles every covered episode item");
    itemState.setPlayed(merged.id, false, merged.coveredItemIds);
    waitFor([&] { return fixture.scrobbled.isEmpty(); },
        "un-watching a Plex multi-episode file unscrobbles every covered episode item");

    // Search, details and group playback hand over a split item alone. Played
    // to the end, it still marks the rest of its file watched.
    UserItemStateController lone(&hub, &ledger, nullptr, nullptr, nullptr, nullptr, &hub);
    lone.recordPlaybackStopped(rawEp2, rawEp2.id, rawEp2.runtimeTicks, true, ep3, 10);
    lone.persistPlaybackWatched(rawEp2.id, 10);
    waitFor([&] { return fixture.scrobbled == QSet<QString> { QStringLiteral("101"), QStringLiteral("102") }; },
        "finishing a lone Plex split item scrobbles every episode item of its file");
    SpoolTests::waitUntil(
        [&] { return registry.inFlightOperations() == 0; }, "Plex scrobble writes settle before teardown");
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    registry.setAccountEnabled(accountId, false);
}

} // namespace

SPOOL_TEST_MAIN("multi-episode-providers")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "create private multi-episode provider test directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());

    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "open private database");
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(directory.filePath(QStringLiteral("providers")));
    registry.setRuntimeEnvironment(
        { { QStringLiteral("id"), QStringLiteral("spool-multi-ep-test") },
            { QStringLiteral("name"), QStringLiteral("Spool multi-episode") },
            { QStringLiteral("app"), QStringLiteral("Spool") }, { QStringLiteral("version"), QStringLiteral("0.0.0") },
            { QStringLiteral("platform"), QStringLiteral("linux") },
            { QStringLiteral("locale"), QStringLiteral("en") } },
        {});
    registry.loadModules();
    const auto moduleVersion = [&](const QString& id) {
        for (const QVariant& entry : registry.modules()) {
            const QVariantMap map = entry.toMap();
            if (map.value(QStringLiteral("id")).toString() == id)
                return map.value(QStringLiteral("version")).toString();
        }
        return QString();
    };
    require(moduleVersion(QStringLiteral("spool.jellyfin")) == QStringLiteral("0.2.22")
            && moduleVersion(QStringLiteral("spool.emby")) == QStringLiteral("0.1.14")
            && moduleVersion(QStringLiteral("spool.plex")) == QStringLiteral("0.2.4"),
        "bundled Jellyfin, Emby and Plex providers expose their bumped versions");
    SourceHub hub(&registry);
    // Suppress idle 64 MB loopback bitrate probes during multi-episode tests.
    hub.setPlaybackActive(true);
    awaitCall("restore registry", registry.restore());

    testMediaBrowserMultiEpisode(registry, hub, AppJourney::MediaBrowserFixture::Flavour::Jellyfin);
    testMediaBrowserMultiEpisode(registry, hub, AppJourney::MediaBrowserFixture::Flavour::Emby);
    testPlexMultiEpisode(registry, hub);
    return 0;
}
