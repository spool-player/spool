#include "app/ContentModelController.h"
#include "TestWait.h"
#include "app/BrowseSessionController.h"
#include "app/HomeModelController.h"
#include "app/LibraryPrefetchController.h"
#include "app/LibraryQuery.h"
#include "app/SearchController.h"
#include "app/UserItemStateController.h"
#include "common/AsyncTask.h"
#include "common/MetaJson.h"
#include "provider/Catalog.h"
#include "provider/ItemStateLedger.h"
#include "provider/SearchSource.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QCoroFuture>
#include <QDebug>
#include <QEventLoop>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPromise>
#include <QTimer>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

using Spool::BrowseDescriptor;
using Spool::BrowseKind;
using Spool::Catalog;
using Spool::ContentModelController;
using Spool::HomeModelController;
using Spool::ItemStateLedger;
using Spool::LibraryItem;
using Spool::LibraryPrefetchController;
using Spool::MovieGridModel;
using Spool::MovieItem;
using Spool::PagedMovieItems;
using Spool::PersonCredits;
using Spool::SearchController;
using Spool::SearchSource;

namespace {

using SpoolTests::require;

LibraryItem makeLibrary(const QString& id, const QString& name, const QString& collectionType)
{
    LibraryItem item;
    item.id = id;
    item.name = name;
    item.collectionType = collectionType;
    return item;
}

class TestCatalog final : public Catalog, public SearchSource {
public:
    // Set where an answer is held back while something changes here: what
    // leaves SourceHub carries that change.
    ItemStateLedger *ledger = nullptr;
    std::shared_ptr<QPromise<std::vector<MovieItem>>> pendingEpisodes;
    std::optional<std::vector<MovieItem>> episodeRows;
    bool failContext = false;
    QString scopeKey = QStringLiteral("test-scope");
    std::vector<MovieItem> resumeRows;
    std::vector<MovieItem> nextUpRows;
    QHash<QString, std::vector<MovieItem>> latestRows;
    // What the source holds now, for lookups by ID.
    QHash<QString, MovieItem> current;
    std::shared_ptr<QPromise<std::vector<MovieItem>>> pendingResume;
    std::shared_ptr<QPromise<MovieItem>> pendingDetails;
    bool personFails = false;
    QHash<QString, std::shared_ptr<QPromise<std::vector<MovieItem>>>> pendingLatest;
    int completedHomeRequests = 0;
    int longListPages = 0;
    bool longListFails = false;
    bool signedIn() const override
    {
        return true;
    }

    QString libraryScopeKey() const override
    {
        return scopeKey;
    }

    QCoro::Task<PagedMovieItems> fetchBrowsePage(BrowseDescriptor descriptor, int startIndex, int limit,
        QVariantMap queryOptions, std::optional<QString> cursor, QString = {}) override
    {
        Q_UNUSED(startIndex);
        PagedMovieItems page;
        if (descriptor.id == QStringLiteral("long-list")) {
            ++longListPages;
            if (cursor && longListFails)
                throw std::runtime_error("network_error");
            // A source gives at most 100 rows, whatever is asked for.
            const int first = cursor ? cursor->toInt() : 0;
            const int end = std::min(first + std::min(limit, 100), 250);
            for (int row = first; row < end; ++row) {
                MovieItem item;
                item.id = QStringLiteral("long-%1").arg(row);
                item.title = item.id;
                item.itemType = descriptor.kind == BrowseKind::BoxSet ? "Movie" : "Audio";
                page.items.push_back(std::move(item));
            }
            page.totalRecordCount = 250;
            page.exhausted = end == 250;
            if (!page.exhausted)
                page.nextCursor = QString::number(end);
            co_return page;
        }
        if (descriptor.kind == BrowseKind::Playlist) {
            MovieItem item;
            item.id = QStringLiteral("playlist-movie-1");
            item.title = QStringLiteral("Playlist Movie");
            item.itemType = QStringLiteral("Movie");
            item.playlistItemId = QStringLiteral("playlist-item-1");
            page.items.push_back(std::move(item));
            page.totalRecordCount = 1;
        } else if (descriptor.id == QStringLiteral("boxset-1")) {
            MovieItem item;
            item.id = QStringLiteral("boxset-child-1");
            item.title = QStringLiteral("BoxSet Child");
            item.itemType = QStringLiteral("Movie");
            page.items.push_back(std::move(item));
            page.totalRecordCount = 1;
        } else {
            const QStringList types = queryOptions.value(QStringLiteral("includeItemTypes")).toStringList();
            if (types.contains(QStringLiteral("BoxSet"))) {
                MovieItem item;
                item.id = QStringLiteral("boxset-1");
                item.title = QStringLiteral("Collection One");
                item.itemType = QStringLiteral("BoxSet");
                page.items.push_back(std::move(item));
                page.totalRecordCount = 1;
            }
        }
        co_return page;
    }

    QCoro::Task<MovieItem> fetchItemDetails(QString itemId, QString) override
    {
        if (pendingDetails) {
            auto future = pendingDetails->future();
            auto awaitable = qCoro(future);
            MovieItem item = co_await awaitable.takeResult();
            if (ledger)
                ledger->overlay(item);
            co_return item;
        }
        if (current.contains(itemId))
            co_return current.value(itemId);
        MovieItem item;
        item.id = itemId;
        item.title = QStringLiteral("Episode One");
        item.itemType = QStringLiteral("Episode");
        item.seriesId = QStringLiteral("series-1");
        item.seasonId = QStringLiteral("season-1");
        item.runtimeTicks = 1200LL * 10'000'000;
        co_return item;
    }

    QCoro::Task<std::vector<MovieItem>> fetchSeasons(QString seriesId, QString) override
    {
        Q_UNUSED(seriesId);
        if (failContext)
            throw std::runtime_error("offline");
        MovieItem season;
        season.id = QStringLiteral("season-1");
        season.title = QStringLiteral("Season 2");
        season.itemType = QStringLiteral("Season");
        season.seriesId = QStringLiteral("series-1");
        season.seriesName = QStringLiteral("Series One");
        season.seasonNumber = 2;
        co_return std::vector<MovieItem> { season };
    }

    QCoro::Task<std::vector<MovieItem>> fetchEpisodes(QString seriesId, QString seasonId, QString) override
    {
        Q_UNUSED(seriesId);
        Q_UNUSED(seasonId);
        if (failContext)
            throw std::runtime_error("offline");
        if (pendingEpisodes) {
            auto future = pendingEpisodes->future();
            auto pending = qCoro(future);
            co_return co_await pending.takeResult();
        }
        if (episodeRows)
            co_return std::vector<MovieItem>(*episodeRows);
        MovieItem episode;
        episode.id = QStringLiteral("episode-row");
        episode.title = QStringLiteral("The Loaded Episode");
        episode.itemType = QStringLiteral("Episode");
        episode.seriesId = QStringLiteral("series-1");
        episode.seasonId = QStringLiteral("season-1");
        episode.seriesName = QStringLiteral("Series One");
        episode.seriesPrimaryImageTag = QStringLiteral("series-primary-tag");
        episode.seasonNumber = 2;
        episode.episodeNumber = 7;
        co_return std::vector<MovieItem> { episode };
    }

    QCoro::Task<std::vector<MovieItem>> fetchResumeItems(int limit = 24) override
    {
        Q_UNUSED(limit);
        // It holds one request; the next is a new one.
        if (const auto pending = std::exchange(pendingResume, nullptr)) {
            auto future = pending->future();
            auto awaitable = qCoro(future);
            auto rows = co_await awaitable.takeResult();
            ++completedHomeRequests;
            co_return rows;
        }
        co_return resumeRows;
    }

    QCoro::Task<std::vector<MovieItem>> fetchNextUpEpisodes(int limit = 24) override
    {
        Q_UNUSED(limit);
        co_return nextUpRows;
    }

    QCoro::Task<std::vector<MovieItem>> fetchLatestItems(QString parentId = {}, int limit = 24) override
    {
        Q_UNUSED(limit);
        if (const auto pending = pendingLatest.value(parentId)) {
            auto future = pending->future();
            auto awaitable = qCoro(future);
            auto rows = co_await awaitable.takeResult();
            ++completedHomeRequests;
            co_return rows;
        }
        if (latestRows.contains(parentId))
            co_return latestRows.value(parentId);
        std::vector<MovieItem> items;
        if (parentId == QStringLiteral("shows-id")) {
            for (int i = 1; i <= 145; ++i) {
                MovieItem ep;
                ep.id = QStringLiteral("episode-%1").arg(i);
                ep.title = QStringLiteral("Episode %1").arg(i);
                ep.itemType = QStringLiteral("Episode");
                ep.seriesId = QStringLiteral("series-1");
                ep.seasonId = QStringLiteral("season-1");
                ep.seriesName = QStringLiteral("Series One");
                ep.seriesPrimaryImageTag = QStringLiteral("series-primary-tag");
                ep.seasonNumber = 2;
                ep.episodeNumber = i;
                items.push_back(std::move(ep));
            }
        } else if (parentId == QStringLiteral("single-show-id")) {
            MovieItem ep;
            ep.id = QStringLiteral("single-ep-1");
            ep.title = QStringLiteral("Episode 1");
            ep.itemType = QStringLiteral("Episode");
            ep.seriesId = QStringLiteral("series-1");
            ep.seasonId = QStringLiteral("season-1");
            ep.seriesName = QStringLiteral("Series One");
            ep.seriesPrimaryImageTag = QStringLiteral("series-primary-tag");
            ep.seasonNumber = 1;
            ep.episodeNumber = 1;
            items.push_back(std::move(ep));
        } else if (parentId == QStringLiteral("photos-id")) {
            MovieItem photo;
            photo.id = QStringLiteral("photo-1");
            photo.title = QStringLiteral("Photo One");
            photo.itemType = QStringLiteral("Photo");
            items.push_back(std::move(photo));
        }
        co_return items;
    }

