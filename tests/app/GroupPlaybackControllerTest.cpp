#include "app/GroupPlaybackController.h"

#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "cache/DatabaseManager.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayQueueController.h"
#include "player/PlayerController.h"
#include "provider/ItemStateLedger.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QGuiApplication>
#include <QTemporaryDir>

#include <cmath>
#include <limits>

using namespace Spool;

namespace Spool {
// Model the state mpv would deliver without creating an audio/video core. Drive
// the controller's actual timer handlers with explicit time instead of sleeps.
struct GroupPlaybackControllerTestAccess {
    static void loaded(PlayerController& player, double position = 10, bool paused = false, const QString& itemId = {})
    {
        player.m_session.itemId = itemId;
        player.m_idleMpvPreparationEnabled = false;
        player.m_sessionActive = true;
        player.m_fileLoaded = true;
        player.m_paused = paused;
        player.m_buffering = player.m_seeking = player.m_pendingSeek = false;
        player.m_positionTracker.reset(position);
        player.m_positionTracker.setDuration(600);
    }
    static void execute(GroupPlaybackController& group)
    {
        group.m_commandTimer.stop();
        group.executeScheduledCommand();
    }
    static void drift(GroupPlaybackController& group, PlayerController& player, double differenceMs)
    {
        constexpr qint64 now = 1'000'000;
        loaded(player, 10);
        group.m_clock.reset();
        group.m_clock.addMeasurement({ 1000, 2000, 2000, 1000 }); // server is 1 s ahead
        group.m_scheduledCommand = QStringLiteral("unpause");
        group.m_scheduledServerTimeMs = now + 1000;
        group.m_scheduledPositionTicks = 100'000'000 + qint64(differenceMs * 10000);
        group.m_lastCorrectionAtMs = 0;
        group.correctPlaybackDrift(now);
    }
    static void finishSpeed(GroupPlaybackController& group)
    {
        group.finishSpeedCorrection();
    }
    static void answerWait(GroupPlaybackController& group, int milliseconds)
    {
        group.m_answerWaitMs = milliseconds;
    }
    static bool timersStopped(const GroupPlaybackController& group)
    {
        return !group.m_timeSyncTimer.isActive() && !group.m_commandTimer.isActive()
            && !group.m_correctionTimer.isActive() && !group.m_speedCorrectionTimer.isActive()
            && !group.m_bufferingDebounceTimer.isActive();
    }
};
} // namespace Spool

namespace {
using Access = GroupPlaybackControllerTestAccess;
using SpoolTests::require;
using SpoolTests::waitUntil;

class Fixture {
public:
    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    std::unique_ptr<NativeAppWindow> window;
    std::unique_ptr<PlayerController> player;
    std::unique_ptr<PlayQueueController> queue;
    std::unique_ptr<GroupPlaybackController> group;
    QString account;

