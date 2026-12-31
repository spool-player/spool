#include "PlayQueueController.h"

#include "../cache/DatabaseManager.h"
#include "../common/AsyncTask.h"
#include "../provider/PlaybackSource.h"

#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QUuid>
#include <algorithm>
#include <numeric>
#include <optional>
#include <utility>

namespace Spool {

namespace {

    constexpr auto kQueueStateKey = "playback/localQueue";
    constexpr int kQueueStateVersion = 1;

    struct QueueSnapshot {
        QStringList ids;
        QStringList playlistIds;
        std::vector<bool> userQueued;
        std::vector<int> order;
        int currentIndex = -1;
        bool shuffled = false;
        bool orderedByHand = false;
        QString repeat;
    };

    std::optional<QueueSnapshot> decodeQueue(const QString& payload)
    {
        const QJsonDocument document = QJsonDocument::fromJson(payload.toUtf8());
        if (!document.isObject())
            return std::nullopt;
        const QJsonObject root = document.object();
        const QJsonValue version = root.value(QStringLiteral("version"));
        const QJsonValue current = root.value(QStringLiteral("currentIndex"));
        const QJsonValue shuffled = root.value(QStringLiteral("shuffled"));
        const QString repeat = root.value(QStringLiteral("repeatMode")).toString();
        // A queue from another version is dropped on purpose, newer ones too: it
        // is a convenience for this session and must not keep playback waiting.
        // Anything the user would miss goes through StateFile instead.
        if (!version.isDouble() || version.toDouble() != kQueueStateVersion || !current.isDouble() || !shuffled.isBool()
            || !root.value(QStringLiteral("items")).isArray() || !root.value(QStringLiteral("order")).isArray()
            || (repeat != QStringLiteral("RepeatNone") && repeat != QStringLiteral("RepeatAll")
                && repeat != QStringLiteral("RepeatOne")))
            return std::nullopt;
        const QJsonArray items = root.value(QStringLiteral("items")).toArray();
        const QJsonArray order = root.value(QStringLiteral("order")).toArray();
        if (items.isEmpty() || items.size() != order.size() || current.toInt(-1) < 0
            || current.toInt(-1) >= items.size() || current.toDouble() != current.toInt(-1))
            return std::nullopt;
        QueueSnapshot snapshot;
        snapshot.currentIndex = current.toInt();
        snapshot.shuffled = shuffled.toBool();
        snapshot.orderedByHand = root.value(QStringLiteral("orderedByHand")).toBool();
        snapshot.repeat = repeat;
        std::vector<bool> seen(static_cast<size_t>(items.size()), false);
        for (qsizetype i = 0; i < items.size(); ++i) {
            if (!items.at(i).isObject())
                return std::nullopt;
            const QJsonObject row = items.at(i).toObject();
            const QString id = row.value(QStringLiteral("id")).toString();
            if (id.isEmpty() || !row.value(QStringLiteral("playlistItemId")).isString()
                || !row.value(QStringLiteral("userQueued")).isBool())
                return std::nullopt;
            const QJsonValue position = order.at(i);
            const int index = position.toInt(-1);
            if (!position.isDouble() || index < 0 || index >= items.size() || position.toDouble() != index
                || seen[static_cast<size_t>(index)] || (!snapshot.shuffled && index != i))
                return std::nullopt;
            seen[static_cast<size_t>(index)] = true;
            snapshot.ids.append(id);
            snapshot.playlistIds.append(row.value(QStringLiteral("playlistItemId")).toString());
            snapshot.userQueued.push_back(row.value(QStringLiteral("userQueued")).toBool());
            snapshot.order.push_back(index);
        }
        return snapshot;
    }

    std::pair<std::vector<int>, int> survivingOrder(const QueueSnapshot& snapshot, const std::vector<int>& remap)
    {
        std::vector<int> order;
        int currentOrder = -1;
        bool passedCurrent = false;
        for (const int previous : snapshot.order) {
            passedCurrent = passedCurrent || previous == snapshot.currentIndex;
            const int next = remap[static_cast<size_t>(previous)];
            if (next < 0)
                continue;
            // If current was pruned, select its next surviving playback successor.
            if (currentOrder < 0 && passedCurrent)
                currentOrder = static_cast<int>(order.size());
            order.push_back(next);
        }
        if (currentOrder < 0)
            currentOrder = static_cast<int>(order.size()) - 1;
        return { std::move(order), currentOrder };
    }

    QString pruneSavedQueue(const QString& payload, const std::function<bool(const QString&)>& owned)
    {
        const auto snapshot = decodeQueue(payload);
        if (!snapshot)
            return payload;
        auto root = QJsonDocument::fromJson(payload.toUtf8()).object();
        const auto before = root.value(QStringLiteral("items")).toArray();
        QJsonArray items;
        std::vector<int> remap;
        for (qsizetype row = 0; row < before.size(); ++row) {
            const bool remove = owned(snapshot->ids.at(row));
            remap.push_back(remove ? -1 : static_cast<int>(items.size()));
            if (!remove)
                items.append(before.at(row));
        }
        if (items.size() == before.size())
            return payload;
        if (items.isEmpty())
            return {};
        const auto [order, current] = survivingOrder(*snapshot, remap);
        QJsonArray positions;
        for (const int row : order)
            positions.append(row);
        root.insert(QStringLiteral("items"), items);
        root.insert(QStringLiteral("order"), positions);
        root.insert(QStringLiteral("currentIndex"), order[static_cast<size_t>(current)]);
        return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
    }

    QString displayTitle(const MovieItem& item)
    {
        return item.title.isEmpty() ? item.seriesName : item.title;
    }

    QString familyName(const QString& name)
    {
        const qsizetype separator = name.lastIndexOf(QLatin1Char(' '));
        return separator < 0 ? QString() : name.mid(separator + 1);
    }

    // Siblings and spouses direct together often enough to be worth the
    // collapse: "Joel Coen, Ethan Coen" reads as "Joel and Ethan Coen".
    void collapseSharedFamilyName(QStringList& names)
    {
        if (names.size() < 2)
            return;
        const QString family = familyName(names.constLast());
        if (family.isEmpty())
            return;
        for (const QString& name : names) {
            if (familyName(name) != family)
                return;
        }
        for (qsizetype index = 0; index < names.size() - 1; ++index)
            names[index].chop(family.size() + 1);
    }

    QString joinNames(const QStringList& names)
    {
        if (names.size() < 2)
            return names.value(0);
        const QStringList leading = names.mid(0, names.size() - 1);
        return leading.join(QStringLiteral(", ")) + QStringLiteral(" and ") + names.constLast();
    }

    QString directorText(const MovieItem& item)
    {
        constexpr qsizetype maxNames = 3;
        QStringList names;
        qsizetype directorCount = 0;
        for (const PersonItem& person : item.people) {
            if (person.type != QStringLiteral("Director") || person.name.isEmpty())
                continue;
            if (names.size() < maxNames)
                names.push_back(person.name);
            ++directorCount;
        }
        const qsizetype hiddenCount = directorCount - names.size();
        if (hiddenCount > 0)
            return QStringLiteral("%1 +%2 more").arg(names.join(QStringLiteral(", "))).arg(hiddenCount);
        collapseSharedFamilyName(names);
        return joinNames(names);
    }

    double playbackProgress(const MovieItem& item)
    {
        const qint64 resumeTicks = normalizedResumeTicks(item.resumeTicks, item.runtimeTicks);
        if (resumeTicks <= 0 || item.runtimeTicks <= 0)
            return 0.0;
        return std::clamp(static_cast<double>(resumeTicks) / static_cast<double>(item.runtimeTicks), 0.0, 1.0);
    }

    // Whether two episode rows play the same file: split items of one file, or
    // the same episode again, which is all a provider without file IDs can say.
    bool shouldCollapseQueueEpisodes(const MovieItem& existing, const MovieItem& incoming)
    {
        if (existing.itemType != QStringLiteral("Episode") || incoming.itemType != QStringLiteral("Episode"))
            return false;
        if (existing.seasonNumber != incoming.seasonNumber)
            return false;
        if (existing.id == incoming.id)
            return existing.playlistItemId.isEmpty() && incoming.playlistItemId.isEmpty();
        return itemsShareMediaFile(existing, incoming) || itemCoversId(existing, incoming.id)
            || itemCoversId(incoming, existing.id);
    }

