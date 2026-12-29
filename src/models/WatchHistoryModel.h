#pragma once

#include "../common/StateFile.h"

#include <QAbstractListModel>
#include <QDateTime>
#include <QSet>
#include <QTimer>

#include <functional>
#include <optional>
#include <vector>

namespace Spool {

struct MovieItem;

// On-device viewing history. Provider progress is reported separately and is
// not changed by editing this list. Both IDs are opaque, independent keys.
class WatchHistoryModel final : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(Filter filter READ filter WRITE setFilter NOTIFY filterChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(bool hasHistory READ hasHistory NOTIFY countChanged)

public:
    enum Filter { All, InProgress, Completed };
    Q_ENUM(Filter)

    enum Role {
        AccountIdRole = Qt::UserRole + 1,
        ItemIdRole,
        TitleRole,
        SeriesRole,
        EpisodeRole,
        ArtworkRole,
        PositionRole,
        DurationRole,
        CompletedRole,
        LastWatchedRole,
        ResumeRole,
    };

    static constexpr int MaxEntries = 300;

    explicit WatchHistoryModel(QString filePath, QObject *parent = nullptr);
    ~WatchHistoryModel() override;
    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    Filter filter() const
    {
        return m_filter;
    }
    void setFilter(Filter filter);
    bool hasHistory() const;
    void reload();

    // Only `retained` accounts add entries. Everyone's stay on disk until
    // clearAccount(): an account unknown here can be another window's.
    void setAccounts(const QSet<QString>& retained, const QSet<QString>& visible);
    void record(const QString& accountId, const MovieItem& item, qint64 positionTicks, qint64 durationTicks,
        bool completed, const QDateTime& watchedAt = QDateTime::currentDateTimeUtc());
    // Missing/hidden entries return nullopt; zero means play from the start.
    std::optional<qint64> resumePosition(const QString& accountId, const QString& itemId) const;
    Q_INVOKABLE void remove(const QString& accountId, const QString& itemId);
    // False when the saved history could not be changed yet.
    Q_INVOKABLE bool clearAccount(const QString& accountId);
    Q_INVOKABLE void clearAll();
    Q_INVOKABLE void setCompleted(const QString& accountId, const QString& itemId, bool completed);

signals:
    void saved();
    void filterChanged();
    void countChanged();
    // Once, until a save works again: the changes wait for it.
    void saveFailed();
    // Once a session: the saved history must be left as it is, so what is
    // watched now is only remembered until Spool closes.
    void savedHistoryLocked(const QString& notice);

private:
    struct Entry {
        QString accountId;
        QString itemId;
        QString title;
        QString series;
        QString episode;
        QString artworkId;
        QString artworkTag;
        qint64 positionTicks = 0;
        qint64 durationTicks = 0;
        bool completed = false;
        QDateTime watchedAt;

        bool matches(const QString& account, const QString& item) const
        {
            return accountId == account && itemId == item;
        }
        qint64 resumePosition() const;
    };

    static std::vector<Entry> entriesOf(const QJsonObject& root);
    static QJsonObject documentOf(const std::vector<Entry>& entries);
    // Says whether it changed anything. It runs again when a save has to wait.
    using Edit = std::function<bool(std::vector<Entry>&)>;
    // False when it is not saved yet.
    bool edit(const Edit& change);
    // Makes the waiting edits, in order, in what is saved now: another window
    // may have saved since this one.
    bool saveEdits(int waitMs = 0);
    void show(std::vector<Entry> entries);
    void rebuildRows();
    bool accountVisible(const QString& account) const;

    const QString m_filePath;
    std::vector<Edit> m_unsaved;
    QTimer m_retry;
    bool m_saveFailed = false;
    // The file is from a later Spool, and left alone for the session.
    bool m_newer = false;
    std::vector<Entry> m_entries;
    std::vector<int> m_rows;
    std::optional<QSet<QString>> m_retained;
    QSet<QString> m_visible;
    Filter m_filter = All;
};

} // namespace Spool
