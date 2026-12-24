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
    using Received = std::function<void(const ItemFilter& items)>;

    // `episodes` finds the other items of a played file that arrived alone.
    UserItemStateController(UserItemStateSink *sink, ItemStateLedger *ledger, Catalog *episodes = nullptr,
        QObject *parent = nullptr, PlaybackReporter *reporter = nullptr);

    void applyResumeTicks(const QString& itemId, qint64 positionTicks);
    void applyFavorite(const QString& itemId, bool favorite);
    void applyPlayed(const QString& itemId, bool played);
    void recordPlaybackStopped(const MovieItem& item, const QString& itemId, qint64 positionTicks, bool watched,
        const MovieItem& successor, quint64 reportId);
    // The reporter invokes this after draining the ending session's reports.
    void persistPlaybackWatched(const QString& itemId, quint64 reportId);
    void suspendAccount(const QString& accountId);
    void resumeAccount(const QString& accountId);
    void forgetAccount(const QString& accountId);
    // The source changed this item, from here or from another device. What
    // this session recorded for it gives way once our own writes have landed.
    void noteSourceChange(const QString& itemId);
    // The app was away for a while, so any item may have changed.
    void refreshFromSource();
    // This account's changes may have gone unannounced. A source that says so
    // in a row is asked once per few seconds.
    void refreshAccount(const QString& accountId);
    // The source says what it holds for this item now. False when a change of
    // the viewer's own is still on its way there. `acceptedStop`: a stop
    // report the source has answered.
    bool applySourceState(const QString& itemId, const UserState& state, quint64 acceptedStop = 0);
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
    // Continue Watching and Next Up have to be fetched again. `received`, if
    // set, is told which items the answer covers, before the rows show it.
    void playbackRowsStale(const Spool::UserItemStateController::Received& received);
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
        QQueue<PendingWrite> requests;
        RequestGeneration playbackRevision;
        quint64 attempt = 0;
    };

    bool suspended(const QString& itemId) const;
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
    Catalog *m_episodes = nullptr;
    struct PendingPlaybackWatched {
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
    QSet<QString> m_restarting;
    quint64 m_attempt = 0;
    RequestGeneration m_refreshGeneration;
    // Only the latest unsaved stop can still protect an item's position.
    QHash<QString, quint64> m_unacceptedStops;
    // Written a moment ago, by the write that will stop protecting them.
    QHash<QString, quint64> m_settling;
    quint64 m_settleToken = 0;
    // Changed at the source, waiting for our own writes of the same item.
    QSet<QString> m_waitingChanges;
    bool m_allChanged = false;
    QSet<QString> m_changedAccounts;
    QSet<QString> m_staleAccounts;
    QTimer m_staleTimer;
    bool m_refreshHeld = false;
    QTimer m_refreshTimer;
};

} // namespace Spool
