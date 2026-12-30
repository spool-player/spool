#include "app/HomeModelController.h"
#include "HomeModelControllerTestAccess.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/LibraryPrefetchController.h"
#include "cache/DatabaseManager.h"
#include "common/MetaJson.h"
#include "provider/ItemStateLedger.h"
#include "provider/ProviderRegistry.h"

#include <QCoreApplication>
#include <QCoroFuture>
#include <QEventLoop>
#include <QJsonArray>
#include <QPromise>
#include <QSet>
#include <QSettings>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <utility>

using namespace Spool;
using SpoolTests::require;

namespace {
MovieItem movie(QString id, QString type = QStringLiteral("Movie"))
{
    MovieItem item;
    item.id = std::move(id);
    item.title = item.id;
    item.itemType = std::move(type);
    item.runtimeTicks = 600 * 10'000'000LL;
    item.resumeTicks = 60 * 10'000'000LL;
    return item;
}

LibraryItem library(QString id, QString name = QStringLiteral("Movies"))
{
    LibraryItem result;
    result.id = std::move(id);
    result.name = std::move(name);
    result.collectionType = QStringLiteral("movies");
    return result;
}

// Native accounts keep the hub's real scoping and merge policy, without script
// workers, network requests or elapsed-time assumptions.
class HomeCatalog final : public Provider, public Catalog {
public:
    explicit HomeCatalog(QString account = {}, QObject *parent = nullptr)
        : Provider(parent)
        , account(std::move(account))
    {
    }
    QString account;
    bool available = true;
    bool failResume = false;
    bool failNext = false;
    bool failLatest = false;
    QSet<QString> failLatestIds;
    QStringList latestRequestedIds;
    bool failBrowse = false;
    int resumeRequests = 0;
    int nextRequests = 0;
    int latestRequests = 0;
    int browseRequests = 0;
    QStringList browseRequestedIds;
    QStringList cancelledScopes;
    std::vector<MovieItem> resume { movie(QStringLiteral("r0")), movie(QStringLiteral("r1")) };
    std::vector<MovieItem> next { movie(QStringLiteral("n0")), movie(QStringLiteral("n1")) };
    QHash<QString, std::vector<MovieItem>> latest;
    std::shared_ptr<QPromise<std::vector<MovieItem>>> pendingResume;
    std::shared_ptr<QPromise<std::vector<MovieItem>>> pendingNext;
    QHash<QString, std::shared_ptr<QPromise<std::vector<MovieItem>>>> pendingLatest;
    std::shared_ptr<QPromise<PagedMovieItems>> pendingBrowse;
    std::shared_ptr<QPromise<void>> pendingLibraries;
    bool failLibraries = false;

