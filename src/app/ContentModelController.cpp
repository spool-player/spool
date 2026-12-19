#include "ContentModelController.h"

#include "../common/AsyncTask.h"
#include "LibraryPrefetchController.h"

#include <QDebug>
#include <QHash>
#include <QSet>

#include <algorithm>
#include <utility>

namespace Spool {
namespace {
    const QString DetailItemScope = QStringLiteral("content-detail-item");
    const QString DetailRowsScope = QStringLiteral("content-detail-rows");
    const QString PersonScope = QStringLiteral("content-person");
}

ContentModelController::ContentModelController(Catalog *catalog, LibraryPrefetchController *prefetch, QObject *parent)
    : QObject(parent)
    , m_api(catalog)
    , m_prefetch(prefetch)
{
    const auto retry = [this] {
        if (!m_detailItemBusy && !m_detailRowsBusy && std::exchange(m_refreshAfterLoad, false))
            refreshItems([](const QString&) { return true; });
    };
    connect(this, &ContentModelController::detailItemChanged, this, retry);
    connect(this, &ContentModelController::detailRowsChanged, this, retry);
}

QVariantMap ContentModelController::detailMediaInfo(const QString& preferredAudioLanguage) const
{
    return formatMediaInfo(m_detailItem, preferredAudioLanguage);
}

QVariantMap ContentModelController::mediaInfoForItem(const MovieItem& item, const QString& preferredAudioLanguage) const
{
    return formatMediaInfo(item, preferredAudioLanguage);
}

QVariantList ContentModelController::personItemRows() const
{
    QVariantList rows;
    rows.reserve(static_cast<qsizetype>(m_personItemSections.size()));
    for (const PersonItemSection& section : m_personItemSections) {
        if (!section.model || section.model->rowCount() <= 0)
            continue;
        rows.push_back(QVariantMap {
            { QStringLiteral("title"), section.title },
            { QStringLiteral("kind"), section.kind },
            { QStringLiteral("model"), QVariant::fromValue(static_cast<QObject *>(section.model.get())) },
        });
    }
    return rows;
}

void ContentModelController::loadDetailRows(
    const QString& itemId, const QString& itemType, const QString& seriesId, const QString& seasonId)
{
    const RequestGeneration::Token generation = m_detailRowsGeneration.next();
    if (m_api && m_detailRowsBusy)
        m_api->cancelRequests(DetailRowsScope);
    m_detailRowsPending = 0;
    m_detailRowsBusy = false;
    m_detailContextInitialIndex = 0;
    m_detailSeasons.clear();
    m_detailSeasonOptions.clear();
    m_detailSimilarItems.clear();
    m_detailTrailers.clear();
    m_detailExtras.clear();

    if (itemId.isEmpty() || !m_api || !m_api->signedIn()) {
        emit detailRowsChanged();
        return;
    }

    const bool loadSeasons = itemType == QStringLiteral("Series");
    const bool loadEpisodes
        = (itemType == QStringLiteral("Episode") || itemType == QStringLiteral("Season")) && !seriesId.isEmpty();
    const bool loadSeasonOptions = loadEpisodes;
    const bool loadBoxSet = itemType == QStringLiteral("BoxSet");
    const bool loadAlbum = itemType == QStringLiteral("MusicAlbum");
    const bool loadContext = loadSeasons || loadEpisodes || loadBoxSet || loadAlbum;
    const bool loadRelatedMedia = itemType == QStringLiteral("Movie") || itemType == QStringLiteral("Series")
        || itemType == QStringLiteral("Season") || itemType == QStringLiteral("Episode");
    m_detailRowsBusy = true;
    m_detailRowsPending = 1 + (loadContext ? 1 : 0) + (loadSeasonOptions ? 1 : 0) + (loadRelatedMedia ? 2 : 0);
    emit detailRowsChanged();

    qInfo() << "detail rows: loading" << itemType << itemId << "context="
            << (loadSeasons           ? "seasons"
                       : loadEpisodes ? "episodes"
                       : loadBoxSet   ? "boxset"
                       : loadAlbum    ? "album"
                                      : "none");

    if (loadSeasons) {
        Async::runLatest(
            this, m_api->fetchSeasons(itemId, DetailRowsScope), m_detailRowsGeneration, generation,
            [this, generation, itemId](const std::vector<MovieItem>& seasons) {
                qInfo() << "detail rows: seasons loaded" << itemId << seasons.size();
                m_detailSeasons.setMovies(seasons);
                m_prefetch->prefetchPosters(seasons);
                emit detailRowsChanged();
                finishDetailRowLoad(generation);
            },
            [this, generation](const std::exception_ptr&) {
                qWarning("detail rows: seasons fetch failed");
                finishDetailRowLoad(generation);
            });
    } else if (loadEpisodes) {
        Async::runLatest(
            this, m_api->fetchEpisodes(seriesId, seasonId, DetailRowsScope), m_detailRowsGeneration, generation,
            [this, generation, seriesId, itemId, itemType](std::vector<MovieItem> episodes) {
                for (MovieItem& episode : episodes)
                    m_api->applyLocalPlaybackState(episode);
                qInfo() << "detail rows: episodes loaded" << seriesId << episodes.size();
                int initialIndex = episodicPlaybackStartIndex(episodes);
                if (initialIndex < 0) {
                    initialIndex = 0;
                    for (int index = 0; index < static_cast<int>(episodes.size()); ++index) {
                        if (episodes[static_cast<size_t>(index)].played)
                            initialIndex = index;
                    }
                }
                if (itemType == QStringLiteral("Episode")) {
                    const auto current = std::find_if(episodes.cbegin(), episodes.cend(),
                        [&itemId](const MovieItem& episode) { return itemCoversId(episode, itemId); });
                    if (current != episodes.cend()) {
                        initialIndex = static_cast<int>(std::distance(episodes.cbegin(), current));
                        if ((isMultiEpisode(*current) || current->coveredItemIds.size() > 1)
                            && itemCoversId(*current, m_detailItem.id)) {
                            const bool changed = m_detailItem.episodeNumber != current->episodeNumber
                                || m_detailItem.episodeNumberEnd != current->episodeNumberEnd
                                || m_detailItem.coveredItemIds != current->coveredItemIds
                                || (m_detailItem.episodeNumberEnd <= m_detailItem.episodeNumber
                                    && m_detailItem.title != current->title);
                            if (changed) {
                                m_detailItem.episodeNumber = current->episodeNumber;
                                m_detailItem.episodeNumberEnd = current->episodeNumberEnd;
                                m_detailItem.coveredItemIds = current->coveredItemIds;
                                m_detailItem.playedCoveredItemIds = current->playedCoveredItemIds;
                                m_detailItem.played = current->played;
                                if (!current->title.isEmpty())
                                    m_detailItem.title = current->title;
                                m_detailCache.insert(m_detailItem.id, m_detailItem);
                                emit detailItemChanged();
                            }
                        }
                    }
                }
                m_detailContextInitialIndex = initialIndex;
                m_detailSeasons.setMovies(std::move(episodes));
                m_prefetch->prefetchPosters(m_detailSeasons.movies());
                emit detailRowsChanged();
                finishDetailRowLoad(generation);
            },
            [this, generation](const std::exception_ptr&) {
                qWarning("detail rows: episodes fetch failed");
                finishDetailRowLoad(generation);
            });
    } else if (loadBoxSet) {
        Async::runLatest(
            this, m_api->fetchBrowsePage(BrowseDescriptor::boxSet(itemId), 0, 200, {}, std::nullopt, DetailRowsScope),
            m_detailRowsGeneration, generation,
            [this, generation, itemId](const PagedMovieItems& page) {
                qInfo() << "detail rows: box set children loaded" << itemId << page.items.size();
                m_detailSeasons.setMovies(page.items);
                m_prefetch->prefetchPosters(page.items);
                emit detailRowsChanged();
                finishDetailRowLoad(generation);
            },
            [this, generation](const std::exception_ptr&) {
                qWarning("detail rows: box set children fetch failed");
                finishDetailRowLoad(generation);
            });
    } else if (loadAlbum) {
        Async::runLatest(
            this,
            m_api->fetchBrowsePage(BrowseDescriptor::folderChildren(itemId), 0, 200, {}, std::nullopt, DetailRowsScope),
            m_detailRowsGeneration, generation,
            [this, generation, itemId](const PagedMovieItems& page) {
                qInfo() << "detail rows: album tracks loaded" << itemId << page.items.size();
                m_detailSeasons.setMovies(page.items);
                emit detailRowsChanged();
                finishDetailRowLoad(generation);
            },
            [this, generation](const std::exception_ptr&) {
                qWarning("detail rows: album tracks fetch failed");
                finishDetailRowLoad(generation);
            });
    }

    if (loadSeasonOptions) {
        Async::runLatest(
            this, m_api->fetchSeasons(seriesId, DetailRowsScope), m_detailRowsGeneration, generation,
            [this, generation, seriesId](const std::vector<MovieItem>& seasons) {
                qInfo() << "detail rows: season options loaded" << seriesId << seasons.size();
                m_detailSeasonOptions.setMovies(seasons);
                m_prefetch->prefetchPosters(seasons);
                emit detailRowsChanged();
                finishDetailRowLoad(generation);
            },
            [this, generation](const std::exception_ptr&) {
                qWarning("detail rows: season options fetch failed");
                finishDetailRowLoad(generation);
            });
    }

    if (loadRelatedMedia) {
        for (const auto& [kind, model] :
            { std::pair<QString, MovieGridModel *> { QStringLiteral("trailers"), &m_detailTrailers },
                std::pair<QString, MovieGridModel *> { QStringLiteral("extras"), &m_detailExtras } }) {
            Async::runLatest(
                this, m_api->fetchRelatedMedia(itemId, kind, DetailRowsScope), m_detailRowsGeneration, generation,
                [this, generation, model](const std::vector<MovieItem>& items) {
                    model->setMovies(items);
                    m_prefetch->prefetchPosters(items);
                    emit detailRowsChanged();
                    finishDetailRowLoad(generation);
                },
                [this, generation](const std::exception_ptr&) {
                    // An unavailable optional shelf must not hide the main
                    // item, its episodes, or other successful detail rows.
                    qWarning("detail rows: related media fetch failed");
                    finishDetailRowLoad(generation);
                });
        }
    }

    Async::runLatest(
        this, m_api->fetchSimilarItems(itemId, 24, DetailRowsScope), m_detailRowsGeneration, generation,
        [this, generation, itemId](const std::vector<MovieItem>& items) {
            qInfo() << "detail rows: similar loaded" << itemId << items.size();
            m_detailSimilarItems.setMovies(items);
            m_prefetch->prefetchPosters(items);
            emit detailRowsChanged();
            finishDetailRowLoad(generation);
        },
        [this, generation](const std::exception_ptr&) {
            qWarning("detail rows: similar fetch failed");
            finishDetailRowLoad(generation);
        });
}

void ContentModelController::loadItemDetail(const QString& itemId)
{
    fetchDetailItem(itemId, false);
}

void ContentModelController::fetchDetailItem(const QString& itemId, bool quiet)
{
    const RequestGeneration::Token generation = m_detailItemGeneration.next();
    if (m_api && m_detailItemBusy)
        m_api->cancelRequests(DetailItemScope);

    if (itemId.isEmpty() || !m_api || !m_api->signedIn()) {
        m_detailItem = {};
        m_detailItemBusy = false;
        emit detailItemChanged();
        return;
    }

    // Refreshing the item on screen keeps it there: blanking it until the
    // answer arrives made the page drop to its sparse route copy and back.
    // Another item starts from whatever was last fetched for it.
    if (m_detailItem.id != itemId) {
        m_detailItem = m_detailCache.value(itemId);
        if (!m_detailItem.id.isEmpty())
            m_api->applyLocalPlaybackState(m_detailItem);
    }
    m_detailItemBusy = true;
    emit detailItemChanged();

    Async::runLatest(
        this, m_api->fetchItemDetails(itemId, DetailItemScope), m_detailItemGeneration, generation,
        [this](MovieItem item) {
            m_api->applyLocalPlaybackState(item);
            if (item.itemType == QStringLiteral("Episode")) {
                const auto& seasonEpisodes = m_detailSeasons.movies();
                const auto collapsed
                    = std::find_if(seasonEpisodes.cbegin(), seasonEpisodes.cend(), [&item](const MovieItem& episode) {
                          return (isMultiEpisode(episode) || episode.coveredItemIds.size() > 1)
                              && (itemCoversId(episode, item.id) || itemsShareMediaFile(episode, item));
                      });
                if (collapsed != seasonEpisodes.cend()) {
                    item.episodeNumber = collapsed->episodeNumber;
                    item.episodeNumberEnd = collapsed->episodeNumberEnd;
                    item.coveredItemIds = collapsed->coveredItemIds;
                    item.playedCoveredItemIds = collapsed->playedCoveredItemIds;
                    item.played = collapsed->played;
                    item.resumeTicks = collapsed->resumeTicks;
                    item.favorite = collapsed->favorite;
                    if (!collapsed->title.isEmpty())
                        item.title = collapsed->title;
                }
            }
            if (m_detailCache.size() >= 48)
                m_detailCache.clear();
            m_detailCache.insert(item.id, item);
            m_detailItem = std::move(item);
            m_detailItemBusy = false;
            emit detailItemChanged();
        },
        [this, itemId, quiet](const std::exception_ptr& error) {
            if (m_detailItem.id != itemId)
                m_detailItem = {};
            m_detailItemBusy = false;
            emit detailItemChanged();
            if (!quiet)
                emit errorOccurred(exceptionMessage(error));
        });
}

void ContentModelController::loadPersonItems(const QString& personId)
{
    const RequestGeneration::Token generation = m_personItemsGeneration.next();
    if (m_api && m_personItemsBusy)
        m_api->cancelRequests(PersonScope);
    clearPersonItems();
    if (personId.isEmpty() || !m_api || !m_api->signedIn()) {
        m_personItemsBusy = false;
        emit personItemsChanged();
        return;
    }

    m_personItemsBusy = true;
    emit personItemsChanged();

    Async::runLatest(
        this, m_api->fetchItemsByPerson(personId, 4000, PersonScope), m_personItemsGeneration, generation,
        [this](PersonCredits credits) {
            setPersonCredits(std::move(credits));
            m_personItemsBusy = false;
            emit personItemsChanged();
        },
        [this](const std::exception_ptr& error) {
            clearPersonItems();
            m_personItemsBusy = false;
            emit personItemsChanged();
            emit errorOccurred(exceptionMessage(error));
        });
}

void ContentModelController::setPersonCredits(PersonCredits credits)
{
    clearPersonItems();

    QHash<QString, MovieItem> relatedSeries;
    for (MovieItem& series : credits.relatedSeries) {
        if (!series.id.isEmpty())
            relatedSeries.insert(series.id, std::move(series));
    }

    std::vector<MovieItem> movies;
    QHash<QString, MovieItem> showsById;
    QSet<QString> directShowCredits;
    QHash<QString, std::vector<MovieItem>> episodesBySeries;
    std::vector<MovieItem> ungroupedEpisodes;

    for (MovieItem& item : credits.items) {
        if (item.itemType == QStringLiteral("Movie")) {
            movies.push_back(std::move(item));
        } else if (item.itemType == QStringLiteral("Series")) {
            directShowCredits.insert(item.id);
            showsById.insert(item.id, std::move(item));
        } else if (item.itemType == QStringLiteral("Episode")) {
            if (item.seriesId.isEmpty())
                ungroupedEpisodes.push_back(std::move(item));
            else
                episodesBySeries[item.seriesId].push_back(std::move(item));
        }
    }

    struct SeasonGroup {
        QString seriesName;
        int seasonNumber = 0;
        std::vector<MovieItem> episodes;
    };
    std::vector<SeasonGroup> seasonGroups;

    for (auto seriesIt = episodesBySeries.begin(); seriesIt != episodesBySeries.end(); ++seriesIt) {
        const QString seriesId = seriesIt.key();
        std::vector<MovieItem>& episodes = seriesIt.value();
        const MovieItem related = relatedSeries.value(seriesId);
        const bool majorityCredit
            = related.recursiveItemCount > 0 && static_cast<int>(episodes.size()) * 2 > related.recursiveItemCount;
        if (directShowCredits.contains(seriesId) || majorityCredit) {
            if (!showsById.contains(seriesId)) {
                MovieItem show = related;
                if (show.id.isEmpty()) {
                    const MovieItem& sample = episodes.front();
                    show.id = seriesId;
                    show.title = sample.seriesName;
                    show.itemType = QStringLiteral("Series");
                    show.posterTag = sample.seriesPrimaryImageTag;
                }
                showsById.insert(seriesId, std::move(show));
            }
            continue;
        }

        QHash<int, std::vector<MovieItem>> seasons;
        for (MovieItem& episode : episodes)
            seasons[episode.seasonNumber].push_back(std::move(episode));
        for (auto seasonIt = seasons.begin(); seasonIt != seasons.end(); ++seasonIt) {
            std::vector<MovieItem>& seasonEpisodes = seasonIt.value();
            std::sort(seasonEpisodes.begin(), seasonEpisodes.end(),
                [](const MovieItem& left, const MovieItem& right) { return left.episodeNumber < right.episodeNumber; });
            const QString seriesName = !related.title.isEmpty() ? related.title : seasonEpisodes.front().seriesName;
            seasonGroups.push_back(SeasonGroup { seriesName, seasonIt.key(), std::move(seasonEpisodes) });
        }
    }

    auto byTitle = [](const MovieItem& left, const MovieItem& right) {
        return QString::localeAwareCompare(left.title, right.title) < 0;
    };
    std::sort(movies.begin(), movies.end(), byTitle);
    std::vector<MovieItem> shows;
    shows.reserve(static_cast<size_t>(showsById.size()));
    for (auto it = showsById.begin(); it != showsById.end(); ++it)
        shows.push_back(std::move(it.value()));
    std::sort(shows.begin(), shows.end(), byTitle);
    std::sort(seasonGroups.begin(), seasonGroups.end(), [](const SeasonGroup& left, const SeasonGroup& right) {
        const int nameOrder = QString::localeAwareCompare(left.seriesName, right.seriesName);
        return nameOrder != 0 ? nameOrder < 0 : left.seasonNumber < right.seasonNumber;
    });

    auto appendSection = [this](QString title, QString kind, std::vector<MovieItem> items) {
        if (items.empty())
            return;
        auto model = std::make_unique<MovieGridModel>();
        model->setMovies(std::move(items));
        m_prefetch->prefetchPosters(model->movies());
        m_personItemSections.push_back(PersonItemSection { std::move(title), std::move(kind), std::move(model) });
    };

    appendSection(QStringLiteral("Movies"), QStringLiteral("poster"), std::move(movies));
    appendSection(QStringLiteral("Shows"), QStringLiteral("poster"), std::move(shows));
    for (SeasonGroup& group : seasonGroups) {
        const QString seasonName
            = group.seasonNumber > 0 ? QStringLiteral("Season %1").arg(group.seasonNumber) : QStringLiteral("Specials");
        appendSection(QStringLiteral("%1 · %2").arg(group.seriesName, seasonName), QStringLiteral("landscape"),
            std::move(group.episodes));
    }
    appendSection(QStringLiteral("TV Episodes"), QStringLiteral("landscape"), std::move(ungroupedEpisodes));
}

void ContentModelController::clearPersonItems()
{
    m_personItemSections.clear();
}

void ContentModelController::prepareLinkedItem(const QString& itemId, const QString& title, const QString& itemType,
    const QString& seriesId, const QString& seriesName, const QString& seasonId)
{
    MovieItem item;
    item.id = itemId;
    item.title = title;
    item.itemType = itemType;
    item.seriesId = seriesId;
    item.seriesName = seriesName;
    item.seasonId = seasonId;
    m_linkedItems.setMovies({ std::move(item) });
}

void ContentModelController::updateResumeTicks(const QString& itemId, qint64 positionTicks)
{
    if (itemId.isEmpty() || positionTicks < 0)
        return;
    if (m_api)
        m_api->recordLocalResumeTicks(itemId, positionTicks);
    if (itemCoversId(m_detailItem, itemId)) {
        const qint64 ticks = normalizedResumeTicks(positionTicks, m_detailItem.runtimeTicks);
        if (m_detailItem.resumeTicks != ticks) {
            m_detailItem.resumeTicks = ticks;
            emit detailItemChanged();
        }
    }
    m_linkedItems.updateResumeTicks(itemId, positionTicks);
    m_detailSeasons.updateResumeTicks(itemId, positionTicks);
    m_detailSeasonOptions.updateResumeTicks(itemId, positionTicks);
    m_detailSimilarItems.updateResumeTicks(itemId, positionTicks);
    m_detailTrailers.updateResumeTicks(itemId, positionTicks);
    m_detailExtras.updateResumeTicks(itemId, positionTicks);
    for (PersonItemSection& section : m_personItemSections)
        section.model->updateResumeTicks(itemId, positionTicks);
}

void ContentModelController::updateFavorite(const QString& itemId, bool favorite)
{
    if (!itemId.isEmpty() && itemCoversId(m_detailItem, itemId) && m_detailItem.favorite != favorite) {
        m_detailItem.favorite = favorite;
        emit detailItemChanged();
    }
    if (const auto cached = m_detailCache.find(itemId); cached != m_detailCache.end())
        cached->favorite = favorite;
    m_linkedItems.updateFavorite(itemId, favorite);
    m_detailSeasons.updateFavorite(itemId, favorite);
    m_detailSeasonOptions.updateFavorite(itemId, favorite);
    m_detailSimilarItems.updateFavorite(itemId, favorite);
    m_detailTrailers.updateFavorite(itemId, favorite);
    m_detailExtras.updateFavorite(itemId, favorite);
    for (PersonItemSection& section : m_personItemSections)
        section.model->updateFavorite(itemId, favorite);
}

void ContentModelController::updatePlayed(const QString& itemId, bool played)
{
    if (itemId.isEmpty())
        return;
    if (m_api)
        m_api->recordLocalPlayed(itemId, played);
    if (setItemPlayedState(m_detailItem, itemId, played))
        emit detailItemChanged();
    m_linkedItems.updatePlayed(itemId, played);
    m_detailSeasons.updatePlayed(itemId, played);
    m_detailSeasonOptions.updatePlayed(itemId, played);
    m_detailSimilarItems.updatePlayed(itemId, played);
    m_detailTrailers.updatePlayed(itemId, played);
    m_detailExtras.updatePlayed(itemId, played);
    for (PersonItemSection& section : m_personItemSections)
        section.model->updatePlayed(itemId, played);
}

void ContentModelController::refreshItems(const std::function<bool(const QString&)>& changed)
{
    m_detailCache.removeIf([&changed](const auto& entry) { return changed(entry.key()); });
    if (!m_api || !m_api->signedIn())
        return;
    if (m_detailItemBusy || m_detailRowsBusy) {
        m_refreshAfterLoad = true;
        return;
    }
    const auto covered = [&changed](const MovieItem& item) {
        const QStringList ids = itemCoveredIds(item);
        return std::any_of(ids.cbegin(), ids.cend(), changed);
    };
    if (!m_detailItem.id.isEmpty() && covered(m_detailItem))
        fetchDetailItem(m_detailItem.id, true);

    QStringList rows;
    for (const MovieItem& item : m_detailSeasons.movies()) {
        if (covered(item))
            rows.append(itemCoveredIds(item));
    }
    if (rows.isEmpty())
        return;
    Async::runLatest(
        this, m_api->fetchItemsByIds(std::move(rows)), m_detailRowsGeneration, m_detailRowsGeneration.current(),
        [this](std::vector<MovieItem> items) {
            for (auto& item : items)
                m_api->applyLocalPlaybackState(item);
            for (const auto& item : collapseMultiEpisodeItems(std::move(items))) {
                for (const auto& id : itemCoveredIds(item))
                    m_detailSeasons.updatePlayed(id, item.played || item.playedCoveredItemIds.contains(id));
                if (item.coveredItemIds.size() > 1 && itemCoversId(item, m_detailItem.id)) {
                    m_detailItem.played = item.played;
                    m_detailItem.playedCoveredItemIds = item.playedCoveredItemIds;
                    m_detailItem.resumeTicks = item.resumeTicks;
                    m_detailItem.favorite = item.favorite;
                    m_detailCache.insert(m_detailItem.id, m_detailItem);
                    emit detailItemChanged();
                }
                m_detailSeasons.updateResumeTicks(item.id, item.resumeTicks);
                m_detailSeasons.updateFavorite(item.id, item.favorite);
            }
        },
        [](const std::exception_ptr&) { qWarning("detail rows: changed items fetch failed"); });
}

void ContentModelController::cancelDetailRequests()
{
    m_refreshAfterLoad = false;
    m_detailRowsGeneration.invalidate();
    m_detailItemGeneration.invalidate();
    if (std::exchange(m_detailRowsBusy, false)) {
        m_detailRowsPending = 0;
        m_api->cancelRequests(DetailRowsScope);
        emit detailRowsChanged();
    }
    if (std::exchange(m_detailItemBusy, false)) {
        m_api->cancelRequests(DetailItemScope);
        emit detailItemChanged();
    }
}

void ContentModelController::cancelPersonRequests()
{
    m_personItemsGeneration.invalidate();
    if (std::exchange(m_personItemsBusy, false)) {
        m_api->cancelRequests(PersonScope);
        emit personItemsChanged();
    }
}

void ContentModelController::reset()
{
    cancelDetailRequests();
    cancelPersonRequests();

    m_detailSeasons.clear();
    m_detailSeasonOptions.clear();
    m_detailSimilarItems.clear();
    m_detailTrailers.clear();
    m_detailExtras.clear();
    clearPersonItems();
    m_linkedItems.clear();
    if (m_api)
        m_api->clearLocalPlaybackState();
    m_detailItem = {};
    m_detailCache.clear();
    m_detailItemBusy = false;
    m_detailRowsBusy = false;
    m_detailContextInitialIndex = 0;
    m_detailRowsPending = 0;
    m_personItemsBusy = false;

    emit detailRowsChanged();
    emit detailItemChanged();
    emit personItemsChanged();
}

void ContentModelController::finishDetailRowLoad(RequestGeneration::Token generation)
{
    if (!m_detailRowsGeneration.isCurrent(generation) || m_detailRowsPending <= 0) {
        return;
    }

    --m_detailRowsPending;
    if (m_detailRowsPending == 0) {
        m_detailRowsBusy = false;
        emit detailRowsChanged();
    }
}

} // namespace Spool
