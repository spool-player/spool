#include "BrowseSessionController.h"

#include "LibraryPrefetchController.h"
#include "LibraryQuery.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QSet>
#include <QSettings>
#include <algorithm>
#include <cmath>
#include <iterator>
#include <stdexcept>

namespace Spool {

namespace {

    // Block fetches in flight at once. Providers allow eight operations per
    // account; leaving room keeps artwork, details and search responsive.
    constexpr int kMaxPendingBlocks = 3;
    // A view that has just jumped waits this long for its next move before
    // loading, so stepping through letters loads only where it stops.
    constexpr int kJumpSettleMs = 150;
    constexpr int kLeadBlockDelayMs = 90;
    // A fetch that fails (the source busy, the network blinking) is asked for
    // again this many times, a second further apart each time.
    constexpr int kMaxFetchRetries = 3;
    constexpr int kRetryDelayMs = 1000;
    // Guesses a seek makes from the letters around it. After that it halves
    // what is left each time, so the last step is out of reach.
    constexpr int kGuessedSeekSteps = 4;
    constexpr int kMaxSeekSteps = 20;
    // How long the grid gathers item changes before refreshing once.
    constexpr int kContentRefreshDelayMs = 500;

    bool supportsSparse(BrowseKind kind)
    {
        return kind == BrowseKind::Library || kind == BrowseKind::Genre || kind == BrowseKind::Studio;
    }

    QString newSeed()
    {
        return QString::number(QRandomGenerator::global()->generate(), 36);
    }

    QString itemSortName(const MovieItem& item)
    {
        return item.sortName.isEmpty() ? item.title : item.sortName;
    }

