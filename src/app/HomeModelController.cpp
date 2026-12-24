#include "HomeModelController.h"

#include "../cache/DatabaseManager.h"
#include "../common/AsyncTask.h"
#include "../common/MetaJson.h"
#include "LibraryPrefetchController.h"
#include "LibraryQuery.h"
#include "SettingsController.h"

#include <QDebug>
#include <QHash>
#include <QJsonArray>
#include <QPointer>
#include <QQmlEngine>
#include <QSet>
#include <QStringList>
#include <QVariantMap>

#include <algorithm>
#include <utility>

namespace Spool {

namespace {
    constexpr int kHomePayloadSchemaVersion = 16;

    // Cover art is square; cropping it to a poster or a thumbnail throws away
    // the edges of the artwork the way the album was meant to be seen.
    bool latestRowPrefersSquare(const LibraryItem& library, const std::vector<MovieItem>& items)
    {
        if (!items.empty()) {
            const QString& type = items.front().itemType;
            return type == QStringLiteral("MusicAlbum") || type == QStringLiteral("Audio")
                || type == QStringLiteral("MusicArtist");
        }
        return library.collectionType == QStringLiteral("music");
    }

    bool latestRowPrefersLandscape(const LibraryItem& library, const std::vector<MovieItem>& items)
    {
        if (!items.empty()) {
            const QString& type = items.front().itemType;
            if (type == QStringLiteral("Video"))
                return true;
            if (type == QStringLiteral("Movie") || type == QStringLiteral("Series") || type == QStringLiteral("Season")
                || type == QStringLiteral("Episode"))
                return false;
        }
        return library.collectionType != QStringLiteral("movies")
            && library.collectionType != QStringLiteral("tvshows");
    }

    QString latestRowKind(const LibraryItem& library, const std::vector<MovieItem>& items)
    {
        if (latestRowPrefersSquare(library, items))
            return QStringLiteral("square");
        return latestRowPrefersLandscape(library, items) ? QStringLiteral("landscape") : QStringLiteral("poster");
    }

    void removePlayedItem(MovieGridModel& model, const QString& itemId)
    {
        std::vector<MovieItem> items = model.movies();
        const auto oldSize = items.size();
        items.erase(std::remove_if(items.begin(), items.end(),
                        [&itemId](const MovieItem& item) { return itemCoversId(item, itemId) && item.played; }),
            items.end());
        if (items.size() == oldSize)
            return;
        model.setMovies(items);
    }

    std::vector<MovieItem> groupLatestItems(const LibraryItem& library, std::vector<MovieItem> items)
    {
        if (library.collectionType == QStringLiteral("music")) {
            QSet<QString> emittedAlbums;
            std::vector<MovieItem> grouped;
            grouped.reserve(items.size());
            for (MovieItem& item : items) {
                if (item.itemType != QStringLiteral("Audio") || item.albumId.isEmpty()) {
                    grouped.push_back(std::move(item));
                    continue;
                }
                if (emittedAlbums.contains(item.albumId))
                    continue;
                emittedAlbums.insert(item.albumId);
                MovieItem album;
                album.id = item.albumId;
                album.title = item.album.isEmpty() ? item.title : item.album;
                album.itemType = QStringLiteral("MusicAlbum");
                album.album = album.title;
                album.albumId = item.albumId;
                album.albumArtist = item.albumArtist;
                album.posterTag = item.albumPrimaryImageTag;
                grouped.push_back(std::move(album));
            }
            return grouped;
        }
        if (library.collectionType != QStringLiteral("tvshows"))
            return items;

        QHash<QString, QList<int>> episodeNumbers;
        for (const MovieItem& item : items) {
            if (item.itemType != QStringLiteral("Episode") || item.seriesId.isEmpty())
                continue;
            const QString seasonKey = !item.seasonId.isEmpty() ? item.seasonId : QString::number(item.seasonNumber);
            auto& bucket = episodeNumbers[item.seriesId + QLatin1Char('/') + seasonKey];
            const int end = effectiveEpisodeEnd(item);
            if (item.episodeNumber > 0 && end > item.episodeNumber && end - item.episodeNumber <= 100) {
                for (int number = item.episodeNumber; number <= end; ++number)
                    bucket.push_back(number);
            } else {
                bucket.push_back(item.episodeNumber);
            }
        }

        QSet<QString> emittedSeasons;
        std::vector<MovieItem> grouped;
        grouped.reserve(items.size());
        for (MovieItem& item : items) {
            if (item.itemType != QStringLiteral("Episode") || item.seriesId.isEmpty()) {
                grouped.push_back(std::move(item));
                continue;
            }

            const QString seasonKey = !item.seasonId.isEmpty() ? item.seasonId : QString::number(item.seasonNumber);
            const QString groupKey = item.seriesId + QLatin1Char('/') + seasonKey;
            if (emittedSeasons.contains(groupKey))
                continue;
            emittedSeasons.insert(groupKey);

            QList<int> numbers = episodeNumbers.value(groupKey);
            numbers.removeAll(0);
            std::sort(numbers.begin(), numbers.end());
            numbers.erase(std::unique(numbers.begin(), numbers.end()), numbers.end());
            MovieItem series;
            series.id = item.seriesId;
            series.title = item.seriesName.isEmpty() ? item.title : item.seriesName;
            series.posterTag = item.seriesPrimaryImageTag;
            series.itemType = QStringLiteral("Series");
            if (numbers.size() > 1 && numbers.back() - numbers.front() + 1 == numbers.size()) {
                series.episodeLabel = QStringLiteral("S%1 · E%2-E%3")
                                          .arg(item.seasonNumber, 2, 10, QLatin1Char('0'))
                                          .arg(numbers.front(), 2, 10, QLatin1Char('0'))
                                          .arg(numbers.back(), 2, 10, QLatin1Char('0'));
            }
            grouped.push_back(std::move(series));
        }
        return grouped;
    }

