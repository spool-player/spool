#pragma once

#include "../provider/GroupPlayback.h"
#include "GroupClock.h"

#include <QCoroTask>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <exception>
#include <functional>
#include <memory>

namespace Spool {

class PlayQueueController;
class PlayerController;
class SourceHub;

// Queue handoff: after publishing a queue, unpause only once the group's own
// queue update has arrived and the file is loaded here.
class GroupQueueHandoff final {
public:
    void arm()
    {
        m_armed = true;
        m_queueUpdateObserved = false;
    }
    void observeQueueUpdate()
    {
        if (m_armed)
            m_queueUpdateObserved = true;
    }
    void cancel()
    {
        m_armed = false;
        m_queueUpdateObserved = false;
    }
    bool canSend(bool queueLoading, bool playbackStarting, bool sessionActive, bool fileLoaded) const
    {
        return m_armed && m_queueUpdateObserved && !queueLoading && !playbackStarting && sessionActive && fileLoaded;
    }

private:
    bool m_armed = false;
    bool m_queueUpdateObserved = false;
};

// A seek pauses the group; resume once everyone reports ready again.
class GroupSeekResume final {
public:
    void arm(bool groupWasPlaying)
    {
        m_pending = m_pending || groupWasPlaying;
    }
    bool takeWhenReady(const QString& state, const QString& reason)
    {
        if (!m_pending || state != QStringLiteral("Paused") || reason != QStringLiteral("Ready"))
            return false;
        m_pending = false;
        return true;
    }
    void cancel()
    {
        m_pending = false;
    }

private:
    bool m_pending = false;
};

struct GroupCorrection {
    enum class Method { None, Speed, Skip };

    Method method = Method::None;
    double speed = 1.0;
    int durationMs = 0;
};

// Mirrors jellyfin-web's PlaybackCore strategy selection so mixed clients
// tolerate and recover the same drift.
class GroupDriftPolicy final {
public:
    // Positive diffMs: this client is behind the group.
    static GroupCorrection evaluate(double diffMs);
};

// Watching together, independent of whose server hosts the group.
//
// The native side keeps everything timing-critical: the clock offset from
// round-trip samples, commands scheduled against server time, drift
// correction by rate or seek, and the ready/buffering handshake. The provider
// keeps the protocol: it owns the socket and turns server messages into a
// small set of `group` events (joined, state, participants, queue, command,
// left, error) and turns the actions below into its server's requests.
class GroupPlaybackController final : public GroupPlayback {
    Q_OBJECT
    Q_PROPERTY(QVariantList groups READ groups NOTIFY groupsChanged)
    Q_PROPERTY(bool loadingGroups READ loadingGroups NOTIFY groupsChanged)
    Q_PROPERTY(bool available READ available NOTIFY availableChanged)
    Q_PROPERTY(QString currentGroupName READ currentGroupName NOTIFY groupChanged)
    Q_PROPERTY(bool enabled READ enabled NOTIFY groupChanged)
    Q_PROPERTY(QStringList participants READ participants NOTIFY groupChanged)
    Q_PROPERTY(int participantCount READ participantCount NOTIFY groupChanged)
    Q_PROPERTY(QString groupState READ groupState NOTIFY groupChanged)
    Q_PROPERTY(QString groupStateReason READ groupStateReason NOTIFY groupChanged)
    // The group's own repeat and shuffle policy, as its last queue update
    // reported it. The local queue is never shuffled while in a group: the
    // server sends the shuffled order.
    Q_PROPERTY(QString repeatMode READ repeatMode NOTIFY groupChanged)
    Q_PROPERTY(bool shuffled READ shuffled NOTIFY groupChanged)
    // This member asked the group not to wait for it while it buffers.
    Q_PROPERTY(bool ignoreWait READ ignoreWait NOTIFY groupChanged)
    Q_PROPERTY(double clockOffsetMs READ clockOffsetMs NOTIFY clockChanged)
    Q_PROPERTY(double pingMs READ pingMs NOTIFY clockChanged)
    Q_PROPERTY(bool waitingForPlayback READ waitingForPlayback NOTIFY syncStatusChanged)
    Q_PROPERTY(double playbackDiffMs READ playbackDiffMs NOTIFY syncStatusChanged)
    Q_PROPERTY(bool playbackDiffValid READ playbackDiffValid NOTIFY syncStatusChanged)
    Q_PROPERTY(QString syncMethod READ syncMethod NOTIFY syncStatusChanged)

public:
    GroupPlaybackController(
        SourceHub *hub, PlayerController *player, PlayQueueController *playQueue, QObject *parent = nullptr);