    Fixture()
    {
        require(directory.isValid(), "group fixture directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "group fixture database");
        auto package = ProviderFixture::package(QStringLiteral("fixture.group-controller"));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
export function createSource(configuration, host) {
    const actions = [];
    let refusing = false;
    let heldLeave = null;
    let releaseHeldLeave = null;
    let held = false;
    let heldGroups = false;
    let groupItems = [{id: 'room', name: 'Movie night', participants: ['Alice']}];
    let pending = [];
    let pendingGroups = [];
    let completed = 0;
    return {
        describe() { return {capabilities: {groupPlayback: true}}; },
        setGroups(args) { groupItems = args.items || []; return {}; },
        holdGroups(args) { heldGroups = Boolean(args.value); return {}; },
        releaseGroups(args) {
            const count = args && args.count ? Number(args.count) : pendingGroups.length;
            const calls = pendingGroups.splice(0, count);
            calls.forEach(fn => fn());
            return {};
        },
        groups() {
            const snapshot = groupItems.slice();
            if (!heldGroups) return {items: snapshot};
            return new Promise(resolve => pendingGroups.push(() => resolve({items: snapshot})));
        },
        groupJoin() { return {}; },
        groupCreate() { return {}; },
        groupLeave() {
            const leave = () => { actions.push({action: 'leave'}); return {}; };
            return heldLeave ? heldLeave.then(leave) : leave();
        },
        holdLeave() { heldLeave = new Promise(resolve => releaseHeldLeave = resolve); return {}; },
        releaseLeave() { releaseHeldLeave(); return {}; },
        groupSend(args) {
            actions.push(args);
            if (refusing) throw new Error('http_403');
            return {};
        },
        refuse(args) { refusing = args.value; return {}; },
        clock() { return {received: 0, sent: 0}; },
        stats() { return {actions: actions, pending: pending.length, completed: completed}; },
        holdItems() { held = true; return {}; },
        releaseItems() { const calls = pending; pending = []; calls.forEach(resolve => resolve()); return {}; },
        items(args) {
            const result = {items: args.ids.filter(id => id !== 'missing').reverse().map(id =>
                ({id: id, title: id, type: 'Movie'})), exhausted: true};
            if (!held) return result;
            return new Promise(resolve => pending.push(resolve)).then(() => { ++completed; return result; });
        }
    };
}
)JS");
        const QString installs = directory.filePath(QStringLiteral("providers"));
        require(ProviderPackage::install(package, installs).has_value(), "group fixture provider installs");
        registry = std::make_unique<ProviderRegistry>(&database);
        registry->setInstallDirectory(installs);
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        hub->setPlaybackActive(true);
        QCoro::waitFor(registry->restore());
        account = registry->finishSetup({},
            { { QStringLiteral("module"), package.manifest.id },
                { QStringLiteral("account"), QStringLiteral("fixture") },
                { QStringLiteral("label"), QStringLiteral("Fixture") },
                { QStringLiteral("configuration"), QVariantMap {} } });
        registry->useAccount(account);
        waitUntil([&] { return hub->sources().size() == 1 && hub->capabilities().testFlag(Provider::GroupPlayback); },
            "group-capable provider starts");
        window = std::make_unique<NativeAppWindow>(QStringLiteral("group-controller-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        queue = std::make_unique<PlayQueueController>(hub->itemStates(), hub->playback());
        group = std::make_unique<GroupPlaybackController>(hub.get(), player.get(), queue.get());
    }
    void join()
    {
        group->joinGroup(hub->scoped(account, QStringLiteral("room")));
        waitUntil([&] { return group->enabled(); }, "join completes");
        event({ { QStringLiteral("type"), QStringLiteral("joined") },
            { QStringLiteral("groupId"), QStringLiteral("room") },
            { QStringLiteral("name"), QStringLiteral("Movie night") }, { QStringLiteral("at"), 1000 } });
    }
    void event(QVariantMap event)
    {
        group->handleEvent(account, event);
    }
    void command(const QString& action, qint64 ticks = 0, QVariantMap extra = {})
    {
        extra.insert(QStringLiteral("type"), QStringLiteral("command"));
        extra.insert(QStringLiteral("command"), action);
        extra.insert(QStringLiteral("positionTicks"), QString::number(ticks));
        event(extra);
        Access::execute(*group);
    }
    QVariantList actions()
    {
        return QCoro::waitFor(hub->call(account, QStringLiteral("stats"))).value(QStringLiteral("actions")).toList();
    }
    QVariantMap lastAction()
    {
        const auto all = actions();
        return all.isEmpty() ? QVariantMap {} : all.back().toMap();
    }
    QVariantMap lastAction(const QString& action)
    {
        QVariantMap found;
        for (const auto& value : actions())
            if (value.toMap().value(QStringLiteral("action")).toString() == action)
                found = value.toMap();
        return found;
    }
    int actionCount(const QString& action)
    {
        int count = 0;
        for (const auto& value : actions())
            count += value.toMap().value(QStringLiteral("action")).toString() == action;
        return count;
    }
    QVariantMap queueEvent(qint64 at = 2000, int index = 1)
    {
        return { { QStringLiteral("type"), QStringLiteral("queue") }, { QStringLiteral("at"), at },
            { QStringLiteral("index"), index }, { QStringLiteral("positionTicks"), QStringLiteral("120000000") },
            { QStringLiteral("items"),
                QVariantList { QVariantMap { { QStringLiteral("itemId"), QStringLiteral("a") },
                                   { QStringLiteral("entryId"), QStringLiteral("entry-a") } },
                    QVariantMap { { QStringLiteral("itemId"), QStringLiteral("b") },
                        { QStringLiteral("entryId"), QStringLiteral("entry-b") } },
                    QVariantMap { { QStringLiteral("itemId"), QStringLiteral("a") },
                        { QStringLiteral("entryId"), QStringLiteral("entry-a2") } } } } };
    }
};

void lifecycleAndAccountIsolation()
{
    Fixture f;
    require(f.group->available() && !f.group->enabled() && f.group->syncMethod() == QStringLiteral("None"),
        "initial group state");
    f.group->joinGroup(QStringLiteral("unscoped"));
    require(!f.group->enabled(), "unscoped group cannot join");
    f.group->refreshGroups();
    waitUntil([&] { return !f.group->loadingGroups(); }, "group listing completes");
    require(f.group->groups().size() == 1
            && f.group->groups()[0].toMap().value(QStringLiteral("id"))
                == f.hub->scoped(f.account, QStringLiteral("room")),
        "groups expose opaque account-scoped IDs");

    // Overlapping refreshGroups calls must discard superseded responses without duplicating or polluting the list.
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("holdGroups"), { { QStringLiteral("value"), true } }));
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("setGroups"),
        { { QStringLiteral("items"),
            QVariantList { QVariantMap { { QStringLiteral("id"), QStringLiteral("stale") },
                { QStringLiteral("name"), QStringLiteral("Stale room") } } } } }));
    f.group->refreshGroups();
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("setGroups"),
        { { QStringLiteral("items"),
            QVariantList { QVariantMap { { QStringLiteral("id"), QStringLiteral("fresh") },
                { QStringLiteral("name"), QStringLiteral("Fresh room") } } } } }));
    f.group->refreshGroups();
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("releaseGroups"), { { QStringLiteral("count"), 1 } }));
    QCoreApplication::processEvents();
    require(f.group->loadingGroups() && f.group->groups().isEmpty(),
        "stale refresh completion must not finish loading or pollute the group list");
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("releaseGroups"), { { QStringLiteral("count"), 1 } }));
    waitUntil([&] { return !f.group->loadingGroups(); }, "latest overlapping group refresh completes");
    require(f.group->groups().size() == 1
            && f.group->groups()[0].toMap().value(QStringLiteral("id"))
                == f.hub->scoped(f.account, QStringLiteral("fresh")),
        "overlapping refreshGroups retains only the latest generation");
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("holdGroups"), { { QStringLiteral("value"), false } }));
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("setGroups"),
        { { QStringLiteral("items"),
            QVariantList { QVariantMap { { QStringLiteral("id"), QStringLiteral("room") },
                { QStringLiteral("name"), QStringLiteral("Movie night") },
                { QStringLiteral("participants"), QStringList { QStringLiteral("Alice") } } } } } }));
    f.join();
    require(f.group->currentGroupName() == QStringLiteral("Movie night"), "joined metadata");
    f.event({ { QStringLiteral("type"), QStringLiteral("participantJoined") },
        { QStringLiteral("name"), QStringLiteral("Alice") } });
    f.event({ { QStringLiteral("type"), QStringLiteral("participantJoined") },
        { QStringLiteral("name"), QStringLiteral("Alice") } });
    require(
        f.group->participants() == QStringList { QStringLiteral("Alice") }, "duplicate participant events reconcile");
    f.group->handleEvent(QStringLiteral("other-account"), { { QStringLiteral("type"), QStringLiteral("left") } });
    require(f.group->enabled(), "another account cannot disconnect the current group");
    f.event({ { QStringLiteral("type"), QStringLiteral("participantLeft") },
        { QStringLiteral("name"), QStringLiteral("Alice") } });
    require(f.group->participantCount() == 0, "participant departure reconciles");
    QString error;
    QObject::connect(
        f.group.get(), &GroupPlaybackController::errorText, f.group.get(), [&](const QString& text) { error = text; });
    f.event({ { QStringLiteral("type"), QStringLiteral("error") },
        { QStringLiteral("code"), QStringLiteral("access_denied") } });
    require(error.contains(QStringLiteral("can't play")) && f.group->enabled(),
        "provider error is readable without dropping membership");
    f.group->requestUnpauseWhenReady();
    f.group->leaveGroup();
    require(!f.group->enabled() && f.group->currentGroupName().isEmpty() && !f.group->waitingForPlayback()
            && !f.group->playbackDiffValid() && Access::timersStopped(*f.group),
        "leave clears state and every timer");
    require(f.actionCount(QStringLiteral("leave")) == 1, "leave notifies provider once");
    f.group->leaveGroup();
    require(f.actionCount(QStringLiteral("leave")) == 1, "leave is idempotent");
}