    QJsonArray movieArrayToJson(const std::vector<MovieItem>& items)
    {
        QJsonArray array;
        for (const MovieItem& item : items)
            array.push_back(metaToJson(item));
        return array;
    }

    std::vector<MovieItem> movieArrayFromJson(const QJsonArray& array)
    {
        std::vector<MovieItem> items;
        items.reserve(array.size());
        for (const QJsonValue& value : array) {
            MovieItem item = metaFromJson<MovieItem>(value.toObject());
            if (!item.id.isEmpty())
                items.push_back(std::move(item));
        }
        return items;
    }

    constexpr auto kHiddenProvidersKey = "home/hiddenProviderIds";

    QStringList parseProviderIds(const QString& value)
    {
        QStringList ids = value.split(QLatin1Char(','), Qt::SkipEmptyParts);
        ids.sort();
        ids.removeDuplicates();
        return ids;
    }
} // namespace

HomeLibraryModel::HomeLibraryModel(LibraryListModel& libraries, const HomeModelController& home)
    : m_libraries(libraries)
    , m_home(home)
{
    setSourceModel(&libraries);
    connect(this, &QAbstractItemModel::rowsInserted, this, &HomeLibraryModel::countChanged);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &HomeLibraryModel::countChanged);
    connect(this, &QAbstractItemModel::modelReset, this, &HomeLibraryModel::countChanged);
    connect(&libraries, &LibraryListModel::hiddenLibrariesChanged, this, &HomeLibraryModel::hiddenLibrariesChanged);
}

QVariantMap HomeLibraryModel::get(int row) const
{
    return m_libraries.get(mapToSource(index(row, 0)).row());
}

bool HomeLibraryModel::moveLibrary(int from, int to)
{
    return m_libraries.moveLibrary(mapToSource(index(from, 0)).row(), mapToSource(index(to, 0)).row());
}

bool HomeLibraryModel::isHidden(const QString& libraryId) const
{
    return m_libraries.isHidden(libraryId);
}

bool HomeLibraryModel::hasHiddenLibraries() const
{
    const auto& libraries = m_libraries.libraries();
    return std::any_of(libraries.cbegin(), libraries.cend(), [this](const LibraryItem& library) {
        return m_libraries.isHidden(library.id) && m_home.includesItem(library.id);
    });
}

void HomeLibraryModel::refreshScope()
{
    beginFilterChange();
    endFilterChange(Direction::Rows);
    emit hiddenLibrariesChanged();
}

bool HomeLibraryModel::filterAcceptsRow(int row, const QModelIndex& parent) const
{
    return !parent.isValid() && m_home.includesItem(m_libraries.libraryAt(row).id);
}

HomeModelController::HomeModelController(DatabaseManager *database, Catalog *catalog,
    LibraryPrefetchController *prefetch, LibraryListModel& libraries, QObject *parent)
    : QObject(parent)
    , m_database(database)
    , m_api(catalog)
    , m_prefetch(prefetch)
    , m_sources(dynamic_cast<SourceHub *>(catalog))
    , m_libraries(libraries, *this)
{
    if (m_sources) {
        if (m_database)
            connect(m_sources, &SourceHub::homeAccountRemoved, m_database, &DatabaseManager::clearHomePayloads,
                Qt::UniqueConnection);
        m_providerAccountScopeKey = m_sources->homeScopeKey(m_homeQuery);
        connect(m_sources, &SourceHub::homeProvidersChanged, this, &HomeModelController::updateProviderScope);
    }
    // Hiding or restoring a Home-only library adds or drops its only surface.
    connect(&libraries, &LibraryListModel::hiddenLibraryIdsChanged, this, [this] {
        if (!m_allLibraries.empty() && rowLibraries(m_allLibraries) != m_rowLibraries)
            refresh(m_allLibraries);
    });
}

std::vector<LibraryItem> HomeModelController::rowLibraries(const std::vector<LibraryItem>& libraries) const
{
    std::vector<LibraryItem> rows;
    rows.reserve(libraries.size());
    for (const LibraryItem& library : libraries) {
        if (!library.homeOnly || !m_libraries.isHidden(library.id))
            rows.push_back(library);
    }
    return rows;
}

QVariantList HomeModelController::providerChoices() const
{
    if (!m_sources)
        return {};
    QVariantList choices = m_sources->homeProviderChoices();
    int shownWithProfiles = 0;
    for (QVariant& value : choices) {
        QVariantMap choice = value.toMap();
        const bool shown = !m_hiddenProviderIds.contains(choice.value(QStringLiteral("id")).toString());
        choice.insert(QStringLiteral("shown"), shown);
        if (shown && choice.value(QStringLiteral("profiles")).toInt() > 0)
            ++shownWithProfiles;
        value = choice;
    }
    for (QVariant& value : choices) {
        QVariantMap choice = value.toMap();
        choice.insert(QStringLiteral("required"),
            shownWithProfiles == 1 && choice.value(QStringLiteral("shown")).toBool()
                && choice.value(QStringLiteral("profiles")).toInt() > 0);
        value = choice;
    }
    return choices;
}

void HomeModelController::attachSettings(SettingsController *settings)
{
    m_settings = settings;
    connect(settings, &SettingsController::settingChanged, this, [this](const QString& key) {
        if (key == QLatin1String(kHiddenProvidersKey))
            setHiddenProviderIds(parseProviderIds(m_settings->value(key).toString()));
    });
    setHiddenProviderIds(parseProviderIds(settings->value(QLatin1String(kHiddenProvidersKey)).toString()));
}

