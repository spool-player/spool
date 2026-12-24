#pragma once

#include "../common/RequestGeneration.h"
#include "../provider/UserItemStateSink.h"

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
class ContentModelController;
class BrowseSessionController;
class HomeModelController;
class ItemStateLedger;
class SearchController;
struct MovieItem;
struct UserState;

class UserItemStateController final : public QObject {
    Q_OBJECT

public:
    // `episodes` finds the other items of a played file that arrived alone.
    UserItemStateController(UserItemStateSink *sink, ItemStateLedger *ledger, BrowseSessionController *currentItems,
        HomeModelController *home, ContentModelController *content, SearchController *search,
        Catalog *episodes = nullptr, QObject *parent = nullptr, PlaybackReporter *reporter = nullptr);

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
    // The source changed this item and says what it holds now. False when
    // Continue Watching and Next Up, which it may join or leave, have to be
    // fetched again.
    bool noteSourceState(const QString& itemId, const UserState& state);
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
    // `acceptedStop`: a stop report the source has answered.
    bool unsaved(const QString& itemId, quint64 acceptedStop = 0) const;
    bool applySourceState(const QString& itemId, const UserState& state, quint64 acceptedStop = 0);
    void startAccountRefresh();
    void release(const std::function<bool(const QString&)>& released);
    void scheduleRefresh();
    void settle(const QStringList& ids);
    void refreshChanged();

    PlaybackReporter *m_reporter = nullptr;
    UserItemStateSink *m_api = nullptr;
    ItemStateLedger *m_ledger = nullptr;
    BrowseSessionController *m_browse = nullptr;
    HomeModelController *m_home = nullptr;
    ContentModelController *m_content = nullptr;
    SearchController *m_search = nullptr;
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
