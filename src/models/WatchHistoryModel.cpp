#include "WatchHistoryModel.h"

#include "../media/MediaTypes.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QTimeZone>

#include <algorithm>
#include <functional>
#include <utility>

namespace Spool {

namespace {
    constexpr int historyVersion = 1;
}

qint64 WatchHistoryModel::Entry::resumePosition() const
{
    return completed ? 0 : normalizedResumeTicks(positionTicks, durationTicks);
}

WatchHistoryModel::WatchHistoryModel(QString filePath, QObject *parent)
    : QAbstractListModel(parent)
    , m_filePath(std::move(filePath))
{
    const StateFile file = StateFile::open(m_filePath, historyVersion);
    m_entries = entriesOf(file.root);
    m_retry.setSingleShot(true);
    connect(&m_retry, &QTimer::timeout, this, [this] { saveEdits(); });
    if (file.status == StateFile::Status::Unavailable)
        m_retry.start(file.busy ? 200 : 30000);
}

WatchHistoryModel::~WatchHistoryModel()
{
    const QSignalBlocker blocker(this);
    if (!m_unsaved.empty() && !saveEdits(FileLock::Closing))
        qWarning("history: the last changes are lost");
}

int WatchHistoryModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QVariant WatchHistoryModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.parent().isValid() || index.column() != 0 || index.row() < 0
        || index.row() >= rowCount())
        return {};
    const auto& entry = m_entries[m_rows[index.row()]];
    switch (role) {
    case AccountIdRole:
        return entry.accountId;
    case ItemIdRole:
        return entry.itemId;
    case TitleRole:
        return entry.title;
    case SeriesRole:
        return entry.series;
    case EpisodeRole:
        return entry.episode;
    case ArtworkRole:
        return QVariantMap { { QStringLiteral("movieId"), entry.artworkId },
            { QStringLiteral("posterTag"), entry.artworkTag } };
    case PositionRole:
        return entry.positionTicks;
    case DurationRole:
        return entry.durationTicks;
    case CompletedRole:
        return entry.completed;
    case LastWatchedRole:
        return entry.watchedAt;
    case ResumeRole:
        return entry.resumePosition();
    default:
        return {};
    }
}

QHash<int, QByteArray> WatchHistoryModel::roleNames() const
{
    return { { AccountIdRole, "historyAccountId" }, { ItemIdRole, "historyItemId" }, { TitleRole, "historyTitle" },
        { SeriesRole, "historySeries" }, { EpisodeRole, "historyEpisode" }, { ArtworkRole, "historyArtwork" },
        { PositionRole, "historyPosition" }, { DurationRole, "historyDuration" }, { CompletedRole, "historyCompleted" },
        { LastWatchedRole, "historyLastWatched" }, { ResumeRole, "historyResume" } };
}

void WatchHistoryModel::setFilter(Filter filter)
{
    if (m_filter == filter || (filter != All && filter != InProgress && filter != Completed))
        return;
    beginResetModel();
    m_filter = filter;
    rebuildRows();
    endResetModel();
    emit filterChanged();
    emit countChanged();
}

bool WatchHistoryModel::accountVisible(const QString& account) const
{
    return m_visible.contains(account);
}

bool WatchHistoryModel::hasHistory() const
{
    return std::ranges::any_of(m_entries, [this](const Entry& entry) { return accountVisible(entry.accountId); });
}

void WatchHistoryModel::reload()
{
    if (m_entries.empty() && m_unsaved.empty() && !m_newer)
        saveEdits();
}

void WatchHistoryModel::setAccounts(const QSet<QString>& retained, const QSet<QString>& visible)
{
    m_retained = retained;
    const auto exposed = visible & retained;
    if (m_visible == exposed)
        return;
    beginResetModel();
    m_visible = exposed;
    rebuildRows();
    endResetModel();
    emit countChanged();
}