    QCoro::Task<std::vector<MovieItem>> fetchSimilarItems(QString itemId, int limit, QString) override
    {
        Q_UNUSED(itemId);
        Q_UNUSED(limit);
        co_return std::vector<MovieItem> {};
    }

    QCoro::Task<std::vector<MovieItem>> fetchRelatedMedia(QString itemId, QString kind, QString) override
    {
        Q_UNUSED(itemId);
        Q_UNUSED(kind);
        co_return std::vector<MovieItem> {};
    }

    QCoro::Task<PersonCredits> fetchItemsByPerson(QString personId, int maximumItems, QString) override
    {
        Q_UNUSED(personId);
        Q_UNUSED(maximumItems);
        if (personFails)
            throw std::runtime_error("offline");
        PersonCredits credits;
        credits.items.reserve(207);
        for (int i = 0; i < 200; ++i) {
            MovieItem m;
            m.id = QStringLiteral("person-movie-%1").arg(i);
            m.title = QStringLiteral("Movie %1").arg(i, 3, 10, QLatin1Char('0'));
            m.itemType = QStringLiteral("Movie");
            credits.items.push_back(std::move(m));
        }

        MovieItem directEp;
        directEp.id = QStringLiteral("direct-episode");
        directEp.title = QStringLiteral("Direct Episode");
        directEp.itemType = QStringLiteral("Episode");
        directEp.seriesId = QStringLiteral("series-direct");
        directEp.seasonId = QStringLiteral("series-direct-season-1");
        directEp.seriesName = QStringLiteral("Direct Show");
        directEp.seasonNumber = 1;
        directEp.episodeNumber = 1;
        credits.items.push_back(std::move(directEp));

        MovieItem guest1;
        guest1.id = QStringLiteral("guest-1");
        guest1.title = QStringLiteral("Guest Episode 1");
        guest1.itemType = QStringLiteral("Episode");
        guest1.seriesId = QStringLiteral("series-guest");
        guest1.seasonId = QStringLiteral("series-guest-season-2");
        guest1.seriesName = QStringLiteral("Guest Show");
        guest1.seasonNumber = 2;
        guest1.episodeNumber = 1;
        credits.items.push_back(std::move(guest1));

        MovieItem guest2;
        guest2.id = QStringLiteral("guest-2");
        guest2.title = QStringLiteral("Guest Episode 2");
        guest2.itemType = QStringLiteral("Episode");
        guest2.seriesId = QStringLiteral("series-guest");
        guest2.seasonId = QStringLiteral("series-guest-season-2");
        guest2.seriesName = QStringLiteral("Guest Show");
        guest2.seasonNumber = 2;
        guest2.episodeNumber = 2;
        for (int season : { -1, 0 }) {
            MovieItem extra = guest2;
            extra.id = QStringLiteral("extra-%1").arg(season);
            extra.seasonId.clear();
            extra.seasonNumber = season;
            credits.items.push_back(std::move(extra));
        }
        credits.items.push_back(std::move(guest2));

        for (int i = 1; i <= 3; ++i) {
            MovieItem maj;
            maj.id = QStringLiteral("majority-%1").arg(i);
            maj.title = QStringLiteral("Majority Episode %1").arg(i);
            maj.itemType = QStringLiteral("Episode");
            maj.seriesId = QStringLiteral("series-majority");
            maj.seasonId = QStringLiteral("series-majority-season-1");
            maj.seriesName = QStringLiteral("Majority Show");
            maj.seasonNumber = 1;
            maj.episodeNumber = i;
            credits.items.push_back(std::move(maj));
        }

        MovieItem directSeries;
        directSeries.id = QStringLiteral("series-direct");
        directSeries.title = QStringLiteral("Direct Show");
        directSeries.itemType = QStringLiteral("Series");
        directSeries.recursiveItemCount = 100;
        credits.items.push_back(directSeries);
        credits.relatedSeries.push_back(directSeries);

        MovieItem majoritySeries;
        majoritySeries.id = QStringLiteral("series-majority");
        majoritySeries.title = QStringLiteral("Majority Show");
        majoritySeries.itemType = QStringLiteral("Series");
        majoritySeries.recursiveItemCount = 5;
        credits.relatedSeries.push_back(std::move(majoritySeries));

        co_return credits;
    }

    QCoro::Task<std::vector<LibraryItem>> fetchLibraries() override
    {
        co_return std::vector<LibraryItem> {};
    }

    QCoro::Task<QVariantMap> fetchLibraryFilterOptions(QString libraryId, QString collectionType = {}) override
    {
        Q_UNUSED(libraryId);
        Q_UNUSED(collectionType);
        co_return QVariantMap {};
    }

    QCoro::Task<std::vector<Spool::BrowseIndexEntry>> fetchBrowseIndex(
        Spool::BrowseDescriptor, QVariantMap, QString) override
    {
        co_return std::vector<Spool::BrowseIndexEntry> {};
    }

    QCoro::Task<std::vector<MovieItem>> fetchItemsByIds(QStringList itemIds) override
    {
        std::vector<MovieItem> items;
        for (const QString& id : std::as_const(itemIds)) {
            if (current.contains(id))
                items.push_back(current.value(id));
        }
        co_return items;
    }

    // SearchSource
    QCoro::Task<std::vector<MovieItem>> searchItems(QString searchTerm, int limit = 80) override
    {
        Q_UNUSED(searchTerm);
        Q_UNUSED(limit);
        std::vector<MovieItem> results;

        MovieItem movie;
        movie.id = QStringLiteral("movie-1");
        movie.title = QStringLiteral("Movie One");
        movie.itemType = QStringLiteral("Movie");
        results.push_back(std::move(movie));

        MovieItem series;
        series.id = QStringLiteral("series-1");
        series.title = QStringLiteral("Series One");
        series.itemType = QStringLiteral("Series");
        results.push_back(std::move(series));

        MovieItem episode;
        episode.id = QStringLiteral("episode-row");
        episode.title = QStringLiteral("The Loaded Episode");
        episode.itemType = QStringLiteral("Episode");
        episode.seriesId = QStringLiteral("series-1");
        episode.seasonId = QStringLiteral("season-1");
        episode.seriesName = QStringLiteral("Series One");
        episode.seriesPrimaryImageTag = QStringLiteral("series-primary-tag");
        episode.seasonNumber = 2;
        episode.episodeNumber = 7;
        results.push_back(std::move(episode));

        MovieItem photo;
        photo.id = QStringLiteral("photo-1");
        photo.title = QStringLiteral("Photo One");
        photo.itemType = QStringLiteral("Photo");
        results.push_back(std::move(photo));

        co_return results;
    }

    QCoro::Task<std::vector<MovieItem>> fetchSearchSuggestions(int limit = 20) override
    {
        Q_UNUSED(limit);
        co_return std::vector<MovieItem> {};
    }
};

bool waitForDetailRowsIdle(ContentModelController& controller, int timeoutMs)
{
    if (!controller.detailRowsBusy())
        return true;

    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&controller, &ContentModelController::detailRowsChanged, &loop, [&]() {
        if (!controller.detailRowsBusy())
            loop.quit();
    });

    timeout.start(timeoutMs);
    loop.exec();
    return !controller.detailRowsBusy();
}

bool waitForBrowsePage(Catalog& catalog, const BrowseDescriptor& descriptor, const QVariantMap& queryOptions,
    PagedMovieItems& page, QString& error, int timeoutMs)
{
    bool finished = false;
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);

    Spool::Async::runDetached(
        catalog.fetchBrowsePage(descriptor, 0, 72, queryOptions, std::nullopt),
        [&page, &finished, &loop](PagedMovieItems value) {
            page = std::move(value);
            finished = true;
            loop.quit();
        },
        [&error, &finished, &loop](const std::exception_ptr& exception) {
            error = Spool::exceptionMessage(exception);
            finished = true;
            loop.quit();
        },
        "test fetchBrowsePage");

    timeout.start(timeoutMs);
    if (!finished)
        loop.exec();
    return finished && error.isEmpty();
}

bool waitForSearch(SearchController& search, int timeoutMs)
{
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&search, &SearchController::resultsChanged, &loop, &QEventLoop::quit);
    search.search(QStringLiteral("mixed"));
    timeout.start(timeoutMs);
    if (search.busy())
        loop.exec();
    return !search.busy() && search.resultCount() == 4;
}

void waitUntil(const std::function<bool()>& condition, const char *message, int timeoutMs = 2000)
{
    SpoolTests::waitForEvent(condition, timeoutMs);
    require(condition(), message);
}

bool waitForHomeRows(HomeModelController& home, int timeoutMs)
{
    if (home.latestLibraryRows().size() == 3)
        return true;

    bool changed = false;
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&home, &HomeModelController::latestLibraryRowsChanged, &loop, [&]() {
        changed = true;
        loop.quit();
    });
    timeout.start(timeoutMs);
    loop.exec();
    return changed || home.latestLibraryRows().size() == 3;
}

bool waitForPersonRows(ContentModelController& controller, int timeoutMs)
{
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&controller, &ContentModelController::personItemsChanged, &loop, [&]() {
        if (!controller.personItemsBusy())
            loop.quit();
    });

    controller.loadPersonItems(QStringLiteral("person-1"));
    timeout.start(timeoutMs);
    if (controller.personItemsBusy())
        loop.exec();
    return !controller.personItemsBusy();
}

