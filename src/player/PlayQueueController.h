#pragma once

#include "../media/MediaTypes.h"
#include "../provider/ItemStateLedger.h"
// Full definition, not a forward declaration: moc needs the pointed-to type
// of a Q_PROPERTY to be complete. The outline only forward-declares this
// controller in turn, so there is no cycle.
#include "PlayQueueOutlineModel.h"

#include <QAbstractListModel>
#include <QCoroTask>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>

#include <functional>
#include <optional>
#include <vector>

namespace Spool {
class PlaybackSource;
class DatabaseManager;

class PlayQueueController final : public QAbstractListModel, public ItemStateFollower {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY queueChanged)
    Q_PROPERTY(int currentIndex READ currentIndex NOTIFY currentIndexChanged)
    Q_PROPERTY(bool shuffled READ shuffled WRITE setShuffled NOTIFY queueChanged)
    // Repeat policy for this local queue: RepeatNone, RepeatAll or RepeatOne.
    // The queue owns one repeat state; a SyncPlay group takes it over.
    Q_PROPERTY(QString repeatMode READ repeatMode WRITE setRepeatMode NOTIFY queueChanged)
    // From the title last asked for, which may have yet to play.
    Q_PROPERTY(bool canGoNext READ canGoNext NOTIFY stepsChanged)
    Q_PROPERTY(bool canGoPrevious READ canGoPrevious NOTIFY stepsChanged)
    Q_PROPERTY(bool hasMultipleMusicTracks READ hasMultipleMusicTracks NOTIFY queueChanged)
    // What is playing, as the same snapshot get() hands out. A queue can be
    // replaced under an unchanged index -- one item swapped for another at the
    // same position, which is what starting a second thing in a row does -- so
    // a binding written as get(currentIndex) is not told anything happened and
    // goes on naming the item that was playing before. This is notified by
    // every queue mutation, index change or not.
    Q_PROPERTY(QVariantMap currentEntry READ currentEntry NOTIFY queueChanged)
    // Whether the queue is a playlist rather than a run of episodes, which is
    // what decides whether it can be stepped through. Asked of the model so it
    // is answered against the queue as it is now.
    Q_PROPERTY(bool hasPlaylistItems READ hasPlaylistItems NOTIFY queueChanged)
    // The same queue with its automatically filled runs folded up, which is
    // what the panel lists. Owned here so there is one outline per queue.
    Q_PROPERTY(Spool::PlayQueueOutlineModel *outline READ outline CONSTANT)

public:
    enum Roles {
        ItemIdRole = Qt::UserRole + 1,
        PlaylistItemIdRole,
        TitleRole,
        DisplayTitleRole,
        DisplaySubtitleRole,
        ItemTypeRole,
        SeriesIdRole,
        SeasonIdRole,
        SeriesNameRole,
        YearRole,
        SeasonNumberRole,
        EpisodeNumberRole,
        EpisodeNumberEndRole,
        EpisodeCodeRole,
        GenericEpisodeTitleRole,
        PlayableRole,
        // The whole MovieItem, as MovieGridModel already does. Art.url() takes
        // the gadget branch for this and reads every tag, where a QVariantMap
        // only carries the four keys ArtworkService bothers to unpack — so
        // episode thumbs and album covers resolve without new roles per tag.
        ItemRole,
        ProgressRole,
        // Whether this row is here because the user asked for it, rather than
        // because starting an episode filled the queue with its whole series.
        // The outline folds runs of the latter and never the former.
        UserQueuedRole,
    };

    explicit PlayQueueController(ItemStateLedger *ledger, PlaybackSource *api = nullptr, QObject *parent = nullptr);