void WatchHistoryModel::record(const QString& accountId, const MovieItem& item, qint64 positionTicks,
    qint64 durationTicks, bool completed, const QDateTime& watchedAt)
{
    if (accountId.isEmpty() || item.id.isEmpty() || !watchedAt.isValid()
        || (m_retained && !m_retained->contains(accountId)) || (positionTicks <= 0 && !completed))
        return;
    Entry entry;
    entry.accountId = accountId;
    entry.itemId = item.id;
    entry.title = item.title;
    entry.series = item.seriesName;
    entry.episode = item.episodeLabel;
    if (entry.episode.isEmpty() && item.episodeNumber > 0) {
        if (isMultiEpisode(item)) {
            entry.episode = item.seasonNumber > 0
                ? tr("S%1 E%2\u2013E%3").arg(item.seasonNumber).arg(item.episodeNumber).arg(item.episodeNumberEnd)
                : tr("Episodes %1\u2013%2").arg(item.episodeNumber).arg(item.episodeNumberEnd);
        } else {
            entry.episode = item.seasonNumber > 0 ? tr("S%1 E%2").arg(item.seasonNumber).arg(item.episodeNumber)
                                                  : tr("Episode %1").arg(item.episodeNumber);
        }
    }
    entry.artworkId = item.id;
    entry.artworkTag = item.posterTag;
    if (entry.artworkTag.isEmpty()) {
        if (!item.seriesId.isEmpty() && !item.seriesPrimaryImageTag.isEmpty()) {
            entry.artworkId = item.seriesId;
            entry.artworkTag = item.seriesPrimaryImageTag;
        } else if (!item.albumId.isEmpty()) {
            entry.artworkId = item.albumId;
            entry.artworkTag = item.albumPrimaryImageTag;
        }
    }
    entry.durationTicks = std::max<qint64>(0, durationTicks);
    entry.positionTicks = entry.durationTicks > 0 ? std::clamp(positionTicks, qint64(0), entry.durationTicks)
                                                  : std::max<qint64>(0, positionTicks);
    entry.completed = completed;
    entry.watchedAt = watchedAt.toUTC();

    edit([entry](std::vector<Entry>& entries) {
        Entry added = entry;
        const auto previous = std::ranges::find_if(
            entries, [&](const Entry& old) { return old.matches(entry.accountId, entry.itemId); });
        if (previous != entries.end()) {
            if (previous->watchedAt > entry.watchedAt)
                return false;
            // A short replay does not revoke completion. That's an explicit edit.
            added.completed |= previous->completed;
            entries.erase(previous);
        }
        const auto insertion = std::ranges::lower_bound(entries, entry.watchedAt, std::greater {}, &Entry::watchedAt);
        entries.insert(insertion, std::move(added));
        if (entries.size() > MaxEntries)
            entries.resize(MaxEntries);
        return true;
    });
}

std::optional<qint64> WatchHistoryModel::resumePosition(const QString& accountId, const QString& itemId) const
{
    if (accountVisible(accountId)) {
        for (const Entry& entry : m_entries)
            if (entry.matches(accountId, itemId))
                return entry.resumePosition();
    }
    return {};
}

void WatchHistoryModel::remove(const QString& accountId, const QString& itemId)
{
    if (accountVisible(accountId))
        edit([=](std::vector<Entry>& entries) {
            return std::erase_if(entries, [&](const Entry& entry) { return entry.matches(accountId, itemId); }) > 0;
        });
}

bool WatchHistoryModel::clearAccount(const QString& accountId)
{
    return edit([=](std::vector<Entry>& entries) {
        return std::erase_if(entries, [&](const Entry& entry) { return entry.accountId == accountId; }) > 0;
    });
}

void WatchHistoryModel::clearAll()
{
    edit([](std::vector<Entry>& entries) { return !std::exchange(entries, {}).empty(); });
}

void WatchHistoryModel::setCompleted(const QString& accountId, const QString& itemId, bool completed)
{
    if (!accountVisible(accountId))
        return;
    edit([=](std::vector<Entry>& entries) {
        const auto entry
            = std::ranges::find_if(entries, [&](const Entry& held) { return held.matches(accountId, itemId); });
        if (entry == entries.end() || (entry->completed == completed && (completed || entry->positionTicks == 0)))
            return false;
        entry->completed = completed;
        if (!completed)
            entry->positionTicks = 0;
        return true;
    });
}

void WatchHistoryModel::rebuildRows()
{
    m_rows.clear();
    for (int i = 0; i < static_cast<int>(m_entries.size()); ++i) {
        const Entry& entry = m_entries[i];
        if (accountVisible(entry.accountId)
            && (m_filter == All || (m_filter == Completed && entry.completed)
                || (m_filter == InProgress && entry.resumePosition() > 0)))
            m_rows.push_back(i);
    }
}

bool WatchHistoryModel::edit(const Edit& change)
{
    m_unsaved.push_back(change);
    if (saveEdits())
        return true;
    if (auto entries = m_entries; change(entries))
        show(std::move(entries));
    return false;
}

