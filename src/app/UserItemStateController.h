#pragma once

#include "../common/RequestGeneration.h"
#include "../provider/UserItemStateSink.h"
#include "ItemStateLedger.h"

#include <QHash>
#include <QObject>
#include <QQueue>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <exception>
#include <functional>

namespace Spool {

class Catalog;
class PlaybackReporter;
struct MovieItem;

// Decides whether the viewer's word or the source's counts for an item, and
// publishes it to the ledger.
class UserItemStateController final : public QObject {
    Q_OBJECT

public:
    // `catalog` is asked for items their source reports a change to, and for the
    // other items of a played file that arrived alone.
    UserItemStateController(UserItemStateSink *sink, ItemStateLedger *ledger, Catalog *catalog = nullptr,
        QObject *parent = nullptr, PlaybackReporter *reporter = nullptr);

    void applyResumeTicks(const QString& itemId, qint64 positionTicks);
    void applyFavorite(const QString& itemId, bool favorite);
    void applyPlayed(const QString& itemId, bool played);
    void recordPlaybackStopped(const MovieItem& item, const QString& itemId, qint64 positionTicks, bool watched,
        const MovieItem& successor, quint64 reportId);
    // The reporter invokes this after draining the ending session's reports.
    void persistPlaybackWatched(const QString& itemId, quint64 reportId);

    // What becomes of an account's writes and of what is kept for its items.
    //
    // Its source is here, for this viewer: what waited is sent, and the source
    // is asked for everything kept, which it may have missed.
    void keepAccount(const QString& accountId);
    // Its source is away for a moment. Everything stays on show.
    void holdAccount(const QString& accountId);
    // Someone else may be watching, or its removal is being saved. Nothing of
    // it shows until keepAccount().
    void hideAccount(const QString& accountId);
    // It is gone for good.
    void forgetAccount(const QString& accountId);

    // The source changed this item, from here or from another device. What
    // this session recorded for it gives way once our own writes have landed.
    void noteSourceChange(const QString& itemId);
    // The app was away for a while, so any item may have changed.
    void refreshFromSource();
    // This account's changes may have gone unannounced. A source that says so
    // in a row is asked once per few seconds.
    void refreshAccount(const QString& accountId);
    // Continue Watching or Next Up may gain or lose an item that is shown as
    // its source has it already.
    void notePlaybackRowsChanged();
    // The source says what it holds for this item now. False when a change of
    // the viewer's own is still on its way there. `acceptedStop`: a stop
    // report the source has answered.
    bool applySourceState(const QString& itemId, const UserState& state, quint64 acceptedStop = 0);
    // Asks its source for these items at once. Throws when it has none of them.
    QCoro::Task<void> readNow(QStringList itemIds);
    // The player covers the pages: fetch what changed when it is gone.
    void setRefreshHeld(bool held);
    void playbackStopAccepted(quint64 reportId);
    bool writesPending() const;
    Q_INVOKABLE void setFavorite(const QString& itemId, bool favorite);
    Q_INVOKABLE void setPlayed(const QString& itemId, bool played, const QStringList& coveredItemIds = {});
    Q_INVOKABLE void clearProgress(const QString& itemId, const QStringList& coveredItemIds = {});

signals:
    void favoriteChanged(const QString& itemId, bool favorite);
    void playedChanged(const QString& itemId, bool played);
    // The item on screen ended here. What is published for it follows.
    void playbackStopped(
        const Spool::MovieItem& item, qint64 positionTicks, bool watched, const Spool::MovieItem& successor);
    // Continue Watching and Next Up have to be fetched again.
    void playbackRowsStale();
    // What is on screen of these items has to be fetched again.
    void itemsStale(const Spool::ItemFilter& items);
    void errorOccurred(const QString& message);

private:
    enum class WriteKind { Favorite, Played, ClearProgress };
    struct PendingWrite {
        WriteKind kind;
        bool value;
        bool publish;
        RequestGeneration::Token playbackRevision;
    };
    struct ItemWrites {
        QString account;
        QQueue<PendingWrite> requests;
        RequestGeneration playbackRevision;
        quint64 attempt = 0;
    };

    bool owns(const QString& accountId, const QString& itemId) const;
    // What happens here outranks an answer asked for before it.
    void keep(const QString& itemId, const UserState& state);
    bool publishSourceState(const QString& itemId, const UserState& state);
    void askAgain(const QString& itemId);
    // False when the source has none of them.
    QCoro::Task<bool> readItems(QStringList itemIds);
    void enqueueWrite(const QString& itemId, WriteKind kind, bool value, bool publish = true);
    void startNextWrite(const QString& itemId);
    void finishWrite(const QString& itemId, const PendingWrite& write, RequestGeneration::Token generation,
        const std::exception_ptr& error = {});
    void resolveCoveredIds(const MovieItem& item, quint64 reportId);
    bool unsaved(const QString& itemId, quint64 acceptedStop = 0) const;
    void startAccountRefresh();
    void scheduleRefresh();
    void settle(const QStringList& ids);
    void refreshChanged();

    PlaybackReporter *m_reporter = nullptr;
    UserItemStateSink *m_api = nullptr;
    ItemStateLedger *m_ledger = nullptr;
    Catalog *m_catalog = nullptr;
    struct PendingPlaybackWatched {
        QString account;
        quint64 reportId = 0;
        QStringList coveredIds;
        // Its file's other items are still being looked up; the server
        // write waits for them.
        bool resolving = false;
        bool persistRequested = false;
    };
    // Pending operations only, not an item-state cache. An explicit mutation
    // cancels a deferred playback completion before its server write.
    QHash<QString, PendingPlaybackWatched> m_pendingPlaybackWatched;
    // Manual writes serialize per item and publish only after server success.
    QHash<QString, ItemWrites> m_pendingWrites;
    // Held or hidden.
    QSet<QString> m_awayAccounts;
    quint64 m_attempt = 0;
    // Only the latest unsaved stop can still protect an item's position.
    QHash<QString, quint64> m_unacceptedStops;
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
    bool m_refreshHeld = false;
    QTimer m_refreshTimer;
};

} // namespace Spool
