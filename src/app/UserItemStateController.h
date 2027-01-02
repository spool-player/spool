#pragma once

#include "../common/RequestGeneration.h"
#include "../models/MovieGridModel.h"
#include "../provider/ItemStateLedger.h"
#include "../provider/UserItemStateSink.h"

#include <QFuture>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QPromise>
#include <QQueue>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariant>

#include <exception>
#include <functional>
#include <memory>
#include <optional>

namespace Spool {

class Catalog;
class DownloadManager;
class FileLock;
class PlaybackReporter;
class PlayOutbox;

// Decides whether the viewer's word or the source's counts for an item, and
// publishes it to the ledger.
class UserItemStateController final : public QObject {
    Q_OBJECT
    // The item an open menu acts on, kept current like every other copy. Its
    // row can leave its list meanwhile. Empty once its account is put away.
    Q_PROPERTY(Spool::MovieItem menuItem READ menuItem NOTIFY menuItemChanged)

public:
    // `catalog` is asked for items their source reports a change to, and for the
    // other items of a played file that arrived alone.
    UserItemStateController(UserItemStateSink *sink, ItemStateLedger *ledger, Catalog *catalog = nullptr,
        QObject *parent = nullptr, PlaybackReporter *reporter = nullptr);

    // It happened here, which outranks an answer asked for before it.
    void keep(const QString& itemId, const UserState& state);
    void setOutbox(PlayOutbox *outbox);
    void attachDownloads(DownloadManager *downloads);
    void recordPlaybackStopped(const MovieItem& item, const QString& itemId, qint64 positionTicks, bool watched,
        const MovieItem& successor, quint64 reportId);
    // The reporter invokes this after draining the ending session's reports.
    void persistPlaybackWatched(
        const QString& itemId, quint64 reportId, qint64 deviceAtMs = 0, bool startReported = false);

    // What becomes of an account's writes and of what is kept for its items.
    //
    // Its source is here, for this viewer: what waited is sent, and the source
    // is asked for everything kept, which it may have missed.
    void keepAccount(const QString& accountId);
    // Its source is away for a moment. Everything stays on show.
    void holdAccount(const QString& accountId);
    // Someone else may be watching, or its removal is being saved. A menu open
    // on one of its items closes too.
    void hideAccount(const QString& accountId);
    // It is gone for good.
    void forgetAccount(const QString& accountId);

    // The source changed this item, from here or from another device. What
    // this session recorded for it gives way once our own writes have landed.
    void noteSourceChange(const QString& itemId);
    void noteSourceChanges(const QStringList& itemIds);
    // The app was away for a while, so any item may have changed.
    void refreshFromSource();
    // This account's changes may have gone unannounced. A source that says so
    // in a row is asked once per few seconds.
    void refreshAccount(const QString& accountId);
    // Continue Watching or Next Up may gain or lose an item that is shown as
    // its source has it already.
    void notePlaybackRowsChanged();
    // Whether the source has changed this item, or may have, and has yet to say
    // what it holds. False while a change of the viewer's own is on its way.
    bool awaitsSource(const MovieItem& item) const;
    // The source says what it holds for this item now. False when a change of
    // the viewer's own is still on its way there. `acceptedStop`: a stop
    // report the source has answered.
    bool applySourceState(const QString& itemId, const UserState& state, quint64 acceptedStop = 0);
    // Asks its source for these items at once. Throws when it has none of them.
    QCoro::Task<void> readNow(QStringList itemIds);
    // The player covers the pages: fetch what changed when it is gone.
    void setRefreshHeld(bool held);
    void playbackStopAccepted(quint64 reportId);
    // The source this stop was for is gone. How playback `ended` is then the
    // weakest thing known of the item: any newer word drops it, and the next
    // source is told only if it still holds what was `known`.
    void playbackStopLost(
        const QString& itemId, quint64 reportId, const UserState& known, const UserState& ended, qint64 deviceAtMs);
    // The source now has a play it missed.
    void playDelivered(const QString& itemId, quint64 reportId);
    // No play or edit of this item is still on its way from here.
    bool mayWritePlay(const QString& itemId) const;
    // Manual edits must follow an in-flight batch of dated plays.
    void holdPlayWrite(const QString& itemId, bool hold);
    // Sends a play its source missed. Edits made meanwhile follow it. Canceled
    // when the write is dropped.
    QFuture<void> writePlay(const PastPlay& play);
    bool writesPending() const;
    MovieItem menuItem() const
    {
        return m_menuItem.movieAt(0);
    }
    // Anything but an item clears it: a page still loading has no more than a
    // name to offer.
    Q_INVOKABLE void setMenuItem(const QVariant& item);
    Q_INVOKABLE void setFavorite(const QString& itemId, bool favorite);
    Q_INVOKABLE void setPlayed(const QString& itemId, bool played, const QStringList& coveredItemIds = {});
    Q_INVOKABLE void clearProgress(const QString& itemId, const QStringList& coveredItemIds = {});

signals:
    void menuItemChanged();
    // The item on screen ended here. What is published for it follows.
    void playbackStopped(
        const Spool::MovieItem& item, qint64 positionTicks, bool watched, const Spool::MovieItem& successor);
    // Continue Watching and Next Up have to be fetched again.
    void playbackRowsStale();
    // Sources changed something, and have answered for the items of it that
    // anything here holds.
    void itemsRead(const QStringList& itemIds);
    void errorOccurred(const QString& message);
    // Watched to the end here, which its source has yet to take.
    void playUnsent(const Spool::PastPlay& play, quint64 reportId);
    // A stop or write has had its answer, or is given up.
    void writesSettled();
    // The source has a later word from here on this item.
    void playSuperseded(const QString& itemId);

private:
    enum class WriteKind { Favorite, Played, Position };
    struct PendingWrite {
        WriteKind kind;
        qint64 value;
        bool publish;
        // Left by a lost stop.
        bool rescued;
        RequestGeneration::Token playbackRevision;
        // The stop of the play this mark comes from.
        quint64 reportId = 0;
        qint64 deviceAtMs = 0;
        // For a play its source missed.
        std::shared_ptr<QPromise<void>> told {};
        std::shared_ptr<FileLock> markLock {};
    };
    struct ItemWrites {
        QString account;
        QQueue<PendingWrite> requests;
        std::optional<bool> confirmedChannelFavorite;
        RequestGeneration playbackRevision;
        quint64 attempt = 0;
    };