bool WatchHistoryModel::saveEdits(int waitMs)
{
    using Status = StateFile::Status;
    const StateFile file = m_newer ? StateFile(Status::Newer) : StateFile::open(m_filePath, historyVersion, 0, waitMs);
    if (file.status == Status::Newer) {
        m_unsaved.clear();
        if (!std::exchange(m_newer, true))
            emit savedHistoryLocked(tr("Watch history is from a newer version of Spool. It was left unchanged: this "
                                       "version cannot add to it or clear it."));
        return false;
    }
    const bool readable = !file.busy && file.status != Status::Unavailable;
    auto entries = file.status == Status::Ready ? entriesOf(file.root) : m_entries;
    bool changed = false;
    for (const Edit& change : m_unsaved)
        changed |= readable && change(entries);
    if (readable && (!changed || file.save(documentOf(entries)))) {
        m_unsaved.clear();
        if (changed)
            emit saved();
        m_saveFailed = false;
        show(std::move(entries));
        return true;
    }
    m_retry.start(file.busy ? 200 : 30000);
    if (!file.busy && !m_unsaved.empty() && !std::exchange(m_saveFailed, true))
        emit saveFailed();
    return false;
}

void WatchHistoryModel::show(std::vector<Entry> entries)
{
    beginResetModel();
    m_entries = std::move(entries);
    rebuildRows();
    endResetModel();
    emit countChanged();
}

std::vector<WatchHistoryModel::Entry> WatchHistoryModel::entriesOf(const QJsonObject& root)
{
    std::vector<Entry> entries;
    for (const auto& value : root.value(QStringLiteral("entries")).toArray()) {
        const auto row = value.toObject();
        Entry entry;
        entry.accountId = row.value(QStringLiteral("accountId")).toString();
        entry.itemId = row.value(QStringLiteral("itemId")).toString();
        const auto watchedAt = row.value(QStringLiteral("watchedAt")).toInteger(-1);
        if (entry.accountId.isEmpty() || entry.itemId.isEmpty() || watchedAt < 0)
            continue;
        entry.watchedAt = QDateTime::fromMSecsSinceEpoch(watchedAt, QTimeZone::UTC);
        entry.title = row.value(QStringLiteral("title")).toString();
        entry.series = row.value(QStringLiteral("series")).toString();
        entry.episode = row.value(QStringLiteral("episode")).toString();
        entry.artworkId = row.value(QStringLiteral("artworkId")).toString();
        entry.artworkTag = row.value(QStringLiteral("artworkTag")).toString();
        entry.positionTicks = row.value(QStringLiteral("positionTicks")).toInteger(-1);
        entry.durationTicks = row.value(QStringLiteral("durationTicks")).toInteger(-1);
        const auto completed = row.value(QStringLiteral("completed"));
        if (entry.positionTicks < 0 || entry.durationTicks < 0 || !completed.isBool()
            || (entry.durationTicks > 0 && entry.positionTicks > entry.durationTicks))
            continue;
        entry.completed = completed.toBool();
        entries.push_back(std::move(entry));
    }
    std::ranges::stable_sort(entries, std::greater {}, &Entry::watchedAt);
    QSet<QPair<QString, QString>> seen;
    std::erase_if(entries, [&](const Entry& entry) {
        const auto key = qMakePair(entry.accountId, entry.itemId);
        if (seen.contains(key) || seen.size() >= MaxEntries)
            return true;
        seen.insert(key);
        return false;
    });
    return entries;
}

QJsonObject WatchHistoryModel::documentOf(const std::vector<Entry>& entries)
{
    QJsonArray rows;
    for (const Entry& entry : entries) {
        rows.append(QJsonObject { { QStringLiteral("accountId"), entry.accountId },
            { QStringLiteral("itemId"), entry.itemId }, { QStringLiteral("title"), entry.title },
            { QStringLiteral("series"), entry.series }, { QStringLiteral("episode"), entry.episode },
            { QStringLiteral("artworkId"), entry.artworkId }, { QStringLiteral("artworkTag"), entry.artworkTag },
            { QStringLiteral("positionTicks"), entry.positionTicks },
            { QStringLiteral("durationTicks"), entry.durationTicks }, { QStringLiteral("completed"), entry.completed },
            { QStringLiteral("watchedAt"), entry.watchedAt.toMSecsSinceEpoch() } });
    }
    return { { QStringLiteral("version"), historyVersion }, { QStringLiteral("entries"), rows } };
}

} // namespace Spool
