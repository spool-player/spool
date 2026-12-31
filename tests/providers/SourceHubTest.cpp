#include "provider/SourceHub.h"
#include "LocalLibraryFixture.h"
#include "ProviderFixture.h"
#include "SearchFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/ArtworkService.h"
#include "app/BrowseSessionController.h"
#include "app/HomeModelController.h"
#include "app/LibraryPrefetchController.h"
#include "app/SearchController.h"
#include "cache/DatabaseManager.h"
#include "common/AsyncTask.h"
#include "common/MetaJson.h"
#include "platform/CredentialStore.h"
#include "platform/NetworkInUse.h"
#include "player/PlayQueueController.h"
#include "provider/ItemStateLedger.h"
#include "provider/PortableProvider.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "providers/local/LocalProvider.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QPersistentModelIndex>
#include <QTemporaryDir>
#include <QTimer>

#include <cstdlib>
#include <functional>
#include <iostream>

using namespace Spool;

namespace {

using SpoolTests::require;

void waitUntil(const std::function<bool()>& condition, const char *message)
{
    require(SpoolTests::waitForEvent(condition), message);
}

} // namespace

// Two folders and two JS accounts behind one hub: IDs scoped per account,
// merged rows interleaved, and an account that fails left out, not fatal.
SPOOL_TEST_MAIN("source-hub")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    {
        SpoolTests::SearchFixture fixture;
        fixture.add("Viewer", "Study", { { "failureCode", "offline" } });
        const auto fallback = [&] {
            QCoro::waitFor(fixture.hub.fetchLibraryListing());
            return fixture.hub.serversUnavailable();
        };
        require(!fallback(), "no downloads keeps the usual server warning");
        fixture.downloads.setDownloadedFiles(
            { QVariantMap { { "path", "content://test/film" }, { "downloadId", "film" } } });
        require(fallback(), "Downloads alone cannot count as a server answering");
        fixture.add("Other", "Kitchen", { { "libraries", QVariantList {} } });
        require(!fallback(), "one server answering restores the usual Home");
    }
    {
        // Pages name the server on a card only when there are several to
        // tell apart. Downloads holds copies of what the accounts have.
        SpoolTests::SearchFixture fixture;
        require(!fixture.hub.multipleSources(), "Downloads alone is not several sources");
        fixture.add("Viewer", "Study");
        require(fixture.hub.sources().size() == 2 && !fixture.hub.multipleSources(),
            "one account beside Downloads is still one source to name");
        // An open Home knows only what it is told.
        bool told = false;
        QObject::connect(&fixture.hub, &SourceHub::browseSourcesChanged, &fixture.hub,
            [&] { told = fixture.hub.multipleSources(); });
        const auto other = fixture.add("Other", "Kitchen");
        require(told && fixture.hub.multipleSources(), "two accounts beside Downloads are told apart");
        fixture.registry.setAccountEnabled(other, false);
        require(!told && !fixture.hub.multipleSources(), "an account that is switched off is not told apart");
        fixture.registry.setAccountEnabled(other, true);
        waitUntil([&] { return fixture.hub.source(other); }, "the account is switched on again");
        require(told && fixture.hub.multipleSources(), "switched on again it is told apart again");
        try {
            QCoro::waitFor(fixture.registry.callSource(other, "expired"));
        } catch (const std::exception&) {
        }
        require(fixture.registry.signInExpired(other) && fixture.hub.multipleSources(),
            "what an account showed keeps its server's name while its sign-in has expired");
        fixture.hub.removeSource("spool-downloads");
        require(fixture.hub.multipleSources(), "two accounts are told apart without Downloads too");
    }
    {
        // A person's page has what every server knows of them, each title once.
        SpoolTests::SearchFixture fixture;
        const auto film = [](const char *id, const char *title, const char *imdb) {
            return QVariantMap { { "id", id }, { "title", title }, { "type", "Movie" }, { "year", 2020 },
                { "externalIds", QVariantMap { { "Imdb", imdb } } } };
        };
        const auto episode = [](const char *id, const char *show, int number) {
            return QVariantMap { { "id", id }, { "title", id }, { "type", "Episode" },
                { "seriesId", QString::fromLatin1(show) + "-id" }, { "seriesName", show }, { "seasonNumber", 1 },
                { "episodeNumber", number } };
        };
        const auto person = [](const char *id, const char *name) {
            return QVariantList { QVariantMap { { "id", id }, { "name", name }, { "type", "Actor" } } };
        };
        const auto study = fixture.add("Viewer", "Study",
            { { "credits",
                  QVariantMap { { "ada",
                      QVariantList { film("shared", "Shared", "tt1"), film("mine", "Mine", "tt2"),
                          episode("e1", "Rain", 1),
                          QVariantMap { { "id", "hail" }, { "title", "Hail" }, { "type", "Series" } } } } } },
                { "people", QVariantMap { { "shared", person("ada", "Ada Lin") } } } });
        const auto kitchen = fixture.add("Second", "Kitchen",
            { { "searchItems", QVariantList { film("other", "Shared", "tt9"), film("copy", "Shared", "tt1") } },
                { "credits",
                    QVariantMap { { "7",
                        QVariantList { film("copy", "Shared", "tt1"), film("theirs", "Theirs", "tt3"),
                            episode("e2", "Rain", 1), episode("e3", "Snow", 1), episode("e4", "Hail", 1) } } } },
                { "people",
                    QVariantMap { { "other", person("8", "Ada Lin") }, { "copy", person("7", "Ada Lin") } } } });
        // The same name in another title, and another name in the same one, are other people.
        const auto namesake = fixture.add("Third", "Attic",
            { { "searchItems", QVariantList { film("copy", "Shared", "tt5") } },
                { "credits", QVariantMap { { "9", QVariantList { film("wrong", "Wrong", "tt6") } } } },
                { "people", QVariantMap { { "copy", person("9", "Ada Lin") } } } });
        const auto stranger = fixture.add("Fourth", "Cellar",
            { { "searchItems", QVariantList { film("copy", "Shared", "tt1") } },
                { "credits", QVariantMap { { "9", QVariantList { film("wrong", "Wrong", "tt6") } } } },
                { "people", QVariantMap { { "copy", person("9", "Ada Linn") } } } });
        const auto credits = QCoro::waitFor(fixture.hub.fetchItemsByPerson(fixture.hub.scoped(study, "ada")));
        QStringList ids;
        for (const auto& item : credits.items)
            ids += item.id;
        ids.sort();
        QStringList expected { fixture.hub.scoped(study, "shared"), fixture.hub.scoped(study, "mine"),
            fixture.hub.scoped(study, "e1"), fixture.hub.scoped(study, "hail"), fixture.hub.scoped(kitchen, "theirs"),
            fixture.hub.scoped(kitchen, "e3") };
        expected.sort();
        require(ids == expected, "the person's titles of both servers, and of nobody else");
        require(fixture.hub.alternatesOf(fixture.hub.scoped(study, "shared")).size() == 2,
            "a title on both servers offers both copies");
        fixture.fail(kitchen, "network_error");
        require(QCoro::waitFor(fixture.hub.fetchItemsByPerson(fixture.hub.scoped(study, "ada"))).items.size() == 4,
            "a server that fails takes nothing from the page");
    }
    {
        SpoolTests::SearchFixture fixture;
        const auto id = fixture.add("Viewer", "Study");
        fixture.downloads.setDownloadedFiles(
            { QVariantMap { { "path", "content://test/film" }, { "downloadId", "film" } } });
        QCoro::waitFor(fixture.hub.fetchLibraryListing());
        try {
            QCoro::waitFor(
                fixture.hub.call(id, "testResult", { { "kind", "rejection" }, { "message", "operation_timeout" } }));
        } catch (const std::exception&) {
        }
        require(fixture.registry.phase(id) == AccountPhase::Failed && !fixture.hub.serversUnavailable(),
            "one slow answer does not replace a Home whose libraries were read");
    }
    {
        SpoolTests::SearchFixture fixture;
        const auto id = fixture.add("Viewer", "Study");
        fixture.registry.updateConfiguration(id, { { "describeFailure", "offline" } });
        waitUntil([&] { return CredentialStore::load(id).contains("describeFailure"); }, "failed startup saved");
        ProviderRegistry restored(&fixture.database);
        restored.setInstallDirectory(fixture.directory.filePath("providers"));
        restored.loadModules();
        SourceHub hub(&restored);
        fixture.downloads.setDownloadedFiles(
            { QVariantMap { { "path", "content://test/film" }, { "downloadId", "film" } } });
        hub.addSource(&fixture.downloads);
        QCoro::waitFor(restored.restore());
        QCoro::waitFor(hub.fetchLibraryListing());
        require(!hub.source(id) && hub.serversUnavailable(), "failed starts count without a catalog");
        bool retried = false;
        QObject::connect(&restored, &ProviderRegistry::accountChanged, &hub,
            [&](const AccountTransition& change) { retried |= change.to == AccountPhase::Starting; });
        hub.retryServers();
        waitUntil([&] { return retried && hub.serversUnavailable(); }, "retry attempts a fresh start");
    }
    {
        SpoolTests::SearchFixture fixture;
        const auto id = fixture.add("Viewer", "Study", { { "saved", true } });
        waitUntil([&] { return CredentialStore::load(id).contains("saved"); }, "saved before restart");
        ProviderRegistry restored(&fixture.database);
        restored.setInstallDirectory(fixture.directory.filePath("providers"));
        restored.loadModules();
        SourceHub hub(&restored);
        hub.addSource(&fixture.downloads);
        using Reach = QNetworkInformation::Reachability;
        require(linkAvailable(Reach::Local) && linkAvailable(Reach::Site) && !linkAvailable(Reach::Unknown)
                && !linkAvailable(Reach::Disconnected),
            "local networks count, and a connection still being made does not");
        restored.networkChanged(false);
        QCoro::waitFor(restored.restore());
        require(restored.offline() && !hub.source(id) && hub.sources().size() == 1 && hub.accountEnabled(id),
            "flight mode starts only Downloads and keeps the account enabled");
        restored.tryToConnect();
        restored.networkChanged(false);
        waitUntil([&] { return hub.source(id); }, "override lasts through repeated offline samples");
        restored.networkChanged(true);
        auto *running = hub.source(id);
        hub.setPlaybackActive(true);
        restored.networkChanged(false);
        restored.networkChanged(true);
        require(hub.source(id) == running, "a network handover keeps the source");
        restored.networkChanged(false);
        waitUntil([&] { return restored.offline(); }, "loss settles during playback");
        require(hub.accountEnabled(id) && !hub.source(id) && hub.source("spool-downloads") == &fixture.downloads,
            "loss keeps the playing download and pauses its remote account");
        restored.networkChanged(true);
        waitUntil([&] { return hub.source(id); }, "return restarts remote work without waiting for playback");
    }
    {
        // The system's "disconnected" about a network it does not manage.
        bool address = true;
        QList<bool> told;
        QObject context;
        const auto system
            = confirmLoss(&context, [&](bool, bool connected) { told.append(connected); }, [&] { return address; });
        const auto look = [&] { QMetaObject::invokeMethod(context.findChild<QTimer *>(), "timeout"); };
        system(false, false);
        require(told == QList { true }, "an address outweighs the system's word");
        look();
        require(told.size() == 1, "nothing new is not told");
        address = false;
        look();
        require(told == QList { true, false }, "an address that goes later is noticed");
        address = true;
        look();
        require(told == QList { true, false, true }, "and one that comes back, without news from the system");
        system(false, true);
        require(!context.findChild<QTimer *>()->isActive(), "a connected system needs no second look");
    }
    {
        // Tried in vain while offline: the network's return tries once more.
        SpoolTests::SearchFixture fixture;
        const auto id = fixture.add("Viewer", "Study");
        fixture.registry.updateConfiguration(id, { { "describeFailure", "offline" } });
        waitUntil([&] { return CredentialStore::load(id).contains("describeFailure"); }, "failed startup saved");
        ProviderRegistry restored(&fixture.database);
        restored.setInstallDirectory(fixture.directory.filePath("providers"));
        restored.loadModules();
        SourceHub hub(&restored);
        restored.networkChanged(false);
        QCoro::waitFor(restored.restore());
        restored.tryToConnect();
        waitUntil([&] { return restored.phase(id) == AccountPhase::Failed; }, "nothing answers yet");
        int starts = 0;
        QObject::connect(&restored, &ProviderRegistry::accountChanged, &hub,
            [&](const AccountTransition& change) { starts += change.to == AccountPhase::Starting; });
        restored.networkChanged(true);
        waitUntil([&] { return starts == 1; }, "the network's return starts what failed without it");
        waitUntil([&] { return restored.phase(id) == AccountPhase::Failed; }, "the second start settles");
        restored.networkChanged(true);
        QCoreApplication::processEvents();
        require(starts == 1, "the same news again starts nothing");
    }
    {
        // A sign-in is typed over minutes, and its page says itself when the
        // server does not answer.
        SpoolTests::SearchFixture fixture;
        auto& registry = fixture.registry;
        fixture.add("Viewer", "Study");
        registry.networkChanged(true);
        const QPointer<QObject> open = registry.beginSetup("fixture.test");
        require(open, "a sign-in opens");
        registry.networkChanged(false);
        waitUntil([&] { return registry.offline(); }, "loss during a sign-in");
        QCoreApplication::processEvents();
        require(open && !open->property("closed").toBool(), "a gap leaves an open sign-in alone");
        require(registry.beginSetup("fixture.test"), "a sign-in still opens offline");
        const auto offline = registry.accounts().front().toMap();
        require(offline.value("connectionState") == "offline", "a paused account does not claim to be connecting");
    }
    {
        // A server on this computer needs no network.
        SpoolTests::SearchFixture fixture;
        const auto id = fixture.add("Viewer", "Study", { { "saved", true } });
        waitUntil([&] { return CredentialStore::load(id).contains("saved"); }, "saved before restart");
        const QString key(ProviderAccountsKey);
        for (const char *origin : { "http://localhost:8096", "http://127.0.0.1:8096", "http://[::1]:8096" }) {
            auto saved
                = QJsonDocument::fromJson(QCoro::waitFor(fixture.database.loadSettingAsync(key)).toUtf8()).object();
            auto rows = saved["accounts"].toArray();
            auto row = rows[0].toObject();
            row["origins"] = QJsonArray { origin };
            rows[0] = row;
            saved["accounts"] = rows;
            require(fixture.database
                        .commitSetting(key, QString::fromUtf8(QJsonDocument(saved).toJson(QJsonDocument::Compact)))
                        .result(),
                "the server's address is saved");
            ProviderRegistry restored(&fixture.database);
            restored.setInstallDirectory(fixture.directory.filePath("providers"));
            restored.loadModules();
            SourceHub hub(&restored);
            restored.networkChanged(false);
            QCoro::waitFor(restored.restore());
            require(!restored.offline() && hub.source(id), "a server on this computer starts without a network");
        }
    }
    {
        SpoolTests::SearchFixture fixture;
        auto& search = fixture.search;
        const auto first = fixture.add("Alex", "Living Room");
        fixture.fail(first, "http_403");
        fixture.run("alien");
        require(search.failed(), "empty Downloads cannot mask an offline server");
        require(!search.needsSignIn(), "forbidden is not an expired sign-in");
        fixture.fail(first, {});
        const auto second = fixture.add("Jo", "Living Room", { { "failureCode", "offline" } });
        fixture.run("film");
        require(search.warning().contains("Living Room") && search.warning().contains("Jo")
                && !search.warning().contains("Alex"),
            "only the unavailable namesake is named");
        const auto id = search.movieResults()->get(0).id;
        fixture.ledger.publish(id, { .played = true, .favorite = true }, true);
        fixture.run({});
        require(search.movieResults()->get(0).favorite && search.movieResults()->get(0).played,
            "retry retains favourite and watched edits");
        // The account that answered is not asked again, so its rows must have
        // heard what its server said since.
        fixture.ledger.publish(id, { .played = true, .favorite = false }, false);
        fixture.fail(second, {});
        fixture.run({});
        require(search.warning().isEmpty() && !search.movieResults()->get(0).favorite
                && search.movieResults()->get(0).played,
            "retry shows what the item's own source said last");
    }
    {
        SpoolTests::SearchFixture fixture;
        const auto jo = fixture.add("Jo", "Study");
        fixture.registry.updateConfiguration(jo, { { "describeFailure", "invalid_token" } });
        SpoolTests::waitUntil([&] { return CredentialStore::load(jo).contains("describeFailure"); },
            "updated fixture configuration is saved before restarting");
        ProviderRegistry restored(&fixture.database);
        restored.setInstallDirectory(fixture.directory.filePath("providers"));
        restored.loadModules();
        SourceHub restarted(&restored);
        restarted.addSource(&fixture.downloads);
        QCoro::waitFor(restored.restore());
        require(!restarted.source(jo), "saved account failed to open");
        SearchController search(&restarted, restarted.itemStates(), nullptr);
        search.search("alien");
        waitUntil([&] { return !search.busy(); }, "offline search settles");
        require(search.failed() && search.needsSignIn() && search.warning().contains("Study"),
            "an enabled account that could not open still needs sign-in");
        search.retry();
        waitUntil([&] { return !search.busy(); }, "offline retry settles");
        require(search.failed() && search.needsSignIn(), "retry publishes even with no running server");
        const auto alex = restored.finishSetup({},
            { { "module", "fixture.test" }, { "account", "Alex" }, { "group", "Alex" }, { "label", "Alex" },
                { "detail", "Kitchen" } });
        waitUntil([&] { return restarted.source(alex); }, "second server running");
        search.search("film");
        waitUntil([&] { return !search.busy(); }, "partial search settles");
        require(!search.failed() && search.resultCount() && search.warning().contains("Study"),
            "a stopped account is also reported alongside successful results");
    }
    {
        SpoolTests::SearchFixture fixture;
        const auto id = fixture.add(
            "Jo", "Study", { { "searchItems", SpoolTests::SearchFixture::crowded() }, { "searchItemTypes", true } });
        auto *opening = fixture.hub.source(id);
        fixture.hub.removeSource(id);
        const auto offline = fixture.add("Pat", "Kitchen", { { "failureCode", "offline" } });
        fixture.run("Pilot");
        require(fixture.search.canRetry() && fixture.search.warning().contains("Study"), "retry while Study opens");
        fixture.hub.addSource(opening);
        fixture.fail(offline, {});
        fixture.run({});
        require(fixture.search.episodeResults()->count() == 80 && fixture.search.movieResults()->count() == 4
                && fixture.search.warning().isEmpty(),
            "retry asks a newly opened server for both episodes and films");
    }
    {
        SpoolTests::SearchFixture fixture;
        fixture.add("Jo", "Study", { { "searchItems", SpoolTests::SearchFixture::crowded() } });
        fixture.run("Pilot");
        require(fixture.search.episodeResults()->count() == 80 && fixture.search.movieResults()->count() == 0
                && fixture.search.limitNotice().contains("Study") && fixture.search.clipped().contains("episodes"),
            "a mixed source may also have hidden other kinds");
    }
    {
        SpoolTests::SearchFixture fixture;
        fixture.add(
            "Jo", "Study", { { "searchItems", SpoolTests::SearchFixture::crowded() }, { "searchItemTypes", true } });
        fixture.run("Pilot");
        require(fixture.search.movieResults()->count() == 3 && fixture.search.episodeResults()->count() == 80
                && fixture.search.limitNotice().isEmpty() && fixture.search.clipped() == QStringList { "episodes" },
            "a single server with 200 episodes and 3 films still finds all 3 films");
        // searchForControl with a kind asks the capable source for that kind alone.
        const auto controlFilms = QCoro::waitFor(fixture.hub.searchForControl("Pilot", 10, "movie", {}));
        require(controlFilms.size() == 3, "searchForControl with movie kind finds films behind 200 episodes");
        BrowseSessionController grid(&fixture.ledger, nullptr);
        grid.enterSearch(&fixture.hub, "Pilot", "episodes", "Episodes");
        waitUntil([&] { return !grid.loadingMore(); }, "episode grid settles");
        require(grid.rowCount() == 200 && !grid.hasMore() && grid.items()->get(0).title == "Pilot 1"
                && grid.items()->get(199).title == "Pilot 200",
            "See all shows the 200 episodes in one list");
        fixture.search.setQuery("Pilots");
        require(fixture.search.clipped().isEmpty(), "editing hides the old query's See all immediately");

        // Two accounts with the same film still merge it into one result with alternates.
        QVariantList duplicate;
        duplicate.append(QVariantMap { { "id", "dup-film" }, { "title", "Pilot 201" }, { "type", "Movie" },
            { "year", 2024 }, { "externalIds", QVariantMap { { "imdb", "tt999180" } } } });
        QVariantList crowdedWithId = SpoolTests::SearchFixture::crowded();
        auto filmRow = crowdedWithId[200].toMap();
        filmRow.insert("year", 2024);
        filmRow.insert("externalIds", QVariantMap { { "imdb", "tt999180" } });
        crowdedWithId[200] = filmRow;
        SpoolTests::SearchFixture shared;
        shared.add("Jo", "Study", { { "searchItems", crowdedWithId }, { "searchItemTypes", true } });
        shared.add("Alex", "Kitchen", { { "searchItems", duplicate }, { "searchItemTypes", true } });
        QList<QStringList> changes;
        QObject::connect(
            &shared.hub, &SourceHub::alternatesChanged, [&](const QStringList& ids) { changes.append(ids); });
        shared.run("Pilot");
        require(changes.size() == 1 && changes.first().size() == 2
                && changes.first().contains(shared.search.movieResults()->get(0).id),
            "both copies are announced together only when the second one arrives");
        require(shared.search.movieResults()->count() == 3 && shared.search.episodeResults()->count() == 80
                && shared.hub.alternatesOf(shared.search.movieResults()->get(0).id).size() == 2
                && shared.search.limitNotice().isEmpty(),
            "two accounts with the same film merge copies with no redundant warning");
        BrowseSessionController copies(&shared.ledger, nullptr);
        copies.enterSearch(&shared.hub, "Pilot", "movies", "Movies");
        waitUntil([&] { return !copies.loadingMore(); }, "merged movie grid");
        require(copies.rowCount() == 3 && shared.hub.alternatesOf(copies.items()->get(0).id).size() == 2,
            "the grid also merges both copies of the film");
        const auto missing
            = fixture.add("Pat", "Offline", { { "failureCode", "offline" }, { "searchItemTypes", true } });
        grid.enterSearch(&fixture.hub, "Pilot", "movies", "Movies");
        waitUntil([&] { return !grid.loadingMore(); }, "grid with one account down");
        require(
            grid.rowCount() == 3 && grid.gridSearch()->canRetry() && grid.gridSearch()->warning().contains("Offline"),
            "an offline source is named next to the working movies");
        fixture.fail(missing, {});
        grid.gridSearch()->retry();
        waitUntil([&] { return !grid.loadingMore(); }, "grid retry settles");
        require(grid.rowCount() == 4 && grid.gridSearch()->warning().isEmpty(), "retry adds the recovered film");
    }
    {
        SpoolTests::SearchFixture mixed;
        QVariantList items;
        for (int i = 0; i < 303; ++i)
            items.append(QVariantMap { { "id", QString::number(i) }, { "title", QString("Pilot %1").arg(i) },
                { "type", i == 0 ? "Series" : "Movie" } });
        mixed.add("Jo", "Study", { { "searchItems", items }, { "searchItemTypes", true } });
        mixed.add("Pat", "Kitchen",
            { { "searchItems", SpoolTests::SearchFixture::crowded().mid(0, 80) }, { "searchItemTypes", true } });
        mixed.run("Pilot");
        require(mixed.search.seriesResults()->count() == 1 && mixed.search.episodeResults()->count() == 80
                && mixed.search.clipped() == QStringList { "movies", "series" }
                && mixed.search.limitNotice() == "Other kinds of results from Study may be missing.",
            "a full mixed answer offers both rows and warns about hidden kinds, leaving exactly 80 episodes alone");
        BrowseSessionController grid(&mixed.ledger, nullptr);
        grid.enterSearch(&mixed.hub, "Pilot", "movies", "Movies");
        waitUntil([&] { return !grid.loadingMore(); }, "all films settle");
        require(grid.rowCount() == 300 && grid.gridSearch()->limitNotice().contains("first 300 movies")
                && grid.gridSearch()->limitNotice().contains("Study")
                && !grid.gridSearch()->limitNotice().contains("Kitchen"),
            "only the source with more than 300 films is named");
    }
    {
        SpoolTests::SearchFixture fixture;
        const auto account = fixture.add("Jo", "Study",
            { { "searchItems", SpoolTests::SearchFixture::crowded() }, { "searchItemTypes", true },
                { "searchFailures", QVariantMap { { "episodes", "offline" } } } });
        fixture.run("Pilot");
        require(!fixture.search.failed() && fixture.search.movieResults()->count() == 3
                && fixture.search.episodeResults()->count() == 0 && fixture.search.warning().contains("Study"),
            "a failed episodes bucket still publishes the films and warns");

        require(fixture.search.warning() == "No answer from Study",
            "a partial answer names the server without promising other sources");
        fixture.run({});
        const auto calls = QCoro::waitFor(fixture.hub.call(account, "searchCalls", {}));
        require(fixture.search.warning().isEmpty() && fixture.search.episodeResults()->count() == 80
                && fixture.search.movieResults()->count() == 3 && calls.value("other").toInt() == 1
                && calls.value("episodes").toInt() == 2,
            "retry recovers only the missing half");

        SpoolTests::SearchFixture empty;
        const auto onlyEpisodes = empty.add("Jo", "Study",
            { { "searchItems", SpoolTests::SearchFixture::crowded().mid(0, 80) }, { "searchItemTypes", true },
                { "searchFailures", QVariantMap { { "episodes", "offline" } } } });
        empty.run("Pilot");
        empty.run({});
        const auto retried = QCoro::waitFor(empty.hub.call(onlyEpisodes, "searchCalls", {}));
        require(empty.search.episodeResults()->count() == 80 && retried.value("other").toInt() == 1,
            "an empty but successful film answer survives retry");

        SpoolTests::SearchFixture cancelling;
        cancelling.add("Jo", "Study",
            { { "searchItems", SpoolTests::SearchFixture::crowded() }, { "searchItemTypes", true },
                { "matchQuery", true }, { "searchDelays", QVariantMap { { "other", 40 }, { "episodes", 80 } } } });
        cancelling.search.search("Pilot");
        require(cancelling.search.busy(), "delayed split search is in flight");
        cancelling.search.setQuery("Other");
        cancelling.search.submit();
        waitUntil([&] { return !cancelling.search.busy(); }, "replacement split search settles");
        require(cancelling.search.query() == "Other" && cancelling.search.movieResults()->count() == 1
                && cancelling.search.episodeResults()->count() == 0,
            "typing on cancels the prior split search without leaking stale rows");
    }
    {
        SpoolTests::SearchFixture fixture;
        const auto jo = fixture.add("Jo", "Study");
        fixture.database.flush();
        ProviderRegistry missing(&fixture.database);
        missing.setInstallDirectory(fixture.directory.filePath("no-modules"));
        missing.loadModules();
        SourceHub hub(&missing);
        hub.addSource(&fixture.downloads);
        QCoro::waitFor(missing.restore());
        require(missing.expectedAccountIds().contains(jo) && !hub.source(jo), "enabled account awaits its module");
        SearchController search(&hub, hub.itemStates(), nullptr);
        search.search("film");
        waitUntil([&] { return !search.busy(); }, "missing provider search settles");
        require(search.failed() && search.warning().contains("Jo on Study"),
            "missing provider names the saved account in the warning");
    }
    {
        SpoolTests::SearchFixture fixture;
        fixture.add("Jo", "Study");
        const auto alex = fixture.add("Alex", "Kitchen", { { "delayedReads", true }, { "failureCode", "offline" } });
        fixture.run("film");
        const auto good = fixture.search.movieResults()->get(0).id;
        fixture.fail(alex, "action_cancelled");
        fixture.run({});
        require(fixture.search.resultCount() == 1 && fixture.search.movieResults()->get(0).id == good
                && fixture.search.warning().contains("Kitchen"),
            "a cancelled retry keeps the earlier answer and warning");
        fixture.fail(alex, {});
        fixture.search.retry();
        require(fixture.search.busy(), "retry waits for the delayed server");
        fixture.hub.removeSource(alex);
        waitUntil([&] { return !fixture.search.busy(); }, "lost source retry settles");
        require(fixture.search.resultCount() == 1 && fixture.search.movieResults()->get(0).id == good
                && fixture.search.warning().contains("Kitchen") && fixture.search.needsAccounts()
                && !fixture.search.canRetry(),
            "a disappearing source leaves the earlier answer and an Accounts action");
    }
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "database opens");
    const QString installs = directory.filePath(QStringLiteral("providers"));
    require(ProviderPackage::install(ProviderFixture::package(), installs).has_value(), "fixture installs");

    ProviderRegistry registry(&database);
    registry.setInstallDirectory(installs);
    ProviderManifest local;
    local.id = QStringLiteral("spool.local");
    local.name = QStringLiteral("Local files");
    local.version = QStringLiteral("1.0.0");
    const QString fixtures = SpoolTests::localLibraryFixture(directory);
    registry.addNativeModule(local, [fixtures](const QString& id, const QVariantMap&, QObject *parent) {
        return new LocalProvider(id, { fixtures }, parent);
    });
    registry.loadModules();
    SourceHub hub(&registry);
    bool announced = false;
    QObject::connect(&hub, &Provider::sessionStarted, [&announced] { announced = true; });
    QCoro::waitFor(registry.restore());
    waitUntil([&] { return announced; }, "with no accounts the hub still announces itself");

    const auto add = [&](const char *module, const char *key, QVariantMap configuration = {}, QString detail = {}) {
        const QString id = registry.finishSetup({},
            { { QStringLiteral("module"), QLatin1String(module) }, { QStringLiteral("account"), QLatin1String(key) },
                { QStringLiteral("label"), QString::fromLatin1(key).toUpper() }, { QStringLiteral("detail"), detail },
                { QStringLiteral("configuration"), configuration } });
        registry.useAccount(id);
        return id;
    };
    const QString a = add("spool.local", "a");
    const QString b = add("spool.local", "b");
    const QString remote = add("fixture.test", "remote",
        { { QStringLiteral("label"), QStringLiteral("Remote") }, { QStringLiteral("inheritedArtwork"), true },
            { QStringLiteral("server"), QStringLiteral("https://family.example:8096/private") } },
        QStringLiteral("Family Media"));
    const QString offline = add("fixture.test", "offline", { { QStringLiteral("failing"), true } });
    waitUntil([&] { return hub.sources().size() == 4; }, "every enabled account joins the hub");
    require(hub.capabilities().testFlag(Provider::Search) && hub.capabilities().testFlag(Provider::UserItemState),
        "the hub offers what any of its accounts can do");
    waitUntil([&] { return QCoro::waitFor(hub.fetchLatestItems({}, 100)).size() == 11; },
        "latest rows merge every account that answers");

    static QStringList warnings;
    const auto previousHandler
        = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext&, const QString& text) {
              if (type == QtWarningMsg)
                  warnings.append(text);
          });
    const auto listing = QCoro::waitFor(hub.fetchLibraryListing());
    qInstallMessageHandler(previousHandler);
    // A failure that names neither the provider nor its code cannot be told
    // apart from any other on a viewer's device.
    require(warnings.contains(QStringLiteral("hub: libraries unavailable from fixture.test: offline")),
        "a failing account's warning names its provider and error code");
    const auto& libraries = listing.libraries;
    require(libraries.size() == 3, "libraries from every account that answers");
    // Missing, not empty: the app keeps asking an account that failed.
    require(listing.unavailableAccounts == QStringList { offline }, "a failing account's listing is named unavailable");
    QStringList names;
    for (const LibraryItem& library : libraries)
        names.append(library.name);
    names.sort();
    require(names == QStringList({ QStringLiteral("Shelf"), QStringLiteral("fixtures"), QStringLiteral("fixtures") }),
        "library titles remain plain even when multiple accounts share a name");
    for (const LibraryItem& library : libraries) {
        require(SourceHub::rawId(library.id) == QStringLiteral("local")
                || SourceHub::rawId(library.id) == QStringLiteral("lib"),
            "scoping keeps the source's own id");
        require(!hub.accountOf(library.id).isEmpty(), "every scoped id finds its account");
    }
    require(!SourceHub::belongsTo({}, a) && !SourceHub::belongsTo({}, b), "empty playback has no owner");
    require(hub.accountOf(QStringLiteral("unscoped")).isEmpty()
            && SourceHub::rawId(QStringLiteral("unscoped")) == QStringLiteral("unscoped"),
        "unscoped ids belong to nobody");