    // Durable local state only. External queues may use the model, but never
    // replace the saved local queue, even after external control ends.
    void setPersistenceDatabase(DatabaseManager *database, std::function<bool(const QString&)> hidden = {});
    void setPersistenceEnabled(bool enabled);
    void flushPersistence();
    void discardPersistedQueue();
    // Removes the owned items from the queue and from what is saved of it.
    // Whether this queue, or what waits to join it, had any.
    bool forgetItems(const std::function<bool(const QString&)>& owned);
    struct ResolvedItems {
        std::vector<MovieItem> items;
        bool hadTransientFailures = false;
        QStringList deferredAccounts;
    };
    using ItemResolver = std::function<QCoro::Task<ResolvedItems>(QStringList)>;
    // Stop showing an identity that needs authorization again, without
    // treating the viewer's saved rows as deleted.
    void suspendItems(const std::function<bool(const QString&)>& owned, ItemResolver resolve);
    QCoro::Task<void> restorePersistedQueue(ItemResolver resolve);
    QCoro::Task<void> retryDeferredRestore(QString accountId = {});
    bool hasDeferredRestore() const
    {
        return m_deferredRestorePending;
    }

    PlayQueueOutlineModel *outline() const
    {
        return m_outline;
    }

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const
    {
        return rowCount();
    }
    // Replacing the list starts a new play, even when every row is the same.
    quint64 listId() const
    {
        return m_listId;
    }
    int currentIndex() const
    {
        return m_orderIndex < 0 || m_orderIndex >= static_cast<int>(m_order.size())
            ? -1
            : m_order[static_cast<size_t>(m_orderIndex)];
    }
    bool shuffled() const
    {
        return m_shuffled;
    }
    QString repeatMode() const
    {
        return m_repeatMode;
    }
    Q_INVOKABLE void setRepeatMode(const QString& mode);
    // RepeatOne replays the current row; otherwise traversal advances, and
    // RepeatAll wraps through the playback order at the end.
    bool advanceAfterCompletion();
    struct Steps {
        bool previous = false;
        bool next = false;
        bool operator==(const Steps&) const = default;
    };
    // Set while another title is asked for, or more of the list is on its way;
    // without it the row that plays decides.
    void setSteps(std::optional<Steps> steps);
    bool canGoNext() const
    {
        return m_steps ? m_steps->next : neighbour(currentIndex(), 1) >= 0;
    }
    int nextIndex() const;
    // Next by hand follows the queue exactly. Only an automatic series run
    // passes over episodes already watched.
    bool automaticEpisode(int index) const;
    bool newlyWatched(int index) const;
    int advanceIndex() const;
    bool canGoPrevious() const
    {
        return m_steps ? m_steps->previous : neighbour(currentIndex(), -1) >= 0;
    }
    MovieItem itemAt(int index) const
    {
        return index < 0 || index >= rowCount() ? MovieItem {} : m_entries[static_cast<size_t>(index)];
    }
    bool isUserQueued(int index) const
    {
        return index >= 0 && index < rowCount() && m_userQueued[static_cast<size_t>(index)];
    }
    QVariantMap currentEntry() const
    {
        return get(currentIndex());
    }
    bool hasMultipleMusicTracks() const;
    bool hasPlaylistItems() const;
    bool albumInOrder() const;
    MovieItem currentItem() const
    {
        const int index = currentIndex();
        return index < 0 || index >= rowCount() ? MovieItem {} : m_entries[static_cast<size_t>(index)];
    }
    std::vector<PlaybackQueueItem> nowPlayingQueue() const;
    // Reporting identity in playback order. Ordinary rows have no provider playlist ID.
    QString reportingEntryId(int orderIndex) const;
    // The same identity by row, and the row that has it now, if any.
    QString entryId(int row) const
    {
        return m_reportingIds.value(row);
    }
    int rowOf(const QString& entryId) const
    {
        return entryId.isEmpty() ? -1 : int(m_reportingIds.indexOf(entryId));
    }
    // What plays right before a row still to come, empty for any other.
    MovieItem itemBefore(int row) const;
    // The row one step on (1) or back (-1) from another in playback order, or -1.
    int neighbour(int row, int direction) const;
    // Index in nowPlayingQueue(), including when the same item occurs twice.
    int nowPlayingIndex() const
    {
        return m_orderIndex;
    }
    // Whether an incoming server queue is already what we hold. Rebuilding on a
    // broadcast that echoes our own edit would reset the model and tear down
    // every row the queue panel is showing.
    bool matchesQueue(const std::vector<MovieItem>& items, int currentIndex) const;