    QVariantList groups() const
    {
        return m_groups;
    }
    bool loadingGroups() const
    {
        return !m_loadingGroups.isEmpty();
    }
    bool available() const;
    QString currentGroupName() const
    {
        return m_groupName;
    }
    bool enabled() const override
    {
        return !m_groupId.isEmpty();
    }
    // The one account the group plays from.
    QString accountId() const
    {
        return m_account;
    }
    QStringList participants() const
    {
        return m_participants;
    }
    int participantCount() const
    {
        return int(m_participants.size());
    }
    QString groupState() const
    {
        return m_groupState;
    }
    QString groupStateReason() const
    {
        return m_groupStateReason;
    }
    QString repeatMode() const
    {
        return m_repeatMode;
    }
    bool shuffled() const
    {
        return m_shuffled;
    }
    bool ignoreWait() const
    {
        return m_ignoreWait;
    }
    double clockOffsetMs() const
    {
        return m_clock.offsetMs();
    }
    double pingMs() const
    {
        return m_clock.pingMs();
    }
    bool waitingForPlayback() const
    {
        return m_waitingForGroupPlayback;
    }
    double playbackDiffMs() const
    {
        return m_playbackDiffMs;
    }
    bool playbackDiffValid() const
    {
        return m_playbackDiffValid;
    }
    QString syncMethod() const
    {
        return m_syncMethod;
    }

    // Lists the groups of every account that can host one.
    Q_INVOKABLE void refreshGroups();
    void forgetAccount(const QString& accountId);
    Q_INVOKABLE void createGroup(const QString& accountId, const QString& name);
    // `groupId` is scoped to its account, as refreshGroups() lists it.
    Q_INVOKABLE void joinGroup(const QString& groupId) override;
    Q_INVOKABLE void leaveGroup() override;
    // Whether the server has yet to answer a leave.
    bool leaveInFlight() const
    {
        return m_leavesInFlight > 0;
    }
    Q_INVOKABLE void requestTogglePause() override;
    void requestPause(bool paused) override;
    Q_INVOKABLE void requestSeek(double positionSeconds) override;
    Q_INVOKABLE void requestRelativeSeek(double deltaSeconds) override;
    Q_INVOKABLE void requestNextItem() override;
    Q_INVOKABLE void requestPreviousItem() override;
    void requestMoveItem(const QString& entryId, int newIndex) override;
    void requestRemoveItems(const QStringList& entryIds) override;
    void requestQueueItems(const QStringList& itemIds, bool queueNext) override;
    Q_INVOKABLE void requestRepeatMode(const QString& mode) override;
    Q_INVOKABLE void requestShuffle(bool shuffled);
    // The server does not echo this; the property follows the request and
    // reverts if the server refuses it.
    Q_INVOKABLE void setIgnoreWait(bool ignore);
    void requestPlayItem(const QString& entryId) override;
    void requestUnpauseWhenReady() override;
    void cancelPendingUnpause() override;
    void cancelPendingPlayback() override;
    // Rows of a queue the group has left are not its to play.
    bool hasEntry(const QString& entryId) const
    {
        return m_queueEntryIds.contains(entryId);
    }
    // Something else is asked for: what was sent before and what the group has
    // just moved to are not to start any more. What plays goes on with it.
    void withdrawSentPlays();
    // Held while an account is asked about something to play, which gives its
    // own answer; also once the group is left.
    using Asking = std::function<std::shared_ptr<void>(const QString& accountId)>;
    void setAsking(Asking asking)
    {
        m_asking = std::move(asking);
    }
    // False while something newer is on its way here: the group is not asked
    // for the next item at the end of this one.
    void setStepsAtEnd(std::function<bool()> steps)
    {
        m_stepsAtEnd = std::move(steps);
    }
    void stopFollowing() override;
    QCoro::Task<void> publishQueue(QStringList itemIds, int playingIndex, qint64 startPositionTicks) override;

