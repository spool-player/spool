#include "GroupPlaybackController.h"

#include "../common/AsyncTask.h"
#include "../player/PlayQueueController.h"
#include "../player/PlayerController.h"
#include "../provider/SourceHub.h"

#include <QDateTime>
#include <QDebug>
#include <QHash>
#include <QPointer>

#include <algorithm>
#include <cmath>
#include <limits>

namespace Spool {

namespace {
    bool repeatModeName(const QString& mode)
    {
        return mode == QStringLiteral("RepeatNone") || mode == QStringLiteral("RepeatAll")
            || mode == QStringLiteral("RepeatOne");
    }
    constexpr int kGreedyTimeSyncIntervalMs = 1'000;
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
    constexpr qint64 kTicksPerSecond = 10'000'000;
    constexpr qint64 kTicksPerMillisecond = 10'000;

    qint64 ms(const QVariantMap& event, const char *key)
    {
        return event.value(QLatin1String(key)).toLongLong();
    }

    QString errorMessage(const QString& code)
    {
        static const QHash<QString, QString> messages {
            { QStringLiteral("group_missing"), QStringLiteral("That group no longer exists.") },
            { QStringLiteral("access_denied"), QStringLiteral("This account can't play what the group is watching.") },
            { QStringLiteral("create_denied"), QStringLiteral("The server didn't allow creating a group.") },
            { QStringLiteral("join_denied"), QStringLiteral("The server didn't allow joining that group.") },
            { QStringLiteral("disabled"), QStringLiteral("Watching together is turned off on this server.") },
        };
        return messages.value(code, QStringLiteral("Watch together: %1").arg(code));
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
{
    m_timeSyncTimer.setSingleShot(true);
    m_commandTimer.setSingleShot(true);
    // mpv's seeking flag is often a short transition, not starvation; wait
    // a second before telling the group this client is buffering.
    m_bufferingDebounceTimer.setSingleShot(true);
    m_bufferingDebounceTimer.setInterval(1'000);
    m_speedCorrectionTimer.setSingleShot(true);
    m_correctionTimer.setInterval(1'000);
    connect(&m_timeSyncTimer, &QTimer::timeout, this, &GroupPlaybackController::requestTimeSync);
    connect(&m_commandTimer, &QTimer::timeout, this, &GroupPlaybackController::executeScheduledCommand);
    connect(&m_correctionTimer, &QTimer::timeout, this,
        [this] { correctPlaybackDrift(QDateTime::currentMSecsSinceEpoch()); });
    connect(&m_speedCorrectionTimer, &QTimer::timeout, this, &GroupPlaybackController::finishSpeedCorrection);
    connect(&m_bufferingDebounceTimer, &QTimer::timeout, this, [this] { sendPlayerBufferingState(true); });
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

void GroupPlaybackController::send(const QString& action, QVariantMap arguments, const char *failure)
{
    if (m_account.isEmpty())
        return;
    arguments.insert(QStringLiteral("action"), action);
    Async::runScoped(
        this, m_hub->call(m_account, QStringLiteral("groupSend"), arguments), [](QVariantMap) {},
        [this, failure](const std::exception_ptr& error) {
            if (failure)
                emit errorText(QStringLiteral("%1: %2").arg(QLatin1String(failure), exceptionMessage(error)));
        },
        "group request");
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
            sendPlayerBufferingState(true);
        },
        [this, account](const std::exception_ptr& error) {
            if (m_account != account)
                return;
            if (m_groupId.isEmpty())
                m_account.clear();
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
    const quint64 generation = ++m_queueGeneration;
    ++m_playbackCancellationGeneration;
    for (const auto& sent : std::as_const(m_sentQueues))
        sent->wanted = false;
    m_queueLoading = false;
    m_waitingForPlaybackStart = false;
    m_queueHandoff.cancel();
    m_seekResume.cancel();
    m_unpauseRequestPending = false;
    m_commandTimer.stop();
    m_commandDue = false;
    m_lastCommandKey.clear();
    m_scheduledCommand.clear();
    m_scheduledEntryId.clear();
    m_scheduledPositionTicks = 0;
    m_scheduledServerTimeMs = 0;
    m_bufferingDebounceTimer.stop();
    m_playerStateKnown = false;
    m_suppressSeekBufferingUntilMs = 0;
    m_speedCorrectionTimer.stop();
    const bool wasCorrectingSpeed = m_speedCorrectionActive;
    m_speedCorrectionActive = false;
    m_syncCorrectionAttempts = 0;
    m_lastCorrectionAtMs = 0;

    // Clear the complete stopped state before notifying observers: a status
    // listener may immediately request another group item.
    const bool statusChanged
        = m_waitingForGroupPlayback || m_playbackDiffValid || m_syncMethod != QStringLiteral("None");
    m_waitingForGroupPlayback = false;
    m_playbackDiffValid = false;
    m_playbackDiffMs = 0.0;
    m_syncMethod = QStringLiteral("None");
    if (wasCorrectingSpeed && m_player)
        m_player->clearSyncPlaybackSpeed();
    if (self && generation == m_queueGeneration && statusChanged)
        emit syncStatusChanged();
}

void GroupPlaybackController::withdrawSentPlays()
{
    for (const auto& sent : std::as_const(m_sentQueues))
        sent->wanted = false;
    if (!m_queueLoading)
        return;
    ++m_queueGeneration;
    m_queueLoading = false;
    m_queueHandoff.cancel();
    setWaitingForGroupPlayback(false);
}

void GroupPlaybackController::requestTogglePause()
{
    if (!enabled() || !m_player->sessionActive())
        return;
    if (m_player->paused()) {
        requestGroupUnpause();
    } else {
        // Pause here at once; the group's command then settles the position.
        m_player->setPaused(true);
        send(QStringLiteral("pause"), {}, "Pause");
    }
}

void GroupPlaybackController::requestSeek(double positionSeconds)
{
    if (!enabled() || !std::isfinite(positionSeconds))
        return;
    if (m_account.isEmpty())
        return;
    m_seekResume.arm(!m_player->paused());
    const quint64 generation = m_playbackCancellationGeneration;
    QVariantMap arguments { { QStringLiteral("action"), QStringLiteral("seek") },
        { QStringLiteral("positionTicks"), QString::number(playbackPositionTicks(positionSeconds)) } };
    Async::runScoped(
        this, m_hub->call(m_account, QStringLiteral("groupSend"), arguments), [](QVariantMap) {},
        [this, generation](const std::exception_ptr& error) {
            if (generation != m_playbackCancellationGeneration)
                return;
            m_seekResume.cancel();
            emit errorText(QStringLiteral("Seek: %1").arg(exceptionMessage(error)));
        },
        "group seek");
}

void GroupPlaybackController::requestRelativeSeek(double deltaSeconds)
{
    requestSeek(m_player->positionSeconds() + deltaSeconds);
}

void GroupPlaybackController::requestNextItem()
{
    requestStep(QStringLiteral("next"));
}

void GroupPlaybackController::requestPreviousItem()
{
    requestStep(QStringLiteral("previous"));
}

void GroupPlaybackController::requestStep(const QString& action)
{
    if (!enabled() || m_entryId.isEmpty())
        return;
    const QVariantMap arguments { { QStringLiteral("action"), action }, { QStringLiteral("entryId"), m_entryId } };
    // Without items it only says who is out: nothing answers to it.
    const auto sent = addSentQueue({}, {});
    Async::runScoped(
        this, m_hub->call(m_account, QStringLiteral("groupSend"), arguments),
        [this, sent](QVariantMap) { m_sentQueues.removeOne(sent); },
        [this, sent](const std::exception_ptr& error) {
            if (m_sentQueues.removeOne(sent) && sent->wanted)
                emit queueItemFailed({}, error);
        },
        "group step");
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

void GroupPlaybackController::requestQueueItems(const QStringList& itemIds, bool queueNext)
{
    if (enabled() && !itemIds.isEmpty())
        send(
            QStringLiteral("queue"), { { QStringLiteral("itemIds"), itemIds }, { QStringLiteral("next"), queueNext } });
}

void GroupPlaybackController::requestRepeatMode(const QString& mode)
{
    if (enabled() && repeatModeName(mode))
        send(QStringLiteral("repeat"), { { QStringLiteral("mode"), mode } }, "Repeat");
}

void GroupPlaybackController::requestShuffle(bool shuffled)
{
    if (enabled())
        send(QStringLiteral("shuffle"), { { QStringLiteral("value"), shuffled } }, "Shuffle");
}

void GroupPlaybackController::setIgnoreWait(bool ignore)
{
    if (!enabled() || m_account.isEmpty() || ignore == m_ignoreWait)
        return;
    m_ignoreWait = ignore;
    emit groupChanged();
    const QString groupId = m_groupId;
    Async::runScoped(
        this,
        m_hub->call(m_account, QStringLiteral("groupSend"),
            { { QStringLiteral("action"), QStringLiteral("ignoreWait") }, { QStringLiteral("value"), ignore } }),
        [](QVariantMap) {},
        [this, groupId, ignore](const std::exception_ptr& error) {
            if (groupId != m_groupId || m_ignoreWait != ignore)
                return;
            m_ignoreWait = !ignore;
            emit groupChanged();
            emit errorText(QStringLiteral("Don't wait for me: %1").arg(exceptionMessage(error)));
        },
        "group ignore wait");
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
    if (reachedEnd && autoAdvanceAllowed && !itemId.isEmpty() && itemId == m_entryItemId
        && (!m_stepsAtEnd || m_stepsAtEnd()))
        requestNextItem();
}

std::shared_ptr<void> GroupPlaybackController::lookingUp()
{
    auto lookup = m_lookups.lock();
    if (!lookup)
        m_lookups = lookup = std::make_shared<char>();
    return lookup;
}

void GroupPlaybackController::requestPlayItem(const QString& entryId)
{
    if (!enabled() || entryId.isEmpty())
        return;
    const QString itemId = m_queueItemIds.value(m_queueEntryIds.indexOf(entryId));
    auto itemIds = m_queueItemIds;
    itemIds.sort();
    // The group answers a second press of the same row no second time.
    const auto pressed = std::ranges::find_if(
        m_sentQueues, [&](const auto& sent) { return sent->playingItemId == itemId && sent->itemIds == itemIds; });
    if (pressed != m_sentQueues.end()) {
        (*pressed)->wanted = true;
        return;
    }
    const auto sent = addSentQueue(m_queueItemIds, itemId);
    const QVariantMap arguments { { QStringLiteral("action"), QStringLiteral("play") },
        { QStringLiteral("entryId"), entryId } };
    Async::runScoped(
        this, m_hub->call(m_account, QStringLiteral("groupSend"), arguments), [](QVariantMap) {},
        [this, sent](const std::exception_ptr& error) {
            if (m_sentQueues.removeOne(sent) && sent->wanted)
                emit queueItemFailed(sent->playingItemId, error);
        },
        "group row");
}

QCoro::Task<void> GroupPlaybackController::publishQueue(
    QStringList itemIds, int playingIndex, qint64 startPositionTicks)
{
    const QPointer<GroupPlaybackController> self(this);
    const auto sent = addSentQueue(itemIds, itemIds.value(playingIndex));
    const QVariantMap arguments { { QStringLiteral("action"), QStringLiteral("setQueue") },
        { QStringLiteral("itemIds"), itemIds }, { QStringLiteral("index"), playingIndex },
        { QStringLiteral("positionTicks"), QString::number(startPositionTicks) } };
    try {
        co_await m_hub->call(m_account, QStringLiteral("groupSend"), arguments);
    } catch (...) {
        // Refused, so there is no answer to come.
        if (self)
            m_sentQueues.removeOne(sent);
        throw;
    }
}

std::shared_ptr<GroupPlaybackController::SentQueue> GroupPlaybackController::addSentQueue(
    QStringList itemIds, const QString& playingItemId)
{
    itemIds.sort();
    const auto sent = std::make_shared<SentQueue>(SentQueue { playingItemId, std::move(itemIds) });
    m_sentQueues.append(sent);
    QTimer::singleShot(m_answerWaitMs, this, [this, late = std::weak_ptr(sent)] {
        const auto unanswered = late.lock();
        if (unanswered && m_sentQueues.removeOne(unanswered) && unanswered->wanted)
            emit playUnanswered();
    });
    return sent;
}

std::shared_ptr<GroupPlaybackController::SentQueue> GroupPlaybackController::takeSentQueue(
    QStringList itemIds, int playingIndex)
{
    const QString playing = itemIds.value(playingIndex);
    itemIds.sort();
    const auto found = std::ranges::find_if(
        m_sentQueues, [&](const auto& sent) { return sent->playingItemId == playing && sent->itemIds == itemIds; });
    return found == m_sentQueues.end() ? nullptr : m_sentQueues.takeAt(found - m_sentQueues.begin());
}

void GroupPlaybackController::handleEvent(const QString& accountId, const QVariantMap& event)
{
    const QString type = event.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("connected")) {
        if (accountId == m_account && enabled())
            beginTimeSync();
        return;
    }
    if (accountId != m_account || (m_groupId.isEmpty() && type != QStringLiteral("joined")))
        return;
    if (type == QStringLiteral("joined") || type == QStringLiteral("update")) {
        // A member joins with the server's default: the group waits for it.
        if (type == QStringLiteral("joined"))
            m_ignoreWait = false;
        applyInfo(event);
        // The server stamps this and then, for a group already playing, sends
        // the command that brings us in line. Compare against the stamp, not a
        // local estimate taken a round trip later that would discard it.
        m_joinedAtServerMs = ms(event, "at") > 0 ? ms(event, "at") : serverNowMs();
        sendPlayerBufferingState(true);
    } else if (type == QStringLiteral("participants")) {
        m_participants = event.value(QStringLiteral("participants")).toStringList();
        emit groupChanged();
    } else if (type == QStringLiteral("participantJoined") || type == QStringLiteral("participantLeft")) {
        const QString name = event.value(QStringLiteral("name")).toString();
        m_participants.removeAll(name);
        if (type == QStringLiteral("participantJoined") && !name.isEmpty())
            m_participants.append(name);
        emit groupChanged();
    } else if (type == QStringLiteral("state")) {
        m_groupState = event.value(QStringLiteral("state")).toString();
        m_groupStateReason = event.value(QStringLiteral("reason")).toString();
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
        emit errorText(errorMessage(event.value(QStringLiteral("code")).toString()));
    }
}

void GroupPlaybackController::applyInfo(const QVariantMap& info)
{
    const QString id = info.value(QStringLiteral("groupId")).toString();
    if (!id.isEmpty())
        m_groupId = id;
    m_groupName = info.value(QStringLiteral("name"), QStringLiteral("Watch together")).toString();
    m_groupState = info.value(QStringLiteral("state")).toString();
    m_groupStateReason = info.value(QStringLiteral("reason")).toString();
    m_participants = info.value(QStringLiteral("participants")).toStringList();
    if (!m_speedCorrectionActive)
        m_player->setSyncPlaybackSpeed(1.0);
    emit groupChanged();
}

void GroupPlaybackController::handleCommand(const QVariantMap& event)
{
    const qint64 emittedAt = ms(event, "emittedAt");
    if (emittedAt > 0 && m_joinedAtServerMs > 0 && emittedAt < m_joinedAtServerMs)
        return;
    const QString command = event.value(QStringLiteral("command")).toString();
    const qint64 serverTimeMs = ms(event, "at");
    const qint64 positionTicks = std::max<qint64>(0, event.value(QStringLiteral("positionTicks")).toLongLong());
    const QString entryId = event.value(QStringLiteral("entryId")).toString();
    if (!entryId.isEmpty() && !m_entryId.isEmpty() && entryId != m_entryId)
        return;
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
    m_bufferingDebounceTimer.stop();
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
    const QVariantList entries = event.value(QStringLiteral("items")).toList();
    const int playingIndex = event.value(QStringLiteral("index"), -1).toInt();
    QStringList itemIds;
    QStringList entryIds;
    for (const QVariant& value : entries) {
        const QVariantMap entry = value.toMap();
        itemIds.append(m_hub->scoped(m_account, entry.value(QStringLiteral("itemId")).toString()));
        entryIds.append(entry.value(QStringLiteral("entryId")).toString());
    }
    // Before anything else, the time included: an answer that was overtaken
    // is still the answer, and one to a stopped play changes nothing here.
    const auto answered = takeSentQueue(itemIds, playingIndex);
    if (answered && !answered->wanted)
        return;

    const qint64 updatedAt = ms(event, "at");
    if (updatedAt > 0 && updatedAt < m_lastQueueUpdateMs) {
        // Too old to act on, so the play is still without an answer.
        if (answered)
            m_sentQueues.append(answered);
        return;
    }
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
    if (entries.isEmpty() || playingIndex < 0 || playingIndex >= entries.size() || itemIds.contains(QString()))
        return;

    const quint64 generation = ++m_queueGeneration;
    m_queueHandoff.observeQueueUpdate();
    m_queueItemIds = itemIds;
    m_queueEntryIds = entryIds;
    m_entryId = entryIds.at(playingIndex);
    const QString selectedItemId = itemIds.at(playingIndex);
    m_entryItemId = selectedItemId;
    const qint64 requestedTicks = event.value(QStringLiteral("positionTicks")).toLongLong();

    // A long queue can take seconds to fill in; start the selected item
    // first, since reporting ready does not wait for the rest.
    const auto hydrate
        = [this, self = QPointer<GroupPlaybackController>(this), generation, itemIds, entryIds, playingIndex] {
              Async::runScoped(
                  this, m_hub->fetchItemsByIds(itemIds),
                  [this, self, generation, itemIds, entryIds, playingIndex, lookup = lookingUp()](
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
    const bool restart = reason == QStringLiteral("NextItem") || reason == QStringLiteral("PreviousItem")
        || reason == QStringLiteral("SetCurrentItem");
    if (std::exchange(m_queueLoading, false) && !answered)
        emit queueLoadOvertaken();
    // The queue may name it long before it plays: a Play from here has set it.
    if (!restart && m_player->sessionActive() && m_player->playbackItemId() == selectedItemId) {
        m_queueLoading = false;
        hydrate();
        sendPlayerBufferingState(true);
        sendPendingUnpause();
        return;
    }
    m_queueLoading = true;
    setWaitingForGroupPlayback(true);
    Async::runScoped(
        this, m_hub->fetchItemLookup({ selectedItemId }),
        [this, self = QPointer<GroupPlaybackController>(this), generation, selectedItemId, entry = m_entryId,
            requestedTicks, hydrate, lookingUp = lookingUp()](const SourceHub::ItemLookup& lookup) {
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
                setWaitingForGroupPlayback(false);
                emit queueItemFailed(selectedItemId,
                    lookup.failure ? lookup.failure : std::make_exception_ptr(std::runtime_error("item_not_found")));
                return;
            }
            m_waitingForPlaybackStart = true;
            m_playerStateKnown = false;
            send(QStringLiteral("buffering"),
                { { QStringLiteral("buffering"), true }, { QStringLiteral("playing"), false },
                    { QStringLiteral("positionTicks"), QString::number(std::max<qint64>(0, requestedTicks)) },
                    { QStringLiteral("entryId"), m_entryId }, { QStringLiteral("at"), serverNowMs() } });
            emit queuePlaybackRequested(requestedTicks);
            if (!self || generation != m_queueGeneration)
                return;
            hydrate();
        },
        [this, generation, selectedItemId](const std::exception_ptr& error) {
            if (generation != m_queueGeneration)
                return;
            m_queueLoading = false;
            setWaitingForGroupPlayback(false);
            emit queueItemFailed(selectedItemId, error);
        },
        "group item");
}

void GroupPlaybackController::clearGroup()
{
    m_commandTimer.stop();
    m_speedCorrectionTimer.stop();
    m_bufferingDebounceTimer.stop();
    m_timeSyncTimer.stop();
    m_correctionTimer.stop();
    m_speedCorrectionActive = false;
    m_player->clearSyncPlaybackSpeed();
    m_account.clear();
    m_groupId.clear();
    m_groupName.clear();
    m_groupState.clear();
    m_groupStateReason.clear();
    m_participants.clear();
    m_entryId.clear();
    m_entryItemId.clear();
    m_queueItemIds.clear();
    m_queueEntryIds.clear();
    m_sentQueues.clear();
    m_repeatMode = QStringLiteral("RepeatNone");
    m_shuffled = false;
    m_ignoreWait = false;
    m_lastCommandKey.clear();
    m_scheduledCommand.clear();
    m_scheduledEntryId.clear();
    m_scheduledPositionTicks = 0;
    m_scheduledServerTimeMs = 0;
    m_joinedAtServerMs = 0;
    m_queueHandoff.cancel();
    m_seekResume.cancel();
    ++m_queueGeneration;
    ++m_playbackCancellationGeneration;
    m_queueLoading = false;
    m_waitingForPlaybackStart = false;
    m_commandDue = false;
    m_unpauseRequestPending = false;
    m_syncCorrectionAttempts = 0;
    m_lastCorrectionAtMs = 0;
    m_suppressSeekBufferingUntilMs = 0;
    m_playerStateKnown = false;
    setWaitingForGroupPlayback(false);
    setPlaybackDiff(0, false);
    setSyncMethod(QStringLiteral("None"));
    emit groupChanged();
}

void GroupPlaybackController::executeScheduledCommand()
{
    if (m_scheduledCommand.isEmpty())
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
    const QString command = m_scheduledCommand;
    qint64 positionTicks = m_scheduledPositionTicks;
    if (command == QStringLiteral("unpause") && m_scheduledServerTimeMs > 0)
        positionTicks = m_clock.estimatePositionTicks(
            positionTicks, m_scheduledServerTimeMs, QDateTime::currentMSecsSinceEpoch());
    const double targetSeconds = static_cast<double>(positionTicks) / kTicksPerSecond;
    const double positionDelta = std::abs(m_player->positionSeconds() - targetSeconds);

    if (command == QStringLiteral("pause")) {
        m_seekResume.cancel();
        finishSpeedCorrection();
        m_unpauseRequestPending = false;
        setWaitingForGroupPlayback(false);
        m_player->setPaused(true);
        if (positionDelta > 0.1)
            m_player->seek(targetSeconds);
    } else if (command == QStringLiteral("unpause")) {
        finishSpeedCorrection();
        m_unpauseRequestPending = false;
        setWaitingForGroupPlayback(false);
        m_syncCorrectionAttempts = 0;
        // Re-enable correction half a threshold after unpausing, so drift
        // accumulated while the player spins up is not "corrected".
        m_lastCorrectionAtMs = QDateTime::currentMSecsSinceEpoch();
        setPlaybackDiff(0, false);
        setSyncMethod(QStringLiteral("None"));
        if (positionDelta * 1'000.0 > kMinDelaySkipToSyncMs && !m_player->seeking()) {
            m_suppressSeekBufferingUntilMs = QDateTime::currentMSecsSinceEpoch() + kInternalSeekBufferingSuppressionMs;
            m_player->seek(targetSeconds);
        }
        m_player->setPaused(false);
    } else if (command == QStringLiteral("seek")) {
        finishSpeedCorrection();
        m_player->setPaused(true);
        m_player->seek(targetSeconds);
        const quint64 generation = m_playbackCancellationGeneration;
        QTimer::singleShot(250, this, [this, generation] {
            if (generation == m_playbackCancellationGeneration)
                sendPlayerBufferingState(true);
        });
    } else if (command == QStringLiteral("stop")) {
        m_seekResume.cancel();
        finishSpeedCorrection();
        m_unpauseRequestPending = false;
        setWaitingForGroupPlayback(false);
        setPlaybackDiff(0, false);
        setSyncMethod(QStringLiteral("None"));
        m_player->stopWithReason(QStringLiteral("group-stop"));
    }
}

void GroupPlaybackController::correctPlaybackDrift(qint64 nowMs)
{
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
        setSyncMethod(QStringLiteral("Speed ×%1").arg(correction.speed, 0, 'f', 2));
        m_speedCorrectionTimer.start(correction.durationMs);
        return;
    }
    setSyncMethod(QStringLiteral("Skip (%1)").arg(m_syncCorrectionAttempts));
    m_suppressSeekBufferingUntilMs = nowMs + kInternalSeekBufferingSuppressionMs;
    m_player->seek(static_cast<double>(expectedTicks) / kTicksPerSecond);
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
    if (m_waitingForPlaybackStart) {
        // Buffering was already reported; say ready only once mpv has the file.
        if (m_player->sessionActive() && m_player->fileLoaded()) {
            m_waitingForPlaybackStart = false;
            if (m_commandDue)
                executeScheduledCommand();
            sendPlayerBufferingState(true);
            sendPendingUnpause();
        }
        return;
    }
    sendPlayerBufferingState(false);
    sendPendingUnpause();
}

void GroupPlaybackController::sendPlayerBufferingState(bool force)
{
    if (!enabled() || !m_player->sessionActive())
        return;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const bool internalSeek = m_player->seeking() && nowMs < m_suppressSeekBufferingUntilMs;
    const bool buffering = !internalSeek && (m_player->buffering() || m_player->seeking());
    if (!force && buffering && (!m_playerStateKnown || !m_lastPlayerBuffering)) {
        if (!m_bufferingDebounceTimer.isActive())
            m_bufferingDebounceTimer.start();
        return;
    }
    if (!buffering)
        m_bufferingDebounceTimer.stop();
    if (!force && m_playerStateKnown && buffering == m_lastPlayerBuffering)
        return;
    m_playerStateKnown = true;
    m_lastPlayerBuffering = buffering;
    send(QStringLiteral("buffering"),
        { { QStringLiteral("buffering"), buffering }, { QStringLiteral("playing"), !m_player->paused() },
            { QStringLiteral("positionTicks"), QString::number(playbackPositionTicks(m_player->positionSeconds())) },
            { QStringLiteral("entryId"), m_entryId }, { QStringLiteral("at"), serverNowMs() } });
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
    setWaitingForGroupPlayback(true);
    if (!self || generation != m_playbackCancellationGeneration || !m_unpauseRequestPending)
        return;
    Async::runScoped(
        this,
        m_hub->call(
            m_account, QStringLiteral("groupSend"), { { QStringLiteral("action"), QStringLiteral("unpause") } }),
        [](QVariantMap) {},
        [this, generation](const std::exception_ptr& error) {
            if (generation != m_playbackCancellationGeneration)
                return;
            m_unpauseRequestPending = false;
            setWaitingForGroupPlayback(false);
            emit errorText(exceptionMessage(error));
        },
        "group unpause");
}

void GroupPlaybackController::setWaitingForGroupPlayback(bool waiting)
{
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
        [this, sentMs](QVariantMap response) {
            m_timeSyncInFlight = false;
            const qint64 receivedMs = QDateTime::currentMSecsSinceEpoch();
            const qint64 serverReceived = ms(response, "received");
            const qint64 serverSent = ms(response, "sent");
            if (serverReceived > 0 && serverSent > 0) {
                m_clock.addMeasurement({ sentMs, serverReceived, serverSent, receivedMs });
                emit clockChanged();
                const double ping = std::round(m_clock.pingMs());
                const auto pingMs = ping >= 0x1p63 ? std::numeric_limits<qint64>::max() : qint64(ping);
                send(QStringLiteral("ping"), { { QStringLiteral("ms"), pingMs } });
            }
            const int interval = m_greedyTimeSyncRemaining > 0 ? kGreedyTimeSyncIntervalMs : kSteadyTimeSyncIntervalMs;
            m_greedyTimeSyncRemaining = std::max(0, m_greedyTimeSyncRemaining - 1);
            if (enabled())
                m_timeSyncTimer.start(interval);
        },
        [this](const std::exception_ptr&) {
            m_timeSyncInFlight = false;
            if (enabled())
                m_timeSyncTimer.start(kSteadyTimeSyncIntervalMs);
        },
        "group clock");
}

} // namespace Spool