void localRequestsAndServerReconciliation()
{
    Fixture f;
    f.join();
    Access::loaded(*f.player);
    f.group->requestTogglePause();
    require(f.player->paused() && f.actionCount(QStringLiteral("pause")) == 1,
        "initiator pauses locally and publishes request");
    f.group->requestTogglePause();
    require(f.player->paused() && f.actionCount(QStringLiteral("unpause")) == 1 && f.group->waitingForPlayback(),
        "unpause waits for the authoritative server echo");
    f.command(QStringLiteral("unpause"), 100'000'000);
    require(!f.player->paused() && !f.group->waitingForPlayback(), "follower and initiator apply server unpause alike");
    f.group->requestSeek(-10);
    require(f.player->positionSeconds() == 10
            && f.lastAction().value(QStringLiteral("positionTicks")) == QStringLiteral("0"),
        "seek publishes clamped ticks without changing local position before echo");
    const int seeks = f.actionCount(QStringLiteral("seek"));
    f.group->requestSeek(std::numeric_limits<double>::quiet_NaN());
    f.group->requestSeek(std::numeric_limits<double>::infinity());
    require(f.actionCount(QStringLiteral("seek")) == seeks, "nonfinite seek cannot reach the provider");
    f.command(QStringLiteral("seek"), 300'000'000);
    require(f.player->paused() && f.player->positionSeconds() == 30,
        "server seek pauses and lands at authoritative position");
    f.event({ { QStringLiteral("type"), QStringLiteral("state") },
        { QStringLiteral("state"), QStringLiteral("Paused") }, { QStringLiteral("reason"), QStringLiteral("Ready") } });
    require(f.actionCount(QStringLiteral("unpause")) == 2, "playing-before-seek resumes only when the group is ready");
    f.command(QStringLiteral("pause"), 400'000'000, { { QStringLiteral("emittedAt"), 999 } });
    require(f.player->positionSeconds() == 30, "pre-join commands cannot rewind current playback");
    f.command(QStringLiteral("pause"), 500'000'000);
    require(f.player->positionSeconds() == 50 && f.player->paused(), "pause echo reconciles position");
    f.command(QStringLiteral("stop"));
    require(!f.player->sessionActive() && !f.group->waitingForPlayback(), "group stop tears down local session");
}