    void fillReportingIds(const std::vector<MovieItem>& entries, QStringList& ids, int first, int count)
    {
        // A provider playlist row can itself be added twice. Preserve its ID
        // for one occurrence and assign fresh IDs to the others.
        QSet<QString> used(ids.cbegin(), ids.cend());
        for (int row = first; row < first + count; ++row) {
            if (!ids.at(row).isEmpty())
                continue;
            QString id = entries[static_cast<size_t>(row)].playlistItemId;
            if (id.isEmpty() || used.contains(id))
                id = QUuid::createUuid().toString(QUuid::Id128);
            ids[row] = id;
            used.insert(id);
        }
    }

    QVariantMap itemSnapshot(const MovieItem& item)
    {
        return {
            { QStringLiteral("movieId"), item.id },
            { QStringLiteral("playlistItemId"), item.playlistItemId },
            { QStringLiteral("title"), item.title },
            { QStringLiteral("displayTitle"), displayTitle(item) },
            { QStringLiteral("displaySubtitle"), itemDisplaySubtitle(item) },
            { QStringLiteral("itemType"), item.itemType },
            { QStringLiteral("seriesId"), item.seriesId },
            { QStringLiteral("seasonId"), item.seasonId },
            { QStringLiteral("seriesName"), item.seriesName },
            { QStringLiteral("album"), item.album },
            { QStringLiteral("albumId"), item.albumId },
            { QStringLiteral("albumArtist"), item.albumArtist },
            { QStringLiteral("albumPrimaryImageTag"), item.albumPrimaryImageTag },
            { QStringLiteral("posterTag"), item.posterTag },
            { QStringLiteral("year"), item.year },
            { QStringLiteral("director"), directorText(item) },
            { QStringLiteral("seasonNumber"), item.seasonNumber },
            { QStringLiteral("episodeNumber"), item.episodeNumber },
            { QStringLiteral("episodeNumberEnd"), item.episodeNumberEnd },
            { QStringLiteral("episodeCode"), itemEpisodeCode(item) },
            { QStringLiteral("genericEpisodeTitle"), isGenericEpisodeTitle(item) },
            { QStringLiteral("playable"), isPlayableItem(item) },
            { QStringLiteral("resumeTicks"), item.resumeTicks },
            { QStringLiteral("played"), item.played },
            { QStringLiteral("favorite"), item.favorite },
            { QStringLiteral("runtimeTicks"), item.runtimeTicks },
        };
    }

} // namespace

PlayQueueController::PlayQueueController(ItemStateLedger *ledger, PlaybackSource *api, QObject *parent)
    : QAbstractListModel(parent)
    , ItemStateFollower(ledger)
    , m_api(api)
    , m_outline(new PlayQueueOutlineModel(this, this))
{
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(500);
    connect(&m_saveTimer, &QTimer::timeout, this, &PlayQueueController::flushPersistence);
    connect(this, &PlayQueueController::queueChanged, this, [this] {
        ++m_persistenceGeneration;
        if (m_waiting && !m_suppressPersistenceSave && m_localQueue) {
            // Playing on and editing do not give up the rows that wait; only
            // playNow() and clear() do, which end the wait before this.
            if (m_deferredRestorePending)
                m_deferredRestoreGeneration = m_persistenceGeneration;
            if (showsWaitingQueue())
                saveWaitingQueue();
            else
                rebuildWaitingQueue();
            if (m_waiting)
                return;
        }
        if (!m_suppressPersistenceSave) {
            m_waiting.reset();
            clearDeferredRestore();
        }
        if (!m_database || !m_persistenceEnabled || !m_localQueue || m_suppressPersistenceSave)
            return;
        if (m_entries.empty())
            discardPersistedQueue();
        else {
            m_persistenceDirty = true;
            m_saveTimer.start();
        }
    });
    connect(this, &PlayQueueController::queueChanged, this, &PlayQueueController::stepsChanged);
}

void PlayQueueController::setSteps(std::optional<Steps> steps)
{
    if (std::exchange(m_steps, steps) != steps)
        emit stepsChanged();
}

void PlayQueueController::setPersistenceDatabase(DatabaseManager *database, std::function<bool(const QString&)> hidden)
{
    m_database = database;
    m_hidden = std::move(hidden);
}

void PlayQueueController::setPersistenceEnabled(bool enabled)
{
    if (enabled == m_persistenceEnabled)
        return;
    flushPersistence();
    ++m_persistenceGeneration;
    m_waiting.reset();
    clearDeferredRestore();
    m_persistenceEnabled = enabled;
    if (!enabled)
        m_localQueue = false;
}

void PlayQueueController::discardPersistedQueue()
{
    ++m_persistenceGeneration;
    m_waiting.reset();
    clearDeferredRestore();
    m_saveTimer.stop();
    m_persistenceDirty = false;
    if (m_database)
        m_database->saveSetting(QString::fromLatin1(kQueueStateKey), {});
}

void PlayQueueController::flushPersistence()
{
    if (!m_persistenceDirty)
        return;
    m_saveTimer.stop();
    m_persistenceDirty = false;
    if (!m_database || !m_persistenceEnabled || !m_localQueue)
        return;
    if (m_waiting) {
        writeState(m_waiting->saved);
        return;
    }
    if (m_entries.empty()) {
        discardPersistedQueue();
        return;
    }
    writeState(queueState());
}

QJsonObject PlayQueueController::queueState() const
{
    QJsonArray items;
    QJsonArray order;
    for (size_t i = 0; i < m_entries.size(); ++i) {
        items.append(savedRow(i));
        order.append(m_order[i]);
    }
    return { { QStringLiteral("version"), kQueueStateVersion }, { QStringLiteral("items"), items },
        { QStringLiteral("currentIndex"), currentIndex() }, { QStringLiteral("order"), order },
        { QStringLiteral("shuffled"), m_shuffled }, { QStringLiteral("repeatMode"), m_repeatMode },
        { QStringLiteral("orderedByHand"), m_orderedByHand } };
}

void PlayQueueController::keepWaitingQueue(const QString& payload, const std::vector<int>& remap)
{
    WaitingQueue waiting { QJsonDocument::fromJson(payload.toUtf8()).object(), {}, currentIndex() };
    for (size_t saved = 0; saved < remap.size(); ++saved) {
        if (remap[saved] >= 0)
            waiting.rows.push_back(static_cast<int>(saved));
    }
    m_waiting = std::move(waiting);
}

bool PlayQueueController::showsWaitingQueue() const
{
    const QJsonArray items = m_waiting->saved.value(QStringLiteral("items")).toArray();
    if (!m_localQueue || m_entries.size() != m_waiting->rows.size())
        return false;
    for (size_t i = 0; i < m_entries.size(); ++i) {
        const QJsonObject item = items.at(m_waiting->rows[i]).toObject();
        if (item.value(QStringLiteral("id")).toString() != m_entries[i].id
            || item.value(QStringLiteral("playlistItemId")).toString() != m_entries[i].playlistItemId)
            return false;
    }
    return true;
}

void PlayQueueController::saveWaitingQueue()
{
    QJsonObject saved = m_waiting->saved;
    if (saved.value(QStringLiteral("shuffled")).toBool() != m_shuffled) {
        std::vector<int> order;
        if (m_shuffled) {
            for (const int row : m_order)
                order.push_back(m_waiting->rows[static_cast<size_t>(row)]);
        }
        for (int row = 0; row < saved.value(QStringLiteral("items")).toArray().size(); ++row) {
            if (std::ranges::find(order, row) == order.end())
                order.push_back(row);
        }
        QJsonArray rows;
        for (const int row : order)
            rows.append(row);
        saved.insert(QStringLiteral("order"), rows);
        saved.insert(QStringLiteral("shuffled"), m_shuffled);
    }
    if (const int current = currentIndex(); current >= 0 && current != m_waiting->shownCurrent) {
        saved.insert(QStringLiteral("currentIndex"), m_waiting->rows[static_cast<size_t>(current)]);
        m_waiting->shownCurrent = current;
    }
    saved.insert(QStringLiteral("repeatMode"), m_repeatMode);
    if (saved == m_waiting->saved)
        return;
    m_waiting->saved = saved;
    m_persistenceDirty = true;
    m_saveTimer.start();
}

// Saves the edited rows with the waiting ones, each of which stays behind the
// row it followed. False when nothing waits any more.
bool PlayQueueController::rebuildWaitingQueue(const std::function<bool(const QString&)>& dropped)
{
    const auto key = [](const QString& id, const QString& playlistId) { return playlistId + QLatin1Char('\n') + id; };
    const QJsonArray before = m_waiting->saved.value(QStringLiteral("items")).toArray();
    std::vector<bool> shown(static_cast<size_t>(before.size()), false);
    QHash<QString, QList<int>> known;
    for (const int row : m_waiting->rows) {
        shown[static_cast<size_t>(row)] = true;
        const QJsonObject item = before.at(row).toObject();
        known[key(item.value(QStringLiteral("id")).toString(), item.value(QStringLiteral("playlistItemId")).toString())]
            .append(row);
    }
    std::vector<int> origin;
    QSet<int> remaining;
    QSet<QString> held;
    for (const MovieItem& entry : m_entries) {
        const auto identity = key(entry.id, entry.playlistItemId);
        held.insert(identity);
        const auto rows = known.find(identity);
        origin.push_back(rows == known.end() || rows->isEmpty() ? -1 : rows->takeFirst());
        remaining.insert(origin.back());
    }
    QHash<int, QList<int>> following;
    // A row that was always first stays first. If every earlier shown row
    // has gone, keep its followers within reach of the play cursor.
    constexpr int afterCurrent = -2;
    int previous = -1;
    for (int row = 0; row < before.size(); ++row) {
        if (shown[static_cast<size_t>(row)]) {
            if (remaining.contains(row))
                previous = row;
            else if (previous == -1)
                previous = afterCurrent;
        } else {
            const auto item = before.at(row).toObject();
            const auto id = item.value(QStringLiteral("id")).toString();
            if (!held.contains(key(id, item.value(QStringLiteral("playlistItemId")).toString()))
                && !(dropped && dropped(id)))
                following[previous].append(row);
        }
    }
    if (following.isEmpty()) {
        m_waiting.reset();
        clearDeferredRestore();
        return false;
    }
    QJsonArray items;
    std::vector<int> rows;
    std::vector<int> waiting;
    const auto placeFollowing = [&](int row) {
        for (const int waits : following.value(row)) {
            waiting.push_back(static_cast<int>(items.size()));
            items.append(before.at(waits));
        }
    };
    // Other rows than before: those that play come first.
    const bool continued = m_entries.empty() || std::ranges::any_of(origin, [](int row) { return row >= 0; });
    if (continued)
        placeFollowing(-1);
    for (size_t i = 0; i < m_entries.size(); ++i) {
        rows.push_back(static_cast<int>(items.size()));
        items.append(savedRow(i));
        if (continued && static_cast<int>(i) == currentIndex())
            placeFollowing(afterCurrent);
        if (origin[i] >= 0)
            placeFollowing(origin[i]);
    }
    if (!continued)
        placeFollowing(-1);
    if (!continued || m_entries.empty())
        placeFollowing(afterCurrent);
    QJsonArray order;
    if (m_shuffled) {
        for (const int row : m_order)
            order.append(rows[static_cast<size_t>(row)]);
        for (const int row : waiting)
            order.append(row);
    } else {
        for (int row = 0; row < items.size(); ++row)
            order.append(row);
    }
    const int current = currentIndex();
    m_waiting->rows = std::move(rows);
    m_waiting->shownCurrent = current;
    m_waiting->saved
        = QJsonObject { { QStringLiteral("version"), kQueueStateVersion }, { QStringLiteral("items"), items },
              { QStringLiteral("currentIndex"), current >= 0 ? m_waiting->rows[static_cast<size_t>(current)] : 0 },
              { QStringLiteral("order"), order }, { QStringLiteral("shuffled"), m_shuffled },
              { QStringLiteral("repeatMode"), m_repeatMode }, { QStringLiteral("orderedByHand"), m_orderedByHand } };
    if (!m_suppressPersistenceSave) {
        m_persistenceDirty = true;
        m_saveTimer.start();
    }
    return true;
}

QJsonObject PlayQueueController::savedRow(size_t index) const
{
    return { { QStringLiteral("id"), m_entries[index].id },
        { QStringLiteral("playlistItemId"), m_entries[index].playlistItemId },
        { QStringLiteral("userQueued"), bool(m_userQueued[index]) } };
}

void PlayQueueController::writeState(const QJsonObject& state)
{
    if (m_database && m_persistenceEnabled)
        m_database->saveSetting(QString::fromLatin1(kQueueStateKey),
            QString::fromUtf8(QJsonDocument(state).toJson(QJsonDocument::Compact)));
}

void PlayQueueController::suspendItems(const std::function<bool(const QString&)>& owned, ItemResolver resolve)
{
    // An answer from the retiring source must not republish a locked title.
    const bool affected = std::ranges::any_of(m_entries, [&](const auto& item) { return owned(item.id); });
    if (!affected && !m_restoreInFlight)
        return;
    ++m_persistenceGeneration;
    cancelEpisodeSuccessors();
    const bool local = m_localQueue && m_persistenceEnabled;
    if (local && !m_waiting && !m_entries.empty()) {
        std::vector<int> rows(m_entries.size());
        std::iota(rows.begin(), rows.end(), 0);
        m_waiting = WaitingQueue { queueState(), std::move(rows), currentIndex() };
    }
    // The model loses even its metadata immediately. Only the saved IDs
    // wait for the source to be published again after authorization.
    m_suppressPersistenceSave = true;
    for (int row = count() - 1; row >= 0; --row) {
        if (!owned(m_entries[static_cast<size_t>(row)].id))
            continue;
        if (m_waiting)
            m_waiting->rows.erase(m_waiting->rows.begin() + row);
        removeItem(row);
    }
    m_suppressPersistenceSave = false;
    if (!local)
        return;
    if (m_waiting)
        m_waiting->shownCurrent = currentIndex();
    flushPersistence();
    armDeferredRestore(std::move(resolve), {});
}

bool PlayQueueController::forgetItems(const std::function<bool(const QString&)>& owned)
{
    const auto rows = [this] {
        return m_waiting ? m_waiting->saved.value(QStringLiteral("items")).toArray().size() : qsizetype(count());
    };
    const qsizetype before = rows();
    // Commit our own edits first. Another window may have replaced the
    // queue since we read it, so prune only what is on disk now.
    flushPersistence();
    if (m_database)
        m_database->updateSetting(QString::fromLatin1(kQueueStateKey),
            [owned](const QString& payload) { return pruneSavedQueue(payload, owned); });

    // These model notifications, including Repeat, are not edits to save.
    ++m_persistenceGeneration;
    m_suppressPersistenceSave = true;
    for (int row = count() - 1; row >= 0; --row) {
        if (owned(m_entries[static_cast<size_t>(row)].id))
            removeItem(row);
    }
    if (m_waiting)
        rebuildWaitingQueue(owned);
    const bool changed = rows() != before;
    if (changed)
        setRepeatMode(QStringLiteral("RepeatNone"));
    m_suppressPersistenceSave = false;
    if (m_deferredRestorePending)
        m_deferredRestoreGeneration = m_persistenceGeneration;
    return changed;
}

void PlayQueueController::clearDeferredRestore()
{
    m_deferredRestorePending = false;
    m_deferredRestoreGeneration = 0;
    m_deferredResolver = {};
    m_deferredAccounts.clear();
}

void PlayQueueController::armDeferredRestore(ItemResolver resolve, const QStringList& deferredAccounts)
{
    // Retries come from availability events. A late authorization still counts.
    m_deferredResolver = std::move(resolve);
    m_deferredAccounts = QSet<QString>(deferredAccounts.cbegin(), deferredAccounts.cend());
    m_deferredRestorePending = true;
    m_deferredRestoreGeneration = m_persistenceGeneration;
}

bool PlayQueueController::matchesRestoredState(const std::vector<MovieItem>& entries,
    const std::vector<bool>& userQueued, const std::vector<int>& order, int orderIndex, bool shuffled,
    const QString& repeat) const
{
    if (m_entries.size() != entries.size() || m_userQueued != userQueued || m_order != order
        || m_orderIndex != orderIndex || m_shuffled != shuffled || m_repeatMode != repeat)
        return false;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (m_entries[i].id != entries[i].id || m_entries[i].playlistItemId != entries[i].playlistItemId)
            return false;
    }
    return true;
}

