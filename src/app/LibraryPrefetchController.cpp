#include "LibraryPrefetchController.h"

#include "../common/AsyncTask.h"
#include "../provider/ItemStateLedger.h"
#include "ArtworkPrefetcher.h"
#include "LibraryQuery.h"

#include <QDateTime>
#include <QDebug>

#include <algorithm>
#include <utility>

namespace Spool {

namespace {

    constexpr int kLibraryPageSize = 100;
    const QString PrefetchScope = QStringLiteral("library-prefetch");
    constexpr int kBackgroundLibraryPrefetchLimit = 3;

} // namespace

LibraryPrefetchController::LibraryPrefetchController(
    Catalog *catalog, ItemStateLedger *ledger, ArtworkPrefetcher *artwork, QObject *parent)
    : QObject(parent)
    , ItemStateFollower(ledger)
    , m_api(catalog)
    , m_artwork(artwork)
{
    setFetchedAgain();
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &LibraryPrefetchController::startNext);
}

void LibraryPrefetchController::stop()
{
    m_generation.invalidate();
    if (m_active)
        m_api->cancelRequests(PrefetchScope);
    m_timer.stop();
    m_queue.clear();
    m_index = 0;
    m_active = false;
}

// A scope change (account or library availability) drops the stored pages;
// merely navigating away only stops the queue via stop().
void LibraryPrefetchController::reset()
{
    stop();
    m_pages.clear();
    m_pageStoredAtMs.clear();
    m_cachedKeys.clear();
}

void LibraryPrefetchController::setPaused(bool paused)
{
    if (m_paused == paused)
        return;
    m_paused = paused;
    if (m_paused) {
        m_timer.stop();
        if (m_active) {
            m_generation.invalidate();
            if (m_api)
                m_api->cancelRequests(PrefetchScope);
            m_active = false;
            if (m_index > 0)
                --m_index;
        }
        return;
    }
    if (!m_active && hasPendingUncached())
        m_timer.start(m_idleDelayMs);
}

void LibraryPrefetchController::setIdleDelayMs(int ms)
{
    m_idleDelayMs = std::max(0, ms);
}

void LibraryPrefetchController::setStepDelayMs(int ms)
{
    m_stepDelayMs = std::max(0, ms);
}

bool LibraryPrefetchController::hasPendingUncached() const
{
    for (int index = std::max(0, m_index); index < static_cast<int>(m_queue.size()); ++index) {
        if (!m_cachedKeys.contains(m_queue[static_cast<size_t>(index)].cacheKey))
            return true;
    }
    return false;
}

void LibraryPrefetchController::schedule(const std::vector<LibraryItem>& libraries, const QStringList& recentLibraryIds)
{
    stop();
    if (!m_api || !m_api->signedIn())
        return;

    std::vector<LibraryItem> selected;
    selected.reserve(kBackgroundLibraryPrefetchLimit);
    QSet<QString> selectedIds;

    auto trySelect = [&selected, &selectedIds](const LibraryItem& library) {
        if (selected.size() >= static_cast<size_t>(kBackgroundLibraryPrefetchLimit))
            return;
        if (!supportsLatestLibraryRow(library) || selectedIds.contains(library.id))
            return;
        selectedIds.insert(library.id);
        selected.push_back(library);
    };

    for (const QString& recentId : recentLibraryIds) {
        const auto it = std::find_if(libraries.begin(), libraries.end(),
            [&recentId](const LibraryItem& library) { return library.id == recentId; });
        if (it != libraries.end())
            trySelect(*it);
    }
    // A Home-only library's grid opens only from its row, so it is warmed
    // once the viewer has opened it rather than taking a general slot.
    for (const LibraryItem& library : libraries) {
        if (!library.homeOnly)
            trySelect(library);
    }

    QSet<QString> retainedKeys;
    for (const LibraryItem& library : selected) {
        const QString key = libraryCacheKey(library);
        retainedKeys.insert(key);
        if (!m_cachedKeys.contains(key)) {
            m_queue.push_back(PrefetchRequest {
                BrowseDescriptor::library(library.id, library.collectionType, library.name),
                key,
                library.name,
            });
        }
    }

    for (auto it = m_pages.begin(); it != m_pages.end();) {
        if (retainedKeys.contains(it.key())) {
            ++it;
        } else {
            m_pageStoredAtMs.remove(it.key());
            it = m_pages.erase(it);
        }
    }
    m_cachedKeys.intersect(retainedKeys);

    if (m_queue.empty())
        return;

    qInfo() << "library prefetch: scheduled" << m_queue.size() << "libraries for post-launch idle";
    if (!m_paused)
        m_timer.start(m_idleDelayMs);
}