void queueBroadcastAndHandoff()
{
    Fixture f;
    f.join();
    QCoro::waitFor(f.group->publishQueue(
        { f.hub->scoped(f.account, QStringLiteral("a")), f.hub->scoped(f.account, QStringLiteral("b")),
            f.hub->scoped(f.account, QStringLiteral("a")) },
        1, 120'000'000));
    require(f.lastAction().value(QStringLiteral("action")) == QStringLiteral("setQueue") && f.queue->count() == 0,
        "queue initiator waits for authoritative echo before reconciliation");
    int requests = 0;
    qint64 start = 0;
    QObject::connect(f.group.get(), &GroupPlayback::queuePlaybackRequested, f.group.get(), [&](qint64 ticks) {
        ++requests;
        start = ticks;
    });
    f.group->requestUnpauseWhenReady();
    f.event(f.queueEvent());
    waitUntil([&] { return f.queue->count() == 3; }, "server queue hydrates");
    require(requests == 1 && start == 120'000'000 && f.queue->currentIndex() == 1
            && f.queue->currentItem().id == f.hub->scoped(f.account, QStringLiteral("b"))
            && f.queue->get(0).value(QStringLiteral("playlistItemId")) == QStringLiteral("entry-a")
            && f.queue->get(2).value(QStringLiteral("playlistItemId")) == QStringLiteral("entry-a2"),
        "queue hydration restores server order and distinct duplicate occurrences");
    require(f.actionCount(QStringLiteral("unpause")) == 0 && f.group->waitingForPlayback(),
        "queue echo alone cannot unpause an unloaded player");
    Access::loaded(*f.player, 12, true, f.queue->currentItem().id);
    emit f.player->playbackStateChanged();
    require(f.actionCount(QStringLiteral("unpause")) == 1, "loaded player completes the queue handoff once");
    f.event(f.queueEvent(3000));
    // A provider stats round trip drains the earlier queue fetch and its reply.
    f.actions();
    require(requests == 1 && f.queue->count() == 3, "own queue echo does not restart the current item");
    f.event(f.queueEvent(2500, 0));
    f.command(QStringLiteral("pause"), 100'000'000, { { QStringLiteral("entryId"), QStringLiteral("entry-a") } });
    require(f.queue->currentIndex() == 1 && f.player->positionSeconds() == 12,
        "stale queue and wrong-entry command cannot replace selected playback");
    f.group->requestNextItem();
    f.group->requestPreviousItem();
    f.group->requestMoveItem(QStringLiteral("entry-a2"), 0);
    f.group->requestRemoveItems({ QStringLiteral("entry-a") });
    f.group->requestQueueItems({ f.hub->scoped(f.account, QStringLiteral("c")) }, true);
    f.group->requestPlayItem(QStringLiteral("entry-a2"));
    require(f.actionCount(QStringLiteral("next")) == 1 && f.actionCount(QStringLiteral("previous")) == 1
            && f.actionCount(QStringLiteral("move")) == 1 && f.actionCount(QStringLiteral("remove")) == 1
            && f.actionCount(QStringLiteral("queue")) == 1 && f.actionCount(QStringLiteral("play")) == 1,
        "queue edits route through server actions");
    f.group->leaveGroup();
    require(Access::timersStopped(*f.group) && !f.group->waitingForPlayback(),
        "leave cancels queue handoff and scheduled commands");
}

// Stop can come between asking the group for a queue and the group saying so.
void stoppedBeforeTheGroupAnswers()
{
    Fixture f;
    f.join();
    int requests = 0;
    QObject::connect(f.group.get(), &GroupPlayback::queuePlaybackRequested, f.group.get(), [&](qint64) { ++requests; });
    const auto scoped = [&](const char *id) { return f.hub->scoped(f.account, QString::fromLatin1(id)); };
    const QStringList film { scoped("a"), scoped("b"), scoped("a") };
    const auto publish = [&](const QStringList& ids, int index) {
        QCoro::waitFor(f.group->publishQueue(ids, index, 0));
        f.group->requestUnpauseWhenReady();
    };
    // A provider round trip drains whatever lookup an event started.
    const auto settle = [&] {
        f.actions();
        QCoreApplication::sendPostedEvents();
        f.actions();
    };
    publish(film, 1);
    f.group->cancelPendingPlayback();
    f.event(f.queueEvent(2000));
    settle();
    require(requests == 0 && !f.group->waitingForPlayback(), "the answer to a stopped play starts nothing");
    f.event(f.queueEvent(3000));
    waitUntil([&] { return requests == 1; }, "somebody else choosing it does");

    // Stopped, then something else: only the second is wanted.
    Access::loaded(*f.player);
    f.group->cancelPendingPlayback();
    publish(film, 0);
    f.group->cancelPendingPlayback();
    publish({ scoped("c") }, 0);
    f.event(f.queueEvent(4000, 0));
    settle();
    require(requests == 1, "the first answer is not taken for the second");
    f.event({ { QStringLiteral("type"), QStringLiteral("queue") }, { QStringLiteral("at"), 5000 },
        { QStringLiteral("index"), 0 }, { QStringLiteral("positionTicks"), QStringLiteral("0") },
        { QStringLiteral("items"),
            QVariantList { QVariantMap { { QStringLiteral("itemId"), QStringLiteral("c") },
                { QStringLiteral("entryId"), QStringLiteral("entry-c") } } } } });
    waitUntil([&] { return requests == 2; }, "the second one starts");
    require(f.queue->currentItem().id == scoped("c"), "with what was chosen last");

    // A queue the group refused has no answer to wait for.
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("refuse"), { { QStringLiteral("value"), true } }));
    bool refused = false;
    try {
        publish(film, 1);
    } catch (const std::exception&) {
        refused = true;
    }
    f.group->cancelPendingPlayback();
    f.event(f.queueEvent(6000));
    waitUntil([&] { return requests == 3; }, "so the next one is somebody else's");
    require(refused, "the fixture refuses");
}