    void askAgain(const QString& itemId);
    // False when the source has none of them.
    QCoro::Task<bool> readItems(QStringList itemIds);
    void rescueStop(const QString& itemId);
    void enqueueWrite(const QString& itemId, WriteKind kind, qint64 value, bool publish = true, bool rescued = false,
        quint64 reportId = 0, qint64 deviceAtMs = 0, std::shared_ptr<QPromise<void>> told = {});
    void startNextWrite(const QString& itemId);
    void finishWrite(const QString& itemId, const PendingWrite& write, RequestGeneration::Token generation,
        const std::exception_ptr& error = {});
    void resolveCoveredIds(const MovieItem& item, quint64 reportId);
    void releaseStop(quint64 reportId);
    bool writing(const QString& itemId) const;
    QStringList markTargets(const QString& itemId, const QStringList& coveredItemIds = {}) const;
    void cancelPlaybackWatched(const QString& itemId);
    bool unsaved(const QString& itemId, quint64 acceptedStop = 0) const;
    void startAccountRefresh();
    void scheduleRefresh();
    void settle(const QStringList& ids);
    void refreshChanged();

    QPointer<PlayOutbox> m_outbox;
    QPointer<DownloadManager> m_downloads;
    PlaybackReporter *m_reporter = nullptr;
    UserItemStateSink *m_api = nullptr;
    ItemStateLedger *m_ledger = nullptr;
    MovieGridModel m_menuItem;
    Catalog *m_catalog = nullptr;
    struct PendingPlaybackWatched {
        QString account;
        quint64 reportId = 0;
        QStringList coveredIds;
        // Its file's other items are still being looked up; the server
        // write waits for them.
        bool resolving = false;
        bool persistRequested = false;
        bool startReported = false;
        qint64 deviceAtMs = 0;
    };
    // Pending operations only, not an item-state cache. An explicit mutation
    // cancels a deferred playback completion before its server write.
    QHash<QString, PendingPlaybackWatched> m_pendingPlaybackWatched;
    // Manual writes serialize per item and publish only after server success.
    QHash<QString, ItemWrites> m_pendingWrites;
    QSet<QString> m_datedWrites;
    // Held or hidden.
    QSet<QString> m_awayAccounts;
    quint64 m_attempt = 0;
    // Only the latest unsaved stop can still protect an item's position.
    QHash<QString, quint64> m_unacceptedStops;
    struct LostStop {
        QString account;
        quint64 reportId = 0;
        UserState known;
        UserState ended;
        qint64 deviceAtMs = 0;
    };
    QHash<QString, LostStop> m_lostStops;
    // Written a moment ago, by the write that will stop protecting them.
    QHash<QString, quint64> m_settling;
    quint64 m_settleToken = 0;
    // Changed at the source, waiting for our own writes of the same item or
    // for the source.
    QSet<QString> m_waitingChanges;
    // The latest request for an item. Gone once something newer is known.
    QHash<QString, quint64> m_asked;
    quint64 m_request = 0;
    bool m_allChanged = false;
    bool m_rowsChanged = false;
    QSet<QString> m_changedAccounts;
    QSet<QString> m_staleAccounts;
    QTimer m_staleTimer;
    static constexpr int kStalePauseMs = 5000;
    int m_stalePauseMs = kStalePauseMs;
    bool m_refreshHeld = false;
    QTimer m_refreshTimer;
};

} // namespace Spool
