#include "app/BrowseSessionController.h"
#include "app/LibraryPrefetchController.h"
#include "app/LibraryQuery.h"
#include "provider/ItemStateLedger.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QJsonDocument>
#include <QSettings>
#include <QTemporaryDir>

#include <cstdlib>
#include <utility>

using Spool::BrowseKind;
using Spool::BrowseSessionController;
using Spool::LibraryItem;
using Spool::MediaSourceInfo;
using Spool::MediaStreamInfo;
using Spool::MovieItem;
using Spool::PagedMovieItems;

namespace {

using SpoolTests::require;

void requireBrowse(const BrowseSessionController& session, BrowseKind kind, const QString& id, const QString& name,
    const char *message)
{
    const auto descriptor = session.descriptor();
    require(descriptor.kind == kind, message);
    require(descriptor.id == id, message);
    require(descriptor.name == name, message);
}

MovieItem item(QString id, QString title, QString type)
{
    MovieItem result;
    result.id = std::move(id);
    result.title = std::move(title);
    result.itemType = std::move(type);
    return result;
}

} // namespace

SPOOL_TEST_MAIN("browse-session-controller")
{
    QTemporaryDir settingsDir;
    require(settingsDir.isValid(), "temporary settings directory");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());
    QSettings().clear();
    Spool::ItemStateLedger sessionLedger;
    BrowseSessionController session(&sessionLedger, nullptr);

    LibraryItem library;
    library.id = QStringLiteral("lib");
    library.name = QStringLiteral("Movies");
    library.collectionType = QStringLiteral("movies");
    const QString account = QStringLiteral("test:account/opaque");
    session.enterLibrary(library, account);
    requireBrowse(
        session, BrowseKind::Library, QStringLiteral("lib"), QStringLiteral("Movies"), "library descriptor set");
    require(session.libraryId() == QStringLiteral("lib"), "library id set");
    require(session.query().value(QStringLiteral("sortBy")).toString() == QStringLiteral("SortName"),
        "default library query used");

    QVariantMap dateQuery { { QStringLiteral("sortBy"), QStringLiteral("DateCreated") } };
    require(session.setQuery(dateQuery), "query changed");
    require(QSettings().value(Spool::libraryViewSettingsKey(account, library.id)).toMap().value("version") == 1
            && !session.query().contains("version"),
        "a saved view carries a version of its own");
    session.enterLibrary(library, account);
    require(session.query().value(QStringLiteral("sortBy")).toString() == QStringLiteral("DateCreated"),
        "library query retained by library id");

    int reloads = 0;
    QObject::connect(&session, &BrowseSessionController::reloadRequested, [&reloads]() { ++reloads; });
    session.setSort(QStringLiteral("DateCreated"), QStringLiteral("Descending"));
    require(session.query().value(QStringLiteral("sortOrder")) == QStringLiteral("Descending"), "sort mutated");
    session.setQueryListValue(QStringLiteral("genres"), QStringLiteral("Drama"), true);
    require(session.query().value(QStringLiteral("genres")).toStringList() == QStringList { QStringLiteral("Drama") },
        "list filter added");
    session.setQueryValue(QStringLiteral("isHd"), true);
    require(session.query().value(QStringLiteral("isHd")).toBool(), "bool filter added");
    session.setQueryValue(QStringLiteral("isHd"), {});
    require(!session.query().contains(QStringLiteral("isHd")), "nullable filter removed");
    Spool::ItemStateLedger restoredLedger;
    BrowseSessionController restored(&restoredLedger, nullptr);
    restored.enterLibrary(library, account);
    require(restored.query().value(QStringLiteral("sortBy")) == QStringLiteral("DateCreated"),
        "sort restored after reopening");
    require(restored.query().value(QStringLiteral("sortOrder")) == QStringLiteral("Descending"),
        "sort direction restored after reopening");
    require(restored.query().value(QStringLiteral("genres")).toStringList() == QStringList { QStringLiteral("Drama") },
        "filters restored after reopening");
    session.clearFilters();
    require(session.query().size() == 2 && session.query().contains(QStringLiteral("sortBy"))
            && session.query().contains(QStringLiteral("sortOrder")),
        "clear filters preserves sort");
    require(reloads == 5, "each query mutation requests one reload");

    LibraryItem opaque = library;
    opaque.id = QStringLiteral("Account:lib::/nested//Movies?cut=A");
    LibraryItem similar = library;
    similar.id = QStringLiteral("Account:lib::/nested/Movies?cut=A");
    session.enterLibrary(opaque, account);
    session.setSort(QStringLiteral("CommunityRating"), QStringLiteral("Descending"));
    session.setQueryValue(QStringLiteral("watched"), QStringLiteral("watched"));
    session.setQueryValue(QStringLiteral("watched"), QStringLiteral("unwatched"));
    session.setQueryListValue(QStringLiteral("genres"), QStringLiteral("Drama, special"), true);
    session.setYearRange(2009, 2000);
    session.setQueryValue(QStringLiteral("minRating"), 7.5);
    const auto savedView = session.query();
    require(
        session.filterActiveCount() == 4 && savedView.value(QStringLiteral("watched")) == QStringLiteral("unwatched"),
        "one watched state and one range compose with other filters");
    restored.enterLibrary(similar, account);
    require(restored.query() == Spool::defaultLibraryQuery(similar), "QSettings path aliases must not share views");
    restored.enterLibrary(opaque, QStringLiteral("test:account//opaque"));
    require(restored.query() == Spool::defaultLibraryQuery(opaque),
        "same library suffix in another account is independent");
    restored.enterLibrary(opaque, account);
    require(restored.query() == savedView, "the complete opaque account and library ID restores its view");
    restored.clearFilters();
    require(restored.filterActiveCount() == 0
            && restored.query().value(QStringLiteral("sortOrder")) == QStringLiteral("Descending"),
        "clear all preserves saved sort direction");
    session.enterLibrary(opaque, account);
    require(session.query() == restored.query(), "clear all survives reopen");
    QSettings().setValue(Spool::libraryViewSettingsKey(account, similar.id),
        QVariantMap { { QStringLiteral("sortBy"), QStringLiteral("unknown") }, { QStringLiteral("minRating"), 25 },
            { QStringLiteral("yearFrom"), QStringLiteral("not a year") } });
    restored.enterLibrary(similar, account);
    require(restored.query().value(QStringLiteral("minRating")).toDouble() == 10.0
            && !restored.query().contains(QStringLiteral("yearFrom")),
        "persisted data is validated on read");

    const auto otherView = Spool::libraryViewSettingsKey("test:account//opaque", opaque.id);
    QSettings().setValue(otherView, savedView);
    QSettings().remove(Spool::libraryViewSettingsGroup(account));
    require(!QSettings().contains(Spool::libraryViewSettingsKey(account, opaque.id))
            && !QSettings().contains(Spool::libraryViewSettingsKey(account, similar.id))
            && QSettings().contains(otherView),
        "all views of only the removed account are forgotten");

    const auto pair = QJsonDocument::fromVariant(QVariantList { account, opaque.id }).toJson(QJsonDocument::Compact);
    const auto previous = QStringLiteral("browse/libraryViews/v1/")
        + QString::fromLatin1(QCryptographicHash::hash(pair, QCryptographicHash::Sha256).toHex());
    const auto current = Spool::libraryViewSettingsKey(account, opaque.id);
    QSettings().setValue(previous, savedView);
    restored.enterLibrary(opaque, account);
    require(restored.query() == savedView && QSettings().value(current).toMap() == savedView
            && !QSettings().contains(previous),
        "opening an existing library moves its complete sort and filter choices to the account key");
    QSettings().setValue(previous, Spool::defaultLibraryQuery(opaque));
    restored.enterLibrary(opaque, account);
    require(restored.query() == savedView, "a previous view never overrides a current one");

    const MovieItem series = item(QStringLiteral("series"), QStringLiteral("Show"), QStringLiteral("Series"));
    require(!session.enterItem(series), "series detail is not represented as a generic browse page");

    session.enterNamedCollection(QStringLiteral("genre"), QStringLiteral("Drama"));
    require(session.descriptor().kind == BrowseKind::Genre, "genre descriptor set");
    session.enterNamedCollection(QStringLiteral("genre"), QStringLiteral("Post-Rock"), QStringLiteral("music"));
    require(session.descriptor().kind == BrowseKind::Genre
            && session.descriptor().collectionType == QStringLiteral("music")
            && session.libraryCollectionType() == QStringLiteral("music"),
        "music genre retains its collection type");
    session.enterNamedCollection(QStringLiteral("studio"), QStringLiteral("Studio"));
    require(session.descriptor().kind == BrowseKind::Studio, "studio descriptor set");

    require(session.enterItem(item(QStringLiteral("playlist"), QStringLiteral("Queue"), QStringLiteral("Playlist"))),
        "playlist accepted as browse item");
    requireBrowse(
        session, BrowseKind::Playlist, QStringLiteral("playlist"), QStringLiteral("Queue"), "playlist descriptor set");
    require(session.enterItem(item(QStringLiteral("box"), QStringLiteral("Collection"), QStringLiteral("BoxSet"))),
        "box set accepted as browse item");
    requireBrowse(
        session, BrowseKind::BoxSet, QStringLiteral("box"), QStringLiteral("Collection"), "box set descriptor set");
    require(session.enterItem(item(QStringLiteral("folder"), QStringLiteral("Folder"), QStringLiteral("Folder"))),
        "folder accepted as browse item");
    requireBrowse(session, BrowseKind::FolderChildren, QStringLiteral("folder"), QStringLiteral("Folder"),
        "folder descriptor set");

    PagedMovieItems page;
    page.items = { item(QStringLiteral("movie"), QStringLiteral("Movie"), QStringLiteral("Movie")) };
    page.totalRecordCount = 3;
    page.startIndex = 0;
    page.limit = 1;
    page.nextCursor = QStringLiteral("opaque:first");
    page.exhausted = false;
    session.setPage(page, QStringLiteral("cache"), false);
    require(session.items()->count() == 1, "page stored one item");
    require(session.hasMore(), "page tracks remaining items");
    require(session.nextStartIndex() == 1, "next start index updated");
    int moreRequests = 0;
    QObject::connect(&session, &BrowseSessionController::moreItemsRequested, [&moreRequests]() { ++moreRequests; });
    session.prefetchVisibleRange(0, 0);
    require(moreRequests == 1, "showing the first page prefetches the second page");
    session.setLoadingMore(true);
    session.prefetchNextPage();
    session.prefetchVisibleRange(0, 0);
    require(moreRequests == 1, "active page request is not duplicated");
    session.setLoadingMore(false);

    PagedMovieItems secondPage;
    secondPage.items = { item(QStringLiteral("movie-2"), QStringLiteral("Movie 2"), QStringLiteral("Movie")) };
    secondPage.totalRecordCount = 3;
    secondPage.startIndex = 1;
    secondPage.limit = 1;
    secondPage.nextCursor = QStringLiteral("opaque:second");
    secondPage.exhausted = false;
    session.setPage(secondPage, QStringLiteral("cache"), true);
    require(session.items()->count() == 2, "second page appended its item");
    require(session.nextStartIndex() == 2, "second page advanced the next start index");
    require(session.hasMore(), "second page retained the remaining-page state");
    session.prefetchVisibleRange(0, 0);
    require(moreRequests == 2, "third page is requested before entering the second page");
    session.setLoadingMore(true);
    session.prefetchVisibleRange(1, 1);
    require(moreRequests == 2, "rolling prefetch does not duplicate an active third-page request");
    session.setLoadingMore(false);

    PagedMovieItems finalPage;
    finalPage.items = { item(QStringLiteral("movie-3"), QStringLiteral("Movie 3"), QStringLiteral("Movie")) };
    finalPage.totalRecordCount = 3;
    finalPage.startIndex = 2;
    finalPage.limit = 1;
    session.setPage(finalPage, QStringLiteral("cache"), true);
    require(session.items()->count() == 3, "final page appended its item");
    require(session.nextStartIndex() == 3, "final page advanced to the server total");
    require(!session.hasMore(), "final page stopped pagination");
    session.prefetchNextPage();
    require(moreRequests == 2, "hold prefetch stops after the final page");

    PagedMovieItems largeFirstPage;
    largeFirstPage.totalRecordCount = 300;
    largeFirstPage.startIndex = 0;
    largeFirstPage.limit = 100;
    largeFirstPage.nextCursor = QStringLiteral("opaque:100");
    largeFirstPage.exhausted = false;
    PagedMovieItems largeSecondPage = largeFirstPage;
    largeSecondPage.startIndex = 100;
    largeSecondPage.nextCursor = QStringLiteral("opaque:200");
    for (int index = 0; index < 100; ++index) {
        largeFirstPage.items.push_back(
            item(QStringLiteral("large-%1").arg(index), QStringLiteral("Movie"), QStringLiteral("Movie")));
        largeSecondPage.items.push_back(
            item(QStringLiteral("large-%1").arg(index + 100), QStringLiteral("Movie"), QStringLiteral("Movie")));
    }
    session.setPage(largeFirstPage, QStringLiteral("large-cache"), false);
    session.setPage(largeSecondPage, QStringLiteral("large-cache"), true);
    require(session.items()->count() == 200, "large second page appended without replacing loaded rows");
    session.prefetchPageForIndex(49);
    require(moreRequests == 2, "pagination waits until the configured headroom boundary");
    session.prefetchPageForIndex(50);
    require(moreRequests == 3, "pagination starts with one and a half pages of headroom");
    session.setLoadingMore(true);
    session.prefetchPageForIndex(150);
    require(moreRequests == 3, "continuous page checks do not duplicate the active request");
    session.setLoadingMore(false);
    MovieItem metadataItem = item(QStringLiteral("metadata"), QStringLiteral("Metadata"), QStringLiteral("Movie"));
    MediaStreamInfo undefinedAudio;
    undefinedAudio.type = QStringLiteral("Audio");
    undefinedAudio.language = QStringLiteral("und");
    undefinedAudio.channels = 8;
    undefinedAudio.isDefault = true;
    MediaSourceInfo metadataSource;
    metadataSource.streams = { undefinedAudio };
    metadataItem.mediaSources = { metadataSource };
    PagedMovieItems metadataPage;
    metadataPage.items = { metadataItem };
    metadataPage.totalRecordCount = 1;
    session.setPage(metadataPage, QStringLiteral("metadata-cache"), false);
    require(session.mediaInfoFor(0, {}).value(QStringLiteral("audio")).toString() == QStringLiteral("7.1"),
        "undefined audio language omitted while channel layout remains");

    page.limit = 100;
    page.totalRecordCount = 0;
    session.setPage(page, QStringLiteral("sparse"), false);
    require(session.hasMore() && session.nextCursor() == page.nextCursor, "short pages retain opaque continuation");
    PagedMovieItems empty;
    empty.startIndex = 1;
    empty.limit = 100;
    empty.exhausted = false;
    empty.nextCursor = QStringLiteral("opaque:empty");
    session.setPage(empty, QStringLiteral("sparse"), true);
    require(session.rowCount() == 1 && session.nextStartIndex() == 1 && session.hasMore(),
        "empty advancing pages do not end a listing");
    const auto rejects = [&](PagedMovieItems invalid) {
        try {
            session.setPage(invalid, QStringLiteral("sparse"), true);
        } catch (const std::exception& error) {
            return QByteArray(error.what()) == "invalid_pagination";
        }
        return false;
    };
    require(rejects(page), "any previously seen continuation is rejected, not only the previous one");
    bool stopped = false;
    for (int i = 0; i < 10 && !stopped; ++i) {
        empty.nextCursor = QString::number(i);
        stopped = rejects(empty);
    }
    require(stopped && !session.hasMore(), "fresh cursors cannot keep an empty listing loading forever");
    empty.nextCursor.reset();
    require(rejects(empty), "a nonterminal page must provide a cursor");
    session.setPage(page, QStringLiteral("sparse"), false);
    session.setQueryValue(QStringLiteral("isHd"), true);
    require(!session.nextCursor() && !session.hasMore(), "filter changes discard old continuation");
    session.setPage(page, QStringLiteral("sparse"), false);
    session.setSort(QStringLiteral("SortName"), QStringLiteral("Descending"));
    require(!session.nextCursor(), "sort changes discard old continuation");
    session.setPage(page, QStringLiteral("sparse"), false);
    session.enterLibrary(library, {});
    require(!session.nextCursor(), "descriptor or account changes discard old continuation");
    session.setPage(page, QStringLiteral("sparse"), false);
    finalPage.totalRecordCount = 1000;
    session.setPage(finalPage, QStringLiteral("sparse"), true);
    require(!session.hasMore() && !session.nextCursor(), "exhaustion overrides stale server totals");

    Spool::ItemStateLedger ledger;
    Spool::LibraryPrefetchController cache(nullptr, &ledger);
    cache.storePage(QStringLiteral("cached"), page);
    BrowseSessionController warm(&ledger, &cache);
    require(
        warm.applyCachedPage(QStringLiteral("cached")) == 1 && warm.nextCursor() == page.nextCursor && warm.hasMore(),
        "warm cache restores short-page continuation instead of inferring exhaustion from row count");
    PagedMovieItems inconsistent;
    inconsistent.totalRecordCount = 300;
    warm.enterLibrary(library, account);
    for (bool seekable : { false, true }) {
        inconsistent.seekable = seekable;
        cache.storePage("cached", inconsistent);
        bool rejected = false;
        try {
            warm.setPage(inconsistent, "cached", false);
        } catch (const std::exception& error) {
            rejected = QByteArray(error.what()) == "invalid_pagination";
        }
        require(rejected && warm.rowCount() == 1 && cache.cachedPage("cached")->items.size() == 1,
            "an empty first page contradicting its total fails without replacing visible or cached rows");
    }
    inconsistent.seekable = false;
    inconsistent.exhausted = false;
    inconsistent.nextCursor = "later";
    warm.setPage(inconsistent, "elsewhere", false);
    require(warm.rowCount() == 0 && warm.hasMore(), "an empty first page may continue on its cursor");
    warm.setPage({}, "cached", false);
    cache.storePage("cached", {});
    require(warm.rowCount() == 0 && cache.cachedPage("cached")->items.empty(),
        "a confirmed empty library clears both the grid and its cache");

    // One file split into two episode items, the second on the next page.
    // The rows join; offsets keep counting provider items, so a provider
    // paged by offset is not asked for (and does not repeat) a shown row.
    const auto episode = [](const QString& id, int number, const QString& file) {
        MovieItem result = item(id, QStringLiteral("Episode %1").arg(number), QStringLiteral("Episode"));
        result.seriesId = QStringLiteral("series");
        result.seasonNumber = 1;
        result.episodeNumber = number;
        result.mediaFileId = file;
        return result;
    };
    PagedMovieItems splitFirst;
    splitFirst.items = { episode(QStringLiteral("e0"), 0, QStringLiteral("file-0")),
        episode(QStringLiteral("e1"), 1, QStringLiteral("file-1-2")) };
    splitFirst.totalRecordCount = 4;
    splitFirst.limit = 2;
    splitFirst.nextCursor = QStringLiteral("split:2");
    splitFirst.exhausted = false;
    session.setPage(splitFirst, QStringLiteral("split"), false);
    PagedMovieItems splitSecond;
    splitSecond.items = { episode(QStringLiteral("e2"), 2, QStringLiteral("file-1-2")),
        episode(QStringLiteral("e3"), 3, QStringLiteral("file-3")) };
    splitSecond.totalRecordCount = 4;
    splitSecond.startIndex = 2;
    splitSecond.limit = 2;
    session.setPage(splitSecond, QStringLiteral("split"), true);
    const MovieItem joined = session.items()->movieAt(1);
    require(session.rowCount() == 3 && joined.episodeNumberEnd == 2
            && joined.coveredItemIds == QStringList({ QStringLiteral("e1"), QStringLiteral("e2") })
            && session.items()->movieAt(2).id == QStringLiteral("e3"),
        "a file split across a page boundary shows as one row");
    require(session.nextStartIndex() == 4 && session.totalCount() == 3,
        "offsets count provider items while the total counts rows");

    session.reset();
    require(!session.descriptor().isValid(), "reset clears descriptor");
    require(session.items()->count() == 0, "reset clears items");

    // First-page load failure vs retry vs failed refresh over cached items.
    session.enterLibrary(library, account);
    session.clear();
    int errorSignals = 0;
    QObject::connect(&session, &BrowseSessionController::loadErrorChanged, [&errorSignals]() { ++errorSignals; });
    session.setLoadingMore(true);
    require(session.failLoad(QStringLiteral("Spool could not complete this action. Try again.")),
        "first-page failure with empty model enters failed state");
    require(session.loadFailed() && !session.loadingMore()
            && session.loadError() == QStringLiteral("Spool could not complete this action. Try again.")
            && errorSignals == 1,
        "loadFailed and loadError reflect the user-facing failure message");
    const int reloadsBeforeRetry = reloads;
    session.retry();
    require(!session.loadFailed() && session.loadError().isEmpty() && reloads == reloadsBeforeRetry + 1
            && errorSignals == 2,
        "retry clears the failed state and requests a reload");
    require(session.failLoad(QStringLiteral("The server took too long to respond.")),
        "a subsequent empty failure sets the failed state again");
    require(session.loadFailed(), "failed state set before recovery");
    session.setPage(page, QStringLiteral("recovered"), false);
    require(!session.loadFailed() && session.loadError().isEmpty() && session.items()->count() == 1,
        "a successful page clears the failed state");

    // Failed refresh over cached items keeps items and does not enter failed state.
    session.beginRefresh();
    require(!session.failLoad(QStringLiteral("Spool could not complete this action. Try again.")),
        "failed refresh over cached items does not enter inline failed state");
    require(!session.loadFailed() && session.loadError().isEmpty() && !session.loadingMore()
            && session.items()->count() == 1,
        "cached items remain visible and loadFailed stays false after failed refresh");

    // Random has an order for each visit, and Back returns to the one left.
    {
        LibraryItem films;
        films.id = QStringLiteral("films");
        session.enterLibrary(films, QStringLiteral("random"));
        require(session.seed().isEmpty() && !session.listingQuery().contains("seed"), "other sorts need no seed");
        session.setSort(QStringLiteral("Random"), QStringLiteral("Ascending"));
        const QString first = session.seed();
        require(!first.isEmpty() && session.listingQuery().value("seed") == first && !session.query().contains("seed"),
            "a source is told which order is meant, the saved view is not");
        session.enterLibrary(films, QStringLiteral("random"));
        require(!session.seed().isEmpty() && session.seed() != first, "the next visit has a new order");
        session.enterLibrary(films, QStringLiteral("random"), {}, first);
        require(session.seed() == first, "Back keeps the order that was left");
        // A source from before `seed` draws anew for every page.
        PagedMovieItems drawn;
        drawn.items = { item("a", "A", "Movie"), item("b", "B", "Movie") };
        drawn.totalRecordCount = 4;
        drawn.limit = 2;
        drawn.exhausted = false;
        drawn.nextCursor = "2";
        session.setPage(drawn, QStringLiteral("random"), false);
        drawn.items = { item("b", "B", "Movie"), item("c", "C", "Movie") };
        drawn.startIndex = 2;
        drawn.exhausted = true;
        session.setPage(drawn, QStringLiteral("random"), true);
        require(session.rowCount() == 3 && session.itemAt(2).id == "c", "a title already shown does not come twice");
    }

    // Unnormalized default filter values do not count as active filters.
    require(Spool::activeLibraryFilterCount(QVariantMap { { QStringLiteral("watched"), QStringLiteral("") },
                { QStringLiteral("yearFrom"), 0 }, { QStringLiteral("yearTo"), 0 },
                { QStringLiteral("minRating"), 0.0 }, { QStringLiteral("alphabet"), QStringLiteral("") } })
            == 0,
        "default/empty filter entries count as zero active filters");

    return EXIT_SUCCESS;
}