// Every play sent is its own: what stops, refuses or answers one of them
// leaves the others as they are.
void eachSentPlayIsItsOwn(const char *only)
{
    Fixture f;
    f.join();
    int requests = 0;
    QObject::connect(f.group.get(), &GroupPlayback::queuePlaybackRequested, f.group.get(), [&](qint64) { ++requests; });
    const auto publish = [&](const char *id) {
        f.group->requestUnpauseWhenReady();
        QCoro::waitFor(f.group->publishQueue({ f.hub->scoped(f.account, QString::fromLatin1(id)) }, 0, 0));
    };
    const auto answer = [&](const char *id, qint64 at = 0) {
        const QString item = QString::fromLatin1(id);
        QVariantMap event { { QStringLiteral("type"), QStringLiteral("queue") }, { QStringLiteral("index"), 0 },
            { QStringLiteral("positionTicks"), QStringLiteral("0") },
            { QStringLiteral("items"),
                QVariantList { QVariantMap { { QStringLiteral("itemId"), item },
                    { QStringLiteral("entryId"), QStringLiteral("entry-") + item } } } } };
        if (at > 0)
            event.insert(QStringLiteral("at"), at);
        f.event(event);
    };
    const auto settle = [&] {
        f.actions();
        QCoreApplication::sendPostedEvents();
        f.actions();
    };
    const auto call = [&](const char *name, QVariantMap arguments = {}) {
        QCoro::waitFor(f.hub->call(f.account, QString::fromLatin1(name), arguments));
    };
    const auto is = [&](const char *name) { return qstrcmp(only, name) == 0; };

    if (is("two")) {
        publish("a");
        publish("b");
        f.group->cancelPendingPlayback();
        answer("a");
        settle();
        require(requests == 0, "Back stops the first of two films as well");
        answer("b");
        settle();
        require(requests == 0 && !f.group->waitingForPlayback(), "and the second");
    } else if (is("refused")) {
        publish("a");
        f.group->cancelPendingPlayback();
        call("refuse", { { QStringLiteral("value"), true } });
        bool refused = false;
        try {
            publish("a");
        } catch (const std::exception&) {
            refused = true;
        }
        require(refused, "the fixture refuses");
        answer("a");
        settle();
        require(requests == 0, "a refused retry leaves the first one stopped");
        answer("a");
        waitUntil([&] { return requests == 1; }, "and nothing more is held back");
    } else if (is("retried")) {
        publish("a");
        f.group->cancelPendingPlayback();
        publish("a");
        answer("a");
        settle();
        require(requests == 0, "of two equal plays the oldest is answered first");
        answer("a");
        waitUntil([&] { return requests == 1; }, "then the retry starts");
    } else if (is("late")) {
        publish("a");
        f.group->cancelPendingPlayback();
        publish("b");
        call("holdItems");
        answer("b");
        answer("a");
        call("releaseItems");
        waitUntil([&] { return requests == 1; }, "a stopped answer does not take the wanted film's place");
        require(f.queue->currentItem().id == f.hub->scoped(f.account, QStringLiteral("b"))
                && f.lastAction(QStringLiteral("buffering")).value(QStringLiteral("entryId"))
                    == QStringLiteral("entry-b"),
            "the group hears about the film that starts");
    } else if (is("overtaken")) {
        publish("a");
        f.group->cancelPendingPlayback();
        publish("b");
        answer("b", 5000);
        waitUntil([&] { return requests == 1; }, "the wanted film starts");
        answer("a", 4000);
        settle();
        require(requests == 1, "an overtaken answer starts nothing");
        answer("a", 6000);
        waitUntil([&] { return requests == 2; }, "but it was the answer, so somebody else can choose that film");
    } else if (is("unanswered")) {
        Access::answerWait(*f.group, 50);
        int unanswered = 0;
        QObject::connect(f.group.get(), &GroupPlaybackController::playUnanswered, f.group.get(), [&] { ++unanswered; });
        publish("a");
        f.group->cancelPendingPlayback();
        waitUntil([&] { return !f.group->asking(); }, "the wait for a stopped play ends");
        require(unanswered == 0, "without a word");
        Access::answerWait(*f.group, 15000);
        publish("a");
        answer("a");
        waitUntil([&] { return requests == 1; }, "so the same film starts at once later");
        Access::answerWait(*f.group, 50);
        publish("b");
        waitUntil([&] { return unanswered == 1; }, "a wanted play that nobody answers says so");
        require(requests == 1 && !f.group->asking(), "once");
    } else {
        require(false, "a known case");
    }
}

