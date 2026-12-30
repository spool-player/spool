#pragma once

#include "../common/RequestGeneration.h"
#include "../media/MediaTypes.h"
#include "../models/MovieGridModel.h"
#include "BrowseIndex.h"
#include "SearchController.h"

#include <QHash>
#include <QObject>
#include <QRandomGenerator>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <deque>
#include <map>
#include <memory>
#include <set>
#include <vector>

namespace Spool {

class LibraryPrefetchController;

class BrowseSessionController final : public QObject {
    Q_OBJECT
    Q_PROPERTY(Spool::MovieGridModel *items READ items CONSTANT)
    Q_PROPERTY(Spool::SearchController *gridSearch READ gridSearch NOTIFY changed)
    Q_PROPERTY(bool loadingMore READ loadingMore NOTIFY pagingChanged)
    Q_PROPERTY(bool loadFailed READ loadFailed NOTIFY loadErrorChanged)
    Q_PROPERTY(QString loadError READ loadError NOTIFY loadErrorChanged)
    Q_PROPERTY(bool hasMore READ hasMore NOTIFY pagingChanged)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY pagingChanged)
    Q_PROPERTY(QString libraryId READ libraryId NOTIFY changed)
    Q_PROPERTY(QString containerId READ containerId NOTIFY changed)
    Q_PROPERTY(QString libraryCollectionType READ libraryCollectionType NOTIFY changed)
    Q_PROPERTY(QString title READ title NOTIFY changed)
    Q_PROPERTY(QString viewKind READ viewKind NOTIFY changed)
    // Another number each time a listing is opened, the same while it is
    // refreshed, sorted or filtered.
    Q_PROPERTY(int visit READ visit NOTIFY changed)
    Q_PROPERTY(QVariantMap query READ query NOTIFY changed)
    Q_PROPERTY(QVariantMap filterOptions READ filterOptions NOTIFY changed)
    Q_PROPERTY(int filterActiveCount READ filterActiveCount NOTIFY changed)
    // Only the rows near the viewport are held; the rest are placeholders.
    Q_PROPERTY(bool sparse READ sparse NOTIFY pagingChanged)
    // Sorted by name, so letters mean something and typing can seek.
    Q_PROPERTY(bool alphabetical READ alphabetical NOTIFY changed)
    // [{label, row, exact}] in listing order, for the letter rail.
    Q_PROPERTY(QVariantList alphabet READ alphabet NOTIFY alphabetChanged)
    // Bumps whenever letter positions may have moved; cheap to bind to.
    Q_PROPERTY(int alphabetRevision READ alphabetRevision NOTIFY alphabetChanged)
    Q_PROPERTY(bool seeking READ seeking NOTIFY seekingChanged)
    // The grid is on screen: the shell sets this, and an unseen grid fetches
    // nothing when its items change.
    Q_PROPERTY(bool showing READ showing WRITE setShowing NOTIFY showingChanged)

public:
    BrowseSessionController(ItemStateLedger *ledger, LibraryPrefetchController *prefetch, QObject *parent = nullptr);