bool HomeModelController::setProviderShown(const QString& moduleId, bool shown)
{
    if (moduleId.isEmpty() || shown != m_hiddenProviderIds.contains(moduleId))
        return true;
    if (!shown) {
        for (const QVariant& value : providerChoices()) {
            const QVariantMap choice = value.toMap();
            if (choice.value(QStringLiteral("id")).toString() == moduleId
                && choice.value(QStringLiteral("required")).toBool())
                return false;
        }
    }
    QStringList next = m_hiddenProviderIds;
    if (shown)
        next.removeAll(moduleId);
    else
        next.push_back(moduleId);
    storeHiddenProviderIds(next);
    return true;
}

void HomeModelController::showAllProviders()
{
    storeHiddenProviderIds({});
}

void HomeModelController::storeHiddenProviderIds(const QStringList& moduleIds)
{
    const QString value = parseProviderIds(moduleIds.join(QLatin1Char(','))).join(QLatin1Char(','));
    if (m_settings)
        m_settings->setValue(QLatin1String(kHiddenProvidersKey), value);
    else
        setHiddenProviderIds(parseProviderIds(value));
}

void HomeModelController::setHiddenProviderIds(QStringList moduleIds)
{
    if (m_hiddenProviderIds == moduleIds)
        return;
    m_hiddenProviderIds = std::move(moduleIds);
    updateProviderScope();
}

bool HomeModelController::includesItem(const QString& scopedId) const
{
    return !m_sources || m_sources->containsHomeItem(m_homeQuery, scopedId);
}

void HomeModelController::updateProviderScope()
{
    const QStringList previousHidden = m_homeQuery.hiddenModuleIds;
    if (m_sources) {
        const QVariantMap status = m_sources->homeProviderStatus(m_hiddenProviderIds);
        m_homeQuery.hiddenModuleIds = status.value(QStringLiteral("hiddenModuleIds")).toStringList();
        m_providerScopeMessage = status.value(QStringLiteral("message")).toString();
    }
    const QString accountScopeKey = m_sources ? m_sources->homeScopeKey(m_homeQuery) : QString();
    if (previousHidden == m_homeQuery.hiddenModuleIds && accountScopeKey == m_providerAccountScopeKey) {
        // Removal/start/stop and metadata updates can describe the same
        // authorized scope repeatedly. Publish chooser/status changes without
        // restarting its in-flight feeds or exhausting provider admission.
        emit providerScopeChanged();
        return;
    }
    m_providerAccountScopeKey = accountScopeKey;
    // Invalidate before publishing the new scope so no stale cards are visible
    // in the new selection, even while old provider requests are still pending.
    invalidate([this](const QString& id) { return includesItem(id); });
    m_libraries.refreshScope();
    emit providerScopeChanged();
    if (!m_allLibraries.empty())
        refresh(m_allLibraries);
}

QCoro::Task<std::vector<MovieItem>> HomeModelController::fetchResumeItems(std::shared_ptr<QSet<QString>> failed)
{
    return m_sources
        ? m_sources->fetchHomeResumeItems({ m_homeQuery.hiddenModuleIds, m_resumeItems.movies(), std::move(failed) })
        : m_api->fetchResumeItems();
}

QCoro::Task<std::vector<MovieItem>> HomeModelController::fetchNextUpEpisodes(std::shared_ptr<QSet<QString>> failed)
{
    return m_sources
        ? m_sources->fetchHomeNextUpEpisodes({ m_homeQuery.hiddenModuleIds, m_nextUpItems.movies(), std::move(failed) })
        : m_api->fetchNextUpEpisodes();
}

QVariantList HomeModelController::latestLibraryRows() const
{
    QVariantList rows;
    rows.reserve(static_cast<qsizetype>(m_latestLibrarySections.size()));
    for (size_t row = 0; row < m_latestLibrarySections.size(); ++row) {
        const LatestLibrarySection& section = m_latestLibrarySections[row];
        if (!section.model || (section.model->rowCount() <= 0 && !m_refreshInFlight))
            continue;
        const std::vector<MovieItem>& items = section.model->movies();
        // A Home-only library is the row itself, so the provider names it.
        rows.push_back(QVariantMap {
            { QStringLiteral("rowIndex"), static_cast<int>(row) },
            { QStringLiteral("title"),
                section.library.homeOnly ? section.library.name
                                         : QStringLiteral("Recently Added in %1").arg(section.library.name) },
            { QStringLiteral("homeOnly"), section.library.homeOnly },
            { QStringLiteral("libraryName"), section.library.name },
            { QStringLiteral("libraryId"), section.library.id },
            { QStringLiteral("collectionType"), section.library.collectionType },
            { QStringLiteral("kind"), latestRowKind(section.library, items) },
            { QStringLiteral("model"), QVariant::fromValue(static_cast<QObject *>(section.model.get())) },
        });
    }
    return rows;
}

