#include "GroupPlaybackController.h"

#include "../common/AsyncTask.h"
#include "../player/PlayQueueController.h"
#include "../player/PlayerController.h"
#include "../provider/SourceHub.h"

#include <QDateTime>
#include <QDebug>
#include <QHash>
#include <QPointer>
#include <QScopedValueRollback>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace Spool {

namespace {
    bool repeatModeName(const QString& mode)
    {
        return mode == QStringLiteral("RepeatNone") || mode == QStringLiteral("RepeatAll")
            || mode == QStringLiteral("RepeatOne");
    }
    constexpr int kGreedyTimeSyncIntervalMs = 1'000;
    constexpr int kWakeRetryMs = 2'000;
    constexpr int kSteadyTimeSyncIntervalMs = 60'000;
    // mpv retimes real audio output, so small clock errors stay inaudible and
    // a seek replaces rate correction once that would take too long.
    constexpr int kMinDelaySpeedToSyncMs = 100;
    constexpr int kMinDelaySkipToSyncMs = 400;
    constexpr int kSpeedToSyncDurationMs = 1'000;
    constexpr double kSpeedToSyncMinSpeed = 0.2;
    constexpr int kSyncMethodThresholdMs = 3'000;
    constexpr int kSyncCooldownMs = kSyncMethodThresholdMs / 2;
    constexpr double kSpeedToSyncMinRate = 0.97;
    constexpr double kSpeedToSyncMaxRate = 1.03;
    constexpr int kSpeedToSyncMaxDurationMs = 10'000;
    constexpr int kInternalSeekBufferingSuppressionMs = 3'000;
    constexpr int kTellAgainMs = 2'000;
    constexpr int kTellAgainMaxMs = 30'000;
    constexpr int kNextItemMs = 2'000;
    constexpr qint64 kTicksPerSecond = 10'000'000;
    constexpr qint64 kTicksPerMillisecond = 10'000;

    qint64 ms(const QVariantMap& event, const char *key)
    {
        return event.value(QLatin1String(key)).toLongLong();
    }

    QString errorMessage(const QString& code)
    {
        if (code == QLatin1String("group_missing"))
            return GroupPlaybackController::tr("That group no longer exists.");
        if (code == QLatin1String("access_denied"))
            return GroupPlaybackController::tr("This account can’t play what the group is watching.");
        if (code == QLatin1String("create_denied"))
            return GroupPlaybackController::tr("The server didn’t allow creating a group.");
        if (code == QLatin1String("join_denied"))
            return GroupPlaybackController::tr("The server didn’t allow joining that group.");
        if (code == QLatin1String("disabled"))
            return GroupPlaybackController::tr("Watch together is turned off on this server.");
        return GroupPlaybackController::tr("Watch together: %1").arg(code);
    }
} // namespace

GroupCorrection GroupDriftPolicy::evaluate(double diffMs)
{
    const double absDiffMs = std::abs(diffMs);
    if (absDiffMs < kMinDelaySpeedToSyncMs)
        return {};
    if (absDiffMs < kMinDelaySkipToSyncMs) {
        // Keep the speed positive when the client is ahead by more than the
        // correction window allows.
        double speedToSyncTimeMs = kSpeedToSyncDurationMs;
        if (diffMs <= -speedToSyncTimeMs * kSpeedToSyncMinSpeed)
            speedToSyncTimeMs = absDiffMs / (1.0 - kSpeedToSyncMinSpeed);
        const double requestedSpeed = 1.0 + diffMs / speedToSyncTimeMs;
        const double speed = std::clamp(requestedSpeed, kSpeedToSyncMinRate, kSpeedToSyncMaxRate);
        if (speed != requestedSpeed) {
            // Recover the same distance at the bounded rate; hitting the cap
            // leaves a remainder for the next correction.
            speedToSyncTimeMs
                = std::min(absDiffMs / std::abs(speed - 1.0), static_cast<double>(kSpeedToSyncMaxDurationMs));
        }
        return { GroupCorrection::Method::Speed, speed, static_cast<int>(std::llround(speedToSyncTimeMs)) };
    }
    return { GroupCorrection::Method::Skip, 1.0, 0 };
}