    MovieGridModel *items()
    {
        return &m_items;
    }
    QString cacheKey() const
    {
        return m_cacheKey;
    }
    bool loadingMore() const
    {
        return m_loadingMore;
    }
    bool loadFailed() const
    {
        return !m_loadError.isEmpty();
    }
    QString loadError() const
    {
        return m_loadError;
    }
    bool hasMore() const
    {
        return m_hasMore;
    }
    int totalCount() const
    {
        return m_totalCount;
    }
    int nextStartIndex() const
    {
        return m_nextStartIndex;
    }
    std::optional<QString> nextCursor() const
    {
        return m_nextCursor;
    }
    int rowCount() const
    {
        return m_items.rowCount();
    }
    QString libraryId() const
    {
        return m_libraryId;
    }
    QString containerId() const
    {
        return m_descriptor.kind == BrowseKind::Playlist || m_descriptor.kind == BrowseKind::BoxSet ? m_descriptor.id
                                                                                                    : QString();
    }
    QString libraryCollectionType() const
    {
        return m_libraryCollectionType;
    }
    QString title() const
    {
        return m_title;
    }
    QString viewKind() const
    {
        return m_viewKind;
    }
    int visit() const
    {
        return m_visit;
    }
    QString seriesId() const
    {
        return m_seriesId;
    }
    QString seasonId() const
    {
        return m_seasonId;
    }
    QVariantMap query() const
    {
        return m_query;
    }
    // Names the random order of this visit; empty for any other sort.
    QString seed() const;
    // `query` as a source is asked for it.
    QVariantMap listingQuery() const;
    QVariantMap filterOptions() const;
    const QVariantMap& providerFilterOptions() const
    {
        return m_filterOptions;
    }
    int filterActiveCount() const;
    bool sparse() const
    {
        return m_items.isSparse();
    }
    bool alphabetical() const;
    QVariantList alphabet() const;
    int alphabetRevision() const
    {
        return m_alphabetRevision;
    }
    bool showing() const
    {
        return m_showing;
    }
    void setShowing(bool showing);
    // Rows below the first page that are older than a change. When the source
    // said what an item is like now, none are: the ledger tells them.
    enum class Outdated { None, OnTheirWay, All };
    // An item changed somewhere: refresh once a burst while on screen,
    // otherwise once when the grid next shows (see refreshRequested).
    void noteContentChanged(Outdated rows = Outdated::None);
    bool seeking() const
    {
        return !m_seekKey.isEmpty();
    }
    int blockSize() const
    {
        return m_blockSize;
    }
    // Blocks belong to one listing. A refresh keeps it.
    const RequestGeneration& listing() const
    {
        return m_listing;
    }
    // The letter a row is under, known or estimated: what a placeholder and
    // the scrub callout show before the row has loaded.
    Q_INVOKABLE QString labelAt(int row) const;
    Q_INVOKABLE int rowForLabel(const QString& label) const;
    // Moves to the first title starting with `text`, as a file browser does,
    // loading only the rows it needs to find it. False when this listing
    // cannot seek by name; the page then searches what is loaded.
    Q_INVOKABLE bool seekPrefix(const QString& text);
    // Moves to where a letter of `alphabet` begins. False when its row there
    // is already the answer; otherwise that is a first guess, put right from
    // the rows it brings.
    Q_INVOKABLE bool seekLetter(const QString& label);
    Q_INVOKABLE void cancelSeek();
    BrowseDescriptor descriptor() const
    {
        return m_descriptor;
    }
    MovieItem itemAt(int index) const
    {
        return m_items.movieAt(index);
    }
    int applyCachedPage(const QString& cacheKey);
    void clear();
    void reset();
    void resetPaging(const QString& cacheKey = {});
    void beginRefresh();
    void cancelPendingRetries();
    void setPage(const PagedMovieItems& page, const QString& cacheKey, bool append);
    void setLoadingMore(bool loading);
    // Records a first-page load failure when no items are shown yet.
    // Returns false if cached or loaded items are already on screen, leaving them intact.
    Q_INVOKABLE bool failLoad(const QString& message);
    void clearLoadError();
    Q_INVOKABLE void retry();
    // A requested block of a sparse listing arrived, or could not be had.
    void applyBlock(int start, const PagedMovieItems& page, const QString& cacheKey);
    void blockFailed(int start);
    void setExactIndex(const std::vector<BrowseIndexEntry>& entries, const QString& cacheKey);
    // The server's letter counts could not be had; asks again a couple of
    // times before settling for estimates.
    void indexFailed(const QString& cacheKey);
    // Most rows a sparse listing keeps loaded at once.
    void setLoadedRowBudget(int rows);
    Q_INVOKABLE void prefetchVisibleRange(int firstIndex, int lastIndex);
    Q_INVOKABLE void prefetchPageForIndex(int lastIndex);
    Q_INVOKABLE void prefetchNextPage();
    Q_INVOKABLE QVariantMap mediaInfoFor(int index, const QString& preferredAudioLanguage) const;