bool HomeModelController::applyCachedPayload(const QJsonObject& payload)
{
    if (payload.isEmpty())
        return false;

    std::vector<PendingLatestLibrarySection> sections;
    const QJsonArray latestRows = payload.value(QStringLiteral("latestRows")).toArray();
    sections.reserve(latestRows.size());
    for (const QJsonValue& value : latestRows) {
        const QJsonObject row = value.toObject();
        PendingLatestLibrarySection section;
        section.order = row.value(QStringLiteral("order")).toInt();
        section.library = metaFromJson<LibraryItem>(row.value(QStringLiteral("library")).toObject());
        section.items = movieArrayFromJson(row.value(QStringLiteral("items")).toArray());
        if (!section.library.id.isEmpty() && includesItem(section.library.id) && !section.items.empty()) {
            std::erase_if(section.items, [this](const MovieItem& item) { return !includesItem(item.id); });
            if (!section.items.empty())
                sections.push_back(std::move(section));
        }
    }

    auto resume = movieArrayFromJson(payload.value(QStringLiteral("resumeItems")).toArray());
    auto nextUp = movieArrayFromJson(payload.value(QStringLiteral("nextUpItems")).toArray());
    std::erase_if(resume, [this](const MovieItem& item) { return !includesItem(item.id); });
    std::erase_if(nextUp, [this](const MovieItem& item) { return !includesItem(item.id); });
    reconcilePlaybackRows(resume, nextUp);
    m_resumeItems.setMovies(std::move(resume));
    m_nextUpItems.setMovies(std::move(nextUp));
    if (updateLatestLibraryRows(std::move(sections)))
        emit latestLibraryRowsChanged();
    return m_resumeItems.rowCount() > 0 || m_nextUpItems.rowCount() > 0 || !m_latestLibrarySections.empty();
}

void HomeModelController::loadCachedPayload()
{
    Async::runScoped(
        this, loadCachedPayloadAsync(), []() {},
        [](const std::exception_ptr&) { qWarning("home: warm payload cache failed"); }, "home cache");
}

QCoro::Task<void> HomeModelController::loadCachedPayloadAsync()
{
    const QPointer<HomeModelController> guard(this);
    if (!m_database)
        co_return;
    const QString key = payloadCacheKey();
    if (key.isEmpty())
        co_return;
    const RequestGeneration::Token generation = m_generation.current();
    const auto playbackGeneration = m_playbackRowsGeneration.current();
    const auto cacheGeneration = m_cacheGeneration.current();
    const QJsonObject payload = co_await m_database->loadHomePayloadAsync(key, kHomePayloadSchemaVersion);
    // A warm payload must never replace published network results, and a
    // scope change retires reads started under the old account.
    if (!guard || !m_generation.isCurrent(generation) || !m_playbackRowsGeneration.isCurrent(playbackGeneration)
        || !m_cacheGeneration.isCurrent(cacheGeneration) || m_networkResultsPublished || key != payloadCacheKey()
        || m_loaded)
        co_return;
    if (applyCachedPayload(payload))
        qInfo() << "home: warm payload cache applied" << key;
}

QString HomeModelController::payloadCacheKey() const
{
    return m_sources ? m_sources->homeScopeKey(m_homeQuery) : m_api ? m_api->libraryScopeKey() : QString();
}

bool HomeModelController::saveCachedPayload(const QJsonObject& payload, bool feedsComplete)
{
    if (!m_database)
        return true;
    // A cold refresh has no fallback cards yet. Only an answer from every
    // shelf and account can establish that the saved Home really is empty.
    const bool empty = payload.value("resumeItems").toArray().isEmpty()
        && payload.value("nextUpItems").toArray().isEmpty() && payload.value("latestRows").toArray().isEmpty();
    if (empty
        && (!feedsComplete || !m_latestComplete || !m_unansweredLibraryAccounts
            || (m_sources && !m_sources->homeAccountsReady(m_homeQuery, *m_unansweredLibraryAccounts))))
        return false;
    const QString key = payloadCacheKey();
    if (!key.isEmpty())
        m_database->saveHomePayload(key, kHomePayloadSchemaVersion, payload);
    return true;
}

void HomeModelController::setLibrariesLoading(bool loading)
{
    if (m_librariesLoading == loading)
        return;
    m_librariesLoading = loading;
    if (loading)
        m_unansweredLibraryAccounts.reset();
    emit loadingChanged();
}

void HomeModelController::publishLibraries(
    const std::vector<LibraryItem>& libraries, const QSet<QString>& unansweredAccounts)
{
    // A retry can finish with the very same libraries. Keep Home loading
    // until its row requests have started, even if the listing is partial.
    m_unansweredLibraryAccounts = unansweredAccounts;
    refresh(libraries);
    setLibrariesLoading(false);
}

void HomeModelController::refresh(const std::vector<LibraryItem>& allLibraries)
{
    m_allLibraries = allLibraries;
    const std::vector<LibraryItem> libraries = rowLibraries(allLibraries);
    const bool inventoryChanged = libraries.size() != m_rowLibraries.size()
        || !std::equal(libraries.begin(), libraries.end(), m_rowLibraries.begin(),
            [](const LibraryItem& next, const LibraryItem& current) {
                return next.id == current.id && next.name == current.name
                    && next.collectionType == current.collectionType && next.homeOnly == current.homeOnly;
            });
    m_rowLibraries = libraries;
    if (!m_api || !m_api->signedIn())
        return;
    if (m_loaded || m_refreshInFlight) {
        if (!inventoryChanged)
            return;
        m_generation.invalidate();
        m_refreshInFlight = false;
        m_loaded = false;
    }
    std::vector<LibraryItem> selectedLibraries;
    selectedLibraries.reserve(libraries.size());
    for (const LibraryItem& library : libraries) {
        if (includesItem(library.id))
            selectedLibraries.push_back(library);
    }

    const RequestGeneration::Token generation = m_generation.next();
    m_refreshInFlight = true;
    m_latestComplete = false;
    if (m_latestLibrarySections.empty()) {
        std::vector<PendingLatestLibrarySection> sections;
        for (const LibraryItem& library : selectedLibraries) {
            if (supportsLatestLibraryRow(library))
                sections.push_back({ static_cast<int>(sections.size()), library, {} });
        }
        updateLatestLibraryRows(std::move(sections));
        emit latestLibraryRowsChanged();
    }
    emit loadingChanged();
    m_prefetch->stop();
    Async::runScoped(
        this, refreshAsync(std::move(selectedLibraries), generation), []() {},
        [this, generation](const std::exception_ptr&) {
            if (!m_generation.isCurrent(generation))
                return;
            m_refreshInFlight = false;
            emit loadingChanged();
            emit latestLibraryRowsChanged();
            qWarning("home: refresh failed");
        },
        "home refresh");
}