QCoro::Task<void> PlayQueueController::restorePersistedQueue(ItemResolver resolve)
{
    co_await runRestore(std::move(resolve), false);
}

QCoro::Task<void> PlayQueueController::retryDeferredRestore(QString accountId)
{
    if (!m_deferredRestorePending || !m_deferredResolver)
        co_return;
    if (m_restoreInFlight) {
        m_retryAfterRestore = true;
        co_return;
    }
    if (m_deferredRestoreGeneration != m_persistenceGeneration) {
        clearDeferredRestore();
        co_return;
    }
    if (!accountId.isEmpty() && !m_deferredAccounts.isEmpty() && !m_deferredAccounts.contains(accountId))
        co_return;
    flushPersistence(); // The retry reads what is saved.
    ItemResolver resolver = m_deferredResolver;
    co_await runRestore(std::move(resolver), true);
}

QCoro::Task<void> PlayQueueController::runRestore(ItemResolver resolve, bool isRetry)
{
    if (!m_database || !m_persistenceEnabled || m_restoreInFlight || (!isRetry && !m_entries.empty()))
        co_return;
    if (!isRetry)
        clearDeferredRestore();
    const QPointer<PlayQueueController> guard(this);
    m_restoreInFlight = true;
    const auto finishInFlight = qScopeGuard([guard] {
        if (!guard)
            return;
        guard->m_restoreInFlight = false;
        if (std::exchange(guard->m_retryAfterRestore, false))
            guard->retryDeferredRestore();
    });
    const quint64 generation = m_persistenceGeneration;
    const QString payload = co_await m_database->loadSettingAsync(QString::fromLatin1(kQueueStateKey));
    if (!guard || generation != m_persistenceGeneration || payload.isEmpty()) {
        if (guard && payload.isEmpty())
            clearDeferredRestore();
        co_return;
    }
    const auto snapshot = decodeQueue(payload);
    if (!snapshot) {
        clearDeferredRestore();
        discardPersistedQueue();
        co_return;
    }
    ResolvedItems resolved;
    try {
        resolved = co_await resolve(snapshot->ids);
    } catch (...) {
        resolved.hadTransientFailures = true;
    }
    if (!guard || generation != m_persistenceGeneration)
        co_return;
    QHash<QString, MovieItem> byId;
    for (const MovieItem& item : resolved.items) {
        if (isQueueable(item))
            byId.insert(item.id, item);
    }
    std::vector<MovieItem> entries;
    std::vector<bool> userQueued;
    std::vector<int> remap(static_cast<size_t>(snapshot->ids.size()), -1);
    for (qsizetype i = 0; i < snapshot->ids.size(); ++i) {
        const auto found = byId.constFind(snapshot->ids.at(i));
        if (found == byId.cend())
            continue;
        remap[static_cast<size_t>(i)] = static_cast<int>(entries.size());
        MovieItem item = *found;
        item.playlistItemId = snapshot->playlistIds.at(i);
        entries.push_back(std::move(item));
        userQueued.push_back(snapshot->userQueued[static_cast<size_t>(i)]);
    }
    if (entries.empty()) {
        if (resolved.hadTransientFailures) {
            qWarning() << "play queue: keeping saved queue snapshot after transient lookup failure";
            // A failed retry leaves the previous rows visible. Keep their
            // indices as well, so a subsequent lock hides the right rows.
            if (!m_waiting)
                keepWaitingQueue(payload, remap);
            armDeferredRestore(std::move(resolve), resolved.deferredAccounts);
            co_return;
        }
        clearDeferredRestore();
        discardPersistedQueue();
        if (!m_entries.empty()) {
            const int previousCurrent = currentIndex();
            cancelEpisodeSuccessors();
            beginResetModel();
            m_entries.clear();
            m_userQueued.clear();
            m_reportingIds.clear();
            m_order.clear();
            m_orderIndex = -1;
            m_shuffled = false;
            m_repeatMode = QStringLiteral("RepeatNone");
            endResetModel();
            emitQueueStateChanged(previousCurrent);
        }
        co_return;
    }
    auto [order, currentOrder] = survivingOrder(*snapshot, remap);
    const auto restoreRows = [&] {
        // A source coming back restores rows around the still-visible ones.
        // Follow saved row numbers, since several rows can share a title.
        QStringList ids(static_cast<qsizetype>(entries.size()));
        if (m_waiting && showsWaitingQueue()
            && m_waiting->saved == QJsonDocument::fromJson(payload.toUtf8()).object()) {
            for (size_t old = 0; old < m_waiting->rows.size(); ++old) {
                const int row = remap[static_cast<size_t>(m_waiting->rows[old])];
                if (row >= 0)
                    ids[row] = m_reportingIds.at(static_cast<qsizetype>(old));
            }
        }
        m_newlyWatched.clear();
        m_entries = std::move(entries);
        m_userQueued = std::move(userQueued);
        m_orderedByHand = snapshot->orderedByHand;
        m_reportingIds = std::move(ids);
        fillReportingIds(m_entries, m_reportingIds, 0, rowCount());
    };
    if (resolved.hadTransientFailures) {
        quint64 expectedGeneration = generation;
        if (m_orderedByHand != snapshot->orderedByHand
            || !matchesRestoredState(entries, userQueued, order, currentOrder, snapshot->shuffled, snapshot->repeat)) {
            const int previousCurrent = currentIndex();
            cancelEpisodeSuccessors();
            m_suppressPersistenceSave = true;
            const auto restoreSaveFlag = qScopeGuard([guard] {
                if (guard)
                    guard->m_suppressPersistenceSave = false;
            });
            beginResetModel();
            restoreRows();
            m_order = std::move(order);
            m_orderIndex = currentOrder;
            m_shuffled = snapshot->shuffled;
            m_repeatMode = snapshot->repeat;
            m_localQueue = true;
            endResetModel();
            // Only model notifications: restoration never requests or starts playback.
            emitQueueStateChanged(previousCurrent);
            expectedGeneration = generation + 1;
        }
        qWarning() << "play queue: restored resolvable items and kept saved snapshot after transient lookup failure";
        if (guard && m_persistenceGeneration == expectedGeneration) {
            keepWaitingQueue(payload, remap);
            armDeferredRestore(std::move(resolve), resolved.deferredAccounts);
        }
        co_return;
    }
    clearDeferredRestore();
    const int previousCurrent = currentIndex();
    cancelEpisodeSuccessors();
    beginResetModel();
    restoreRows();
    m_waiting.reset();
    m_order = std::move(order);
    m_orderIndex = currentOrder;
    m_shuffled = snapshot->shuffled;
    m_repeatMode = snapshot->repeat;
    m_localQueue = true;
    endResetModel();
    // Only model notifications: restoration never requests or starts playback.
    emitQueueStateChanged(previousCurrent);
    flushPersistence();
}