GroupPlaybackController::GroupPlaybackController(
    SourceHub *hub, PlayerController *player, PlayQueueController *playQueue, QObject *parent)
    : GroupPlayback(parent)
    , m_hub(hub)
    , m_player(player)
    , m_playQueue(playQueue)
    , m_asking([](const QString&) { return nullptr; })
{
    m_membershipTimer.setSingleShot(true);
    m_membershipTimer.setInterval(2000);
    connect(&m_membershipTimer, &QTimer::timeout, this, [this] {
        const Provider *source = m_hub->source(m_account);
        if (!source)
            return;
        const auto changes = [self = source->displayName()](const QStringList& from, const QStringList& to) {
            QStringList names;
            for (const auto& name : from)
                if (name != self && !to.contains(name))
                    names.append(name);
            return names.size() < 2 ? names.value(0) : tr("%1 people").arg(names.size());
        };
        const QString joined = changes(m_participants, m_beforeChanges);
        const QString left = changes(m_beforeChanges, m_participants);
        QStringList parts;
        if (!joined.isEmpty())
            parts << tr("%1 joined").arg(joined);
        if (!left.isEmpty())
            parts << tr("%1 left").arg(left);
        if (!parts.isEmpty())
            emit membershipNotice(parts.join(QStringLiteral(" · ")));
    });
    m_timeSyncTimer.setSingleShot(true);
    m_commandTimer.setSingleShot(true);
    m_seekTimeout.setSingleShot(true);
    connect(&m_seekTimeout, &QTimer::timeout, this, &GroupPlaybackController::clearPendingSeeks);
    // mpv's seeking flag is often a short transition, not starvation; wait
    // a second before telling the group this client is buffering.
    m_bufferingDebounceTimer.setSingleShot(true);
    m_bufferingDebounceTimer.setInterval(1'000);
    m_speedCorrectionTimer.setSingleShot(true);
    m_correctionTimer.setInterval(1'000);
    m_tellAgainTimer.setSingleShot(true);
    m_player->setGroupHold(
        [self = QPointer<GroupPlaybackController>(this)] { return self && self->enabled() && self->goesOnByItself(); });
    connect(&m_tellAgainTimer, &QTimer::timeout, this, [this] { synchronize(true); });
    connect(&m_timeSyncTimer, &QTimer::timeout, this, &GroupPlaybackController::requestTimeSync);
    connect(&m_commandTimer, &QTimer::timeout, this, &GroupPlaybackController::executeScheduledCommand);
    connect(&m_correctionTimer, &QTimer::timeout, this, [this] { correctPlaybackDrift({}); });
    connect(&m_speedCorrectionTimer, &QTimer::timeout, this, &GroupPlaybackController::finishSpeedCorrection);
    connect(&m_bufferingDebounceTimer, &QTimer::timeout, this, [this] { synchronize(true); });
    connect(
        m_player, &PlayerController::playbackStateChanged, this, &GroupPlaybackController::handlePlayerStateChanged);
    connect(m_player, &PlayerController::playbackStopped, this,
        [this](const QString& itemId, qint64, bool, bool reachedEnd, quint64, bool autoAdvanceAllowed) {
            handlePlaybackStopped(itemId, reachedEnd, autoAdvanceAllowed);
        });
    connect(m_hub, &Provider::capabilitiesChanged, this, &GroupPlaybackController::availableChanged);
    connect(m_hub, &SourceHub::capabilitySupportChanged, this, [this](const QString& account) {
        if (account != m_account)
            return;
        const Provider *source = m_hub->source(account);
        if (!source || !source->capabilities().testFlag(Provider::GroupPlayback))
            clearGroup();
    });
    connect(m_hub, &SourceHub::accountEvent, this,
        [this](const QString& account, const QString& type, const QVariantMap& payload) {
            if (type == QStringLiteral("group"))
                handleEvent(account, payload);
        });
}

bool GroupPlaybackController::available() const
{
    return m_hub->capabilities().testFlag(Provider::GroupPlayback);
}

qint64 GroupPlaybackController::serverNowMs() const
{
    return m_clock.serverTimeAt(QDateTime::currentMSecsSinceEpoch());
}

void GroupPlaybackController::send(const QString& action, QVariantMap arguments, Settled settled)
{
    if (m_account.isEmpty())
        return;
    arguments.insert(QStringLiteral("action"), action);
    // An answer says nothing about a group joined after the question.
    const auto answered = [this, settled, membership = m_membership](const std::exception_ptr& error) {
        if (settled && membership == m_membership)
            settled(error);
    };
    Async::runScoped(
        this, m_hub->call(m_account, QStringLiteral("groupSend"), arguments), [answered](QVariantMap) { answered({}); },
        answered, "group request");
}

GroupPlaybackController::Settled GroupPlaybackController::report(const char *request)
{
    return [this, request](const std::exception_ptr& error) {
        if (error)
            emit errorText(QStringLiteral("%1: %2").arg(QLatin1String(request), exceptionMessage(error)));
    };
}

void GroupPlaybackController::synchronize(bool due)
{
    const bool following = enabled() && !playsAlone();
    if (std::exchange(m_followsGroup, following) != following)
        emit syncStatusChanged();
    if (!enabled())
        return;
    const auto differs
        = [due](const Told& told, const QVariant& wanted) { return told.value != wanted || (due && !told.sure); };
    const bool ignore = m_ignoreWait || m_stopped;
    if (differs(m_toldIgnoreWait, ignore))
        tell(m_toldIgnoreWait, ignore, QStringLiteral("ignoreWait"), { { QStringLiteral("value"), ignore } });

    // The film still on screen while the next is fetched is not the group's.
    const bool starting = m_queueLoading || m_waitingForPlaybackStart;
    if (m_stopped || (!starting && !m_player->sessionActive()))
        return;
    const qint64 internalSeekMs
        = m_player->seeking() ? m_suppressSeekBufferingUntilMs - QDateTime::currentMSecsSinceEpoch() : 0;
    if (internalSeekMs > 0)
        tellAgainIn(int(internalSeekMs));
    const bool stalled = !starting
        && (!m_player->fileLoaded() || m_player->buffering() || (m_player->seeking() && internalSeekMs <= 0));
    const auto readiness = [this](bool ready) { return QVariantList { m_entryId, ready }; };
    if (!stalled)
        m_bufferingDebounceTimer.stop();
    else if (!due && m_toldReady.value == readiness(true)) {
        if (!m_bufferingDebounceTimer.isActive())
            m_bufferingDebounceTimer.start();
        return;
    }
    const bool ready = !starting && !stalled;
    if (!differs(m_toldReady, readiness(ready)))
        return;
    // The server takes the place a member stalled at as the group's, and holds
    // the others until this one has caught up with them. Nothing tells this
    // member so: measured against the old start it would skip what it missed.
    if (ready && m_toldStalled && !m_player->paused() && m_scheduledCommand == QStringLiteral("unpause")) {
        m_scheduledPositionTicks = playbackPositionTicks(m_player->positionSeconds());
        m_scheduledServerTimeMs = serverNowMs();
    }
    m_toldStalled = stalled;
    // Standing as close to the end as this copy allows is being there: the
    // server would send the same seek again until it gave up on this member.
    double position = m_player->positionSeconds();
    const double target = static_cast<double>(m_scheduledPositionTicks) / kTicksPerSecond;
    const double reachable = m_player->reachablePosition(target);
    if (m_player->paused() && reachable < target && std::abs(reachable - position) < 0.5)
        position = std::min(target, m_player->durationSeconds());
    tell(m_toldReady, readiness(ready), QStringLiteral("buffering"),
        { { QStringLiteral("buffering"), !ready }, { QStringLiteral("playing"), !starting && !m_player->paused() },
            { QStringLiteral("positionTicks"),
                QString::number(starting ? m_startTicks : playbackPositionTicks(position)) },
            { QStringLiteral("entryId"), m_entryId }, { QStringLiteral("at"), serverNowMs() } });
}

void GroupPlaybackController::tell(Told& told, const QVariant& value, const QString& action, QVariantMap arguments)
{
    told.set(value, true);
    send(action, arguments, [this, &told, serial = told.serial](const std::exception_ptr& error) {
        if (!error && serial == told.serial) {
            m_tellAgainMs = kTellAgainMs;
            return;
        }
        // Refused, or under way together with a newer one: either may have
        // been the last to arrive.
        told.sure = false;
        tellAgainIn(m_tellAgainMs);
        if (error)
            m_tellAgainMs = std::min(2 * m_tellAgainMs, kTellAgainMaxMs);
        if (error && &told == &m_toldIgnoreWait && serial == m_ignoreWaitChoice) {
            m_ignoreWait = !m_ignoreWait;
            emit groupChanged();
            report("Don't wait for me")(error);
        }
    });
}

void GroupPlaybackController::tellAgainIn(int ms)
{
    if (!m_tellAgainTimer.isActive() || m_tellAgainTimer.remainingTime() > ms)
        m_tellAgainTimer.start(ms);
}

void GroupPlaybackController::stopFollowing()
{
    // What fails while the next item is fetched is the one before it.
    if (!enabled() || m_groupStopping || m_queueLoading)
        return;
    m_stopped = true;
    m_waitingForPlaybackStart = false;
    synchronize();
    setWaitingForGroupPlayback(false);
}

// The server answers a member it knows with the group's queue and its place.
void GroupPlaybackController::rejoin()
{
    awaitQueue(m_entryId);
    joinGroup(m_hub->scoped(m_account, m_groupId));
}

void GroupPlaybackController::dropOut(const QString& itemId, const std::exception_ptr& error)
{
    // The group has left the film still on screen, and what the group does
    // next is not meant for that one.
    const QPointer<GroupPlaybackController> self(this);
    m_player->stopWithReason(QStringLiteral("syncplay-group-switch"));
    if (!self)
        return;
    stopFollowing();
    emit queueItemFailed(itemId, error);
}

void GroupPlaybackController::forgetAccount(const QString& accountId)
{
    if (m_account == accountId)
        clearGroup();
    const bool removed = m_groups.removeIf(
        [&](const QVariant& row) { return row.toMap().value(QStringLiteral("accountId")).toString() == accountId; });
    if (m_loadingGroups.remove(accountId) || removed)
        emit groupsChanged();
}

void GroupPlaybackController::refreshGroups()
{
    const quint64 generation = ++m_refreshGeneration;
    m_groups.clear();
    m_loadingGroups.clear();
    for (Provider *source : m_hub->sources()) {
        if (!source->capabilities().testFlag(Provider::GroupPlayback))
            continue;
        const QString account = source->id();
        const QString label = source->displayName();
        m_loadingGroups.insert(account);
        Async::runScoped(
            this, m_hub->call(account, QStringLiteral("groups")),
            [this, generation, account, label](QVariantMap result) {
                if (generation != m_refreshGeneration || !m_loadingGroups.remove(account))
                    return;
                for (const QVariant& value : result.value(QStringLiteral("items")).toList()) {
                    QVariantMap group = value.toMap();
                    group.insert(
                        QStringLiteral("id"), m_hub->scoped(account, group.value(QStringLiteral("id")).toString()));
                    group.insert(QStringLiteral("accountId"), account);
                    group.insert(QStringLiteral("accountLabel"), label);
                    m_groups.append(group);
                }
                emit groupsChanged();
            },
            [this, generation, account](const std::exception_ptr&) {
                if (generation != m_refreshGeneration || !m_loadingGroups.remove(account))
                    return;
                emit groupsChanged();
            },
            "group list");
    }
    emit groupsChanged();
}

void GroupPlaybackController::createGroup(const QString& accountId, const QString& name)
{
    // The server announces the group over the account's socket before the
    // request returns, so events from this account count from now.
    m_account = accountId;
    Async::runScoped(
        this, m_hub->call(accountId, QStringLiteral("groupCreate"), { { QStringLiteral("name"), name } }),
        [this, accountId](QVariantMap) {
            if (m_account == accountId)
                beginTimeSync();
        },
        [this, accountId](const std::exception_ptr& error) {
            if (m_account != accountId)
                return;
            if (m_groupId.isEmpty())
                m_account.clear();
            emit errorText(exceptionMessage(error));
        },
        "group create");
}

void GroupPlaybackController::joinGroup(const QString& groupId)
{
    const QString account = m_hub->accountOf(groupId);
    if (account.isEmpty())
        return;
    // As with creating: the joined event can arrive before the reply.
    m_account = account;
    Async::runScoped(
        this,
        m_hub->call(account, QStringLiteral("groupJoin"), { { QStringLiteral("groupId"), SourceHub::rawId(groupId) } }),
        [this, groupId, account](QVariantMap) {
            if (m_account != account)
                return;
            m_player->setSyncPlaybackSpeed(1.0);
            beginTimeSync();
            if (!m_groupId.isEmpty())
                return;
            m_groupId = SourceHub::rawId(groupId);
            for (const QVariant& group : std::as_const(m_groups)) {
                if (group.toMap().value(QStringLiteral("id")) == groupId)
                    applyInfo(group.toMap());
            }
            m_joinedAtServerMs = serverNowMs();
            emit groupChanged();
            m_toldReady.sure = false;
            synchronize(true);
        },
        [this, account](const std::exception_ptr& error) {
            if (m_account != account)
                return;
            if (m_groupId.isEmpty())
                m_account.clear();
            if (!failPress(error))
                emit errorText(exceptionMessage(error));
        },
        "group join");
}

void GroupPlaybackController::leaveGroup()
{
    if (m_groupId.isEmpty())
        return;
    const QString account = m_account;
    clearGroup();
    ++m_leavesInFlight;
    Async::runScoped(
        this, m_hub->call(account, QStringLiteral("groupLeave")), [this](QVariantMap) { --m_leavesInFlight; },
        [this](const std::exception_ptr&) { --m_leavesInFlight; }, "group leave");
}

void GroupPlaybackController::requestUnpauseWhenReady()
{
    if (!enabled())
        return;
    m_queueHandoff.arm();
    setWaitingForGroupPlayback(true);
}

void GroupPlaybackController::cancelPendingUnpause()
{
    m_queueHandoff.cancel();
    m_unpauseRequestPending = false;
    setWaitingForGroupPlayback(false);
}

void GroupPlaybackController::cancelPendingPlayback()
{
    const QPointer<GroupPlaybackController> self(this);
    const bool wasCorrectingSpeed = m_speedCorrectionActive;
    forgetPlayback();
    const quint64 generation = m_queueGeneration;

    // Clear the complete stopped state before notifying observers: a status
    // listener may immediately request another group item.
    const bool statusChanged
        = m_waitingForGroupPlayback || m_playbackDiffValid || m_syncMethod != QStringLiteral("None");
    m_waitingForGroupPlayback = false;
    m_playbackDiffValid = false;
    m_playbackDiffMs = 0.0;
    m_syncMethod = QStringLiteral("None");
    stopFollowing();
    if (wasCorrectingSpeed && m_player)
        m_player->clearSyncPlaybackSpeed();
    if (self && generation == m_queueGeneration && statusChanged)
        emit syncStatusChanged();
}

void GroupPlaybackController::press()
{
    if (!enabled())
        return;
    if (m_awaited)
        m_declined.insert(*m_awaited);
    else
        m_declined.clear();
    awaitQueue({});
    // A loaded copy of the same title may still be the previous entry.
    if (m_queueLoading
        || (m_waitingForPlaybackStart
            && (m_replacingSession || !m_player->sessionActive() || m_player->playbackItemId() != m_entryItemId))) {
        ++m_queueGeneration;
        m_queueLoading = m_waitingForPlaybackStart = false;
        m_passedOver = true;
        unfollow();
    }
    m_queueHandoff.cancel();
    setWaitingForGroupPlayback(heldForAnotherMember());
}

void GroupPlaybackController::awaitQueue(const QString& id)
{
    m_awaited = id;
    QTimer::singleShot(m_answerWaitMs, this, [this, press = ++m_press] {
        if (press == m_press)
            failPress(std::make_exception_ptr(std::runtime_error("operation_timeout")));
    });
}

// Ends a press the group will not answer. One it was asked for says so itself.
bool GroupPlaybackController::failPress(const std::exception_ptr& error)
{
    const bool asked = m_awaited && !m_awaited->isEmpty();
    if (asked)
        emit queueItemFailed({}, error);
    endPress();
    return asked;
}

void GroupPlaybackController::endPress(bool asked)
{
    if (!m_awaited || (!asked && !m_awaited->isEmpty()))
        return;
    m_awaited.reset();
    ++m_press;
    m_declined.clear();
    m_queueHandoff.cancel();
    setWaitingForGroupPlayback(heldForAnotherMember());
    if (m_passedOver)
        applyQueue(m_lastQueue);
}

// The group plays something that does not play here, though another film may.
void GroupPlaybackController::unfollow()
{
    m_entryOnScreen = false;
    m_stopped = true;
    m_unpauseRequestPending = false;
    synchronize();
}

void GroupPlaybackController::forgetPlayback()
{
    if (m_awaited)
        m_declined.insert(*m_awaited);
    // A group that stops calls nothing off for this member.
    if ((m_queueLoading || m_waitingForPlaybackStart) && !m_groupStopping)
        m_declined.insert(m_entryItemId);
    m_awaited.reset();
    ++m_press;
    m_passedOver = false;
    ++m_queueGeneration;
    ++m_playbackCancellationGeneration;
    m_queueLoading = m_waitingForPlaybackStart = false;
    m_queueHandoff.cancel();
    m_seekResume.cancel();
    m_unpauseRequestPending = m_pauseUntold = false;
    clearCommand();
    m_bufferingDebounceTimer.stop();
    m_suppressSeekBufferingUntilMs = 0;
    m_speedCorrectionTimer.stop();
    m_speedCorrectionActive = false;
    m_syncCorrectionAttempts = 0;
    m_lastCorrectionAtMs = 0;
}

void GroupPlaybackController::clearCommand()
{
    clearPendingSeeks();
    m_deferredCommand.clear();
    m_commandTimer.stop();
    m_commandDue = false;
    m_lastCommandKey.clear();
    m_scheduledCommand.clear();
    m_scheduledEntryId.clear();
    m_scheduledPositionTicks = 0;
    m_scheduledServerTimeMs = 0;
}

void GroupPlaybackController::requestTogglePause()
{
    requestPause(!m_player->paused() || goesOnByItself());
}

bool GroupPlaybackController::goesOnByItself() const
{
    return !playsAlone()
        && (m_unpauseRequestPending || (m_groupState == QStringLiteral("Waiting") && m_resumesAfterWait)
            || (m_scheduledCommand == QStringLiteral("unpause") && (m_commandTimer.isActive() || m_commandDue)));
}

void GroupPlaybackController::requestPause(bool paused)
{
    if (!enabled() || !m_player->sessionActive())
        return;
    if (playsAlone())
        return m_player->setPaused(paused);
    // A film the group holds stands still, but goes on by itself: that is not
    // the pause somebody asks for.
    const bool held = m_player->paused() && goesOnByItself();
    if (paused == (m_player->paused() && !held))
        return;
    if (!paused) {
        requestGroupUnpause();
        return;
    }
    // Pause here at once; the group's command then settles the position.
    m_player->setPaused(true);
    m_pauseUntold = held;
    m_unpauseRequestPending = false;
    if (held) {
        m_resumesAfterWait = false;
        setWaitingForGroupPlayback(false);
    }
    send(QStringLiteral("pause"), {}, [this](const std::exception_ptr& error) {
        if (!error)
            m_pauseUntold = false;
        report("Pause")(error);
    });
}

double GroupPlaybackController::pendingSeekSeconds() const
{
    return m_pendingSeeks.isEmpty() ? -1.0 : double(m_pendingSeeks.last()) / kTicksPerSecond;
}

void GroupPlaybackController::clearPendingSeeks()
{
    if (m_pendingSeeks.isEmpty())
        return;
    m_seekTimeout.stop();
    m_pendingSeeks.clear();
    emit pendingSeekChanged();
}

void GroupPlaybackController::requestSeek(double positionSeconds)
{
    if (!enabled() || !std::isfinite(positionSeconds))
        return;
    if (playsAlone())
        return m_player->seek(positionSeconds);
    m_seekResume.arm(!m_player->paused());
    // Ask for a place this member can stand at itself.
    const qint64 ticks = playbackPositionTicks(m_player->reachablePosition(positionSeconds));
    // The player follows the server. The controls and the next press follow
    // the last request, even while an earlier echo is landing.
    m_pendingSeeks.append(ticks);
    m_seekTimeout.start(15'000);
    emit pendingSeekChanged();
    send(QStringLiteral("seek"), { { QStringLiteral("positionTicks"), QString::number(ticks) } },
        [this, ticks, generation = m_playbackCancellationGeneration](const std::exception_ptr& error) {
            if (!error || generation != m_playbackCancellationGeneration || !m_pendingSeeks.removeOne(ticks))
                return;
            emit pendingSeekChanged();
            if (m_pendingSeeks.isEmpty())
                m_seekResume.cancel();
            report("Seek")(error);
        });
}

void GroupPlaybackController::requestRelativeSeek(double deltaSeconds)
{
    const double position = m_pendingSeeks.isEmpty() ? m_player->positionSeconds() : pendingSeekSeconds();
    requestSeek(position + deltaSeconds);
}

// Goes to a row, or on from one. The group's queue is the answer.
void GroupPlaybackController::requestEntry(const QString& action, const QString& entryId)
{
    send(action, { { QStringLiteral("entryId"), entryId } },
        [this, press = m_press, quiet = m_asking(m_account)](const std::exception_ptr& error) {
            if (!error || press != m_press)
                return;
            emit queueItemFailed({}, error);
            endPress();
        });
}

void GroupPlaybackController::requestNextItem()
{
    if (enabled() && !m_entryId.isEmpty())
        requestEntry(QStringLiteral("next"), m_entryId);
}

void GroupPlaybackController::requestPreviousItem()
{
    if (enabled() && !m_entryId.isEmpty())
        requestEntry(QStringLiteral("previous"), m_entryId);
}

void GroupPlaybackController::requestMoveItem(const QString& entryId, int newIndex)
{
    if (enabled() && !entryId.isEmpty())
        send(QStringLiteral("move"), { { QStringLiteral("entryId"), entryId }, { QStringLiteral("index"), newIndex } });
}

void GroupPlaybackController::requestRemoveItems(const QStringList& entryIds)
{
    if (enabled() && !entryIds.isEmpty())
        send(QStringLiteral("remove"), { { QStringLiteral("entryIds"), entryIds } });
}

void GroupPlaybackController::requestQueueItems(
    const QStringList& itemIds, bool queueNext, const std::function<void()>& accepted)
{
    if (enabled() && !itemIds.isEmpty())
        send(QStringLiteral("queue"), { { QStringLiteral("itemIds"), itemIds }, { QStringLiteral("next"), queueNext } },
            [this, accepted](const std::exception_ptr& error) {
                if (error)
                    report("Queue")(error);
                else if (accepted)
                    accepted();
            });
}

// The queue shown here was never the group's, which plays on in its own.
void GroupPlaybackController::showQueue()
{
    if (m_lastQueue.isEmpty() || !m_player->sessionActive() || m_player->playbackItemId() != m_entryItemId)
        return;
    QVariantMap event = m_lastQueue;
    event.remove(QStringLiteral("reason"));
    applyQueue(event);
}

void GroupPlaybackController::requestRepeatMode(const QString& mode)
{
    if (enabled() && repeatModeName(mode))
        send(QStringLiteral("repeat"), { { QStringLiteral("mode"), mode } }, report("Repeat"));
}

void GroupPlaybackController::requestShuffle(bool shuffled)
{
    if (enabled())
        send(QStringLiteral("shuffle"), { { QStringLiteral("value"), shuffled } }, report("Shuffle"));
}

void GroupPlaybackController::setIgnoreWait(bool ignore)
{
    if (!enabled() || m_account.isEmpty() || ignore == m_ignoreWait)
        return;
    m_ignoreWait = ignore;
    emit groupChanged();
    // The answer may be there before synchronize() returns.
    if (m_toldIgnoreWait.value != QVariant(m_ignoreWait || m_stopped))
        m_ignoreWaitChoice = m_toldIgnoreWait.serial + 1;
    synchronize();
}

// The server never moves a group's queue on by itself: a member asks when
// its item ends, as jellyfin-web does, and the server applies the group's
// repeat mode. The server ignores a request naming an entry the group has
// left, but under repeat one (or repeat all over one entry) the entry stays
// the same, so every request is honoured. That is why applyQueue restarts the
// playing item when the group starts it again: members still playing it then
// never reach their own end and ask a second time. Only members ending within
// a round trip of each other can still restart it twice.
void GroupPlaybackController::handlePlaybackStopped(const QString& itemId, bool reachedEnd, bool autoAdvanceAllowed)
{
    // The same film can be in the queue twice, and another member may have
    // gone on to its second copy just before the first one ended here.
    if (reachedEnd && autoAdvanceAllowed && !m_entryOnScreen)
        return;
    if (reachedEnd && autoAdvanceAllowed && !itemId.isEmpty() && itemId == m_entryItemId && !m_awaited)
        requestNextItem();
    // A session being replaced is still active here, and a switch to the
    // group's next item stops one the group has already left.
    if (m_player->sessionActive() || itemId != m_entryItemId)
        return;
    if (!reachedEnd || !autoAdvanceAllowed) {
        stopFollowing();
        return;
    }
    // The next item normally follows within a round trip.
    QTimer::singleShot(kNextItemMs, this, [this, generation = m_queueGeneration] {
        if (generation == m_queueGeneration && !m_player->sessionActive())
            stopFollowing();
    });
}

void GroupPlaybackController::requestPlayItem(const QString& entryId)
{
    if (!enabled() || entryId.isEmpty())
        return;
    awaitQueue(entryId);
    requestEntry(QStringLiteral("play"), entryId);
}

QCoro::Task<void> GroupPlaybackController::publishQueue(
    QStringList itemIds, int playingIndex, qint64 startPositionTicks)
{
    const QPointer<GroupPlaybackController> self(this);
    const auto quiet = m_asking(m_account);
    const QVariantMap arguments { { QStringLiteral("action"), QStringLiteral("setQueue") },
        { QStringLiteral("itemIds"), itemIds }, { QStringLiteral("index"), playingIndex },
        { QStringLiteral("positionTicks"), QString::number(startPositionTicks) } };
    awaitQueue(itemIds.value(playingIndex));
    const quint64 press = m_press;
    try {
        co_await m_hub->call(m_account, QStringLiteral("groupSend"), arguments);
    } catch (...) {
        // The queue may be here although its reply was lost.
        if (!self || press == m_press)
            throw;
    }
}

void GroupPlaybackController::handleEvent(const QString& accountId, const QVariantMap& event)
{
    const QString type = event.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("connected")) {
        if (accountId == m_account && enabled()) {
            if (!clockJumped({}))
                beginTimeSync();
            // The server may have forgotten, or never heard, all it was told.
            m_toldIgnoreWait.sure = m_toldReady.sure = false;
            synchronize(true);
        }
        return;
    }
    if (accountId != m_account || (m_groupId.isEmpty() && type != QStringLiteral("joined")))
        return;
    if (type == QStringLiteral("joined") || type == QStringLiteral("update")) {
        // A member joins with the server's default: the group waits for it.
        if (type == QStringLiteral("joined")) {
            if (event.value(QStringLiteral("groupId")).toString() != m_groupId)
                ++m_membership;
            m_lastQueueUpdateMs = 0;
            m_ignoreWait = m_stopped = false;
            m_toldIgnoreWait.set(false, true);
        }
        applyInfo(event);
        // The server stamps this and then, for a group already playing, sends
        // the command that brings us in line. Compare against the stamp, not a
        // local estimate taken a round trip later that would discard it.
        m_joinedAtServerMs = ms(event, "at") > 0 ? ms(event, "at") : serverNowMs();
        m_toldReady.sure = false;
        synchronize(true);
    } else if (type == QStringLiteral("participants")) {
        setParticipants(event.value(QStringLiteral("participants")).toStringList());
        emit groupChanged();
    } else if (type == QStringLiteral("participantJoined") || type == QStringLiteral("participantLeft")) {
        const QString name = event.value(QStringLiteral("name")).toString();
        QStringList names = m_participants;
        if (type == QStringLiteral("participantJoined"))
            names.append(name);
        else
            names.removeAll(name);
        setParticipants(std::move(names));
        emit groupChanged();
    } else if (type == QStringLiteral("state")) {
        const bool held = heldForAnotherMember();
        applyState(event);
        // A member that is held stays so until the unpause that follows.
        if (heldForAnotherMember() != held)
            setWaitingForGroupPlayback(m_resumesAfterWait && (!held || m_player->paused()));
        if (m_groupState == QStringLiteral("Waiting") && m_groupStateReason == QStringLiteral("Unpause"))
            setWaitingForGroupPlayback(true);
        else if (m_groupState == QStringLiteral("Paused")
            && (m_groupStateReason == QStringLiteral("Ready") || m_groupStateReason == QStringLiteral("Pause"))
            && !m_unpauseRequestPending)
            setWaitingForGroupPlayback(false);
        if (m_seekResume.takeWhenReady(m_groupState, m_groupStateReason))
            requestGroupUnpause();
        emit groupChanged();
    } else if (type == QStringLiteral("queue")) {
        applyQueue(event);
    } else if (type == QStringLiteral("command")) {
        handleCommand(event);
    } else if (type == QStringLiteral("left")) {
        clearGroup();
    } else if (type == QStringLiteral("error")) {
        // It does not say to what; a press that waits for its answer has it.
        const QString message = errorMessage(event.value(QStringLiteral("code")).toString());
        if (!failPress(std::make_exception_ptr(std::runtime_error(message.toStdString()))))
            emit errorText(message);
    }
}

void GroupPlaybackController::setParticipants(QStringList names, bool initial)
{
    names.removeAll(QString());
    names.removeDuplicates();
    if (initial)
        m_membershipTimer.stop();
    else if (names != m_participants && !m_membershipTimer.isActive()) {
        m_beforeChanges = m_participants;
        m_membershipTimer.start();
    }
    m_participants = std::move(names);
}

void GroupPlaybackController::applyState(const QVariantMap& event)
{
    m_groupState = event.value(QStringLiteral("state")).toString();
    m_groupStateReason = event.value(QStringLiteral("reason")).toString();
    if (m_groupState == QStringLiteral("Playing") || m_groupStateReason == QStringLiteral("Unpause"))
        m_resumesAfterWait = true;
    else if (m_groupState == QStringLiteral("Paused") || m_groupStateReason == QStringLiteral("Pause"))
        m_resumesAfterWait = false;
}

void GroupPlaybackController::applyInfo(const QVariantMap& info)
{
    const QString id = info.value(QStringLiteral("groupId")).toString();
    if (!id.isEmpty())
        m_groupId = id;
    m_groupName = info.value(QStringLiteral("name"), tr("Watch together")).toString();
    applyState(info);
    setParticipants(info.value(QStringLiteral("participants")).toStringList(),
        info.value(QStringLiteral("type")).toString() != QStringLiteral("update"));
    if (!m_speedCorrectionActive)
        m_player->setSyncPlaybackSpeed(1.0);
    emit groupChanged();
}

void GroupPlaybackController::handleCommand(const QVariantMap& event)
{
    clockJumped({});
    const qint64 emittedAt = ms(event, "emittedAt");
    if (emittedAt > 0 && m_joinedAtServerMs > 0 && emittedAt < m_joinedAtServerMs)
        return;
    const QString command = event.value(QStringLiteral("command")).toString();
    const qint64 serverTimeMs = ms(event, "at");
    const qint64 positionTicks = std::max<qint64>(0, event.value(QStringLiteral("positionTicks")).toLongLong());
    const QString entryId = event.value(QStringLiteral("entryId")).toString();
    if (!entryId.isEmpty() && !m_entryId.isEmpty() && entryId != m_entryId)
        return;
    if (m_waitingForClock && command != QStringLiteral("stop")) {
        m_deferredCommand = event;
        return;
    }
    m_deferredCommand.clear();
    if (playsAlone()) {
        // A press may still be refused. Keep the place to rejoin without
        // moving the film that is still on screen.
        if (m_passedOver
            && (command == QStringLiteral("pause") || command == QStringLiteral("seek")
                || command == QStringLiteral("unpause"))
            && (emittedAt <= 0 || emittedAt >= m_lastQueueUpdateMs)) {
            m_commandTimer.stop();
            m_commandDue = false;
            m_scheduledCommand.clear();
            m_lastQueue.insert(QStringLiteral("positionTicks"), positionTicks);
        }
        return;
    }
    m_scheduledEntryId = entryId;
    const QString key = QStringLiteral("%1|%2|%3|%4").arg(command).arg(serverTimeMs).arg(positionTicks).arg(m_entryId);
    if (key == m_lastCommandKey && m_commandTimer.isActive())
        return;
    m_lastCommandKey = key;
    m_scheduledCommand = command;
    m_scheduledPositionTicks = positionTicks;
    m_scheduledServerTimeMs = serverTimeMs;
    m_commandDue = false;
    m_commandTimer.stop();
    // A paused seek may only end with the command that resumes the film.
    if (m_bufferingDebounceTimer.isActive())
        m_bufferingDebounceTimer.start();
    if (command == QStringLiteral("unpause"))
        setWaitingForGroupPlayback(true);
    const qint64 localNowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 delayMs = serverTimeMs <= 0 ? 0
        : m_clock.ready()                    ? m_clock.localDelayUntil(serverTimeMs, localNowMs)
                                             : std::max<qint64>(0, serverTimeMs - localNowMs);
    m_commandTimer.start(static_cast<int>(std::min<qint64>(delayMs, std::numeric_limits<int>::max())));
}

void GroupPlaybackController::applyQueue(const QVariantMap& event)
{
    const qint64 updatedAt = ms(event, "at");
    if (updatedAt > 0 && updatedAt < m_lastQueueUpdateMs)
        return;
    m_lastQueueUpdateMs = std::max(m_lastQueueUpdateMs, updatedAt);
    // Every queue update carries the group's policy, even an empty queue.
    const QString repeatMode = event.value(QStringLiteral("repeatMode")).toString();
    const bool shuffled = event.value(QStringLiteral("shuffled"), m_shuffled).toBool();
    if ((repeatModeName(repeatMode) && repeatMode != m_repeatMode) || shuffled != m_shuffled) {
        if (repeatModeName(repeatMode))
            m_repeatMode = repeatMode;
        m_shuffled = shuffled;
        emit groupChanged();
    }
    const QVariantList entries = event.value(QStringLiteral("items")).toList();
    const int playingIndex = event.value(QStringLiteral("index"), -1).toInt();
    if (entries.isEmpty() || playingIndex < 0 || playingIndex >= entries.size())
        return;
    QStringList itemIds;
    QStringList entryIds;
    for (const QVariant& value : entries) {
        const QVariantMap entry = value.toMap();
        itemIds.append(m_hub->scoped(m_account, entry.value(QStringLiteral("itemId")).toString()));
        entryIds.append(entry.value(QStringLiteral("entryId")).toString());
    }
    if (itemIds.contains(QString()))
        return;

    const QString before = std::exchange(m_entryId, entryIds.at(playingIndex));
    const bool sameEntry = m_entryId == before;
    if (!sameEntry)
        clearPendingSeeks();
    const QString selectedItemId = itemIds.at(playingIndex);
    m_entryItemId = selectedItemId;
    m_queueEntryIds = entryIds;
    m_lastQueue = event;
    // Whoever asked for what the group had is told by whatever it has now.
    const bool asked = m_awaited && !m_awaited->isEmpty()
        && (*m_awaited == m_entryId || *m_awaited == m_entryItemId || *m_awaited == before);
    if (m_awaited ? !asked : declined()) {
        m_passedOver = m_awaited.has_value();
        if (!sameEntry)
            unfollow();
        else if (m_entryOnScreen)
            m_lastQueue.remove(QStringLiteral("reason")); // it plays on, not again
        return;
    }
    m_awaited.reset();
    ++m_press;
    m_passedOver = false;
    m_declined.clear();
    const quint64 generation = ++m_queueGeneration;
    m_queueHandoff.observeQueueUpdate();
    const qint64 requestedTicks = event.value(QStringLiteral("positionTicks")).toLongLong();
    m_startTicks = std::max<qint64>(0, requestedTicks);
    // Whoever changes the queue is waited for again, and has to say anew
    // whether it is ready.
    m_stopped = false;
    m_toldReady.set({}, false);

    // A long queue can take seconds to fill in; start the selected item
    // first, since reporting ready does not wait for the rest.
    const auto hydrate
        = [this, self = QPointer<GroupPlaybackController>(this), generation, itemIds, entryIds, playingIndex] {
              Async::runScoped(
                  this, m_hub->fetchItemsByIds(itemIds),
                  [this, self, generation, itemIds, entryIds, playingIndex, quiet = m_asking(m_account)](
                      const std::vector<MovieItem>& fetched) {
                      if (generation != m_queueGeneration)
                          return;
                      std::vector<MovieItem> ordered;
                      int resolvedIndex = -1;
                      QHash<QString, const MovieItem *> itemsById;
                      itemsById.reserve(static_cast<qsizetype>(fetched.size()));
                      for (const MovieItem& item : fetched) {
                          if (!itemsById.contains(item.id))
                              itemsById.insert(item.id, &item);
                      }
                      for (int i = 0; i < itemIds.size(); ++i) {
                          const auto found = itemsById.constFind(itemIds.at(i));
                          if (found == itemsById.cend())
                              continue;
                          MovieItem item = **found;
                          item.playlistItemId = entryIds.at(i);
                          if (i == playingIndex)
                              resolvedIndex = static_cast<int>(ordered.size());
                          ordered.push_back(std::move(item));
                      }
                      // Usually the echo of an edit made here: rebuilding would tear
                      // down every row the queue panel is showing.
                      if (m_playQueue->matchesQueue(ordered, resolvedIndex))
                          return;
                      m_playQueue->setShuffled(false);
                      if (!self || generation != m_queueGeneration)
                          return;
                      if (resolvedIndex >= 0)
                          m_playQueue->playNow(ordered, resolvedIndex);
                  },
                  [](const std::exception_ptr&) {}, "group queue");
          };

    // NextItem, PreviousItem and SetCurrentItem start the selected entry from
    // the beginning even when it is the item playing here (repeat one).
    const QString reason = event.value(QStringLiteral("reason")).toString();
    const bool restart = m_queueLoading || reason == QStringLiteral("NextItem")
        || reason == QStringLiteral("PreviousItem") || reason == QStringLiteral("SetCurrentItem");
    if (m_queueLoading && !sameEntry)
        emit queueLoadOvertaken();
    // The queue may name it long before it plays: a Play from here has set it.
    if (!restart && m_player->sessionActive() && m_player->playbackItemId() == selectedItemId) {
        m_queueLoading = false;
        m_entryOnScreen = true;
        hydrate();
        synchronize(true);
        sendPendingUnpause();
        emit queuePlaysHere();
        return;
    }
    clearPendingSeeks();
    m_queueLoading = true;
    m_entryOnScreen = false;
    m_suppressSeekBufferingUntilMs = 0;
    m_resumesAfterWait = true;
    synchronize();
    setWaitingForGroupPlayback(true);
    Async::runScoped(
        this, m_hub->fetchItemLookup({ selectedItemId }),
        [this, self = QPointer<GroupPlaybackController>(this), generation, selectedItemId, entry = m_entryId,
            requestedTicks, hydrate, quiet = m_asking(m_account)](const SourceHub::ItemLookup& lookup) {
            if (generation != m_queueGeneration)
                return;
            m_queueLoading = false;
            const auto& fetched = lookup.items;
            const auto selected = std::find_if(
                fetched.cbegin(), fetched.cend(), [&](const MovieItem& item) { return item.id == selectedItemId; });
            MovieItem item = selected == fetched.cend() ? MovieItem {} : *selected;
            item.playlistItemId = entry;
            m_playQueue->setShuffled(false);
            if (!self || generation != m_queueGeneration)
                return;
            const bool queued = !item.id.isEmpty() && m_playQueue->playNow(item);
            if (!self || generation != m_queueGeneration)
                return;
            if (!queued) {
                dropOut(selectedItemId,
                    lookup.failure ? lookup.failure : std::make_exception_ptr(std::runtime_error("item_not_found")));
                return;
            }
            m_waitingForPlaybackStart = true;
            m_replacingSession = m_player->sessionActive() && m_player->fileLoaded();
            emit queuePlaybackRequested(requestedTicks);
            if (!self || generation != m_queueGeneration)
                return;
            hydrate();
        },
        [this, generation, selectedItemId](const std::exception_ptr& error) {
            if (generation != m_queueGeneration)
                return;
            m_queueLoading = false;
            dropOut(selectedItemId, error);
        },
        "group item");
}

void GroupPlaybackController::clearGroup()
{
    ++m_membership;
    m_entryOnScreen = true;
    forgetPlayback();
    ++m_clockGeneration;
    m_waitingForClock = false;
    m_timeSyncTimer.stop();
    m_correctionTimer.stop();
    m_player->clearSyncPlaybackSpeed();
    m_account.clear();
    m_groupId.clear();
    m_groupName.clear();
    m_groupState.clear();
    m_groupStateReason.clear();
    m_membershipTimer.stop();
    m_beforeChanges.clear();
    m_participants.clear();
    m_entryId.clear();
    m_entryItemId.clear();
    m_queueEntryIds.clear();
    m_declined.clear();
    m_lastQueueUpdateMs = 0;
    m_repeatMode = QStringLiteral("RepeatNone");
    m_shuffled = false;
    m_ignoreWait = m_stopped = m_toldStalled = false;
    m_toldIgnoreWait.set(false, true);
    m_toldReady.set({}, false);
    m_resumesAfterWait = true;
    m_tellAgainTimer.stop();
    m_tellAgainMs = kTellAgainMs;
    m_joinedAtServerMs = 0;
    synchronize();
    setWaitingForGroupPlayback(false);
    setPlaybackDiff(0, false);
    setSyncMethod(QStringLiteral("None"));
    emit groupChanged();
}

void GroupPlaybackController::executeScheduledCommand()
{
    const ClockSample now;
    if (m_scheduledCommand.isEmpty() || clockJumped(now) || playsAlone())
        return;
    if (m_scheduledCommand != QStringLiteral("stop")
        && (m_queueLoading || m_waitingForPlaybackStart || !m_player->sessionActive())) {
        m_commandDue = true;
        return;
    }
    if (!m_scheduledEntryId.isEmpty() && !m_entryId.isEmpty() && m_scheduledEntryId != m_entryId) {
        m_commandDue = false;
        return;
    }
    m_commandDue = false;
    m_suppressSeekBufferingUntilMs = 0;
    const QString command = m_scheduledCommand;
    qint64 positionTicks = m_scheduledPositionTicks;
    if (command == QStringLiteral("unpause") && m_scheduledServerTimeMs > 0)
        positionTicks = m_clock.estimatePositionTicks(positionTicks, m_scheduledServerTimeMs, now.wall);
    const double targetSeconds = static_cast<double>(positionTicks) / kTicksPerSecond;
    const double positionDelta = std::abs(m_player->positionSeconds() - targetSeconds);

    if (command == QStringLiteral("pause")) {
        m_seekResume.cancel();
        finishSpeedCorrection();
        m_unpauseRequestPending = false;
        setWaitingForGroupPlayback(heldForAnotherMember());
        m_player->setPaused(true);
        if (positionDelta > 0.1)
            m_player->keepInStep(targetSeconds);
    } else if (command == QStringLiteral("unpause")) {
        finishSpeedCorrection();
        m_unpauseRequestPending = false;
        setWaitingForGroupPlayback(false);
        if (std::exchange(m_pauseUntold, false)) {
            // The end of a wait, not somebody pressing play: the server has
            // not heard of the pause asked for here meanwhile.
            send(QStringLiteral("pause"), {}, report("Pause"));
            return;
        }
        m_syncCorrectionAttempts = 0;
        // Re-enable correction half a threshold after unpausing, so drift
        // accumulated while the player spins up is not "corrected".
        m_lastCorrectionAtMs = QDateTime::currentMSecsSinceEpoch();
        setPlaybackDiff(0, false);
        setSyncMethod(QStringLiteral("None"));
        if (positionDelta * 1'000.0 > kMinDelaySkipToSyncMs && !m_player->seeking()) {
            m_suppressSeekBufferingUntilMs = QDateTime::currentMSecsSinceEpoch() + kInternalSeekBufferingSuppressionMs;
            m_player->keepInStep(targetSeconds);
        }
        m_player->setPaused(false);
    } else if (command == QStringLiteral("seek")) {
        finishSpeedCorrection();
        m_player->setPaused(true);
        m_player->seek(targetSeconds);
        const auto echo = m_pendingSeeks.indexOf(positionTicks);
        if (echo < 0 || echo == m_pendingSeeks.size() - 1)
            clearPendingSeeks();
        else
            m_pendingSeeks.remove(0, echo + 1);
        // The server waits for everybody after a seek.
        m_toldReady.sure = false;
        tellAgainIn(250);
    } else if (command == QStringLiteral("stop")) {
        m_seekResume.cancel();
        finishSpeedCorrection();
        m_unpauseRequestPending = false;
        setWaitingForGroupPlayback(false);
        setPlaybackDiff(0, false);
        setSyncMethod(QStringLiteral("None"));
        clearPendingSeeks();
        // The group itself stops, so nobody waits; it waits for this member
        // again when it starts the next film.
        const QScopedValueRollback stopping(m_groupStopping, true);
        m_player->stopWithReason(QStringLiteral("group-stop"), true);
    }
}

bool GroupPlaybackController::clockJumped(ClockSample now)
{
    // Some steady clocks count sleep, others stop. Never extrapolate a
    // pre-sleep unpause through either kind of gap or a wall clock change.
    if (!m_correctionTimer.isActive() || !now.gapSince(std::exchange(m_lastTick, now), 5000))
        return false;
    clearCommand();
    m_suppressSeekBufferingUntilMs = m_lastCorrectionAtMs = 0;
    m_syncCorrectionAttempts = 0;
    m_waitingForClock = true;
    finishSpeedCorrection();
    setSyncMethod(QStringLiteral("None"));
    setPlaybackDiff(0, false);
    beginTimeSync();
    emit clockChanged();
    return true;
}

void GroupPlaybackController::correctPlaybackDrift(ClockSample now)
{
    if (clockJumped(now))
        return;
    const auto nowMs = now.wall;
    if (!enabled() || !m_player->sessionActive() || m_scheduledCommand != QStringLiteral("unpause")
        || m_scheduledServerTimeMs <= 0 || m_player->paused() || m_player->buffering() || m_player->seeking()) {
        setPlaybackDiff(0, false);
        if (m_speedCorrectionActive)
            finishSpeedCorrection();
        return;
    }
    const qint64 expectedTicks
        = m_clock.estimatePositionTicks(m_scheduledPositionTicks, m_scheduledServerTimeMs, nowMs);
    const qint64 actualTicks = playbackPositionTicks(m_player->estimatedPositionSeconds());
    const qint64 signedDiffTicks = expectedTicks - actualTicks;
    setPlaybackDiff(signedDiffTicks, true);
    const GroupCorrection correction
        = GroupDriftPolicy::evaluate(static_cast<double>(signedDiffTicks) / kTicksPerMillisecond);
    if (correction.method == GroupCorrection::Method::None) {
        m_syncCorrectionAttempts = 0;
        if (!m_speedCorrectionActive)
            setSyncMethod(QStringLiteral("None"));
        return;
    }
    if (m_speedCorrectionActive) {
        // A large jump should not wait for gentle rate correction to finish.
        if (correction.method == GroupCorrection::Method::Speed)
            return;
        finishSpeedCorrection();
    }
    if (nowMs - m_lastCorrectionAtMs < kSyncCooldownMs)
        return;
    m_lastCorrectionAtMs = nowMs;
    ++m_syncCorrectionAttempts;
    if (correction.method == GroupCorrection::Method::Speed) {
        m_speedCorrectionActive = true;
        m_player->setSyncPlaybackSpeed(correction.speed);
        setSyncMethod(tr("Speed ×%1").arg(correction.speed, 0, 'f', 2));
        m_speedCorrectionTimer.start(correction.durationMs);
        return;
    }
    setSyncMethod(tr("Skip (%1)").arg(m_syncCorrectionAttempts));
    m_suppressSeekBufferingUntilMs = nowMs + kInternalSeekBufferingSuppressionMs;
    m_player->keepInStep(static_cast<double>(expectedTicks) / kTicksPerSecond);
}

void GroupPlaybackController::finishSpeedCorrection()
{
    m_speedCorrectionTimer.stop();
    if (enabled())
        m_player->setSyncPlaybackSpeed(1.0);
    if (!m_speedCorrectionActive)
        return;
    m_speedCorrectionActive = false;
    setSyncMethod(QStringLiteral("None"));
}

void GroupPlaybackController::handlePlayerStateChanged()
{
    const bool loaded = m_player->sessionActive() && m_player->fileLoaded();
    // The film before this one may play until the new one takes its place.
    m_replacingSession = m_replacingSession && loaded;
    if (loaded && !m_replacingSession && std::exchange(m_waitingForPlaybackStart, false)) {
        m_entryOnScreen = true;
        if (m_commandDue)
            executeScheduledCommand();
    }
    if (m_player->sessionActive()
        && (m_entryOnScreen || (m_player->playbackItemId() == m_entryItemId && !declined()))) {
        m_entryOnScreen = m_entryOnScreen || m_stopped;
        m_stopped = false;
    }
    if (m_groupState == QStringLiteral("Waiting") && m_groupStateReason == QStringLiteral("Buffer")
        && m_player->paused() && !m_unpauseRequestPending)
        setWaitingForGroupPlayback(heldForAnotherMember());
    synchronize();
    sendPendingUnpause();
}

bool GroupPlaybackController::heldForAnotherMember() const
{
    return m_groupState == QStringLiteral("Waiting") && m_groupStateReason == QStringLiteral("Buffer")
        && m_resumesAfterWait && !m_player->buffering() && !m_player->seeking();
}

void GroupPlaybackController::sendPendingUnpause()
{
    if (!enabled()
        || !m_queueHandoff.canSend(
            m_queueLoading, m_waitingForPlaybackStart, m_player->sessionActive(), m_player->fileLoaded()))
        return;
    m_queueHandoff.cancel();
    requestGroupUnpause();
}

void GroupPlaybackController::requestGroupUnpause()
{
    if (!enabled() || m_unpauseRequestPending)
        return;

    const QPointer<GroupPlaybackController> self(this);
    const quint64 generation = m_playbackCancellationGeneration;
    m_unpauseRequestPending = true;
    m_pauseUntold = false;
    setWaitingForGroupPlayback(true);
    if (!self || generation != m_playbackCancellationGeneration || !m_unpauseRequestPending)
        return;
    send(QStringLiteral("unpause"), {}, [this, generation](const std::exception_ptr& error) {
        if (!error || generation != m_playbackCancellationGeneration)
            return;
        m_unpauseRequestPending = false;
        setWaitingForGroupPlayback(false);
        emit errorText(exceptionMessage(error));
    });
}

void GroupPlaybackController::setWaitingForGroupPlayback(bool waiting)
{
    waiting = waiting && (m_awaited || !playsAlone());
    if (m_waitingForGroupPlayback != waiting) {
        m_waitingForGroupPlayback = waiting;
        emit syncStatusChanged();
    }
}

void GroupPlaybackController::setPlaybackDiff(qint64 diffTicks, bool valid)
{
    const double diffMs = valid ? static_cast<double>(diffTicks) / kTicksPerMillisecond : 0.0;
    if (m_playbackDiffValid == valid && (!valid || qFuzzyCompare(m_playbackDiffMs, diffMs)))
        return;
    m_playbackDiffValid = valid;
    m_playbackDiffMs = diffMs;
    emit syncStatusChanged();
}

void GroupPlaybackController::setSyncMethod(const QString& method)
{
    if (m_syncMethod != method) {
        m_syncMethod = method;
        emit syncStatusChanged();
    }
}

void GroupPlaybackController::beginTimeSync()
{
    ++m_clockGeneration;
    m_timeSyncInFlight = false;
    m_lastTick = {};
    m_timeSyncTimer.stop();
    m_clock.reset();
    m_greedyTimeSyncRemaining = 3;
    m_correctionTimer.start();
    requestTimeSync();
}

void GroupPlaybackController::requestTimeSync()
{
    if (m_account.isEmpty() || m_timeSyncInFlight)
        return;
    m_timeSyncInFlight = true;
    const qint64 sentMs = QDateTime::currentMSecsSinceEpoch();
    Async::runScoped(
        this, m_hub->call(m_account, QStringLiteral("clock")),
        [this, sentMs, generation = m_clockGeneration](QVariantMap response) {
            const ClockSample now;
            if (generation != m_clockGeneration || clockJumped(now))
                return;
            m_timeSyncInFlight = false;
            const qint64 receivedMs = now.wall;
            const qint64 serverReceived = ms(response, "received");
            const qint64 serverSent = ms(response, "sent");
            if (serverReceived > 0 && serverSent > 0) {
                m_clock.addMeasurement({ sentMs, serverReceived, serverSent, receivedMs });
                if (std::exchange(m_waitingForClock, false)) {
                    m_toldReady.sure = false;
                    synchronize(true);
                    if (!m_deferredCommand.isEmpty())
                        handleCommand(std::exchange(m_deferredCommand, {}));
                }
                emit clockChanged();
                const double ping = std::round(m_clock.pingMs());
                const auto pingMs = ping >= 0x1p63 ? std::numeric_limits<qint64>::max() : qint64(ping);
                send(QStringLiteral("ping"), { { QStringLiteral("ms"), pingMs } });
            }
            const int interval = m_greedyTimeSyncRemaining > 0 ? kGreedyTimeSyncIntervalMs : kSteadyTimeSyncIntervalMs;
            m_greedyTimeSyncRemaining = std::max(0, m_greedyTimeSyncRemaining - 1);
            if (enabled())
                m_timeSyncTimer.start(m_waitingForClock ? kWakeRetryMs : interval);
        },
        [this, generation = m_clockGeneration](const std::exception_ptr&) {
            if (generation != m_clockGeneration)
                return;
            m_timeSyncInFlight = false;
            if (enabled())
                m_timeSyncTimer.start(m_waitingForClock ? kWakeRetryMs : kSteadyTimeSyncIntervalMs);
        },
        "group clock");
}

} // namespace Spool