    Q_INVOKABLE QVariantMap get(int index) const;
    Q_INVOKABLE bool next();
    Q_INVOKABLE bool previous();
    Q_INVOKABLE bool playAt(int index);
    // Resolve both occurrences after any intervening queue edits.
    bool playEntry(const QString& entry, const QString& remove);
    Q_INVOKABLE void setShuffled(bool shuffled);
    Q_INVOKABLE bool moveItem(int from, int to);
    // Move a whole folded run in one gesture, so dragging a collapsed group
    // takes its hidden members with it.
    Q_INVOKABLE bool moveRange(int from, int count, int to);
    Q_INVOKABLE bool removeItem(int index);
    Q_INVOKABLE void clear();

    // Another row of the list that plays keeps its repeat mode and list ID.
    // `more`: only the list's first page is here yet.
    bool playNow(const std::vector<MovieItem>& items, int startIndex, bool userQueued = false, bool more = false);
    bool playNow(const MovieItem& item, bool userQueued = false);
    // A new list can be stepped through before it replaces the one that plays.
    struct List {
        std::vector<MovieItem> rows;
        std::vector<int> order;
        int at = -1;
        bool shuffled = false;
        bool wraps = false;
        int neighbour(int from, int direction) const; // its place in `order`, or -1
        int row() const
        {
            return at < 0 ? -1 : order[size_t(at)];
        }
        void prune(const std::function<bool(const QString&)>& owned);
    };
    List prepare(const std::vector<MovieItem>& items, int start, std::optional<bool> shuffled, bool more) const;
    bool playList(List list, bool more, bool userQueued = false, bool keepWaiting = false);
    // Queues what the viewer picked. The first row it became, the playing one
    // if that is it already, or -1 when nothing can be queued.
    int pick(const std::vector<MovieItem>& items, bool next);
    bool playNext(const MovieItem& item);
    bool addToQueue(const MovieItem& item);
    // Queue a whole season or series in one go, either next or at the end.
    bool addToQueue(const std::vector<MovieItem>& items, bool next);
    // More of the same list, including earlier songs found after an album starts.
    void extendList(const std::vector<MovieItem>& items, bool before = false);
    // `asking` is held for as long as the lookup is out.
    void enqueueEpisodeSuccessors(const MovieItem& episode, const std::shared_ptr<void>& asking = {});
    void cancelEpisodeSuccessors();
    MovieItem nextUnplayedEpisode(const MovieItem& episode) const;
    void applyUserState(const QString& itemId, const UserState& state) override;
    void visitItems(const ItemVisitor& visit) const override;
    bool updatePeople(const QString& itemId, const QList<PersonItem>& people);
    // Another copy of the playing title takes its place in the queue.
    bool replaceCurrent(const MovieItem& item);

signals:
    void queueChanged();
    // Follows every queueChanged() as well.
    void stepsChanged();
    void currentIndexChanged();