#ifdef QT_NO_DEBUG // A debug build asserts instead.
    {
        LocalProvider impostor(a.left(8) + QStringLiteral("-0000-4000-8000-000000000001"), { fixtures }, &app);
        emit registry.sourceStarted(&impostor);
        require(hub.accountOf(hub.scoped(impostor.id(), QStringLiteral("local"))) == a && hub.source(a)
                && hub.source(a)->id() == a && hub.sources().size() == 4,
            "an account whose scope is taken never replaces the one that holds it");
    }
#endif
    const QVariantMap friendlyOrigin = hub.originOf(hub.scoped(remote, QStringLiteral("lib")));
    require(friendlyOrigin.value(QStringLiteral("serverName")).toString() == QStringLiteral("Family Media")
            && friendlyOrigin.value(QStringLiteral("address")).toString() == QStringLiteral("family.example:8096")
            && !friendlyOrigin.value(QStringLiteral("duplicateServer")).toBool(),
        "descriptive server names survive while addresses omit private URL paths and unique servers are not "
        "duplicates");

    const auto latest = QCoro::waitFor(hub.fetchLatestItems({}, 6));
    require(latest.size() == 6, "a merged row honours its limit");
    QSet<QString> firstThree;
    for (int i = 0; i < 3; ++i)
        firstThree.insert(hub.accountOf(latest[i].id));
    require(firstThree.size() == 3, "merged rows interleave accounts instead of listing one after another");
    require(!firstThree.contains(offline), "a failing account is left out");

    const MovieItem details = QCoro::waitFor(hub.fetchItemDetails(latest[0].id));
    require(details.id == latest[0].id, "details round-trip the scoped id");
    {
        auto retiredHub = std::make_unique<SourceHub>(&registry);
        const auto delayed = add("fixture.test", "delayed", { { QStringLiteral("delayedReads"), true } });
        waitUntil([&] { return retiredHub->source(delayed); }, "the delayed source is running");
        int supersededUpdates = 0;
        auto superseded
            = retiredHub->searchProgressively("old", 8, [&](SearchSource::Results) { ++supersededUpdates; });
        const int beforeReplacement = supersededUpdates;
        QCoro::waitFor(retiredHub->searchProgressively("new", 8, [](SearchSource::Results) { }));
        QCoro::waitFor(std::move(superseded));
        require(supersededUpdates == beforeReplacement, "superseded search does not publish late updates");
        int updates = 0;
        auto details = retiredHub->fetchItemDetails(SourceHub::scoped(delayed, QStringLiteral("delayed")));
        auto search
            = retiredHub->searchProgressively(QStringLiteral("delayed"), 8, [&](SearchSource::Results) { ++updates; });
        retiredHub.reset();
        const int before = updates;
        bool retired = false;
        try {
            QCoro::waitFor(std::move(details));
        } catch (const std::exception& error) {
            retired = QByteArrayView(error.what()) == "source_changed";
        }
        QCoro::waitFor(std::move(search));
        require(retired && updates == before, "pending details and search settle without accessing a retired hub");
        registry.removeAccount(delayed);
        waitUntil([&] { return !registry.sourceRunning(delayed); }, "the delayed source is removed");
    }

    const auto localItem
        = std::find_if(latest.cbegin(), latest.cend(), [&](const auto& item) { return hub.accountOf(item.id) == a; });
    require(localItem != latest.cend(), "local item for playback scope test");
    MovieItem episode = *localItem;
    episode.itemType = QStringLiteral("Episode");
    episode.seriesId = hub.scoped(a, QStringLiteral("series:opaque/part"));
    const auto episodeSession = QCoro::waitFor(hub.playback()->resolvePlayback(episode, false));
    require(episodeSession.seriesTrackScope == SeriesTrackScope { a, episode.seriesId },
        "SourceHub snapshots the full account plus untouched scoped series ID");
    episode.seriesId = hub.scoped(b, QStringLiteral("series:opaque/part"));
    require(!QCoro::waitFor(hub.playback()->resolvePlayback(episode, false)).seriesTrackScope.isValid(),
        "another account cannot supply the series ID for this episode");

    const QString remoteItem = hub.scoped(remote, QStringLiteral("m1"));
    const auto byIds = QCoro::waitFor(
        hub.fetchItemsByIds({ remoteItem, latest[1].id, hub.scoped(offline, QStringLiteral("gone")), latest[0].id }));
    require(
        byIds.size() == 3 && byIds[0].id == remoteItem && byIds[1].id == latest[1].id && byIds[2].id == latest[0].id,
        "lookups across accounts keep the order asked for");
    const auto offlineLookup = QCoro::waitFor(
        hub.fetchItemLookup({ remoteItem, latest[1].id, hub.scoped(offline, QStringLiteral("gone")), latest[0].id }));
    require(offlineLookup.hadTransientFailures && offlineLookup.transientFailedAccounts == QStringList { offline }
            && offlineLookup.authoritativeFailedAccounts.isEmpty() && offlineLookup.accountFailedAccounts.isEmpty()
            && offlineLookup.items.size() == 3 && offlineLookup.items[0].id == remoteItem
            && offlineLookup.items[1].id == latest[1].id && offlineLookup.items[2].id == latest[0].id,
        "a failing running account flags transient failure while preserving resolved items");
    const auto allOfflineLookup = QCoro::waitFor(hub.fetchItemLookup({ hub.scoped(offline, QStringLiteral("gone")) }));
    require(allOfflineLookup.hadTransientFailures && allOfflineLookup.transientFailedAccounts == QStringList { offline }
            && allOfflineLookup.items.empty(),
        "a lookup hitting only a failing running account flags transient failure with zero items");
    const auto removedLookup = QCoro::waitFor(hub.fetchItemLookup({ remoteItem, latest[1].id,
        SourceHub::scoped(QStringLiteral("removed-account"), QStringLiteral("gone")), latest[0].id }));
    require(!removedLookup.hadTransientFailures && removedLookup.transientFailedAccounts.isEmpty()
            && removedLookup.items.size() == 3,
        "a removed account is authoritative and does not flag transient failure");

    for (const QString& code : { QStringLiteral("network_error"), QStringLiteral("operation_timeout"),
             QStringLiteral("connection refused"), QStringLiteral("connection reset"), QStringLiteral("DNS failure"),
             QStringLiteral("Host example.com not found"), QStringLiteral("host not found"),
             QStringLiteral("server not found"), QStringLiteral("source_unavailable"),
             QStringLiteral("media_unavailable"), QStringLiteral("media unavailable"), QStringLiteral("file_not_found"),
             QStringLiteral("file not found"), QStringLiteral("action_cancelled"), QStringLiteral("provider_error"),
             QStringLiteral("unexpected extension failure"), QStringLiteral("http_500"), QStringLiteral("http_503"),
             QStringLiteral("http_429"), QStringLiteral("rate_limited"), QStringLiteral("unavailable"),
             QStringLiteral("conflict"), QStringLiteral("unsupported"), QStringLiteral("invalid_request"),
             QStringLiteral("offline") }) {
        require(SourceHub::classifyItemLookupFailure(code) == SourceHub::ItemLookupFailure::Transient,
            "transient, storage-unavailable, DNS host-not-found, source_unavailable and unknown/free-text errors "
            "classify as transient");
    }
    for (const QString& code : { QStringLiteral("http_404"), QStringLiteral("http_410"), QStringLiteral("not_found"),
             QStringLiteral("404 Not Found"), QStringLiteral("410 Gone"), QStringLiteral("item_not_found"),
             QStringLiteral("item not found") }) {
        require(SourceHub::classifyItemLookupFailure(code) == SourceHub::ItemLookupFailure::Authoritative,
            "404 and explicit item not-found errors classify as authoritative");
    }
    for (const QString& code : { QStringLiteral("http_401"), QStringLiteral("http_403"), QStringLiteral("forbidden"),
             QStringLiteral("auth_required"), QStringLiteral("account_locked"), QStringLiteral("signed_out"),
             QStringLiteral("not_signed_in"), QStringLiteral("logged_out"), QStringLiteral("invalid_token") }) {
        require(SourceHub::classifyItemLookupFailure(code) == SourceHub::ItemLookupFailure::AccountLevel,
            "explicit 401/403, lock and sign-out errors classify as account-level");
    }

    // Exercise authoritative (404), account-level (401/403/locked) and transient
    // (network_error/503/429/timeout) failures plus in-session recovery against
    // real JS providers behind SourceHub.
    {
        const QString deleted
            = add("fixture.test", "deleted", { { QStringLiteral("failureCode"), QStringLiteral("http_404") } });
        const QString expired
            = add("fixture.test", "expired-items", { { QStringLiteral("failureCode"), QStringLiteral("http_401") } });
        const QString flaky
            = add("fixture.test", "flaky", { { QStringLiteral("failureCode"), QStringLiteral("network_error") } });
        waitUntil([&] { return hub.source(deleted) && hub.source(expired) && hub.source(flaky); },
            "failure-class fixture sources start");

        const auto deletedOnly
            = QCoro::waitFor(hub.fetchItemLookup({ remoteItem, hub.scoped(deleted, QStringLiteral("gone")) }));
        require(!deletedOnly.hadTransientFailures && deletedOnly.authoritativeFailedAccounts == QStringList { deleted }
                && deletedOnly.transientFailedAccounts.isEmpty() && deletedOnly.items.size() == 1
                && deletedOnly.items[0].id == remoteItem,
            "Plex-style batch http_404 is authoritative and does not flag transient failure");

        for (const QString& accountCode : { QStringLiteral("http_401"), QStringLiteral("http_403"),
                 QStringLiteral("account_locked"), QStringLiteral("signed_out") }) {
            QCoro::waitFor(
                hub.call(expired, QStringLiteral("setFailure"), { { QStringLiteral("code"), accountCode } }));
            const auto accountFailed
                = QCoro::waitFor(hub.fetchItemLookup({ remoteItem, hub.scoped(expired, QStringLiteral("item")) }));
            require(!accountFailed.hadTransientFailures
                    && accountFailed.accountFailedAccounts == QStringList { expired }
                    && accountFailed.transientFailedAccounts.isEmpty() && accountFailed.items.size() == 1
                    && accountFailed.items[0].id == remoteItem,
                "account-level 401/403/locked/signed-out failures never block other accounts");
        }
        QCoro::waitFor(hub.call(
            expired, QStringLiteral("setFailure"), { { QStringLiteral("code"), QStringLiteral("http_401") } }));

        for (const QString& transientCode : { QStringLiteral("operation_timeout"), QStringLiteral("connection_refused"),
                 QStringLiteral("connection_reset"), QStringLiteral("dns_failure"), QStringLiteral("host_not_found"),
                 QStringLiteral("Host example.com not found"), QStringLiteral("source_unavailable"),
                 QStringLiteral("media_unavailable"), QStringLiteral("file_not_found"),
                 QStringLiteral("action_cancelled"), QStringLiteral("unexpected extension failure"),
                 QStringLiteral("http_503"), QStringLiteral("http_429"), QStringLiteral("network_error") }) {
            QCoro::waitFor(
                hub.call(flaky, QStringLiteral("setFailure"), { { QStringLiteral("code"), transientCode } }));
            const auto transientFailed
                = QCoro::waitFor(hub.fetchItemLookup({ remoteItem, hub.scoped(flaky, QStringLiteral("item")) }));
            require(transientFailed.hadTransientFailures
                    && transientFailed.transientFailedAccounts == QStringList { flaky }
                    && transientFailed.authoritativeFailedAccounts.isEmpty()
                    && transientFailed.accountFailedAccounts.isEmpty() && transientFailed.items.size() == 1
                    && transientFailed.items[0].id == remoteItem,
                "transient, storage-unavailable, DNS host-not-found, source_unavailable and unknown/free-text errors "
                "defer while returning resolvable items");
        }

        // Mixed queue restore + in-session retry via SourceHub::sourceAvailable.
        const QString flakyItem = hub.scoped(flaky, QStringLiteral("f1"));
        const QString deletedItem = hub.scoped(deleted, QStringLiteral("d1"));
        const QString expiredItem = hub.scoped(expired, QStringLiteral("e1"));
        const auto makeQueueItem = [](QString id, QString title) {
            MovieItem movie;
            movie.id = std::move(id);
            movie.title = std::move(title);
            movie.itemType = QStringLiteral("Movie");
            return movie;
        };
        DatabaseManager queueDb;
        require(queueDb.initialize(directory.filePath(QStringLiteral("queue-retry.sqlite"))), "queue retry db opens");
        {
            PlayQueueController writer(nullptr);
            writer.setPersistenceDatabase(&queueDb);
            require(writer.playNow({ makeQueueItem(remoteItem, QStringLiteral("Remote")),
                                       makeQueueItem(deletedItem, QStringLiteral("Deleted")),
                                       makeQueueItem(expiredItem, QStringLiteral("Expired")),
                                       makeQueueItem(flakyItem, QStringLiteral("Flaky")) },
                        0, true),
                "mixed queue saves");
            writer.flushPersistence();
        }
        const QString savedSnapshot = QCoro::waitFor(queueDb.loadSettingAsync(QStringLiteral("playback/localQueue")));
        require(!savedSnapshot.isEmpty(), "mixed queue snapshot persisted");

        PlayQueueController restored(nullptr);
        restored.setPersistenceDatabase(&queueDb);
        QObject::connect(&hub, &SourceHub::sourceAvailable, &restored, [&](const QString& accountId) {
            if (!restored.hasDeferredRestore())
                return;
            Async::runScoped(
                &restored, restored.retryDeferredRestore(accountId), [] { }, [](const std::exception_ptr&) { },
                "test retry local queue");
        });
        QCoro::waitFor(
            restored.restorePersistedQueue([&](QStringList ids) -> QCoro::Task<PlayQueueController::ResolvedItems> {
                auto lookup = co_await hub.fetchItemLookup(std::move(ids));
                co_return PlayQueueController::ResolvedItems { std::move(lookup.items), lookup.hadTransientFailures,
                    std::move(lookup.transientFailedAccounts) };
            }));
        require(restored.count() == 1 && restored.itemAt(0).id == remoteItem && restored.hasDeferredRestore()
                && QCoro::waitFor(queueDb.loadSettingAsync(QStringLiteral("playback/localQueue"))) == savedSnapshot,
            "mixed queue restores resolvable items immediately and preserves snapshot while flaky account is offline");

        // Bring the flaky account back online and run the existing library listing recovery.
        QCoro::waitFor(hub.call(flaky, QStringLiteral("setFailure"), { { QStringLiteral("code"), QString() } }));
        QCoro::waitFor(hub.fetchLibraryListing());
        waitUntil([&] { return !restored.hasDeferredRestore() && restored.count() == 2; },
            "in-session sourceAvailable retries deferred restore once flaky account recovers");
        require(restored.itemAt(0).id == remoteItem && restored.itemAt(1).id == flakyItem,
            "recovered restore brings back flaky items while pruning 404 and dropping 401 items");

        for (const QString& extra : { deleted, expired, flaky }) {
            registry.removeAccount(extra);
            waitUntil([&] { return !hub.source(extra); }, "cleanup extra failure-class source");
        }
    }

    require(QCoro::waitFor(hub.fetchSimilarItems(remoteItem)).empty()
            && QCoro::waitFor(hub.fetchLibraryFilterOptions(hub.scoped(remote, QStringLiteral("lib")))).isEmpty(),
        "operations a provider leaves out answer empty rather than failing");

    ArtworkSource::ImageRequest image;
    image.itemId = remoteItem;
    image.tag = QStringLiteral("t");
    image.imageType = QStringLiteral("Primary");
    image.maxWidth = 300;
    require(hub.imageUrl(image) == QStringLiteral("https://img.invalid/m1/Primary?w=300"),
        "artwork is built from the owning account's template with its own id");

    // Exercise provider decoding, account scoping, cache persistence and the
    // actual home/details artwork selector together: parent tags need parent IDs.
    const MovieItem inherited = QCoro::waitFor(hub.fetchItemDetails(remoteItem));
    MovieItem cached = metaFromJson<MovieItem>(metaToJson(inherited));
    ArtworkService artwork(QString(), 0, 1024, 1, nullptr);
    artwork.setSource(&hub);
    require(artwork.url(QVariant::fromValue(cached), QStringLiteral("landscape"), 400)
            == QStringLiteral("https://img.invalid/parent-thumb/Thumb?w=400"),
        "cached home cards request inherited thumbnails from their account-scoped owner");
    require(artwork.url(QVariant::fromValue(cached), QStringLiteral("backdrop"), 1920)
            == QStringLiteral("https://img.invalid/parent-backdrop/Backdrop?w=1920"),
        "details request inherited backdrops from their own owner, not the thumbnail owner");
    cached.thumbTag.clear();
    require(artwork.url(QVariant::fromValue(cached), QStringLiteral("landscape"), 400)
            == QStringLiteral("https://img.invalid/parent-backdrop/Backdrop?w=400"),
        "a home card without a thumbnail falls back to its backdrop owner");
    cached.thumbTag = QStringLiteral("own-thumb");
    cached.thumbItemId.clear();
    cached.albumId = hub.scoped(remote, QStringLiteral("album"));
    cached.albumPrimaryImageTag = QStringLiteral("album-cover");
    require(artwork.url(QVariant::fromValue(cached), QStringLiteral("landscape"), 400)
            == QStringLiteral("https://img.invalid/m1/Thumb?w=400"),
        "an item's own thumbnail overrides both inherited and album cover identities");

    const auto menuActions = [&](const QString& itemId, const QString& type) {
        QVariantList actions;
        int completed = -1;
        const auto connection = QObject::connect(
            &hub, &SourceHub::itemActionsReady, [&](int request, const QVariantList& result, const QString&) {
                completed = request;
                actions = result;
            });
        const int request = hub.requestItemActions(itemId, type);
        waitUntil([&] { return completed == request; }, "menu policy completes");
        QObject::disconnect(connection);
        return actions;
    };
    require(menuActions(remoteItem, QStringLiteral("Movie")).size() == 1
            && menuActions(remoteItem, QStringLiteral("Series")).isEmpty()
            && menuActions(hub.scoped(a, QStringLiteral("x")), QStringLiteral("Movie")).isEmpty(),
        "older providers retain type-filtered manifest actions through the asynchronous menu");

    QString changed;
    QString toast;
    bool toastIsError = true;
    QObject::connect(&hub, &Provider::contentChanged, [&changed](const QString& id) { changed = id; });
    QObject::connect(&hub, &Provider::toastRequested, [&](const QString& message, bool isError) {
        toast = message;
        toastIsError = isError;
    });
    QObject::connect(&registry, &ProviderRegistry::componentRequested, [](QObject *context) {
        qobject_cast<ProviderUiContext *>(context)->complete({ { QStringLiteral("name"), QStringLiteral("Weekend") } });
    });
    hub.runItemAction(QStringLiteral("tag"), remoteItem, QStringLiteral("Movie"));
    waitUntil([&] { return toast == QStringLiteral("tag:Weekend"); }, "an action can ask the viewer before it runs");
    require(!toastIsError, "a successful action reports an informational toast");
    require(changed == remoteItem, "the change it reports is scoped back");
    changed.clear();
    QCoro::waitFor(
        hub.call(remote, QStringLiteral("announce"), { { QStringLiteral("itemId"), QStringLiteral("m2") } }));
    waitUntil([&] { return changed == hub.scoped(remote, QStringLiteral("m2")); }, "pushed changes are scoped too");

    registry.setAccountEnabled(b, false);
    require(hub.sources().size() == 3 && !hub.source(b), "a disabled account leaves the hub");
    const auto disabled = QCoro::waitFor(hub.fetchItemLookup({ hub.scoped(b, "saved"), remoteItem }));
    require(disabled.hadTransientFailures && disabled.transientFailedAccounts == QStringList { b }
            && disabled.authoritativeFailedAccounts.isEmpty() && disabled.accountFailedAccounts.isEmpty()
            && disabled.items.size() == 1 && disabled.items.front().id == remoteItem,
        "a disabled viewer's queue rows wait without revealing titles or dropping the active viewer's rows");
    const auto remaining = QCoro::waitFor(hub.fetchLibraries());
    require(remaining.size() == 2, "and its libraries go with it");
    for (const LibraryItem& library : remaining)
        require(!library.name.contains(QStringLiteral(" · ")), "a name no longer shared is shown plain");
    require(hub.accountOf(hub.scoped(a, QStringLiteral("x"))) == a, "the others keep their scope");

    // Alternate profiles must never widen the selected viewer's permissions.
    // Independent servers still merge and deduplicate their selected results.
    const auto user = [&](const char *key, const char *server, QStringList libraries, bool exact = false) {
        const QString id = registry.finishSetup({},
            { { QStringLiteral("module"), QStringLiteral("fixture.test") },
                { QStringLiteral("account"), QLatin1String(key) }, { QStringLiteral("group"), QLatin1String(server) },
                { QStringLiteral("label"), QLatin1String(key) },
                { QStringLiteral("configuration"),
                    QVariantMap { { QStringLiteral("label"), QLatin1String(key) },
                        { QStringLiteral("libraries"), libraries }, { QStringLiteral("exact"), exact } } } });
        registry.useAccount(id);
        waitUntil([&] { return registry.sourceRunning(id); }, "the selected user commits before another login");
        return id;
    };
    // The account used last on each server is the one in use.
    const QString wide = user("wide", "s1", { QStringLiteral("m"), QStringLiteral("anime") });
    const QString same = user("same", "s1", { QStringLiteral("m") });
    const QString narrow = user("narrow", "s1", { QStringLiteral("m") });
    const QString twin = user("twin", "s2", { QStringLiteral("m") });
    const QString used = user("used", "s2", { QStringLiteral("m") });
    const QString other
        = user("other", "s3", { QStringLiteral("m"), QStringLiteral("anime"), QStringLiteral("shared") });
    const QString mine
        = user("mine", "s3", { QStringLiteral("m"), QStringLiteral("k"), QStringLiteral("shared") }, true);
    waitUntil([&] { return hub.source(narrow) && hub.source(used) && hub.source(mine); }, "the users in use start");
    const size_t browsed = hub.sources().size();
    const QString scopeKey = hub.libraryScopeKey();

    QStringList planned;
    for (const SourceHub::SearchTarget& target : QCoro::waitFor(hub.searchPlan()))
        planned.append(target.accountId);
    require(planned.contains(narrow) && !planned.contains(wide) && !planned.contains(same) && planned.contains(used)
            && !planned.contains(twin) && planned.contains(mine) && !planned.contains(other),
        "search uses only the selected viewer from every independent server");

    int updates = 0;
    std::vector<MovieItem> found;
    QCoro::waitFor(hub.searchProgressively(QStringLiteral("film"), 80, [&](SearchSource::Results results) {
        ++updates;
        found = std::move(results.value);
    }));
    require(updates >= 2, "results arrive as each account answers");
    QStringList s3;
    for (const MovieItem& item : found) {
        if (hub.accountOf(item.id) == mine || hub.accountOf(item.id) == other)
            s3.append(SourceHub::rawId(item.id));
    }
    s3.sort();
    require(s3 == QStringList({ QStringLiteral("exact"), QStringLiteral("k-1"), QStringLiteral("shared-1") }),
        "cross-server title/year duplicates disappear without losing unique libraries");
    require(std::count_if(found.begin(), found.end(),
                [](const MovieItem& item) { return SourceHub::rawId(item.id) == QStringLiteral("m-1"); })
            == 1,
        "the same movie from different servers appears once");
    require(!found.empty() && found.front().title == QStringLiteral("The Film"), "the exact title ranks first");
    require(hub.sources().size() == browsed && hub.libraryScopeKey() == scopeKey && !hub.source(wide)
            && !hub.source(same) && !hub.source(twin) && !hub.source(other)
            && std::none_of(found.begin(), found.end(),
                [&](const MovieItem& item) {
                    const QString owner = hub.accountOf(item.id);
                    return owner == wide || owner == same || owner == twin || owner == other
                        || SourceHub::rawId(item.id) == QStringLiteral("anime-1");
                }),
        "real search cannot expose an alternate viewer's unique restricted library");
    const auto shared = std::find_if(found.begin(), found.end(),
        [&](const MovieItem& item) { return SourceHub::rawId(item.id) == QStringLiteral("shared-1"); });
    require(shared != found.end() && hub.accountOf(shared->id) == mine,
        "an overlapping item still comes from the user in use when its server wins");
    // Cross-server identity is exercised through the real JS page decoder
    // and public search API, not a replica of the merge predicate.
    {
        DatabaseManager identityDatabase;
        const QString identityDirectory = directory.filePath(QStringLiteral("identity"));
        require(QDir().mkpath(identityDirectory), "isolated search identity state directory");
        require(identityDatabase.initialize(identityDirectory + QStringLiteral("/cache.sqlite")),
            "search identity database opens");
        ProviderRegistry identityRegistry(&identityDatabase);
        identityRegistry.setInstallDirectory(installs);
        identityRegistry.loadModules();
        SourceHub identityHub(&identityRegistry);
        QCoro::waitFor(identityRegistry.restore());
        const auto rows
            = [](const char *json) { return QJsonDocument::fromJson(QByteArray(json)).array().toVariantList(); };
        const QVariantList left = rows(R"JSON([
            {"id":"imdb","title":"Original title","type":"Movie","year":2000,"externalIds":{"IMDb":" TT123 "},"posterTag":"left"},
            {"id":"tvdb","title":"Original show","type":"Series","year":2001,"externalIds":{"Tvdb":"000456"}},
            {"id":"fallback","title":"Exact Name!","type":"Movie","year":2002},
            {"id":"conflict","title":"Conflict","type":"Movie","year":2003,"externalIds":{"Imdb":"tt333","Tmdb":"100"}},
            {"id":"remake","title":"Remake","type":"Movie","year":2004,"externalIds":{"Imdb":"tt444"}},
            {"id":"typed","title":"Shared type title","type":"Movie","year":2005,"externalIds":{"Tmdb":"500"}},
            {"id":"accent","title":"Amélie","type":"Movie","year":2006},
            {"id":"punctuation","title":"Name!","type":"Movie","year":2007},
            {"id":"episode","title":"Pilot","type":"Episode","year":2008,"seriesName":"One","season":1,"episode":1},
            {"id":"identified-episode","title":"One episode","type":"Episode","year":2008,"externalIds":{"Tvdb":"900"}},
            {"id":"unknown-year","title":"Undated","type":"Movie"},
            {"id":"bridge-tmdb","title":"First translation","type":"Movie","year":2009,"externalIds":{"Tmdb":"600"}},
            {"id":"bridge-imdb","title":"Second translation","type":"Movie","year":2009,"externalIds":{"Imdb":"tt600"}},
            {"id":"lonely","title":"Only a lookup","type":"Movie","year":2012,"externalIds":{"Imdb":"tt800"},"playable":false},
            {"id":"two-parter","title":"Two parter","type":"Episode","year":2008,"seriesName":"Three","season":1,"episode":1,"episodeEnd":2,"externalIds":{"Tvdb":"901"}},
            {"id":"lookup","title":"Lookup film","type":"Movie","year":2011,"externalIds":{"Imdb":"tt700"},"playable":false}
        ])JSON");
        const QVariantList right = rows(R"JSON([
            {"id":"imdb-copy","title":"Translated title","type":"Movie","year":2000,"externalIds":{"imdb":"imdb://tt123"},"posterTag":"right"},
            {"id":"tvdb-copy","title":"Translated show","type":"Series","year":2001,"externalIds":{"TVDB":"456"}},
            {"id":"fallback-copy","title":"EXACT NAME!","type":"Movie","year":2002},
            {"id":"conflict-other","title":"Conflict","type":"Movie","year":2003,"externalIds":{"Imdb":"tt333","Tmdb":"101"}},
            {"id":"remake-other","title":"Remake","type":"Movie","year":2004,"externalIds":{"Imdb":"tt445"}},
            {"id":"typed-series","title":"Shared type title","type":"Series","year":2005,"externalIds":{"Tmdb":"500"}},
            {"id":"accent-other","title":"Amelie","type":"Movie","year":2006},
            {"id":"punctuation-other","title":"Name","type":"Movie","year":2007},
            {"id":"episode-other","title":"Pilot","type":"Episode","year":2008,"seriesName":"Two","season":1,"episode":1},
            {"id":"identified-episode-copy","title":"Renamed episode","type":"Episode","year":2008,"externalIds":{"Tvdb":"900"}},
            {"id":"unknown-year-other","title":"Undated","type":"Movie"},
            {"id":"bridge","title":"Third translation","type":"Movie","year":2009,"externalIds":{"Tmdb":"600","Imdb":"tt600"}},
            {"id":"part-one","title":"Two parter","type":"Episode","year":2008,"seriesName":"Three","season":1,"episode":1,"externalIds":{"Tvdb":"901"}},
            {"id":"playable-copy","title":"The lookup film extended","type":"Movie","year":2011,"externalIds":{"Imdb":"tt700"}}
        ])JSON");
        const auto identityAccount = [&](const QString& key, const QString& detail, const QVariantList& items,
                                         const QVariantMap& variants = {}, const QVariantMap& detailsDelays = {}) {
            const QString account = identityRegistry.finishSetup({},
                { { QStringLiteral("module"), QStringLiteral("fixture.test") }, { QStringLiteral("account"), key },
                    { QStringLiteral("group"), key }, { QStringLiteral("label"), QStringLiteral("Private username") },
                    { QStringLiteral("detail"), detail },
                    { QStringLiteral("configuration"),
                        QVariantMap { { QStringLiteral("searchItems"), items },
                            { QStringLiteral("variants"), variants },
                            { QStringLiteral("detailsDelays"), detailsDelays },
                            { QStringLiteral("server"),
                                QStringLiteral("https://media.example:32400/private?token=secret") } } } });
            identityRegistry.useAccount(account);
            waitUntil([&] { return identityHub.source(account) != nullptr; }, "identity source joins");
            return account;
        };
        const QVariantMap leftVariants = QJsonDocument::fromJson(R"JSON({"imdb":[{"id":"v","sizeBytes":9000000000,
            "bitrate":10000000,"streams":[{"index":0,"type":"Video","codec":"h264","width":1920,"height":1080}]}],
            "fallback":[{"id":"v","streams":[{"index":0,"type":"Video","codec":"h264","width":1280,"height":720}]},
            {"id":"uhd","bitrate":40000000,
            "streams":[{"index":0,"type":"Video","codec":"hevc","width":3840,"height":2160,"rangeType":"HDR10"}]}]})JSON")
                                             .object()
                                             .toVariantMap();
        const QVariantMap rightVariants = QJsonDocument::fromJson(R"JSON({"imdb-copy":[{"id":"v","bitrate":40000000,
            "streams":[{"index":0,"type":"Video","codec":"hevc","width":3840,"height":1600,"rangeType":"HDR10"}]}],
            "fallback-copy":[{"id":"v","streams":[{"index":0,"type":"Video","codec":"h264","width":1920,"height":1080}]}]})JSON")
                                              .object()
                                              .toVariantMap();
        const QString first
            = identityAccount(QStringLiteral("identity-a"), QStringLiteral("d3fb29df803f"), left, leftVariants);
        // One copy's details are slow, as from a server that is struggling.
        const QString second = identityAccount(QStringLiteral("identity-b"), QStringLiteral("media"), right,
            rightVariants, { { QStringLiteral("fallback-copy"), 1500 } });
        for (const QString& account : { first, second }) {
            const QVariantMap origin = identityHub.originOf(identityHub.scoped(account, QStringLiteral("lib")));
            require(origin.value(QStringLiteral("serverName")).toString() == QStringLiteral("media.example:32400")
                    && origin.value(QStringLiteral("duplicateServer")).toBool()
                    && !origin.value(QStringLiteral("userName")).toString().isEmpty(),
                "machine IDs and generic names display the usable host and port, and duplicate servers flag userName");
            const QString named = identityHub.sourceNameOf(identityHub.scoped(account, QStringLiteral("lib")));
            require(!named.isEmpty() && !named.contains(QStringLiteral("media")) && !named.contains(QLatin1Char(':')),
                "why something can't play names the provider instead, never an address");
        }
        std::vector<MovieItem> results;
        QCoro::waitFor(identityHub.searchProgressively(
            QStringLiteral("zz"), 80, [&](SearchSource::Results batch) { results = std::move(batch.value); }));
        QSet<QString> actual;
        for (const MovieItem& item : results)
            actual.insert(SourceHub::rawId(item.id));
        require(actual
                == QSet<QString> { QStringLiteral("imdb"), QStringLiteral("tvdb"), QStringLiteral("fallback"),
                    QStringLiteral("conflict"), QStringLiteral("conflict-other"), QStringLiteral("remake"),
                    QStringLiteral("remake-other"), QStringLiteral("typed"), QStringLiteral("typed-series"),
                    QStringLiteral("accent"), QStringLiteral("accent-other"), QStringLiteral("punctuation"),
                    QStringLiteral("punctuation-other"), QStringLiteral("episode"), QStringLiteral("episode-other"),
                    QStringLiteral("identified-episode"), QStringLiteral("unknown-year"),
                    QStringLiteral("unknown-year-other"), QStringLiteral("bridge-tmdb"), QStringLiteral("two-parter"),
                    QStringLiteral("part-one"), QStringLiteral("playable-copy"), QStringLiteral("lonely") },
            "database identities merge across servers, conflicts/types/remakes stay separate, and fallback is exact; "
            "a two-episode file is not another copy of its first episode");
        // A merged title shows its playable copy even when a lookup ranked
        // above it, and a lone lookup follows playable answers as close to the query.
        const auto playableCopy = std::find_if(results.begin(), results.end(),
            [](const MovieItem& item) { return SourceHub::rawId(item.id) == QStringLiteral("playable-copy"); });
        require(playableCopy != results.end()
                && identityHub.alternatesOf(playableCopy->id)
                    == QStringList({ playableCopy->id, identityHub.scoped(first, QStringLiteral("lookup")) }),
            "a merged title is shown from the copy that can play, with the lookup last among its copies");
        require(SourceHub::rawId(results.back().id) == QStringLiteral("lonely"),
            "a lookup with no playable copy still shows, after playable answers as close to the query");
        const auto closer = QCoro::waitFor(identityHub.searchItems(QStringLiteral("lookup film"), 80));
        require(!closer.empty() && SourceHub::rawId(closer.front().id) == QStringLiteral("playable-copy"),
            "a title whose lookup matches the query best is still shown from its playable copy");
        const auto lookupChoices = QCoro::waitFor(identityHub.sourceChoices(playableCopy->id));
        require(lookupChoices.size() == 2 && lookupChoices[1].candidate.lookupOnly
                && lookupChoices[1].problem == QStringLiteral("Nothing to play from here"),
            "the source menu ranks the lookup last with its reason");
        const auto winner = std::find_if(results.begin(), results.end(),
            [](const MovieItem& item) { return SourceHub::rawId(item.id) == QStringLiteral("imdb"); });
        require(winner != results.end() && identityHub.accountOf(winner->id) == first
                && winner->posterTag == QStringLiteral("left"),
            "the stable search-plan winner retains its owning account and artwork");
        // The merged result keeps every copy, best-ranked first, under any member.
        const QString copy = identityHub.scoped(second, QStringLiteral("imdb-copy"));
        require(identityHub.alternatesOf(winner->id) == QStringList({ winner->id, copy })
                && identityHub.alternatesOf(copy) == identityHub.alternatesOf(winner->id),
            "a merged title keeps its other copies in ranked order");
        require(identityHub.alternatesOf(identityHub.scoped(first, QStringLiteral("conflict"))).isEmpty(),
            "a title on one source has no alternates");
        require(identityHub.alternatesOf(identityHub.scoped(first, QStringLiteral("bridge-tmdb"))).size() == 3,
            "copies joined through a bridging ID are all kept");
        auto choices = QCoro::waitFor(identityHub.sourceChoices(winner->id));
        require(choices.size() == 2 && choices[0].candidate.itemId == copy && choices[0].problem.isEmpty()
                && choices[0].quality == QStringLiteral("4K · HDR10 · HEVC · 40 Mbps")
                && choices[1].quality == QStringLiteral("1080p · H.264 · 8.4 GB") && choices[1].problem.isEmpty(),
            "the copies rank by quality from their details; unknown bandwidth deranks nothing");
        identityHub.setVideoCodecs({ QStringLiteral("h264") }, true);
        choices = QCoro::waitFor(identityHub.sourceChoices(copy));
        require(choices.size() == 2 && choices[0].candidate.itemId == winner->id
                && choices[1].problem == QStringLiteral("This device can’t play HEVC"),
            "a copy this device can't decode ranks last with a reason");
        identityHub.setVideoCodecs({}, false);
        identityHub.noteHeavyBuffering(copy);
        choices = QCoro::waitFor(identityHub.sourceChoices(copy));
        require(choices.size() == 2 && choices[0].candidate.itemId == winner->id && !choices[1].problem.isEmpty(),
            "a copy that buffered heavily ranks below one that should play");
        int choicesRequest = 0;
        QVariantList menuRows;
        QObject::connect(
            &identityHub, &SourceHub::sourceChoicesReady, [&](int request, const QString&, const QVariantList& answer) {
                if (request == choicesRequest)
                    menuRows = answer;
            });
        choicesRequest = identityHub.requestSourceChoices(winner->id);
        waitUntil([&] { return !menuRows.isEmpty(); }, "source menu rows arrive");
        require(menuRows.size() == 2
                && menuRows[0].toMap().value(QStringLiteral("name")).toString() == QStringLiteral("media.example:32400")
                && menuRows[0].toMap().value(QStringLiteral("playable")).toBool()
                && !menuRows[1].toMap().value(QStringLiteral("playable")).toBool()
                && !menuRows[1].toMap().value(QStringLiteral("problem")).toString().isEmpty(),
            "source menu rows name the server and carry quality and reason");
        const QVariantList names = identityHub.sourceNames(copy);
        require(names.size() == 2 && names[0].toMap().value(QStringLiteral("itemId")).toString() == winner->id
                && names[1].toMap().value(QStringLiteral("name")).toString() == QStringLiteral("media.example:32400")
                && names[1].toMap().value(QStringLiteral("quality")).toString().isEmpty(),
            "before any details the menu lists the copies by name in search order");
        // A slow copy holds back only its own row: the others' quality shows
        // as soon as their details arrive.
        const QString quick = identityHub.scoped(first, QStringLiteral("fallback"));
        const QString slow = identityHub.scoped(second, QStringLiteral("fallback-copy"));
        require(identityHub.alternatesOf(quick).size() == 2, "the exact-title fallback copies are one title");
        std::vector<QHash<QString, QString>> answers;
        QObject::connect(
            &identityHub, &SourceHub::sourceChoicesReady, [&](int request, const QString&, const QVariantList& answer) {
                if (request != choicesRequest)
                    return;
                QHash<QString, QString> quality;
                for (const QVariant& row : answer)
                    quality.insert(row.toMap().value(QStringLiteral("itemId")).toString(),
                        row.toMap().value(QStringLiteral("quality")).toString());
                answers.push_back(quality);
            });
        choicesRequest = identityHub.requestSourceChoices(quick);
        waitUntil([&] { return !answers.empty() && !answers.back().value(slow).isEmpty(); },
            "the slow copy's quality arrives last");
        const auto quickFirst = std::find_if(
            answers.begin(), answers.end(), [&](const auto& answer) { return !answer.value(quick).isEmpty(); });
        require(quickFirst != answers.end() && quickFirst->value(slow).isEmpty()
                && quickFirst->value(quick) == QStringLiteral("720p · H.264")
                && answers.back().value(slow) == QStringLiteral("1080p · H.264"),
            "each copy's row fills in when its own details arrive, before a slow copy answers");

        auto episode = QCoro::waitFor(identityHub.fetchItemDetails(quick, QStringLiteral("choice")));
        episode.seriesId = identityHub.scoped(first, QStringLiteral("show"));
        episode.mediaSources.move(1, 0);
        MediaStreamInfo sound;
        sound.type = QStringLiteral("Audio");
        sound.language = QStringLiteral("eng");
        sound.index = 1; // Servers always send it.
        for (auto& file : episode.mediaSources)
            file.streams.append(sound);
        episode.mediaSources[0].name = "Show - S01E01 - UHD";
        episode.mediaSources[1].name = "Show - S01E01 - HD";
        episode.mediaSources[1].streams[0].width = 1920;
        episode.mediaSources[1].streams[0].height = 1080;
        episode.mediaSources[1].bitRate = 10000000;
        identityHub.chooseVersion(episode, 1, &identityDatabase);
        const auto saved = QCoro::waitFor(identityDatabase.loadSettingAsync(QString(VersionChoicesKey)));
        identityHub.loadVersionChoices({});
        require(identityHub.versions(episode).first() == 0, "without a choice the first file plays");
        identityHub.loadVersionChoices(saved);
        auto unlisted = episode;
        unlisted.itemType = "Episode";
        unlisted.mediaSources.clear();
        unlisted.seriesId.clear();
        require(identityHub.needsVersionDetails(unlisted), "look up the saved title even when no count is known");
        unlisted.id = identityHub.scoped(first, "next");
        unlisted.seriesId = episode.seriesId;
        require(identityHub.needsVersionDetails(unlisted), "look up the series choice on the next episode too");
        require(identityHub.versions(episode).first() == 1 && identityHub.versions(episode, true).first() == 0,
            "a file picked before restart wins over Automatic");
        episode.id = identityHub.scoped(first, QStringLiteral("next"));
        episode.mediaSources[1].id = QStringLiteral("different-file");
        episode.mediaSources[0].name = "Show - S01E02 - UHD";
        episode.mediaSources[1].name = "Show - S01E02 - HD";
        episode.mediaSources[1].streams[0].width = 1916;
        episode.mediaSources[1].streams[0].height = 800;
        require(identityHub.versions(episode).first() == 1, "the next episode follows the edition, not the file id");
        identityHub.chooseVersion(episode, -1, &identityDatabase);
        require(!identityHub.needsVersionDetails(unlisted), "Automatic leaves unknown rows free to play at once");
        require(identityHub.versions(episode).first() == 0, "Automatic clears the series choice");
        identityHub.setPlaybackPreferences(20000000, false, false, 0);
        require(
            identityHub.versions(episode).first() == 1, "a file over the viewer's limit gives way to one that fits");
        identityHub.setPlaybackPreferences(20000000, true, false, 0);
        require(identityHub.versions(episode).first() == 0, "a limit that may not hold at home is no reason");
        identityHub.setPlaybackPreferences(0, false, false, 0);

        // A downloaded copy merges by title and year. It is on this device:
        // named, never offline, and ahead of the servers.
        const QString downloadPath = identityDirectory + QStringLiteral("/Original title.mkv");
        {
            QFile file(downloadPath);
            require(file.open(QIODevice::WriteOnly) && file.write("x") == 1, "download fixture writes");
        }
        LocalProvider downloads(QStringLiteral("spool-downloads"), {}, nullptr,
            { QVariantMap { { QStringLiteral("path"), downloadPath }, { QStringLiteral("size"), 1 },
                { QStringLiteral("downloadId"), QStringLiteral("original") },
                { QStringLiteral("modified"), QFileInfo(downloadPath).lastModified() },
                { QStringLiteral("metadata"),
                    QVariantMap { { QStringLiteral("title"), QStringLiteral("Original title") },
                        { QStringLiteral("year"), 2000 }, { QStringLiteral("type"), QStringLiteral("Movie") } } } } },
            identityDirectory + QStringLiteral("/offline-state"));
        bool scanned = false;
        QObject::connect(&downloads, &Provider::contentChanged, [&scanned] { scanned = true; });
        identityHub.addSource(&downloads);
        waitUntil([&] { return scanned && downloads.ready(); }, "the downloads finish their first scan");
        const auto withDownload = QCoro::waitFor(identityHub.searchItems(QStringLiteral("original title"), 80));
        const auto film = std::find_if(withDownload.begin(), withDownload.end(),
            [&](const MovieItem& item) { return identityHub.alternatesOf(item.id).size() == 3; });
        require(film != withDownload.end(), "a downloaded copy joins the server copies of its title");
        const QStringList copies = identityHub.alternatesOf(film->id);
        const auto local = std::find_if(copies.begin(), copies.end(),
            [&](const QString& id) { return identityHub.accountOf(id) == QStringLiteral("spool-downloads"); });
        require(local != copies.end(), "the downloaded copy is one of them");
        choices = QCoro::waitFor(identityHub.sourceChoices(film->id));
        require(choices.size() == 3 && choices[0].candidate.itemId == *local && choices[0].problem.isEmpty(),
            "the downloaded copy ranks first and is not offline");
        bool named = false;
        for (const QVariant& row : identityHub.sourceNames(film->id))
            named |= row.toMap().value(QStringLiteral("itemId")).toString() == *local
                && row.toMap().value(QStringLiteral("name")).toString() == downloads.displayName();
        require(named, "the downloaded copy is named after its source");
        identityHub.removeSource(QStringLiteral("spool-downloads"));
        ArtworkSource::ImageRequest request;
        request.itemId = winner->id;
        request.imageType = QStringLiteral("Primary");
        request.tag = winner->posterTag;
        request.maxWidth = 300;
        require(identityHub.imageUrl(request) == QStringLiteral("https://img.invalid/imdb/Primary?w=300")
                && QCoro::waitFor(identityHub.fetchItemDetails(winner->id)).id == winner->id,
            "deduplicated results still activate and request artwork through the winning provider");
        const auto limited = QCoro::waitFor(identityHub.searchItems(QStringLiteral("zz"), 2));
        require(limited.size() == 2 && SourceHub::rawId(limited[0].id) == QStringLiteral("imdb")
                && SourceHub::rawId(limited[1].id) == QStringLiteral("tvdb"),
            "duplicate rows do not consume the final ranked result limit");

        const auto fail = [&](const QString& account, const QString& code) {
            QCoro::waitFor(
                identityHub.call(account, QStringLiteral("setFailure"), { { QStringLiteral("code"), code } }));
        };
        fail(second, "offline");
        SearchSource::Results batch;
        auto collect = [&](SearchSource::Results result) { batch = std::move(result); };
        QCoro::waitFor(identityHub.searchProgressively("film", 80, collect));
        require(batch.answered && !batch.value.empty() && batch.unanswered == QSet<QString> { second },
            "the successful rows and unanswered account arrive together");
        SearchController search(&identityHub, nullptr, nullptr);
        const auto settle = [&] { waitUntil([&] { return !search.busy(); }, "search settled"); };
        search.search("film");
        settle();
        require(!search.failed() && search.resultCount() > 0 && !search.warning().isEmpty()
                && !search.warning().contains("media.example"),
            "partial search uses a safe name");
        fail(first, "http_401");
        fail(second, {});
        search.retry();
        settle();
        require(!search.failed() && search.warning().isEmpty() && search.resultCount() == int(results.size()),
            "retry asks only the missing account and merges recovered copies");
        fail(second, "offline");
        search.search("broken");
        settle();
        require(search.failed() && search.needsSignIn() && !search.resultCount(),
            "all failed, including an expired sign-in");
        fail(first, "action_cancelled");
        fail(second, "cancelled");
        int cancelledUpdates = 0;
        QCoro::waitFor(
            identityHub.searchProgressively("cancel", 80, [&](SearchSource::Results) { ++cancelledUpdates; }));
        require(!cancelledUpdates, "cancellation does not publish failures");
        fail(first, {});
        fail(second, {});
        for (int group = 0; group < 3; ++group) {
            QVariantList episodes;
            for (int i = group * 80; i < std::min(200, (group + 1) * 80); ++i) {
                const QString id = QStringLiteral("episode-%1").arg(i);
                episodes.append(QVariantMap { { "id", id }, { "title", "Pilot" }, { "type", "Episode" } });
            }
            identityAccount(QStringLiteral("episodes-%1").arg(group), "Shows", episodes);
        }
        search.search("Pilot");
        settle();
        require(search.episodeResults()->count() == 80 && search.movieResults()->count() >= 3
                && search.clipped() == QStringList { "episodes" },
            "200 higher-ranked episodes cannot displace films");
    }

    registry.useAccount(wide);
    waitUntil([&] { return !hub.source(narrow); }, "choosing another user sets the last one aside");
    const auto browsing = hub.sources();
    require(std::find(browsing.begin(), browsing.end(), hub.source(wide)) != browsing.end(),
        "an account running for search is promoted when chosen");
    const QString pagingAccount = add("fixture.test", "pagination", { { QStringLiteral("pagination"), true } });
    waitUntil([&] { return hub.source(pagingAccount) != nullptr; }, "pagination fixture starts");
    const auto scoped = [&](const char *id) { return hub.scoped(pagingAccount, QString::fromLatin1(id)); };
    auto *portable = qobject_cast<PortableProvider *>(hub.source(pagingAccount));
    require(portable != nullptr, "fixture exposes the portable catalogue");
    const auto sparse = QCoro::waitFor(hub.fetchEpisodes(scoped("sparse")));
    require(sparse.size() == 3 && sparse[0].id == scoped("first") && sparse[1].id == scoped("second")
            && sparse[2].id == scoped("last"),
        "collectors traverse short and empty pages with opaque advancing cursors");
    require(sparse[0].playlistItemId == QStringLiteral("entry:first"), "occurrence IDs remain opaque and unscoped");
    const auto descriptor = BrowseDescriptor::library(scoped("sparse"), QStringLiteral("movies"));
    const auto first = QCoro::waitFor(hub.fetchBrowsePage(descriptor, 0, 100, {}, std::nullopt));
    const auto final = QCoro::waitFor(hub.fetchBrowsePage(descriptor, 2, 100, {}, first.nextCursor));
    require(first.items.size() == 2 && first.nextCursor == QStringLiteral("s:1") && !first.exhausted
            && final.startIndex == 2 && final.items.size() == 1 && final.items.front().id == scoped("last")
            && final.exhausted && !final.nextCursor,
        "browse follows the opaque cursor across an empty page without advancing the UI offset");
    try {
        const auto endless = BrowseDescriptor::library(scoped("empty-forever"), QStringLiteral("movies"));
        QCoro::waitFor(hub.fetchBrowsePage(endless, 0, 100, {}, std::nullopt));
        require(false, "browse cannot wait forever for the first row");
    } catch (const std::exception& error) {
        require(QByteArray(error.what()) == "invalid_pagination", "an empty browse has a bounded cursor walk");
    }
    require(QCoro::waitFor(hub.fetchSeasons(scoped("many"))).size() == 205,
        "seasons are collected beyond the first hundred rows");
    const auto credits = QCoro::waitFor(hub.fetchItemsByPerson(scoped("many"), 150));
    require(credits.items.size() == 150 && credits.items.back().id == scoped("149"),
        "person credits honor their requested maximum across pages");
    require(QCoro::waitFor(portable->fetchResumeItems(150)).size() == 150
            && QCoro::waitFor(portable->fetchNextUpEpisodes(150)).size() == 150,
        "requested-count lists fill their limit across provider pages");
    const auto rejects = [&](QCoro::Task<std::vector<MovieItem>> task, const char *code) {
        try {
            QCoro::waitFor(std::move(task));
        } catch (const std::exception& error) {
            return QByteArray(error.what()) == code;
        }
        return false;
    };
    require(rejects(portable->fetchEpisodes(QStringLiteral("repeat")), "invalid_pagination"),
        "repeated cursors fail rather than looping");
    require(rejects(portable->fetchEpisodes(QStringLiteral("missing")), "invalid_pagination"),
        "nonterminal pages require continuation");
    require(rejects(portable->fetchEpisodes(QStringLiteral("empty-forever")), "response_limit"),
        "collect-all has a hard page ceiling even for advancing empty pages");
    try {
        QCoro::waitFor(portable->fetchItemsByPerson(QStringLiteral("empty-forever"), 1));
        require(false, "requested-count collectors must enforce the page ceiling");
    } catch (const std::exception& error) {
        require(QByteArray(error.what()) == "response_limit", "requested-count page ceiling reports response_limit");
    }
    require(rejects(portable->fetchEpisodes(QStringLiteral("too-many")), "response_limit"),
        "collect-all refuses false completion at ten thousand rows");

    QStringList ids;
    for (int i = 0; i < 101; ++i)
        ids.append(hub.scoped(pagingAccount, QString::number(i)));
    ids.insert(1, ids.at(17));
    ids.append(ids.at(100));
    ids.append(scoped("missing"));
    const auto fetched = QCoro::waitFor(hub.fetchItemsByIds(ids));
    QStringList ordered;
    for (const MovieItem& row : fetched)
        ordered.append(row.id);
    ids.removeLast();
    require(ordered == ids, "ID lookup reconstructs every duplicate occurrence in input order and omits missing IDs");
    const QVariantMap stats = QCoro::waitFor(hub.call(pagingAccount, QStringLiteral("batchStats")));
    const QVariantList requests = stats.value(QStringLiteral("requests")).toList();
    QSet<QString> requested;
    require(requests.size() == 3, "one hundred and two unique IDs use three bounded batches");
    for (const QVariant& request : requests) {
        const QVariantList batch = request.toList();
        require(batch.size() <= 50, "each metadata request contains at most fifty IDs");
        for (const QVariant& id : batch) {
            require(!requested.contains(id.toString()), "each unique ID is fetched only once");
            requested.insert(id.toString());
        }
    }
    require(requested.size() == 102, "batch records contain every unique requested ID including missing metadata");
    require(stats.value(QStringLiteral("maximumActive")).toInt() <= 2, "metadata batches have bounded concurrency");
    QStringList rawIds;
    for (int i = 0; i < 101; ++i)
        rawIds.append(QString::number(i));
    auto lookupA = portable->fetchItemsByIds(rawIds);
    auto lookupB = portable->fetchItemsByIds(rawIds);
    require(QCoro::waitFor(std::move(lookupA)).size() == 101 && QCoro::waitFor(std::move(lookupB)).size() == 101,
        "concurrent callers both complete their metadata lookups");
    require(QCoro::waitFor(hub.call(pagingAccount, QStringLiteral("batchStats")))
                .value(QStringLiteral("maximumActive"))
                .toInt()
            == 2,
        "two overlapping callers still issue at most two batches per account");
    for (const QString& operation : { QStringLiteral("groupSend"), QStringLiteral("remoteCommand") }) {
        QVariantMap command { { QStringLiteral("itemIds"), QStringList { scoped("first"), remoteItem } },
            { QStringLiteral("action"), QStringLiteral("setQueue") } };
        const QVariantMap arguments = operation == QStringLiteral("remoteCommand")
            ? QVariantMap { { QStringLiteral("command"), command } }
            : command;
        try {
            QCoro::waitFor(hub.call(pagingAccount, operation, arguments));
            require(false, "mixed-account server queues must fail");
        } catch (const std::exception& error) {
            require(QByteArray(error.what()) == "mixed_source_queue", "mixed queues have a distinct error");
        }
    }
    require(QCoro::waitFor(hub.call(pagingAccount, QStringLiteral("batchStats")))
                .value(QStringLiteral("queueCalls"))
                .toInt()
            == 0,
        "mixed queues fail before invoking provider code");
    QCoro::waitFor(hub.call(pagingAccount, QStringLiteral("groupSend"),
        { { QStringLiteral("itemIds"), QStringList { scoped("first"), scoped("first") } } }));
    const QVariantMap queue = QCoro::waitFor(hub.call(pagingAccount, QStringLiteral("batchStats")));
    require(queue.value(QStringLiteral("queue")).toStringList()
            == QStringList { QStringLiteral("first"), QStringLiteral("first") },
        "valid server queues store raw IDs while retaining duplicate occurrences");
    require(QCoro::waitFor(portable->fetchSearchSuggestions()).empty(),
        "an account without suggestions never substitutes its populated resume results");
    const QString reporting = add("fixture.test", "reporting",
        { { QStringLiteral("catalogueCapabilities"), true },
            { QStringLiteral("label"), QStringLiteral("Reporting") } });
    waitUntil([&] { return hub.source(reporting) != nullptr; }, "reporting account starts");
    const auto suggestions = QCoro::waitFor(hub.source(reporting)->search()->fetchSearchSuggestions());
    require(suggestions.size() == 1 && suggestions.front().id == QStringLiteral("suggestion"),
        "negotiated suggestions invoke the dedicated operation");
    const QString song = hub.scoped(reporting, QStringLiteral("song"));
    std::vector<SourceHub::ReportingQueueEntry> reportingItems { { song, QStringLiteral("opaque:first"), true },
        { remoteItem, {}, false }, { song, QStringLiteral("opaque:second"), true },
        { hub.scoped(reporting, QStringLiteral("film")), {}, false } };
    hub.setPlaybackQueue(reportingItems, 2);
    PlaybackSession session;
    session.itemId = song;
    session.playSessionId = QStringLiteral("unchanged-session");
    const auto reports = [&]() {
        return QCoro::waitFor(hub.call(reporting, QStringLiteral("reportStats")))
            .value(QStringLiteral("reports"))
            .toList();
    };
    const auto progress
        = [&]() { QCoro::waitFor(hub.playback()->reportPlaybackProgress(session, 100, false, 1, 100, false)); };
    QCoro::waitFor(hub.playback()->reportPlaybackStart(session, 1, 100, false));
    const QVariantMap started = reports().last().toMap();
    const QVariantMap initialQueue = started.value(QStringLiteral("queue")).toMap();
    const QVariantList rows = initialQueue.value(QStringLiteral("items")).toList();
    require(rows.size() == 3 && rows.at(0).toMap().value("itemId").toString() == "song"
            && rows.at(1).toMap().value("itemId").toString() == "song"
            && rows.at(0).toMap().value("entryId").toString() == "opaque:first"
            && rows.at(1).toMap().value("entryId").toString() == "opaque:second"
            && rows.at(0).toMap().value("mediaType").toString() == "audio"
            && rows.at(2).toMap().value("mediaType").toString() == "video" && started.value("queueIndex").toInt() == 1,
        "reports filter foreign accounts, preserve duplicate occurrences and adjust the current index");
    hub.setPlaybackQueue(reportingItems, 3);
    progress();
    require(!reports().last().toMap().contains("queue") && reports().last().toMap().value("queueIndex").toInt() == 2,
        "index-only changes do not resend the immutable queue snapshot");
    QCoro::waitFor(hub.playback()->reportPlaybackStart(session, 1, 100, false));
    require(reports().last().toMap().value("queue").toMap() == initialQueue,
        "every playback start includes the current snapshot even when membership is unchanged");
    std::swap(reportingItems[0], reportingItems[2]);
    hub.setPlaybackQueue(reportingItems, 0);
    progress();
    const QVariantMap reordered = reports().last().toMap().value("queue").toMap();
    require(reordered.value("revision") != initialQueue.value("revision")
            && reordered.value("items").toList().first().toMap().value("entryId").toString() == "opaque:second",
        "queue edits reach an unchanged playback session as a new occurrence-ordered revision");
    hub.setPlaybackQueue(reportingItems, -1);
    progress();
    require(!reports().last().toMap().contains("queue") && !reports().last().toMap().contains("queueIndex"),
        "unknown shuffled duplicate occurrence indexes are omitted rather than guessed");
    QCoro::waitFor(hub.playback()->reportPlaybackStopped(session, 100, false, 1));
    require(!reports().last().toMap().contains("queue") && !reports().last().toMap().contains("queueIndex"),
        "stop reports retain their existing queue-free contract");
    registry.setAccountEnabled(reporting, false);
    registry.setAccountEnabled(reporting, true);
    waitUntil([&] { return hub.source(reporting) != nullptr; }, "reporting source restarts");
    progress();
    require(reports().last().toMap().value("queue").toMap() == reordered,
        "a restarted provider receives the cached queue even before another start or membership change");
    int queueStatuses = 0;
    int playbackErrors = 0;
    QObject::connect(&hub, &Provider::errorOccurred, [&] { ++playbackErrors; });
    QObject::connect(&hub, &SourceHub::accountEvent, [&](const QString&, const QString& type, const QVariantMap&) {
        if (type == QStringLiteral("playbackQueueStatus"))
            ++queueStatuses;
    });
    QCoro::waitFor(hub.call(reporting, QStringLiteral("queueStatus"),
        { { "revision", QStringLiteral("stale") }, { "state", QStringLiteral("unavailable") } }));
    QCoro::waitFor(hub.call(reporting, QStringLiteral("queueStatus"),
        { { "revision", reordered.value("revision") }, { "state", QStringLiteral("unavailable") } }));
    waitUntil([&] { return queueStatuses == 1; }, "only the current queue revision exposes nonfatal status");
    require(playbackErrors == 0, "optional queue limitations never become playback failures");
    reportingItems.erase(reportingItems.begin());
    hub.setPlaybackQueue(reportingItems, 1);
    progress();
    const QVariantList afterRemoval = reports().last().toMap().value("queue").toMap().value("items").toList();
    require(afterRemoval.size() == 2 && afterRemoval.first().toMap().value("entryId").toString() == "opaque:first",
        "removing the second occurrence keeps the first occurrence of the same media ID");
    std::vector<SourceHub::ReportingQueueEntry> longQueue;
    for (int i = 0; i < 1000; ++i)
        longQueue.push_back({ song, QString::number(i), true });
    hub.setPlaybackQueue(longQueue, 315);
    progress();
    const auto middle = reports().last().toMap();
    const auto window = middle.value("queue").toMap().value("items").toList();
    require(window.size() == 1000 && middle.value("queueIndex").toInt() == 315
            && window.at(315).toMap().value("entryId").toString() == "315",
        "a thousand entries fit in one report");
    for (int i = 1000; i < 2500; ++i)
        longQueue.push_back({ song, QString::number(i), true });
    const auto reportAt = [&](int index) {
        hub.setPlaybackQueue(longQueue, index);
        QCoro::waitFor(hub.playback()->reportPlaybackStart(session, 1, 100, false));
        const auto report = reports().last().toMap();
        const auto rows = report.value("queue").toMap().value("items").toList();
        const int current = report.value("queueIndex").toInt();
        require(
            rows.size() == 1000 && rows.value(current).toMap().value("entryId").toString() == QString::number(index),
            "the report keeps the selected occurrence of a repeated item");
        return index - current;
    };
    require(reportAt(0) == 0 && reportAt(899) == 0, "a hundred following rows keep the window still");
    const int shifted = reportAt(900);
    require(shifted >= 250 && reportAt(901) == shifted && reportAt(shifted + 100) == shifted,
        "the window moves in large steps and stays still away from the edges");
    require(reportAt(shifted + 99) <= shifted - 250, "stepping back near the start moves the window back");
    hub.setPlaybackQueue({}, -1);
    progress();
    require(reports().last().toMap().contains("queue")
            && reports().last().toMap().value("queue").toMap().value("items").toList().isEmpty(),
        "empty membership is reported as an explicit new revision, not stale cached entries");
    PlaybackSession baselineSession;
    baselineSession.itemId = remoteItem;
    QCoro::waitFor(hub.playback()->reportPlaybackStart(baselineSession, 1, 100, false));
    const QVariantMap baselineReport
        = QCoro::waitFor(hub.call(remote, QStringLiteral("reportStats"))).value("reports").toList().last().toMap();
    require(!baselineReport.contains("queue") && !baselineReport.contains("queueIndex"),
        "accounts without queue reporting retain baseline reports without queue fields");
    {
        DatabaseManager homeDatabase;
        require(homeDatabase.initialize(directory.filePath(QStringLiteral("home/cache.sqlite"))),
            "isolated homepage database opens");
        require(
            ProviderPackage::install(ProviderFixture::package(QStringLiteral("fixture.other")), installs).has_value(),
            "second Home provider fixture installs");
        ProviderRegistry homeRegistry(&homeDatabase);
        homeRegistry.setInstallDirectory(installs);
        homeRegistry.loadModules();
        SourceHub homeHub(&homeRegistry);
        ItemStateLedger& ledger = *homeHub.itemStates();
        homeHub.setPlaybackActive(true);
        QCoro::waitFor(homeRegistry.restore());
        LibraryPrefetchController homePrefetch(&homeHub, &ledger);
        LibraryListModel libraries;
        HomeModelController home(nullptr, &homeHub, &ledger, &homePrefetch, libraries);
        const auto addHomeAccount = [&](const QString& key, const QString& module = QStringLiteral("fixture.test")) {
            const QString id = homeRegistry.finishSetup({},
                { { QStringLiteral("module"), module }, { QStringLiteral("account"), key },
                    { QStringLiteral("label"), key },
                    { QStringLiteral("configuration"), QVariantMap { { QStringLiteral("label"), key } } } });
            homeRegistry.useAccount(id);
            return id;
        };
        const QString removedAccount = addHomeAccount(QStringLiteral("home-removed"));
        const QString retainedAccount = addHomeAccount(QStringLiteral("home-retained"));
        const QString otherAccount = addHomeAccount(QStringLiteral("home-other"), QStringLiteral("fixture.other"));
        waitUntil([&] { return homeHub.sources().size() == 3; }, "all homepage accounts start");
        libraries.setLibraries(QCoro::waitFor(homeHub.fetchLibraries()));
        require(home.libraries()->rowCount() == 3, "all active accounts contribute a Home library");
        const QString globalScope = homeHub.libraryScopeKey();
        const auto excludedFeeds = [&] {
            return QCoro::waitFor(homeHub.call(otherAccount, QStringLiteral("batchStats")))
                .value(QStringLiteral("homeFeeds"))
                .toMap();
        };
        const QVariantMap beforeFeeds = excludedFeeds();
        const SourceHub::HomeQuery selected { QStringList { QStringLiteral("fixture.other") } };
        for (const auto& row : { QCoro::waitFor(homeHub.fetchHomeResumeItems(selected, 1)),
                 QCoro::waitFor(homeHub.fetchHomeNextUpEpisodes(selected, 1)) }) {
            require(row.items.size() == 1 && homeHub.accountOf(row.items.front().id) != otherAccount,
                "selected-provider feeds fill their limit from selected accounts, before aggregation");
        }
        require(excludedFeeds() == beforeFeeds && homeHub.sources().size() == 3
                && homeHub.libraryScopeKey() == globalScope && homeRegistry.sourceRunning(otherAccount),
            "Home scope does not request excluded feeds or change global browsing/account state");
        require(home.setProviderShown(QStringLiteral("fixture.other"), false), "turning off one of two providers");
        const auto homeLibraryModel = home.libraries();
        require(homeLibraryModel->rowCount() == 2 && libraries.rowCount() == 3,
            "the Home library projection filters independently of the global library model");
        for (int row = 0; row < homeLibraryModel->rowCount(); ++row)
            require(homeHub.accountOf(homeLibraryModel->get(row).value(QStringLiteral("libraryId")).toString())
                    != otherAccount,
                "the Home library projection excludes the deselected provider");
        require(!home.setProviderShown(QStringLiteral("fixture.test"), false)
                && home.hiddenProviderIds() == QStringList { QStringLiteral("fixture.other") },
            "the last provider that can fill Home cannot be turned off");
        const auto homeLibraries = QCoro::waitFor(homeHub.fetchLibraries());
        std::vector<LibraryItem> firstLibraries;
        for (const LibraryItem& library : homeLibraries) {
            if (homeHub.accountOf(library.id) == retainedAccount)
                firstLibraries.push_back(library);
        }
        home.refresh(firstLibraries);
        waitUntil([&] { return !home.loading(); }, "first restored account fills Home");
        require(home.latestLibraryRows().size() == 1, "the first inventory contains one account");
        auto *visibleShelf = qobject_cast<MovieGridModel *>(
            home.latestLibraryRows().first().toMap().value(QStringLiteral("model")).value<QObject *>());
        require(visibleShelf && visibleShelf->rowCount() > 1, "the visible shelf has a selectable second item");
        const QPersistentModelIndex selectedCard(visibleShelf->index(1, 0));
        const QString selectedId = selectedCard.data(MovieGridModel::ItemRole).value<MovieItem>().id;
        home.refresh(homeLibraries);
        waitUntil([&] { return !home.loading(); }, "late library inventory fills Home");
        require(home.latestLibraryRows().size() == 2,
            "an expanded inventory refreshes Home even after an earlier inventory finished");
        require(
            selectedCard.isValid() && selectedCard.data(MovieGridModel::ItemRole).value<MovieItem>().id == selectedId,
            "late libraries preserve the existing shelf's selected item");
        home.refresh(QCoro::waitFor(homeHub.fetchLibraries()));
        waitUntil([&] { return !home.loading(); }, "multi-account homepage loads");
        require(home.latestLibraryRows().size() == 2, "homepage initially includes both accounts' latest rows");
        const auto hasAccount = [&](MovieGridModel *model, const QString& account) {
            return std::any_of(model->movies().begin(), model->movies().end(),
                [&](const MovieItem& item) { return homeHub.accountOf(item.id) == account; });
        };
        require(hasAccount(home.resumeItems(), removedAccount) && hasAccount(home.resumeItems(), retainedAccount)
                && hasAccount(home.nextUpItems(), removedAccount) && hasAccount(home.nextUpItems(), retainedAccount),
            "continue watching and next-up initially contain both accounts");
        require(excludedFeeds() == beforeFeeds && !hasAccount(home.resumeItems(), otherAccount)
                && !hasAccount(home.nextUpItems(), otherAccount),
            "all selected Home rows avoid querying or displaying another provider");
        const SeriesTrackScope removedScope { removedAccount,
            homeHub.scoped(removedAccount, QStringLiteral("series")) };
        const SeriesTrackScope retainedScope { retainedAccount,
            homeHub.scoped(retainedAccount, QStringLiteral("series")) };
        const SeriesTrackPreference off;
        homeDatabase.saveSeriesTrackPreference(removedScope, TrackKind::Subtitle, off);
        homeDatabase.saveSeriesTrackPreference(retainedScope, TrackKind::Subtitle, off);
        homeRegistry.removeAccount(removedAccount);
        waitUntil([&] { return !homeHub.source(removedAccount); }, "account removal completes");
        require(!QCoro::waitFor(homeDatabase.loadSeriesTrackPreferences(removedScope)).subtitle
                && QCoro::waitFor(homeDatabase.loadSeriesTrackPreferences(retainedScope)).subtitle == off,
            "signing out and removing an account clears only its series selections");
        const auto onlyRetained = [&](MovieGridModel *model) {
            return model->rowCount() > 0
                && std::all_of(model->movies().begin(), model->movies().end(),
                    [&](const MovieItem& item) { return homeHub.accountOf(item.id) == retainedAccount; });
        };
        require(onlyRetained(home.resumeItems()) && onlyRetained(home.nextUpItems())
                && home.latestLibraryRows().size() == 1
                && homeHub.accountOf(
                       home.latestLibraryRows().first().toMap().value(QStringLiteral("libraryId")).toString())
                    == retainedAccount
                && homeRegistry.sourceRunning(retainedAccount),
            "removing an account immediately removes only its homepage content before a settled refresh");
        home.refresh(QCoro::waitFor(homeHub.fetchLibraries()));
        waitUntil([&] { return !home.loading(); }, "remaining account homepage refreshes");
        require(onlyRetained(home.resumeItems()) && onlyRetained(home.nextUpItems())
                && home.latestLibraryRows().size() == 1,
            "homepage refresh retains only the remaining account's content");
        bool signInRejected = false;
        try {
            QCoro::waitFor(homeHub.call(retainedAccount, QStringLiteral("expired")));
        } catch (const std::exception&) {
            signInRejected = true;
        }
        require(signInRejected, "real provider sign-in rejection is delivered");
        waitUntil([&] { return !home.loading() && hasAccount(home.resumeItems(), otherAccount); },
            "auth withdrawal falls back even when the expired source remains running");
        require(homeLibraryModel->rowCount() == 1
                && homeHub.accountOf(homeLibraryModel->get(0).value(QStringLiteral("libraryId")).toString())
                    == otherAccount,
            "the Home library projection follows the authorized fallback scope");
        require(!homeHub.containsHomeItem(selected, homeHub.scoped(retainedAccount, QStringLiteral("0")))
                && QCoro::waitFor(homeHub.fetchHomeResumeItems(selected, 1)).items.empty()
                && !hasAccount(home.resumeItems(), retainedAccount) && !home.providerScopeMessage().isEmpty(),
            "auth-withdrawn accounts are excluded before Home query limits and visible cards");
        homeRegistry.setAccountEnabled(retainedAccount, false);
        waitUntil([&] { return !home.loading() && hasAccount(home.resumeItems(), otherAccount); },
            "withdrawing the selected provider falls back to authorized All-provider feeds");
        require(!home.providerFilterActive()
                && home.hiddenProviderIds() == QStringList { QStringLiteral("fixture.other") }
                && !home.providerScopeMessage().isEmpty() && !hasAccount(home.resumeItems(), retainedAccount)
                && home.latestLibraryRows().size() == 1,
            "fallback explains the unavailable selection and never restores withdrawn account content");
        const SeriesTrackScope otherScope { otherAccount, homeHub.scoped(otherAccount, QStringLiteral("series")) };
        homeDatabase.saveSeriesTrackPreference(otherScope, TrackKind::Subtitle, off);
        homeRegistry.setAccountEnabled(otherAccount, false);
        require(QCoro::waitFor(homeDatabase.loadSeriesTrackPreferences(otherScope)).subtitle == off,
            "hiding an account from Home is not a sign-out and retains its series selections");
        require(home.resumeItems()->rowCount() == 0 && home.nextUpItems()->rowCount() == 0
                && home.latestLibraryRows().isEmpty(),
            "removing the final authorized Home source immediately empties the homepage");

        // Replacing an existing local source keeps homeScopeKey stable without flapping through an absent state.
        auto localA = std::make_unique<LocalProvider>(QStringLiteral("spool-downloads"), QStringList { fixtures });
        homeHub.addSource(localA.get());
        const QString scopeBefore = homeHub.homeScopeKey({});
        int browseChanges = 0;
        bool sawAbsent = false;
        const auto browseWatch = QObject::connect(&homeHub, &SourceHub::browseSourcesChanged, [&] {
            ++browseChanges;
            if (!homeHub.source(QStringLiteral("spool-downloads")))
                sawAbsent = true;
        });
        std::unique_ptr<LocalProvider> localB;
        homeHub.replaceSource(QStringLiteral("spool-downloads"), [&]() -> Provider * {
            localA.reset();
            localB = std::make_unique<LocalProvider>(QStringLiteral("spool-downloads"), QStringList { fixtures });
            return localB.get();
        });
        QObject::disconnect(browseWatch);
        require(browseChanges == 1 && !sawAbsent && homeHub.homeScopeKey({}) == scopeBefore,
            "replaceSource updates a source atomically without an intermediate absent scope");
        homeHub.removeSource(QStringLiteral("spool-downloads"));
    }

    // Launch order. The offline library joins the hub before the saved accounts
    // are restored. Home loads once per announcement and reads its warm cache
    // by the sources announced, so one session has to carry all of them.
    {
        DatabaseManager launchDatabase;
        require(launchDatabase.initialize(directory.filePath(QStringLiteral("launch/cache.sqlite"))),
            "isolated launch database opens");
        QString saved;
        {
            ProviderRegistry previousRun(&launchDatabase);
            previousRun.setInstallDirectory(installs);
            previousRun.loadModules();
            QCoro::waitFor(previousRun.restore());
            saved = previousRun.finishSetup({},
                { { QStringLiteral("module"), QStringLiteral("fixture.test") },
                    { QStringLiteral("account"), QStringLiteral("launch") },
                    { QStringLiteral("label"), QStringLiteral("Launch") },
                    { QStringLiteral("configuration"),
                        QVariantMap { { QStringLiteral("label"), QStringLiteral("Launch") } } } });
            previousRun.useAccount(saved);
            waitUntil([&] { return previousRun.sourceRunning(saved); }, "an account is saved for the next launch");
        }
        ProviderRegistry launchRegistry(&launchDatabase);
        launchRegistry.setInstallDirectory(installs);
        launchRegistry.loadModules();
        SourceHub launchHub(&launchRegistry);
        int sessions = 0;
        int reloads = 0;
        qsizetype sourcesAtSession = 0;
        QObject::connect(&launchHub, &Provider::sessionStarted, [&] {
            ++sessions;
            sourcesAtSession = launchHub.sources().size();
        });
        LocalProvider offlineLibrary(QStringLiteral("spool-downloads"), QStringList {}, nullptr, {},
            directory.filePath(QStringLiteral("launch/offline-state")));
        // A local source reports its first scan as a change of its own; only
        // what the hub asks for after that is counted here.
        bool scanned = false;
        QObject::connect(&offlineLibrary, &Provider::contentChanged, [&scanned] { scanned = true; });
        launchHub.replaceSource(QStringLiteral("spool-downloads"), [&]() -> Provider * { return &offlineLibrary; });
        waitUntil([&] { return scanned; }, "the offline library finishes its first scan");
        QObject::connect(
            &launchHub, &Provider::contentChanged, [&](const QString& item) { reloads += item.isEmpty() ? 1 : 0; });
        // The shell spends longer than the hub's settle window loading before
        // it restores accounts. Nothing may be announced in that time.
        require(!SpoolTests::waitForEvent([&] { return sessions > 0; }, 250),
            "a source that joins before the saved accounts are known announces no session alone");
        require(launchHub.inFlightRequests() > 0, "a hub that still owes its announcement is not idle");
        QCoro::waitFor(launchRegistry.restore());
        // The registry has said its saved accounts are started, so the
        // announcement is already due: one turn of the loop, no settle wait.
        QCoreApplication::processEvents();
        require(sessions == 1 && sourcesAtSession == 2 && launchRegistry.sourceRunning(saved),
            "the session is announced as soon as the saved accounts have started, with every source in it");
        waitUntil([&] { return launchHub.inFlightRequests() == 0; }, "the launch burst settles");
        require(sessions == 1 && reloads == 0, "launch announces once and asks for no second Home load");
        launchHub.removeSource(QStringLiteral("spool-downloads"));
    }

    // inFlightRequests tracks live script operations and returns to zero once settled.
    {
        waitUntil([&] { return hub.inFlightRequests() == 0; }, "idle hub settles to zero in-flight requests");
        auto pending = hub.call(
            remote, QStringLiteral("awaitPage"), { { QStringLiteral("id"), QStringLiteral("in-flight-check") } });
        require(hub.inFlightRequests() > 0, "submitted script operation is counted as in-flight");
        waitUntil(
            [&] {
                return QCoro::waitFor(hub.call(remote, QStringLiteral("releasePage"),
                                          { { QStringLiteral("id"), QStringLiteral("in-flight-check") } }))
                    .value(QStringLiteral("released"))
                    .toBool();
            },
            "held script operation releases");
        QCoro::waitFor(std::move(pending));
        waitUntil([&] { return hub.inFlightRequests() == 0; }, "settled script operation clears in-flight count");
    }

    return 0;
}