int PlayQueueController::rowCount(const QModelIndex& parent) const
{
    if (parent.isValid())
        return 0;
    return static_cast<int>(m_entries.size());
}

QVariant PlayQueueController::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= rowCount())
        return {};

    const MovieItem& item = m_entries[static_cast<size_t>(index.row())];
    switch (role) {
    case ItemIdRole:
        return item.id;
    case PlaylistItemIdRole:
        return item.playlistItemId;
    case TitleRole:
        return item.title;
    case DisplayTitleRole:
        return displayTitle(item);
    case DisplaySubtitleRole:
        return itemDisplaySubtitle(item);
    case ItemTypeRole:
        return item.itemType;
    case SeriesIdRole:
        return item.seriesId;
    case SeasonIdRole:
        return item.seasonId;
    case SeriesNameRole:
        return item.seriesName;
    case YearRole:
        return item.year;
    case SeasonNumberRole:
        return item.seasonNumber;
    case EpisodeNumberRole:
        return item.episodeNumber;
    case EpisodeNumberEndRole:
        return item.episodeNumberEnd;
    case EpisodeCodeRole:
        return itemEpisodeCode(item);
    case GenericEpisodeTitleRole:
        return isGenericEpisodeTitle(item);
    case PlayableRole:
        return isPlayableItem(item);
    case ItemRole:
        return QVariant::fromValue(item);
    case ProgressRole:
        return playbackProgress(item);
    case UserQueuedRole:
        return isUserQueued(index.row());
    default:
        return {};
    }
}

QHash<int, QByteArray> PlayQueueController::roleNames() const
{
    return {
        { ItemIdRole, "movieId" },
        { PlaylistItemIdRole, "playlistItemId" },
        { TitleRole, "title" },
        { DisplayTitleRole, "displayTitle" },
        { DisplaySubtitleRole, "displaySubtitle" },
        { ItemTypeRole, "itemType" },
        { SeriesIdRole, "seriesId" },
        { SeasonIdRole, "seasonId" },
        { SeriesNameRole, "seriesName" },
        { YearRole, "year" },
        { SeasonNumberRole, "seasonNumber" },
        { EpisodeNumberRole, "episodeNumber" },
        { EpisodeNumberEndRole, "episodeNumberEnd" },
        { EpisodeCodeRole, "episodeCode" },
        { GenericEpisodeTitleRole, "genericEpisodeTitle" },
        { PlayableRole, "playable" },
        { ItemRole, "item" },
        { ProgressRole, "progress" },
        { UserQueuedRole, "userQueued" },
    };
}

