#pragma once

#include "../media/MediaTypes.h"
#include <QCoroTask>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QVariantList>
#include <functional>

namespace Spool {

class SourceHub;

// An editor holds a consecutive native-order prefix. Occurrences, never media
// IDs, identify selection and mutations; duplicate media remain distinct rows.
class CollectionEditingController final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString containerId READ containerId NOTIFY changed)
    Q_PROPERTY(QString title READ title NOTIFY changed)
    Q_PROPERTY(QVariantList entries READ entries NOTIFY changed)
    Q_PROPERTY(QString selectedEntryId READ selectedEntryId NOTIFY changed)
    Q_PROPERTY(int selectedIndex READ selectedIndex NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool hasMore READ hasMore NOTIFY changed)
    Q_PROPERTY(bool removable READ removable NOTIFY changed)
    Q_PROPERTY(bool movable READ movable NOTIFY changed)
    Q_PROPERTY(QString problem READ problem NOTIFY changed)
public:
    explicit CollectionEditingController(SourceHub *sources, QObject *parent = nullptr);
    ~CollectionEditingController() override;
    QString containerId() const
    {
        return m_containerId;
    }
    QString title() const
    {
        return m_title;
    }
    QVariantList entries() const
    {
        return m_rows;
    }
    QString selectedEntryId() const
    {
        return m_selected;
    }
    int selectedIndex() const;
    bool busy() const
    {
        return m_busy || m_edits.contains(m_containerId);
    }
    bool hasMore() const
    {
        return !m_reader.exhausted && !m_containerId.isEmpty();
    }
    bool removable() const
    {
        return m_removable;
    }
    bool movable() const
    {
        return m_movable;
    }
    QString problem() const
    {
        return m_problem;
    }
    Q_INVOKABLE void open(const QString& containerId, const QString& title);
    Q_INVOKABLE void close();
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void requestNextPage();
    Q_INVOKABLE void selectEntry(const QString& entryId);
    Q_INVOKABLE void removeEntry(const QString& entryId);
    Q_INVOKABLE void moveEntry(const QString& entryId, int offset);
    Q_INVOKABLE void moveToBottom(const QString& entryId);
    // Takes one item out of a list without opening the editor. `entryId` is
    // its occurrence, empty when the listing it was chosen from gave none.
    Q_INVOKABLE void removeItem(const QString& containerId, const QString& itemId, const QString& entryId);
signals:
    void toastRequested(const QString& message, bool isError);
    void entriesUpdated(bool reset);
    void changed();

private:
    // One read of a list, page by page. An occurrence ID is what an edit names,
    // so a page that lacks or repeats one is refused rather than edited.
    struct EntryReader {
        std::optional<QString> cursor;
        QSet<QString> cursors;
        QSet<QString> entryIds;
        int pages = 0;
        bool exhausted = false;
        void requireRoom() const;
        void accept(const PagedMovieItems& page);
    };
    int indexOf(const QString& entryId) const;
    void beginLoad(bool reset);
    void mutate(const QString& entryId, int direction);
    void queueEdit(const QString& containerId, std::function<void()> start);
    void finishEdit(const QString& containerId, bool reload);
    QCoro::Task<void> load(quint64 generation, bool reset, int desiredCount);
    QCoro::Task<void> removal(QString container, QString itemId, QString entryId);
    QCoro::Task<QString> findEntry(QString container, QString itemId);
    QCoro::Task<void> mutation(quint64 generation, QString entryId, int direction);
    void finish(quint64 generation);
    void fail(quint64 generation, bool mutation);
    void clearEntries();
    SourceHub *m_sources;
    QString m_containerId;
    QString m_accountId;
    QString m_title;
    QString m_selected;
    QString m_problem;
    std::vector<MovieItem> m_entries;
    QVariantList m_rows;
    EntryReader m_reader { .exhausted = true };
    quint64 m_generation = 0;
    bool m_busy = false;
    // Edits under way (the first) and waiting, by list. An edit names rows as
    // the one before it left them, so they go one at a time wherever they were
    // asked for, and closing the editor does not let the next one overtake.
    QHash<QString, QList<std::function<void()>>> m_edits;
    bool m_removable = false;
    bool m_movable = false;
};

} // namespace Spool
