#pragma once

#include "../media/LiveTv.h"

#include <QAbstractListModel>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QTimer>

#include <list>
#include <vector>

namespace Spool {

class LiveTvSource;

// The programme guide: one row per channel of a lineup, each with the
// programmes overlapping the window the grid shows. Programmes arrive in
// blocks of 50 channels by 6 hours, the most a grid screen needs at once,
// kept for half an hour and at most 64 of them. Two blocks load at a time,
// only for the rows on screen; a block scrolled away is cancelled, and one
// that fails is asked for again after a growing pause.
class LiveTvGuideModel final : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(qint64 windowStartMs READ windowStartMs NOTIFY windowChanged)
    Q_PROPERTY(qint64 windowEndMs READ windowEndMs NOTIFY windowChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)

public:
    enum Roles {
        ChannelIdRole = Qt::UserRole + 1,
        ProgrammesRole,
        LoadedRole,
        FailedRole,
    };

    static constexpr int kBlockChannels = 50;
    static constexpr qint64 kBlockMs = 6 * 3600 * 1000LL;
    static constexpr int kMaximumBlocks = 64;
    static constexpr int kMaximumInFlight = 2;
    static constexpr qint64 kBlockLifetimeMs = 30 * 60 * 1000LL;
    static constexpr int kFirstRetryMs = 2000;
    static constexpr int kLastRetryMs = 60000;

    explicit LiveTvGuideModel(LiveTvSource *source, QObject *parent = nullptr);

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // One lineup at a time; a new one drops every block.
    void setChannels(QStringList channelIds);
    void appendChannels(QStringList channelIds);
    // One channel in or out. The other rows keep their programmes.
    void insertChannel(int row, const QString& channelId);
    void removeChannel(int row);
    QStringList channels() const
    {
        return m_channels;
    }
    // The rows and time span on screen. Only the blocks they need load.
    Q_INVOKABLE void show(int firstRow, int lastRow, qint64 startMs, qint64 endMs);
    // The same, from a list's scroll position: rows `rowHeight` tall with
    // `spacing` between them, `height` of them showing from `top`.
    Q_INVOKABLE void showViewport(
        qreal top, qreal height, qreal rowHeight, qreal spacing, qint64 startMs, qint64 endMs);
    // The programme on `row` at `timeMs`, or an empty map in a gap.
    Q_INVOKABLE QVariantMap programmeAt(int row, qint64 timeMs) const;
    // The programme after (`direction` 1) or before (-1) the one at `timeMs`.
    Q_INVOKABLE QVariantMap adjacentProgramme(int row, qint64 timeMs, int direction) const;
    Q_INVOKABLE void reload();

    qint64 windowStartMs() const
    {
        return m_windowStartMs;
    }
    qint64 windowEndMs() const
    {
        return m_windowEndMs;
    }
    bool loading() const
    {
        return m_inFlight > 0;
    }

signals:
    void windowChanged();
    void loadingChanged();
    void countChanged();

private:
    struct BlockKey {
        int block = 0;
        qint64 slot = 0;
        friend bool operator==(const BlockKey&, const BlockKey&) = default;
        friend size_t qHash(const BlockKey& key, size_t seed = 0)
        {
            return qHashMulti(seed, key.block, key.slot);
        }
    };
    struct Block {
        std::vector<LiveProgramme> programmes;
        QElapsedTimer age;
        // Since the last failure, and how long to wait after it.
        QElapsedTimer failedAt;
        int retryMs = 0;
        quint64 ticket = 0;
        bool loading = false;
        bool loaded = false;
    };

    std::vector<const LiveProgramme *> rowProgrammes(int row, qint64 startMs, qint64 endMs) const;
    void request();
    void readAgainFrom(int row);
    void fetch(BlockKey key);
    void cancel(const BlockKey& key);
    void touch(const BlockKey& key);
    void evict();
    void notifyBlock(const BlockKey& key);

    LiveTvSource *m_source;
    QStringList m_channels;
    QHash<BlockKey, Block> m_blocks;
    std::list<BlockKey> m_recent;
    // The blocks the rows on screen need, at most kMaximumBlocks; never
    // evicted, and the only ones fetched.
    QSet<BlockKey> m_visible;
    std::vector<BlockKey> m_wanted;
    QTimer m_retryTimer;
    int m_inFlight = 0;
    quint64 m_generation = 0;
    quint64 m_ticket = 0;
    int m_firstRow = 0;
    int m_lastRow = -1;
    qint64 m_windowStartMs = 0;
    qint64 m_windowEndMs = 0;
};

} // namespace Spool