std::vector<PlaybackQueueItem> PlayQueueController::nowPlayingQueue() const
{
    std::vector<PlaybackQueueItem> queue;
    queue.reserve(m_order.size());
    for (int naturalIndex : m_order) {
        if (naturalIndex < 0 || naturalIndex >= rowCount())
            continue;
        const MovieItem& item = m_entries[static_cast<size_t>(naturalIndex)];
        queue.push_back({ item.id, item.playlistItemId });
    }
    return queue;
}

QString PlayQueueController::reportingEntryId(int orderIndex) const
{
    return m_reportingIds.at(m_order.at(orderIndex));
}

void PlayQueueController::insertReportingIds(int first, int count, const QStringList& kept)
{
    for (int i = 0; i < count; ++i)
        m_reportingIds.insert(first + i, kept.value(i));
    fillReportingIds(m_entries, m_reportingIds, first, count);
}

bool PlayQueueController::matchesQueue(const std::vector<MovieItem>& items, int currentIndex) const
{
    if (m_shuffled || currentIndex != this->currentIndex() || items.size() != m_entries.size())
        return false;

    for (size_t row = 0; row < items.size(); ++row) {
        const MovieItem& incoming = items[row];
        const MovieItem& held = m_entries[row];
        // playlistItemId is the group's identity for a row; ids alone would
        // call two copies of the same track in one queue identical.
        if (incoming.playlistItemId != held.playlistItemId || incoming.id != held.id)
            return false;
    }
    return true;
}

QVariantMap PlayQueueController::get(int index) const
{
    if (index < 0 || index >= rowCount())
        return {};
    return itemSnapshot(m_entries[static_cast<size_t>(index)]);
}

bool PlayQueueController::albumInOrder() const
{
    // The loose songs of a folder share an ID, but no name.
    if (m_shuffled || m_entries.size() < 2 || m_entries.front().albumId.isEmpty() || m_entries.front().album.isEmpty())
        return false;
    // A provider can supply disc/track numbers in the season/episode fields.
    // Otherwise its natural queue order is the only order we have.
    std::pair<int, int> previous {};
    for (const auto& item : m_entries) {
        if (item.itemType != QLatin1String("Audio") || item.albumId != m_entries.front().albumId)
            return false;
        if (item.episodeNumber > 0) {
            const auto position = std::pair(std::max(0, item.seasonNumber), item.episodeNumber);
            if (position <= previous)
                return false;
            previous = position;
        }
    }
    return true;
}

bool PlayQueueController::hasMultipleMusicTracks() const
{
    int tracks = 0;
    for (const auto& item : m_entries) {
        if (item.itemType == QStringLiteral("Audio") && ++tracks == 2)
            return true;
    }
    return false;
}

bool PlayQueueController::hasPlaylistItems() const
{
    return std::any_of(
        m_entries.cbegin(), m_entries.cend(), [](const MovieItem& item) { return !item.playlistItemId.isEmpty(); });
}

MovieItem PlayQueueController::nextUnplayedEpisode(const MovieItem& episode) const
{
    if (episode.seriesId.isEmpty() || episode.seasonNumber == 0)
        return {};
    const MovieItem *successor = nullptr;
    const auto completedOrder = std::pair(seasonOrder(episode.seasonNumber), effectiveEpisodeEnd(episode));
    for (const MovieItem& candidate : m_entries) {
        if (candidate.itemType != QStringLiteral("Episode") || candidate.seasonNumber == 0 || !isPlayableItem(candidate)
            || candidate.played || candidate.seriesId != episode.seriesId || itemCoversId(episode, candidate.id)
            || itemCoversId(candidate, episode.id) || itemsShareMediaFile(episode, candidate))
            continue;
        const auto order = std::pair(seasonOrder(candidate.seasonNumber), candidate.episodeNumber);
        if (order <= completedOrder)
            continue;
        if (!successor || order < std::pair(seasonOrder(successor->seasonNumber), successor->episodeNumber))
            successor = &candidate;
    }
    return successor ? *successor : MovieItem {};
}

void PlayQueueController::applyUserState(const QString& itemId, const UserState& state)
{
    for (int row = 0; row < rowCount(); ++row) {
        auto& item = m_entries[static_cast<size_t>(row)];
        const bool played = item.played;
        if (!setItemUserState(item, itemId, state))
            continue;
        if (item.itemType == u"Episode" && item.played != played) {
            if (item.played && !m_leftByHand.contains(item.id))
                m_newlyWatched.insert(item.id);
            else
                m_newlyWatched.remove(item.id);
        }
        const QModelIndex changed = index(row);
        emit dataChanged(changed, changed, { ItemRole, ProgressRole });
    }
}

void PlayQueueController::visitItems(const ItemVisitor& visit) const
{
    std::for_each(m_entries.cbegin(), m_entries.cend(), visit);
}

bool PlayQueueController::updatePeople(const QString& itemId, const QList<PersonItem>& people)
{
    if (itemId.isEmpty())
        return false;

    bool updated = false;
    for (int row = 0; row < rowCount(); ++row) {
        MovieItem& item = m_entries[static_cast<size_t>(row)];
        if (item.id != itemId || item.people == people)
            continue;
        item.people = people;
        updated = true;
        const QModelIndex changed = index(row);
        emit dataChanged(changed, changed, { ItemRole });
    }
    if (updated)
        emit queueChanged();
    return updated;
}

int PlayQueueController::nextIndex() const
{
    return neighbour(currentIndex(), 1);
}

bool PlayQueueController::automaticEpisode(int index) const
{
    const int current = currentIndex();
    if (current < 0 || index <= current || index >= rowCount() || m_shuffled || m_orderedByHand
        || m_repeatMode != QStringLiteral("RepeatNone") || isUserQueued(index))
        return false;
    const auto& next = m_entries[static_cast<size_t>(index)];
    if (next.itemType != u"Episode" || next.seriesId.isEmpty() || !next.playlistItemId.isEmpty())
        return false;
    // Behind what the viewer picked, the series goes on where it was.
    if (isUserQueued(current))
        return true;
    const auto& episode = m_entries[static_cast<size_t>(current)];
    return episode.itemType == u"Episode" && next.seriesId == episode.seriesId && episode.playlistItemId.isEmpty();
}

bool PlayQueueController::newlyWatched(int index) const
{
    return index >= 0 && index < rowCount() && m_newlyWatched.contains(m_entries[static_cast<size_t>(index)].id);
}

int PlayQueueController::advanceIndex() const
{
    int index = nextIndex();
    while (automaticEpisode(index) && newlyWatched(index))
        ++index;
    return index < rowCount() ? index : -1;
}

void PlayQueueController::pickedByHand()
{
    m_newlyWatched.clear();
    // The stop of the one that is left can still mark it as watched.
    m_leftByHand.insert(currentItem().id);
}

bool PlayQueueController::next()
{
    if (nextIndex() < 0)
        return false;
    pickedByHand();
    setCurrentOrderIndex((m_orderIndex + 1) % static_cast<int>(m_order.size()));
    return true;
}

bool PlayQueueController::previous()
{
    if (neighbour(currentIndex(), -1) < 0)
        return false;
    pickedByHand();
    setCurrentOrderIndex(m_orderIndex > 0 ? m_orderIndex - 1 : static_cast<int>(m_order.size()) - 1);
    return true;
}

bool PlayQueueController::advanceAfterCompletion()
{
    if (m_repeatMode == QStringLiteral("RepeatOne"))
        return currentIndex() >= 0;
    m_leftByHand.clear();
    return goTo(advanceIndex());
}

void PlayQueueController::setRepeatMode(const QString& mode)
{
    if (mode == m_repeatMode
        || (mode != QStringLiteral("RepeatNone") && mode != QStringLiteral("RepeatAll")
            && mode != QStringLiteral("RepeatOne")))
        return;
    m_repeatMode = mode;
    // Wrapping changes the availability of Next/Previous without moving the
    // cursor; queueChanged reevaluates those bindings.
    emit queueChanged();
}

bool PlayQueueController::playAt(int index)
{
    if (index < 0 || index >= rowCount())
        return false;
    pickedByHand();
    return goTo(index);
}

bool PlayQueueController::playEntry(const QString& entry, const QString& remove)
{
    const int discard = rowOf(remove);
    if (discard < 0)
        return playAt(rowOf(entry));
    if (entry == remove || rowOf(entry) < 0)
        return false;
    const int previous = currentIndex();
    pickedByHand();
    takeOut(discard);
    m_orderIndex = orderPosition(rowOf(entry));
    emitQueueStateChanged(previous);
    return true;
}