    QString id() const override
    {
        return account;
    }
    QString displayName() const override
    {
        return QStringLiteral("Home fixture");
    }
    Capabilities capabilities() const override
    {
        return {};
    }
    PlaybackSource *playback() override
    {
        return nullptr;
    }
    ArtworkSource *artwork() override
    {
        return nullptr;
    }
    Catalog *catalog() override
    {
        return this;
    }
    bool ready() const override
    {
        return available;
    }
    bool signedIn() const override
    {
        return available;
    }
    QString libraryScopeKey() const override
    {
        return QStringLiteral("home-fixture");
    }
    QCoro::Task<std::vector<MovieItem>> fetchResumeItems(int) override
    {
        ++resumeRequests;
        if (failResume)
            throw std::runtime_error("fixture resume failure");
        // It holds one request; the next is a new one.
        if (const auto pending = std::exchange(pendingResume, nullptr)) {
            auto future = pending->future();
            auto rows = co_await qCoro(future).takeResult();
            emit contentChanged({});
            co_return rows;
        }
        // QCoro forwards mutable lvalues through a moving promise overload.
        // Return a copy so repeated refreshes see the same provider snapshot.
        co_return std::vector<MovieItem>(resume);
    }
    QCoro::Task<std::vector<MovieItem>> fetchNextUpEpisodes(int) override
    {
        ++nextRequests;
        if (failNext)
            throw std::runtime_error("fixture next failure");
        if (const auto pending = std::exchange(pendingNext, nullptr)) {
            auto future = pending->future();
            auto rows = co_await qCoro(future).takeResult();
            emit contentChanged({});
            co_return rows;
        }
        co_return std::vector<MovieItem>(next);
    }
    QCoro::Task<std::vector<MovieItem>> fetchLatestItems(QString parent, int) override
    {
        ++latestRequests;
        latestRequestedIds.append(parent);
        if (failLatest || failLatestIds.contains(parent))
            throw std::runtime_error("fixture latest failure");
        if (auto pending = pendingLatest.value(parent)) {
            auto future = pending->future();
            auto rows = co_await qCoro(future).takeResult();
            emit contentChanged({});
            co_return rows;
        }
        co_return latest.value(parent);
    }
    QCoro::Task<PagedMovieItems> fetchBrowsePage(
        BrowseDescriptor descriptor, int, int, QVariantMap, std::optional<QString>, QString) override
    {
        ++browseRequests;
        browseRequestedIds.append(descriptor.id);
        if (failBrowse)
            throw std::runtime_error("fixture browse failure");
        if (auto pending = pendingBrowse) {
            auto future = pending->future();
            co_return co_await qCoro(future).takeResult();
        }
        co_return PagedMovieItems {};
    }
    void cancelRequests(const QString& scope) override
    {
        cancelledScopes.append(scope);
    }
    QCoro::Task<MovieItem> fetchItemDetails(QString id, QString) override
    {
        co_return movie(id);
    }
    QCoro::Task<std::vector<MovieItem>> fetchSeasons(QString, QString) override
    {
        co_return std::vector<MovieItem> {};
    }
    QCoro::Task<std::vector<MovieItem>> fetchEpisodes(QString, QString, QString) override
    {
        co_return std::vector<MovieItem> {};
    }
    QCoro::Task<std::vector<MovieItem>> fetchSimilarItems(QString, int, QString) override
    {
        co_return std::vector<MovieItem> {};
    }
    QCoro::Task<std::vector<MovieItem>> fetchRelatedMedia(QString, QString, QString) override
    {
        co_return std::vector<MovieItem> {};
    }
    QCoro::Task<PersonCredits> fetchItemsByPerson(QString, int, QString) override
    {
        co_return PersonCredits {};
    }
    QCoro::Task<std::vector<LibraryItem>> fetchLibraries() override
    {
        if (const auto pending = std::exchange(pendingLibraries, nullptr))
            co_await qCoro(pending->future()).waitForFinished();
        if (failLibraries)
            throw std::runtime_error("offline");
        co_return std::vector<LibraryItem> { library(QStringLiteral("lib")) };
    }
    QCoro::Task<QVariantMap> fetchLibraryFilterOptions(QString, QString) override
    {
        co_return QVariantMap {};
    }
    QCoro::Task<std::vector<BrowseIndexEntry>> fetchBrowseIndex(BrowseDescriptor, QVariantMap, QString) override
    {
        co_return std::vector<BrowseIndexEntry> {};
    }
    QCoro::Task<std::vector<MovieItem>> fetchItemsByIds(QStringList) override
    {
        co_return std::vector<MovieItem> {};
    }
};

MovieGridModel *rowModel(const QVariant& row)
{
    auto *model = qobject_cast<MovieGridModel *>(row.toMap().value(QStringLiteral("model")).value<QObject *>());
    require(model != nullptr, "latest row exposes a model");
    return model;
}

QJsonObject payload(const LibraryItem& shelf, const MovieItem& item)
{
    return { { "resumeItems", QJsonArray { metaToJson(item) } }, { "nextUpItems", QJsonArray { metaToJson(item) } },
        { "latestRows",
            QJsonArray { QJsonObject {
                { "order", 0 }, { "library", metaToJson(shelf) }, { "items", QJsonArray { metaToJson(item) } } } } } };
}

auto gate()
{
    auto promise = std::make_shared<QPromise<std::vector<MovieItem>>>();
    promise->start();
    return promise;
}

void release(
    HomeCatalog& catalog, const std::shared_ptr<QPromise<std::vector<MovieItem>>>& pending, std::vector<MovieItem> rows)
{
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    bool completed = false;
    // Queued delivery runs after the awaiting controller has consumed (or
    // discarded) the response, including cancellation paths with no model signal.
    QObject::connect(
        &catalog, &Provider::contentChanged, &loop,
        [&] {
            completed = true;
            loop.quit();
        },
        Qt::QueuedConnection);
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    deadline.start(5000);
    pending->addResult(std::move(rows));
    pending->finish();
    loop.exec();
    require(completed, "controlled provider request completes before deadline");
}

void testMergeAndScope(const QString& path)
{
    DatabaseManager database;
    require(database.initialize(path), "home account database opens");
    ProviderRegistry registry(&database);
    for (const QString& module : { QStringLiteral("home.alpha"), QStringLiteral("home.beta") }) {
        ProviderManifest manifest;
        manifest.id = module;
        manifest.name = module;
        manifest.version = QStringLiteral("1.0.0");
        registry.addNativeModule(manifest, [](const QString& id, const QVariantMap&, QObject *parent) {
            auto *source = new HomeCatalog(id, parent);
            source->latest.insert(QStringLiteral("lib"), { movie(QStringLiteral("latest")) });
            return source;
        });
    }
    SourceHub hub(&registry);
    ItemStateLedger& ledger = *hub.itemStates();
    hub.setPlaybackActive(true); // Prevent unrelated background speed probes.
    // Home never asks an account whose source is missing, so it must not
    // decide whether an empty Home can be saved.
    database.saveSetting("providers/accounts/2",
        R"({"format":2,"accounts":[{"id":"01234567-89ab-4cde-8fab-0123456789ab","module":"home.gone","enabled":true}]})");
    QCoro::waitFor(registry.restore());
    require(registry.expectedAccountIds().size() == 1 && registry.accounts().isEmpty(), "one account has no source");
    const auto add = [&](const QString& module, const QString& key) {
        const QString id = registry.finishSetup({}, { { "module", module }, { "account", key }, { "label", key } });
        registry.useAccount(id);
        require(hub.source(id) != nullptr, "native home account starts synchronously");
        return id;
    };
    const QString alpha = add(QStringLiteral("home.alpha"), QStringLiteral("a"));
    const QString beta = add(QStringLiteral("home.beta"), QStringLiteral("b"));
    const QString alpha2 = add(QStringLiteral("home.alpha"), QStringLiteral("a2"));
    const auto libraries = QCoro::waitFor(hub.fetchLibraries());
    LibraryPrefetchController prefetch(&hub, &ledger);
    LibraryListModel libraryModel;
    libraryModel.setLibraries(libraries);
    HomeModelController home(nullptr, &hub, &ledger, &prefetch, libraryModel);
    home.refresh(libraries);
    require(!home.loading() && home.resumeItems()->count() == 6 && home.nextUpItems()->count() == 6,
        "all providers fill both playback shelves");
    const auto sources = hub.sources();
    for (int row = 0; row < 6; ++row) {
        require(
            home.resumeItems()->get(row).id == hub.scoped(sources[row % 3]->id(), QStringLiteral("r%1").arg(row / 3))
                && home.nextUpItems()->get(row).id
                    == hub.scoped(sources[row % 3]->id(), QStringLiteral("n%1").arg(row / 3)),
            "playback shelves round-robin accounts while preserving each account's order");
    }
    require(home.latestLibraryRows().size() == qsizetype(libraries.size()), "latest shelves include each account");
    for (qsizetype row = 0; row < qsizetype(libraries.size()); ++row)
        require(home.latestLibraryRows()[row].toMap()["libraryId"] == libraries[row].id,
            "latest shelves preserve library inventory order");
    auto *betaSource = static_cast<HomeCatalog *>(hub.source(beta));
    const int betaFeeds = betaSource->resumeRequests + betaSource->nextRequests + betaSource->latestRequests;
    require(home.setProviderShown(QStringLiteral("home.beta"), false), "one provider can be hidden");
    require(home.providerFilterActive() && home.resumeItems()->count() == 4 && home.nextUpItems()->count() == 4
            && home.latestLibraryRows().size() == 2 && !home.includesItem(hub.scoped(beta, "r0"))
            && home.includesItem(hub.scoped(alpha, "r0")) && home.includesItem(hub.scoped(alpha2, "r0")),
        "single-provider scope retains every account of that provider");
    require(betaFeeds == betaSource->resumeRequests + betaSource->nextRequests + betaSource->latestRequests,
        "hidden provider feeds are never requested");
    require(!home.setProviderShown(QStringLiteral("home.alpha"), false), "last visible provider cannot be hidden");
    const auto cached = payload(library(hub.scoped(beta, "lib")), movie(hub.scoped(beta, "r0")));
    require(!home.applyCachedPayload(cached) && home.resumeItems()->count() == 0 && home.latestLibraryRows().isEmpty(),
        "cache hydration cannot reintroduce a hidden provider");
    home.showAllProviders();
    require(!home.providerFilterActive() && home.hiddenProviderIds().isEmpty() && home.resumeItems()->count() == 6
            && home.latestLibraryRows().size() == 3,
        "All providers restores the complete merged home");

    // Start each refresh cold, before a disk read could supply fallback cards.
    HomeModelController writer(&database, &hub, &ledger, &prefetch, libraryModel);
    const auto savedCount = [&] {
        HomeModelController reader(&database, &hub, &ledger, &prefetch, libraryModel);
        // An absent payload would leave this sentinel in place.
        reader.applyCachedPayload(payload(libraries.front(), movie(hub.scoped(alpha, "sentinel"))));
        QCoro::waitFor(HomeModelControllerTestAccess::loadCachedPayload(reader));
        return reader.resumeItems()->count();
    };
    const auto settled = [](const HomeModelController& read) {
        SpoolTests::waitUntil([&read] { return !read.loading(); }, "Home is read");
    };
    writer.refresh(libraries);
    settled(writer);
    require(savedCount() == 6, "a merged Home is saved");
    for (auto *source : sources) {
        auto *catalog = static_cast<HomeCatalog *>(source);
        catalog->resume.clear();
        catalog->next.clear();
        catalog->latest.clear();
    }
    betaSource->failResume = true;
    HomeModelController cold(nullptr, &hub, &ledger, &prefetch, libraryModel);
    cold.refresh(libraries);
    require(cold.failedRows().value("resumeItems").toStringList() == QStringList { beta },
        "the hub returns an empty feed and the identity of its failed account");
    // Without a word from the account its rows stay, and only those.
    writer.reset();
    writer.refresh(libraries);
    settled(writer);
    require(savedCount() == 2, "one failed account's rows stay in the saved Home");
    writer.refreshPlaybackRows();
    require(savedCount() == 2, "a failed playback feed also preserves them");
    betaSource->failResume = false;
    betaSource->available = false;
    writer.invalidate();
    writer.refresh(libraries);
    require(savedCount() == 2, "an account still starting cannot erase its rows");
    betaSource->available = true;
    writer.invalidate();
    writer.publishLibraries(libraries, { beta });
    require(savedCount() == 2, "nor can an empty answer while its library listing is missing");
    writer.publishLibraries(libraries, { QStringLiteral("signed-out") });
    require(savedCount() == 0 && writer.latestLibraryRows().isEmpty(),
        "an empty Home is saved once every account it asks answers, whatever the others do");

    betaSource->failResume = true;
    betaSource->latest.insert(QStringLiteral("lib"), { movie(QStringLiteral("latest")) });
    writer.invalidate();
    writer.refresh(libraries);
    const int requests = betaSource->resumeRequests;
    writer.refresh(libraries);
    require(betaSource->resumeRequests == requests, "one failing account does not reload a Home that has cards");

    const auto merged = hub.homeScopeKey({});
    const auto single = beta;
    const auto kept = alpha;
    for (const auto& key : { single, merged, kept })
        database.saveHomePayload(key, 1, { { "title", "Cached title" } });
    registry.setAccountEnabled(beta, false);
    require(!QCoro::waitFor(database.loadHomePayloadAsync(merged, 1)).isEmpty(), "disabled accounts keep Home");
    registry.removeAccount(beta);
    SpoolTests::waitUntil([&] { return QCoro::waitFor(database.loadHomePayloadAsync(single, 1)).isEmpty(); },
        "removal clears the saved Home even for a disabled account");
    require(QCoro::waitFor(database.loadHomePayloadAsync(merged, 1)).isEmpty()
            && !QCoro::waitFor(database.loadHomePayloadAsync(kept, 1)).isEmpty(),
        "mixed scopes lose the removed viewer's titles and unrelated scopes survive");
}

// Two viewers whose IDs start alike, each with a source of their own. One is
// removed while something else holds the cache, so their Home stays on disk.
void testLockedRemoval(const QString& path)
{
    DatabaseManager database;
    require(database.initialize(path), "locked removal database opens");
    const QString gone = QStringLiteral("4567cdef-0000-4000-8000-000000000001");
    const QString stays = QStringLiteral("4567cdef-0000-4000-8000-000000000002");
    database.saveSetting("providers/accounts/2",
        QStringLiteral(R"({"format":2,"accounts":[{"id":"%1","module":"home.first","key":"a","enabled":true},)"
                       R"({"id":"%2","module":"home.second","key":"b","enabled":true}]})")
            .arg(gone, stays));
    struct Session {
        // Built in, so no saved account names it, but it is part of Home.
        HomeCatalog downloads { QStringLiteral("spool-downloads") };
        ProviderRegistry registry;
        SourceHub hub;
        ItemStateLedger& ledger;
        LibraryPrefetchController prefetch;
        LibraryListModel libraries;
        HomeModelController home;

        Session(DatabaseManager& database, const QString& module)
            : registry(&database)
            , hub(&registry)
            , ledger(*hub.itemStates())
            , prefetch(&hub, &ledger)
            , home(&database, &hub, &ledger, &prefetch, libraries)
        {
            ProviderManifest manifest;
            manifest.id = manifest.name = module;
            manifest.version = QStringLiteral("1.0.0");
            registry.addNativeModule(manifest,
                [](const QString& id, const QVariantMap&, QObject *parent) { return new HomeCatalog(id, parent); });
            hub.setPlaybackActive(true); // Prevent unrelated background speed probes.
            downloads.resume.clear();
            downloads.next.clear();
            hub.addSource(&downloads);
            QCoro::waitFor(registry.restore());
        }

        void read()
        {
            home.publishLibraries(QCoro::waitFor(hub.fetchLibraries()), {});
            SpoolTests::waitUntil([this] { return !home.loading(); }, "Home is read");
        }
    };
    {
        Session session(database, QStringLiteral("home.first"));
        session.read();
        require(session.home.resumeItems()->count() == 2, "the first viewer's Home is shown and saved");
        database.flush();
    }
    auto other = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("cache-holder"));
    other.setDatabaseName(path);
    require(other.open(), "the cache opens a second time");
    const auto saved = [&other] {
        QStringList keys;
        QSqlQuery query(other);
        require(query.exec("SELECT key FROM home_payload"), "saved Homes are listed");
        while (query.next())
            keys.append(query.value(0).toString());
        return keys;
    };
    require(saved().size() == 1, "one Home is on disk");
    {
        Session session(database, QStringLiteral("home.second"));
        require(session.registry.keptAccountIds().size() == 2 && session.hub.source(stays) && !session.hub.source(gone),
            "the first viewer now waits for their source");
        require(QSqlQuery(other).exec("BEGIN IMMEDIATE"), "something else holds the cache");
        session.registry.removeAccount(gone);
        SpoolTests::waitUntil(
            [&] { return !session.registry.keptAccountIds().contains(gone); }, "the removal does not wait for a cache");
        database.flush();
        require(QSqlQuery(other).exec("COMMIT"), "the cache is free again");
        require(saved().size() == 1, "the removed viewer's Home could not be deleted");
        HomeModelController reader(&database, &session.hub, &session.ledger, &session.prefetch, session.libraries);
        QCoro::waitFor(HomeModelControllerTestAccess::loadCachedPayload(reader));
        require(reader.resumeItems()->count() == 0 && reader.nextUpItems()->count() == 0,
            "a viewer whose ID starts alike is not shown the removed viewer's titles");
        session.read();
        // Earlier builds saved Home under the short IDs, which cannot say whose it is.
        database.saveHomePayload(QStringLiteral("4567cdef+spooldow"), HomeModelController::kHomePayloadSchemaVersion,
            payload(library(SourceHub::scoped(stays, "lib")), movie(SourceHub::scoped(stays, "unknown"))));
        database.flush();
        require(saved().size() == 3, "all three wait for the next start");
    }
    {
        Session session(database, QStringLiteral("home.second"));
        database.flush();
        require(saved() == QStringList { session.hub.homeScopeKey({}) },
            "the next start deletes what the removal could not, and only that");
        HomeModelController reader(&database, &session.hub, &session.ledger, &session.prefetch, session.libraries);
        QCoro::waitFor(HomeModelControllerTestAccess::loadCachedPayload(reader));
        require(reader.resumeItems()->count() == 2, "the viewer who stays keeps their own Home");
    }
    other = {};
    QSqlDatabase::removeDatabase(QStringLiteral("cache-holder"));
}