    // Where a folded sort key falls in [0, 1) by its first few characters:
    // the ruler a seek uses to guess between two rows it already knows.
    double keyPosition(const QString& key)
    {
        double position = 0;
        double scale = 1;
        for (int i = 0; i < std::min<qsizetype>(4, key.size()); ++i) {
            const char16_t c = key.at(i).unicode();
            const int value = c < u'a' ? 0 : c > u'z' ? 27 : c - u'a' + 1;
            scale /= 28;
            position += value * scale;
        }
        return position;
    }

} // namespace

BrowseSessionController::BrowseSessionController(
    ItemStateLedger *ledger, LibraryPrefetchController *prefetch, QObject *parent)
    : QObject(parent)
    , m_ledger(ledger)
    , m_prefetch(prefetch)
    , m_items(ledger)
{
    // Lead blocks wait for scrolling to pause; a fling across a library must
    // not queue a fetch for every block it passes.
    m_blockTimer.setSingleShot(true);
    connect(&m_blockTimer, &QTimer::timeout, this, &BrowseSessionController::pumpBlocks);
    m_seekTimer.setSingleShot(true);
    connect(&m_seekTimer, &QTimer::timeout, this, &BrowseSessionController::stepSeek);
    m_blockRetryTimer.setSingleShot(true);
    connect(&m_blockRetryTimer, &QTimer::timeout, this, [this] {
        if (m_blockRetryKey == m_cacheKey)
            scheduleBlocks();
    });
    m_indexRetryTimer.setSingleShot(true);
    connect(&m_indexRetryTimer, &QTimer::timeout, this, [this] {
        if (m_indexRetryKey == m_cacheKey && alphabetical() && !m_index.exact())
            emit indexRequested();
    });
    m_items.setFetchedAgain();
    m_refreshTimer.setSingleShot(true);
    connect(&m_refreshTimer, &QTimer::timeout, this, [this] {
        if (!m_descriptor.isValid())
            return;
        if (m_showing)
            emit refreshRequested();
        else
            markStale();
    });
}

void BrowseSessionController::setShowing(bool showing)
{
    if (m_showing == showing)
        return;
    m_showing = showing;
    emit showingChanged();
    // On the next turn: a grid shown for a library being opened has already
    // started that load, which clears the mark, by then.
    if (m_showing && m_stale)
        m_refreshTimer.start(0);
}

void BrowseSessionController::noteContentChanged(Outdated rows)
{
    if (!m_descriptor.isValid())
        return;
    if (rows >= Outdated::OnTheirWay)
        m_staleBlocks.insert(m_pendingBlocks.cbegin(), m_pendingBlocks.cend());
    if (rows == Outdated::All) {
        for (const auto& block : m_loadedBlocks)
            m_staleBlocks.insert(block.first);
    }
    if (!m_showing) {
        markStale();
        return;
    }
    // A server reports a change once per item; one refresh covers a burst.
    if (!m_refreshTimer.isActive())
        m_refreshTimer.start(kContentRefreshDelayMs);
}

void BrowseSessionController::markStale()
{
    m_stale = true;
    // Opening this listing again from its cache must not skip the fetch.
    if (m_prefetch)
        m_prefetch->expirePage(m_cacheKey);
}

void BrowseSessionController::clearStale()
{
    m_stale = false;
    m_refreshTimer.stop();
}

bool BrowseSessionController::alphabetical() const
{
    if (!supportsSparse(m_descriptor.kind))
        return false;
    const QString sortBy = m_query.value(QStringLiteral("sortBy")).toString();
    return sortBy.isEmpty() || sortBy == QLatin1String("SortName");
}

QString BrowseSessionController::seed() const
{
    return m_query.value(QStringLiteral("sortBy")).toString() == QLatin1String("Random") ? m_seed : QString();
}

QVariantMap BrowseSessionController::listingQuery() const
{
    QVariantMap query = m_query;
    if (const QString order = seed(); !order.isEmpty())
        query.insert(QStringLiteral("seed"), order);
    return query;
}

void BrowseSessionController::noteAlphabetChanged()
{
    ++m_alphabetRevision;
    emit alphabetChanged();
}

bool BrowseSessionController::sortDescending() const
{
    return m_query.value(QStringLiteral("sortOrder")).toString() == QLatin1String("Descending");
}

QVariantList BrowseSessionController::alphabet() const
{
    QVariantList result;
    if (!alphabetical() || m_items.rowCount() <= 0)
        return result;
    const auto& letters = m_index.letters();
    result.reserve(static_cast<qsizetype>(letters.size()));
    for (size_t i = 0; i < letters.size(); ++i) {
        const auto& letter = letters[i];
        const int end = i + 1 < letters.size() ? letters[i + 1].row : m_items.rowCount();
        // A letter known to be empty has nowhere to jump to.
        if (end <= letter.row && letter.exact)
            continue;
        result.push_back(
            QVariantMap { { QStringLiteral("label"), letter.label }, { QStringLiteral("row"), letter.row } });
    }
    return result;
}

QString BrowseSessionController::labelAt(int row) const
{
    if (m_items.isLoaded(row))
        return BrowseIndex::labelFor(itemSortName(m_items.movieAt(row)));
    return m_index.labelAt(row);
}

int BrowseSessionController::rowForLabel(const QString& label) const
{
    return m_index.rowForLabel(label);
}

void BrowseSessionController::setLoadedRowBudget(int rows)
{
    m_loadedRowBudget = std::max(400, rows);
}

int BrowseSessionController::filterActiveCount() const
{
    return activeLibraryFilterCount(m_query);
}

QVariantMap BrowseSessionController::mediaInfoFor(int index, const QString& preferredAudioLanguage) const
{
    return formatMediaInfo(m_items.movieAt(index), preferredAudioLanguage);
}

int BrowseSessionController::applyCachedPage(const QString& cacheKey)
{
    if (!m_prefetch) {
        m_items.clear();
        return 0;
    }

    const auto prefetchedPage = m_prefetch->cachedPage(cacheKey);
    if (prefetchedPage) {
        setPage(*prefetchedPage, cacheKey, false);
        return m_items.rowCount();
    }
    m_items.clear();
    return 0;
}

void BrowseSessionController::clear()
{
    resetSparseState();
    m_items.clear();
}

void BrowseSessionController::reset()
{
    clearBrowseIdentity();
    m_query.clear();
    m_filterOptions.clear();
    m_items.clear();
    resetPaging();
    emit changed();
}

void BrowseSessionController::resetPaging(const QString& cacheKey)
{
    clearStale();
    clearLoadError();
    m_cacheKey = cacheKey;
    m_loadingMore = false;
    m_hasMore = false;
    m_totalCount = 0;
    m_nextStartIndex = 0;
    m_foldedRows = 0;
    m_pageSize = 0;
    m_nextCursor.reset();
    m_seenCursors.clear();
    m_emptyPages = 0;
    resetSparseState();
    emit pagingChanged();
}

void BrowseSessionController::beginRefresh()
{
    // The rows on screen stay, and blocks on their way are still good: the
    // ledger lays over them what was said of their items meanwhile.
    clearStale();
    clearLoadError();
    m_blockFailures.clear();
    cancelSeek();
    setLoadingMore(true);
}

void BrowseSessionController::cancelPendingRetries()
{
    m_blockRetryTimer.stop();
    m_indexRetryTimer.stop();
    m_blockRetryKey.clear();
    m_indexRetryKey.clear();
}

void BrowseSessionController::resetSparseState()
{
    m_listing.invalidate();
    m_blockTimer.stop();
    cancelPendingRetries();
    m_loadedBlocks.clear();
    m_staleBlocks.clear();
    m_pendingBlocks.clear();
    m_abandonedBlocks.clear();
    m_blockFailures.clear();
    m_indexFailures = 0;
    m_wantedBlocks.clear();
    m_lastScheduledBlock = 0;
    m_viewFirst = 0;
    m_viewLast = 0;
    m_index.reset(0, false);
    cancelSeek();
    noteAlphabetChanged();
}

void BrowseSessionController::observeRows(int first, const std::vector<MovieItem>& items)
{
    if (!alphabetical())
        return;
    for (size_t offset = 0; offset < items.size(); ++offset)
        m_index.observe(first + static_cast<int>(offset), itemSortName(items[offset]));
}

void BrowseSessionController::beginSparseListing(const PagedMovieItems& page)
{
    resetSparseState();
    m_blockSize = std::max(1, page.limit > 0 ? page.limit : static_cast<int>(page.items.size()));
    m_items.beginSparse(page.totalRecordCount);
    m_items.setRows(page.startIndex, page.items);
    if (!page.items.empty())
        m_loadedBlocks[page.startIndex - page.startIndex % m_blockSize] = ++m_useClock;
    m_index.reset(page.totalRecordCount, sortDescending());
    observeRows(page.startIndex, page.items);
    qInfo() << "browse page: sparse listing" << "rows=" << page.totalRecordCount << "block=" << m_blockSize;
    noteAlphabetChanged();
    if (alphabetical())
        emit indexRequested();
}

void BrowseSessionController::setPage(const PagedMovieItems& page, const QString& cacheKey, bool append)
{
    QElapsedTimer applyTimer;
    applyTimer.start();
    if (!append && missingFirstPage(page))
        throw std::runtime_error("invalid_pagination");
    if (!append || !page.items.empty())
        m_emptyPages = 0;
    if (!page.exhausted
        && (!page.nextCursor || page.nextCursor->isEmpty() || (append && m_seenCursors.contains(*page.nextCursor))
            || (page.items.empty() && ++m_emptyPages > 8))) {
        m_loadingMore = false;
        m_hasMore = false;
        emit pagingChanged();
        throw std::runtime_error("invalid_pagination");
    }
    if (!append)
        m_seenCursors.clear();
    clearLoadError();
    if (!page.exhausted)
        m_seenCursors.insert(*page.nextCursor);
    m_nextCursor = page.exhausted ? std::nullopt : page.nextCursor;

    observeFilterFacets(page.items);

    // A filtered or capped opening page has only proved its cursor. A
    // claimed total alone cannot put the missing titles at known offsets.
    const bool sparseListing = !append && page.seekable && !page.exhausted && page.startIndex == 0
        && supportsSparse(m_descriptor.kind) && !page.items.empty() && int(page.items.size()) >= page.limit
        && page.totalRecordCount > static_cast<int>(page.items.size());
    if (sparseListing) {
        // A refresh of the same listing keeps the rows already loaded, until
        // stale ones on screen have their replacements.
        if (m_items.isSparse() && m_items.rowCount() == page.totalRecordCount && m_cacheKey == cacheKey
            && m_blockSize == page.limit) {
            m_items.setRows(0, page.items);
            m_loadedBlocks[0] = ++m_useClock;
            m_staleBlocks.erase(0);
            observeRows(0, page.items);
        } else {
            beginSparseListing(page);
        }
        m_cacheKey = cacheKey;
        m_nextStartIndex = page.totalRecordCount;
        m_totalCount = page.totalRecordCount;
        if (page.limit > 0)
            m_pageSize = page.limit;
        m_hasMore = false;
        m_loadingMore = viewportPending();
        if (m_prefetch)
            m_prefetch->prefetchPosters(page.items);
        emit pagingChanged();
        scheduleMissing();
        return;
    }

    if (!append && m_items.isSparse())
        resetSparseState();

    // A file split into several items is one row, across a page boundary
    // too. Offsets and totals still count provider items.
    std::vector<MovieItem> rows;
    rows.reserve(page.items.size() + 1);
    const int lastRow = append ? m_items.rowCount() - 1 : -1;
    if (lastRow >= 0)
        rows.push_back(m_items.movieAt(lastRow));
    if (append && !seed().isEmpty()) {
        // A source that knows no order by name may draw anew for each page.
        QSet<QString> shown;
        for (const MovieItem& item : m_items.movies())
            shown.insert(item.id);
        std::ranges::copy_if(
            page.items, std::back_inserter(rows), [&shown](const MovieItem& item) { return !shown.contains(item.id); });
    } else {
        rows.insert(rows.end(), page.items.cbegin(), page.items.cend());
    }
    rows = m_ledger->joinEpisodes(std::move(rows));
    if (lastRow >= 0) {
        if (rows.front().coveredItemIds != m_items.movieAt(lastRow).coveredItemIds)
            m_items.replaceMovie(lastRow, rows.front());
        rows.erase(rows.begin());
    }
    m_foldedRows = (append ? m_foldedRows : 0) + static_cast<int>(page.items.size() - rows.size());
    if (append)
        m_items.appendMovies(rows);
    else
        m_items.setMovies(rows);

    const int loadedCount = m_items.rowCount();
    qInfo() << "browse page: model applied"
            << "start=" << page.startIndex << "append=" << append << "items=" << page.items.size()
            << "loaded=" << loadedCount << "ms=" << applyTimer.elapsed();
    const int pageEnd = page.startIndex + static_cast<int>(page.items.size());
    const bool hasServerTotal = page.totalRecordCount > 0;
    m_cacheKey = cacheKey;
    m_nextStartIndex = std::max(loadedCount + m_foldedRows, pageEnd);
    m_totalCount
        = (hasServerTotal ? std::max(page.totalRecordCount, m_nextStartIndex) : m_nextStartIndex) - m_foldedRows;
    if (page.limit > 0)
        m_pageSize = page.limit;
    m_hasMore = !page.exhausted;
    m_loadingMore = false;
    // A whole listing in hand is its own exact index.
    if (!append || m_index.count() != m_items.rowCount()) {
        m_index.reset(m_items.rowCount(), sortDescending());
        observeRows(0, m_items.movies());
    } else {
        observeRows(loadedCount - static_cast<int>(rows.size()), rows);
    }
    noteAlphabetChanged();

    if (m_prefetch)
        m_prefetch->prefetchPosters(rows);
    emit pagingChanged();
}

void BrowseSessionController::applyBlock(int start, const PagedMovieItems& page, const QString& cacheKey)
{
    m_pendingBlocks.erase(std::remove(m_pendingBlocks.begin(), m_pendingBlocks.end(), start), m_pendingBlocks.end());
    m_abandonedBlocks.erase(start);
    if (!m_items.isSparse() || cacheKey != m_cacheKey)
        return;
    const bool removedTail = page.items.empty() && page.exhausted && page.totalRecordCount >= 0
        && page.totalRecordCount <= start && page.totalRecordCount < m_items.rowCount();
    if (removedTail && page.totalRecordCount == 0) {
        setPage({}, cacheKey, false);
        return;
    }
    if (page.items.empty() && !removedTail) {
        blockFailed(start);
        return;
    }
    m_blockFailures.erase(start);
    const int total = page.totalRecordCount > 0 ? page.totalRecordCount : m_items.rowCount();
    const int expected = std::min(m_blockSize, total - start);
    // A complete last block need not advertise any further jumps.
    const bool tail = page.exhausted && total == m_items.rowCount() && int(page.items.size()) == total - start;
    if (!removedTail && !tail && (!page.seekable || expected <= 0 || int(page.items.size()) < expected)) {
        // Offsets no longer describe this listing. Keep a contiguous
        // prefix only. Beyond a gap the opening cursor is the last one
        // we can trust, even if a far-away block arrived first.
        auto prefix = m_items.loadedRange(0, start - 1);
        PagedMovieItems dense;
        dense.limit = m_blockSize;
        dense.totalRecordCount = total;
        if (int(prefix.size()) == start) {
            dense.items = std::move(prefix);
            dense.items.insert(dense.items.end(), page.items.begin(), page.items.end());
            dense.nextCursor = page.nextCursor;
            dense.exhausted = page.exhausted;
        } else {
            // A size change may have restarted the listing at a later block.
            // Keep the visible rows while the opening page is fetched again.
            if (!m_items.isLoaded(0)) {
                emit refreshRequested();
                return;
            }
            dense.items = m_items.loadedRange(0, m_blockSize - 1);
            dense.nextCursor = m_nextCursor;
            dense.exhausted = !m_nextCursor;
        }
        setPage(dense, cacheKey, false);
        return;
    }
    observeFilterFacets(page.items);
    if (page.totalRecordCount > 0 && page.totalRecordCount != m_items.rowCount()) {
        // The library changed underneath; start the listing over from here.
        qInfo() << "browse page: sparse listing changed size" << m_items.rowCount() << "->" << page.totalRecordCount;
        PagedMovieItems restart = page;
        restart.startIndex = start;
        const int first = std::min(m_viewFirst, total - 1);
        const int last = std::min(m_viewLast, total - 1);
        beginSparseListing(restart);
        m_viewFirst = first;
        m_viewLast = last;
        m_totalCount = page.totalRecordCount;
        m_nextStartIndex = page.totalRecordCount;
        scheduleMissing();
        emit pagingChanged();
        return;
    }
    m_items.setRows(start, page.items);
    m_loadedBlocks[start] = ++m_useClock;
    if (!m_index.exact()) {
        observeRows(start, page.items);
        noteAlphabetChanged();
    }
    evictBlocks();
    setLoadingMore(viewportPending());
    if (!m_seekKey.isEmpty() && m_seekWaitingFor == start)
        stepSeek();
    if (m_staleBlocks.contains(start)) // Something changed after it was asked for.
        scheduleBlocks();
    pumpBlocks();
}

bool BrowseSessionController::viewportPending() const
{
    return std::any_of(m_pendingBlocks.begin(), m_pendingBlocks.end(),
        [this](int block) { return block + m_blockSize > m_viewFirst && block <= m_viewLast; });
}

void BrowseSessionController::scheduleMissing()
{
    bool missing = !m_staleBlocks.empty();
    for (int start = m_viewFirst / m_blockSize * m_blockSize; start <= m_viewLast; start += m_blockSize)
        missing |= !m_loadedBlocks.contains(start);
    if (missing)
        scheduleBlocks();
}

void BrowseSessionController::giveUpBlock(int start)
{
    std::erase(m_pendingBlocks, start);
    if (m_loadedBlocks.contains(start))
        m_staleBlocks.insert(start);
}

void BrowseSessionController::blockFailed(int start)
{
    // The fetch given up on, not one asked for again since.
    if (m_abandonedBlocks.erase(start) > 0)
        return;
    giveUpBlock(start);
    if (!m_seekKey.isEmpty() && m_seekWaitingFor == start)
        cancelSeek();
    if (m_loadingMore && m_pendingBlocks.empty()) {
        m_loadingMore = false;
        emit pagingChanged();
    }
    // Rows still on screen would otherwise stay blank until the view moves.
    const bool onScreen = start + m_blockSize > m_viewFirst && start <= m_viewLast;
    if (onScreen && m_items.isSparse()) {
        const int attempt = ++m_blockFailures[start];
        if (attempt <= kMaxFetchRetries) {
            m_blockRetryKey = m_cacheKey;
            const int delay = kRetryDelayMs * attempt;
            if (!m_blockRetryTimer.isActive() || m_blockRetryTimer.remainingTime() > delay)
                m_blockRetryTimer.start(delay);
        }
    }
}

void BrowseSessionController::indexFailed(const QString& cacheKey)
{
    if (cacheKey != m_cacheKey)
        return;
    if (++m_indexFailures < kMaxFetchRetries) {
        m_indexRetryKey = cacheKey;
        m_indexRetryTimer.start(kRetryDelayMs * m_indexFailures);
        return;
    }
    setExactIndex({}, cacheKey);
}

void BrowseSessionController::setExactIndex(const std::vector<BrowseIndexEntry>& entries, const QString& cacheKey)
{
    if (cacheKey != m_cacheKey || !alphabetical() || !m_items.isSparse())
        return;
    if (!entries.empty()) {
        m_index.setExact(entries);
        noteAlphabetChanged();
        return;
    }
    // No counts from the server: the far end of the listing is the anchor
    // that makes the estimate worth having.
    if (m_items.isSparse()) {
        const int last = (m_items.rowCount() - 1) / m_blockSize * m_blockSize;
        if (!m_loadedBlocks.contains(last)) {
            m_wantedBlocks.push_back(last);
            pumpBlocks();
        }
    }
}

void BrowseSessionController::scheduleBlocks()
{
    const int count = m_items.rowCount();
    if (!m_items.isSparse() || count <= 0)
        return;
    const int firstBlock = std::clamp(m_viewFirst, 0, count - 1) / m_blockSize;
    const int lastBlock = std::clamp(m_viewLast, 0, count - 1) / m_blockSize;
    const int center = (firstBlock + lastBlock) / 2;
    std::deque<int> wanted;
    auto want = [&](int block) {
        const int start = block * m_blockSize;
        if (block < 0 || start >= count || (m_loadedBlocks.contains(start) && !m_staleBlocks.contains(start)))
            return;
        if (std::find(wanted.begin(), wanted.end(), start) == wanted.end())
            wanted.push_back(start);
    };
    // On screen from the middle out, then one block either side.
    for (int distance = 0; center - distance >= firstBlock || center + distance <= lastBlock; ++distance) {
        if (center + distance <= lastBlock)
            want(center + distance);
        if (distance > 0 && center - distance >= firstBlock)
            want(center - distance);
    }
    want(lastBlock + 1);
    want(firstBlock - 1);
    // A pending seek's block and the far-end anchor stay wanted.
    for (const int start : m_wantedBlocks) {
        if (start == m_seekWaitingFor || start == (count - 1) / m_blockSize * m_blockSize)
            want(start / m_blockSize);
    }
    m_wantedBlocks = std::move(wanted);
    for (int block = firstBlock; block <= lastBlock; ++block) {
        if (const auto loaded = m_loadedBlocks.find(block * m_blockSize); loaded != m_loadedBlocks.end())
            loaded->second = ++m_useClock;
    }
    // Fetches the view has left by more than a couple of blocks give up their
    // slots, so a jump is not stuck behind rows nobody is looking at any more.
    const int anchor = (count - 1) / m_blockSize * m_blockSize;
    for (const int start : std::vector(m_pendingBlocks)) {
        const int block = start / m_blockSize;
        if (start > 0 && (block < firstBlock - 2 || block > lastBlock + 2) && start != m_seekWaitingFor
            && start != anchor) {
            giveUpBlock(start);
            m_abandonedBlocks.insert(start);
            emit blockAbandoned(start);
        }
    }
    const bool jumped = std::abs(firstBlock - m_lastScheduledBlock) > lastBlock - firstBlock + 2;
    m_lastScheduledBlock = firstBlock;
    const bool viewportMissing = std::any_of(m_wantedBlocks.begin(), m_wantedBlocks.end(),
        [&](int start) { return start / m_blockSize >= firstBlock && start / m_blockSize <= lastBlock; });
    if (viewportMissing && !jumped)
        pumpBlocks();
    else
        m_blockTimer.start(jumped ? kJumpSettleMs : kLeadBlockDelayMs);
}

void BrowseSessionController::pumpBlocks()
{
    while (static_cast<int>(m_pendingBlocks.size()) < kMaxPendingBlocks && !m_wantedBlocks.empty()) {
        const int start = m_wantedBlocks.front();
        m_wantedBlocks.pop_front();
        if ((m_loadedBlocks.contains(start) && !m_staleBlocks.contains(start))
            || std::find(m_pendingBlocks.begin(), m_pendingBlocks.end(), start) != m_pendingBlocks.end())
            continue;
        m_pendingBlocks.push_back(start);
        m_staleBlocks.erase(start);
        if (start + m_blockSize > m_viewFirst && start <= m_viewLast && !m_loadingMore) {
            m_loadingMore = true;
            emit pagingChanged();
        }
        emit blockRequested(start);
    }
}

void BrowseSessionController::evictBlocks()
{
    const int budget = std::max(4, m_loadedRowBudget / m_blockSize);
    const int keepFirst = m_viewFirst - 2 * m_blockSize;
    const int keepLast = m_viewLast + 2 * m_blockSize;
    const int center = (m_viewFirst + m_viewLast) / 2;
    while (static_cast<int>(m_loadedBlocks.size()) > budget) {
        auto victim = m_loadedBlocks.end();
        int victimDistance = -1;
        for (auto it = m_loadedBlocks.begin(); it != m_loadedBlocks.end(); ++it) {
            const int start = it->first;
            // The opening block is the warm cache's page; keep it.
            if (start == 0 || (start + m_blockSize > keepFirst && start <= keepLast))
                continue;
            const int distance = std::abs(start + m_blockSize / 2 - center);
            if (distance > victimDistance) {
                victim = it;
                victimDistance = distance;
            }
        }
        if (victim == m_loadedBlocks.end())
            return;
        m_items.unloadRows(victim->first, victim->first + m_blockSize - 1);
        m_loadedBlocks.erase(victim);
    }
}

bool BrowseSessionController::seekPrefix(const QString& text)
{
    if (!alphabetical() || (!m_items.isSparse() && m_hasMore))
        return false;
    const QString key = BrowseIndex::sortKey(text);
    if (key.isEmpty() || m_items.rowCount() <= 0)
        return false;
    m_seekTimer.stop();
    m_seekKey = key;
    m_seekSteps = 0;
    m_seekWaitingFor = -1;
    emit seekingChanged();
    stepSeek();
    return true;
}

bool BrowseSessionController::seekLetter(const QString& label)
{
    const int row = m_index.rowForLabel(label);
    if (!alphabetical() || !m_items.isSparse() || m_index.exact() || row <= 0)
        return false;
    cancelSeek();
    m_seekKey = BrowseIndex::sortKey(label);
    emit seekingChanged();
    emit seekMoved(row, false);
    // Only the letter stepped to last is looked for.
    m_seekTimer.start(m_items.isLoaded(row) ? 0 : kJumpSettleMs);
    return true;
}

void BrowseSessionController::cancelSeek()
{
    m_seekTimer.stop();
    const bool was = seeking();
    m_seekKey.clear();
    m_seekWaitingFor = -1;
    m_seekSteps = 0;
    if (was)
        emit seekingChanged();
}

void BrowseSessionController::stepSeek()
{
    if (m_seekKey.isEmpty())
        return;
    const QString target = m_seekKey;
    const bool descending = sortDescending();
    const int count = m_items.rowCount();
    // Rows at or after where the target's run begins, in listing order.
    auto atOrAfter
        = [&](const QString& key) { return descending ? (key < target || key.startsWith(target)) : key >= target; };

    // The tightest bracket the loaded rows give. How a server orders accents
    // and scripts is its own choice, so a row of another alphabet than the
    // target tells by where it lies, not by its text.
    const QString targetLabel = BrowseIndex::labelFor(target);
    const auto [letterStart, letterEnd] = m_index.spanForLabel(targetLabel);
    int lo = -1;
    int hi = count;
    QString loKey;
    QString hiKey;
    std::vector<std::pair<int, QString>> before;
    const auto& loaded = m_items.movies();
    for (int slot = 0; slot < static_cast<int>(loaded.size()); ++slot) {
        const int row = m_items.rowOfSlot(slot);
        const QString name = itemSortName(loaded[static_cast<size_t>(slot)]).trimmed();
        const QString key = BrowseIndex::sortKey(name);
        const QString label = BrowseIndex::labelFor(name);
        const bool accented = label != targetLabel && !key.isEmpty() && key.at(0) < u'\x80' && name.at(0) >= u'\x80';
        bool after = atOrAfter(key);
        if (accented || !BrowseIndex::sameAlphabet(label, targetLabel)) {
            if (row >= letterStart && row < letterEnd)
                continue;
            after = row >= letterEnd;
        }
        if (!after) {
            before.emplace_back(row, key);
        } else if (row < hi) {
            hi = row;
            hiKey = key;
        }
    }
    for (const auto& [row, key] : before) {
        if (row > lo && row < hi) {
            lo = row;
            loKey = key;
        }
    }

    const auto settle = [this, count](int row) {
        const int settled = std::clamp(row, 0, count - 1);
        cancelSeek();
        emit seekMoved(settled, true);
    };
    // Adjacent, or crossed where the server collates differently from us.
    if (hi <= lo + 1) {
        settle(hi);
        return;
    }
    if (++m_seekSteps > kMaxSeekSteps) {
        settle(hi);
        return;
    }

    // Narrow by the letter's span, then interpolate on the key's characters.
    const double targetPosition = keyPosition(target);
    const double ascendingStart = keyPosition(target.left(1));
    struct Bound {
        int row;
        double position;
    };
    Bound low { lo + 1, lo >= 0 ? keyPosition(loKey) : (descending ? 1.0 : 0.0) };
    Bound high { hi, hi < count ? keyPosition(hiKey) : (descending ? 0.0 : 1.0) };
    const double letterLowPosition = descending ? ascendingStart + 1.0 / 28 : ascendingStart;
    const double letterHighPosition = descending ? ascendingStart : ascendingStart + 1.0 / 28;
    if (letterStart > low.row && letterStart < high.row)
        low = { letterStart, letterLowPosition };
    if (letterEnd < high.row && letterEnd > low.row)
        high = { letterEnd, letterHighPosition };
    double share = 0.5;
    if (std::abs(high.position - low.position) > 1e-12)
        share = std::clamp((targetPosition - low.position) / (high.position - low.position), 0.0, 1.0);
    if (target.size() == 1 && letterStart > lo && letterStart < hi)
        share = 0;
    if (m_seekSteps > kGuessedSeekSteps) {
        low.row = lo + 1;
        high.row = hi;
        share = 0.5;
    }
    const int guess = std::clamp(
        static_cast<int>(std::lround(low.row + share * (high.row - low.row))), lo + 1, std::max(lo + 1, hi - 1));
    const int block = guess / m_blockSize * m_blockSize;
    // The view follows the guess, so that is where rows must stay loaded.
    const int span = std::max(0, m_viewLast - m_viewFirst);
    m_viewFirst = guess;
    m_viewLast = std::min(count - 1, guess + span);
    emit seekMoved(guess, false);
    if (!m_items.isSparse() || m_loadedBlocks.contains(block)) {
        settle(guess);
        return;
    }
    m_seekWaitingFor = block;
    m_wantedBlocks.erase(std::remove(m_wantedBlocks.begin(), m_wantedBlocks.end(), block), m_wantedBlocks.end());
    m_wantedBlocks.push_front(block);
    if (std::find(m_pendingBlocks.begin(), m_pendingBlocks.end(), block) == m_pendingBlocks.end()) {
        // A seek is what the viewer is waiting on; it goes ahead of the queue.
        m_pendingBlocks.push_back(block);
        m_wantedBlocks.pop_front();
        emit blockRequested(block);
    }
}

void BrowseSessionController::setLoadingMore(bool loading)
{
    if (m_loadingMore == loading)
        return;
    m_loadingMore = loading;
    emit pagingChanged();
}

bool BrowseSessionController::failLoad(const QString& message)
{
    setLoadingMore(viewportPending());
    if (m_items.rowCount() > 0) {
        scheduleMissing();
        return false;
    }
    const QString normalized
        = message.trimmed().isEmpty() ? tr("Spool could not complete this action. Try again.") : message.trimmed();
    if (m_loadError != normalized) {
        m_loadError = normalized;
        emit loadErrorChanged();
    }
    return true;
}

void BrowseSessionController::clearLoadError()
{
    if (m_loadError.isEmpty())
        return;
    m_loadError.clear();
    emit loadErrorChanged();
}

void BrowseSessionController::retry()
{
    clearLoadError();
    emit reloadRequested();
}

void BrowseSessionController::prefetchVisibleRange(int firstIndex, int lastIndex)
{
    if (firstIndex < 0 || lastIndex < firstIndex || m_items.rowCount() <= 0)
        return;
    if (m_items.isSparse()) {
        m_viewFirst = firstIndex;
        m_viewLast = lastIndex;
        scheduleBlocks();
        if (m_prefetch) {
            const std::vector<MovieItem> visible = m_items.loadedRange(firstIndex, lastIndex + 16);
            m_prefetch->prefetchPosters(
                visible, 0, static_cast<int>(visible.size()), LibraryPrefetchController::ImageKind::Poster, true);
        }
        return;
    }
    if (m_prefetch)
        m_prefetch->prefetchPosters(m_items.movies(), firstIndex, lastIndex - firstIndex + 1,
            LibraryPrefetchController::ImageKind::Poster, true);
    prefetchPageForIndex(lastIndex);
}

void BrowseSessionController::prefetchPageForIndex(int lastIndex)
{
    if (m_pageSize <= 0 || lastIndex < 0 || m_items.isSparse())
        return;
    // Maintain one and a half pages ahead of the visible tail. Waiting until
    // the highlight enters the newest page leaves too little network headroom
    // for accelerated navigation and visibly stalls at the loaded boundary.
    const int prefetchLead = m_pageSize + std::max(1, m_pageSize / 2);
    if (lastIndex >= std::max(0, m_nextStartIndex - prefetchLead))
        prefetchNextPage();
}

void BrowseSessionController::prefetchNextPage()
{
    if (!m_loadingMore && m_hasMore)
        emit moreItemsRequested();
}

void BrowseSessionController::enterLibrary(
    const LibraryItem& library, const QString& accountId, const QVariantMap& defaultQuery, const QString& seed)
{
    clearBrowseIdentity();
    m_seed = seed.isEmpty() ? newSeed() : seed;
    m_libraryId = library.id;
    m_libraryViewKey = libraryViewSettingsKey(accountId, library.id);
    m_libraryCollectionType = library.collectionType;
    m_title = library.name;
    m_viewKind = QStringLiteral("library");
    m_seriesId.clear();
    m_seasonId.clear();
    m_descriptor = BrowseDescriptor::library(library.id, library.collectionType, library.name);
    QSettings settings;
    if (!settings.contains(m_libraryViewKey)) {
        // The original view key hashed the pair together. Move the viewer's
        // choices once, when both opaque IDs are available again.
        const auto pair = QJsonDocument::fromVariant(QVariantList { accountId, library.id });
        const auto digest = QCryptographicHash::hash(pair.toJson(QJsonDocument::Compact), QCryptographicHash::Sha256);
        const auto previous = QStringLiteral("browse/libraryViews/v1/") + QString::fromLatin1(digest.toHex());
        if (settings.contains(previous)) {
            settings.setValue(m_libraryViewKey, settings.value(previous));
            settings.remove(previous);
        }
    }
    m_query = normalizedLibraryQuery(settings.value(m_libraryViewKey, defaultQuery).toMap());
    m_observedGenres.clear();
    m_observedYears.clear();
    m_filterOptions.clear();
    emit changed();
}

bool BrowseSessionController::enterItem(const MovieItem& item)
{
    BrowseDescriptor descriptor;
    QString viewKind;
    if (item.itemType == QStringLiteral("Playlist")) {
        descriptor = BrowseDescriptor::playlist(item.id, item.title);
        viewKind = QStringLiteral("playlist");
    } else if (item.itemType == QStringLiteral("BoxSet")) {
        descriptor = BrowseDescriptor::boxSet(item.id, item.title);
        viewKind = QStringLiteral("boxset");
    } else if (item.itemType == QStringLiteral("Folder") || item.itemType == QStringLiteral("PhotoAlbum")
        || item.itemType == QStringLiteral("MusicAlbum")) {
        descriptor = BrowseDescriptor::folderChildren(item.id, item.title);
        viewKind = QStringLiteral("folder");
    } else if (item.itemType == QStringLiteral("MusicArtist")) {
        descriptor = BrowseDescriptor::artistAlbums(item.id, item.title);
        viewKind = QStringLiteral("artist");
    } else {
        return false;
    }
    clearBrowseIdentity();
    m_descriptor = std::move(descriptor);
    m_viewKind = std::move(viewKind);
    m_title = item.title;
    m_query.clear();
    m_filterOptions.clear();
    emit changed();
    return true;
}

void BrowseSessionController::enterNamedCollection(
    const QString& viewKind, const QString& name, const QString& collectionType, const QString& accountId)
{
    clearBrowseIdentity();
    if (viewKind == QStringLiteral("genre"))
        m_descriptor = BrowseDescriptor::genre(name, collectionType, accountId);
    else if (viewKind == QStringLiteral("studio"))
        m_descriptor = BrowseDescriptor::studio(name, accountId);
    else
        m_descriptor = {};
    m_libraryCollectionType = collectionType;
    m_viewKind = viewKind;
    m_title = name;
    m_query.clear();
    m_filterOptions.clear();
    emit changed();
}

void BrowseSessionController::enterSearch(
    SearchSource *source, const QString& query, const QString& kind, const QString& title)
{
    enterNamedCollection("search", title, kind);
    clear();
    m_gridSearch = std::make_unique<SearchController>(source, m_ledger, m_prefetch);
    connect(m_gridSearch.get(), &SearchController::busyChanged, this, [this] { setLoadingMore(m_gridSearch->busy()); });
    connect(m_gridSearch.get(), &SearchController::resultsChanged, this, [this] {
        m_totalCount = m_items.count();
        emit pagingChanged();
    });
    emit changed();
    m_gridSearch->showKind(query, kind, &m_items);
}

void BrowseSessionController::setSort(const QString& sortBy, const QString& sortOrder)
{
    QVariantMap next = m_query;
    next.insert(QStringLiteral("sortBy"), sortBy.isEmpty() ? QStringLiteral("SortName") : sortBy);
    next.insert(QStringLiteral("sortOrder"),
        sortOrder == QStringLiteral("Descending") ? QStringLiteral("Descending") : QStringLiteral("Ascending"));
    requestQuery(std::move(next));
}

void BrowseSessionController::setQueryListValue(const QString& key, const QString& value, bool enabled)
{
    if (key.isEmpty() || value.isEmpty())
        return;
    QVariantMap next = m_query;
    QStringList values = libraryQueryStringList(next, key);
    values.removeAll(value);
    if (enabled)
        values.push_back(value);
    values.removeDuplicates();
    if (values.isEmpty())
        next.remove(key);
    else
        next.insert(key, values);
    requestQuery(std::move(next));
}

void BrowseSessionController::setYearRange(int from, int to)
{
    QVariantMap next = m_query;
    next.insert(QStringLiteral("yearFrom"), from);
    next.insert(QStringLiteral("yearTo"), to);
    requestQuery(std::move(next));
}

void BrowseSessionController::setQueryValue(const QString& key, const QVariant& value)
{
    if (key.isEmpty())
        return;
    QVariantMap next = m_query;
    if (!value.isValid() || value.isNull())
        next.remove(key);
    else
        next.insert(key, value);
    requestQuery(std::move(next));
}

void BrowseSessionController::clearFilters()
{
    if (m_libraryId.isEmpty())
        return;
    QVariantMap next;
    next.insert(
        QStringLiteral("sortBy"), m_query.value(QStringLiteral("sortBy"), QStringLiteral("SortName")).toString());
    next.insert(QStringLiteral("sortOrder"),
        m_query.value(QStringLiteral("sortOrder"), QStringLiteral("Ascending")).toString());
    requestQuery(std::move(next));
}

bool BrowseSessionController::setQuery(QVariantMap query)
{
    if (!m_libraryId.isEmpty())
        query = normalizedLibraryQuery(query);
    if (m_query == query)
        return false;
    m_query = std::move(query);
    m_seed = newSeed();
    resetPaging();
    if (!m_libraryId.isEmpty()) {
        QSettings settings;
        auto view = m_query;
        view.insert(QStringLiteral("version"), 1);
        if (m_query == defaultLibraryQuery({}))
            settings.remove(m_libraryViewKey);
        else
            settings.setValue(m_libraryViewKey, view);
    }
    emit changed();
    return true;
}

void BrowseSessionController::requestQuery(QVariantMap query)
{
    if (setQuery(std::move(query)))
        emit reloadRequested();
}

QVariantMap BrowseSessionController::filterOptions() const
{
    QVariantMap options = m_filterOptions;
    QStringList genres = libraryQueryStringList(options, QStringLiteral("genres"));
    for (const QString& genre : m_observedGenres) {
        if (!genres.contains(genre, Qt::CaseInsensitive))
            genres.append(genre);
    }
    genres.sort(Qt::CaseInsensitive);
    QStringList years = libraryQueryStringList(options, QStringLiteral("years"));
    for (const int year : m_observedYears)
        years.append(QString::number(year));
    years.removeDuplicates();
    years.sort();
    options.insert(QStringLiteral("genres"), genres);
    options.insert(QStringLiteral("years"), years);
    return options;
}

void BrowseSessionController::observeFilterFacets(const std::vector<MovieItem>& items)
{
    if (m_libraryId.isEmpty())
        return;
    const auto genreCount = m_observedGenres.size();
    const auto yearCount = m_observedYears.size();
    for (const MovieItem& item : items) {
        for (const QString& genre : item.genres) {
            if (m_observedGenres.size() >= 256)
                break;
            const QString name = genre.trimmed();
            if (!name.isEmpty() && name.size() <= 256)
                m_observedGenres.insert(name);
        }
        if (item.year >= kFirstLibraryYear && item.year <= kLastLibraryYear)
            m_observedYears.insert(item.year);
    }
    if (genreCount != m_observedGenres.size() || yearCount != m_observedYears.size())
        emit changed();
}

void BrowseSessionController::setFilterOptions(const QVariantMap& options)
{
    m_filterOptions = options;
    emit changed();
}

void BrowseSessionController::clearBrowseIdentity()
{
    ++m_visit;
    m_gridSearch.reset();
    resetPaging();
    m_libraryId.clear();
    m_libraryViewKey.clear();
    m_observedGenres.clear();
    m_observedYears.clear();
    m_libraryCollectionType.clear();
    m_seriesId.clear();
    m_seasonId.clear();
    m_descriptor = {};
}

} // namespace Spool