    // `seed` returns to the random order of an earlier visit.
    void enterLibrary(const LibraryItem& library, const QString& accountId, const QVariantMap& defaultQuery = {},
        const QString& seed = {});
    bool enterItem(const MovieItem& item);
    void enterNamedCollection(const QString& viewKind, const QString& name, const QString& collectionType = {},
        const QString& accountId = {});
    void enterSearch(SearchSource *source, const QString& query, const QString& kind, const QString& title);
    SearchController *gridSearch() const
    {
        return m_gridSearch.get();
    }
    Q_INVOKABLE void setSort(const QString& sortBy, const QString& sortOrder);
    Q_INVOKABLE void setQueryListValue(const QString& key, const QString& value, bool enabled);
    Q_INVOKABLE void setYearRange(int from, int to);
    Q_INVOKABLE void setQueryValue(const QString& key, const QVariant& value);
    Q_INVOKABLE void clearFilters();
    bool setQuery(QVariantMap query);
    void setFilterOptions(const QVariantMap& options);

signals:
    void pagingChanged();
    void loadErrorChanged();
    void changed();
    void reloadRequested();
    void moreItemsRequested();
    // Fetch rows [start, start + blockSize) of the current listing.
    void blockRequested(int start);
    // The view left a requested block behind; give up on fetching it.
    void blockAbandoned(int start);
    void indexRequested();
    void alphabetChanged();
    void seekingChanged();
    void showingChanged();
    // Changed items want the rows on screen fetched again.
    void refreshRequested();
    // A seek moved to `row`; `settled` once it is the answer, not a guess.
    void seekMoved(int row, bool settled);

private:
    void clearBrowseIdentity();
    void requestQuery(QVariantMap query);
    void beginSparseListing(const PagedMovieItems& page);
    void resetSparseState();
    void observeFilterFacets(const std::vector<MovieItem>& items);
    void observeRows(int first, const std::vector<MovieItem>& items);
    bool viewportPending() const;
    void scheduleBlocks();
    // Rows on screen that are not there, or not up to date.
    void scheduleMissing();
    void giveUpBlock(int start);
    void pumpBlocks();
    void evictBlocks();
    void stepSeek();
    bool sortDescending() const;
    void noteAlphabetChanged();
    void markStale();
    void clearStale();

    std::unique_ptr<SearchController> m_gridSearch;
    ItemStateLedger *m_ledger = nullptr;
    LibraryPrefetchController *m_prefetch = nullptr;
    bool m_showing = false;
    // Items changed while the grid was out of sight.
    bool m_stale = false;
    QTimer m_refreshTimer;
    MovieGridModel m_items;
    QString m_cacheKey;
    QString m_loadError;
    bool m_loadingMore = false;
    bool m_hasMore = false;
    int m_totalCount = 0;
    int m_nextStartIndex = 0;
    // Provider items joined into another row: what row counts trail offsets by.
    int m_foldedRows = 0;
    int m_pageSize = 0;
    std::optional<QString> m_nextCursor;
    QSet<QString> m_seenCursors;
    int m_emptyPages = 0;

    QString m_libraryId;
    QString m_libraryViewKey;
    QString m_libraryCollectionType;
    QString m_title;
    QString m_viewKind;
    QString m_seriesId;
    QString m_seasonId;
    BrowseDescriptor m_descriptor;
    QVariantMap m_query;
    QVariantMap m_filterOptions;
    QSet<QString> m_observedGenres;
    QSet<int> m_observedYears;

    // Sparse listings: blocks are aligned runs of m_blockSize rows.
    RequestGeneration m_listing;
    int m_blockSize = 100;
    int m_loadedRowBudget = 3000;
    int m_viewFirst = 0;
    int m_viewLast = 0;
    std::map<int, quint64> m_loadedBlocks; // start row -> last use
    // Loaded or on their way, but older than a change.
    std::set<int> m_staleBlocks;
    std::vector<int> m_pendingBlocks;
    // Given up on, until their cancelled fetch reports back.
    std::set<int> m_abandonedBlocks;
    // Failed fetches of blocks still on screen, retried a few times.
    std::map<int, int> m_blockFailures;
    int m_indexFailures = 0;
    std::deque<int> m_wantedBlocks;
    int m_lastScheduledBlock = 0;
    quint64 m_useClock = 0;
    QTimer m_blockTimer;
    QTimer m_blockRetryTimer;
    QTimer m_indexRetryTimer;
    QString m_blockRetryKey;
    QString m_indexRetryKey;
    BrowseIndex m_index;
    // Type-to-seek in progress: the folded prefix and how many guesses so far.
    QString m_seed;
    // Saved routes outlive the session: theirs must not be a number of this one.
    int m_visit = QRandomGenerator::global()->bounded(1 << 30);
    QString m_seekKey;
    int m_seekSteps = 0;
    int m_seekWaitingFor = -1;
    QTimer m_seekTimer;
    int m_alphabetRevision = 0;
};

} // namespace Spool