// Two accounts with a library each, either of which can be late or fail.
struct TwoAccounts {
    explicit TwoAccounts(const QString& path)
        : registry((require(database.initialize(path), "two accounts' database opens"), &database))
        , hub((addModule(), &registry))
        , prefetch(&hub, hub.itemStates())
    {
        hub.setPlaybackActive(true); // Prevent unrelated background speed probes.
        QCoro::waitFor(registry.restore());
        late = add(QStringLiteral("a"));
        healthy = add(QStringLiteral("b"));
        for (Provider *source : hub.sources())
            everything.append(hub.scoped(source->id(), "lib"));
    }

    void addModule()
    {
        manifest.id = manifest.name = QStringLiteral("home.late");
        manifest.version = QStringLiteral("1.0.0");
        registry.addNativeModule(manifest, [](const QString& id, const QVariantMap&, QObject *parent) {
            auto *source = new HomeCatalog(id, parent);
            source->latest.insert(QStringLiteral("lib"), { movie(QStringLiteral("latest")) });
            return source;
        });
    }

    HomeCatalog *add(const QString& key)
    {
        const QString id
            = registry.finishSetup({}, { { "module", manifest.id }, { "account", key }, { "label", key } });
        registry.useAccount(id);
        return static_cast<HomeCatalog *>(hub.source(id));
    }