    // A `group` event from the account hosting the group.
    void handleEvent(const QString& accountId, const QVariantMap& event);

signals:
    void groupsChanged();
    void availableChanged();
    void groupChanged();
    void clockChanged();
    void syncStatusChanged();
    void errorText(const QString& text);
    // The item the group moved to cannot be fetched or queued here, or the
    // group would not move; without an item nobody here pressed for it.
    void queueItemFailed(const QString& itemId, const std::exception_ptr& error);
    // The group never started the last play sent to it.
    void playUnanswered();
    // What the last play sent waits for does not come: someone moved the group
    // on before it could start, or the group refused it in words of its own.
    void queueLoadOvertaken();

private:
    friend struct GroupPlaybackControllerTestAccess;
    friend struct PlaySequenceTestAccess;
    using Settled = std::function<void(const std::exception_ptr& error)>;
    void send(const QString& action, QVariantMap arguments = {}, Settled settled = {});
    Settled report(const char *request);
    // What the server was last told about this member, and whether it is
    // certain to have taken it. It holds the whole group for a member it
    // believes is not ready.
    struct Told {
        QVariant value;
        quint64 serial = 0;
        bool sure = false;
        void set(const QVariant& now, bool certain)
        {
            *this = { now, serial + 1, certain };
        }
    };
    // The one place that keeps the server up to date about this member: it
    // compares what the server should know with what it was told and sends the
    // difference. Whatever happens only changes the state and calls this.
    // What was refused, or a stall that may pass, waits until it is `due`.
    void synchronize(bool due = false);
    void tell(Told& told, const QVariant& value, const QString& action, QVariantMap arguments);
    void tellAgainIn(int ms);
    // The group's film cannot be had here.
    void dropOut(const QString& itemId, const std::exception_ptr& error);
    void requestStep(const QString& action);
    void forgetPlayback();
    void applyState(const QVariantMap& event);
    void handleCommand(const QVariantMap& event);
    void applyQueue(const QVariantMap& event);
    void applyInfo(const QVariantMap& info);
    void clearGroup();
    void executeScheduledCommand();
    void correctPlaybackDrift(qint64 nowMs);
    void finishSpeedCorrection();
    void handlePlayerStateChanged();
    void handlePlaybackStopped(const QString& itemId, bool reachedEnd, bool autoAdvanceAllowed);
    std::function<bool()> m_stepsAtEnd;
    bool heldForAnotherMember() const;
    // The group plays, or will as soon as nobody is waited for any more.
    bool goesOnByItself() const;
    void sendPendingUnpause();
    void requestGroupUnpause();
    void setWaitingForGroupPlayback(bool waiting);
    void setPlaybackDiff(qint64 diffTicks, bool valid);
    void setSyncMethod(const QString& method);
    void beginTimeSync();
    void requestTimeSync();
    qint64 serverNowMs() const;