std::optional<PagedMovieItems> LibraryPrefetchController::cachedPage(const QString& cacheKey) const
{
    const auto it = m_pages.constFind(cacheKey);
    if (it == m_pages.constEnd())
        return std::nullopt;
    return it.value();
}

void LibraryPrefetchController::applyUserState(const QString& itemId, const UserState& state)
{
    for (PagedMovieItems& page : m_pages) {
        for (MovieItem& item : page.items)
            setItemUserState(item, itemId, state);
    }
}

void LibraryPrefetchController::visitItems(const ItemVisitor& visit) const
{
    for (const PagedMovieItems& page : m_pages)
        std::for_each(page.items.cbegin(), page.items.cend(), visit);
}

void LibraryPrefetchController::storePage(const QString& cacheKey, const PagedMovieItems& page)
{
    if (cacheKey.isEmpty() || missingFirstPage(page))
        return;
    m_pages.insert(cacheKey, page);
    m_pageStoredAtMs.insert(cacheKey, QDateTime::currentMSecsSinceEpoch());
    m_cachedKeys.insert(cacheKey);
    if (m_index >= 0 && m_index < static_cast<int>(m_queue.size())) {
        m_queue.erase(std::remove_if(m_queue.begin() + m_index, m_queue.end(),
                          [&cacheKey](const PrefetchRequest& request) { return request.cacheKey == cacheKey; }),
            m_queue.end());
    }
    if (!m_active && !hasPendingUncached())
        m_timer.stop();
}

qint64 LibraryPrefetchController::pageAgeMs(const QString& cacheKey) const
{
    const auto it = m_pageStoredAtMs.constFind(cacheKey);
    if (it == m_pageStoredAtMs.constEnd())
        return -1;
    return std::max<qint64>(0, QDateTime::currentMSecsSinceEpoch() - it.value());
}

void LibraryPrefetchController::expirePage(const QString& cacheKey)
{
    m_pageStoredAtMs.remove(cacheKey);
}

void LibraryPrefetchController::expirePages()
{
    m_pageStoredAtMs.clear();
}

void LibraryPrefetchController::prefetchPosters(
    const std::vector<MovieItem>& items, int firstIndex, int visibleCount, ImageKind imageKind, bool retarget)
{
    if (!m_artwork || (items.empty() && !retarget))
        return;

    const int begin = std::clamp(firstIndex, 0, static_cast<int>(items.size()));
    const int windowSize = std::max(1, visibleCount) + m_imagePrefetchAheadItems;
    const int end = std::min(static_cast<int>(items.size()), begin + windowSize);
    QStringList urls;
    urls.reserve(end - begin);

    for (int index = begin; index < end; ++index) {
        const MovieItem& item = items[static_cast<size_t>(index)];
        const QString url = m_artwork->itemUrl(item, imageKind == ImageKind::Landscape);
        if (!url.isEmpty())
            urls.push_back(url);
    }

    if (!urls.isEmpty() || retarget)
        m_artwork->prefetch(urls, retarget);
}

void LibraryPrefetchController::startNext()
{
    if (m_paused || m_active || !m_api || !m_api->signedIn())
        return;
    while (m_index >= 0 && m_index < static_cast<int>(m_queue.size())
        && m_cachedKeys.contains(m_queue[static_cast<size_t>(m_index)].cacheKey)) {
        ++m_index;
    }
    if (m_index < 0 || m_index >= static_cast<int>(m_queue.size()))
        return;

    const RequestGeneration::Token generation = m_generation.next();
    const PrefetchRequest request = m_queue[static_cast<size_t>(m_index++)];
    m_active = true;
    qInfo() << "library prefetch: fetching" << request.title << request.cacheKey;

    Async::runLatest(
        this, m_api->fetchBrowsePage(request.descriptor, 0, kLibraryPageSize, {}, std::nullopt, PrefetchScope),
        m_generation, generation,
        [this, request](const PagedMovieItems& page) {
            qInfo() << "library prefetch: cached" << request.title << page.items.size();
            storePage(request.cacheKey, page);
            m_active = false;
            if (!m_paused && hasPendingUncached())
                m_timer.start(m_stepDelayMs);
        },
        [this](const std::exception_ptr&) {
            qWarning("library prefetch: failed");
            stop();
        });
}

} // namespace Spool