bool PlayQueueController::goTo(int index)
{
    const int position = orderPosition(index);
    if (position < 0)
        return false;
    setCurrentOrderIndex(position);
    return true;
}

int PlayQueueController::orderPosition(int row) const
{
    const auto found = std::ranges::find(m_order, row);
    return found == m_order.end() ? -1 : static_cast<int>(found - m_order.begin());
}

int PlayQueueController::neighbour(int row, int direction) const
{
    const int count = static_cast<int>(m_order.size());
    const int position = orderPosition(row);
    const int there = position + direction;
    if (position < 0 || (m_repeatMode != QStringLiteral("RepeatAll") && (there < 0 || there >= count)))
        return -1;
    return m_order[static_cast<size_t>((there + count) % count)];
}

void PlayQueueController::setShuffled(bool shuffled)
{
    if (m_shuffled == shuffled)
        return;

    const int previousCurrent = currentIndex();
    m_shuffled = shuffled;
    if (m_entries.empty()) {
        emit queueChanged();
        return;
    }

    if (m_shuffled)
        rebuildShuffledOrder(previousCurrent);
    else {
        layOutPicks();
        m_orderIndex = std::max(0, currentIndex());
        rebuildNaturalOrder();
    }
    dropRepeats();
    emitQueueStateChanged(previousCurrent);
}

// Out of shuffle the rows play as they stand. A pick that has played goes before
// the title that plays, or it would come again, and one that waits behind it,
// or it never would. A list of the viewer's own plays as it stands.
void PlayQueueController::layOutPicks()
{
    if (!followsSeries())
        return;
    QStringList played;
    QStringList waiting;
    for (int row = 0; row < rowCount(); ++row) {
        if (!isUserQueued(row) || row == currentIndex())
            continue;
        const bool over = orderPosition(row) < m_orderIndex;
        if (over != (row < currentIndex()))
            (over ? played : waiting).append(m_reportingIds.at(row));
    }
    const auto move = [this](const QString& id, int past) {
        const int from = rowOf(id);
        const MovieItem entry = m_entries[static_cast<size_t>(from)];
        takeOut(from);
        const int at = currentIndex() + past;
        insertRows({ entry }, at, true, { id });
        m_order.insert(past ? m_order.end() : m_order.begin() + m_orderIndex++, at);
    };
    for (const QString& id : std::as_const(played))
        move(id, 0);
    for (int i = 0; i < waiting.size(); ++i)
        move(waiting.at(i), i + 1);
}

// Another order brings back episodes that have played. One that has been queued
// again since, or that plays, needs no second row. A list the viewer started
// stays whole.
void PlayQueueController::dropRepeats()
{
    const bool series = followsSeries();
    for (int position = static_cast<int>(m_order.size()) - 1; position > m_orderIndex; --position) {
        const int row = m_order[static_cast<size_t>(position)];
        const int first = mergeTargetRow(m_entries[static_cast<size_t>(row)]);
        if (first >= 0 && first != row && (series || isUserQueued(row)))
            takeOut(row);
    }
}

bool PlayQueueController::moveItem(int from, int to)
{
    return moveRange(from, 1, to);
}

bool PlayQueueController::removeItem(int index)
{
    if (index < 0 || index >= rowCount())
        return false;

    const int previousCurrent = currentIndex();
    takeOut(index);
    emitQueueStateChanged(previousCurrent);
    return true;
}

void PlayQueueController::takeOut(int index)
{
    beginRemoveRows({}, index, index);
    m_newlyWatched.remove(m_entries[static_cast<size_t>(index)].id);
    m_entries.erase(m_entries.begin() + index);
    m_userQueued.erase(m_userQueued.begin() + index);
    m_reportingIds.removeAt(index);
    endRemoveRows();

    // Drop the row from the play order and relabel the natural indices above
    // it. Rebuilding instead would throw away a shuffle the user did not ask to
    // end, which is what removing a row used to do.
    const auto removed = std::find(m_order.begin(), m_order.end(), index);
    const int removedOrderPos = removed == m_order.end() ? -1 : static_cast<int>(removed - m_order.begin());
    if (removed != m_order.end())
        m_order.erase(removed);
    for (int& natural : m_order) {
        if (natural > index)
            --natural;
    }

    if (m_order.empty()) {
        m_orderIndex = -1;
    } else {
        // Removing the playing row leaves the cursor in place, which now names
        // whatever followed it; the caller restarts playback on that entry.
        if (removedOrderPos >= 0 && removedOrderPos < m_orderIndex)
            --m_orderIndex;
        m_orderIndex = std::clamp(m_orderIndex, 0, static_cast<int>(m_order.size()) - 1);
    }
}

void PlayQueueController::replaceVisibleRows()
{
    if (m_waiting && m_hidden)
        rebuildWaitingQueue([this](const auto& id) { return !m_hidden(id); });
    else
        m_waiting.reset();
}

void PlayQueueController::clear()
{
    cancelEpisodeSuccessors();
    setRepeatMode(QStringLiteral("RepeatNone"));
    replaceVisibleRows();
    if (m_entries.empty()) {
        if (m_persistenceEnabled && !m_waiting)
            discardPersistedQueue();
        return;
    }
    m_localQueue = m_persistenceEnabled;
    const int previousCurrent = currentIndex();
    beginResetModel();
    m_entries.clear();
    m_newlyWatched.clear();
    m_userQueued.clear();
    m_reportingIds.clear();
    m_order.clear();
    m_orderIndex = -1;
    m_shuffled = false;
    endResetModel();
    emitQueueStateChanged(previousCurrent);
}

bool PlayQueueController::playNow(const std::vector<MovieItem>& items, int startIndex, bool userQueued, bool more)
{
    return playList(prepare(items, startIndex, m_shuffled, more), more, userQueued);
}

bool PlayQueueController::holdsList(const std::vector<MovieItem>& items, bool more) const
{
    std::vector<const MovieItem *> held;
    for (size_t row = 0; row < m_entries.size(); ++row) {
        if (!m_userQueued[row])
            held.push_back(&m_entries[row]);
    }
    if (held.empty() || items.empty())
        return false;
    // A song can start before the rest of its album is here.
    const auto ofAlbum = [&](const MovieItem& item) {
        return item.itemType == u"Audio" && !item.albumId.isEmpty() && item.albumId == items.front().albumId;
    };
    if (std::ranges::all_of(items, ofAlbum)
        && std::ranges::all_of(held, [&](const MovieItem *item) { return ofAlbum(*item); }))
        return true;
    return (more ? held.size() >= items.size() : held.size() == items.size())
        && std::equal(items.begin(), items.end(), held.begin(),
            [](const MovieItem& item, const MovieItem *other) { return item.id == other->id; });
}

std::vector<MovieItem> PlayQueueController::rowsFor(const std::vector<MovieItem>& items, int& index) const
{
    const int startIndex = std::exchange(index, -1);
    std::vector<MovieItem> nextEntries;
    nextEntries.reserve(items.size());
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const MovieItem& candidate = items[static_cast<size_t>(i)];
        if (!isQueueable(candidate))
            continue;
        const auto existing = std::find_if(nextEntries.begin(), nextEntries.end(),
            [&candidate](const MovieItem& entry) { return shouldCollapseQueueEpisodes(entry, candidate); });
        if (existing != nextEntries.end()) {
            *existing = joined(*existing, candidate);
            if (i == startIndex)
                index = static_cast<int>(std::distance(nextEntries.begin(), existing));
            continue;
        }
        if (i == startIndex)
            index = static_cast<int>(nextEntries.size());
        nextEntries.push_back(candidate);
    }
    return nextEntries;
}

PlayQueueController::List PlayQueueController::prepare(
    const std::vector<MovieItem>& items, int start, std::optional<bool> shuffled, bool more) const
{
    List list;
    list.rows = rowsFor(items, start);
    if (start < 0)
        return {};
    const bool same = holdsList(list.rows, more);
    list.wraps = same && m_repeatMode == u"RepeatAll";
    list.shuffled = shuffled.value_or(same && m_shuffled);
    list.order.resize(list.rows.size());
    std::iota(list.order.begin(), list.order.end(), 0);
    list.at = start;
    if (list.shuffled) {
        std::swap(list.order.front(), list.order[size_t(start)]);
        std::shuffle(list.order.begin() + 1, list.order.end(), *QRandomGenerator::global());
        list.at = 0;
    }
    return list;
}

int PlayQueueController::List::neighbour(int from, int direction) const
{
    const int count = int(order.size());
    const int next = from + direction;
    return from < 0 || (!wraps && (next < 0 || next >= count)) ? -1 : (next + count) % count;
}