    std::unique_ptr<HomeModelController> home()
    {
        return std::make_unique<HomeModelController>(&database, &hub, hub.itemStates(), &prefetch, libraries);
    }

    // As AppController reads the libraries and hands them on.
    void read(HomeModelController& home)
    {
        home.setLibrariesLoading(true);
        const auto show = [&home](const SourceHub::LibraryListing& listing, bool complete) {
            home.publishLibraries(listing.libraries, listing.unansweredAccounts(), complete);
        };
        hub.fetchLibraryListing({}, {}, [show](const auto& listing) { show(listing, false); })
            .then([show](const SourceHub::LibraryListing& listing) { show(listing, true); });
    }

    std::shared_ptr<QPromise<void>> holdLibraries(HomeCatalog *source)
    {
        source->pendingLibraries = std::make_shared<QPromise<void>>();
        source->pendingLibraries->start();
        return source->pendingLibraries;
    }

    std::unique_ptr<HomeModelController> saved()
    {
        auto reader = home();
        QCoro::waitFor(HomeModelControllerTestAccess::loadCachedPayload(*reader));
        return reader;
    }

    static QStringList rows(const HomeModelController& home)
    {
        QStringList ids;
        for (const QVariant& row : home.latestLibraryRows())
            ids.append(row.toMap().value("libraryId").toString());
        return ids;
    }

    static bool shows(MovieGridModel *row, const QString& id)
    {
        return std::any_of(
            row->movies().cbegin(), row->movies().cend(), [&](const MovieItem& item) { return item.id == id; });
    }

    DatabaseManager database;
    ProviderManifest manifest;
    ProviderRegistry registry;
    SourceHub hub;
    LibraryPrefetchController prefetch;
    LibraryListModel libraries;
    HomeCatalog *late = nullptr;
    HomeCatalog *healthy = nullptr;
    QStringList everything;
};

// The first reading of a session, when nothing but the saved Home knows a late
// account's rows, and the very first one, when nothing does.
void testLateAccountAtTheStart(const QString& path)
{
    TwoAccounts f(path);
    const auto rows = &TwoAccounts::rows;
    const auto savedRows = [&f] { return f.saved()->latestLibraryRows().size(); };
    const auto firstHome = f.home();
    auto& first = *firstHome;
    auto held = f.holdLibraries(f.late);
    f.read(first);
    SpoolTests::waitUntil(
        [&] {
            return rows(first) == QStringList { f.hub.scoped(f.healthy->id(), "lib") }
            && !first.nextUpItems()->movies().empty();
        },
        "a first start shows the account that answers, with its other rows");
    require(first.loading(), "and waits for the late one");
    require(savedRows() == 0, "but does not save a Home without it");
    held->finish();
    SpoolTests::waitUntil([&] { return !first.loading(); }, "the late account answers");
    require(rows(first) == f.everything && savedRows() == 2, "it takes its place, and Home is saved whole");

    const auto nextHome = f.home();
    auto& next = *nextHome;
    QCoro::waitFor(HomeModelControllerTestAccess::loadCachedPayload(next));
    require(rows(next) == f.everything, "a later start opens with the saved Home");
    held = f.holdLibraries(f.late);
    f.healthy->latest.insert(QStringLiteral("lib"), { movie(QStringLiteral("newer")) });
    f.read(next);
    SpoolTests::waitUntil(
        [&] {
            return rowModel(next.latestLibraryRows()[f.everything.indexOf(f.hub.scoped(f.healthy->id(), "lib"))])
                       ->get(0)
                       .id
                == f.hub.scoped(f.healthy->id(), "newer");
        },
        "the healthy account's news shows");
    require(next.loading() && rows(next) == f.everything, "beside the late account's saved row, where it was");
    require(savedRows() == 2, "which stays in the saved Home");
    held->finish();
    SpoolTests::waitUntil([&] { return !next.loading(); }, "the late account answers again");
    require(rows(next) == f.everything && savedRows() == 2, "and nothing has moved");
}

