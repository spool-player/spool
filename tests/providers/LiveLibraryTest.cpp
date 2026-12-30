// Spool's own core against real servers that hold the library which
// tests/e2e/live_library_e2e.py makes: long lists, music, versions, downloads,
// plays the server counts, and a connection that goes away and comes back.
// Opt-in: SPOOL_LIVE_LIBRARY names the harness's description of its servers.
// Every check runs, whatever became of the one before, and says how it went.

#include "../app/AppTest.h"
#include "LiveServerSession.h"
#include "ProviderUnderTest.h"
#include "app/AppController.h"
#include "app/DownloadManager.h"
#include "app/UserItemStateController.h"
#include "cache/DatabaseManager.h"
#include "models/MovieGridModel.h"
#include "platform/NativeAppWindow.h"
#include "player/MpvVideoItem.h"
#include "player/PlayerController.h"
#include "provider/PlaybackSource.h"
#include "provider/SearchSource.h"
#include "providers/local/LocalProvider.h"

#include <QDateTime>
#include <QFile>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <cmath>
#include <functional>
#include <iostream>
#include <memory>

using namespace Spool;

namespace {

constexpr qint64 kSecond = 10'000'000;

struct Failed : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void check(bool condition, const QString& message)
{
    if (!condition)
        throw Failed(message.toStdString());
}

void eventually(const std::function<bool()>& condition, const QString& message, int milliseconds = 30000)
{
    check(SpoolTests::waitForCondition(condition, milliseconds), message);
}

QString joined(const QStringList& list, int most = 6)
{
    return list.mid(0, most).join(QStringLiteral(", ")) + (list.size() > most ? QStringLiteral(", …") : QString());
}

QStringList titles(const std::vector<MovieItem>& items)
{
    QStringList result;
    for (const MovieItem& item : items)
        result.append(item.title);
    return result;
}

// One server, asked directly rather than through Spool or the harness's proxy.
class Truth {
public:
    explicit Truth(const QJsonObject& server)
        : m_api(server.value("api").toString())
        , m_token(server.value("token").toString())
        , m_user(server.value("userId").toString())
        , m_provider(server.value("provider").toString())
    {
    }
    struct Row {
        int plays = 0;
        qint64 position = 0;
        qint64 playedAtMs = 0;
        bool played = false;
        bool favorite = false;
    };
    bool plex() const
    {
        return m_provider == QLatin1String("spool.plex");
    }
    bool emby() const
    {
        return m_provider == QLatin1String("spool.emby");
    }
    QByteArray call(const QByteArray& method, const QString& path, const QByteArray& body = {})
    {
        QNetworkRequest request { QUrl(m_api + path) };
        request.setTransferTimeout(20000);
        request.setRawHeader("Accept", "application/json");
        const QByteArray sign = "MediaBrowser Client=\"live-library\", Device=\"truth\", DeviceId=\"live-truth\", "
                                "Version=\"1\", Token=\""
            + m_token.toUtf8() + '"';
        if (plex())
            request.setRawHeader("X-Plex-Client-Identifier", "live-library-truth");
        else
            request.setRawHeader(emby() ? "X-Emby-Authorization" : "Authorization", sign);
        if (!body.isEmpty())
            request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        QNetworkReply *reply = m_network.sendCustomRequest(request, method, body);
        QCoro::waitFor(qCoro(reply).waitForFinished());
        reply->deleteLater();
        m_date = reply->rawHeader("Date");
        return reply->readAll();
    }
    Row row(const QString& scopedId)
    {
        const QString id = SourceHub::rawId(scopedId);
        if (plex()) {
            const QJsonObject item = QJsonDocument::fromJson(call("GET", "/library/metadata/" + id))
                                         .object()
                                         .value("MediaContainer")
                                         .toObject()
                                         .value("Metadata")
                                         .toArray()
                                         .first()
                                         .toObject();
            check(!item.isEmpty(), "Plex tells of the item");
            return { item.value("viewCount").toInt(), item.value("viewOffset").toInteger() * 10'000,
                item.value("lastViewedAt").toInteger() * 1000, item.value("viewCount").toInt() > 0,
                item.value("userRating").toDouble() > 0 };
        }
        const QJsonObject data = QJsonDocument::fromJson(call("GET", "/Users/" + m_user + "/Items/" + id))
                                     .object()
                                     .value("UserData")
                                     .toObject();
        check(!data.isEmpty(), "the server tells of the item");
        return { data.value("PlayCount").toInt(), data.value("PlaybackPositionTicks").toInteger(),
            QDateTime::fromString(data.value("LastPlayedDate").toString(), Qt::ISODateWithMs).toMSecsSinceEpoch(),
            data.value("Played").toBool(), data.value("IsFavorite").toBool() };
    }
    // As another client of the same viewer.
    void setFavorite(const QString& scopedId, bool favorite)
    {
        const QString id = SourceHub::rawId(scopedId);
        if (plex())
            call("PUT",
                "/:/rate?identifier=com.plexapp.plugins.library&rating=" + QString::number(favorite ? 10 : -1)
                    + "&key=" + id);
        else
            call(favorite ? "POST" : "DELETE", "/Users/" + m_user + "/FavoriteItems/" + id);
    }
    void setPlayed(const QString& scopedId, bool played)
    {
        const QString id = SourceHub::rawId(scopedId);
        if (plex())
            call("GET",
                QLatin1String(played ? "/:/scrobble" : "/:/unscrobble")
                    + "?identifier=com.plexapp.plugins.library&key=" + id);
        else
            call(played ? "POST" : "DELETE", "/Users/" + m_user + "/PlayedItems/" + id);
    }

    // The account's right to download, as an administrator sets it.
    void letDownload(bool allowed)
    {
        QJsonObject policy
            = QJsonDocument::fromJson(call("GET", "/Users/" + m_user)).object().value("Policy").toObject();
        check(!policy.isEmpty(), "the server tells of the account's rights");
        policy.insert("EnableContentDownloading", allowed);
        call("POST", "/Users/" + m_user + "/Policy", QJsonDocument(policy).toJson(QJsonDocument::Compact));
    }

private:
    QString m_api;
    QString m_token;
    QString m_user;
    QString m_provider;
    QByteArray m_date;
    QNetworkAccessManager m_network;
};

// Stands in for the render thread that hands mpv a picture: films run on the
// clock of their silent sound, and nothing is drawn.
class Screen {
public:
    Screen()
    {
        QObject::connect(&m_frame, &QTimer::timeout, &m_item, [this] {
            const auto pending = m_item.takePendingHandle();
            if (!pending.dirty)
                return;
            m_link->context = pending.core ? reinterpret_cast<mpv_render_context *>(this) : nullptr;
            for (const auto& completed : { pending.attachCompleted, pending.releaseCompleted })
                if (completed)
                    *completed = true;
            emit m_item.renderContextHandoffCompleted();
        });
        m_frame.start(2);
    }

private:
    MpvVideoItem m_item;
    // Held as a renderer does, or the item takes it that there is none.
    const std::shared_ptr<MpvVideoItem::RenderLink> m_link = m_item.m_renderLink;
    QTimer m_frame;
};

// Spool without its pages.
class App {
public:
    Screen screen;
    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    std::unique_ptr<DownloadManager> downloads;
    std::unique_ptr<LocalProvider> offline;
    std::unique_ptr<NativeAppWindow> window;
    std::unique_ptr<PlayerController> player;
    std::unique_ptr<AppController> app;
    QStringList said;
    int stale = 0;
    int queueFailures = 0;

