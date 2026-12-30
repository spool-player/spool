#include "LiveTvGuideModel.h"

#include "../common/AsyncTask.h"
#include "../provider/LiveTvSource.h"

#include <QSet>

#include <algorithm>
#include <cmath>

namespace Spool {
namespace {

    // Each block loads in a scope of its own, so one can be cancelled.
    QString blockScope(int block, qint64 slot)
    {
        return QStringLiteral("live-tv-guide:%1:%2").arg(block).arg(slot);
    }

    qint64 floorSlot(qint64 timeMs)
    {
        const qint64 slot = timeMs / LiveTvGuideModel::kBlockMs;
        return (timeMs < 0 && timeMs % LiveTvGuideModel::kBlockMs != 0) ? slot - 1 : slot;
    }

    QVariantMap cell(const LiveProgramme& programme)
    {
        return { { QStringLiteral("id"), programme.id }, { QStringLiteral("channelId"), programme.channelId },
            { QStringLiteral("title"), programme.title }, { QStringLiteral("episodeTitle"), programme.episodeTitle },
            { QStringLiteral("season"), programme.season }, { QStringLiteral("episode"), programme.episode },
            { QStringLiteral("startMs"), programme.startMs }, { QStringLiteral("endMs"), programme.endMs },
            { QStringLiteral("thumbTag"), programme.thumbTag }, { QStringLiteral("flags"), programme.flags } };
    }

} // namespace

LiveTvGuideModel::LiveTvGuideModel(LiveTvSource *source, QObject *parent)
    : QAbstractListModel(parent)
    , m_source(source)
{
    m_retryTimer.setSingleShot(true);
    connect(&m_retryTimer, &QTimer::timeout, this, [this] { request(); });
}

int LiveTvGuideModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_channels.size());
}

QHash<int, QByteArray> LiveTvGuideModel::roleNames() const
{
    return { { ChannelIdRole, "channelId" }, { ProgrammesRole, "programmes" }, { LoadedRole, "loaded" },
        { FailedRole, "failed" } };
}

QVariant LiveTvGuideModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() >= m_channels.size())
        return {};
    switch (role) {
    case ChannelIdRole:
        return m_channels.at(index.row());
    case ProgrammesRole: {
        QVariantList cells;
        for (const LiveProgramme *programme : rowProgrammes(index.row(), m_windowStartMs, m_windowEndMs))
            cells.append(cell(*programme));
        return cells;
    }
    case FailedRole:
    case LoadedRole: {
        const int block = index.row() / kBlockChannels;
        for (qint64 slot = floorSlot(m_windowStartMs); slot * kBlockMs < m_windowEndMs; ++slot) {
            const auto found = m_blocks.constFind({ block, slot });
            if (role == FailedRole) {
                if (found != m_blocks.cend() && !found->loaded && found->retryMs > 0)
                    return true;
            } else if (found == m_blocks.cend() || !found->loaded)
                return false;
        }
        return role == LoadedRole && m_windowEndMs > m_windowStartMs;
    }
    default:
        return {};
    }
}

void LiveTvGuideModel::setChannels(QStringList channelIds)
{
    if (channelIds == m_channels)
        return;
    beginResetModel();
    ++m_generation;
    for (auto it = m_blocks.cbegin(); it != m_blocks.cend(); ++it) {
        if (it->loading)
            m_source->cancelLiveTvRequests(blockScope(it.key().block, it.key().slot));
    }
    m_inFlight = 0;
    m_channels = std::move(channelIds);
    m_blocks.clear();
    m_recent.clear();
    m_visible.clear();
    m_wanted.clear();
    m_retryTimer.stop();
    endResetModel();
    emit countChanged();
    emit loadingChanged();
    request();
}

void LiveTvGuideModel::appendChannels(QStringList channelIds)
{
    if (channelIds.isEmpty())
        return;
    const int first = rowCount();
    beginInsertRows({}, first, first + static_cast<int>(channelIds.size()) - 1);
    m_channels.append(std::move(channelIds));
    endInsertRows();
    emit countChanged();
    // Only the old last block can now cover different channels.
    if (first % kBlockChannels) {
        for (const auto& key : m_blocks.keys()) {
            if (key.block == first / kBlockChannels) {
                cancel(key);
                m_blocks.remove(key);
                m_recent.remove(key);
            }
        }
        request();
    }
}

void LiveTvGuideModel::insertChannel(int row, const QString& channelId)
{
    if (row < 0 || row > rowCount())
        return;
    beginInsertRows({}, row, row);
    m_channels.insert(row, channelId);
    endInsertRows();
    emit countChanged();
    readAgainFrom(row);
}

void LiveTvGuideModel::removeChannel(int row)
{
    const int count = rowCount();
    if (row < 0 || row >= count)
        return;
    beginRemoveRows({}, row, row);
    m_channels.removeAt(row);
    endRemoveRows();
    emit countChanged();
    m_lastRow = std::min(m_lastRow, count - 2);
    // Within the last block no channel moves to another.
    if (row / kBlockChannels < (count - 1) / kBlockChannels)
        readAgainFrom(row);
}