void clockDriftAndDisconnect()
{
    Fixture f;
    f.join();
    f.player->setPlaybackSpeed(1.5);
    Access::drift(*f.group, *f.player, 200);
    require(f.group->clockOffsetMs() == 1000 && f.group->playbackDiffValid() && f.group->playbackDiffMs() == 200
            && f.group->syncMethod().startsWith(QStringLiteral("Speed")) && f.player->effectivePlaybackSpeed() == 1.03,
        "controller applies GroupClock offset and bounded catch-up speed");
    Access::finishSpeed(*f.group);
    require(f.group->syncMethod() == QStringLiteral("None") && f.player->effectivePlaybackSpeed() == 1,
        "speed correction timer restores group rate");
    Access::drift(*f.group, *f.player, -200);
    require(f.player->effectivePlaybackSpeed() == 0.97, "client ahead slows down");
    Access::finishSpeed(*f.group);
    Access::drift(*f.group, *f.player, 50);
    require(f.group->syncMethod() == QStringLiteral("None") && f.player->effectivePlaybackSpeed() == 1,
        "small drift is measured without correction");
    Access::drift(*f.group, *f.player, 1000);
    require(f.group->syncMethod().startsWith(QStringLiteral("Skip")) && f.player->positionSeconds() == 11,
        "large clock drift seeks to the clock-derived target");
    f.group->requestUnpauseWhenReady();
    f.event({ { QStringLiteral("type"), QStringLiteral("left") } });
    require(!f.group->enabled() && !f.group->waitingForPlayback() && !f.group->playbackDiffValid()
            && f.group->syncMethod() == QStringLiteral("None") && f.player->effectivePlaybackSpeed() == 1.5
            && Access::timersStopped(*f.group),
        "server disconnect restores user's speed and clears synchronization state");
}

void groupPolicyAndEndOfItem()
{
    Fixture f;
    f.join();
    f.group->requestRepeatMode(QStringLiteral("RepeatAll"));
    f.group->requestRepeatMode(QStringLiteral("Sideways"));
    f.group->requestShuffle(true);
    require(f.actionCount(QStringLiteral("repeat")) == 1
            && f.lastAction(QStringLiteral("repeat")).value(QStringLiteral("mode")) == QStringLiteral("RepeatAll")
            && f.lastAction(QStringLiteral("shuffle")).value(QStringLiteral("value")) == true,
        "repeat and shuffle requests go to the group, and only known repeat modes");
    require(f.group->repeatMode() == QStringLiteral("RepeatNone") && !f.group->shuffled(),
        "the group's modes change only when the server reports them");
    f.event({ { QStringLiteral("type"), QStringLiteral("queue") }, { QStringLiteral("at"), 1500 },
        { QStringLiteral("index"), -1 }, { QStringLiteral("positionTicks"), QStringLiteral("0") },
        { QStringLiteral("items"), QVariantList {} }, { QStringLiteral("repeatMode"), QStringLiteral("RepeatAll") },
        { QStringLiteral("shuffled"), true } });
    require(f.group->repeatMode() == QStringLiteral("RepeatAll") && f.group->shuffled(),
        "an idle group's empty queue update still carries its modes");
    QVariantMap update = f.queueEvent(2000, 1);
    update.insert(QStringLiteral("repeatMode"), QStringLiteral("RepeatOne"));
    update.insert(QStringLiteral("shuffled"), false);
    f.event(update);
    require(f.group->repeatMode() == QStringLiteral("RepeatOne") && !f.group->shuffled(),
        "every queue update replaces the group's modes");

    // The server never advances the queue itself: the member whose item
    // ends asks for the next one, naming the entry it finished.
    emit f.player->playbackStopped(f.hub->scoped(f.account, QStringLiteral("a")), 0, true, true, 1, true);
    emit f.player->playbackStopped(f.hub->scoped(f.account, QStringLiteral("b")), 0, true, true, 2, false);
    emit f.player->playbackStopped(f.hub->scoped(f.account, QStringLiteral("b")), 0, false, false, 3, false);
    require(f.actionCount(QStringLiteral("next")) == 0,
        "an item the group has moved past, an end reached while paused or seeking, and a stop do not advance it");
    emit f.player->playbackStopped(f.hub->scoped(f.account, QStringLiteral("b")), 0, true, true, 4, true);
    require(f.actionCount(QStringLiteral("next")) == 1
            && f.lastAction(QStringLiteral("next")).value(QStringLiteral("entryId")) == QStringLiteral("entry-b"),
        "reaching the end of the group's item asks the group for the next one");

    f.group->setIgnoreWait(true);
    require(f.group->ignoreWait() && f.lastAction(QStringLiteral("ignoreWait")).value(QStringLiteral("value")) == true,
        "this member asks the group not to wait for it");
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("refuse"), { { QStringLiteral("value"), true } }));
    f.group->setIgnoreWait(false);
    waitUntil([&] { return f.group->ignoreWait(); }, "a refused ignore-wait change reverts");
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("refuse"), { { QStringLiteral("value"), false } }));
    f.group->leaveGroup();
    require(!f.group->ignoreWait() && f.group->repeatMode() == QStringLiteral("RepeatNone") && !f.group->shuffled(),
        "leaving forgets the group's policy");
}