    App()
    {
        check(directory.isValid(), "a directory for the installation");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        check(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "the database opens");
        registry = std::make_unique<ProviderRegistry>(&database);
        const QString installs = directory.filePath(QStringLiteral("providers"));
        SpoolTests::installProvidersUnderTest(database, installs);
        registry->setInstallDirectory(installs);
        registry->setRuntimeEnvironment(
            { { "id", "spool-live-library" }, { "name", "Spool live library" }, { "app", "Spool" },
                { "version", "0.0.0" }, { "platform", "linux" }, { "locale", "en" } },
            {});
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        const QString root = directory.filePath(QStringLiteral("data"));
        downloads = std::make_unique<DownloadManager>(hub.get(), root);
        offline = std::make_unique<LocalProvider>(QStringLiteral("spool-downloads"), QStringList {}, nullptr,
            downloads->libraryFiles(), root + QStringLiteral("/offline-state"));
        hub->addSource(offline.get());
        QObject::connect(downloads.get(), &DownloadManager::libraryChanged, offline.get(),
            [this] { offline->setDownloadedFiles(downloads->libraryFiles()); });
        window = std::make_unique<NativeAppWindow>(QStringLiteral("live-library-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        QFile config(directory.filePath(QStringLiteral("mpv.conf")));
        check(config.open(QIODevice::WriteOnly) && config.write("ao=null\nvo=null\n") > 0, "a silent mpv");
        config.close();
        app = std::make_unique<AppController>(&database, hub.get(), nullptr, player.get());
        app->attachDownloads(downloads.get());
        QObject::connect(
            downloads.get(), &DownloadManager::downloadStateRead, offline.get(), &LocalProvider::setDownloadState);
        QObject::connect(app.get(), &AppController::toastMessage, app.get(),
            [this](const QString& text, bool) { said.append(text); });
        QObject::connect(hub.get(), &SourceHub::accountEvent, app.get(),
            [this](const QString&, const QString& type, const QVariantMap& payload) {
                stale += type == u"userStateStale";
                queueFailures += type == u"playbackQueueStatus"
                    && payload.value(QStringLiteral("state")) == QStringLiteral("unavailable");
            });
        app->initialize();
        eventually([this] { return app->initialized(); }, "Spool initializes");
        // Once the settings are read: loading them applies the saved choice.
        app->settings()->setValue(QStringLiteral("playback/mpvConfigDirectory"), directory.path());
        app->settings()->setValue(QStringLiteral("playback/mpvConfigMode"), QStringLiteral("custom"));
        QCoro::waitFor(registry->restore());
        // As main() connects them.
        QObject::connect(app->settings(), &SettingsController::playbackPreferencesChanged, hub.get(),
            &SourceHub::setPlaybackPreferences);
        hub->setPlaybackPreferenceResolver([settings = app->settings()](const QString& account) {
            const auto get
                = [&](const char *key) { return settings->effectiveValue(QString::fromLatin1(key), account); };
            return QVariantMap { { "preferredMaxBitrate",
                                     get("playback/manualStreamingBitrate").toBool()
                                         ? get("playback/maxStreamingBitrateMbps").toLongLong() * 1000000
                                         : qint64(0) },
                { "unlimitedLocalNetwork", get("playback/unlimitedLocalBitrate") },
                { "preferRemux", get("playback/preferRemux") },
                { "preferredMaxHeight", get("playback/maxStreamingHeight").toInt() } };
        });
        // The servers are on this machine, and the limit is what is checked.
        app->settings()->setValue(QStringLiteral("playback/unlimitedLocalBitrate"), false);
        // Neither the next episode nor a measured limit takes part in a check.
        app->settings()->setValue(QStringLiteral("playback/manualStreamingBitrate"), true);
        limit(1000);
    }
    ~App()
    {
        app->shutdown();
        app->finishReports(3000);
        app.reset();
        player.reset();
    }

    void limit(int megabits)
    {
        app->settings()->setValue(QStringLiteral("playback/maxStreamingBitrateMbps"), megabits);
        SpoolTests::turn(50);
    }

    // Plays, and waits until the file runs.
    void play(const std::function<void()>& press, const QString& itemId)
    {
        said.clear();
        press();
        eventually(
            [&] {
                return (itemId.isEmpty() || player->playbackItemId() == itemId) && player->playbackStarted()
                    && !app->playbackStarting();
            },
            "it plays; Spool said: " + joined(said) + player->errorText() + ' '
                + app->playProblem().value(QStringLiteral("issue")).toMap().value(QStringLiteral("title")).toString(),
            40000);
    }
    void stop()
    {
        app->stopPlayback();
        eventually([&] { return !player->sessionActive(); }, "playback stops");
        app->finishReports(5000);
    }
    void seek(double seconds)
    {
        player->seek(seconds);
        eventually([&] { return !player->seeking() && std::abs(player->positionSeconds() - seconds) < 6; },
            QStringLiteral("a jump to %1 s arrives; it stands at %2 s").arg(seconds).arg(player->positionSeconds()));
        const double from = player->positionSeconds();
        eventually([&] { return player->positionSeconds() > from + 1.0; },
            QStringLiteral("it plays on after the jump to %1 s").arg(seconds));
    }
    // Every row of a listing, page by page as the grid asks for them.
    std::vector<MovieItem> all(const BrowseDescriptor& descriptor, const QVariantMap& query = {})
    {
        std::vector<MovieItem> rows;
        std::optional<QString> cursor;
        for (int guard = 0; guard < 100; ++guard) {
            PagedMovieItems page
                = QCoro::waitFor(hub->fetchBrowsePage(descriptor, int(rows.size()), 72, query, cursor));
            rows.insert(rows.end(), page.items.begin(), page.items.end());
            if (page.exhausted || !page.nextCursor)
                break;
            cursor = page.nextCursor;
        }
        return rows;
    }
    // Asks one server: across several a search shows one copy of a title, whichever leads.
    MovieItem find(const QString& title, const QString& type, const QString& account)
    {
        QStringList seen;
        for (MovieItem item : QCoro::waitFor(hub->source(account)->search()->searchItems(title, 80))) {
            seen.append(item.itemType + ' ' + item.title);
            // A server without a film's data may leave the year in its name.
            if ((item.title == title || item.title.startsWith(title + QStringLiteral(" ("))) && item.itemType == type)
                return details(SourceHub::scoped(account, SourceHub::rawId(item.id)));
        }
        throw Failed(("search for \"" + title + "\" finds no " + type + "; found: " + joined(seen)).toStdString());
    }
    MovieItem details(const QString& id)
    {
        return QCoro::waitFor(hub->fetchItemDetails(id));
    }
    // Opens a container as its card does, and loads every row of it.
    std::vector<MovieItem> open(const MovieItem& container)
    {
        MovieGridModel shelf { hub->itemStates() };
        shelf.setMovies({ container });
        app->playFromModel(&shelf, 0);
        // Until then the grid holds the listing before this one.
        eventually([&] { return app->browse()->descriptor().id == container.id; }, "the page opens");
        return loadGrid();
    }
    std::vector<MovieItem> loadGrid()
    {
        auto *browse = app->browse();
        eventually([&] { return browse->rowCount() > 0 && !browse->loadingMore(); }, "the page has rows");
        for (int guard = 0; guard < 200; ++guard) {
            int missing = -1;
            for (int row = 0; row < browse->rowCount() && missing < 0; ++row)
                if (browse->itemAt(row).id.isEmpty())
                    missing = row;
            if (missing >= 0) {
                browse->prefetchVisibleRange(missing, std::min(missing + 20, browse->rowCount() - 1));
                eventually([&] { return !browse->itemAt(missing).id.isEmpty(); }, "a row in the middle loads");
            } else if (browse->hasMore()) {
                const int before = browse->rowCount();
                eventually(
                    [&] {
                        browse->prefetchNextPage();
                        return browse->rowCount() > before || !browse->hasMore();
                    },
                    "the next page loads");
            } else {
                break;
            }
        }
        std::vector<MovieItem> rows;
        for (int row = 0; row < browse->rowCount(); ++row)
            rows.push_back(browse->itemAt(row));
        return rows;
    }
};

class Checks {
public:
    Checks(App& app, QJsonObject description)
        : f(app)
        , about(std::move(description))
    {
        const QStringList chosen = qEnvironmentVariable("SPOOL_LIVE_STEPS").split(QLatin1Char(','), Qt::SkipEmptyParts);
        only = QSet<QString>(chosen.begin(), chosen.end());
    }

    int run()
    {
        const QJsonArray servers = about.value("servers").toArray();
        for (const QJsonValue& value : servers) {
            server = value.toObject();
            truth = std::make_unique<Truth>(server);
            const auto id = signIn();
            accounts.append(id);
        }
        for (qsizetype i = 0; i < servers.size(); ++i) {
            server = servers.at(i).toObject();
            truth = std::make_unique<Truth>(server);
            account = accounts.at(i);
            name = server.value("name").toString();
            f.registry->useAccount(account);
            step("collection", [this] { collection(); });
            step("random", [this] { random(); });
            step("playlist", [this] { playlist(); });
            step("artist", [this] { artist(); });
            step("album120", [this] { longAlbum(); });
            step("loud-song", [this] { loudSong(); });
            step("place-long-song", [this] { keepsPlace(QStringLiteral("Night Set"), "Audio", 700); });
            step("place-audiobook", [this] { audiobook(); });
            step("place-short-song", [this] { shortSong(); });
            step("count-film", [this] { countFilm(); });
            step("count-song", [this] { countSong(); });
            step("count-skipped", [this] { countSkipped(); });
            step("versions", [this] { versions(); });
            step("version-instead", [this] { versionInstead(); });
            step("version-places", [this] { versionPlaces(); });
            if (server.contains("marks"))
                step("version-marks", [this] { versionMarks(); });
            if (truth->emby())
                step("dropped-streams", [this] { droppedStreams(); });
            step("specials", [this] { specials(); });
            step("cut", [this] { cut(); });
            step("offline-play", [this] { offlinePlay(); });
            step("download-version", [this] { downloadVersion(); });
            step("download-song", [this] { downloadSong(QStringLiteral("Yarrow"), "Audio", 240); });
            step("download-audiobook",
                [this] { downloadSong(QStringLiteral("The Long Shore - Part 1"), bookType(), 1320); });
            step("download-song-converted", [this] { downloadSongConverted(); });
            step("download-lists", [this] { downloadLists(); });
            if (!truth->plex())
                step("download-denied", [this] { downloadDenied(); });
            step("download-restart", [this] { downloadRestart(QStringLiteral("Long Harbor"), "Movie", 420, 5); });
            step("download-song-restart", [this] { downloadRestart(QStringLiteral("Night Set"), "Audio", 1500, 3); });
            step("download-converted", [this] { downloadConverted(); });
        }
        if (servers.size() > 1) {
            name = QStringLiteral("both");
            step("person", [this] { person(); });
        }
        std::cout << "live-library: " << passed << " passed, " << failed << " failed" << std::endl;
        return failed ? 1 : 0;
    }

private:
    void step(const char *what, const std::function<void()>& body)
    {
        if (!only.isEmpty() && !only.contains(QLatin1String(what)))
            return;
        if (!server.value("downloads").toBool(true)
            && (qstrncmp(what, "download", 8) == 0 || qstrcmp(what, "offline-play") == 0)) {
            std::cout << "live-library skip " << name.toStdString() << ' ' << what
                      << ": this server allows no downloads" << std::endl;
            return;
        }
        notes.clear();
        QString outcome;
        try {
            body();
        } catch (const std::exception& error) {
            outcome = QString::fromUtf8(error.what());
        }
        if (const int failures = std::exchange(f.queueFailures, 0))
            note(QStringLiteral("the server's queue failed %1 times").arg(failures));
        std::cout << "live-library " << (outcome.isEmpty() ? "ok   " : "FAIL ") << name.toStdString() << ' ' << what
                  << (notes.isEmpty() ? "" : " [") << notes.join(QStringLiteral("; ")).toStdString()
                  << (notes.isEmpty() ? "" : "]") << (outcome.isEmpty() ? "" : ": ") << outcome.toStdString()
                  << std::endl;
        outcome.isEmpty() ? ++passed : ++failed;
        // What a failed check left behind is not the next one's.
        control("restore");
        control("rate/0");
        f.limit(1000);
        if (f.player->sessionActive())
            f.app->stopPlayback();
        SpoolTests::waitForCondition([&] { return !f.player->sessionActive(); }, 5000);
    }
    void note(const QString& text)
    {
        notes.append(text);
    }
    QByteArray control(const QString& what)
    {
        QNetworkRequest request { QUrl(about.value("control").toString() + '/' + name + '/' + what) };
        QNetworkReply *reply = m_network.get(request);
        QCoro::waitFor(qCoro(reply).waitForFinished());
        reply->deleteLater();
        return reply->readAll();
    }

    QString signIn()
    {
        const QString origin = server.value("origin").toString();
        if (!truth->plex())
            return LiveServer::signIn(*f.registry, *f.hub,
                { server.value("provider").toString(), server.value("name").toString(), origin,
                    server.value("user").toString(), server.value("password").toString() });
        // The cloud sign-in is outside the harness, as in plex-provider-compatibility.
        auto *setup = qobject_cast<ProviderUiContext *>(f.registry->beginSetup(QStringLiteral("spool.plex")));
        check(setup, "Plex offers its setup");
        QCoro::waitFor(f.registry->allowSetupOrigin(setup->sourceId(), QUrl(origin)));
        const QString id = QCoro::waitFor(
            f.registry->callSource(setup->sourceId(), QStringLiteral("identify"), { { "address", origin } }))
                               .value(QStringLiteral("id"))
                               .toString();
        QString added;
        QObject::connect(
            f.registry.get(), &ProviderRegistry::accountAdded, f.registry.get(),
            [&added](const QString& account) { added = account; }, Qt::SingleShotConnection);
        setup->complete({ { "account", "fixture-user@" + id }, { "group", id }, { "label", "Fixture viewer" },
            { "configuration",
                QVariantMap { { "server", origin }, { "serverId", id }, { "token", "fixture-token" },
                    { "userId", "fixture-user" }, { "serverName", "Fixture PMS" }, { "userName", "Fixture viewer" },
                    { "owned", true } } } });
        eventually(
            [&] { return f.hub->source(added) && f.hub->source(added)->ready(); }, "the Plex account starts", 20000);
        return added;
    }

    // Kept: once a title is downloaded a search may show the copy here instead.
    MovieItem find(const QString& title, const char *type)
    {
        MovieItem& item = found[account + title + QLatin1String(type)];
        if (item.id.isEmpty())
            item = f.find(title, QLatin1String(type), account);
        return item;
    }

    void collection()
    {
        const QStringList wanted = server.value("collection").toVariant().toStringList();
        MovieItem box;
        box.id = SourceHub::scoped(account, server.value("collectionId").toString());
        box.itemType = QStringLiteral("BoxSet");
        box.title = QStringLiteral("The Shelf");
        const QStringList shown = titles(f.open(box));
        note(QStringLiteral("%1 of %2").arg(shown.size()).arg(wanted.size()));
        check(QSet<QString>(shown.begin(), shown.end()).size() == wanted.size() && shown.size() == wanted.size(),
            "the collection is complete");
        for (qsizetype i = 0; i < wanted.size(); ++i)
            check(shown.at(i) == wanted.at(i),
                QStringLiteral("the server's order holds; row %1 is %2, not %3").arg(i).arg(shown.at(i), wanted.at(i)));
    }

    // The large one, once Home knows it.
    QString filmLibrary()
    {
        const QString id = SourceHub::scoped(account, server.value("filmLibraryId").toString());
        QStringList known;
        const bool listed = SpoolTests::waitForCondition(
            [&] {
                known.clear();
                for (const LibraryItem& library : f.app->libraries()->libraries())
                    known.append(library.id);
                return known.contains(id);
            },
            20000);
        check(listed, "Home lists the library; it has " + joined(known) + " and not " + id);
        return id;
    }

    void random()
    {
        const QString library = filmLibrary();
        const auto visit = [&](const QString& seed = {}) {
            check(f.app->openLibraryById(library, seed), "the library opens");
            if (f.app->browse()->query().value(QStringLiteral("sortBy")).toString() != u"Random") {
                eventually([&] { return f.app->browse()->rowCount() > 0; }, "the library lists something");
                f.app->browse()->setSort(QStringLiteral("Random"), QStringLiteral("Ascending"));
                SpoolTests::turn(300);
            }
            QStringList ids;
            for (const MovieItem& item : f.loadGrid())
                ids.append(item.id);
            return ids;
        };
        const int films = server.value("films").toInt();
        const QStringList first = visit();
        const QString seed = f.app->browse()->seed();
        const auto distinct = [](const QStringList& ids) { return QSet<QString>(ids.begin(), ids.end()).size(); };
        note(QStringLiteral("%1 rows, %2 different, of %3").arg(first.size()).arg(distinct(first)).arg(films));
        check(first.size() == films && distinct(first) == films, "every film once");
        const QStringList second = visit();
        check(distinct(second) == films, QStringLiteral("every film once again; %1").arg(distinct(second)));
        check(first != second, "a new order at the next visit");
        const QStringList back = visit(seed);
        note(back == first ? "Back keeps the order" : "Back has another order");
        f.app->openLibraryById(library);
        f.app->browse()->setSort(QStringLiteral("SortName"), QStringLiteral("Ascending"));
        SpoolTests::turn(300);
    }

    void playlist()
    {
        const QStringList wanted = server.value("playlist").toVariant().toStringList();
        MovieItem list;
        list.id = SourceHub::scoped(account, server.value("playlistId").toString());
        list.itemType = QStringLiteral("Playlist");
        const auto rows = f.open(list);
        check(titles(rows) == wanted, "the playlist's order; it is " + joined(titles(rows), 12));
        f.play([&] { f.app->playModel(f.app->browse()->items()); }, rows.front().id);
        eventually([&] { return f.app->playQueue()->count() == wanted.size(); }, "the whole playlist is queued");
        QStringList queued;
        for (int row = 0; row < f.app->playQueue()->count(); ++row)
            queued.append(f.app->playQueue()->itemAt(row).title);
        f.stop();
        check(queued == wanted, "the queue keeps it; it is " + joined(queued, 12));
    }

    void artist()
    {
        const MovieItem person = find(QStringLiteral("Vera Quill"), "MusicArtist");
        const QStringList shown = titles(f.open(person));
        note(joined(shown, 20));
        for (const char *album : { "Twelve Metals", "Loud Room", "Night Set" })
            check(shown.count(QLatin1String(album)) >= 1, QStringLiteral("the page lists ") + QLatin1String(album));
        const QStringList other = titles(f.open(find(QStringLiteral("Otto Lindqvist"), "MusicArtist")));
        check(other.contains(QStringLiteral("Hundred and Twenty")), "the other artist's page lists his album");
        check(!other.contains(QStringLiteral("Loud Room")), "and none that he is not on");
    }

    void longAlbum()
    {
        const MovieItem song = find(QStringLiteral("Piece 060"), "Audio");
        MovieGridModel shelf { f.hub->itemStates() };
        shelf.setMovies({ song });
        f.play([&] { f.app->playFromModel(&shelf, 0); }, song.id);
        auto *queue = f.app->playQueue();
        SpoolTests::waitForCondition([&] { return queue->count() == 120; }, 20000);
        note(QStringLiteral("%1 songs").arg(queue->count()));
        QStringList queued;
        for (int row = 0; row < queue->count(); ++row)
            queued.append(queue->itemAt(row).title);
        const int current = queue->currentIndex();
        f.stop();
        check(queued.size() == 120, "the whole album is queued around the song");
        for (int row = 0; row < 120; ++row)
            check(queued.at(row) == QStringLiteral("Piece %1").arg(119 - row, 3, 10, QLatin1Char('0')),
                QStringLiteral("album order; row %1 is %2").arg(row).arg(queued.at(row)));
        check(current == 59, QStringLiteral("the tapped song is current; row %1 is").arg(current));
    }

    void loudSong()
    {
        const MovieItem song = find(QStringLiteral("Static Wall"), "Audio");
        f.limit(5);
        f.play([&] { f.app->playItemId(song.id, true); }, song.id);
        note(f.player->playbackMethod() + QStringLiteral(", %1 s").arg(f.player->durationSeconds(), 0, 'f', 1));
        check(!f.player->playbackMethod().contains(u"Direct"), "the server converts it");
        check(std::abs(f.player->durationSeconds() - 270) < 2, "its length is right");
        eventually([&] { return f.player->positionSeconds() > 2; }, "it runs");
        f.seek(200);
        f.seek(30);
        f.seek(120);
        f.stop();
    }

    void keepsPlace(const QString& title, const char *type, int at)
    {
        const MovieItem item = find(title, type);
        // Its album's list, open since before the play.
        MovieGridModel list { f.hub->itemStates() };
        list.setMovies({ item });
        f.play([&] { f.app->playItemId(item.id, true); }, item.id);
        note(f.player->playbackMethod());
        f.seek(at);
        const double left = f.player->positionSeconds();
        f.stop();
        Truth::Row row;
        const bool kept = SpoolTests::waitForCondition(
            [&] {
                row = truth->row(item.id);
                return std::abs(double(row.position) / kSecond - left) < 5;
            },
            8000);
        note(QStringLiteral("the server has %1 s").arg(row.position / kSecond));
        f.play([&] { f.app->playItemId(item.id); }, item.id);
        eventually([&] { return f.player->sampledPositionSeconds().has_value(); }, "it runs again");
        const double begins = f.player->positionSeconds();
        f.stop();
        note(QStringLiteral("left at %1 s, began at %2 s").arg(left, 0, 'f', 0).arg(begins, 0, 'f', 0));
        f.play([&] { f.app->playFromModel(&list, 0); }, item.id);
        eventually([&] { return f.player->sampledPositionSeconds().has_value(); }, "it runs from its list");
        note(QStringLiteral("from a list at %1 s").arg(f.player->positionSeconds(), 0, 'f', 0));
        f.stop();
        // Jellyfin itself keeps no place in what it calls a song, however long.
        const bool jellyfinSong
            = server.value("provider") == QLatin1String("spool.jellyfin") && qstrcmp(type, "Audio") == 0;
        check(kept || jellyfinSong, "the server keeps the place too");
        check(std::abs(begins - left) < 8 || jellyfinSong, "it goes on where it was left");
    }

    const char *bookType() const
    {
        return server.value("provider") == QLatin1String("spool.jellyfin") ? "AudioBook" : "Audio";
    }
    void audiobook()
    {
        keepsPlace(QStringLiteral("The Long Shore - Part 1"), bookType(), 600);
    }

    void shortSong()
    {
        const MovieItem song = find(QStringLiteral("Zinc"), "Audio");
        f.play([&] { f.app->playItemId(song.id, true); }, song.id);
        f.seek(120);
        f.stop();
        SpoolTests::turn(1500);
        const Truth::Row row = truth->row(song.id);
        note(QStringLiteral("the server has %1 s").arg(row.position / kSecond));
        // The libraries of Emby and Plex are set to resume audio here: then they keep one in every song.
        check(row.position == 0 || server.value("provider") != QLatin1String("spool.jellyfin"),
            "the server keeps no place");
        f.play([&] { f.app->playItemId(song.id); }, song.id);
        eventually([&] { return f.player->sampledPositionSeconds().has_value(); }, "it runs again");
        const double begins = f.player->positionSeconds();
        f.stop();
        check(begins < 10, QStringLiteral("it begins at the start, not at %1 s").arg(begins));
    }

    int playsAfter(const QString& id, int before)
    {
        SpoolTests::waitForCondition([&] { return truth->row(id).plays > before; }, 8000);
        // A second one would follow at once.
        SpoolTests::turn(2500);
        return truth->row(id).plays - before;
    }

    void countFilm()
    {
        const MovieItem film = find(QStringLiteral("Amber Anchor"), "Movie");
        const int before = truth->row(film.id).plays;
        f.play([&] { f.app->playItemId(film.id, true); }, film.id);
        eventually([&] { return !f.player->sessionActive(); }, "the film ends");
        f.app->finishReports(5000);
        const int plays = playsAfter(film.id, before);
        note(QStringLiteral("%1 plays").arg(plays));
        check(plays == 1 && truth->row(film.id).played, "watched to its end it counts once");
    }

    void countSong()
    {
        const MovieItem song = find(QStringLiteral("Umber"), "Audio");
        const int before = truth->row(song.id).plays;
        f.play([&] { f.app->playItemId(song.id, true); }, song.id);
        eventually([&] { return f.player->playbackItemId() != song.id || !f.player->sessionActive(); }, "the song ends",
            70000);
        const int plays = playsAfter(song.id, before);
        f.stop();
        note(QStringLiteral("%1 plays").arg(plays));
        check(plays == 1, "heard to its end it counts once");
    }

    void countSkipped()
    {
        const MovieItem song = find(QStringLiteral("Saffron"), "Audio");
        const Truth::Row before = truth->row(song.id);
        MovieGridModel shelf { f.hub->itemStates() };
        shelf.setMovies({ song });
        f.play([&] { f.app->playFromModel(&shelf, 0); }, song.id);
        eventually([&] { return f.app->playQueue()->count() == 12; }, "its album is queued");
        eventually([&] { return f.player->positionSeconds() > 3; }, "it runs");
        f.play([&] { f.app->playQueueNext(); }, {});
        eventually([&] { return f.player->playbackItemId() != song.id; }, "the next song plays");
        const QString next = f.player->playbackItemId();
        SpoolTests::turn(2000);
        f.stop();
        SpoolTests::turn(3000);
        const Truth::Row after = truth->row(song.id);
        note(QStringLiteral("skipped song %1 plays").arg(after.plays - before.plays));
        // Jellyfin and Emby themselves count a song as soon as a client says that it plays.
        check(!truth->plex()
                || (after.plays == before.plays && after.played == before.played && !truth->row(next).played),
            "a skipped song counts as no play");
    }

    QString playingFile() const
    {
        return f.app->streamingQualitySource().value(QStringLiteral("sourceId")).toString();
    }
    // The version that plays, by the name of its file's height.
    QString playing(const MovieItem& film)
    {
        for (const MediaSourceInfo& source : film.mediaSources)
            if (source.id == playingFile())
                return heightOf(source) > 1080 ? QStringLiteral("4K") : QStringLiteral("HD");
        return QStringLiteral("none of the film's");
    }
    static int heightOf(const MediaSourceInfo& source)
    {
        int height = 0;
        for (const MediaStreamInfo& stream : source.streams)
            if (stream.type == u"Video")
                height = std::max(height, stream.height);
        return height;
    }
    static const MediaSourceInfo& version(const MovieItem& film, bool large)
    {
        for (const MediaSourceInfo& source : film.mediaSources)
            if ((heightOf(source) > 1080) == large)
                return source;
        throw Failed("the film has both versions");
    }

    void versions()
    {
        const MovieItem film = f.details(find(QStringLiteral("Twin Cuts"), "Movie").id);
        check(film.mediaSources.size() == 2, QStringLiteral("two versions; %1").arg(film.mediaSources.size()));
        const MediaSourceInfo& large = version(film, true);
        const MediaSourceInfo& small = version(film, false);
        note(QStringLiteral("4K %1 Mb/s, HD %2 Mb/s, %3 first")
                .arg(large.bitRate / 1e6, 0, 'f', 1)
                .arg(small.bitRate / 1e6, 0, 'f', 1)
                .arg(film.mediaSources.front().id == large.id ? "4K" : "HD"));
        check(std::abs(double(large.runtimeTicks) / kSecond - 720) < 2
                && std::abs(double(small.runtimeTicks) / kSecond - 600) < 2,
            "each version has its own length");
        f.play([&] { f.app->playItemId(film.id, true); }, film.id);
        const QString first = playing(film);
        const QString file = playingFile();
        const QString method = f.player->playbackMethod();
        f.stop();
        note("no limit: " + first + ' ' + method);
        check(file == film.mediaSources.front().id, "without a limit the first file plays");
        // The other cut is no stand-in, so the same file is converted.
        f.limit(5);
        f.play([&] { f.app->playItemId(film.id, true); }, film.id);
        const QString limited = playing(film);
        const QString how = f.player->playbackMethod();
        f.stop();
        note("5 Mb/s: " + limited + ' ' + how);
        check(limited == u"4K" && how.startsWith(u"Converted"), "over the limit the first cut is converted");
    }

    void versionInstead()
    {
        const MovieItem film = f.details(find(QStringLiteral("Equal Measure"), "Movie").id);
        QStringList files;
        for (const MediaSourceInfo& source : film.mediaSources)
            files.append(described(source));
        note(joined(files));
        check(film.mediaSources.size() == 3, "three versions");
        const auto plays = [&](int megabits) {
            f.limit(megabits);
            f.play([&] { f.app->playItemId(film.id, true); }, film.id);
            QString file = QStringLiteral("none of the film's");
            for (const MediaSourceInfo& source : film.mediaSources)
                if (source.id == playingFile())
                    file = described(source);
            file += ' ' + f.player->playbackMethod();
            f.stop();
            note(QStringLiteral("%1 Mb/s: ").arg(megabits) + file);
            return file;
        };
        check(plays(1000).startsWith(files.front()), "without a limit the first file plays");
        const QString limited = plays(5);
        // Plex may repackage a file that needs no conversion.
        const auto& smaller = film.mediaSources.back();
        check(limited.startsWith(described(smaller)) && described(smaller) != files.at(1)
                && !limited.contains(u"Converted"),
            "over it the smaller file of the same language does");
    }
    static QString described(const MediaSourceInfo& source)
    {
        QString language;
        for (const MediaStreamInfo& stream : source.streams)
            if (stream.type == u"Audio")
                language = stream.language;
        return QStringLiteral("%1p %2").arg(heightOf(source)).arg(language);
    }

    void versionPlaces()
    {
        const MovieItem film = f.details(find(QStringLiteral("Twin Cuts"), "Movie").id);
        const MediaSourceInfo& large = version(film, true);
        const MediaSourceInfo& small = version(film, false);
        f.app->content()->loadItemDetail(film.id);
        eventually(
            [&] {
                return f.app->content()->detailItem().id == film.id
                    && f.app->content()->detailItem().mediaSources.size() == 2;
            },
            "the film's page opens");
        f.play([&] { f.app->selectVersion(film.id, large.id, false, true); }, film.id);
        check(playing(film) == u"4K", "the chosen version plays; " + playing(film));
        check(std::abs(f.player->durationSeconds() - 720) < 2, "with its own length");
        // Emby measures a place by the length of the film's main file: past nine
        // tenths of the shorter cut it would call the longer one watched.
        const int left = server.value("provider") == QLatin1String("spool.emby") ? 500 : 640;
        f.seek(left);
        f.stop();
        const Truth::Row row = truth->row(film.id);
        note(QStringLiteral("server has %1 s").arg(row.position / kSecond));
        f.play([&] { f.app->playItemId(film.id); }, film.id);
        eventually([&] { return f.player->sampledPositionSeconds().has_value(); }, "it runs again");
        const double begins = f.player->positionSeconds();
        const QString again = playing(film);
        f.stop();
        note(QStringLiteral("again: %1 at %2 s").arg(again).arg(begins, 0, 'f', 0));
        check(again == u"4K" && std::abs(begins - left) < 10, "the same version goes on at its place");
        f.app->content()->loadItemDetail(film.id);
        eventually([&] { return !f.app->content()->detailItemBusy(); }, "the page is up to date");
        f.play([&] { f.app->selectVersion(film.id, small.id, false, false); }, film.id);
        const double other = f.player->positionSeconds();
        const QString third = playing(film);
        f.stop();
        note(QStringLiteral("other cut: %1 at %2 s").arg(third).arg(other, 0, 'f', 0));
        check(third == u"HD" && other < 10, "the other cut begins at its start");
        f.app->selectVersion(film.id, {}, false, true);
        SpoolTests::waitForCondition([&] { return f.player->playbackStarted(); }, 20000);
        f.stop();
    }

    // The harness gave each cut an opening of its own.
    void versionMarks()
    {
        const MovieItem film = f.details(find(QStringLiteral("Twin Cuts"), "Movie").id);
        f.app->content()->loadItemDetail(film.id);
        eventually(
            [&] {
                return f.app->content()->detailItem().id == film.id
                    && f.app->content()->detailItem().mediaSources.size() == 2;
            },
            "the film's page opens");
        for (const bool large : { true, false }) {
            const QJsonArray opening = server.value("marks").toObject().value(large ? "2160p" : "1080p").toArray();
            f.play([&] { f.app->selectVersion(film.id, version(film, large).id, false, true); }, film.id);
            f.seek(opening.at(0).toInt() + 3);
            SpoolTests::waitForCondition([&] { return !f.player->activeSegmentType().isEmpty(); }, 5000);
            note(QStringLiteral("%1: %2 until %3 s")
                    .arg(playing(film), f.player->activeSegmentType())
                    .arg(f.player->activeSegmentEndSeconds()));
            const double end = f.player->activeSegmentEndSeconds();
            f.stop();
            check(std::abs(end - opening.at(1).toInt()) < 1, "the marks are those of the version that plays");
        }
        f.app->selectVersion(film.id, {}, false, true);
        SpoolTests::waitForCondition([&] { return f.player->playbackStarted(); }, 20000);
        f.stop();
    }

    // Emby sometimes answers 500 to whoever asks next when a stream is dropped.
    void droppedStreams()
    {
        const MovieItem film = find(QStringLiteral("Long Harbor"), "Movie");
        int again = 0;
        const auto watch = QObject::connect(f.app.get(), &AppController::playbackRetryingChanged, f.app.get(),
            [&] { again += f.app->playbackRetrying(); });
        const QScopeGuard disconnects([&] { QObject::disconnect(watch); });
        int starts = 0;
        const QScopeGuard tells([&] { note(QStringLiteral("%1 starts, %2 opened again").arg(starts).arg(again)); });
        control(QStringLiteral("drop/1"));
        const QScopeGuard calm([&] { control(QStringLiteral("drop/0")); });
        for (; starts < 100; ++starts) {
            f.play([&] { f.app->playItemId(film.id, true); }, film.id);
            f.stop();
        }
    }

    void specials()
    {
        const MovieItem show = find(QStringLiteral("Harbour Lights"), "Series");
        const auto seasons = QCoro::waitFor(f.hub->fetchSeasons(show.id));
        QStringList codes;
        for (const MovieItem& season : seasons)
            for (const MovieItem& episode : QCoro::waitFor(f.hub->fetchEpisodes(show.id, season.id)))
                codes.append(QStringLiteral("%1x%2-%3")
                        .arg(episode.seasonNumber)
                        .arg(episode.episodeNumber)
                        .arg(std::max(episode.episodeNumber, episode.episodeNumberEnd)));
        note(joined(codes, 12));
        const QStringList wanted { "0x1-1", "0x2-2", "1x1-2", "1x3-3", "1x4-4" };
        check(QSet<QString>(codes.begin(), codes.end()) == QSet<QString>(wanted.begin(), wanted.end())
                && codes.size() == wanted.size(),
            "both specials, one double episode and two more");
    }

    void cut()
    {
        const MovieItem marked = find(QStringLiteral("Brisk Beacon"), "Movie");
        const MovieItem elsewhere = find(QStringLiteral("Cobalt Canyon"), "Movie");
        check(f.app->openLibraryById(filmLibrary()), "the library opens");
        f.app->browse()->setShowing(true);
        f.loadGrid();
        const auto shown = [&](const QString& id) {
            for (int row = 0; row < f.app->browse()->rowCount(); ++row)
                if (f.app->browse()->itemAt(row).id == id)
                    return f.app->browse()->itemAt(row);
            return MovieItem {};
        };
        check(!shown(elsewhere.id).id.isEmpty(), "the film is in the grid");
        SpoolTests::turn(1500);
        f.stale = 0;
        control(QStringLiteral("cut"));
        truth->setFavorite(elsewhere.id, true);
        truth->setPlayed(elsewhere.id, true);
        f.app->itemState()->setFavorite(marked.id, true);
        f.app->itemState()->setPlayed(marked.id, true);
        SpoolTests::turn(4000);
        note("while cut Spool said: " + joined(f.said) + f.app->property("errorText").toString());
        control(QStringLiteral("restore"));
        SpoolTests::waitForCondition([&] { return f.stale > 0; }, 45000);
        note(QStringLiteral("%1 × userStateStale").arg(f.stale));
        check(f.stale > 0, "the source says its state is out of date once it is back");
        eventually([&] { return shown(elsewhere.id).played && shown(elsewhere.id).favorite; },
            "another client's marks arrive in the open grid");
        SpoolTests::waitForCondition([&] { return truth->row(marked.id).played; }, 20000);
        const Truth::Row row = truth->row(marked.id);
        note(QStringLiteral("marks made here while cut: watched %1, favourite %2")
                .arg(row.played ? "arrived" : "lost", row.favorite ? "arrived" : "lost"));
        const MovieItem now = shown(marked.id);
        check(now.played == row.played && now.favorite == row.favorite, "Spool shows what the server has");
        check(f.stale <= 2, "it says so once, not over and over");
    }

    // A download by title and option; returns its job when it has ended.
    QVariantMap job(const QString& itemId)
    {
        for (const QVariant& value : f.downloads->jobs())
            if (value.toMap().value(QStringLiteral("itemId")).toString() == itemId)
                return value.toMap();
        return {};
    }
    QVariantMap option(const QString& itemId, bool converted, int height = 720)
    {
        for (const QVariant& value : f.hub->downloadOptions(itemId)) {
            const QVariantMap map = value.toMap();
            if ((map.value(QStringLiteral("mode")) == QStringLiteral("transcoded")) == converted
                && (!converted || map.value(QStringLiteral("maxHeight")).toInt() == height))
                return map;
        }
        throw Failed(converted ? "a converted download is offered" : "a download is offered");
    }
    QVariantMap finished(const QString& itemId, int milliseconds = 120000)
    {
        SpoolTests::waitForCondition(
            [&] {
                const QString state = job(itemId).value(QStringLiteral("state")).toString();
                return state == u"complete" || state == u"failed" || state == u"cancelled";
            },
            milliseconds);
        const QVariantMap result = job(itemId);
        check(result.value(QStringLiteral("state")) == QStringLiteral("complete"),
            "the download completes; it is " + result.value(QStringLiteral("state")).toString() + ' '
                + result.value(QStringLiteral("error")).toString() + ' '
                + result.value(QStringLiteral("waiting")).toString());
        return result;
    }
    static double seconds(const QString& path)
    {
        QProcess probe;
        probe.start(QStringLiteral("ffprobe"),
            { "-v", "error", "-show_entries", "format=duration", "-of", "default=nw=1:nk=1", path });
        probe.waitForFinished(30000);
        return probe.readAllStandardOutput().trimmed().toDouble();
    }
    QString fileOf(const QVariantMap& job)
    {
        QString path;
        for (const QVariant& value : f.downloads->libraryFiles())
            if (value.toMap().value(QStringLiteral("downloadId")) == job.value(QStringLiteral("id")))
                path = value.toMap().value(QStringLiteral("path")).toString();
        check(QFile::exists(path), "the file is there: " + path.section(QLatin1Char('/'), -1));
        return path;
    }

    void offlinePlay()
    {
        const MovieItem film = find(QStringLiteral("Dusty Drifter"), "Movie");
        const int before = truth->row(film.id).plays;
        f.downloads->start(film.id, option(film.id, false));
        const QVariantMap done = finished(film.id);
        QString local;
        eventually(
            [&] {
                local = f.downloads->offlineItemId(done.value(QStringLiteral("id")).toString());
                return !local.isEmpty();
            },
            "the download is in the library");
        control(QStringLiteral("cut"));
        SpoolTests::turn(1500);
        f.play([&] { f.app->playItemId(local, true); }, {});
        eventually([&] { return !f.player->sessionActive(); }, "the film ends");
        const qint64 ended = QDateTime::currentMSecsSinceEpoch();
        f.app->finishReports(2000);
        SpoolTests::turn(20000);
        control(QStringLiteral("restore"));
        const int plays = [&] {
            SpoolTests::waitForCondition([&] { return truth->row(film.id).plays > before; }, 90000);
            SpoolTests::turn(4000);
            return truth->row(film.id).plays - before;
        }();
        const Truth::Row row = truth->row(film.id);
        note(QStringLiteral("%1 plays, dated %2 s after the end")
                .arg(plays)
                .arg((row.playedAtMs - ended) / 1000.0, 0, 'f', 0));
        check(plays == 1 && row.played, "the play reaches the server once");
        check(std::abs(row.playedAtMs - ended) < 12000, "with the time it was watched");
    }

    void downloadVersion()
    {
        const MovieItem film = f.details(find(QStringLiteral("Twin Cuts"), "Movie").id);
        int questions = 0;
        const auto watch = QObject::connect(
            f.registry.get(), &ProviderRegistry::componentRequested, f.registry.get(), [&](QObject *context) {
                auto *picker = qobject_cast<ProviderUiContext *>(context);
                ++questions;
                QStringList names;
                const QVariantMap asked = picker->arguments();
                // Jellyfin and Emby list `variants`, Plex `choices`.
                const QVariantList files
                    = asked.value(QStringLiteral("variants"), asked.value(QStringLiteral("choices"))).toList();
                for (const QVariant& file : files)
                    names.append(file.toMap().value(QStringLiteral("label")).toString());
                note(QStringLiteral("choices ") + joined(names));
                // As the picker's second row does.
                const QVariantMap second = files.value(1).toMap();
                const QVariantMap answer {
                    { "variantId", second.value(QStringLiteral("variantId"), second.value(QStringLiteral("id"))) },
                    { "partId", second.value(QStringLiteral("partId")) }
                };
                QMetaObject::invokeMethod(picker, [picker, answer] { picker->complete(answer); }, Qt::QueuedConnection);
            });
        const QScopeGuard disconnects([&] { QObject::disconnect(watch); });
        f.downloads->start(film.id, option(film.id, false));
        const QVariantMap done = finished(film.id);
        note(QStringLiteral("asked %1 times, got %2 s").arg(questions).arg(seconds(fileOf(done)), 0, 'f', 0));
        check(questions == 1, "which version to save is asked once");
    }

    void downloadSong(const QString& title, const char *type, double whole)
    {
        const MovieItem song = find(title, type);
        f.downloads->start(song.id, option(song.id, false));
        const QVariantMap done = finished(song.id);
        const double length = seconds(fileOf(done));
        check(std::abs(length - whole) < 1, QStringLiteral("it is saved whole; %1 s").arg(length));
        eventually([&] { return !f.downloads->offlineItemId(done.value(QStringLiteral("id")).toString()).isEmpty(); },
            "the download is in the library");
    }

    void downloadSongConverted()
    {
        const MovieItem song = find(QStringLiteral("Static Wall"), "Audio");
        f.downloads->start(song.id, option(song.id, true));
        eventually(
            [&] {
                const QString state = job(song.id).value(QStringLiteral("state")).toString();
                return state == u"complete" || state == u"failed";
            },
            "it ends", 120000);
        // Emby converts films only.
        if (!truth->emby())
            check(std::abs(seconds(fileOf(finished(song.id))) - 270) < 1, "the converted song has its whole length");
        note(job(song.id).value(QStringLiteral("error")).toString());
    }

    void downloadLists()
    {
        const auto save = [&](const MovieItem& list, const char *type, int count) {
            f.downloads->open(
                list.id, { { QStringLiteral("type"), QLatin1String(type) }, { QStringLiteral("title"), list.title } });
            eventually([&] { return f.downloads->selectionEpisodes().contains(QStringLiteral("total")); },
                "the list is counted");
            const int total = f.downloads->selectionEpisodes().value(QStringLiteral("total")).toInt();
            check(total == count, QStringLiteral("%1 has %2 songs, not %3").arg(list.title).arg(count).arg(total));
            const qsizetype before = f.downloads->libraryFiles().size();
            const int present = f.downloads->selectionEpisodes().value(QStringLiteral("present")).toInt();
            f.downloads->startEpisodes(option(list.id, false));
            SpoolTests::waitForCondition(
                [&] { return f.downloads->libraryFiles().size() == before + count - present; }, 180000);
            QSet<QString> reasons;
            for (const QVariant& value : f.downloads->jobs())
                reasons.insert(value.toMap().value(QStringLiteral("state")).toString() + ' '
                    + value.toMap().value(QStringLiteral("error")).toString());
            note(QStringLiteral("%1: %2 of %3")
                    .arg(list.title)
                    .arg(f.downloads->libraryFiles().size() - before)
                    .arg(count));
            check(f.downloads->libraryFiles().size() == before + count - present,
                "every song of the list is saved; " + joined(reasons.values()));
        };
        save(find(QStringLiteral("Hundred and Twenty"), "MusicAlbum"), "MusicAlbum", 120);
        MovieItem playlist;
        playlist.id = SourceHub::scoped(account, server.value("playlistId").toString());
        playlist.title = QStringLiteral("Against the Alphabet");
        save(playlist, "Playlist", 8);
    }

    void downloadDenied()
    {
        const MovieItem song = find(QStringLiteral("Willow"), "Audio");
        truth->letDownload(false);
        const QScopeGuard allows([&] { truth->letDownload(true); });
        f.downloads->start(song.id, option(song.id, false));
        eventually([&] { return job(song.id).value(QStringLiteral("state")) == QStringLiteral("failed"); },
            "an account without the right gets nothing");
        const QString said = job(song.id).value(QStringLiteral("error")).toString();
        note(said);
        check(said == u"This server does not let this account download.", "and is told why");
        truth->letDownload(true);
        f.downloads->retry(job(song.id).value(QStringLiteral("id")).toString());
        eventually(
            [&] { return job(song.id).value(QStringLiteral("state")) != QStringLiteral("failed"); }, "it tries again");
        check(std::abs(seconds(fileOf(finished(song.id))) - 45) < 1, "with the right it is saved");
    }

    void downloadConverted()
    {
        const MovieItem film = find(QStringLiteral("Long Harbor"), "Movie");
        f.downloads->start(film.id, option(film.id, true, 480));
        const double length = seconds(fileOf(finished(film.id, 240000)));
        note(QStringLiteral("%1 s").arg(length, 0, 'f', 1));
        check(std::abs(length - 420) < 3, "the converted film has its whole length");
    }

    void downloadRestart(const QString& title, const char *type, double whole, int megabytes)
    {
        const MovieItem film = find(title, type);
        control(QStringLiteral("rate/2000000"));
        f.downloads->start(film.id, option(film.id, false));
        SpoolTests::waitForCondition(
            [&] { return job(film.id).value(QStringLiteral("received")).toLongLong() > megabytes * 1'000'000; }, 30000);
        const QVariantMap before = job(film.id);
        check(before.value(QStringLiteral("received")).toLongLong() > megabytes * 1'000'000,
            "the download runs; it is " + before.value(QStringLiteral("state")).toString() + ' '
                + before.value(QStringLiteral("error")).toString() + ' '
                + before.value(QStringLiteral("waiting")).toString());
        control(QStringLiteral("stop"));
        SpoolTests::turn(3000);
        const QVariantMap during = job(film.id);
        note(QStringLiteral("while away: %1, %2 MB")
                .arg(during.value(QStringLiteral("state")).toString())
                .arg(during.value(QStringLiteral("received")).toLongLong() / 1'000'000));
        control(QStringLiteral("start"));
        control(QStringLiteral("rate/0"));
        const double length = seconds(fileOf(finished(film.id, 200000)));
        check(std::abs(length - whole) < 1, QStringLiteral("the file is whole after the restart; %1 s").arg(length));
    }

    void person()
    {
        const auto named = [&](const QString& title, const QString& account) {
            const MovieItem film = f.details(f.find(title, QStringLiteral("Movie"), account).id);
            for (const PersonItem& person : film.people)
                if (person.name == u"Marta Ellingsworth")
                    return person.id;
            throw Failed(title.toStdString() + " names the person");
        };
        for (const QString& account : std::as_const(accounts)) {
            f.app->content()->loadPersonItems(named(QStringLiteral("Northern Verdict"), account));
            eventually([&] { return !f.app->content()->personItemsBusy(); }, "the page loads");
            QStringList shown;
            for (const QVariant& section : f.app->content()->personItemRows())
                shown += titles(section.toMap().value(QStringLiteral("model")).value<MovieGridModel *>()->movies());
            shown.sort();
            note(joined(shown));
            check(shown == QStringList({ "Northern Verdict", "Paper Harbour", "Quiet Ledger", "Second Tide" }),
                "the person's films of both servers, each once");
        }
    }

    App& f;
    const QJsonObject about;
    QJsonObject server;
    std::unique_ptr<Truth> truth;
    QStringList accounts;
    QString account;
    QString name;
    QStringList notes;
    QSet<QString> only;
    QHash<QString, MovieItem> found;
    int passed = 0;
    int failed = 0;
    QNetworkAccessManager m_network;
};

int runLibrary(int argc, char **argv)
{
    const QString path = qEnvironmentVariable("SPOOL_LIVE_LIBRARY");
    if (path.isEmpty()) {
        std::cout << "SKIP: live-library needs the servers of tests/e2e/live_library_e2e.py\n";
        return 77;
    }
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    QGuiApplication application(argc, argv);
    std::setlocale(LC_NUMERIC, "C"); // mpv refuses any other.
    QFile file(path);
    SpoolTests::require(file.open(QIODevice::ReadOnly), "the harness describes its servers");
    App app;
    return Checks(app, QJsonDocument::fromJson(file.readAll()).object()).run();
}

} // namespace

SPOOL_TEST_MAIN("live-library")
{
    return runLibrary(argc, argv);
}