// From this row on, a block may be asked about other channels than before.
// What it has stays on screen until the new answer is there.
void LiveTvGuideModel::readAgainFrom(int row)
{
    for (const auto& key : m_blocks.keys()) {
        if (key.block < row / kBlockChannels)
            continue;
        cancel(key);
        if (const auto kept = m_blocks.find(key); kept != m_blocks.end())
            kept->age.invalidate();
    }
    request();
}

void LiveTvGuideModel::show(int firstRow, int lastRow, qint64 startMs, qint64 endMs)
{
    firstRow = std::max(0, firstRow);
    lastRow = std::min(lastRow, static_cast<int>(m_channels.size()) - 1);
    const bool windowMoved = startMs != m_windowStartMs || endMs != m_windowEndMs;
    m_firstRow = firstRow;
    m_lastRow = lastRow;
    if (windowMoved) {
        m_windowStartMs = startMs;
        m_windowEndMs = std::max(startMs, endMs);
        emit windowChanged();
        if (!m_channels.isEmpty())
            emit dataChanged(
                index(0), index(static_cast<int>(m_channels.size()) - 1), { ProgrammesRole, LoadedRole, FailedRole });
    }
    request();
}

void LiveTvGuideModel::showViewport(
    qreal top, qreal height, qreal rowHeight, qreal spacing, qint64 startMs, qint64 endMs)
{
    // By arithmetic rather than by asking the list which row is at a point:
    // that answers nothing on the spacing between rows or before delegates
    // exist, and "nothing" used to read as "every row".
    const qreal pitch = rowHeight + std::max<qreal>(0, spacing);
    const int count = static_cast<int>(m_channels.size());
    if (pitch <= 0 || height <= 0 || count == 0) {
        show(0, -1, startMs, endMs);
        return;
    }
    const qreal from = std::max<qreal>(0, top);
    const int first = std::clamp(static_cast<int>(std::floor(from / pitch)), 0, count - 1);
    const int last = std::clamp(static_cast<int>(std::floor((from + height - 1) / pitch)), first, count - 1);
    show(first, last, startMs, endMs);
}

void LiveTvGuideModel::reload()
{
    for (auto it = m_blocks.begin(); it != m_blocks.end();) {
        if (it->loading) {
            ++it;
            continue;
        }
        m_recent.remove(it.key());
        it = m_blocks.erase(it);
    }
    m_retryTimer.stop();
    request();
}

std::vector<const LiveProgramme *> LiveTvGuideModel::rowProgrammes(int row, qint64 startMs, qint64 endMs) const
{
    std::vector<const LiveProgramme *> result;
    if (row < 0 || row >= m_channels.size() || endMs <= startMs)
        return result;
    const QString& channelId = m_channels.at(row);
    const int block = row / kBlockChannels;
    QSet<QString> seen;
    for (qint64 slot = floorSlot(startMs); slot * kBlockMs < endMs; ++slot) {
        const auto found = m_blocks.constFind({ block, slot });
        if (found == m_blocks.cend())
            continue;
        for (const LiveProgramme& programme : found->programmes) {
            // A programme across a block edge is in both blocks.
            if (programme.channelId != channelId || programme.endMs <= startMs || programme.startMs >= endMs
                || seen.contains(programme.id))
                continue;
            seen.insert(programme.id);
            result.push_back(&programme);
        }
    }
    std::sort(result.begin(), result.end(),
        [](const LiveProgramme *left, const LiveProgramme *right) { return left->startMs < right->startMs; });
    return result;
}

QVariantMap LiveTvGuideModel::programmeAt(int row, qint64 timeMs) const
{
    // Later listings are drawn over earlier ones when their times overlap.
    const auto matches = rowProgrammes(row, timeMs, timeMs + 1);
    return matches.empty() ? QVariantMap {} : cell(*matches.back());
}

QVariantMap LiveTvGuideModel::adjacentProgramme(int row, qint64 timeMs, int direction) const
{
    // Look one block either way: the grid steps a programme at a time.
    const auto programmes = rowProgrammes(row, timeMs - kBlockMs, timeMs + kBlockMs);
    qint64 start = timeMs;
    if (direction < 0) {
        for (const auto *programme : programmes) {
            if (programme->startMs <= timeMs && timeMs < programme->endMs)
                start = programme->startMs;
        }
    }
    const LiveProgramme *previous = nullptr;
    for (const auto *programme : programmes) {
        if (direction > 0 && programme->startMs > timeMs)
            return cell(*programme);
        if (direction < 0 && programme->startMs < start)
            previous = programme;
    }
    return previous ? cell(*previous) : QVariantMap {};
}