// Under repeat one the server answers NextItem by starting the same entry
// again. A member still playing that item restarts with the group, rather than
// playing on to its own end and asking for the next item a second time.
void groupRestartOfThePlayingItem()
{
    Fixture f;
    f.join();
    int requests = 0;
    QObject::connect(f.group.get(), &GroupPlayback::queuePlaybackRequested, f.group.get(), [&](qint64) { ++requests; });
    f.event(f.queueEvent(2000, 1));
    waitUntil([&] { return f.queue->count() == 3; }, "server queue hydrates");
    Access::loaded(*f.player, 590, false, f.queue->currentItem().id);
    emit f.player->playbackStateChanged();
    QVariantMap mode = f.queueEvent(3000, 1);
    mode.insert(QStringLiteral("reason"), QStringLiteral("RepeatMode"));
    f.event(mode);
    f.actions();
    require(requests == 1, "a queue update that only changes the group's modes does not restart the playing item");
    QVariantMap again = f.queueEvent(4000, 1);
    again.insert(QStringLiteral("reason"), QStringLiteral("NextItem"));
    f.event(again);
    waitUntil([&] { return requests == 2; }, "the group starting the playing item again restarts it here too");
}

void survivingGroupReply()
{
    Fixture f;
    const auto second = f.registry->finishSetup({},
        { { "module", "fixture.group-controller" }, { "account", "second" }, { "label", "Second" },
            { "configuration", QVariantMap {} } });
    waitUntil([&] { return f.hub->sources().size() == 2; }, "two group sources are available");
    QCoro::waitFor(f.hub->call(f.account, "holdGroups", { { "value", true } }));
    f.group->refreshGroups();
    waitUntil([&] { return f.group->groups().size() == 1; }, "the second account replies first");
    f.group->forgetAccount(second);
    require(f.group->groups().isEmpty() && f.group->loadingGroups(),
        "removing one account still waits for the other account's group reply");
    QCoro::waitFor(f.hub->call(f.account, "releaseGroups"));
    waitUntil([&] { return !f.group->loadingGroups(); }, "the surviving group request settles");
    require(f.group->groups().size() == 1 && f.group->groups().first().toMap().value("accountId") == f.account,
        "the other account's group reply arrives");
    f.group->refreshGroups();
    f.group->forgetAccount(f.account);
    QCoro::waitFor(f.hub->call(f.account, "releaseGroups"));
    waitUntil([&] { return !f.group->loadingGroups(); }, "a retired request no longer blocks the list");
    require(f.group->groups().size() == 1 && f.group->groups().first().toMap().value("accountId") == second,
        "a late reply from the removed account cannot republish its groups");
}

void removedGroupAccount()
{
    Fixture f;
    f.group.reset();
    AppController app(&f.database, f.hub.get(), nullptr, f.player.get());
    auto *group = app.group();
    group->refreshGroups();
    waitUntil([&] { return !group->loadingGroups() && !group->groups().isEmpty(); }, "group names loaded");
    group->joinGroup(f.hub->scoped(f.account, "room"));
    waitUntil([&] { return group->enabled(); }, "group joins before account removal");
    const auto leaves = [&](const QString& id, AccountPhase to, AccountData data) {
        emit f.hub->accountChanged({ id, AccountPhase::Running, to, data });
    };
    leaves("another-account", AccountPhase::Gone, AccountData::Forget);
    require(group->enabled(), "removing another account leaves the group alone");
    leaves(f.account, AccountPhase::Removing, AccountData::Hide);
    require(group->enabled(), "staging a removal leaves group membership intact until the save succeeds");
    leaves(f.account, AccountPhase::Gone, AccountData::Forget);
    group->handleEvent(f.account, { { "type", "joined" }, { "groupId", "room" } });
    require(!group->enabled() && group->currentGroupName().isEmpty() && group->participants().isEmpty()
            && group->groups().isEmpty() && Access::timersStopped(*group),
        "no group membership, list or late join survives removal");
}

void appRoutesRepeatAndSuppressesSleep()
{
    Fixture f;
    f.group.reset();
    AppController app(&f.database, f.hub.get(), nullptr, f.player.get());
    Access::loaded(*f.player);
    app.setRepeatMode(QStringLiteral("RepeatAll"));
    app.setSleepTimerMinutes(5);
    require(
        app.playQueue()->repeatMode() == QStringLiteral("RepeatAll") && app.sleepTimerMode() == QStringLiteral("timed"),
        "local repeat and timed stop work outside a group");
    app.group()->joinGroup(f.hub->scoped(f.account, QStringLiteral("room")));
    waitUntil([&] { return app.group()->enabled(); }, "app group joins");
    require(
        app.playQueue()->repeatMode() == QStringLiteral("RepeatNone") && app.sleepTimerMode() == QStringLiteral("off"),
        "joining cancels existing local repeat and sleep timer");
    app.setRepeatMode(QStringLiteral("RepeatOne"));
    app.setSleepTimerMinutes(5);
    app.stopAfterCurrentItem();
    require(
        app.playQueue()->repeatMode() == QStringLiteral("RepeatNone") && app.sleepTimerMode() == QStringLiteral("off"),
        "group membership suppresses local repeat, timed and after-current stops");
    require(f.actionCount(QStringLiteral("repeat")) == 1
            && f.lastAction(QStringLiteral("repeat")).value(QStringLiteral("mode")) == QStringLiteral("RepeatOne"),
        "repeat chosen in a group sets the group's repeat mode");
    app.group()->leaveGroup();
    app.setRepeatMode(QStringLiteral("RepeatOne"));
    app.setSleepTimerMinutes(5);
    require(
        app.playQueue()->repeatMode() == QStringLiteral("RepeatOne") && app.sleepTimerMode() == QStringLiteral("timed"),
        "leaving restores availability of local playback controls");
    app.setSleepTimerMinutes(0);
}