// Only what holds every row of the saved Home may take its place.
void testIncompleteHomeKeepsTheSaved(const QString& path)
{
    TwoAccounts f(path);
    const auto wholeSaved = [&f](const char *message) {
        const auto saved = f.saved();
        require(f.rows(*saved) == f.everything && saved->resumeItems()->count() == 4, message);
    };
    const auto read = [&f](HomeModelController& home) {
        f.read(home);
        SpoolTests::waitUntil([&] { return !home.loading(); }, "Home is read");
    };
    const auto complete = f.home();
    read(*complete);
    wholeSaved("a complete Home is saved");

    const auto healthyRow = f.everything.indexOf(f.hub.scoped(f.healthy->id(), "lib"));
    const auto news = [&](const HomeModelController& home, const QString& id) {
        return rowModel(home.latestLibraryRows()[healthyRow])->get(0).id == f.hub.scoped(f.healthy->id(), id);
    };
    const auto publish = [&f](const QString& id) { f.healthy->latest.insert(QStringLiteral("lib"), { movie(id) }); };

    // A Home that never read the saved one itself takes over its rows.
    f.late->failLibraries = f.late->failResume = f.late->failNext = true;
    publish(QStringLiteral("first"));
    const auto restarted = f.home();
    read(*restarted);
    require(f.rows(*restarted) == f.everything && restarted->resumeItems()->count() == 4,
        "the account that does not answer keeps its rows");
    wholeSaved("in the saved Home as well");
    require(news(*f.saved(), QStringLiteral("first")), "beside the news of the one that does");

    // Another listing begins while the first reading waits for a feed.
    const auto feed = gate();
    f.healthy->pendingResume = feed;
    restarted->invalidate();
    f.read(*restarted);
    SpoolTests::waitUntil([&] { return !f.healthy->pendingResume; }, "Continue Watching is asked for");
    const auto held = f.holdLibraries(f.late);
    f.read(*restarted);
    release(*f.healthy, feed, { movie("r0"), movie("r1") });
    require(restarted->loading() && f.rows(*restarted) == f.everything, "its rows stay while it is asked again");
    held->finish();
    SpoolTests::waitUntil([&] { return !restarted->loading(); }, "it fails again");
    require(f.rows(*restarted) == f.everything, "and after that");
    wholeSaved("nor does the saved Home lose them");

    // Offline, Home shows only what is on the device.
    f.registry.networkChanged(false);
    require(restarted->resumeItems()->count() == 0, "without a network nothing of theirs shows");
    f.registry.networkChanged(true);
    read(*restarted);
    require(f.rows(*restarted) == f.everything && restarted->resumeItems()->count() == 4,
        "with one again it is back, though its account does not answer");

    // Its libraries are listed, only their rows cannot be read.
    f.late->failLibraries = f.late->failResume = f.late->failNext = false;
    f.late->failLatest = true;
    publish(QStringLiteral("second"));
    const auto withoutLatest = f.home();
    read(*withoutLatest);
    wholeSaved("a row that cannot be read stays saved");
    require(news(*f.saved(), QStringLiteral("second")), "with the news of the others");
    const int asked = f.late->latestRequests;
    read(*withoutLatest);
    require(f.late->latestRequests > asked, "and is asked for again on the next visit");

    f.late->failLatest = false;
    f.late->latest.clear();
    f.late->resume.clear();
    f.late->next.clear();
    read(*withoutLatest);
    require(f.saved()->resumeItems()->count() == 2 && f.rows(*f.saved()).size() == 1, "until its account answers");
}

// Continue Watching and Next Up do not wait for each other.
void testLateFeedHoldsNoOther(const QString& path)
{
    TwoAccounts f(path);
    const auto home = f.home();
    f.read(*home);
    SpoolTests::waitUntil([&] { return !home->loading(); }, "Home is read");
    for (const bool whole : { true, false }) {
        const QString id = whole ? QStringLiteral("whole") : QStringLiteral("rows");
        const auto pending = std::make_shared<QPromise<std::vector<MovieItem>>>();
        pending->start();
        f.late->pendingResume = pending;
        f.late->next = f.healthy->next = { movie(id) };
        if (whole) {
            home->invalidate();
            f.read(*home);
        } else {
            home->refreshPlaybackRows();
        }
        SpoolTests::waitUntil([&] { return f.shows(home->nextUpItems(), f.hub.scoped(f.late->id(), id)); },
            "Next Up shows while Continue Watching is late");
        require(!pending->future().isFinished(), "which is still on its way");
        pending->addResult({ movie(id) });
        pending->finish();
        SpoolTests::waitUntil(
            [&] { return f.shows(home->resumeItems(), f.hub.scoped(f.late->id(), id)); }, "and shows when it is there");
        SpoolTests::waitUntil([&] { return !home->loading(); }, "Home settles");
    }
}

// What comes next is known here before the server lists it. Only an answer from
// that server about Next Up can end it.
void testSuccessorWaitsForItsServer(const QString& path)
{
    TwoAccounts f(path);
    const auto home = f.home();
    const auto read = [&] {
        home->refreshPlaybackRows();
        SpoolTests::waitUntil([&] { return !f.late->pendingNext; }, "Next Up is asked for");
    };
    f.read(*home);
    SpoolTests::waitUntil([&] { return !home->loading(); }, "Home is read");
    auto watched = movie(f.hub.scoped(f.late->id(), "watched"), QStringLiteral("Episode"));
    watched.seriesId = f.hub.scoped(f.late->id(), "series");
    auto successor = watched;
    successor.id = f.hub.scoped(f.late->id(), "successor");
    successor.resumeTicks = 0;
    home->advanceNextUp(watched, successor);
    const auto listed = [&] { return f.shows(home->nextUpItems(), successor.id); };

    auto next = gate();
    f.late->pendingNext = next;
    f.healthy->resume = { movie("other") };
    read();
    SpoolTests::waitUntil([&] { return f.shows(home->resumeItems(), f.hub.scoped(f.healthy->id(), "other")); },
        "Continue Watching shows while Next Up is late");
    require(listed(), "the next episode is there");
    release(*f.late, next, { movie("n0") });
    require(listed(), "and stays when the server does not list it yet");

    f.late->failNext = true;
    next = gate();
    f.healthy->pendingNext = next;
    home->refreshPlaybackRows();
    SpoolTests::waitUntil([&] { return !f.healthy->pendingNext; }, "the other server is asked too");
    release(*f.healthy, next, { movie("n0") });
    f.late->failNext = false;
    next = gate();
    f.late->pendingNext = next;
    read();
    release(*f.late, next, { movie("n0") });
    require(listed(), "another server's answer does not end it either");

    auto later = movie("later", QStringLiteral("Episode"));
    later.seriesId = QStringLiteral("series");
    next = gate();
    f.late->pendingNext = next;
    read();
    release(*f.late, next, { later });
    require(
        !listed() && f.shows(home->nextUpItems(), f.hub.scoped(f.late->id(), "later")), "its server's own answer does");
}

// A listing that a later one has overtaken says nothing about who can be reached.
void testOvertakenListing(const QString& path)
{
    TwoAccounts f(path);
    const auto held = f.holdLibraries(f.late);
    f.healthy->failLibraries = true;
    bool ended = false;
    f.hub.fetchLibraryListing().then([&ended](const SourceHub::LibraryListing&) { ended = true; });
    f.healthy->failLibraries = false;
    const auto listing = QCoro::waitFor(f.hub.fetchLibraryListing());
    require(listing.complete() && !ended, "a later listing hears from everyone");
    int changes = 0;
    QObject::connect(&f.hub, &SourceHub::sourceRanksChanged, &f.hub, [&changes] { ++changes; });
    held->finish();
    SpoolTests::waitUntil([&] { return ended; }, "the first listing ends");
    QCoreApplication::processEvents();
    require(changes == 0, "and does not count its old failure against a server that answers");
}

void testAllDownloads(const QString& path)
{
    DatabaseManager database;
    require(database.initialize(path), "download fixture database");
    ProviderRegistry registry(&database);
    registry.networkChanged(false);
    HomeCatalog downloads("spool-downloads");
    for (int i = 0; i < 33; ++i)
        downloads.latest["lib"].push_back(movie(QString::number(i)));
    SourceHub hub(&registry);
    hub.addSource(&downloads);
    QCoro::waitFor(registry.restore());
    LibraryPrefetchController prefetch(&hub, hub.itemStates());
    LibraryListModel libraries;
    HomeModelController home(nullptr, &hub, hub.itemStates(), &prefetch, libraries);
    home.refresh({ library(SourceHub::scoped(downloads.id(), "lib")) });
    SpoolTests::waitUntil([&] { return !home.loading() && !home.latestLibraryRows().isEmpty(); }, "downloads load");
    require(
        rowModel(home.latestLibraryRows().front())->count() == 33, "older downloads remain reachable beyond twenty");
}