QCoro::Task<void> HomeModelController::refreshAsync(
    std::vector<LibraryItem> libraries, RequestGeneration::Token generation)
{
    const QPointer<HomeModelController> guard(this);
    const auto playbackGeneration = m_playbackRowsGeneration.current();
    std::vector<LibraryItem> latestLibraries;
    latestLibraries.reserve(libraries.size());
    for (const LibraryItem& library : libraries) {
        if (supportsLatestLibraryRow(library))
            latestLibraries.push_back(library);
    }

    auto failed = std::make_shared<QSet<QString>>();
    auto resumeTask = fetchResumeItems(failed);
    auto nextUpTask = fetchNextUpEpisodes(failed);
    std::vector<QCoro::Task<std::vector<MovieItem>>> latestTasks;
    latestTasks.reserve(latestLibraries.size());
    for (const LibraryItem& library : latestLibraries)
        latestTasks.push_back(fetchLatestLibraryItems(library));

    bool complete = true;
    bool resumeLoaded = false;
    std::vector<MovieItem> resumeItems;
    try {
        resumeItems = co_await resumeTask;
        resumeLoaded = true;
        qInfo() << "home: resume items" << resumeItems.size();
    } catch (const std::exception&) {
        complete = false;
        qWarning() << "home: resume fetch failed";
    }
    if (!guard || !m_generation.isCurrent(generation))
        co_return;

    bool nextUpLoaded = false;
    std::vector<MovieItem> nextUpItems;
    try {
        nextUpItems = co_await nextUpTask;
        nextUpLoaded = true;
        qInfo() << "home: next-up items" << nextUpItems.size();
    } catch (const std::exception&) {
        complete = false;
        qWarning() << "home: next-up fetch failed";
    }
    if (!guard || !m_generation.isCurrent(generation))
        co_return;

    if (resumeLoaded || nextUpLoaded) {
        m_networkResultsPublished = true;
        m_cacheGeneration.invalidate();
    }
    // A failed shelf is not an empty shelf: retain its warm rows.
    if (!resumeLoaded)
        resumeItems = m_resumeItems.movies();
    if (!nextUpLoaded)
        nextUpItems = m_nextUpItems.movies();
    if (m_playbackRowsGeneration.isCurrent(playbackGeneration)) {
        reconcilePlaybackRows(resumeItems, nextUpItems);
        if (resumeLoaded)
            m_resumeItems.setMovies(resumeItems);
        if (nextUpLoaded)
            m_nextUpItems.setMovies(nextUpItems);
    }

    std::vector<PendingLatestLibrarySection> latestSections;
    latestSections.reserve(latestLibraries.size());
    std::vector<int> failedLatestOrders;
    for (int order = 0; order < static_cast<int>(latestLibraries.size()); ++order) {
        const LibraryItem& library = latestLibraries[static_cast<size_t>(order)];
        try {
            std::vector<MovieItem> items = co_await latestTasks[static_cast<size_t>(order)];
            if (!guard || !m_generation.isCurrent(generation))
                co_return;
            m_networkResultsPublished = true;
            m_cacheGeneration.invalidate();
            qInfo() << "home: latest items" << items.size();
            if (!items.empty())
                latestSections.push_back({ order, library, std::move(items) });
        } catch (const std::exception&) {
            // A Home-only row is often a third-party catalogue that comes and
            // goes; it keeps its last cards or drops out, but never holds the
            // rest of Home back from being saved and settled.
            if (!library.homeOnly)
                complete = false;
            qWarning() << "home: latest fetch failed";
            failedLatestOrders.push_back(order);
        }
        if (!guard || !m_generation.isCurrent(generation))
            co_return;
    }

    // A pending disk read can finish between failed shelf requests. Resolve
    // fallbacks only after all awaits so those newly available rows survive.
    for (int order : failedLatestOrders) {
        const LibraryItem& library = latestLibraries[static_cast<size_t>(order)];
        const auto cached = std::find_if(m_latestLibrarySections.cbegin(), m_latestLibrarySections.cend(),
            [&library](const LatestLibrarySection& section) { return section.library.id == library.id; });
        if (cached != m_latestLibrarySections.cend() && cached->model && !cached->model->movies().empty())
            latestSections.push_back({ order, library, cached->model->movies() });
    }

    m_refreshInFlight = false;
    // A failed shelf must remain retryable and must not persist a partial
    // result as durable truth.
    m_latestComplete = failedLatestOrders.empty();
    // An empty Home that could not be confirmed is asked for again; one
    // offline account must not reload shelves that have cards.
    m_loaded = complete
        && saveCachedPayload(payloadFromSections(m_resumeItems.movies(), m_nextUpItems.movies(), latestSections),
            failed->isEmpty() && m_playbackRowsGeneration.isCurrent(playbackGeneration));
    const bool latestRowsChanged = updateLatestLibraryRows(std::move(latestSections));
    emit loadingChanged();

    m_prefetch->prefetchPosters(m_resumeItems.movies(), 0, 12, LibraryPrefetchController::ImageKind::Landscape);
    m_prefetch->prefetchPosters(m_nextUpItems.movies(), 0, 12, LibraryPrefetchController::ImageKind::Landscape);
    for (const LatestLibrarySection& section : m_latestLibrarySections) {
        if (!section.model)
            continue;
        m_prefetch->prefetchPosters(section.model->movies(), 0, 12,
            latestRowPrefersLandscape(section.library, section.model->movies())
                ? LibraryPrefetchController::ImageKind::Landscape
                : LibraryPrefetchController::ImageKind::Poster);
    }
    m_prefetch->schedule(libraries, m_recentLibraryIds);
    if (latestRowsChanged)
        emit latestLibraryRowsChanged();
}