// A remote client's "add to queue" in a group asks the group, as the app's
// own Add to queue does, and the local queue waits for the group's broadcast.
void appRemoteAppendGoesToGroup()
{
    Fixture f;
    f.group.reset();
    AppController app(&f.database, f.hub.get(), nullptr, f.player.get());
    app.settings()->setValue(QStringLiteral("remote/acceptCommands"), true); // phones default to off
    app.group()->joinGroup(f.hub->scoped(f.account, QStringLiteral("room")));
    waitUntil([&] { return app.group()->enabled(); }, "app group joins");
    emit f.hub->accountEvent(f.account, QStringLiteral("remote"),
        { { QStringLiteral("command"), QStringLiteral("play") },
            { QStringLiteral("itemIds"), QVariantList { QStringLiteral("b") } },
            { QStringLiteral("mode"), QStringLiteral("last") } });
    waitUntil([&] { return f.actionCount(QStringLiteral("queue")) == 1; }, "the remote append reaches the group");
    const QStringList queued = f.lastAction(QStringLiteral("queue")).value(QStringLiteral("itemIds")).toStringList();
    require(queued.size() == 1 && SourceHub::rawId(queued.first()) == QStringLiteral("b")
            && !f.lastAction(QStringLiteral("queue")).value(QStringLiteral("next")).toBool()
            && app.playQueue()->count() == 0,
        "a remote add-to-queue in a group is the group's to apply");
}

// Quitting tells the group, and waits for the server to hear it.
void quittingLeavesTheGroup()
{
    Fixture f;
    f.group.reset();
    AppController app(&f.database, f.hub.get(), nullptr, f.player.get());
    app.group()->joinGroup(f.hub->scoped(f.account, QStringLiteral("room")));
    waitUntil([&] { return app.group()->enabled(); }, "app group joins");
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("holdLeave")));
    app.shutdown();
    app.finishReports(50);
    require(f.actionCount(QStringLiteral("leave")) == 0, "a server that does not answer cannot hold the app open");
    QTimer::singleShot(100, &app, [&f] { QCoro::waitFor(f.hub->call(f.account, QStringLiteral("releaseLeave"))); });
    app.finishReports(20000);
    require(f.actionCount(QStringLiteral("leave")) == 1, "quitting waits for the group to hear it");
}

void lateQueueAndDestruction()
{
    Fixture f;
    f.join();
    int requests = 0;
    QObject::connect(
        f.group.get(), &GroupPlayback::queuePlaybackRequested, f.player.get(), [&](qint64) { ++requests; });
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("holdItems")));
    const auto stat = [&](const QString& name) {
        return QCoro::waitFor(f.hub->call(f.account, QStringLiteral("stats"))).value(name).toInt();
    };
    f.event(f.queueEvent());
    waitUntil([&] { return stat(QStringLiteral("pending")) == 1; }, "queue lookup is suspended before leave");
    f.group->leaveGroup();
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("releaseItems")));
    waitUntil([&] { return stat(QStringLiteral("completed")) == 1; }, "late queue lookup completes after leave");
    QCoreApplication::sendPostedEvents();
    require(requests == 0 && f.queue->count() == 0, "leave invalidates in-flight queue hydration");
    f.join();
    f.event(f.queueEvent());
    waitUntil([&] { return stat(QStringLiteral("pending")) == 1; }, "queue lookup is suspended before destruction");
    f.group.reset();
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("releaseItems")));
    waitUntil([&] { return stat(QStringLiteral("completed")) == 2; }, "late queue lookup completes after destruction");
    QCoreApplication::sendPostedEvents();
    require(requests == 0 && f.queue->count() == 0, "destroyed controller ignores pending provider completions");
}
} // namespace

SPOOL_TEST_MAIN("group-playback-controller")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication app(argc, argv);
    lifecycleAndAccountIsolation();
    localRequestsAndServerReconciliation();
    queueBroadcastAndHandoff();
    stoppedBeforeTheGroupAnswers();
    for (const char *name : { "two", "refused", "retried", "late", "overtaken", "unanswered" })
        eachSentPlayIsItsOwn(name);
    clockDriftAndDisconnect();
    groupPolicyAndEndOfItem();
    survivingGroupReply();
    removedGroupAccount();
    appRoutesRepeatAndSuppressesSleep();
    groupRestartOfThePlayingItem();
    appRemoteAppendGoesToGroup();
    quittingLeavesTheGroup();
    lateQueueAndDestruction();
    std::cout
        << "group-playback-controller: lifecycle, commands, queues, drift, group policy and local policy passed\n";
    return EXIT_SUCCESS;
}