void PlayQueueController::List::prune(const std::function<bool(const QString&)>& owned)
{
    if (at < 0)
        return;
    const int current = row();
    std::vector<int> remap;
    int kept = 0;
    remap.reserve(rows.size());
    std::erase_if(rows, [&](const auto& item) {
        const bool remove = owned(item.id);
        remap.push_back(remove ? -1 : kept++);
        return remove;
    });
    for (int& index : order)
        index = remap[size_t(index)];
    std::erase(order, -1);
    const auto found = std::ranges::find(order, remap[size_t(current)]);
    at = found == order.end() ? -1 : int(found - order.begin());
}

bool PlayQueueController::playList(List list, bool more, bool userQueued, bool keepWaiting)
{
    if (list.at < 0)
        return false;

    cancelEpisodeSuccessors();
    const int previousCurrent = currentIndex();
    if (!keepWaiting) {
        const bool sameList = !userQueued && holdsList(list.rows, more);
        if (!sameList)
            ++m_listId;
        replaceVisibleRows();
        if (!userQueued && !sameList)
            m_repeatMode = QStringLiteral("RepeatNone");
    }
    beginResetModel();
    pickedByHand();
    m_entries = std::move(list.rows);
    m_localQueue = m_persistenceEnabled;
    m_userQueued.assign(m_entries.size(), userQueued);
    m_orderedByHand = false;
    m_reportingIds.clear();
    insertReportingIds(0, rowCount());
    m_order = std::move(list.order);
    m_orderIndex = list.at;
    m_shuffled = list.shuffled;
    endResetModel();
    emitQueueStateChanged(previousCurrent);
    return true;
}

bool PlayQueueController::playNow(const MovieItem& item, bool userQueued)
{
    return playNow(std::vector<MovieItem> { item }, 0, userQueued);
}

MovieItem PlayQueueController::joined(const MovieItem& left, const MovieItem& right) const
{
    MovieItem row = mergeMultiEpisodeItems(left, right);
    if (ledger())
        ledger()->overlay(row);
    return row;
}

int PlayQueueController::mergeTargetRow(const MovieItem& item) const
{
    for (int position = std::max(0, m_orderIndex); position < static_cast<int>(m_order.size()); ++position) {
        const int row = m_order[static_cast<size_t>(position)];
        if (shouldCollapseQueueEpisodes(m_entries[static_cast<size_t>(row)], item))
            return row;
    }
    return -1;
}

bool PlayQueueController::replaceCurrent(const MovieItem& item)
{
    const int row = currentIndex();
    if (row < 0 || row >= rowCount() || item.id.isEmpty())
        return false;
    replaceEntry(row, item);
    return true;
}

void PlayQueueController::replaceEntry(int row, const MovieItem& item)
{
    m_entries[static_cast<size_t>(row)] = item;
    const QModelIndex changed = index(row);
    emit dataChanged(changed, changed);
    if (row == currentIndex())
        emit queueChanged();
    flushPersistence();
}

// Whether the rows nobody picked are a series that goes on by itself, and not
// a list the viewer started, such as an album or a playlist.
bool PlayQueueController::followsSeries() const
{
    QString series;
    for (size_t row = 0; row < m_entries.size(); ++row) {
        const MovieItem& entry = m_entries[row];
        if (m_userQueued[row])
            continue;
        if (entry.itemType != u"Episode" || entry.seriesId.isEmpty() || !entry.playlistItemId.isEmpty()
            || (!series.isEmpty() && entry.seriesId != series))
            return false;
        series = entry.seriesId;
    }
    return !series.isEmpty();
}

int PlayQueueController::endOfPicks() const
{
    int position = static_cast<int>(m_order.size());
    if (followsSeries()) {
        while (position > m_orderIndex + 1 && !isUserQueued(m_order[static_cast<size_t>(position - 1)]))
            --position;
    }
    return position;
}

MovieItem PlayQueueController::itemBefore(int row) const
{
    const int position = orderPosition(row);
    return position > std::max(0, m_orderIndex)
        ? m_entries[static_cast<size_t>(m_order[static_cast<size_t>(position - 1)])]
        : MovieItem {};
}

bool PlayQueueController::playNext(const MovieItem& item)
{
    return pick({ item }, true) >= 0;
}

bool PlayQueueController::addToQueue(const MovieItem& item)
{
    return pick({ item }, false) >= 0;
}

bool PlayQueueController::addToQueue(const std::vector<MovieItem>& items, bool next)
{
    return pick(items, next) >= 0;
}

// The one rule for what the viewer queues, in the order it plays, shuffled or
// not: the title that plays, what they picked, one press after the other, and
// then what follows by itself. An episode that was to come anyway moves up into
// the new block with its reporting ID; one that plays now is not queued again.
int PlayQueueController::pick(const std::vector<MovieItem>& items, bool next)
{
    std::vector<MovieItem> block;
    QStringList ids;
    bool playsNow = false;
    const int previousCurrent = currentIndex();
    for (const MovieItem& item : items) {
        if (!isQueueable(item))
            continue;
        const auto queued = std::ranges::find_if(
            block, [&item](const MovieItem& entry) { return shouldCollapseQueueEpisodes(entry, item); });
        if (queued != block.end()) {
            *queued = joined(*queued, item);
            continue;
        }
        const int row = mergeTargetRow(item);
        if (row >= 0 && row == currentIndex()) {
            replaceEntry(row, joined(m_entries[static_cast<size_t>(row)], item));
            playsNow = true;
            continue;
        }
        block.push_back(row < 0 ? item : joined(m_entries[static_cast<size_t>(row)], item));
        ids.append(row < 0 ? QString() : m_reportingIds.at(row));
        if (row >= 0)
            takeOut(row);
    }
    if (block.empty())
        return playsNow ? currentIndex() : -1;
    if (m_entries.empty())
        return playNow(block, 0, true) ? 0 : -1;

    const int position = next ? m_orderIndex + 1 : endOfPicks();
    // Beside the title or the pick it plays after, so that it still does once
    // shuffle is off. Behind a whole list it stands at the end.
    const int before = position > 0 ? m_order[static_cast<size_t>(position - 1)] : -1;
    const int at = before == currentIndex() || isUserQueued(before) ? before + 1 : rowCount();
    insertRows(block, at, true, ids);
    m_order.insert(m_order.begin() + position, block.size(), 0);
    std::iota(m_order.begin() + position, m_order.begin() + position + static_cast<int>(block.size()), at);
    m_orderIndex = std::max(0, m_orderIndex);
    emitQueueStateChanged(previousCurrent);
    return at;
}

void PlayQueueController::insertRows(
    const std::vector<MovieItem>& items, int at, bool userQueued, const QStringList& reportingIds)
{
    const int added = static_cast<int>(items.size());
    beginInsertRows({}, at, at + added - 1);
    m_entries.insert(m_entries.begin() + at, items.begin(), items.end());
    m_userQueued.insert(m_userQueued.begin() + at, items.size(), userQueued);
    insertReportingIds(at, added, reportingIds);
    endInsertRows();
    for (int& natural : m_order) {
        if (natural >= at)
            natural += added;
    }
}

void PlayQueueController::extendList(const std::vector<MovieItem>& items, bool before)
{
    if (m_entries.empty())
        return;
    std::vector<MovieItem> added;
    bool merged = false;
    bool currentUpdated = false;
    for (const MovieItem& item : items) {
        if (!isQueueable(item))
            continue;
        if (const int row = mergeTargetRow(item); row >= 0) {
            MovieItem& existing = m_entries[static_cast<size_t>(row)];
            existing = joined(existing, item);
            const QModelIndex changed = index(row);
            emit dataChanged(changed, changed);
            currentUpdated |= row == currentIndex();
            merged = true;
            continue;
        }
        const auto incoming = std::ranges::find_if(
            added, [&item](const MovieItem& entry) { return shouldCollapseQueueEpisodes(entry, item); });
        if (incoming != added.end())
            *incoming = joined(*incoming, item);
        else
            added.push_back(item);
    }
    if (added.empty()) {
        if (currentUpdated)
            emit queueChanged();
        if (merged)
            flushPersistence();
        return;
    }

    const int previousCurrent = currentIndex();
    const int at = before ? 0 : rowCount();
    const int count = static_cast<int>(added.size());
    insertRows(added, at, false);
    if (m_shuffled) {
        // Insert each new row uniformly into the unplayed suffix.
        for (int i = 0; i < count; ++i) {
            m_order.push_back(at + i);
            const int slot = QRandomGenerator::global()->bounded(m_orderIndex + 1, int(m_order.size()));
            std::swap(m_order.back(), m_order[size_t(slot)]);
        }
    } else {
        m_order.insert(m_order.begin() + at, added.size(), 0);
        std::iota(m_order.begin() + at, m_order.begin() + at + count, at);
        if (before)
            m_orderIndex += count;
    }
    emitQueueStateChanged(previousCurrent);
}