QCoro::Task<std::vector<MovieItem>> HomeModelController::fetchLatestLibraryItems(LibraryItem library)
{
    const QPointer<HomeModelController> guard(this);
    constexpr int kTargetItems = 20;
    constexpr int kMaximumRawItems = 200;
    constexpr int kInitialTvRawItems = 120;

    int limit = library.collectionType == QStringLiteral("tvshows") ? kInitialTvRawItems : kTargetItems;
    while (limit <= kMaximumRawItems) {
        std::vector<MovieItem> rawItems = co_await m_api->fetchLatestItems(library.id, limit);
        if (!guard || !includesItem(library.id))
            co_return std::vector<MovieItem> {};
        std::erase_if(rawItems, [this](const MovieItem& item) { return !includesItem(item.id); });
        const int rawCount = static_cast<int>(rawItems.size());
        std::vector<MovieItem> groupedItems = groupLatestItems(library, std::move(rawItems));
        qInfo() << "home: latest fill raw=" << rawCount << "grouped=" << groupedItems.size() << "limit=" << limit;
        if (groupedItems.size() >= kTargetItems) {
            groupedItems.resize(kTargetItems);
            co_return groupedItems;
        }
        if (rawCount < limit || limit == kMaximumRawItems)
            co_return groupedItems;
        limit = kMaximumRawItems;
    }
    co_return std::vector<MovieItem> {};
}

void HomeModelController::recordLibraryUse(const LibraryItem& library)
{
    if (library.id.isEmpty())
        return;

    m_recentLibraryIds.removeAll(library.id);
    m_recentLibraryIds.prepend(library.id);
    while (m_recentLibraryIds.size() > 12)
        m_recentLibraryIds.removeLast();
}

void HomeModelController::upsertResumeItem(MovieItem item, qint64 positionTicks)
{
    if (item.id.isEmpty() || !includesItem(item.id))
        return;

    m_playbackRowsGeneration.invalidate();
    item.resumeTicks = normalizedResumeTicks(positionTicks, item.runtimeTicks);
    item.played = false;
    if (!isMeaningfulResumePosition(item.resumeTicks, item.runtimeTicks)) {
        updateResumeTicks(item.id, item.resumeTicks);
        return;
    }
    m_locallyPlayed.remove(item.id);

    const auto& current = m_resumeItems.movies();
    if (!current.empty() && current.front().id == item.id) {
        m_resumeItems.updateResumeTicks(item.id, item.resumeTicks);
        return;
    }

    std::vector<MovieItem> items = current;
    items.erase(std::remove_if(items.begin(), items.end(),
                    [&item](const MovieItem& candidate) {
                        return candidate.id == item.id || itemCoversId(item, candidate.id)
                            || itemCoversId(candidate, item.id) || itemsShareMediaFile(item, candidate);
                    }),
        items.end());
    items.insert(items.begin(), item);
    if (items.size() > 24)
        items.resize(24);

    m_resumeItems.setMovies(items);
    m_prefetch->prefetchPosters(
        std::vector<MovieItem> { item }, 0, 12, LibraryPrefetchController::ImageKind::Landscape);
}

void HomeModelController::updateResumeTicks(const QString& itemId, qint64 positionTicks)
{
    m_playbackRowsGeneration.invalidate();
    m_resumeItems.updateResumeTicks(itemId, positionTicks);
    m_resumeItems.removeUnresumable();
    m_nextUpItems.updateResumeTicks(itemId, positionTicks);
    for (LatestLibrarySection& section : m_latestLibrarySections) {
        if (section.model)
            section.model->updateResumeTicks(itemId, positionTicks);
    }
}

bool HomeModelController::showsResumeItem(const QString& itemId) const
{
    const auto& items = m_resumeItems.movies();
    return std::any_of(
        items.cbegin(), items.cend(), [&itemId](const MovieItem& item) { return itemCoversId(item, itemId); });
}

void HomeModelController::updateFavorite(const QString& itemId, bool favorite)
{
    m_resumeItems.updateFavorite(itemId, favorite);
    m_nextUpItems.updateFavorite(itemId, favorite);
    for (LatestLibrarySection& section : m_latestLibrarySections) {
        if (section.model)
            section.model->updateFavorite(itemId, favorite);
    }
}

void HomeModelController::updatePlayed(const QString& itemId, bool played)
{
    m_playbackRowsGeneration.invalidate();
    if (played)
        m_locallyPlayed.insert(itemId);
    else
        m_locallyPlayed.remove(itemId);
    m_resumeItems.updatePlayed(itemId, played);
    m_resumeItems.removeUnresumable();
    m_nextUpItems.updatePlayed(itemId, played);
    if (played)
        removePlayedItem(m_nextUpItems, itemId);
    for (LatestLibrarySection& section : m_latestLibrarySections) {
        if (section.model)
            section.model->updatePlayed(itemId, played);
    }
}

