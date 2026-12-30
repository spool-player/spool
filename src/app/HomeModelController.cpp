#include "HomeModelController.h"

#include "../cache/DatabaseManager.h"
#include "../common/AsyncTask.h"
#include "../common/MetaJson.h"
#include "../provider/ItemStateLedger.h"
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
    bool downloaded(const QString& id)
    {
        return SourceHub::belongsTo(id, QStringLiteral("spool-downloads"));
    }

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

    std::vector<MovieItem> groupFeedItems(const LibraryItem& library, std::vector<MovieItem> items)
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
            if (item.seasonNumber >= 0 && numbers.size() > 1
                && numbers.back() - numbers.front() + 1 == numbers.size()) {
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

    QCoro::Task<SourceHub::HomeRow> singleRow(QCoro::Task<std::vector<MovieItem>> task, std::vector<MovieItem> previous)
    {
        SourceHub::HomeRow row;
        try {
            row.items = co_await std::move(task);
        } catch (const std::exception&) {
            qWarning() << "home: a row could not be read";
            row.items = std::move(previous);
            row.unanswered.insert(QString());
        }
        co_return row;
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

HomeModelController::HomeModelController(DatabaseManager *database, Catalog *catalog, ItemStateLedger *ledger,
    LibraryPrefetchController *prefetch, LibraryListModel& libraries, QObject *parent)
    : QObject(parent)
    , m_database(database)
    , m_api(catalog)
    , m_ledger(ledger)
    , m_prefetch(prefetch)
    , m_sources(dynamic_cast<SourceHub *>(catalog))
    , m_libraries(libraries, *this)
    , m_resumeItems(ledger)
    , m_nextUpItems(ledger)
{
    if (m_sources) {
        if (m_database)
            connect(m_sources, &SourceHub::homeOwnersChanged, m_database, &DatabaseManager::retainHomePayloads,
                Qt::UniqueConnection);
        m_providerAccountScopeKey = m_sources->homeScopeKey(m_homeQuery);
        connect(m_sources, &SourceHub::homeProvidersChanged, this, &HomeModelController::updateProviderScope);
    }
    connect(m_ledger, &ItemStateLedger::changed, this, &HomeModelController::applyChange);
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
    m_savedAccounts.intersect(homeAccounts());
    // Invalidate before publishing the new scope so no stale cards are visible
    // in the new selection, even while old provider requests are still pending.
    invalidate([this](const QString& id) { return includesItem(id); });
    m_libraries.refreshScope();
    emit providerScopeChanged();
    if (!m_allLibraries.empty())
        refresh(m_allLibraries);
}

QCoro::Task<HomeModelController::PlaybackFeeds> HomeModelController::fetchPlaybackFeeds(
    std::function<bool()> current, std::shared_ptr<const ItemStateRead> read)
{
    using HomeRow = SourceHub::HomeRow;
    using Feeds = Async::Gathering<HomeRow>;
    const auto rows = std::make_shared<Feeds>(2);
    const auto show = [this, current, read](size_t feed, const HomeRow& row) {
        if (current())
            showPlaybackRows(feed == 0 ? &row : nullptr, feed == 1 ? &row : nullptr, read.get());
    };
    const SourceHub::HomeQuery resumeQuery { m_homeQuery.hiddenModuleIds, m_resumeItems.movies(),
        [show](const HomeRow& row) { show(0, row); }, m_unansweredAccounts };
    const SourceHub::HomeQuery nextUpQuery { m_homeQuery.hiddenModuleIds, m_nextUpItems.movies(),
        [show](const HomeRow& row) { show(1, row); }, m_unansweredAccounts };
    auto resumeTask = Feeds::receive(rows, 0,
        m_sources ? m_sources->fetchHomeResumeItems(resumeQuery)
                  : singleRow(m_api->fetchResumeItems(), resumeQuery.previous));
    auto nextUpTask = Feeds::receive(rows, 1,
        m_sources ? m_sources->fetchHomeNextUpEpisodes(nextUpQuery)
                  : singleRow(m_api->fetchNextUpEpisodes(), nextUpQuery.previous));
    Feeds::tellLate(rows, this, lateMs(), [show, rows = std::weak_ptr(rows)] {
        const auto feeds = rows.lock();
        for (size_t feed = 0; feeds && !feeds->complete() && feed < 2; ++feed) {
            const auto& answer = feeds->answers()[feed];
            if (answer.arrived && !answer.error)
                show(feed, answer.value);
        }
    });
    co_await resumeTask;
    co_await nextUpTask;
    rows->stop();
    for (const auto& answer : rows->answers()) {
        if (answer.error)
            std::rethrow_exception(answer.error);
    }
    PlaybackFeeds feeds { rows->answers()[0].value, rows->answers()[1].value };
    co_return feeds;
}

QVariantList HomeModelController::latestLibraryRows() const
{
    QVariantList rows;
    rows.reserve(static_cast<qsizetype>(m_latestLibrarySections.size()));
    for (size_t row = 0; row < m_latestLibrarySections.size(); ++row) {
        const LatestLibrarySection& section = m_latestLibrarySections[row];
        if (!section.model)
            continue;
        const std::vector<MovieItem>& items = section.model->movies();
        // A Home-only library is the row itself, so the provider names it.
        rows.push_back(QVariantMap {
            { QStringLiteral("rowIndex"), static_cast<int>(row) },
            { QStringLiteral("downloads"), downloaded(section.library.id) },
            { QStringLiteral("title"),
                section.library.homeOnly ? section.library.name
                                         : tr("Recently added in %1").arg(section.library.name) },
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

bool HomeModelController::applyCachedPayload(
    const QJsonObject& payload, const ItemStateRead *read, const QSet<QString>& held)
{
    if (payload.isEmpty())
        return false;

    const auto isHeld = [&](const QString& id) { return held.contains(accountOf(id)); };
    const auto unwanted = [&](const MovieItem& item) { return !includesItem(item.id) || isHeld(item.id); };
    const auto savedRow = [&](const QString& name, const MovieGridModel& shown) {
        std::vector<MovieItem> items = shown.movies();
        std::erase_if(items, [&](const MovieItem& item) { return !isHeld(item.id); });
        for (MovieItem& item : movieArrayFromJson(payload.value(name).toArray())) {
            if (!unwanted(item))
                items.push_back(std::move(item));
        }
        return items;
    };
    std::vector<PendingLatestLibrarySection> sections;
    for (const LatestLibrarySection& shown : m_latestLibrarySections) {
        if (isHeld(shown.library.id))
            sections.push_back({ shown.order, shown.library, shown.model->movies() });
    }
    const QJsonArray latestRows = payload.value(QStringLiteral("latestRows")).toArray();
    for (const QJsonValue& value : latestRows) {
        const QJsonObject row = value.toObject();
        PendingLatestLibrarySection section;
        section.order = row.value(QStringLiteral("order")).toInt();
        section.library = metaFromJson<LibraryItem>(row.value(QStringLiteral("library")).toObject());
        section.items = movieArrayFromJson(row.value(QStringLiteral("items")).toArray());
        if (!section.library.id.isEmpty() && includesItem(section.library.id) && !isHeld(section.library.id)) {
            std::erase_if(section.items, unwanted);
            if (!section.items.empty())
                sections.push_back(std::move(section));
        }
    }

    auto resume = savedRow(QStringLiteral("resumeItems"), m_resumeItems);
    auto nextUp = savedRow(QStringLiteral("nextUpItems"), m_nextUpItems);
    reconcilePlaybackRows(resume, nextUp, read);
    m_resumeItems.setMovies(std::move(resume));
    m_nextUpItems.setMovies(std::move(nextUp));
    if (updateLatestLibraryRows(std::move(sections), read))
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
    if (!m_database || holdsSaved())
        co_return;
    const QString key = payloadCacheKey();
    const ItemStateRead read(m_ledger);
    QJsonObject payload;
    try {
        payload = co_await m_database->loadHomePayloadAsync(key, kHomePayloadSchemaVersion);
    } catch (const std::exception&) {
        qWarning("home: warm payload cache failed");
        co_return;
    }
    // Two may read it at once, and a scope change retires them both.
    if (!guard || key != payloadCacheKey() || holdsSaved())
        co_return;
    const QSet<QString> held = std::exchange(m_savedAccounts, homeAccounts());
    if (applyCachedPayload(payload, &read, held))
        qInfo("home: warm payload cache applied");
}

QString HomeModelController::payloadCacheKey() const
{
    return m_sources ? m_sources->homeScopeKey(m_homeQuery) : m_api ? m_api->libraryScopeKey() : QString();
}

QSet<QString> HomeModelController::homeAccounts() const
{
    const QStringList accounts = payloadCacheKey().split(QLatin1Char('+'), Qt::SkipEmptyParts);
    return QSet<QString>(accounts.cbegin(), accounts.cend());
}

QString HomeModelController::accountOf(const QString& id) const
{
    return m_sources ? m_sources->accountOf(id) : QString();
}

void HomeModelController::saveHome()
{
    // What is still on its way comes with the save that follows it.
    m_saveOwed = loading();
    if (m_database && !m_saveOwed && holdsSaved())
        m_database->saveHomePayload(payloadCacheKey(), kHomePayloadSchemaVersion, shownPayload());
}

void HomeModelController::setLibrariesLoading(bool loading)
{
    if (m_librariesLoading == loading)
        return;
    m_librariesLoading = loading;
    if (m_saveOwed)
        saveHome();
    emit loadingChanged();
}

void HomeModelController::publishLibraries(
    const std::vector<LibraryItem>& libraries, const QSet<QString>& unansweredAccounts, bool complete)
{
    // An account that answers again has more to show than its libraries.
    if (complete && answeredSince(unansweredAccounts))
        m_loaded = false;
    // A retry can finish with the very same libraries. Keep Home loading
    // until its row requests have started, even if the listing is partial.
    m_unansweredAccounts = unansweredAccounts;
    refresh(libraries);
    if (complete)
        setLibrariesLoading(false);
}

bool HomeModelController::answeredSince(const QSet<QString>& unansweredAccounts) const
{
    if (!m_loaded || !m_sources)
        return false;
    const auto answers = [&](const QString& accountId) { return !unansweredAccounts.contains(accountId); };
    return std::any_of(m_failedAccounts.cbegin(), m_failedAccounts.cend(), answers)
        || std::any_of(
            m_latestLibrarySections.cbegin(), m_latestLibrarySections.cend(), [&](const LatestLibrarySection& section) {
                return answers(m_sources->accountOf(section.library.id))
                    && std::none_of(m_rowLibraries.cbegin(), m_rowLibraries.cend(),
                        [&](const LibraryItem& library) { return library.id == section.library.id; });
            });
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
    // An account that does not answer keeps the rows it has there.
    co_await loadCachedPayloadAsync();
    if (!guard || !m_generation.isCurrent(generation))
        co_return;
    // The shelves wait for one another, so an item can change once its own has
    // arrived.
    const auto read = std::make_shared<const ItemStateRead>(m_ledger);
    std::vector<LibraryItem> latestLibraries;
    latestLibraries.reserve(libraries.size());
    for (const LibraryItem& library : libraries) {
        if (supportsLatestLibraryRow(library))
            latestLibraries.push_back(library);
    }

    // While an account is late, the rows show what the others have.
    const auto current = [this, guard, generation] { return guard && m_generation.isCurrent(generation); };
    auto feedsTask = fetchPlaybackFeeds(
        [this, current, playbackGeneration] {
            return current() && m_playbackRowsGeneration.isCurrent(playbackGeneration);
        },
        read);
    const auto latest = std::make_shared<FeedItems>(latestLibraries.size());
    std::vector<QCoro::Task<void>> latestTasks;
    latestTasks.reserve(latestLibraries.size());
    for (size_t index = 0; index < latestLibraries.size(); ++index)
        latestTasks.push_back(FeedItems::receive(latest, index, fetchLatestLibraryItems(latestLibraries[index])));
    FeedItems::tellLate(latest, this, lateMs(), [this, current, latestLibraries, latest = std::weak_ptr(latest), read] {
        if (const auto rows = latest.lock(); rows && current() && m_refreshInFlight)
            showLatestSoFar(latestLibraries, *rows, read.get());
    });

    PlaybackFeeds feeds = co_await feedsTask;
    if (!guard || !m_generation.isCurrent(generation))
        co_return;
    qInfo() << "home: resume items" << feeds.resume.items.size() << "next-up items" << feeds.nextUp.items.size();
    if (m_playbackRowsGeneration.isCurrent(playbackGeneration))
        showPlaybackRows(&feeds.resume, &feeds.nextUp, read.get());
    bool complete = true;

    std::vector<PendingLatestLibrarySection> latestSections;
    latestSections.reserve(latestLibraries.size());
    std::vector<int> failedLatestOrders;
    for (int order = 0; order < static_cast<int>(latestLibraries.size()); ++order) {
        const LibraryItem& library = latestLibraries[static_cast<size_t>(order)];
        try {
            co_await latestTasks[static_cast<size_t>(order)];
            const auto& answer = latest->answers()[static_cast<size_t>(order)];
            if (answer.error)
                std::rethrow_exception(answer.error);
            if (!guard || !m_generation.isCurrent(generation))
                co_return;
            std::vector<MovieItem> items = latestRowAfter(library, answer.value);
            qInfo() << "home: latest items" << items.size();
            if (!items.empty())
                latestSections.push_back({ order, library, std::move(items) });
        } catch (const std::exception&) {
            // An optional catalogue must not force a reload on every visit.
            if (!library.homeOnly)
                complete = false;
            qWarning() << "home: latest fetch failed";
            failedLatestOrders.push_back(order);
        }
        if (!guard || !m_generation.isCurrent(generation))
            co_return;
    }

    // Keep a single retry per account, at its first missing row. A row
    // with cached cards is still usable.
    QVariantMap failures;
    QSet<QString> reported;
    const auto offer = [&](const QString& key, QSet<QString> accounts) {
        if (accounts.subtract(reported).isEmpty())
            return false;
        reported.unite(accounts);
        failures.insert(key, accounts.values());
        return true;
    };
    if (!m_libraries.rowCount())
        offer(QStringLiteral("libraries"), m_unansweredAccounts);
    if (!m_resumeItems.rowCount())
        offer(QStringLiteral("resumeItems"), feeds.resume.unanswered);
    if (!m_nextUpItems.rowCount())
        offer(QStringLiteral("nextUpItems"), feeds.nextUp.unanswered);

    for (int order : failedLatestOrders) {
        const LibraryItem& library = latestLibraries[static_cast<size_t>(order)];
        if (std::vector<MovieItem> shown = shownLatestItems(library.id); !shown.empty())
            latestSections.push_back({ order, library, std::move(shown) });
        else if (!m_libraries.isHidden(library.id)
            && offer(QStringLiteral("latestLibrary:") + library.id, { accountOf(library.id) }))
            latestSections.push_back({ order, library, {} });
    }

    latest->stop();
    keepUnansweredRows(latestSections);
    m_refreshInFlight = false;
    m_settled = true;
    m_failedAccounts = feeds.resume.unanswered + feeds.nextUp.unanswered;
    const bool failuresChanged = failures != m_failedRows;
    m_failedRows = std::move(failures);
    const bool latestRowsChanged = updateLatestLibraryRows(std::move(latestSections), read.get());
    // A failed shelf remains retryable, and an empty Home that could not be
    // confirmed is asked for again; one offline account must not reload
    // shelves that have cards.
    const SourceHub::HomeQuery asked { m_homeQuery.hiddenModuleIds, {}, {}, m_unansweredAccounts };
    const bool hasCards = m_resumeItems.rowCount() || m_nextUpItems.rowCount()
        || std::any_of(m_latestLibrarySections.cbegin(), m_latestLibrarySections.cend(),
            [](const LatestLibrarySection& section) { return !section.model->movies().empty(); });
    m_loaded
        = complete && (hasCards || (m_failedAccounts.isEmpty() && (!m_sources || m_sources->homeAccountsReady(asked))));
    saveHome();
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
    if (latestRowsChanged || failuresChanged)
        emit latestLibraryRowsChanged();
}

QCoro::Task<std::vector<MovieItem>> HomeModelController::fetchLatestLibraryItems(LibraryItem library)
{
    const QPointer<HomeModelController> guard(this);
    // The offline row is the library itself. Local files take zero as no limit.
    if (downloaded(library.id) && m_sources && (m_sources->offline() || m_sources->serversUnavailable()))
        co_return co_await m_api->fetchLatestItems(library.id, 0);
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
        std::vector<MovieItem> groupedItems = groupFeedItems(library, std::move(rawItems));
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
    if (item.itemType != QStringLiteral("Movie") && item.itemType != QStringLiteral("Episode")
        && item.itemType != QStringLiteral("Video") && item.itemType != QStringLiteral("AudioBook"))
        return;

    item.resumeTicks = positionTicks;
    item.resumeTicks = placeOf(item);
    // A row it already has takes that position, or goes, once it is published.
    const auto& current = m_resumeItems.movies();
    if (item.resumeTicks == 0 || (!current.empty() && current.front().id == item.id))
        return;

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

void HomeModelController::applyChange(const QString& itemId, const UserState& state, bool local)
{
    // Once its source has answered for it, the source lists what comes next.
    if (!local)
        m_optimisticNextUp.removeIf([&itemId](const auto& entry) { return entry.value().id == itemId; });
    if (!state.played && !state.resumeTicks)
        return;
    // A watched item that was begun again belongs there too.
    m_resumeItems.removeUnresumable();
    if (state.played.value_or(false))
        removePlayedItem(m_nextUpItems, itemId);
}

bool HomeModelController::keepsPlaybackRows(const QString& itemId, const UserState& state) const
{
    if (!state.played && !state.resumeTicks)
        return true;
    const auto& rows = m_resumeItems.movies();
    return !state.played.value_or(false) && state.resumeTicks.value_or(0) > 0
        && std::any_of(
            rows.cbegin(), rows.cend(), [&itemId](const MovieItem& item) { return itemCoversId(item, itemId); });
}

void HomeModelController::notePlaybackStopped(
    const MovieItem& item, qint64 positionTicks, bool watched, const MovieItem& successor)
{
    if (watched)
        advanceNextUp(item, successor);
    else
        upsertResumeItem(item, positionTicks);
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

void HomeModelController::showPlaybackRows(
    const SourceHub::HomeRow *resume, const SourceHub::HomeRow *nextUp, const ItemStateRead *read)
{
    std::vector<MovieItem> resumeItems = resume ? resume->items : m_resumeItems.movies();
    std::vector<MovieItem> nextUpItems = nextUp ? nextUp->items : m_nextUpItems.movies();
    reconcilePlaybackRows(resumeItems, nextUpItems, read, nextUp ? &nextUp->unanswered : nullptr);
    if (resume)
        m_resumeItems.setMovies(std::move(resumeItems));
    if (nextUp)
        m_nextUpItems.setMovies(std::move(nextUpItems));
}

void HomeModelController::reconcilePlaybackRows(std::vector<MovieItem>& resume, std::vector<MovieItem>& nextUp,
    const ItemStateRead *read, const QSet<QString> *unanswered)
{
    // Not everything here comes straight from a source: saved rows, a kept
    // successor, and answers that waited for the other shelves.
    auto kept = resume.begin();
    for (auto it = resume.begin(); it != resume.end(); ++it) {
        if (!keepsPlace(it->itemType, it->runtimeTicks, it->resumeTicks))
            continue;
        if (m_ledger->overlay(*it, read) && !placeOf(*it))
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
        if (std::any_of(
                resume.cbegin(), resume.cend(), [&current](const MovieItem& item) { return item.id == current.id; }))
            continue;
        MovieItem retained = current;
        if (!m_ledger->overlay(retained, read) || !placeOf(retained))
            continue;
        missingLocal.push_back(std::move(retained));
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
    const auto finished = [&](const MovieItem& item) { return m_ledger->finished(item, read); };
    std::erase_if(resume, finished);
    if (m_sources && (m_sources->offline() || m_sources->serversUnavailable())) {
        // The saved Home keeps them, and gives them back once a server answers.
        for (const MovieItem& item : resume) {
            if (!downloaded(item.id))
                m_savedAccounts.remove(accountOf(item.id));
        }
        std::erase_if(resume, [](const MovieItem& item) { return !downloaded(item.id); });
    }
    // A home request started before completion, or an eventually consistent
    // provider response, must never put the completed episode back on screen.
    // Only its own source's answer about Next Up can say what comes instead.
    for (auto it = m_optimisticNextUp.begin(); it != m_optimisticNextUp.end();) {
        auto current = std::find_if(
            nextUp.begin(), nextUp.end(), [&it](const MovieItem& item) { return item.seriesId == it.key(); });
        const bool answered = unanswered && !unanswered->contains(accountOf(it.value().id));
        if (answered && current != nextUp.end() && !finished(*current)) {
            it = m_optimisticNextUp.erase(it);
        } else {
            if (current != nextUp.end())
                *current = it.value();
            else
                nextUp.insert(nextUp.begin(), it.value());
            ++it;
        }
    }
    for (MovieItem& item : nextUp)
        m_ledger->overlay(item, read);
    std::erase_if(nextUp, finished);
}

void HomeModelController::refreshPlaybackRows()
{
    if (!m_api || !m_api->signedIn())
        return;
    Async::runScoped(
        this, refreshPlaybackRowsAsync(m_playbackRowsGeneration.next()), []() {},
        [](const std::exception_ptr&) { qWarning("home: playback rows refresh failed"); }, "home playback rows");
}

QCoro::Task<void> HomeModelController::refreshPlaybackRowsAsync(RequestGeneration::Token generation)
{
    const QPointer<HomeModelController> guard(this);
    co_await loadCachedPayloadAsync();
    if (!guard || !m_playbackRowsGeneration.isCurrent(generation))
        co_return;
    const auto read = std::make_shared<const ItemStateRead>(m_ledger);
    const PlaybackFeeds feeds = co_await fetchPlaybackFeeds(
        [this, guard, generation] { return guard && m_playbackRowsGeneration.isCurrent(generation); }, read);
    if (!guard || !m_playbackRowsGeneration.isCurrent(generation))
        co_return;
    m_failedAccounts = feeds.resume.unanswered + feeds.nextUp.unanswered;
    showPlaybackRows(&feeds.resume, &feeds.nextUp, read.get());
    saveHome();
    m_prefetch->prefetchPosters(m_nextUpItems.movies(), 0, 12, LibraryPrefetchController::ImageKind::Landscape);
}

void HomeModelController::invalidate(const std::function<bool(const QString&)>& isAvailable)
{
    m_generation.invalidate();
    m_playbackRowsGeneration.invalidate();
    m_refreshInFlight = false;
    m_loaded = false;
    m_saveOwed = false;
    m_prefetch->reset();
    if (isAvailable) {
        m_failedRows.clear();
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
    m_optimisticNextUp.clear();
    m_refreshInFlight = false;
    m_librariesLoading = false;
    m_unansweredAccounts.clear();
    m_loaded = false;
    m_saveOwed = false;
    m_prefetch->reset();
    m_resumeItems.clear();
    m_nextUpItems.clear();
    m_settled = false;
    m_savedAccounts.clear();
    m_failedAccounts.clear();
    m_recentLibraryIds.clear();
    m_latestLibrarySections.clear();
    m_failedRows.clear();
    m_allLibraries.clear();
    m_rowLibraries.clear();
    emit latestLibraryRowsChanged();
    emit loadingChanged();
}

std::vector<MovieItem> HomeModelController::shownLatestItems(const QString& libraryId) const
{
    const auto shown = std::find_if(m_latestLibrarySections.cbegin(), m_latestLibrarySections.cend(),
        [&libraryId](const LatestLibrarySection& section) { return section.library.id == libraryId; });
    return shown != m_latestLibrarySections.cend() ? shown->model->movies() : std::vector<MovieItem> {};
}

std::vector<MovieItem> HomeModelController::latestRowAfter(
    const LibraryItem& library, const std::vector<MovieItem>& answer) const
{
    if (answer.empty() && m_sources && !m_sources->homeAccountReady(accountOf(library.id), m_unansweredAccounts))
        return shownLatestItems(library.id);
    return answer;
}

void HomeModelController::showLatestSoFar(
    const std::vector<LibraryItem>& libraries, const FeedItems& latest, const ItemStateRead *read)
{
    std::vector<PendingLatestLibrarySection> sections;
    bool news = false;
    for (int order = 0; order < static_cast<int>(libraries.size()); ++order) {
        const LibraryItem& library = libraries[static_cast<size_t>(order)];
        const auto& answer = latest.answers()[static_cast<size_t>(order)];
        if (answer.arrived && !answer.error) {
            news = news || !downloaded(library.id);
            if (std::vector<MovieItem> items = latestRowAfter(library, answer.value); !items.empty())
                sections.push_back({ order, library, std::move(items) });
            continue;
        }
        sections.push_back({ order, library, shownLatestItems(library.id) });
    }
    if (!news)
        return;
    keepUnansweredRows(sections);
    if (updateLatestLibraryRows(std::move(sections), read))
        emit latestLibraryRowsChanged();
}

void HomeModelController::keepUnansweredRows(std::vector<PendingLatestLibrarySection>& sections) const
{
    if (!m_sources)
        return;
    std::sort(sections.begin(), sections.end(),
        [](const PendingLatestLibrarySection& left, const PendingLatestLibrarySection& right) {
            return left.order < right.order;
        });
    // Each stays behind the row it stands behind now.
    auto place = sections.begin();
    for (const LatestLibrarySection& shown : m_latestLibrarySections) {
        const auto listed = std::find_if(sections.begin(), sections.end(),
            [&shown](const PendingLatestLibrarySection& section) { return section.library.id == shown.library.id; });
        if (listed != sections.end()) {
            place = listed + 1;
        } else if (!shown.model->movies().empty() && includesItem(shown.library.id)
            && m_unansweredAccounts.contains(accountOf(shown.library.id))
            && std::none_of(m_allLibraries.cbegin(), m_allLibraries.cend(),
                [&shown](const LibraryItem& library) { return library.id == shown.library.id; })) {
            place = sections.insert(place, { 0, shown.library, shown.model->movies() }) + 1;
        }
    }
    for (size_t order = 0; order < sections.size(); ++order)
        sections[order].order = static_cast<int>(order);
}

bool HomeModelController::updateLatestLibraryRows(
    std::vector<PendingLatestLibrarySection> sections, const ItemStateRead *read)
{
    for (PendingLatestLibrarySection& section : sections)
        for (MovieItem& item : section.items)
            m_ledger->overlay(item, read);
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
            model = std::make_unique<MovieGridModel>(m_ledger);
            QQmlEngine::setObjectOwnership(model.get(), QQmlEngine::CppOwnership);
        }
        model->setMovies(std::move(pending.items));
        nextSections.push_back({ pending.order, std::move(pending.library), std::move(model) });
    }
    m_latestLibrarySections = std::move(nextSections);
    return true;
}

QJsonObject HomeModelController::shownPayload() const
{
    QJsonArray latestRows;
    for (const LatestLibrarySection& section : m_latestLibrarySections) {
        if (section.library.id.isEmpty() || section.model->movies().empty())
            continue;
        latestRows.push_back(QJsonObject {
            { QStringLiteral("order"), section.order },
            { QStringLiteral("library"), metaToJson(section.library) },
            { QStringLiteral("items"), movieArrayToJson(section.model->movies()) },
        });
    }
    return {
        { QStringLiteral("schemaVersion"), kHomePayloadSchemaVersion },
        { QStringLiteral("resumeItems"), movieArrayToJson(m_resumeItems.movies()) },
        { QStringLiteral("nextUpItems"), movieArrayToJson(m_nextUpItems.movies()) },
        { QStringLiteral("latestRows"), latestRows },
    };
}

} // namespace Spool