// As AppController connects them.
void follow(Spool::UserItemStateController& state, HomeModelController& home, ContentModelController& content)
{
    using Spool::UserItemStateController;
    QObject::connect(
        &state, &UserItemStateController::playbackStopped, &home, &HomeModelController::notePlaybackStopped);
    QObject::connect(
        &state, &UserItemStateController::playbackRowsStale, &home, &HomeModelController::refreshPlaybackRows);
    QObject::connect(&state, &UserItemStateController::itemsRead, &content, &ContentModelController::refreshItems);
    QObject::connect(
        &content, &ContentModelController::loadedDuringChange, &state, &UserItemStateController::noteSourceChanges);
}

void aStoppedBookIsContinued()
{
    TestCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    Spool::LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    MovieItem book;
    book.id = QStringLiteral("account01:book");
    book.itemType = QStringLiteral("AudioBook");
    book.runtimeTicks = 30'000'000'000;
    home.notePlaybackStopped(book, 6'000'000'000, false, {});
    require(home.resumeItems()->count() == 1 && home.resumeItems()->get(0).id == book.id,
        "a book stopped half way is on Home at once");
}

// What this session recorded for an item outranks the source only until the
// source reports a change to it. Another device's progress has to reach Home
// and the open details page, and resume from the right place.
void sourceChangesReplaceLocalState()
{
    constexpr qint64 second = 10'000'000;
    TestCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    Spool::LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    ContentModelController content(&catalog, &ledger, &prefetch);
    Spool::UserItemStateController state(nullptr, &ledger, &catalog);
    follow(state, home, content);
    MovieItem first;
    first.id = QStringLiteral("account01:episode-1");
    first.seriesId = QStringLiteral("account01:series-1");
    first.seasonId = QStringLiteral("account01:season-1");
    first.itemType = QStringLiteral("Episode");
    first.seasonNumber = 1;
    first.episodeNumber = 1;
    first.runtimeTicks = 3000 * second;
    MovieItem next = first;
    next.id = QStringLiteral("account01:episode-2");
    next.episodeNumber = 2;
    const auto onSource = [&](qint64 seconds, bool played) {
        first.resumeTicks = seconds * second;
        first.played = played;
        catalog.current.insert(first.id, first);
        catalog.current.insert(next.id, next);
        catalog.episodeRows = std::vector<MovieItem> { first, next };
        catalog.resumeRows = played ? std::vector<MovieItem> {} : std::vector<MovieItem> { first };
        catalog.nextUpRows = played ? std::vector<MovieItem> { next } : std::vector<MovieItem> {};
    };
    const auto shows = [&](qint64 seconds) {
        const auto& rows = content.detailSeasons()->movies();
        return home.resumeItems()->count() == 1 && home.resumeItems()->get(0).resumeTicks == seconds * second
            && content.detailItem().resumeTicks == seconds * second && !rows.empty()
            && rows.front().resumeTicks == seconds * second;
    };
    const auto settle = [](int milliseconds = 700) {
        // By default past the burst window, so a refresh that was due has run.
        QEventLoop wait;
        QTimer::singleShot(milliseconds, &wait, &QEventLoop::quit);
        wait.exec();
    };

    onSource(60, false);
    home.refresh({});
    content.loadDetailRows(first.id, first.itemType, first.seriesId, first.seasonId);
    content.loadItemDetail(first.id);
    waitUntil([&] { return shows(60); }, "the source's position shows before anything plays here");

    state.recordPlaybackStopped(first, first.id, 600 * second, false, {}, 7);
    require(shows(600), "a stop here shows its own position at once");
    onSource(60, false);
    state.noteSourceChange(first.id);
    settle();
    require(shows(600), "a change cannot undo a stop the source has not accepted yet");

    // That stop never gets through, but a later one does. The source announces
    // it before its own lists have caught up.
    state.recordPlaybackStopped(first, first.id, 660 * second, false, {}, 8);
    state.playbackStopAccepted(8);
    state.noteSourceChange(first.id);
    settle();
    require(shows(660), "an early echo of our own stop does not bring the old position back");

    onSource(2400, false);
    waitUntil([&] { return shows(2400); }, "progress made on another device replaces this session's");

    state.setRefreshHeld(true);
    onSource(0, true);
    state.noteSourceChange(first.id);
    settle();
    require(shows(2400), "nothing is fetched while the player covers the pages");
    state.setRefreshHeld(false);
    waitUntil([&] { return home.resumeItems()->count() == 0 && content.detailItem().played; },
        "an episode finished on another device leaves Continue Watching");
    require(home.nextUpItems()->count() == 1 && home.nextUpItems()->get(0).id == next.id
            && content.detailSeasons()->get(0).played,
        "its successor is next up and its row is ticked");

    // Without a socket echo, the server's own completion threshold still wins.
    state.recordPlaybackStopped(first, first.id, 120 * second, false, {}, 9);
    state.playbackStopAccepted(9);
    onSource(0, true);
    settle(3200);
    MovieItem probe = first;
    require(!ledger.overlay(probe) && content.detailItem().played && !home.resumeItems()->count(),
        "an accepted stop without an echo reconciles the server's completion decision");
    onSource(900, false);
    state.refreshFromSource();
    waitUntil([&] { return shows(900); }, "coming back to the app shows what changed meanwhile");
}

void changesDuringDetailLoad()
{
    TestCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    Spool::LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    ContentModelController content(&catalog, &ledger, &prefetch);
    Spool::UserItemStateController state(nullptr, &ledger, &catalog);
    follow(state, home, content);
    int answered = 0;
    QObject::connect(&state, &Spool::UserItemStateController::itemsRead, &content, [&] { ++answered; });
    MovieItem old;
    old.id = QStringLiteral("movie");
    auto gate = std::make_shared<QPromise<MovieItem>>();
    gate->start();
    catalog.pendingDetails = gate;
    content.loadItemDetail(old.id);
    catalog.current[old.id] = old;
    catalog.current[old.id].favorite = true;
    catalog.pendingDetails.reset();
    state.noteSourceChange(old.id);
    waitUntil([&] { return answered == 1; }, "the change is dealt with while the details still load");
    gate->addResult(old);
    gate->finish();
    waitUntil([&] { return !content.detailItemBusy() && content.detailItem().favorite; },
        "a change during initial detail load fetches the newer state");
}

void splitRefresh(bool rowFirst)
{
    TestCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    Spool::LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    ContentModelController content(&catalog, &ledger, &prefetch);
    Spool::UserItemStateController state(nullptr, &ledger, &catalog);
    follow(state, home, content);
    MovieItem a;
    a.id = "a";
    a.itemType = "Episode";
    a.mediaFileId = "file";
    a.seriesId = "series";
    a.episodeNumber = 1;
    a.runtimeTicks = 600'000'000;
    a.played = true;
    MovieItem b = a;
    b.id = "b";
    b.episodeNumber = 2;
    catalog.episodeRows = Spool::collapseMultiEpisodeItems({ a, b });
    catalog.current.insert(b.id, b);
    content.loadDetailRows(b.id, b.itemType, a.seriesId, {});
    content.loadItemDetail(b.id);
    require(content.detailItem().played, "the split file starts watched");
    a.played = b.played = false;
    a.resumeTicks = 300'000'000;
    a.favorite = true;
    catalog.current.insert(a.id, a);
    catalog.current.insert(b.id, b);
    auto gate = std::make_shared<QPromise<MovieItem>>();
    if (rowFirst) {
        gate->start();
        catalog.pendingDetails = gate;
    }
    state.noteSourceChange(a.id);
    if (rowFirst) {
        waitUntil([&] { return content.detailItemBusy(); }, "the open details are fetched again");
        gate->addResult(b);
        gate->finish();
    }
    waitUntil([&] { return !content.detailItemBusy() && content.detailItem().resumeTicks == a.resumeTicks; },
        "split detail refresh completes");
    for (const auto& item : { content.detailItem(), content.detailSeasonAt(0) })
        require(!item.played && item.resumeTicks == a.resumeTicks,
            "the split row and detail show the aggregate in either reply order");
    require(content.detailSeasonAt(0).favorite && !content.detailItem().favorite,
        "each shows the heart of the episode its button changes");
}

} // namespace