void HomeModelController::advanceNextUp(const MovieItem& completed, const MovieItem& successor)
{
    if (completed.seriesId.isEmpty() || successor.id.isEmpty() || successor.id == completed.id
        || itemCoversId(completed, successor.id) || itemCoversId(successor, completed.id)
        || itemsShareMediaFile(completed, successor) || successor.seriesId != completed.seriesId || successor.played
        || !includesItem(successor.id))
        return;
    m_optimisticNextUp.insert(completed.seriesId, successor);
    auto items = m_nextUpItems.movies();
    auto current = std::find_if(items.begin(), items.end(),
        [&completed](const MovieItem& item) { return item.seriesId == completed.seriesId; });
    if (current != items.end())
        *current = successor;
    else
        items.insert(items.begin(), successor);
    m_nextUpItems.setMovies(std::move(items));
}

void HomeModelController::reconcilePlaybackRows(std::vector<MovieItem>& resume, std::vector<MovieItem>& nextUp)
{
    if (m_api) {
        auto kept = resume.begin();
        for (auto it = resume.begin(); it != resume.end(); ++it) {
            if (m_api->applyLocalPlaybackState(*it) && !isMeaningfulResumePosition(it->resumeTicks, it->runtimeTicks))
                continue;
            if (kept != it)
                *kept = std::move(*it);
            ++kept;
        }
        resume.erase(kept, resume.end());
        // A fresh request can still omit a just-stopped item while the
        // provider catches up. Reuse only current rows with authoritative,
        // still-resumable local state; completion/reset cannot resurrect them.
        std::vector<MovieItem> missingLocal;
        for (const MovieItem& current : m_resumeItems.movies()) {
            if (std::any_of(resume.cbegin(), resume.cend(),
                    [&current](const MovieItem& item) { return item.id == current.id; }))
                continue;
            MovieItem state;
            state.id = current.id;
            state.runtimeTicks = current.runtimeTicks;
            state.resumeTicks = current.resumeTicks;
            state.played = current.played;
            if (!m_api->applyLocalPlaybackState(state)
                || !isMeaningfulResumePosition(state.resumeTicks, state.runtimeTicks))
                continue;
            if (missingLocal.empty())
                missingLocal.reserve(24);
            MovieItem& retained = missingLocal.emplace_back(current);
            retained.resumeTicks = state.resumeTicks;
            retained.played = state.played;
            if (missingLocal.size() == 24)
                break;
        }
        if (!missingLocal.empty()) {
            for (MovieItem& item : resume) {
                if (missingLocal.size() == 24)
                    break;
                missingLocal.push_back(std::move(item));
            }
            resume = std::move(missingLocal);
        }
    }
    const auto playedLocally = [this](const MovieItem& item) { return m_locallyPlayed.contains(item.id); };
    std::erase_if(resume, playedLocally);
    // A home request started before completion, or an eventually consistent
    // provider response, must never put the completed episode back on screen.
    for (auto it = m_optimisticNextUp.begin(); it != m_optimisticNextUp.end();) {
        auto current = std::find_if(
            nextUp.begin(), nextUp.end(), [&it](const MovieItem& item) { return item.seriesId == it.key(); });
        if (current != nextUp.end() && !playedLocally(*current)) {
            it = m_optimisticNextUp.erase(it);
        } else {
            if (current != nextUp.end())
                *current = it.value();
            else
                nextUp.insert(nextUp.begin(), it.value());
            ++it;
        }
    }
    if (m_api)
        for (MovieItem& item : nextUp)
            m_api->applyLocalPlaybackState(item);
    std::erase_if(nextUp, playedLocally);
}

void HomeModelController::refreshPlaybackRows(Release release)
{
    if (!m_api || !m_api->signedIn())
        return;
    const auto generation = m_playbackRowsGeneration.next();
    Async::runScoped(
        this, refreshPlaybackRowsAsync(generation, std::move(release)), []() {},
        [](const std::exception_ptr&) { qWarning("home: playback rows refresh failed"); }, "home playback rows");
}

void HomeModelController::releaseLocalState(const std::function<bool(const QString&)>& released)
{
    m_locallyPlayed.removeIf(released);
    m_optimisticNextUp.removeIf([&released](const auto& entry) { return released(entry.value().id); });
}

QCoro::Task<void> HomeModelController::refreshPlaybackRowsAsync(RequestGeneration::Token generation, Release release)
{
    const QPointer<HomeModelController> guard(this);
    auto failed = std::make_shared<QSet<QString>>();
    auto resumeTask = fetchResumeItems(failed);
    auto nextUpTask = fetchNextUpEpisodes(failed);
    auto resume = co_await resumeTask;
    auto nextUp = co_await nextUpTask;
    if (!guard || !m_playbackRowsGeneration.isCurrent(generation))
        co_return;
    m_networkResultsPublished = true;
    m_cacheGeneration.invalidate();
    if (release)
        release([&](const QString& id) {
            // Home may hide a source whose items are still open elsewhere, so only
            // an account that could not be read keeps its local state.
            return !m_sources || (m_sources->containsHomeItem({}, id) && !failed->contains(m_sources->accountOf(id)));
        });
    reconcilePlaybackRows(resume, nextUp);
    m_resumeItems.setMovies(std::move(resume));
    m_nextUpItems.setMovies(std::move(nextUp));
    std::vector<PendingLatestLibrarySection> sections;
    sections.reserve(m_latestLibrarySections.size());
    for (const auto& section : m_latestLibrarySections)
        sections.push_back({ section.order, section.library, section.model->movies() });
    saveCachedPayload(payloadFromSections(m_resumeItems.movies(), m_nextUpItems.movies(), sections), failed->isEmpty());
    m_prefetch->prefetchPosters(m_nextUpItems.movies(), 0, 12, LibraryPrefetchController::ImageKind::Landscape);
}