void LiveTvGuideModel::request()
{
    m_visible.clear();
    m_wanted.clear();
    qint64 nextRetryMs = -1;
    if (!m_channels.isEmpty() && m_lastRow >= m_firstRow && m_windowEndMs > m_windowStartMs) {
        const int firstBlock = m_firstRow / kBlockChannels;
        const int lastBlock = m_lastRow / kBlockChannels;
        for (int block = firstBlock; block <= lastBlock && m_visible.size() < kMaximumBlocks; ++block) {
            for (qint64 slot = floorSlot(m_windowStartMs);
                slot * kBlockMs < m_windowEndMs && m_visible.size() < kMaximumBlocks; ++slot) {
                const BlockKey key { block, slot };
                m_visible.insert(key);
                const auto found = m_blocks.constFind(key);
                if (found != m_blocks.cend()) {
                    touch(key);
                    if (found->loading
                        || (found->loaded && found->age.isValid() && found->age.elapsed() < kBlockLifetimeMs))
                        continue;
                    if (found->retryMs > 0 && found->failedAt.elapsed() < found->retryMs) {
                        const qint64 wait = found->retryMs - found->failedAt.elapsed();
                        nextRetryMs = nextRetryMs < 0 ? wait : std::min(nextRetryMs, wait);
                        continue;
                    }
                }
                m_wanted.push_back(key);
            }
        }
    }
    // Blocks scrolled away give their place to the ones on screen.
    QList<BlockKey> away;
    for (auto it = m_blocks.cbegin(); it != m_blocks.cend(); ++it) {
        if (it->loading && !m_visible.contains(it.key()))
            away.append(it.key());
    }
    for (const BlockKey& key : std::as_const(away))
        cancel(key);
    while (m_inFlight < kMaximumInFlight && !m_wanted.empty()) {
        const BlockKey key = m_wanted.front();
        m_wanted.erase(m_wanted.begin());
        fetch(key);
    }
    if (nextRetryMs >= 0)
        m_retryTimer.start(static_cast<int>(std::max<qint64>(1, nextRetryMs)));
    else
        m_retryTimer.stop();
}

void LiveTvGuideModel::cancel(const BlockKey& key)
{
    const auto found = m_blocks.find(key);
    if (found == m_blocks.end() || !found->loading)
        return;
    m_source->cancelLiveTvRequests(blockScope(key.block, key.slot));
    --m_inFlight;
    if (found->loaded) {
        found->loading = false;
        found->ticket = 0;
    } else {
        m_recent.remove(key);
        m_blocks.erase(found);
    }
    if (m_inFlight == 0)
        emit loadingChanged();
}

void LiveTvGuideModel::fetch(BlockKey key)
{
    const int first = key.block * kBlockChannels;
    const int last = std::min(first + kBlockChannels, static_cast<int>(m_channels.size()));
    if (first >= last)
        return;
    Block& block = m_blocks[key];
    block.loading = true;
    block.ticket = ++m_ticket;
    touch(key);
    evict();
    ++m_inFlight;
    if (m_inFlight == 1)
        emit loadingChanged();
    const quint64 generation = m_generation;
    const quint64 ticket = block.ticket;
    auto finished = [this, key, generation, ticket](std::vector<LiveProgramme> programmes, bool ok) {
        // A new lineup, or the block being cancelled, retired this answer.
        auto found = m_blocks.find(key);
        if (generation != m_generation || found == m_blocks.end() || found->ticket != ticket)
            return;
        --m_inFlight;
        found->loading = false;
        found->ticket = 0;
        if (ok) {
            found->programmes = std::move(programmes);
            found->loaded = true;
            found->age.start();
            found->retryMs = 0;
        } else {
            // Kept, empty or stale, so the pause before asking again holds.
            found->retryMs = found->retryMs == 0 ? kFirstRetryMs : std::min(found->retryMs * 2, kLastRetryMs);
            found->failedAt.start();
        }
        notifyBlock(key);
        if (m_inFlight == 0)
            emit loadingChanged();
        request();
    };
    Async::runScoped(
        this,
        m_source->fetchGuide(m_channels.mid(first, last - first), key.slot * kBlockMs, (key.slot + 1) * kBlockMs,
            blockScope(key.block, key.slot)),
        [finished](std::vector<LiveProgramme> programmes) mutable { finished(std::move(programmes), true); },
        [finished](const std::exception_ptr&) mutable { finished({}, false); }, "live tv guide block");
}

void LiveTvGuideModel::touch(const BlockKey& key)
{
    m_recent.remove(key);
    m_recent.push_front(key);
}

void LiveTvGuideModel::evict()
{
    // Drop the least recently shown blocks, never one still loading or one
    // the rows on screen need.
    for (auto it = m_recent.end(); m_blocks.size() > kMaximumBlocks && it != m_recent.begin();) {
        --it;
        const auto found = m_blocks.find(*it);
        if ((found != m_blocks.end() && found->loading) || m_visible.contains(*it))
            continue;
        if (found != m_blocks.end())
            m_blocks.erase(found);
        it = m_recent.erase(it);
    }
}

void LiveTvGuideModel::notifyBlock(const BlockKey& key)
{
    const int first = key.block * kBlockChannels;
    const int last = std::min(first + kBlockChannels, static_cast<int>(m_channels.size())) - 1;
    if (first <= last)
        emit dataChanged(index(first), index(last), { ProgrammesRole, LoadedRole, FailedRole });
}

} // namespace Spool