void testCacheAndFailures()
{
    HomeCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    const auto shelf = library(QStringLiteral("lib"));
    auto warm = movie(QStringLiteral("warm"));
    warm.versionCount = 2;
    require(!home.applyCachedPayload({}), "empty cache is ignored");
    require(home.applyCachedPayload(payload(shelf, warm)), "cached playback and latest shelves hydrate");
    require(home.resumeItems()->get(0).versionCount == 2, "a cached Home row still advertises multiple files");
    auto *retained = rowModel(home.latestLibraryRows().front());
    catalog.failResume = catalog.failLatest = true;
    catalog.next = { movie(QStringLiteral("fresh-next")) };
    home.refresh({ shelf });
    require(!home.loading() && home.resumeItems()->get(0).id == warm.id
            && home.nextUpItems()->get(0).id == QStringLiteral("fresh-next")
            && rowModel(home.latestLibraryRows().front()) == retained && retained->get(0).id == warm.id,
        "failed shelves retain warm content while successful shelves publish");
    catalog.failResume = catalog.failLatest = false;
    catalog.resume.clear();
    catalog.next.clear();
    home.refresh({ shelf });
    require(!home.loading() && home.resumeItems()->count() == 0 && home.nextUpItems()->count() == 0
            && home.latestLibraryRows().isEmpty() && catalog.resumeRequests == 2,
        "partial failure stays retryable and successful empty results clear warm shelves");
    home.refresh({ shelf });
    require(catalog.resumeRequests == 2, "completed home inventory is not redundantly fetched");
    home.setLibrariesLoading(true);
    require(home.loading(), "library inventory contributes to loading state");
    home.reset();
    require(!home.loading() && home.latestLibraryRows().isEmpty(), "reset clears loading and hydrated content");
    catalog.available = false;
    home.refresh({ shelf });
    require(!home.loading() && catalog.resumeRequests == 2, "signed-out catalog is never queried");

    // Cache rows arrive out of order, with local playback state newer than disk.
    ledger.publish(warm.id, { .played = true }, true);
    auto cached = payload(shelf, warm);
    auto rows = cached["latestRows"].toArray();
    auto later = rows[0].toObject();
    later["order"] = 2;
    later["library"] = metaToJson(library("later"));
    auto earlier = rows[0].toObject();
    earlier["order"] = 1;
    earlier["library"] = metaToJson(library("earlier"));
    cached["latestRows"] = QJsonArray { later, earlier };
    require(home.applyCachedPayload(cached) && home.resumeItems()->count() == 0 && home.nextUpItems()->count() == 0,
        "cache playback snapshots cannot resurrect a locally watched item");
    require(home.latestLibraryRows()[0].toMap()["libraryId"] == "earlier"
            && rowModel(home.latestLibraryRows()[0])->get(0).played,
        "cache row ordering and local watched state survive latest hydration");
    ledger.publish(warm.id, { .played = false }, true);
    ledger.publish(warm.id, { .resumeTicks = 120 * 10'000'000LL }, true);
    home.applyCachedPayload(payload(shelf, warm));
    require(home.resumeItems()->get(0).resumeTicks == 120 * 10'000'000LL
            && rowModel(home.latestLibraryRows()[0])->get(0).resumeTicks == 120 * 10'000'000LL,
        "cached shelves use locally recorded resume ticks");
    ledger.publish(warm.id, { .favorite = true }, true);
    require(
        home.resumeItems()->count() == 1 && home.resumeItems()->get(0).favorite, "a favourite leaves the rows alone");
}

void testSupersededRequests()
{
    HomeCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    const auto oldShelf = library("old");
    const auto newShelf = library("new");
    const auto old = gate();
    catalog.pendingResume = old;
    home.refresh({ oldShelf });
    require(home.loading(), "held refresh is observable as loading");
    catalog.pendingResume.reset();
    catalog.resume = { movie("new-resume") };
    catalog.latest.insert(newShelf.id, { movie("new-latest") });
    home.refresh({ newShelf });
    require(
        !home.loading() && home.resumeItems()->get(0).id == "new-resume", "new inventory supersedes pending refresh");
    release(catalog, old, { movie("old-resume") });
    require(home.resumeItems()->get(0).id == "new-resume" && home.latestLibraryRows()[0].toMap()["libraryId"] == "new",
        "old refresh cannot overwrite the new inventory");

    home.invalidate();
    const auto latest = gate();
    catalog.pendingLatest.insert(newShelf.id, latest);
    home.refresh({ newShelf });
    home.reset();
    release(catalog, latest, { movie("retired-latest") });
    require(!home.loading() && home.resumeItems()->count() == 0 && home.latestLibraryRows().isEmpty(),
        "reset retires an outstanding latest response");
}

void testDiskCache(const QString& path)
{
    DatabaseManager database;
    require(database.initialize(path), "home payload database opens");
    HomeCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    LibraryListModel libraries;
    const auto shelf = library("disk-library");
    catalog.latest.insert(shelf.id, { movie("disk-latest") });
    {
        HomeModelController writer(&database, &catalog, &ledger, &prefetch, libraries);
        writer.refresh({ shelf });
        SpoolTests::waitUntil([&] { return !writer.loading(); }, "network home publishes");
    }
    // A queued read fences the worker's preceding cache write.
    QCoro::waitFor(database.loadSettingAsync("cache-write-barrier"));
    HomeModelController restored(&database, &catalog, &ledger, &prefetch, libraries);
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    QObject::connect(&restored, &HomeModelController::latestLibraryRowsChanged, &loop, &QEventLoop::quit);
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    deadline.start(5000);
    const int requests = catalog.resumeRequests;
    restored.loadCachedPayload();
    if (restored.latestLibraryRows().isEmpty())
        loop.exec();
    require(restored.resumeItems()->count() == 2 && restored.nextUpItems()->count() == 2
            && restored.latestLibraryRows().size() == 1
            && rowModel(restored.latestLibraryRows()[0])->get(0).id == "disk-latest"
            && catalog.resumeRequests == requests && !restored.loading(),
        "disk payload restores all home shelves without provider requests");
    HomeModelController racing(&database, &catalog, &ledger, &prefetch, libraries);
    auto hydration = HomeModelControllerTestAccess::loadCachedPayload(racing);
    catalog.resume = { movie("fresh-network") };
    racing.refresh({ shelf });
    QCoro::waitFor(std::move(hydration));
    SpoolTests::waitUntil([&] { return !racing.loading(); }, "the network answers after the disk");
    require(racing.resumeItems()->count() == 1 && racing.resumeItems()->get(0).id == "fresh-network",
        "late disk hydration cannot overwrite published network results");
    catalog.resume = { movie("r0"), movie("r1") };
    catalog.failResume = catalog.failNext = catalog.failLatest = true;
    restored.refresh({ shelf });
    require(!restored.loading() && restored.resumeItems()->count() == 2 && restored.nextUpItems()->count() == 2
            && restored.latestLibraryRows().size() == 1,
        "complete provider failure retains disk-hydrated shelves");
    HomeModelController cold(nullptr, &catalog, &ledger, &prefetch, libraries);
    cold.refresh({ shelf });
    require(!cold.loading() && cold.resumeItems()->count() == 0 && cold.nextUpItems()->count() == 0
            && cold.latestLibraryRows().isEmpty(),
        "a single server outage does not repeat errors for every library");
    require(cold.failedRows().keys() == QStringList { "resumeItems" }, "one retry stays at the first unavailable row");
    catalog.failResume = catalog.failNext = catalog.failLatest = false;
    cold.refresh({ shelf });
    require(!cold.loading() && cold.resumeItems()->count() == 2 && cold.latestLibraryRows().size() == 1,
        "complete failure remains retryable for the same inventory");
    require(cold.failedRows().isEmpty(), "successful retry clears the failure");
}