bool PlayQueueController::moveRange(int from, int count, int to)
{
    // `to` is where the block lands once it has been lifted out, matching
    // moveItem's own erase-then-insert reading of its arguments.
    const int rows = rowCount();
    if (from < 0 || count <= 0 || from >= rows || count > rows - from || to < 0 || to > rows - count || to == from)
        return false;

    const int previousCurrent = currentIndex();
    int nextCurrent = previousCurrent;
    if (previousCurrent >= from && previousCurrent < from + count)
        nextCurrent += to - from;
    else if (to < from && previousCurrent >= to && previousCurrent < from)
        nextCurrent += count;
    else if (to > from && previousCurrent >= from + count && previousCurrent < to + count)
        nextCurrent -= count;

    if (!beginMoveRows({}, from, from + count - 1, {}, to > from ? to + count : to))
        return false;
    // Rotate the block and the rows it crosses once. Moving each member
    // separately shifted the queue, rebuilt its play order and invalidated
    // the outline once per episode in a folded run.
    const auto moveBlock = [from, count, to](auto& values) {
        if (to < from)
            std::rotate(values.begin() + to, values.begin() + from, values.begin() + from + count);
        else
            std::rotate(values.begin() + from, values.begin() + from + count, values.begin() + to + count);
    };
    moveBlock(m_entries);
    moveBlock(m_userQueued);
    moveBlock(m_reportingIds);
    m_orderedByHand = true;
    // Manual moves end shuffle so the visible order is also the play order.
    // Publish the final cursor before rowsMoved lets the outline inspect it.
    m_shuffled = false;
    rebuildNaturalOrder();
    m_orderIndex = nextCurrent;
    endMoveRows();
    emitQueueStateChanged(previousCurrent);
    return true;
}

void PlayQueueController::enqueueEpisodeSuccessors(const MovieItem& episode, const std::shared_ptr<void>& asking)
{
    cancelEpisodeSuccessors();
    const quint64 generation = m_successorGeneration;
    if (!m_api || episode.itemType != QStringLiteral("Episode") || episode.seriesId.isEmpty() || !m_api->signedIn()) {
        emit successorLookupFinished(false);
        return;
    }
    m_successorItemId = episode.id;
    Async::runScoped(
        this, m_api->fetchSeriesEpisodes(episode.seriesId),
        [this, episode, generation, asking](const std::vector<MovieItem>& episodes) {
            if (generation != m_successorGeneration)
                return;
            m_successorItemId.clear();
            // Another row was chosen before this one ended.
            if (currentItem().id != episode.id) {
                emit successorLookupFinished(false);
                return;
            }
            auto current = std::find_if(episodes.begin(), episodes.end(), [&episode](const MovieItem& candidate) {
                return itemCoversId(candidate, episode.id) || itemCoversId(episode, candidate.id);
            });
            if (current == episodes.end()) {
                current = std::find_if(episodes.begin(), episodes.end(), [&episode](const MovieItem& candidate) {
                    return candidate.seasonNumber == episode.seasonNumber && itemsShareMediaFile(candidate, episode);
                });
            }
            if (current == episodes.end()) {
                emit successorLookupFinished(false);
                return;
            }
            const int completedSeason = current->seasonNumber > 0 ? current->seasonNumber : episode.seasonNumber;
            const int completedEnd = std::max(effectiveEpisodeEnd(*current), effectiveEpisodeEnd(episode));
            std::vector<MovieItem> successors;
            // A later episode may already have played as a pick in this run,
            // even on a rewatch where its watched state never changed.
            QSet<QString> picked;
            for (int position = 0; position <= m_orderIndex; ++position) {
                const int row = m_order[size_t(position)];
                if (isUserQueued(row)) {
                    for (const auto& id : itemCoveredIds(itemAt(row)))
                        picked.insert(id);
                }
            }
            std::copy_if(++current, episodes.end(), std::back_inserter(successors),
                [&episode, &picked, completedSeason, completedEnd](const MovieItem& item) {
                    if (picked.contains(item.id))
                        return false;
                    if (item.id.isEmpty() || !isPlayableItem(item)
                        || (item.seasonNumber == 0) != (completedSeason == 0))
                        return false;
                    if (itemCoversId(episode, item.id) || itemCoversId(item, episode.id)
                        || itemsShareMediaFile(episode, item))
                        return false;
                    if (completedSeason > 0 && completedEnd > 0 && item.seasonNumber == completedSeason
                        && item.episodeNumber > 0 && item.episodeNumber <= completedEnd)
                        return false;
                    return true;
                });
            successors = ledger() ? ledger()->joinEpisodes(std::move(successors))
                                  : collapseMultiEpisodeItems(std::move(successors));
            const auto first = std::ranges::find_if_not(
                successors, [this](const MovieItem& item) { return item.played && m_newlyWatched.contains(item.id); });
            const bool ready = first != successors.end()
                && playList(
                    prepare(successors, int(first - successors.begin()), m_shuffled, false), false, false, true);
            emit successorLookupFinished(ready);
        },
        [this, generation](const std::exception_ptr& error) {
            if (generation != m_successorGeneration)
                return;
            m_successorItemId.clear();
            qWarning() << "play queue: episode successor lookup failed" << exceptionMessage(error);
            emit successorLookupFinished(false, error);
        });
}

void PlayQueueController::cancelEpisodeSuccessors()
{
    ++m_successorGeneration;
    m_successorItemId.clear();
}

bool PlayQueueController::isQueueable(const MovieItem& item)
{
    return !item.id.isEmpty() && isPlayableItem(item);
}

void PlayQueueController::rebuildNaturalOrder()
{
    m_order.resize(m_entries.size());
    std::iota(m_order.begin(), m_order.end(), 0);
}

void PlayQueueController::rebuildShuffledOrder(int currentNaturalIndex)
{
    // In a series only what follows by itself is shuffled: the viewer's picks
    // still come first, and those that have played do not come again.
    std::vector<int> played;
    std::vector<int> picks;
    const auto automatic
        = [this, currentNaturalIndex](int row) { return row != currentNaturalIndex && !isUserQueued(row); };
    if (followsSeries() && std::ranges::any_of(m_order, automatic)) {
        for (int position = 0; position < static_cast<int>(m_order.size()); ++position) {
            const int row = m_order[static_cast<size_t>(position)];
            if (isUserQueued(row) && position != m_orderIndex)
                (position < m_orderIndex ? played : picks).push_back(row);
        }
    }
    rebuildNaturalOrder();
    if (currentNaturalIndex < 0 || currentNaturalIndex >= rowCount()) {
        m_orderIndex = m_order.empty() ? -1 : 0;
        return;
    }

    std::vector<int> order = played;
    order.push_back(currentNaturalIndex);
    order.insert(order.end(), picks.begin(), picks.end());
    std::erase_if(m_order, [&order](int row) { return std::ranges::find(order, row) != order.end(); });
    std::shuffle(m_order.begin(), m_order.end(), *QRandomGenerator::global());
    m_order.insert(m_order.begin(), order.begin(), order.end());
    m_orderIndex = static_cast<int>(played.size());
}

void PlayQueueController::setCurrentOrderIndex(int orderIndex)
{
    if (orderIndex < 0 || orderIndex >= static_cast<int>(m_order.size()) || m_orderIndex == orderIndex) {
        return;
    }
    const int previousCurrent = currentIndex();
    m_orderIndex = orderIndex;
    emitQueueStateChanged(previousCurrent);
}

void PlayQueueController::emitQueueStateChanged(int previousCurrentIndex)
{
    // Editing other rows must not strand EOF's pending advance. A newly
    // queued item wins over automatic series expansion; ownership changes
    // cancel expansion, while harmless edits leave the lookup running.
    emit queueChanged();
    if (previousCurrentIndex != currentIndex())
        emit currentIndexChanged();
    if (!m_successorItemId.isEmpty()) {
        if (currentItem().id != m_successorItemId) {
            cancelEpisodeSuccessors();
            emit successorLookupFinished(false);
        } else if (nextIndex() >= 0) {
            cancelEpisodeSuccessors();
            const bool ready = next();
            emit successorLookupFinished(ready);
        }
    }
}

} // namespace Spool