void HomeModelController::invalidate(const std::function<bool(const QString&)>& isAvailable)
{
    m_generation.invalidate();
    m_playbackRowsGeneration.invalidate();
    m_refreshInFlight = false;
    m_latestComplete = false;
    m_loaded = false;
    m_networkResultsPublished = false;
    m_cacheGeneration.invalidate();
    m_prefetch->reset();
    if (isAvailable) {
        m_locallyPlayed.removeIf([&isAvailable](const QString& id) { return !isAvailable(id); });
        for (auto it = m_optimisticNextUp.begin(); it != m_optimisticNextUp.end();) {
            if (!isAvailable(it.value().id))
                it = m_optimisticNextUp.erase(it);
            else
                ++it;
        }
        const auto retainItems = [&isAvailable](MovieGridModel& model) {
            const auto& current = model.movies();
            if (std::all_of(current.begin(), current.end(),
                    [&isAvailable](const MovieItem& item) { return isAvailable(item.id); }))
                return;
            std::vector<MovieItem> retained;
            retained.reserve(current.size());
            for (const MovieItem& item : current) {
                if (isAvailable(item.id))
                    retained.push_back(item);
            }
            model.setMovies(std::move(retained));
        };
        retainItems(m_resumeItems);
        retainItems(m_nextUpItems);
        std::erase_if(m_latestLibrarySections,
            [&isAvailable](const LatestLibrarySection& section) { return !isAvailable(section.library.id); });
        for (LatestLibrarySection& section : m_latestLibrarySections) {
            if (section.model)
                retainItems(*section.model);
        }
        m_recentLibraryIds.removeIf([&isAvailable](const QString& id) { return !isAvailable(id); });
    }
    emit latestLibraryRowsChanged();
    emit loadingChanged();
}

void HomeModelController::reset()
{
    m_generation.invalidate();
    m_playbackRowsGeneration.invalidate();
    m_locallyPlayed.clear();
    m_optimisticNextUp.clear();
    m_refreshInFlight = false;
    m_librariesLoading = false;
    m_unansweredLibraryAccounts.emplace();
    m_latestComplete = false;
    m_loaded = false;
    m_networkResultsPublished = false;
    m_cacheGeneration.invalidate();
    m_prefetch->reset();
    m_resumeItems.clear();
    m_nextUpItems.clear();
    m_recentLibraryIds.clear();
    m_latestLibrarySections.clear();
    m_allLibraries.clear();
    m_rowLibraries.clear();
    emit latestLibraryRowsChanged();
    emit loadingChanged();
}

bool HomeModelController::updateLatestLibraryRows(std::vector<PendingLatestLibrarySection> sections)
{
    if (m_api)
        for (PendingLatestLibrarySection& section : sections)
            for (MovieItem& item : section.items)
                m_api->applyLocalPlaybackState(item);
    std::sort(sections.begin(), sections.end(),
        [](const PendingLatestLibrarySection& left, const PendingLatestLibrarySection& right) {
            return left.order < right.order;
        });

    const bool sameRows = sections.size() == m_latestLibrarySections.size()
        && std::equal(sections.cbegin(), sections.cend(), m_latestLibrarySections.cbegin(),
            [](const PendingLatestLibrarySection& next, const LatestLibrarySection& current) {
                return current.model && next.library.id == current.library.id;
            });
    if (sameRows) {
        bool metadataChanged = false;
        for (size_t index = 0; index < sections.size(); ++index) {
            PendingLatestLibrarySection& next = sections[index];
            LatestLibrarySection& current = m_latestLibrarySections[index];
            metadataChanged = metadataChanged || current.library.name != next.library.name
                || current.library.collectionType != next.library.collectionType
                || current.library.homeOnly != next.library.homeOnly
                || latestRowKind(current.library, current.model->movies()) != latestRowKind(next.library, next.items);
            current.order = next.order;
            current.library = std::move(next.library);
            current.model->setMovies(std::move(next.items));
        }
        return metadataChanged;
    }

    std::vector<LatestLibrarySection> nextSections;
    nextSections.reserve(sections.size());
    for (PendingLatestLibrarySection& pending : sections) {
        const auto existing = std::find_if(m_latestLibrarySections.begin(), m_latestLibrarySections.end(),
            [&pending](const LatestLibrarySection& current) { return current.library.id == pending.library.id; });
        auto model = existing != m_latestLibrarySections.end() ? std::move(existing->model) : nullptr;
        if (!model) {
            model = std::make_unique<MovieGridModel>();
            QQmlEngine::setObjectOwnership(model.get(), QQmlEngine::CppOwnership);
        }
        model->setMovies(std::move(pending.items));
        nextSections.push_back({ pending.order, std::move(pending.library), std::move(model) });
    }
    m_latestLibrarySections = std::move(nextSections);
    return true;
}

QJsonObject HomeModelController::payloadFromSections(const std::vector<MovieItem>& resumeItems,
    const std::vector<MovieItem>& nextUpItems, const std::vector<PendingLatestLibrarySection>& sections) const
{
    QJsonArray latestRows;
    for (const PendingLatestLibrarySection& section : sections) {
        if (section.library.id.isEmpty() || section.items.empty())
            continue;
        latestRows.push_back(QJsonObject {
            { QStringLiteral("order"), section.order },
            { QStringLiteral("library"), metaToJson(section.library) },
            { QStringLiteral("items"), movieArrayToJson(section.items) },
        });
    }
    return {
        { QStringLiteral("schemaVersion"), kHomePayloadSchemaVersion },
        { QStringLiteral("resumeItems"), movieArrayToJson(resumeItems) },
        { QStringLiteral("nextUpItems"), movieArrayToJson(nextUpItems) },
        { QStringLiteral("latestRows"), latestRows },
    };
}

} // namespace Spool
