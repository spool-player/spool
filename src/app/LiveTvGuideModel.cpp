#include "LiveTvGuideModel.h"

#include "../common/AsyncTask.h"
#include "../provider/LiveTvSource.h"

#include <QSet>

#include <algorithm>

namespace Spool {
namespace {

    constexpr auto kGuideScope = "live-tv-guide";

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
            { QStringLiteral("flags"), programme.flags } };
    }

} // namespace

LiveTvGuideModel::LiveTvGuideModel(LiveTvSource *source, QObject *parent)
    : QAbstractListModel(parent)
    , m_source(source)
{
}

int LiveTvGuideModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_channels.size());
}

QHash<int, QByteArray> LiveTvGuideModel::roleNames() const
{
    return { { ChannelIdRole, "channelId" }, { ProgrammesRole, "programmes" }, { LoadedRole, "loaded" } };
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
    case LoadedRole: {
        const int block = index.row() / kBlockChannels;
        for (qint64 slot = floorSlot(m_windowStartMs); slot * kBlockMs < m_windowEndMs; ++slot) {
            const auto found = m_blocks.constFind({ block, slot });
            if (found == m_blocks.cend() || !found->loaded)
                return false;
        }
        return m_windowEndMs > m_windowStartMs;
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
    if (m_inFlight > 0)
        m_source->cancelLiveTvRequests(QString::fromLatin1(kGuideScope));
    m_inFlight = 0;
    m_channels = std::move(channelIds);
    m_blocks.clear();
    m_recent.clear();
    m_wanted.clear();
    endResetModel();
    emit countChanged();
    emit loadingChanged();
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
            emit dataChanged(index(0), index(static_cast<int>(m_channels.size()) - 1), { ProgrammesRole, LoadedRole });
    }
    request();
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
    for (const LiveProgramme *programme : rowProgrammes(row, timeMs, timeMs + 1))
        return cell(*programme);
    return {};
}

QVariantMap LiveTvGuideModel::adjacentProgramme(int row, qint64 timeMs, int direction) const
{
    // Look one block either way: the grid steps a programme at a time.
    const auto programmes = rowProgrammes(row, timeMs - kBlockMs, timeMs + kBlockMs);
    const LiveProgramme *best = nullptr;
    for (const LiveProgramme *programme : programmes) {
        if (direction > 0 && programme->startMs > timeMs) {
            best = programme;
            break;
        }
        if (direction < 0 && programme->endMs <= timeMs)
            best = programme;
    }
    return best ? cell(*best) : QVariantMap {};
}

void LiveTvGuideModel::request()
{
    m_wanted.clear();
    if (m_channels.isEmpty() || m_lastRow < m_firstRow || m_windowEndMs <= m_windowStartMs)
        return;
    const int firstBlock = m_firstRow / kBlockChannels;
    const int lastBlock = m_lastRow / kBlockChannels;
    for (int block = firstBlock; block <= lastBlock; ++block) {
        for (qint64 slot = floorSlot(m_windowStartMs); slot * kBlockMs < m_windowEndMs; ++slot) {
            const BlockKey key { block, slot };
            const auto found = m_blocks.constFind(key);
            if (found != m_blocks.cend()) {
                touch(key);
                if (found->loading || found->age.elapsed() < kBlockLifetimeMs)
                    continue;
            }
            m_wanted.push_back(key);
        }
    }
    while (m_inFlight < kMaximumInFlight && !m_wanted.empty()) {
        const BlockKey key = m_wanted.front();
        m_wanted.erase(m_wanted.begin());
        fetch(key);
    }
}

void LiveTvGuideModel::fetch(BlockKey key)
{
    const int first = key.block * kBlockChannels;
    const int last = std::min(first + kBlockChannels, static_cast<int>(m_channels.size()));
    if (first >= last)
        return;
    Block& block = m_blocks[key];
    block.loading = true;
    touch(key);
    evict();
    ++m_inFlight;
    if (m_inFlight == 1)
        emit loadingChanged();
    const quint64 generation = m_generation;
    auto finished = [this, key, generation](std::vector<LiveProgramme> programmes, bool ok) {
        if (generation != m_generation)
            return;
        --m_inFlight;
        auto found = m_blocks.find(key);
        if (found != m_blocks.end()) {
            found->loading = false;
            if (ok) {
                found->programmes = std::move(programmes);
                found->loaded = true;
                found->age.start();
            } else if (!found->loaded) {
                m_recent.remove(key);
                m_blocks.erase(found);
            }
        }
        notifyBlock(key);
        if (m_inFlight == 0)
            emit loadingChanged();
        if (ok)
            request();
    };
    Async::runScoped(
        this,
        m_source->fetchGuide(m_channels.mid(first, last - first), key.slot * kBlockMs, (key.slot + 1) * kBlockMs,
            QString::fromLatin1(kGuideScope)),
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
    // Drop the least recently shown blocks, never one still loading.
    for (auto it = m_recent.end(); m_blocks.size() > kMaximumBlocks && it != m_recent.begin();) {
        --it;
        const auto found = m_blocks.find(*it);
        if (found != m_blocks.end() && found->loading)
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
        emit dataChanged(index(first), index(last), { ProgrammesRole, LoadedRole });
}

} // namespace Spool