void testPlaybackReconciliation()
{
    HomeCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    for (const auto type : { "Audio", "Trailer", "MusicVideo" })
        home.upsertResumeItem(movie("skip", type), 90 * 10'000'000LL);
    require(home.resumeItems()->count() == 0, "songs and promotional clips never create local Continue Watching rows");
    auto song = movie("song", "Audio");
    song.resumeTicks = 90 * 10'000'000LL;
    home.applyCachedPayload({ { "resumeItems", QJsonArray { metaToJson(song) } } });
    require(!home.resumeItems()->count(), "an old saved song position stays out of Continue Watching");
    auto podcast = song;
    podcast.id = "podcast";
    podcast.runtimeTicks = 3 * 3600 * 10'000'000LL;
    home.applyCachedPayload({ { "resumeItems", QJsonArray { metaToJson(song), metaToJson(podcast) } } });
    require(home.resumeItems()->count() == 1 && home.resumeItems()->get(0).id == "podcast",
        "a long podcast stays in Continue Watching");
    home.reset();
    auto completed = movie("episode-1", "Episode");
    completed.seriesId = QStringLiteral("series");
    auto successor = completed;
    successor.id = QStringLiteral("episode-2");
    successor.resumeTicks = 0;
    catalog.resume = catalog.next = { completed };
    home.refresh({});
    const auto beforeWatched = gate();
    catalog.pendingResume = beforeWatched;
    home.refreshPlaybackRows();
    home.advanceNextUp(completed, successor);
    ledger.publish(completed.id, { .played = true }, true);
    release(catalog, beforeWatched, { completed });
    require(home.resumeItems()->count() == 0 && home.nextUpItems()->count() == 1
            && home.nextUpItems()->get(0).id == successor.id,
        "pre-completion response cannot resurrect watched progress or replace its successor");
    const auto stale = gate();
    catalog.pendingResume = stale;
    home.refreshPlaybackRows();
    release(catalog, stale, { completed });
    require(home.resumeItems()->count() == 0 && home.nextUpItems()->get(0).id == successor.id,
        "eventually consistent server snapshot also preserves optimistic Next Up");
    const auto beforeResume = gate();
    catalog.pendingResume = beforeResume;
    home.refreshPlaybackRows();
    ledger.publish(successor.id, { .resumeTicks = 90 * 10'000'000LL }, true);
    home.upsertResumeItem(successor, 90 * 10'000'000LL);
    release(catalog, beforeResume, {});
    require(home.resumeItems()->count() == 1 && home.resumeItems()->get(0).id == successor.id
            && home.resumeItems()->get(0).resumeTicks == 90 * 10'000'000LL,
        "superseded empty response cannot erase newly recorded local resume progress");
}

void testFavoriteLeavesPlaybackRows()
{
    HomeCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    auto film = movie("film", "Movie");
    film.resumeTicks = 120 * 10'000'000LL;
    catalog.resume = { film };
    home.refresh({});
    ledger.publish(film.id, { .favorite = true }, true);
    home.refreshPlaybackRows();
    require(home.resumeItems()->count() == 1 && home.resumeItems()->get(0).favorite
            && home.resumeItems()->get(0).resumeTicks == film.resumeTicks,
        "a favourite set here outlasts a source's older answer, which still places the item");
    catalog.resume = {};
    home.refreshPlaybackRows();
    require(home.resumeItems()->count() == 0, "a favourite does not hold an item in Continue Watching");
}

// Some sources keep an item watched while it is watched again.
void testRewatchStaysInContinueWatching()
{
    HomeCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    constexpr qint64 position = 120 * 10'000'000LL;
    auto film = movie("film", "Movie");
    film.played = true;
    film.resumeTicks = position;
    catalog.resume = { film };
    home.refresh({});
    require(home.resumeItems()->count() == 1, "a watched film begun again is in Continue Watching");
    ledger.publish(film.id, { .played = true, .resumeTicks = 2 * position }, false);
    require(home.resumeItems()->count() == 1 && home.resumeItems()->get(0).resumeTicks == 2 * position,
        "and stays when its source says it is watched, at a later position");
    ledger.publish(film.id, { .played = true, .resumeTicks = 0 }, false);
    require(home.resumeItems()->count() == 0, "until it has been watched to the end again");
}

void testHomeOnlyLibraries()
{
    HomeCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    auto shelf = library(QStringLiteral("shelf"), QStringLiteral("Popular Movies"));
    shelf.homeOnly = true;
    const auto films = library(QStringLiteral("films"), QStringLiteral("Films"));
    catalog.latest.insert(shelf.id, { movie(QStringLiteral("popular")) });
    catalog.latest.insert(films.id, { movie(QStringLiteral("added")) });
    home.refresh({ shelf, films });
    const QVariantList rows = home.latestLibraryRows();
    require(rows.size() == 2 && rows[0].toMap()["libraryId"] == shelf.id && rows[1].toMap()["libraryId"] == films.id,
        "a Home-only library has a Home row like any library");
    require(rows[0].toMap()["title"] == shelf.name && rows[0].toMap()["homeOnly"].toBool(),
        "a Home-only row carries the provider's title verbatim");
    require(
        rows[1].toMap()["title"] == QStringLiteral("Recently added in Films") && !rows[1].toMap()["homeOnly"].toBool(),
        "an ordinary library's row is unchanged");
    shelf.homeOnly = false;
    home.refresh({ shelf, films });
    require(home.latestLibraryRows()[0].toMap()["title"] == QStringLiteral("Recently added in Popular Movies"),
        "a placement change rebuilds the row");
}