SPOOL_TEST_MAIN("content-model-controller")
{
    QCoreApplication app(argc, argv);

    TestCatalog catalog;
    ItemStateLedger ledger;
    LibraryPrefetchController prefetch(&catalog, &ledger);
    ContentModelController controller(&catalog, &ledger, &prefetch);
    MovieItem displayedDetail;
    QObject::connect(&controller, &ContentModelController::detailItemChanged, &controller,
        [&] { displayedDetail = controller.detailItem(); });
    {
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        QObject::connect(&controller, &ContentModelController::detailItemChanged, &loop, [&] {
            if (displayedDetail.id == QStringLiteral("movie-1"))
                loop.quit();
        });
        controller.loadItemDetail(QStringLiteral("movie-1"));
        timeout.start(1000);
        loop.exec();
    }
    require(displayedDetail.id == QStringLiteral("movie-1"), "item details did not finish loading");
    ledger.publish(QStringLiteral("movie-1"), { .resumeTicks = 120LL * 10'000'000 }, true);
    require(displayedDetail.resumeTicks == 120LL * 10'000'000,
        "first playback did not refresh the displayed detail position");
    ledger.publish(QStringLiteral("movie-1"), { .resumeTicks = 240LL * 10'000'000 }, true);
    require(
        displayedDetail.resumeTicks == 240LL * 10'000'000, "resumed playback left the displayed detail position stale");
    ledger.publish(QStringLiteral("another-movie"), { .resumeTicks = 360LL * 10'000'000 }, true);
    require(displayedDetail.resumeTicks == 240LL * 10'000'000,
        "another item's playback changed the displayed detail position");
    Spool::UserItemStateController itemState(nullptr, &ledger);
    const MovieItem stoppedItem = displayedDetail;
    itemState.recordPlaybackStopped(stoppedItem, stoppedItem.id, stoppedItem.runtimeTicks, true, {}, 0);
    require(displayedDetail.played && displayedDetail.resumeTicks == 0,
        "completed playback left resumable progress in item details");
    MovieItem staleDetails = stoppedItem;
    staleDetails.resumeTicks = 120LL * 10'000'000;
    staleDetails.played = false;
    auto replayDetails = std::make_shared<QPromise<MovieItem>>();
    replayDetails->start();
    catalog.pendingDetails = replayDetails;
    catalog.ledger = &ledger;
    const MovieItem watchedItem = displayedDetail;
    controller.loadItemDetail(watchedItem.id);
    itemState.recordPlaybackStopped(watchedItem, watchedItem.id, 1LL * 10'000'000, false, {}, 0);
    replayDetails->addResult(staleDetails);
    replayDetails->finish();
    waitUntil([&] { return displayedDetail.id == watchedItem.id; }, "delayed short-replay details did not settle");
    require(displayedDetail.played && displayedDetail.resumeTicks == 0,
        "a short replay and stale details must not unwatch a completed item");
    catalog.pendingDetails.reset();
    ledger.publish(QStringLiteral("movie-1"), { .played = false }, true);
    require(!displayedDetail.played && displayedDetail.resumeTicks == 0,
        "marking an item unwatched left stale detail state");
    ledger.publish(QStringLiteral("movie-1"), { .favorite = true }, true);
    require(displayedDetail.favorite, "favorite update left stale detail state");

    SearchController search(&catalog, &ledger, &prefetch);
    require(waitForSearch(search, 1000), "mixed search did not finish with all result types");
    require(search.movieResults()->rowCount() == 1, "mixed search did not partition its movie result");
    require(search.seriesResults()->rowCount() == 1, "mixed search did not partition its series result");
    require(search.episodeResults()->rowCount() == 1, "mixed search did not partition its episode result");
    require(search.otherResults()->rowCount() == 1, "mixed search discarded its non-video result");
    const MovieItem searchEpisode = search.episodeResults()->get(0);
    require(searchEpisode.seriesPrimaryImageTag == QStringLiteral("series-primary-tag"),
        "episode search result did not retain its series primary artwork tag");
    require(searchEpisode.subtitle() == QStringLiteral("S02:E07"),
        "episode search result did not expose its season and episode label");

    catalog.personFails = true;
    require(waitForPersonRows(controller, 1000), "a person's page that fails ends its wait");
    require(controller.personItemRows().isEmpty() && !controller.property("personItemsError").toString().isEmpty(),
        "and says why it is empty");
    catalog.personFails = false;
    require(waitForPersonRows(controller, 1000), "person credits did not finish loading");
    require(controller.property("personItemsError").toString().isEmpty(), "trying again clears the error");
    const QVariantList personRows = controller.personItemRows();
    require(personRows.size() == 5, "person credits did not produce movies, shows, and guest-season rows");
    require(personRows.at(0).toMap().value(QStringLiteral("title")).toString() == QStringLiteral("Movies"),
        "person credits did not prioritize movies");
    auto *personMovies
        = qobject_cast<MovieGridModel *>(personRows.at(0).toMap().value(QStringLiteral("model")).value<QObject *>());
    auto *personShows
        = qobject_cast<MovieGridModel *>(personRows.at(1).toMap().value(QStringLiteral("model")).value<QObject *>());
    auto *guestSeason
        = qobject_cast<MovieGridModel *>(personRows.at(2).toMap().value(QStringLiteral("model")).value<QObject *>());
    require(personMovies && personMovies->rowCount() == 200, "person movie credits were not retained");
    require(
        personShows && personShows->rowCount() == 2, "direct and majority episode credits were not collapsed to shows");
    require(
        personRows.at(2).toMap().value(QStringLiteral("title")).toString() == QStringLiteral("Guest Show · Season 2"),
        "guest episode credits were not grouped by show and season");
    require(personRows.at(3).toMap().value("title") == "Guest Show · Episodes"
            && personRows.at(4).toMap().value("title") == "Guest Show · Specials",
        "unnumbered guest episodes follow numbered seasons and precede specials");
    QSet<QString> rowKeys;
    for (const QVariant& row : personRows)
        rowKeys.insert(row.toMap().value(QStringLiteral("key")).toString());
    require(rowKeys.size() == 5 && !rowKeys.contains(QString()), "every row has a key of its own");
    require(guestSeason && guestSeason->rowCount() == 2, "guest season did not retain its matching episodes");

    PagedMovieItems playlistPage;
    QString browseError;
    require(waitForBrowsePage(catalog,
                BrowseDescriptor::playlist(QStringLiteral("playlist-1"), QStringLiteral("Ordered Playlist")), {},
                playlistPage, browseError, 1000),
        "playlist browse page was not fetched");
    require(playlistPage.items.size() == 1, "playlist browse response was not exposed as one item");

    MovieGridModel playlistModel { nullptr };
    playlistModel.setMovies(playlistPage.items);
    const MovieItem playlistRow = playlistModel.get(0);
    require(playlistRow.id == QStringLiteral("playlist-movie-1"),
        "playlist item id was not populated from the API response");
    require(playlistRow.playlistItemId == QStringLiteral("playlist-item-1"),
        "playlist item snapshot did not preserve PlaylistItemId");

    PagedMovieItems collectionsPage;
    browseError.clear();
    require(
        waitForBrowsePage(catalog,
            BrowseDescriptor::library(QStringLiteral("movies-id"), QStringLiteral("movies"), QStringLiteral("Films")),
            QVariantMap { { QStringLiteral("includeItemTypes"), QStringList { QStringLiteral("BoxSet") } } },
            collectionsPage, browseError, 1000),
        "movie collection-filter browse page was not fetched");
    require(collectionsPage.items.size() == 1 && collectionsPage.items.front().itemType == QStringLiteral("BoxSet"),
        "movie collection-filter browse did not expose BoxSet rows");

    controller.loadDetailRows(
        QStringLiteral("episode-1"), QStringLiteral("Episode"), QStringLiteral("series-1"), QStringLiteral("season-1"));

    require(waitForDetailRowsIdle(controller, 1000), "episode detail rows did not finish loading");

    MovieGridModel *episodes = controller.detailSeasons();
    require(episodes->rowCount() == 1, "episode detail rows did not expose fetched episodes");

    const MovieItem row = episodes->get(0);
    require(row.id == QStringLiteral("episode-row"), "episode detail row id was not populated from the API response");
    require(row.itemType == QStringLiteral("Episode"), "episode detail row type was not preserved");
    require(row.seriesId == QStringLiteral("series-1"), "episode detail row series context was not preserved");
    require(row.seasonId == QStringLiteral("season-1"), "episode detail row season context was not preserved");
    require(episodes->data(episodes->index(0, 0), MovieGridModel::DisplaySubtitleRole).toString()
            == QStringLiteral("S02:E07 · The Loaded Episode"),
        "episode detail row did not use the episode display metadata");
    require(controller.detailSeasonOptions()->rowCount() == 1,
        "episode detail rows did not expose season selector options");
    require(controller.detailSeasonOptions()->get(0).id == QStringLiteral("season-1"),
        "season selector option did not preserve its season id");

    std::vector<MovieItem> seasonEpisodes(6);
    for (int index = 0; index < static_cast<int>(seasonEpisodes.size()); ++index) {
        auto& episode = seasonEpisodes[static_cast<size_t>(index)];
        episode.id = QStringLiteral("abcd1234:episode-%1").arg(index);
        episode.itemType = QStringLiteral("Episode");
        episode.played = index < 3;
    }
    seasonEpisodes[4].resumeTicks = 60LL * 10'000'000;
    catalog.episodeRows = seasonEpisodes;
    const auto loadEpisodeContext = [&](const QString& id, const QString& type) {
        controller.loadDetailRows(id, type, QStringLiteral("series-1"), QStringLiteral("season-1"));
        require(waitForDetailRowsIdle(controller, 1000), "episode context did not settle");
    };
    catalog.pendingEpisodes = std::make_shared<QPromise<std::vector<MovieItem>>>();
    catalog.pendingEpisodes->start();
    controller.loadDetailRows("series-1", "Series", {}, {});
    waitUntil([&] { return !controller.detailRowsBusy(); }, "a pending Play label cannot block series actions");
    catalog.pendingEpisodes->addResult(seasonEpisodes);
    catalog.pendingEpisodes->finish();
    catalog.pendingEpisodes.reset();
    waitUntil([&] { return !controller.property("episodePlayLabel").toString().isEmpty(); }, "the label arrives later");
    loadEpisodeContext(QStringLiteral("series-1"), QStringLiteral("Series"));
    require(controller.property("episodePlayLabel").toString() == seasonEpisodes[4].playActionLabel(),
        "series Play uses the resumable episode while the row still shows seasons");
    loadEpisodeContext(QStringLiteral("season-1"), QStringLiteral("Season"));
    require(controller.property("episodePlayLabel").toString() == seasonEpisodes[4].playActionLabel(),
        "season Play labels the selected episode");
    require(controller.detailContextInitialIndex() == 4,
        "season details should begin at resumable progress before an earlier unwatched gap");
    QString error;
    const auto connection = QObject::connect(
        &controller, &ContentModelController::errorOccurred, [&](const QString& message) { error = message; });
    catalog.failContext = true;
    loadEpisodeContext("season-1", "Season");
    require(!error.isEmpty() && episodes->rowCount() == 6 && controller.detailContextInitialIndex() == 4
            && controller.detailSeasonOptions()->rowCount() == 1,
        "a failed reload reports the problem and keeps the same season, selection and options");
    loadEpisodeContext("season-2", "Season");
    require(episodes->rowCount() == 0 && controller.detailSeasonOptions()->rowCount() == 0
            && controller.detailContextInitialIndex() == 0,
        "a different title never inherits rows from the last one");
    QObject::disconnect(connection);
    catalog.failContext = false;
    loadEpisodeContext(seasonEpisodes[1].id, QStringLiteral("Episode"));
    require(controller.detailContextInitialIndex() == 1,
        "episode details should begin at the current opaque episode id, even if it was watched");
    seasonEpisodes[4].resumeTicks = 0;
    catalog.episodeRows = seasonEpisodes;
    loadEpisodeContext(QStringLiteral("season-1"), QStringLiteral("Season"));
    require(controller.detailContextInitialIndex() == 3,
        "season details should begin at the playable episode after the last watched episode");
    loadEpisodeContext(QStringLiteral("missing"), QStringLiteral("Episode"));
    require(controller.detailContextInitialIndex() == 3,
        "an unavailable current episode should fall back to viewing progress");
    for (auto& episode : seasonEpisodes)
        episode.played = true;
    catalog.episodeRows = seasonEpisodes;
    loadEpisodeContext(QStringLiteral("season-1"), QStringLiteral("Season"));
    require(controller.detailContextInitialIndex() == 0, "a completed season opens on its first episode");
    controller.reset();
    require(controller.detailContextInitialIndex() == 0 && controller.detailSeasons()->rowCount() == 0,
        "reset should discard both the old episode selection and its rows");
    catalog.episodeRows = std::vector<MovieItem> {};
    loadEpisodeContext(QStringLiteral("season-1"), QStringLiteral("Season"));
    require(controller.detailContextInitialIndex() == 0, "an empty season must not retain an out-of-range index");
    catalog.episodeRows.reset();

    controller.loadDetailRows(QStringLiteral("boxset-1"), QStringLiteral("BoxSet"), QString(), QString());

    require(waitForDetailRowsIdle(controller, 1000), "box set detail rows did not finish loading");

    MovieGridModel *boxSetChildren = controller.detailSeasons();
    require(boxSetChildren->rowCount() == 1, "box set detail rows did not expose collection children");

    const MovieItem boxSetRow = boxSetChildren->get(0);
    require(boxSetRow.id == QStringLiteral("boxset-child-1"),
        "box set child id was not populated from the browse response");
    require(boxSetRow.itemType == QStringLiteral("Movie"), "box set child type was not preserved");

    for (const QString type : { QStringLiteral("BoxSet"), QStringLiteral("MusicAlbum") }) {
        catalog.longListPages = 0;
        controller.loadDetailRows("long-list", type, {}, {});
        require(waitForDetailRowsIdle(controller, 1000), "a long list opens");
        const auto *rows = controller.detailSeasons();
        const auto total = [&] { return controller.property("detailContextTotal").toInt(); };
        require(rows->rowCount() == 100 && total() == 250, "a long list opens with its first page and its real count");
        controller.loadDetailRowsNear(20);
        QCoreApplication::processEvents();
        require(catalog.longListPages == 1, "the top of a list asks for nothing more");
        int errors = 0;
        const auto failed
            = QObject::connect(&controller, &ContentModelController::errorOccurred, &controller, [&] { ++errors; });
        catalog.longListFails = true;
        controller.loadDetailRowsNear(80);
        controller.loadDetailRowsNear(81);
        waitUntil([&] { return errors == 1; }, "a page that fails is told");
        catalog.longListFails = false;
        QObject::disconnect(failed);
        controller.loadDetailRowsNear(82);
        waitUntil([&] { return rows->rowCount() == 200; }, "the second page follows near the end of the first");
        controller.loadDetailRowsNear(199);
        waitUntil([&] { return rows->rowCount() == 250; }, "the last page follows");
        require(rows->get(249).id == "long-249" && total() == 250 && !controller.detailNextCursor(),
            "every title is there once, in order");
        const int asked = catalog.longListPages;
        controller.loadDetailRowsNear(249);
        QCoreApplication::processEvents();
        require(catalog.longListPages == asked, "a list that is complete asks for nothing more");

        controller.loadDetailRows({}, {}, {}, {});
        controller.loadDetailRows("long-list", type, {}, {});
        require(waitForDetailRowsIdle(controller, 1000), "the long list opens again");
        require(controller.loadDetailRowsPast(20), "a title that moved is looked for");
        waitUntil([&] { return rows->rowCount() == 200; }, "on the next page");
        require(!controller.loadDetailRowsPast(20), "and no further than that");
        catalog.longListFails = true;
        int told = 0;
        const auto changed
            = QObject::connect(&controller, &ContentModelController::detailRowsChanged, &controller, [&] { ++told; });
        require(controller.loadDetailRowsPast(150), "one from further on is looked for longer");
        waitUntil([&] { return told > 0; }, "a page that fails says so");
        require(!controller.loadDetailRowsPast(150), "and ends it");
        catalog.longListFails = false;
        QObject::disconnect(changed);
    }

    Spool::LibraryListModel libraries;
    HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
    const std::vector<LibraryItem> homeLibraries {
        makeLibrary(QStringLiteral("shows-id"), QStringLiteral("Shows"), QStringLiteral("tvshows")),
        makeLibrary(QStringLiteral("single-show-id"), QStringLiteral("Single Show"), QStringLiteral("tvshows")),
        makeLibrary(QStringLiteral("photos-id"), QStringLiteral("Photos"), QStringLiteral("photos")),
    };
    home.refresh(homeLibraries);
    require(waitForHomeRows(home, 1000), "home latest rows did not finish loading");

    const QVariantList latestRows = home.latestLibraryRows();
    require(latestRows.size() == 3, "home did not expose one latest row for each supported library");
    auto *showItems
        = qobject_cast<MovieGridModel *>(latestRows.at(0).toMap().value(QStringLiteral("model")).value<QObject *>());
    auto *singleShowItems
        = qobject_cast<MovieGridModel *>(latestRows.at(1).toMap().value(QStringLiteral("model")).value<QObject *>());
    auto *photoItems
        = qobject_cast<MovieGridModel *>(latestRows.at(2).toMap().value(QStringLiteral("model")).value<QObject *>());
    require(showItems && showItems->rowCount() == 1, "home did not group latest episodes from one season");
    require(singleShowItems && singleShowItems->rowCount() == 1
            && singleShowItems->get(0).title == QStringLiteral("Series One"),
        "a single latest episode did not use its series title");
    require(photoItems && photoItems->rowCount() == 1 && photoItems->get(0).itemType == QStringLiteral("Photo"),
        "home did not expose an arbitrary-library latest item");
    require(
        showItems->get(0).id == QStringLiteral("series-1") && showItems->get(0).itemType == QStringLiteral("Series"),
        "grouped latest episodes did not navigate as their series");
    require(showItems->get(0).posterTag == QStringLiteral("series-primary-tag"),
        "grouped latest episodes did not use series primary artwork");
    require(!showItems->get(0).isPlayable(),
        "grouped latest episodes still exposed the representative episode as playable");
    require(showItems->get(0).title == QStringLiteral("Series One"),
        "grouped latest episodes did not use the series title");
    require(showItems->get(0).episodeLabel == QStringLiteral("S02 · E01-E145"),
        "grouped latest episodes did not expose the contiguous episode range");
    require(showItems->get(0).subtitle() == QStringLiteral("S02 · E01-E145"),
        "grouped latest show did not display its episode range");
    require(singleShowItems->get(0).id == QStringLiteral("series-1")
            && singleShowItems->get(0).itemType == QStringLiteral("Series") && !singleShowItems->get(0).isPlayable(),
        "a single latest episode did not navigate as its non-playable series");

    int latestStructureChanges = 0;
    QObject::connect(&home, &HomeModelController::latestLibraryRowsChanged,
        [&latestStructureChanges]() { ++latestStructureChanges; });
    MovieItem updatedShow = showItems->get(0);
    updatedShow.title = QStringLiteral("Updated episode");
    const QJsonObject updatedPayload {
        { QStringLiteral("latestRows"),
            QJsonArray {
                QJsonObject {
                    { QStringLiteral("order"), 0 },
                    { QStringLiteral("library"), Spool::metaToJson(homeLibraries[0]) },
                    { QStringLiteral("items"), QJsonArray { Spool::metaToJson(updatedShow) } },
                },
                QJsonObject {
                    { QStringLiteral("order"), 1 },
                    { QStringLiteral("library"), Spool::metaToJson(homeLibraries[1]) },
                    { QStringLiteral("items"), QJsonArray { Spool::metaToJson(singleShowItems->get(0)) } },
                },
                QJsonObject {
                    { QStringLiteral("order"), 2 },
                    { QStringLiteral("library"), Spool::metaToJson(homeLibraries[2]) },
                    { QStringLiteral("items"), QJsonArray { Spool::metaToJson(photoItems->get(0)) } },
                },
            } },
    };
    require(home.applyCachedPayload(updatedPayload), "home rejected an updated snapshot");
    const QVariantList updatedRows = home.latestLibraryRows();
    require(updatedRows.at(0).toMap().value(QStringLiteral("model")).value<QObject *>() == showItems,
        "home replaced a stable latest-row model");
    require(
        showItems->get(0).title == QStringLiteral("Updated episode"), "home did not update a stable latest-row model");
    require(latestStructureChanges == 0, "home emitted a row-structure change for content-only updates");

    TestCatalog changingCatalog;
    ItemStateLedger changingLedger;
    LibraryPrefetchController changingPrefetch(&changingCatalog, &changingLedger);
    HomeModelController changingHome(nullptr, &changingCatalog, &changingLedger, &changingPrefetch, libraries);
    const LibraryItem removedLibrary
        = makeLibrary(QStringLiteral("removed:movies"), QStringLiteral("Removed"), QStringLiteral("movies"));
    const LibraryItem retainedLibrary
        = makeLibrary(QStringLiteral("retained:movies"), QStringLiteral("Retained"), QStringLiteral("movies"));
    const auto makeHomeItem = [](const QString& id, const QString& title) {
        MovieItem item;
        item.id = id;
        item.title = title;
        item.itemType = QStringLiteral("Movie");
        return item;
    };
    const MovieItem removedItem = makeHomeItem(QStringLiteral("removed:film"), QStringLiteral("Removed film"));
    MovieItem retainedItem = makeHomeItem(QStringLiteral("retained:film"), QStringLiteral("Retained film"));
    changingCatalog.scopeKey = QStringLiteral("removed+retained");
    changingCatalog.resumeRows = { removedItem, retainedItem };
    changingCatalog.nextUpRows = { removedItem, retainedItem };
    changingCatalog.latestRows.insert(removedLibrary.id, { removedItem });
    changingCatalog.latestRows.insert(retainedLibrary.id, { retainedItem });
    changingHome.refresh({ removedLibrary, retainedLibrary });
    waitUntil([&] { return !changingHome.loading(); }, "initial multi-account homepage did not settle");
    require(changingHome.resumeItems()->get(0).id == removedItem.id
            && changingHome.nextUpItems()->get(0).id == removedItem.id && changingHome.latestLibraryRows().size() == 2,
        "initial homepage must expose both accounts before removing one");
    const auto retainAccount = [](const QString& id) { return id.startsWith(QStringLiteral("retained:")); };
    changingCatalog.scopeKey = QStringLiteral("retained");
    changingHome.invalidate(retainAccount);
    require(changingHome.resumeItems()->rowCount() == 1 && changingHome.resumeItems()->get(0).id == retainedItem.id
            && changingHome.nextUpItems()->rowCount() == 1 && changingHome.nextUpItems()->get(0).id == retainedItem.id
            && changingHome.latestLibraryRows().size() == 1
            && changingHome.latestLibraryRows().first().toMap().value(QStringLiteral("libraryId")).toString()
                == retainedLibrary.id,
        "account removal must immediately discard its home rows while preserving the remaining account");
    retainedItem.title = QStringLiteral("Refreshed retained film");
    changingCatalog.resumeRows = { retainedItem };
    changingCatalog.nextUpRows = { retainedItem };
    changingCatalog.latestRows.insert(retainedLibrary.id, { retainedItem });
    changingHome.refresh({ retainedLibrary });
    waitUntil([&] { return !changingHome.loading(); }, "remaining account homepage did not refresh");
    const auto retainedLatestModel = [&] {
        return qobject_cast<MovieGridModel *>(
            changingHome.latestLibraryRows().first().toMap().value(QStringLiteral("model")).value<QObject *>());
    };
    require(changingHome.resumeItems()->get(0).title == retainedItem.title
            && changingHome.nextUpItems()->get(0).title == retainedItem.title
            && retainedLatestModel()->get(0).title == retainedItem.title,
        "account removal must refresh remaining content even after the previous homepage finished loading");

    changingHome.invalidate();
    auto staleResume = std::make_shared<QPromise<std::vector<MovieItem>>>();
    staleResume->start();
    changingCatalog.pendingResume = staleResume;
    changingCatalog.scopeKey = QStringLiteral("removed+retained");
    changingHome.refresh({ removedLibrary, retainedLibrary });
    require(changingHome.loading(), "controlled old-account resume request must remain in flight");
    changingCatalog.scopeKey = QStringLiteral("retained");
    changingHome.invalidate(retainAccount);
    changingCatalog.pendingResume.reset();
    retainedItem.title = QStringLiteral("Newest retained film");
    changingCatalog.resumeRows = { retainedItem };
    changingCatalog.nextUpRows = { retainedItem };
    changingCatalog.latestRows.insert(retainedLibrary.id, { retainedItem });
    changingHome.refresh({ retainedLibrary });
    waitUntil([&] { return !changingHome.loading(); }, "replacement homepage did not settle");
    staleResume->addResult(std::vector<MovieItem> { removedItem });
    staleResume->finish();
    waitUntil([&] { return changingCatalog.completedHomeRequests == 1; }, "stale resume response did not complete");
    require(!changingHome.loading() && changingHome.resumeItems()->get(0).title == retainedItem.title
            && changingHome.nextUpItems()->get(0).title == retainedItem.title
            && changingHome.latestLibraryRows().size() == 1
            && retainedLatestModel()->get(0).title == retainedItem.title,
        "an old-account resume response must not overwrite the replacement homepage");

    changingHome.invalidate();
    auto staleLatest = std::make_shared<QPromise<std::vector<MovieItem>>>();
    staleLatest->start();
    changingCatalog.pendingLatest.insert(removedLibrary.id, staleLatest);
    changingCatalog.scopeKey = QStringLiteral("removed+retained");
    changingHome.refresh({ removedLibrary, retainedLibrary });
    require(changingHome.loading(), "controlled old-account latest request must remain in flight");
    changingCatalog.scopeKey = QStringLiteral("retained");
    changingHome.invalidate(retainAccount);
    changingCatalog.pendingLatest.clear();
    changingHome.refresh({ retainedLibrary });
    waitUntil([&] { return !changingHome.loading(); }, "replacement latest rows did not settle");
    staleLatest->addResult(std::vector<MovieItem> { removedItem });
    staleLatest->finish();
    waitUntil([&] { return changingCatalog.completedHomeRequests == 2; }, "stale latest response did not complete");
    require(changingHome.latestLibraryRows().size() == 1 && retainedLatestModel()->get(0).id == retainedItem.id
            && retainedLatestModel()->get(0).title == retainedItem.title,
        "a delayed latest response must not resurrect a removed account's library");

    TestCatalog playbackCatalog;
    ItemStateLedger playbackLedger;
    LibraryPrefetchController playbackPrefetch(&playbackCatalog, &playbackLedger);
    HomeModelController playbackHome(nullptr, &playbackCatalog, &playbackLedger, &playbackPrefetch, libraries);
    ContentModelController playbackContent(&playbackCatalog, &playbackLedger, &playbackPrefetch);
    Spool::BrowseSessionController playbackBrowse(&playbackLedger, &playbackPrefetch);
    Spool::UserItemStateController playbackState(nullptr, &playbackLedger);
    follow(playbackState, playbackHome, playbackContent);
    MovieItem completedEpisode;
    completedEpisode.id = QStringLiteral("account01:episode-1");
    completedEpisode.seriesId = QStringLiteral("account01:series-1");
    completedEpisode.itemType = QStringLiteral("Episode");
    completedEpisode.resumeTicks = 100'000'000;
    completedEpisode.runtimeTicks = 20'000'000'000;
    MovieItem successor = completedEpisode;
    successor.id = QStringLiteral("account01:episode-2");
    successor.resumeTicks = 0;
    playbackCatalog.resumeRows = { completedEpisode };
    playbackCatalog.nextUpRows = { completedEpisode };
    playbackHome.refresh(homeLibraries);
    waitUntil([&] { return !playbackHome.loading(); }, "initial playback home rows did not settle");
    playbackHome.invalidate();
    auto beforeCompletion = std::make_shared<QPromise<std::vector<MovieItem>>>();
    beforeCompletion->start();
    playbackCatalog.pendingResume = beforeCompletion;
    playbackHome.refresh(homeLibraries);
    playbackState.recordPlaybackStopped(
        completedEpisode, completedEpisode.id, completedEpisode.runtimeTicks, true, successor, 0);
    require(playbackHome.nextUpItems()->count() == 1 && playbackHome.nextUpItems()->get(0).id == successor.id
            && playbackHome.resumeItems()->count() == 0,
        "completion must immediately replace the episode with its successor and clear Continue Watching");
    beforeCompletion->addResult(std::vector<MovieItem> { completedEpisode });
    beforeCompletion->finish();
    waitUntil([&] { return !playbackHome.loading(); }, "pre-completion home request did not settle");
    require(playbackHome.nextUpItems()->count() == 1 && playbackHome.nextUpItems()->get(0).id == successor.id
            && playbackHome.resumeItems()->count() == 0,
        "a home response started before completion must preserve the successor, not resurrect the completed episode");

    require(playbackHome.nextUpItems()->get(0).id == successor.id,
        "the known successor must be visible before the server refresh");
    playbackCatalog.pendingResume.reset();
    playbackHome.refreshPlaybackRows();
    require(playbackHome.nextUpItems()->get(0).id == successor.id && playbackHome.resumeItems()->count() == 0,
        "an eventually consistent response must preserve the optimistic successor, not the completed episode");
    successor.title = QStringLiteral("Server refreshed successor");
    playbackCatalog.resumeRows = {};
    playbackCatalog.nextUpRows = { successor };
    playbackHome.refreshPlaybackRows();
    require(playbackHome.nextUpItems()->get(0).title == successor.title,
        "an already-loaded homepage must accept refreshed Next Up data from the server");

    playbackHome.invalidate();
    auto olderHome = std::make_shared<QPromise<std::vector<MovieItem>>>();
    olderHome->start();
    playbackCatalog.pendingResume = olderHome;
    playbackCatalog.nextUpRows = { completedEpisode };
    playbackHome.refresh(homeLibraries);
    playbackHome.advanceNextUp(completedEpisode, successor);
    playbackLedger.publish(completedEpisode.id, { .played = true }, true);
    playbackCatalog.pendingResume.reset();
    playbackCatalog.nextUpRows = { successor };
    playbackHome.refreshPlaybackRows();
    olderHome->addResult(std::vector<MovieItem> { completedEpisode });
    olderHome->finish();
    waitUntil([&] { return !playbackHome.loading(); }, "older full home refresh did not settle");
    require(playbackHome.nextUpItems()->get(0).id == successor.id,
        "an older full refresh cannot erase a successor already confirmed by the newer playback refresh");

    auto beforePartialStop = std::make_shared<QPromise<std::vector<MovieItem>>>();
    beforePartialStop->start();
    playbackCatalog.pendingResume = beforePartialStop;
    playbackHome.refreshPlaybackRows();
    playbackState.recordPlaybackStopped(successor, successor.id, 80'000'000, false, {}, 0);
    beforePartialStop->addResult(std::vector<MovieItem> {});
    beforePartialStop->finish();
    waitUntil([&] { return playbackCatalog.completedHomeRequests == 3; }, "old playback refresh did not settle");
    require(playbackHome.resumeItems()->get(0).id == successor.id
            && playbackHome.resumeItems()->get(0).resumeTicks == 80'000'000,
        "a refresh predating a partial stop cannot erase the newly recorded Continue Watching item");
    auto emptyAfterStop = std::make_shared<QPromise<std::vector<MovieItem>>>();
    emptyAfterStop->start();
    playbackCatalog.pendingResume = emptyAfterStop;
    playbackHome.refreshPlaybackRows();
    emptyAfterStop->addResult(std::vector<MovieItem> {});
    emptyAfterStop->finish();
    waitUntil([&] { return playbackCatalog.completedHomeRequests == 4; },
        "post-stop stale empty resume response did not settle");
    require(playbackHome.resumeItems()->count() == 1 && playbackHome.resumeItems()->get(0).id == successor.id
            && playbackHome.resumeItems()->get(0).resumeTicks == 80'000'000,
        "a new refresh with an empty stale server list must retain authoritative local partial progress");
    playbackState.recordPlaybackStopped(successor, successor.id, successor.runtimeTicks, true, {}, 0);
    require(playbackHome.resumeItems()->count() == 0, "completion must remove the retained local resume row");
    MovieItem staleResumedSuccessor = successor;
    staleResumedSuccessor.resumeTicks = 80'000'000;
    auto staleAfterCompletion = std::make_shared<QPromise<std::vector<MovieItem>>>();
    staleAfterCompletion->start();
    playbackCatalog.pendingResume = staleAfterCompletion;
    playbackHome.refreshPlaybackRows();
    staleAfterCompletion->addResult(std::vector<MovieItem> { staleResumedSuccessor });
    staleAfterCompletion->finish();
    waitUntil([&] { return playbackCatalog.completedHomeRequests == 5; },
        "post-completion stale resume response did not settle");
    require(playbackHome.resumeItems()->count() == 0,
        "an explicit completion must prevent retained local rows or stale server progress from resurrecting the "
        "episode");

    const LibraryItem progressLibrary
        = makeLibrary(QStringLiteral("progress-library"), QStringLiteral("Progress library"), QStringLiteral("movies"));
    const QString progressCacheKey = Spool::libraryCacheKey(progressLibrary);
    auto staleLatestProgress = std::make_shared<QPromise<std::vector<MovieItem>>>();
    staleLatestProgress->start();
    playbackCatalog.pendingResume.reset();
    playbackCatalog.pendingLatest.insert(progressLibrary.id, staleLatestProgress);
    playbackHome.invalidate();
    playbackHome.refresh({ progressLibrary });
    PagedMovieItems cachedProgress;
    cachedProgress.items = { successor };
    cachedProgress.totalRecordCount = 1;
    playbackPrefetch.storePage(progressCacheKey, cachedProgress);
    playbackState.recordPlaybackStopped(successor, successor.id, 140'000'000, false, {}, 0);
    staleLatestProgress->addResult(std::vector<MovieItem> { successor });
    staleLatestProgress->finish();
    waitUntil([&] { return !playbackHome.loading(); }, "delayed latest progress rows did not settle");
    require(playbackHome.latestLibraryRows().size() == 1, "stale latest response did not expose its real row");
    auto *progressRows = qobject_cast<MovieGridModel *>(
        playbackHome.latestLibraryRows().front().toMap().value(QStringLiteral("model")).value<QObject *>());
    require(progressRows && progressRows->get(0).resumeTicks == 140'000'000,
        "a delayed latest row must not revert the newer stopped position");
    require(playbackBrowse.applyCachedPage(progressCacheKey) == 1
            && playbackBrowse.items()->get(0).resumeTicks == 140'000'000,
        "hydrating cached browse rows must use the newer stopped position");
    playbackState.keep(successor.id, { .played = true });
    playbackState.keep(successor.id, { .played = false });
    require(playbackBrowse.applyCachedPage(progressCacheKey) == 1 && !playbackBrowse.items()->get(0).played
            && playbackBrowse.items()->get(0).resumeTicks == 0,
        "marking an episode unwatched must clear cached progress without marking it played");
    playbackState.keep(successor.id, { .favorite = true });
    require(playbackBrowse.applyCachedPage(progressCacheKey) == 1 && playbackBrowse.items()->get(0).favorite,
        "a favourite set since a page was fetched shows when that page opens");
    cachedProgress.items.front().resumeTicks = 160'000'000;
    playbackPrefetch.storePage(progressCacheKey, cachedProgress);
    playbackLedger.publish(successor.id, {}, false);
    require(playbackBrowse.applyCachedPage(progressCacheKey) == 1
            && playbackBrowse.items()->get(0).resumeTicks == 160'000'000,
        "without local precedence the new server state counts");

    // Multi-episode watched marking (coveredItemIds), HomeModelController latest range,
    // resume dedupe, and ContentModelController detail enrichment.
    {
        class RecordingStateSink final : public Spool::UserItemStateSink {
        public:
            QList<std::pair<QString, bool>> playedWrites;
            QStringList clearedProgress;
            QSet<QString> failPlayedIds;
            std::string playedFailure = "simulated_played_failure";
            bool signedIn() const override
            {
                return true;
            }
            QCoro::Task<void> setItemFavorite(QString, bool) override
            {
                co_return;
            }
            QCoro::Task<void> setItemPlayed(QString itemId, bool played, qint64) override
            {
                playedWrites.append({ itemId, played });
                if (failPlayedIds.contains(itemId))
                    throw std::runtime_error(playedFailure);
                co_return;
            }
            QCoro::Task<void> setItemPlaybackPosition(QString itemId, qint64) override
            {
                clearedProgress.append(std::move(itemId));
                co_return;
            }
        };

        RecordingStateSink sink;
        TestCatalog multiCatalog;
        ItemStateLedger multiLedger;
        LibraryPrefetchController multiPrefetch(&multiCatalog, &multiLedger);
        Spool::LibraryListModel multiLibraries;
        ContentModelController multiContent(&multiCatalog, &multiLedger, &multiPrefetch);
        HomeModelController multiHome(nullptr, &multiCatalog, &multiLedger, &multiPrefetch, multiLibraries);
        Spool::UserItemStateController multiState(&sink, &multiLedger);
        follow(multiState, multiHome, multiContent);

        MovieItem ep1;
        ep1.id = QStringLiteral("plex:101");
        ep1.itemType = QStringLiteral("Episode");
        ep1.seriesId = QStringLiteral("plex:show");
        ep1.seasonId = QStringLiteral("plex:season-1");
        ep1.seriesName = QStringLiteral("Split Show");
        ep1.seasonNumber = 1;
        ep1.episodeNumber = 1;
        ep1.episodeNumberEnd = 2;
        ep1.title = QStringLiteral("Part One / Part Two");
        ep1.mediaFileId = QStringLiteral("plex:file:shared-1-2");
        ep1.coveredItemIds = { QStringLiteral("plex:101"), QStringLiteral("plex:102") };
        ep1.runtimeTicks = 2'700'000'000;

        MovieItem ep3 = ep1;
        ep3.id = QStringLiteral("plex:103");
        ep3.episodeNumber = 3;
        ep3.episodeNumberEnd = 0;
        ep3.title = QStringLiteral("Aftermath");
        ep3.mediaFileId = QStringLiteral("plex:file:ep3");
        ep3.coveredItemIds.clear();

        // Detail enrichment when opened from a single uncollapsed item ID (e.g. On Deck).
        multiCatalog.episodeRows = std::vector<MovieItem> { ep1, ep3 };
        multiContent.loadItemDetail(QStringLiteral("plex:102"));
        waitUntil([&] { return !multiContent.detailItemBusy(); }, "single detail item did not load");
        multiContent.loadDetailRows(QStringLiteral("plex:102"), QStringLiteral("Episode"), ep1.seriesId, ep1.seasonId);
        waitUntil([&] { return !multiContent.detailRowsBusy(); }, "multi-episode detail rows did not load");
        require(multiContent.detailContextInitialIndex() == 0 && multiContent.detailItem().episodeNumber == 1
                && multiContent.detailItem().episodeNumberEnd == 2
                && multiContent.detailItem().coveredItemIds == ep1.coveredItemIds
                && multiContent.detailItem().title == QStringLiteral("Part One / Part Two"),
            "season rows must enrich a single split detail item with its collapsed range and covered IDs");

        // Finishing playback marks EVERY covered episode ID watched locally and on the server.
        multiState.recordPlaybackStopped(ep1, ep1.id, ep1.runtimeTicks, true, ep3, 42);
        require(multiContent.detailSeasons()->get(0).played, "completion marks collapsed episode row played locally");
        multiState.persistPlaybackWatched(ep1.id, 42);
        waitUntil([&] { return sink.playedWrites.size() == 2; }, "watched persistence did not mark all covered IDs");
        require(sink.playedWrites[0] == std::pair(QStringLiteral("plex:101"), true)
                && sink.playedWrites[1] == std::pair(QStringLiteral("plex:102"), true),
            "watched persistence must send setItemPlayed for every covered episode ID");

        // Manual toggle with coveredItemIds also fans out to every covered episode ID.
        sink.playedWrites.clear();
        multiState.setPlayed(ep1.id, false, ep1.coveredItemIds);
        waitUntil([&] { return sink.playedWrites.size() == 2; }, "manual unwatched toggle did not fan out");
        require(sink.playedWrites[0] == std::pair(QStringLiteral("plex:101"), false)
                && sink.playedWrites[1] == std::pair(QStringLiteral("plex:102"), false),
            "manual setPlayed must write every covered episode ID");
        require(!multiContent.detailSeasons()->get(0).played && !multiContent.detailItem().played,
            "manual unwatched toggle clears local played state on the collapsed row");

        // Partial fan-out failure (manual setPlayed): one write succeeds, one fails -> row must stay unplayed.
        int stateErrors = 0;
        QObject::connect(&multiState, &Spool::UserItemStateController::errorOccurred, &multiState,
            [&](const QString&) { ++stateErrors; });
        sink.playedWrites.clear();
        sink.failPlayedIds = { QStringLiteral("plex:102") };
        multiState.setPlayed(ep1.id, true, ep1.coveredItemIds);
        waitUntil([&] { return sink.playedWrites.size() == 2 && stateErrors == 1; },
            "manual partial watched failure did not settle");
        require(!multiContent.detailSeasons()->get(0).played && !multiContent.detailItem().played,
            "partial manual watched fan-out failure must not claim the whole file is watched");

        // Partial fan-out failure (playback completion). Nobody marked anything, so one that may pass is kept to be
        // told later, without a word, and the file stays watched here.
        sink.playedWrites.clear();
        QStringList kept;
        QStringList taken;
        QObject::connect(&multiState, &Spool::UserItemStateController::playUnsent, &multiState,
            [&](const Spool::PastPlay& play) { kept.append(play.itemId); });
        QObject::connect(&multiState, &Spool::UserItemStateController::playSuperseded, &multiState,
            [&](const QString& id) { taken.append(id); });
        multiState.recordPlaybackStopped(ep1, ep1.id, ep1.runtimeTicks, true, ep3, 54);
        multiState.persistPlaybackWatched(ep1.id, 54);
        waitUntil([&] { return sink.playedWrites.size() == 2 && !multiState.writesPending(); },
            "playback completion partial watched failure did not settle");
        require(stateErrors == 1 && multiContent.detailSeasons()->get(0).played && multiContent.detailItem().played,
            "a watched mark that failed for now claims no error and stays");
        require(
            kept == QStringList { QStringLiteral("plex:102") } && taken == QStringList { QStringLiteral("plex:101") },
            "the item that failed is still to be told, the other is not");

        // One that will not pass rolls the optimistic mark back and says so.
        sink.playedFailure = "http_403";
        sink.playedWrites.clear();
        multiState.recordPlaybackStopped(ep1, ep1.id, ep1.runtimeTicks, true, ep3, 55);
        require(multiContent.detailSeasons()->get(0).played && multiContent.detailItem().played,
            "playback completion sets optimistic watched state before persistence completes");
        multiState.persistPlaybackWatched(ep1.id, 55);
        waitUntil([&] { return sink.playedWrites.size() == 2 && stateErrors == 2; },
            "playback completion partial watched failure did not settle");
        require(!multiContent.detailSeasons()->get(0).played && !multiContent.detailItem().played,
            "partial playback-completion watched failure must roll back local watched state");
        sink.failPlayedIds.clear();

        // Home latest grouping treats [E01-E02, E03] as contiguous E01-E03.
        const LibraryItem showLib
            = makeLibrary(QStringLiteral("tv-multi"), QStringLiteral("Shows"), QStringLiteral("tvshows"));
        multiCatalog.latestRows.insert(showLib.id, { ep1, ep3 });
        multiHome.refresh({ showLib });
        waitUntil([&] { return !multiHome.loading(); }, "multi-episode latest rows did not settle");
        auto *groupedShows = qobject_cast<MovieGridModel *>(
            multiHome.latestLibraryRows().front().toMap().value(QStringLiteral("model")).value<QObject *>());
        require(groupedShows && groupedShows->rowCount() == 1
                && groupedShows->get(0).episodeLabel == QStringLiteral("S01 · E01-E03"),
            "home latest grouping must expand episodeNumberEnd when building contiguous ranges");

        // Resume upsert deduplicates split items sharing the same mediaFileId.
        MovieItem sibling = ep1;
        sibling.id = QStringLiteral("plex:102");
        sibling.coveredItemIds.clear();
        multiHome.upsertResumeItem(sibling, 600'000'000);
        multiHome.upsertResumeItem(ep1, 900'000'000);
        require(multiHome.resumeItems()->count() == 1 && multiHome.resumeItems()->get(0).id == ep1.id
                && multiHome.resumeItems()->get(0).resumeTicks == 900'000'000,
            "resume shelf must deduplicate split episode items sharing mediaFileId");
    }

    aStoppedBookIsContinued();
    sourceChangesReplaceLocalState();
    changesDuringDetailLoad();
    splitRefresh(true);
    splitRefresh(false);

    {
        // Unwatching an episode updates a loaded Home series card at once, and a
        // later source read replaces the local estimate with the server's count.
        struct SimpleStateSink final : Spool::UserItemStateSink {
            bool signedIn() const override
            {
                return true;
            }
            QCoro::Task<void> setItemFavorite(QString, bool) override
            {
                co_return;
            }
            QCoro::Task<void> setItemPlayed(QString, bool, qint64) override
            {
                co_return;
            }
            QCoro::Task<void> setItemPlaybackPosition(QString, qint64) override
            {
                co_return;
            }
        };
        TestCatalog catalog;
        ItemStateLedger ledger;
        LibraryPrefetchController prefetch(&catalog, &ledger);
        Spool::LibraryListModel libraries;
        HomeModelController home(nullptr, &catalog, &ledger, &prefetch, libraries);
        ContentModelController content(&catalog, &ledger, &prefetch);
        SimpleStateSink sink;
        Spool::UserItemStateController state(&sink, &ledger, &catalog);
        follow(state, home, content);

        MovieItem show;
        show.id = QStringLiteral("acct:series-1");
        show.title = QStringLiteral("Northern Line");
        show.itemType = QStringLiteral("Series");
        show.recursiveItemCount = 12;
        show.unplayedCount = 0;
        show.played = true;

        MovieItem ep;
        ep.id = QStringLiteral("acct:ep-1");
        ep.title = QStringLiteral("Pilot");
        ep.itemType = QStringLiteral("Episode");
        ep.seriesId = show.id;
        ep.seasonId = QStringLiteral("acct:season-1");
        ep.played = true;

        const LibraryItem tvLib
            = makeLibrary(QStringLiteral("acct:tv"), QStringLiteral("TV Shows"), QStringLiteral("tvshows"));
        catalog.latestRows.insert(tvLib.id, { show });
        catalog.current.insert(ep.id, ep);
        home.refresh({ tvLib });
        waitUntil([&] { return !home.loading(); }, "Home TV row loaded");
        content.loadItemDetail(ep.id);
        waitUntil([&] { return !content.detailItemBusy(); }, "episode details loaded");

        auto *latestShows = qobject_cast<MovieGridModel *>(
            home.latestLibraryRows().front().toMap().value(QStringLiteral("model")).value<QObject *>());
        require(latestShows && latestShows->rowCount() == 1 && latestShows->get(0).played
                && latestShows->get(0).unplayedCount == 0,
            "Home latest row starts with a watched series");

        MovieItem serverShow = show;
        serverShow.played = false;
        serverShow.unplayedCount = 3;
        MovieItem serverEp = ep;
        serverEp.played = false;
        catalog.current.insert(show.id, serverShow);
        catalog.current.insert(ep.id, serverEp);

        state.setPlayed(ep.id, false);
        waitUntil([&] { return !state.writesPending(); }, "episode unwatch write accepted");
        require(!latestShows->get(0).played && latestShows->get(0).unplayedCount == 1,
            "unwatching an episode immediately clears the Home series tick and increments its count");

        // After settle, UserItemStateController reads the loaded parent series from the source.
        waitUntil([&] { return latestShows->get(0).unplayedCount == 3; },
            "post-settle source read replaces the local estimate with the server's count", 4000);

        // Marking a whole 3-season 40-episode series unwatched leaves count unknown locally,
        // then post-settle refresh brings the server's 40 episodes.
        serverShow.recursiveItemCount = 3;
        serverShow.unplayedCount = 40;
        serverShow.played = false;
        catalog.current.insert(show.id, serverShow);
        state.setPlayed(show.id, true);
        waitUntil([&] { return !state.writesPending(); }, "series watched write accepted");
        require(latestShows->get(0).played && latestShows->get(0).unplayedCount == 0,
            "marking series watched sets count to 0");
        state.setPlayed(show.id, false);
        waitUntil([&] { return !state.writesPending(); }, "series unwatched write accepted");
        require(!latestShows->get(0).played && latestShows->get(0).unplayedCount == -1,
            "marking a 3-season series unwatched leaves count unknown until the server answers");
        waitUntil([&] { return latestShows->get(0).unplayedCount == 40; },
            "post-settle source read delivers the server's 40-episode count", 4000);
    }

    return EXIT_SUCCESS;
}