    // Nothing follows, or `error` says why nobody knows.
    void successorLookupFinished(bool ready, const std::exception_ptr& error = {});

private:
    static bool isQueueable(const MovieItem& item);
    // Behind what the viewer queued, before the rest of a series that only
    // follows by itself.
    bool followsSeries() const;
    int endOfPicks() const;
    void layOutPicks();
    void dropRepeats();
    int orderPosition(int row) const;
    void takeOut(int row);
    void insertRows(const std::vector<MovieItem>& items, int at, bool userQueued, const QStringList& reportingIds = {});
    // The row an incoming episode joins instead of adding one: a row for the
    // same file that is playing or still to play. Played history is left as
    // it was, so queueing that file again adds it again.
    // Two episodes of one file as the row that plays both.
    MovieItem joined(const MovieItem& left, const MovieItem& right) const;
    int mergeTargetRow(const MovieItem& item) const;
    void replaceEntry(int row, const MovieItem& item);
    // The rows these items become, and where `index` is among them, or -1.
    std::vector<MovieItem> rowsFor(const std::vector<MovieItem>& items, int& index) const;
    QCoro::Task<void> runRestore(ItemResolver resolve, bool isRetry);
    void armDeferredRestore(ItemResolver resolve, const QStringList& deferredAccounts);
    void clearDeferredRestore();
    bool matchesRestoredState(const std::vector<MovieItem>& entries, const std::vector<bool>& userQueued,
        const std::vector<int>& order, int orderIndex, bool shuffled, const QString& repeat) const;
    void rebuildNaturalOrder();
    void rebuildShuffledOrder(int currentNaturalIndex);
    void setCurrentOrderIndex(int orderIndex);
    void emitQueueStateChanged(int previousCurrentIndex);

    PlaybackSource *m_api = nullptr;
    PlayQueueOutlineModel *m_outline = nullptr;
    std::vector<MovieItem> m_entries;
    // Parallel to m_entries. Provenance belongs to this queue, not to the
    // item, so it does not go on the shared MovieItem gadget.
    std::vector<bool> m_userQueued;
    // A rewatch follows the original order. Only a change in this queue
    // can take a later episode out of automatic advancement.
    QSet<QString> m_newlyWatched;
    // Whoever picks an episode wants the ones after it again.
    void pickedByHand();
    bool goTo(int index);
    QSet<QString> m_leftByHand;
    QStringList m_reportingIds;
    void insertReportingIds(int first, int count, const QStringList& kept = {});
    std::vector<int> m_order;
    quint64 m_listId = 1;
    int m_orderIndex = -1;
    std::optional<Steps> m_steps;
    bool m_shuffled = false;
    bool m_orderedByHand = false;
    QString m_repeatMode = QStringLiteral("RepeatNone");
    quint64 m_successorGeneration = 0;
    QString m_successorItemId;
    QPointer<DatabaseManager> m_database;
    std::function<bool(const QString&)> m_hidden;
    void replaceVisibleRows();
    QTimer m_saveTimer;
    quint64 m_persistenceGeneration = 0;
    bool m_persistenceEnabled = true;
    bool m_localQueue = true;
    bool m_persistenceDirty = false;
    bool m_restoreInFlight = false;
    bool m_retryAfterRestore = false;
    bool m_suppressPersistenceSave = false;
    // The saved queue while some of its rows are unavailable: rows[i] is the
    // saved row shown as row i. It outlives the retries of this session and
    // follows edits and automatic successors. An explicit replacement ends the wait
    // for this viewer only. Other profiles keep their hidden rows.
    struct WaitingQueue {
        QJsonObject saved;
        std::vector<int> rows;
        int shownCurrent = -1;
    };
    void keepWaitingQueue(const QString& payload, const std::vector<int>& remap);
    bool showsWaitingQueue() const;
    void saveWaitingQueue();
    // Playing on into the next episodes keeps what waits; the viewer's own choice does not.
    bool holdsList(const std::vector<MovieItem>& items, bool more) const;
    bool rebuildWaitingQueue(const std::function<bool(const QString&)>& dropped = {});
    QJsonObject queueState() const;
    QJsonObject savedRow(size_t index) const;
    void writeState(const QJsonObject& state);
    std::optional<WaitingQueue> m_waiting;
    bool m_deferredRestorePending = false;
    quint64 m_deferredRestoreGeneration = 0;
    ItemResolver m_deferredResolver;
    QSet<QString> m_deferredAccounts;
};

} // namespace Spool