void testHomeOnlyRowFailureAndHiding()
{
    QTemporaryDir settingsDir;
    require(settingsDir.isValid(), "temporary settings directory");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());
    QSettings().clear();
    HomeCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    auto shelf = library(QStringLiteral("shelf"), QStringLiteral("Popular"));
    shelf.homeOnly = true;
    const auto films = library(QStringLiteral("films"), QStringLiteral("Films"));
    catalog.latest.insert(films.id, { movie(QStringLiteral("added")) });
    catalog.failLatestIds.insert(shelf.id);
    libraries.setLibraries({ shelf, films });
    home.refresh(libraries.libraries());
    require(home.failedRows().contains("latestLibrary:shelf"), "the missing catalogue has a retry");
    require(home.latestLibraryRows().size() == 2 && home.latestLibraryRows()[0].toMap()["libraryId"] == shelf.id
            && home.latestLibraryRows()[1].toMap()["libraryId"] == films.id,
        "a failing Home-only row without cached cards keeps its place");
    const int resumeRequests = catalog.resumeRequests;
    home.refresh(libraries.libraries());
    require(catalog.resumeRequests == resumeRequests && !home.loading(),
        "a failing Home-only row does not leave Home unsettled and refetched on every visit");

    catalog.failLatestIds.clear();
    catalog.latest.insert(shelf.id, { movie(QStringLiteral("popular")) });
    catalog.latestRequestedIds.clear();
    require(libraries.hideLibrary(shelf.id), "hide the Home-only row");
    const QVariantList hiddenRows = home.latestLibraryRows();
    require(!catalog.latestRequestedIds.contains(shelf.id)
            && std::none_of(hiddenRows.cbegin(), hiddenRows.cend(),
                [&shelf](const QVariant& row) { return row.toMap()["libraryId"] == shelf.id; }),
        "a hidden Home-only row is neither fetched nor shown");
    catalog.latestRequestedIds.clear();
    require(libraries.showLibrary(shelf.id), "restore the Home-only row");
    require(catalog.latestRequestedIds.contains(shelf.id) && home.latestLibraryRows().size() == 2,
        "restoring a Home-only row fetches it again");
    const int settled = catalog.resumeRequests;
    require(libraries.hideLibrary(films.id) && catalog.resumeRequests == settled,
        "hiding an ordinary library does not refetch Home");
    QSettings().clear();
}

void testLibraryPrefetchBehavior()
{
    auto waitMs = [](int ms) {
        QEventLoop loop;
        QTimer::singleShot(ms, &loop, &QEventLoop::quit);
        loop.exec();
    };

    // Storing a page removes its queued prefetch so browse and prefetch never double-fetch.
    {
        HomeCatalog catalog;
        ItemStateLedger ledger;
        LibraryPrefetchController prefetch(&catalog, &ledger);
        prefetch.setIdleDelayMs(20);
        prefetch.setStepDelayMs(20);
        const LibraryItem libA = library(QStringLiteral("lib-a"), QStringLiteral("Movies"));
        const LibraryItem libB = library(QStringLiteral("lib-b"), QStringLiteral("Shows"));
        prefetch.schedule({ libA, libB }, {});
        prefetch.storePage(libA.id, PagedMovieItems { { movie(QStringLiteral("m1")) }, 1, 0, 100 });
        waitMs(80);
        require(catalog.browseRequestedIds == QStringList { QStringLiteral("lib-b") },
            "storing a page removes it from pending prefetch so only uncached libraries fetch");
    }

    // A Home-only library takes no general prefetch slot until the viewer opens it.
    {
        HomeCatalog catalog;
        ItemStateLedger ledger;
        LibraryPrefetchController prefetch(&catalog, &ledger);
        prefetch.setIdleDelayMs(20);
        prefetch.setStepDelayMs(20);
        auto shelf = library(QStringLiteral("shelf"), QStringLiteral("Popular"));
        shelf.homeOnly = true;
        const LibraryItem films = library(QStringLiteral("films"), QStringLiteral("Films"));
        prefetch.schedule({ shelf, films }, {});
        waitMs(80);
        require(
            catalog.browseRequestedIds == QStringList { films.id }, "background prefetch skips Home-only libraries");
        prefetch.stop();
        catalog.browseRequestedIds.clear();
        prefetch.schedule({ shelf, films }, { shelf.id });
        waitMs(120);
        require(catalog.browseRequestedIds.contains(shelf.id), "a recently opened Home-only library is prefetched");
    }

    // Pausing stops pending timers and cancels in-flight prefetch requests.
    {
        HomeCatalog catalog;
        ItemStateLedger ledger;
        LibraryPrefetchController prefetch(&catalog, &ledger);
        prefetch.setIdleDelayMs(20);
        prefetch.setStepDelayMs(20);
        const LibraryItem libA = library(QStringLiteral("lib-a"), QStringLiteral("Movies"));
        prefetch.setPaused(true);
        prefetch.schedule({ libA }, {});
        waitMs(60);
        require(catalog.browseRequests == 0, "paused prefetch must not start while playback or foreground work runs");

        auto gateBrowse = std::make_shared<QPromise<PagedMovieItems>>();
        gateBrowse->start();
        catalog.pendingBrowse = gateBrowse;
        prefetch.setPaused(false);
        waitMs(60);
        require(catalog.browseRequests == 1, "resuming idle starts pending uncached prefetch");
        prefetch.setPaused(true);
        require(catalog.cancelledScopes.contains(QStringLiteral("library-prefetch")),
            "pausing cancels an active library prefetch scope");
        gateBrowse->addResult(PagedMovieItems {});
        gateBrowse->finish();
        catalog.pendingBrowse.reset();
        waitMs(60);
        require(catalog.browseRequests == 1, "cancelled prefetch does not resume while still paused");
    }

    // A failed prefetch stops the queue instead of retrying remaining libraries while offline.
    {
        HomeCatalog catalog;
        catalog.failBrowse = true;
        ItemStateLedger ledger;
        LibraryPrefetchController prefetch(&catalog, &ledger);
        prefetch.setIdleDelayMs(20);
        prefetch.setStepDelayMs(20);
        prefetch.schedule({ library(QStringLiteral("lib-a"), QStringLiteral("A")),
                              library(QStringLiteral("lib-b"), QStringLiteral("B")) },
            {});
        waitMs(100);
        require(catalog.browseRequests == 1, "failed library prefetch stops instead of polling remaining libraries");
    }
}
}

SPOOL_TEST_MAIN("home-model-controller")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir temporary;
    require(temporary.isValid(), "private home fixture directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", temporary.filePath("credentials").toUtf8());
    testMergeAndScope(temporary.filePath("home.sqlite"));
    testLockedRemoval(temporary.filePath("locked/home.sqlite"));
    testLateAccountAtTheStart(temporary.filePath("late.sqlite"));
    testIncompleteHomeKeepsTheSaved(temporary.filePath("incomplete.sqlite"));
    testLateFeedHoldsNoOther(temporary.filePath("feeds.sqlite"));
    testSuccessorWaitsForItsServer(temporary.filePath("successor.sqlite"));
    testOvertakenListing(temporary.filePath("overtaken.sqlite"));
    testAllDownloads(temporary.filePath("downloads.sqlite"));
    testCacheAndFailures();
    testSupersededRequests();
    testDiskCache(temporary.filePath("payload.sqlite"));
    testPlaybackReconciliation();
    testFavoriteLeavesPlaybackRows();
    testRewatchStaysInContinueWatching();
    testHomeOnlyLibraries();
    testHomeOnlyRowFailureAndHiding();
    testLibraryPrefetchBehavior();
    return 0;
}