    SourceHub *m_hub;
    PlayerController *m_player;
    PlayQueueController *m_playQueue;
    Asking m_asking;
    QString m_account;
    QString m_groupId;
    QString m_groupName;
    QStringList m_participants;
    QString m_groupState;
    QString m_groupStateReason;
    QVariantList m_groups;
    QSet<QString> m_loadingGroups;
    quint64 m_refreshGeneration = 0;
    int m_leavesInFlight = 0;
    quint64 m_membership = 0; // counts the groups this member was in
    GroupClock m_clock;
    QTimer m_timeSyncTimer;
    QTimer m_commandTimer;
    QTimer m_correctionTimer;
    QTimer m_speedCorrectionTimer;
    QTimer m_bufferingDebounceTimer;
    QTimer m_tellAgainTimer;
    Told m_toldReady; // entry and whether it can play
    Told m_toldIgnoreWait { false, 0, true }; // what a server starts from
    quint64 m_ignoreWaitChoice = 0; // the message carrying the viewer's choice
    int m_tellAgainMs = 2'000;
    QString m_entryId;
    QString m_entryItemId;
    QString m_repeatMode = QStringLiteral("RepeatNone");
    QString m_scheduledEntryId;
    QString m_lastCommandKey;
    QString m_scheduledCommand;
    qint64 m_scheduledPositionTicks = 0;
    qint64 m_startTicks = 0;
    qint64 m_scheduledServerTimeMs = 0;
    qint64 m_lastCorrectionAtMs = 0;
    qint64 m_suppressSeekBufferingUntilMs = 0;
    qint64 m_joinedAtServerMs = 0;
    qint64 m_lastQueueUpdateMs = 0;
    // Every play sent to the group, until its answer comes or the group is
    // left. The answer is the group's own queue, like anybody's, and does not
    // say whose it is: it goes to a play that asked for the same, first to one
    // still wanted. Only then does it start or change anything here.
    struct SentRecord {
        QString playingItemId;
        QStringList itemIds; // sorted: a shuffled group answers in its order
        // Follows AppController's attempt: false once called off or given up.
        bool wanted = true;
        bool givenUp = false; // no answer in time, and the viewer was told
        qint64 repliedAtServerMs = 0; // when the request itself came back
    };
    using SentPlay = std::shared_ptr<SentRecord>;
    SentPlay addSentPlay(QStringList itemIds, const QString& playingItemId);
    SentPlay findSentPlay(QStringList itemIds, const QString& playingItemId, qint64 at = 0) const;
    bool refused(const SentPlay& sent, const std::exception_ptr& error);
    bool callOffSentPlays();
    void unfollow();
    void waitNoLonger();
    QList<SentPlay> m_sentPlays;
    int m_answerWaitMs = 15000;
    QStringList m_queueItemIds; // as the group last sent them
    QStringList m_queueEntryIds;
    double m_playbackDiffMs = 0.0;
    quint64 m_queueGeneration = 0;
    // Queue hydration can refresh without canceling an in-flight seek or
    // unpause. Only Stop or leaving the group retires those callbacks.
    quint64 m_playbackCancellationGeneration = 0;
    int m_greedyTimeSyncRemaining = 0;
    GroupQueueHandoff m_queueHandoff;
    GroupSeekResume m_seekResume;
    int m_syncCorrectionAttempts = 0;
    bool m_timeSyncInFlight = false;
    bool m_toldStalled = false;
    bool m_queueLoading = false;
    bool m_waitingForPlaybackStart = false;
    bool m_replacingSession = false;
    // Whether the film on screen is the queue's current entry, or still the
    // one before it.
    bool m_entryOnScreen = true;
    bool m_commandDue = false;
    bool m_waitingForGroupPlayback = false;
    bool m_playbackDiffValid = false;
    bool m_unpauseRequestPending = false;
    bool m_speedCorrectionActive = false;
    bool m_shuffled = false;
    bool m_ignoreWait = false;
    // Playback ended here while the group goes on, so it must not wait for us.
    bool m_stopped = false;
    bool m_groupStopping = false;
    // Whether the group plays on by itself once nobody is waited for any more.
    bool m_resumesAfterWait = true;
    // A pause asked for during a wait that the server has not taken yet.
    bool m_pauseUntold = false;
    QString m_syncMethod = QStringLiteral("None");
};

} // namespace Spool
