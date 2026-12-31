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
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QRandomGenerator>
#include <QTemporaryDir>

#include <cmath>
#include <functional>
#include <limits>
#include <utility>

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
    // Whatever is asked for meanwhile is refused before the asking returns.
    static void refusingAtOnce(GroupPlaybackController& group, const std::function<void()>& ask)
    {
        const QString account = std::exchange(group.m_account, QStringLiteral("nobody"));
        ask();
        group.m_account = account;
    }
    static void deliverNotice(GroupPlaybackController& group)
    {
        if (group.m_membershipTimer.isActive()) {
            group.m_membershipTimer.stop();
            QMetaObject::invokeMethod(&group.m_membershipTimer, "timeout");
        }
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
        group.m_lastTick = { now, now };
        group.correctPlaybackDrift({ now, now });
    }
    // This member ran out of data `behindMs` ago, as the group plays on.
    static void stall(GroupPlaybackController& group, PlayerController& player, double behindMs)
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        loaded(player, 10);
        group.m_clock.reset();
        group.m_clock.addMeasurement({ 1000, 1000, 1000, 1000 });
        group.m_scheduledCommand = QStringLiteral("unpause");
        group.m_scheduledServerTimeMs = now;
        group.m_scheduledPositionTicks = 100'000'000 + qint64(behindMs * 10000);
        group.m_lastCorrectionAtMs = 0;
        setBuffering(player, true);
    }
    // A play has reached the player, which has yet to open the film.
    static void opening(PlayerController& player)
    {
        loaded(player, 0);
        player.m_fileLoaded = false;
        emit player.playbackStateChanged();
    }
    // The group's film has not been found yet. Lookups go out one by one, so
    // the server can have none open while the last is still to come.
    static bool lookingUp(const GroupPlaybackController& group)
    {
        return group.m_queueLoading;
    }
    // From here on time passes in hurry() alone, however slow the machine is.
    static void stopTime(GroupPlaybackController& group)
    {
        for (QTimer *timer : { &group.m_tellAgainTimer, &group.m_bufferingDebounceTimer }) {
            timer->disconnect(&group);
            timer->setSingleShot(false);
        }
    }
    // How long this member may stand still before the group hears of it.
    static QTimer& patience(GroupPlaybackController& group)
    {
        return group.m_bufferingDebounceTimer;
    }
    // Whatever waits for its time is due now.
    static bool hurry(GroupPlaybackController& group)
    {
        if (!group.m_tellAgainTimer.isActive() && !group.m_bufferingDebounceTimer.isActive())
            return false;
        group.m_tellAgainTimer.stop();
        group.m_bufferingDebounceTimer.stop();
        group.synchronize(true);
        return true;
    }
    static void setSeeking(PlayerController& player, bool seeking)
    {
        player.m_seeking = seeking;
        emit player.playbackStateChanged();
    }
    static void setItem(PlayerController& player, const QString& itemId)
    {
        player.m_session.itemId = itemId;
    }
    static void setBuffering(PlayerController& player, bool buffering)
    {
        player.m_buffering = buffering;
        emit player.playbackStateChanged();
    }
    static bool retrying(const GroupPlaybackController& group)
    {
        return group.m_timeSyncTimer.isActive() && group.m_timeSyncTimer.interval() == 2000;
    }
    static void wake(GroupPlaybackController& group, qint64 wallMs, qint64 steadyMs)
    {
        group.correctPlaybackDrift({ 1'000'000 + wallMs, 1'000'000 + steadyMs });
    }
    static void correct(GroupPlaybackController& group)
    {
        group.correctPlaybackDrift({});
    }
    // Playback ends here as the player reports it, without a core to end it.
    static void ended(PlayerController& player, const QString& itemId, bool reachedEnd)
    {
        player.m_sessionActive = false;
        emit player.playbackStopped(itemId, 0, reachedEnd, reachedEnd, 1, reachedEnd);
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
            && !group.m_bufferingDebounceTimer.isActive() && !group.m_tellAgainTimer.isActive();
    }
};
} // namespace Spool

namespace {
using Access = GroupPlaybackControllerTestAccess;
using SpoolTests::require;
using SpoolTests::waitUntil;

// Hands over all that is posted to this thread, and what comes of it: one
// round leaves whatever is posted during it to the next.
void deliver()
{
    struct Counter final : QObject {
        int events = 0;
        bool eventFilter(QObject *, QEvent *) override
        {
            ++events;
            return false;
        }
    } counter;
    qApp->installEventFilter(&counter);
    do {
        counter.events = 0;
        QCoreApplication::sendPostedEvents();
    } while (counter.events > 0);
}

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
    let heldClock = null;
    let releaseClock = null;
    let refusing = false;
    let holdingSends = false;
    let heldSends = [];
    let heldLeave = null;
    let releaseHeldLeave = null;
    let held = false;
    // What a group's server knows of this member, and how badly it is reached.
    let server = {ignored: false, entry: '', ready: false};
    let trouble = 0;
    let playing = '';
    let happened = 0; // whatever has an answer that may lead to more
    let mistaken = '';
    const random = () => (seed = (seed * 48271) % 2147483647) / 2147483647;
    let seed = 1;
    const take = args => {
        if (args.action === 'ignoreWait') server.ignored = args.value;
        if (args.action !== 'buffering') return;
        server.entry = args.entryId;
        server.ready = !args.buffering;
    };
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
            ++happened;
            actions.push(args);
            if (args.action === 'buffering' && !args.buffering && args.entryId !== playing)
                mistaken = args.entryId + ' while playing ' + playing;
            if (args.action === refusing) throw new Error('http_503');
            const luck = random();
            if (luck < trouble) {
                // Refused, taken with the answer lost, or slow in any order
                // and then one of these or fine.
                if (luck < trouble / 4) throw new Error('http_503');
                if (luck < trouble / 2) { take(args); throw new Error('timeout'); }
                const early = luck < trouble * 3 / 4;
                const fails = random() < 0.5;
                if (early) take(args);
                // An account has eight operations at a time. One is for the
                // lookup and one for the test, or nothing could let these go.
                if (heldSends.length === 6) heldSends.shift()();
                return new Promise((resolve, reject) => heldSends.push(() => {
                    if (fails) return reject(new Error(early ? 'timeout' : 'http_503'));
                    if (!early) take(args);
                    resolve({});
                }));
            }
            take(args);
            if (refusing === true) throw new Error('http_403');
            if (holdingSends) return new Promise((resolve, reject) =>
                heldSends.push(lost => lost ? reject(new Error('timeout')) : resolve({})));
            return {};
        },
        holdSends(args) {
            ++happened;
            holdingSends = Boolean(args.value);
            if (!holdingSends) heldSends.splice(0).forEach(fn => fn(args.lost));
            return {};
        },
        reach(args) {
            ++happened;
            trouble = args.trouble;
            if (args.seed) seed = args.seed;
            if (!trouble) heldSends.splice(0).forEach(fn => fn());
            else if (heldSends.length) heldSends.splice(Math.floor(random() * heldSends.length), 1)[0]();
            return {};
        },
        serverForgets() { server = {ignored: false, entry: '', ready: false}; return {}; },
        plays(args) { playing = args.entry; return {}; },
        begin() { actions.length = 0; mistaken = ''; return {}; },
        serverKnows() { return {ignored: server.ignored, entry: server.entry, ready: server.ready,
            mistaken: mistaken, happened: happened}; },
        refuse(args) { refusing = args.value; return {}; },
        holdClock() { heldClock = new Promise(resolve => releaseClock = resolve); return {}; },
        releaseClock() { releaseClock(); return {}; },
        clock() {
            if (refusing === true) throw new Error('http_503');
            if (!heldClock) return {received: 0, sent: 0};
            return heldClock.then(() => {
                const now = Date.now();
                return {received: now, sent: now};
            });
        },
        stats() { return {actions: actions, pending: pending.length, completed: completed}; },
        holdItems() { held = true; return {}; },
        findItems() { held = false; return this.releaseItems(); },
        releaseItems() { ++happened; const calls = pending; pending = []; calls.forEach(resolve => resolve()); return {}; },
        items(args) {
            ++happened;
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
    void set(const QString& method, bool value)
    {
        QCoro::waitFor(hub->call(account, method, { { QStringLiteral("value"), value } }));
    }
    QVariantMap server()
    {
        return QCoro::waitFor(hub->call(account, QStringLiteral("serverKnows")));
    }
    // Goes on once nothing is under way but what the server holds back, and
    // says what it knows then. Its answers arrive in the order of the
    // questions: once it finds that nothing happened since it was asked
    // before, all answers until then have arrived and led to nothing new.
    // An answer that is there before it is waited for comes back without the
    // event loop, so those before it have to be handed over here.
    QVariantMap settle()
    {
        while (true) {
            const QVariantMap now = server();
            deliver();
            const QVariant before = std::exchange(settledAt, now.value(QStringLiteral("happened")));
            if (before == settledAt)
                return now;
        }
    }
    QVariant settledAt;
    QVariantMap startEvent(qint64 at, int index, const char *reason)
    {
        QVariantMap update = queueEvent(at, index);
        update.insert(QStringLiteral("reason"), QLatin1String(reason));
        return update;
    }
    void state(const QString& state, const QString& reason)
    {
        event({ { QStringLiteral("type"), QStringLiteral("state") }, { QStringLiteral("state"), state },
            { QStringLiteral("reason"), reason } });
    }
    // The server holds this member for another that ran out of data.
    void hold()
    {
        state(QStringLiteral("Playing"), QStringLiteral("Unpause"));
        command(QStringLiteral("unpause"), 100'000'000);
        state(QStringLiteral("Waiting"), QStringLiteral("Buffer"));
        command(QStringLiteral("pause"), 100'000'000);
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

void onlyOtherMembersComeAndGo()
{
    Fixture f;
    QStringList notices;
    QObject::connect(f.group.get(), &GroupPlaybackController::membershipNotice, f.group.get(),
        [&](const QString& text) { notices.append(text); });
    f.join();
    const auto member = [&](const char *event, const char *name) {
        f.event({ { QStringLiteral("type"), QLatin1String(event) }, { QStringLiteral("name"), QLatin1String(name) } });
    };
    f.event(
        { { QStringLiteral("type"), QStringLiteral("joined") }, { QStringLiteral("groupId"), QStringLiteral("room") },
            { QStringLiteral("participants"), QStringList { QStringLiteral("Ben") } } });
    member("participantJoined", "Ben");
    member("participantJoined", "Fixture");
    Access::deliverNotice(*f.group);
    require(notices.isEmpty(), "no notice for the initial roster, repeats or this viewer");
    member("participantJoined", "Anna");
    member("participantJoined", "Anna");
    require(notices.isEmpty(), "joins wait for the rest of the batch");
    Access::deliverNotice(*f.group);
    require(notices == QStringList { QStringLiteral("Anna joined") }, "one notice for a new member");
    notices.clear();
    member("participantLeft", "Ben");
    member("participantLeft", "Fixture");
    Access::deliverNotice(*f.group);
    require(notices == QStringList { QStringLiteral("Ben left") }, "only the other member leaves");
    f.event({ { QStringLiteral("type"), QStringLiteral("participants") },
        { QStringLiteral("participants"), QStringList { QStringLiteral("Ben"), QStringLiteral("Chris") } } });
    Access::deliverNotice(*f.group);
    require(
        notices.size() == 2 && notices.last() == QStringLiteral("2 people joined · Anna left"), "one notice per batch");
    member("participantJoined", "Dana");
    f.group->leaveGroup();
    Access::deliverNotice(*f.group);
    require(notices.size() == 2, "nothing from the old group after leaving");
}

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
    require(error.contains(QStringLiteral("can’t play")) && f.group->enabled(),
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
    f.group->requestRelativeSeek(10);
    f.group->requestRelativeSeek(10);
    require(f.lastAction().value("positionTicks") == "300000000" && f.player->positionSeconds() == 10,
        "two skips add up before the first group echo without moving the player");
    require(f.group->pendingSeekSeconds() == 30, "the thumb holds the sum of both jumps");
    f.command(QStringLiteral("seek"), 200'000'000);
    require(f.group->pendingSeekSeconds() == 30, "an older echo leaves the latest jump in place");
    f.group->requestSeek(-10);
    require(f.player->positionSeconds() == 20
            && f.lastAction().value(QStringLiteral("positionTicks")) == QStringLiteral("0"),
        "seek publishes clamped ticks without changing local position before echo");
    const int seeks = f.actionCount(QStringLiteral("seek"));
    f.group->requestSeek(std::numeric_limits<double>::quiet_NaN());
    f.group->requestSeek(std::numeric_limits<double>::infinity());
    require(f.actionCount(QStringLiteral("seek")) == seeks, "nonfinite seek cannot reach the provider");
    f.command(QStringLiteral("seek"), 0);
    require(f.group->pendingSeekSeconds() < 0, "the last echo hands the clock back to the player");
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
        f.group->press();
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
    f.event(f.queueEvent(3000, 0));
    waitUntil([&] { return requests == 1; }, "somebody else choosing another film does");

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
    require(refused, "the fixture refuses");
    f.group->endPress();
    // The last film had been requested but never opened. Let the group
    // resume it before another member's choice can overtake its lookup.
    waitUntil([&] { return requests == 3 && f.queue->currentItem().id == scoped("c"); },
        "a refused press returns to the group's film");
    f.event(f.queueEvent(6000));
    waitUntil([&] { return requests == 4 && f.queue->currentItem().id == scoped("b"); },
        "so the next one is somebody else's");
}

// Only the newest press here is waited for, and what was called off opens
// nothing. Everything else the group's queue says is followed.
void newestPressCounts(const char *only, bool foundBeforePress = false)
{
    Fixture f;
    f.join();
    int requests = 0;
    qint64 start = -1;
    QObject::connect(f.group.get(), &GroupPlayback::queuePlaybackRequested, f.group.get(), [&](qint64 ticks) {
        ++requests;
        start = ticks;
    });
    QStringList failures;
    QObject::connect(f.group.get(), &GroupPlaybackController::queueItemFailed, f.group.get(),
        [&](const QString&, const std::exception_ptr&) { failures.append(QStringLiteral("failed")); });
    const auto send = [&](const char *id) {
        f.group->press();
        f.group->requestUnpauseWhenReady();
        return f.group->publishQueue({ f.hub->scoped(f.account, QString::fromLatin1(id)) }, 0, 0);
    };
    const auto publish = [&](const char *id) {
        try {
            QCoro::waitFor(send(id));
        } catch (const std::exception&) {
            return false;
        }
        return true;
    };
    const auto answer = [&](const char *id, qint64 at = 0, QVariantMap event = {}) {
        const QString item = QString::fromLatin1(id);
        event.insert({ { QStringLiteral("type"), QStringLiteral("queue") }, { QStringLiteral("index"), 0 },
            { QStringLiteral("positionTicks"), QStringLiteral("0") },
            { QStringLiteral("items"),
                QVariantList { QVariantMap { { QStringLiteral("itemId"), item },
                    { QStringLiteral("entryId"), QStringLiteral("entry-") + item } } } } });
        if (at > 0)
            event.insert(QStringLiteral("at"), at);
        f.event(event);
    };
    const auto settle = [&] {
        for (int round = 0; round < 3; ++round) {
            f.actions();
            QCoreApplication::sendPostedEvents();
        }
    };
    const auto call = [&](const char *name, QVariantMap arguments = {}) {
        QCoro::waitFor(f.hub->call(f.account, QString::fromLatin1(name), arguments));
    };
    // The film a play has asked for opens, and nothing else holds it up.
    const auto opens = [&](const char *id) {
        Access::opening(*f.player);
        Access::loaded(*f.player, 0, true, f.hub->scoped(f.account, QString::fromLatin1(id)));
        emit f.player->playbackStateChanged();
    };
    const auto chosen = [&](const char *id) {
        return f.queue->currentItem().id == f.hub->scoped(f.account, QString::fromLatin1(id));
    };
    const auto notWaitedFor
        = [&] { return f.lastAction(QStringLiteral("ignoreWait")).value(QStringLiteral("value")).toBool(); };
    const auto is = [&](const char *name) { return qstrcmp(only, name) == 0; };

    if (is("two called off")) {
        publish("a");
        publish("b");
        f.group->cancelPendingPlayback();
        answer("a");
        settle();
        require(requests == 0, "Back stops the first of two films as well");
        answer("b");
        settle();
        require(requests == 0 && !f.group->waitingForPlayback(), "and the second");
        require(notWaitedFor(), "nor does the group wait for a film that does not open here");
    } else if (is("pressed again")) {
        publish("a");
        f.group->cancelPendingPlayback();
        publish("a");
        // The first answer may be lost, so any one of them will do.
        answer("a");
        waitUntil([&] { return requests == 1; }, "a film called off starts once it is pressed again");
        require(chosen("a"), "at the first queue that names it");
    } else if (is("overtaken")) {
        publish("a");
        f.group->cancelPendingPlayback();
        publish("b");
        answer("b", 5000);
        waitUntil([&] { return requests == 1; }, "the wanted film starts");
        answer("a", 4000);
        settle();
        require(requests == 1, "an overtaken answer starts nothing");
    } else if (is("unanswered")) {
        // Queue the timeout for the next turn. Waiting for a send can run
        // that turn, so cancel or deliver the unrelated queue first.
        Access::answerWait(*f.group, 0);
        auto stopped = send("a");
        f.group->cancelPendingPlayback();
        QCoro::waitFor(std::move(stopped));
        deliver();
        require(failures.isEmpty(), "a stopped play that nobody answers says nothing");
        answer("a");
        settle();
        require(requests == 0, "and its answer starts nothing, however late");
        auto unanswered = send("b");
        answer("c");
        require(requests == 0 && f.group->waitingForPlayback(), "somebody's film does not take the place of a press");
        QCoro::waitFor(std::move(unanswered));
        waitUntil([&] { return failures.size() == 1; }, "a press that nobody answers says so");
        waitUntil([&] { return requests == 1 && chosen("c"); }, "and then this member is where the group is");
        answer("b");
        waitUntil([&] { return requests == 2 && chosen("b"); }, "even if that is the late answer");
    } else if (is("refused")) {
        call("refuse", { { QStringLiteral("value"), true } });
        require(!publish("a"), "the fixture refuses");
        f.group->endPress();
        require(!f.group->waitingForPlayback(), "nobody waits for what was refused");
        answer("b");
        waitUntil([&] { return requests == 1; }, "and the group is followed");
    } else if (is("repeat after Back")) {
        publish("a");
        f.group->cancelPendingPlayback();
        answer("a");
        answer("a", 0, { { QStringLiteral("repeatMode"), QStringLiteral("RepeatAll") } });
        settle();
        require(requests == 0 && f.group->repeatMode() == QStringLiteral("RepeatAll"),
            "a member changing Repeat does not undo Back");
    } else if (is("stale answer")) {
        publish("a");
        f.group->cancelPendingPlayback();
        answer("b", 3000);
        waitUntil([&] { return requests == 1; }, "somebody starts another film");
        opens("b");
        publish("a");
        answer("a", 2000);
        settle();
        require(requests == 1 && f.group->waitingForPlayback(), "an old answer does not take the new press's place");
        answer("a", 4000);
        waitUntil([&] { return requests == 2 && chosen("a"); }, "the press is answered by its own queue");
        opens("a");
        f.command(QStringLiteral("unpause"), 0, { { QStringLiteral("entryId"), QStringLiteral("entry-a") } });
        require(!f.group->waitingForPlayback(), "and nothing waits any more");
    } else if (is("lost reply")) {
        call("holdSends", { { QStringLiteral("value"), true } });
        f.group->press();
        auto sent = f.group->publishQueue({ f.hub->scoped(f.account, QStringLiteral("a")) }, 0, 0);
        settle();
        f.group->cancelPendingPlayback();
        call("holdSends", { { QStringLiteral("value"), false }, { QStringLiteral("lost"), true } });
        try {
            QCoro::waitFor(std::move(sent));
        } catch (const std::exception&) {
        }
        answer("a");
        settle();
        require(requests == 0, "Back holds, although the reply was lost and the clock is not set");
    } else if (is("taken and lost")) {
        call("holdSends", { { QStringLiteral("value"), true } });
        call("holdItems");
        f.group->press();
        auto sent = f.group->publishQueue({ f.hub->scoped(f.account, QStringLiteral("a")) }, 0, 0);
        settle();
        answer("a");
        call("holdSends", { { QStringLiteral("value"), false }, { QStringLiteral("lost"), true } });
        bool threw = false;
        try {
            QCoro::waitFor(std::move(sent));
        } catch (const std::exception&) {
            threw = true;
        }
        require(!threw && failures.isEmpty(), "a play the group has answered does not fail with its reply");
        call("findItems");
        waitUntil([&] { return requests == 1; }, "and opens");
    } else if (is("another group")) {
        publish("a");
        f.group->cancelPendingPlayback();
        answer("a", 12'000);
        f.group->leaveGroup();
        f.join();
        answer("b", 11'000);
        waitUntil([&] { return requests == 1; }, "the next group's film was started before the last one's");
        f.group->leaveGroup();
        f.join();
        answer("a", 10'500);
        waitUntil([&] { return requests == 2; }, "and what was called off there may play here");
    } else if (is("late answer")) {
        publish("a");
        f.group->cancelPendingPlayback();
        publish("b");
        call("holdItems");
        answer("b", 2000);
        answer("a", 3000);
        call("findItems");
        waitUntil([&] { return requests > 0; }, "the film the group is at opens");
        settle();
        require(requests == 1, "and that one alone");
        const bool atA = chosen("a");
        opens(atA ? "a" : "b");
        require(f.lastAction(QStringLiteral("buffering")).value(QStringLiteral("entryId"))
                == (atA ? QStringLiteral("entry-a") : QStringLiteral("entry-b")),
            "the group hears about the film that opened");
        f.command(QStringLiteral("seek"), 300'000'000, { { QStringLiteral("entryId"), QStringLiteral("entry-a") } });
        require((f.player->positionSeconds() == 30) == atA, "and its commands reach no other");
    } else if (is("same title twice")) {
        f.event(f.queueEvent(2000, 1));
        waitUntil([&] { return requests == 1; }, "the group plays the row between");
        opens("b");
        for (const char *entry : { "entry-a", "entry-a2" }) {
            f.group->press();
            f.group->requestPlayItem(QString::fromLatin1(entry));
        }
        require(f.actionCount(QStringLiteral("play")) == 2
                && f.lastAction(QStringLiteral("play")).value(QStringLiteral("entryId")) == QStringLiteral("entry-a2"),
            "the other row of the same title is another press");
        f.event(f.startEvent(3000, 0, "SetCurrentItem"));
        settle();
        require(requests == 1, "the first row is no longer waited for");
        f.event(f.startEvent(4000, 2, "SetCurrentItem"));
        waitUntil([&] { return requests == 2; }, "the last one is");
        waitUntil([&] { return f.queue->currentIndex() == 2; }, "so the queue ends after it");
    } else if (is("refused after duplicate")) {
        f.event(f.queueEvent(2000, 0));
        waitUntil([&] { return requests == 1; }, "the first copy opens");
        opens("a");
        f.group->press();
        f.group->requestPlayItem(QStringLiteral("entry-a2"));
        f.event(f.startEvent(3000, 2, "SetCurrentItem"));
        waitUntil([&] { return requests == 2; }, "the second copy is negotiating while the first is on screen");
        f.group->press();
        f.group->requestPlayItem(QStringLiteral("entry-b"));
        f.event({ { QStringLiteral("type"), QStringLiteral("error") } });
        f.settle();
        require(requests == 3 && chosen("a"), "a refused press returns to the second copy");
        opens("a");
        require(f.server().value(QStringLiteral("ready")).toBool(), "the second copy releases the group");
    } else if (is("moved during press") || is("deferred unpause") || is("timer while alone")) {
        answer("a", 2000);
        waitUntil([&] { return requests == 1; }, "the first film opens");
        opens("a");
        const auto command = [&](const char *action, qint64 ticks) {
            f.event({ { QStringLiteral("type"), QStringLiteral("command") },
                { QStringLiteral("entryId"), QStringLiteral("entry-b") },
                { QStringLiteral("command"), QLatin1String(action) }, { QStringLiteral("positionTicks"), ticks } });
        };
        if (is("moved during press")) {
            publish("c");
            answer("b", 3000);
        } else {
            // The lookup may finish inside answer(). In that case the
            // press cancels a playback request, not just the lookup.
            if (!foundBeforePress)
                call("holdItems");
            answer("b", 3000);
            if (foundBeforePress)
                waitUntil([&] { return requests == 2 && chosen("b"); }, "the peer's film is already opening");
            else
                require(Access::lookingUp(*f.group), "the peer's film is still being found");
            command("unpause", 0);
            if (is("deferred unpause"))
                Access::execute(*f.group);
            f.group->press();
            if (is("timer while alone"))
                Access::execute(*f.group);
            require(f.player->paused(), "a command whose time has come leaves the old film alone");
        }
        require(!f.group->followsGroup(), "the old film is playing alone");
        command("seek", 6'000'000'000);
        command("pause", 6'000'000'000);
        require(f.player->positionSeconds() == 0, "the old film does not follow the new one");
        const int before = foundBeforePress ? 2 : 1;
        require(requests == before && start == 0, "nothing else opens before the refusal");
        f.event({ { QStringLiteral("type"), QStringLiteral("error") } });
        if (!foundBeforePress && !is("moved during press"))
            call("findItems");
        waitUntil([&] { return requests == before + 1 && chosen("b"); }, "a refusal opens the peer's film");
        require(f.group->followsGroup(), "the peer's film follows the group again");
        require(start == 6'000'000'000, "the peer's film opens at the latest pause");
        Access::opening(*f.player);
        Access::loaded(*f.player, start / 1e7, true, f.hub->scoped(f.account, QStringLiteral("b")));
        emit f.player->playbackStateChanged();
        require(f.player->paused() && f.player->positionSeconds() == 600,
            "the latest pause supersedes an unpause deferred until the film opens");
    } else if (is("alone")) {
        f.event(f.queueEvent(2000, 0));
        waitUntil([&] { return requests == 1; }, "the group plays a film");
        opens("a");
        f.group->press();
        f.group->requestPlayItem(QStringLiteral("entry-b"));
        f.group->cancelPendingPlayback();
        f.event(f.startEvent(3000, 1, "SetCurrentItem"));
        settle();
        require(requests == 1 && notWaitedFor(), "a row called off opens nothing, and the group goes on without us");
        const int sent = f.actionCount(QStringLiteral("unpause")) + f.actionCount(QStringLiteral("pause"));
        f.group->requestPause(false);
        require(!f.player->paused() && !f.group->waitingForPlayback(), "the film still on screen plays by itself");
        f.command(QStringLiteral("pause"), 0, { { QStringLiteral("entryId"), QStringLiteral("entry-b") } });
        f.state(QStringLiteral("Waiting"), QStringLiteral("Unpause"));
        require(!f.player->paused() && !f.group->waitingForPlayback()
                && sent == f.actionCount(QStringLiteral("unpause")) + f.actionCount(QStringLiteral("pause")),
            "neither hears of the other");
    } else if (is("edited meanwhile")) {
        f.event(f.queueEvent(2000, 0));
        waitUntil([&] { return requests == 1; }, "the group plays the first of three rows");
        opens("a");
        waitUntil([&] { return f.queue->count() == 3; }, "all of them are shown");
        const auto stalls = [&] {
            int count = 0;
            for (const auto& value : f.actions())
                count += value.toMap().value(QStringLiteral("buffering")).toBool();
            return count;
        };
        const int stalled = stalls();
        // The second time the server only says again where the group is.
        qint64 at = 2000;
        for (const char *reason : { "RemoveItems", "SetCurrentItem" }) {
            f.group->press();
            f.group->requestPlayItem(QStringLiteral("entry-b"));
            QVariantMap edited = f.startEvent(++at, 0, reason);
            QVariantList rows = edited.value(QStringLiteral("items")).toList();
            rows.resize(at == 2001 ? 2 : 1);
            edited.insert(QStringLiteral("items"), rows);
            f.event(edited);
            f.group->endPress();
            waitUntil([&] { return f.queue->count() == rows.size(); }, "a failed press leaves the group's own queue");
            settle();
            require(requests == 1 && f.player->fileLoaded() && !f.group->waitingForPlayback() && stalls() == stalled,
                "and the film on screen plays on, with nobody waiting for it");
        }
    } else {
        require(false, "a known case");
    }
}

void groupClockJump()
{
    {
        Fixture f;
        f.join();
        Access::drift(*f.group, *f.player, 200);
        f.set("refuse", true);
        Access::wake(*f.group, 3600000, 1000);
        waitUntil([&] { return Access::retrying(*f.group); }, "retry a failed clock sample after wake");
    }
    for (const auto [wall, steady] :
        { std::pair { 3'600'000, 1000 }, std::pair { -3'600'000, 1000 }, std::pair { 3'600'000, 3'600'000 } }) {
        Fixture f;
        f.join();
        QCoro::waitFor(f.hub->call(f.account, QStringLiteral("holdClock")));
        Access::drift(*f.group, *f.player, 200);
        Access::wake(*f.group, wall, steady);
        require(f.player->positionSeconds() == 10 && f.group->clockOffsetMs() == 0 && !f.group->playbackDiffValid()
                && f.player->effectivePlaybackSpeed() == 1,
            "a clock jump drops the old command and offset without moving the film");
        f.command("seek", 200'000'000);
        require(f.player->positionSeconds() == 10, "a new command waits for a fresh clock sample");
        QCoro::waitFor(f.hub->call(f.account, QStringLiteral("releaseClock")));
        waitUntil([&] { return f.player->positionSeconds() == 20; }, "the server answers and the new seek lands");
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
    int asked = 0;
    const auto asking
        = QObject::connect(f.player.get(), &PlayerController::seekRequested, f.player.get(), [&] { ++asked; });
    Access::drift(*f.group, *f.player, 1000);
    require(f.group->syncMethod().startsWith(QStringLiteral("Skip")) && f.player->positionSeconds() == 11,
        "large clock drift seeks to the clock-derived target");
    require(asked == 0, "but nobody asked for it, so a finger choosing a place keeps its seek");
    f.player->seek(12);
    require(asked == 1, "as a seek somebody makes does not");
    QObject::disconnect(asking);
    f.group->requestUnpauseWhenReady();
    f.event({ { QStringLiteral("type"), QStringLiteral("left") } });
    require(!f.group->enabled() && !f.group->waitingForPlayback() && !f.group->playbackDiffValid()
            && f.group->syncMethod() == QStringLiteral("None") && f.player->effectivePlaybackSpeed() == 1.5
            && Access::timersStopped(*f.group),
        "server disconnect restores user's speed and clears synchronization state");
}

// One member runs out of data. The group waits for it, and takes its place in
// the film as the group's when it can go on: it must not skip what it missed.
void groupSeekWaitsForTheRightMember()
{
    Fixture f;
    f.join();
    Access::loaded(*f.player, 10, true);
    f.state(QStringLiteral("Waiting"), QStringLiteral("Seek"));
    Access::setSeeking(*f.player, true);
    f.state(QStringLiteral("Waiting"), QStringLiteral("Buffer"));
    require(!f.group->waitingForPlayback(), "the player still seeking is not waiting for the group");
    Access::setSeeking(*f.player, false);
    require(f.group->waitingForPlayback(), "a player that has arrived waits for the others");
    Access::setBuffering(*f.player, true);
    require(!f.group->waitingForPlayback(), "the device out of data is the one holding up the group");
    Access::setBuffering(*f.player, false);
    require(f.group->waitingForPlayback(), "the ready member waits for the group again");
}

void groupWaitsForStalledMember()
{
    Fixture f;
    f.join();
    Access::loaded(*f.player, 10);
    Access::setBuffering(*f.player, false);
    const int before = f.actionCount(QStringLiteral("buffering"));
    Access::stall(*f.group, *f.player, 6000);
    require(f.actionCount(QStringLiteral("buffering")) == before,
        "a stop shorter than a second is not the group's concern");
    waitUntil(
        [&] { return f.actionCount(QStringLiteral("buffering")) == before + 1; }, "the group hears of a longer one");
    QVariantMap told = f.lastAction(QStringLiteral("buffering"));
    require(told.value(QStringLiteral("buffering")).toBool() && told.value(QStringLiteral("playing")).toBool(),
        "this member waits for data, it did not pause");
    Access::setBuffering(*f.player, false);
    told = f.lastAction(QStringLiteral("buffering"));
    require(f.actionCount(QStringLiteral("buffering")) == before + 2
            && !told.value(QStringLiteral("buffering")).toBool() && told.value(QStringLiteral("playing")).toBool(),
        "the group hears at once that it can go on");
    Access::correct(*f.group);
    require(std::abs(f.player->positionSeconds() - 10) < 0.5 && f.group->syncMethod() == QStringLiteral("None"),
        "the group resumes from this member's place, so nothing is skipped");

    // A seek made while paused may last until the command that resumes the
    // film: with that on its way there is nothing to wait for. The second is
    // stretched here, so that a slow machine cannot use it up.
    QTimer& patience = Access::patience(*f.group);
    require(patience.interval() == 1000, "a stop may last a second");
    patience.setTimerType(Qt::PreciseTimer);
    patience.setInterval(60'000);
    const int quiet = f.actionCount(QStringLiteral("buffering"));
    Access::setBuffering(*f.player, true);
    QElapsedTimer elapsed;
    elapsed.start();
    const qint64 due = elapsed.elapsed() + patience.remainingTime();
    SpoolTests::turn(301);
    f.event({ { QStringLiteral("type"), QStringLiteral("command") },
        { QStringLiteral("command"), QStringLiteral("unpause") },
        { QStringLiteral("positionTicks"), QStringLiteral("100000000") } });
    const int left = patience.remainingTime();
    require(left + elapsed.elapsed() > due + 200 && f.actionCount(QStringLiteral("buffering")) == quiet,
        "a command gives the member time to follow it");
    patience.setInterval(0);
    waitUntil([&] { return f.actionCount(QStringLiteral("buffering")) == quiet + 1; }, "but no longer than a second");
    Access::setBuffering(*f.player, false);

    // The others: held by the server, and told why.
    f.event(
        { { QStringLiteral("type"), QStringLiteral("state") }, { QStringLiteral("state"), QStringLiteral("Waiting") },
            { QStringLiteral("reason"), QStringLiteral("Buffer") } });
    f.command(QStringLiteral("pause"), 100'000'000);
    require(f.group->waitingForPlayback(), "a film held for another member shows that it waits");
    f.command(QStringLiteral("unpause"), 100'000'000);
    require(!f.group->waitingForPlayback(), "and stops saying so when it goes on");
}

// Whoever stops watching, for whatever reason, must not leave the others
// waiting, neither now nor the next time the group waits for everyone.
void stoppedMemberIsNotWaitedFor()
{
    const QString ignore = QStringLiteral("ignoreWait");
    const auto ignored = [&](Fixture& f) { return f.lastAction(ignore).value(QStringLiteral("value")).toBool(); };
    Fixture f;
    const QString item = f.hub->scoped(f.account, QStringLiteral("b"));
    f.join();
    f.event(f.queueEvent());
    waitUntil([&] { return f.queue->count() == 3; }, "the group's queue arrives");
    Access::loaded(*f.player);
    emit f.player->playbackStateChanged();
    Access::setBuffering(*f.player, true);
    waitUntil(
        [&] { return f.lastAction().value(QStringLiteral("buffering")).toBool(); }, "the group waits for this one");
    require(f.actionCount(ignore) == 0, "a member that plays is waited for");
    Access::ended(*f.player, item, false);
    require(f.actionCount(ignore) == 1 && ignored(f), "a playback that fails releases the others at once");
    f.group->cancelPendingPlayback();
    require(f.actionCount(ignore) == 1, "and says so once");
    Access::loaded(*f.player);
    emit f.player->playbackStateChanged();
    require(f.actionCount(ignore) == 2 && !ignored(f) && !f.group->ignoreWait(),
        "a member that plays again is waited for again");

    // The next item normally follows by itself; without one the group is told.
    Access::ended(*f.player, item, true);
    require(f.actionCount(QStringLiteral("next")) == 1 && f.actionCount(ignore) == 2, "an end asks for the next item");
    waitUntil(
        [&] { return f.actionCount(ignore) == 3 && ignored(f); }, "with nothing to follow it stops being waited for");

    QVariantMap missing = f.queueEvent(3000, 0);
    missing.insert(QStringLiteral("items"),
        QVariantList { QVariantMap { { QStringLiteral("itemId"), QStringLiteral("missing") },
            { QStringLiteral("entryId"), QStringLiteral("entry-m") } } });
    f.event(f.queueEvent(2500, 0));
    waitUntil([&] { return f.actionCount(ignore) == 4 && !ignored(f); }, "a new item is waited for from its start");
    f.event(missing);
    waitUntil([&] { return f.actionCount(ignore) == 5 && ignored(f); }, "an item that is not here is not waited for");

    // The viewer's own choice survives a stop and a start.
    f.group->setIgnoreWait(true);
    const int choices = f.actionCount(ignore);
    const int starts = f.actionCount(QStringLiteral("buffering"));
    f.event(f.queueEvent(4000, 0));
    waitUntil([&] { return f.actionCount(QStringLiteral("buffering")) > starts; }, "the next item starts");
    require(
        f.group->ignoreWait() && f.actionCount(ignore) == choices && ignored(f), "Don't wait for me stays as chosen");

    // Stop through the app, while the film is only being fetched.
    Fixture g;
    g.group.reset();
    AppController app(&g.database, g.hub.get(), nullptr, g.player.get());
    app.group()->joinGroup(g.hub->scoped(g.account, QStringLiteral("room")));
    waitUntil([&] { return app.group()->enabled(); }, "app group joins");
    Access::loaded(*g.player);
    app.group()->handleEvent(g.account,
        { { QStringLiteral("type"), QStringLiteral("command") },
            { QStringLiteral("command"), QStringLiteral("stop") } });
    Access::execute(*app.group());
    require(!g.player->sessionActive() && g.actionCount(ignore) == 0, "a group that stops waits for nobody");
    app.stopPlayback();
    require(g.actionCount(ignore) == 1 && ignored(g), "Stop and Back release the others at once");
}

// The server holds everyone for a member it takes to be out of data, so what
// it was told has to have arrived.
void lostMessagesAreRepeated()
{
    Fixture f;
    const QString buffering = QStringLiteral("buffering");
    f.join();
    Access::loaded(*f.player);
    // The debounce duration is checked in groupWaitsForStalledMember.
    Access::patience(*f.group).setInterval(0);
    Access::setBuffering(*f.player, true);
    waitUntil([&] { return f.lastAction(buffering).value(buffering).toBool(); }, "the group hears of a stall");
    int told = f.actionCount(buffering);
    f.set(QStringLiteral("refuse"), true);
    Access::setBuffering(*f.player, false);
    require(f.actionCount(buffering) == told + 1, "the member can go on, but the server does not take it");
    QElapsedTimer elapsed;
    elapsed.start();
    emit f.player->playbackStateChanged();
    require(f.actionCount(buffering) == told + 1, "nothing repeats it at once");
    f.set(QStringLiteral("refuse"), false);
    waitUntil([&] { return f.actionCount(buffering) > told + 1; }, "it is told again");
    require(elapsed.elapsed() > 1000 && f.actionCount(buffering) == told + 2
            && !f.lastAction(buffering).value(buffering).toBool(),
        "after a pause, once, and as it is now");

    // Two messages under way at once may arrive in either order.
    told = f.actionCount(buffering);
    f.set(QStringLiteral("holdSends"), true);
    Access::setBuffering(*f.player, true);
    waitUntil([&] { return f.actionCount(buffering) == told + 1; }, "another stall is on its way");
    Access::setBuffering(*f.player, false);
    require(f.actionCount(buffering) == told + 2, "its end overtakes it");
    f.set(QStringLiteral("holdSends"), false);
    waitUntil([&] { return f.actionCount(buffering) == told + 3; }, "so the end is told once more");
    require(!f.lastAction(buffering).value(buffering).toBool(), "the member is ready");

    f.event({ { QStringLiteral("type"), QStringLiteral("connected") } });
    require(f.actionCount(buffering) == told + 4 && !f.lastAction(buffering).value(buffering).toBool(),
        "a new connection hears the present state");
    SpoolTests::turn(2501);
    require(f.actionCount(buffering) == told + 4, "once");
}

// Between a queue change and the new film there is a lookup and a start, and
// either can take seconds. The group waits for this member through all of it.
void nextItemIsWaitedForFromItsAnnouncement()
{
    const QString ignore = QStringLiteral("ignoreWait");
    const QString buffering = QStringLiteral("buffering");
    const QString entry = QStringLiteral("entryId");
    Fixture f;
    f.join();
    f.event(f.queueEvent());
    waitUntil([&] { return f.queue->count() == 3; }, "the group's queue arrives");
    Access::loaded(*f.player);
    emit f.player->playbackStateChanged();
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("holdItems")));
    Access::ended(*f.player, f.hub->scoped(f.account, QStringLiteral("b")), true);
    f.event(f.startEvent(3000, 2, "NextItem"));
    SpoolTests::turn(2301);
    require(f.actionCount(ignore) == 0, "a slow lookup is not a member that stopped");
    require(f.lastAction(buffering).value(entry) == QStringLiteral("entry-a2")
            && f.lastAction(buffering).value(buffering).toBool()
            && f.lastAction(buffering).value(QStringLiteral("positionTicks")) == QStringLiteral("120000000"),
        "the group hears at once that this member is not ready for the new film");

    // The first film is still on screen when the connection comes back.
    Access::loaded(*f.player, 0, true);
    f.event({ { QStringLiteral("type"), QStringLiteral("connected") } });
    require(f.lastAction(buffering).value(entry) == QStringLiteral("entry-a2")
            && f.lastAction(buffering).value(buffering).toBool(),
        "the old film's readiness is not the new one's");

    // Found, but not open yet, and what was said about it was refused.
    f.set(QStringLiteral("refuse"), true);
    f.event({ { QStringLiteral("type"), QStringLiteral("connected") } });
    f.set(QStringLiteral("refuse"), false);
    int told = f.actionCount(buffering);
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("findItems")));
    waitUntil([&] { return f.actionCount(buffering) > told; }, "it is told again before the film opens");
    require(f.lastAction(buffering).value(buffering).toBool(), "and is still not ready");
    emit f.player->playbackStateChanged();
    require(f.lastAction(buffering).value(buffering).toBool(), "the old film going on does not make it ready");
    Access::opening(*f.player);
    Access::loaded(*f.player, 12);
    emit f.player->playbackStateChanged();
    require(f.lastAction(buffering).value(entry) == QStringLiteral("entry-a2")
            && !f.lastAction(buffering).value(buffering).toBool(),
        "the open film does");

    // Stopped, then back for another film, but the server refuses to wait
    // again and the connection is replaced before that can be repeated.
    f.group->cancelPendingPlayback();
    Access::ended(*f.player, f.hub->scoped(f.account, QStringLiteral("a")), false);
    require(f.server().value(QStringLiteral("ignored")).toBool(), "a stopped member is not waited for");
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("refuse"), { { QStringLiteral("value"), ignore } }));
    f.event(f.startEvent(4000, 1, "SetCurrentItem"));
    waitUntil([&] { return f.queue->currentIndex() == 1; }, "the next film is found");
    Access::loaded(*f.player);
    emit f.player->playbackStateChanged();
    f.set(QStringLiteral("refuse"), false);
    f.event({ { QStringLiteral("type"), QStringLiteral("connected") } });
    require(!f.server().value(QStringLiteral("ignored")).toBool(), "the new connection hears that it follows again");
}

// Any order of events, over a connection that refuses, loses and delays, ends
// with a server that knows how things stand here. Every step ends before the
// next begins, so a seed is the same walk on every machine; what overlaps does
// so because the server holds it back.
void serverKnowsHowThingsStand()
{
    Fixture f;
    f.join();
    Access::stopTime(*f.group);
    bool starting = false;
    QObject::connect(f.group.get(), &GroupPlayback::queuePlaybackRequested, f.group.get(), [&] { starting = true; });
    const QStringList items { QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("a") };
    const QStringList entries { QStringLiteral("entry-a"), QStringLiteral("entry-b"), QStringLiteral("entry-a2") };
    const auto call = [&](const char *method, const QVariantMap& args = {}) {
        QCoro::waitFor(f.hub->call(f.account, QLatin1String(method), args));
    };
    // The server learns what is on screen with the change itself: nothing this
    // member says comes between the two.
    const auto plays = [&](const QString& entry, const std::function<void()>& change) {
        auto told = f.hub->call(f.account, QStringLiteral("plays"), { { QStringLiteral("entry"), entry } });
        change();
        QCoro::waitFor(std::move(told));
    };
    qint64 at = 10'000;
    bool stopped = false;
    bool opened = false;
    // Stopped before it opened: it stays closed until another film is chosen.
    QString calledOff;
    for (int seed = 1; seed <= 500; ++seed) {
        call("begin");
        call("reach", { { QStringLiteral("trouble"), 0.6 }, { QStringLiteral("seed"), seed * 7919 } });
        QRandomGenerator random(seed);
        int index = 0;
        QStringList story;
        const auto start = [&](const char *reason) {
            index = int(random.bounded(3));
            stopped = items.at(index) == calledOff;
            if (!stopped)
                calledOff.clear();
            starting = opened = false;
            // The film of another entry says nothing about this one.
            plays({}, [&] { f.event(f.startEvent(++at, index, reason)); });
        };
        const auto end
            = [&](bool reachedEnd) { Access::ended(*f.player, f.hub->scoped(f.account, items.at(index)), reachedEnd); };
        const auto open = [&] {
            if (!starting)
                return;
            starting = false;
            opened = true;
            Access::opening(*f.player);
            plays(entries.at(index), [&] {
                Access::loaded(*f.player, 10);
                emit f.player->playbackStateChanged();
            });
        };
        Access::ended(*f.player, {}, false);
        start("NewPlaylist");
        f.settle();
        for (int step = 0; step < 14; ++step) {
            const int what = int(random.bounded(12));
            story.append(QString::number(what));
            switch (what) {
            case 0:
                if (!opened)
                    calledOff = items.at(index);
                stopped = true;
                starting = false;
                f.group->cancelPendingPlayback();
                end(false);
                break;
            case 1:
                start("SetCurrentItem");
                break;
            case 2:
                if (f.player->sessionActive() && !starting && !Access::lookingUp(*f.group))
                    end(true);
                start("NextItem");
                break;
            case 3:
            case 4:
                open();
                break;
            case 5:
                if (f.player->fileLoaded())
                    Access::setBuffering(*f.player, !f.player->buffering());
                break;
            case 6:
                call("serverForgets");
                f.event({ { QStringLiteral("type"), QStringLiteral("connected") } });
                break;
            case 7:
                call(random.bounded(2) ? "holdItems" : "findItems");
                break;
            case 8:
                f.command(QStringLiteral("seek"), 100'000'000);
                if (f.player->sessionActive() && f.player->fileLoaded())
                    Access::loaded(*f.player, 10, true);
                emit f.player->playbackStateChanged();
                break;
            case 9:
                Access::hurry(*f.group);
                break;
            case 10:
                f.group->setIgnoreWait(!f.group->ignoreWait());
                break;
            case 11:
                call("reach", { { QStringLiteral("trouble"), 0.6 } });
                break;
            }
            f.settle();
        }
        call("reach", { { QStringLiteral("trouble"), 0 } });
        call("findItems");
        waitUntil([&] { return !Access::lookingUp(*f.group); }, "the lookups end");
        QVariantMap server = f.settle();
        while (Access::hurry(*f.group))
            server = f.settle();
        const auto standing = [](bool unwaited, const QString& entry, bool ready) {
            return QStringLiteral("%1, %2 %3")
                .arg(unwaited ? QStringLiteral("not waited for") : QStringLiteral("waited for"),
                    entry.isEmpty() ? QStringLiteral("no entry") : entry,
                    ready ? QStringLiteral("ready") : QStringLiteral("not ready"));
        };
        const bool ignored = stopped || f.group->ignoreWait();
        // A seek kept for the film's start never lands without a core.
        const bool ready = f.player->sessionActive() && !starting && !f.player->buffering() && !f.player->seeking();
        const QString how = QStringLiteral(" after seed %1: %2\n  the server has: %3\n  it should be: %4%5")
                                .arg(seed)
                                .arg(story.join(QLatin1Char(' ')),
                                    standing(server.value(QStringLiteral("ignored")).toBool(),
                                        server.value(QStringLiteral("entry")).toString(),
                                        server.value(QStringLiteral("ready")).toBool()),
                                    standing(ignored, entries.at(index), ready),
                                    stopped ? QStringLiteral(" (stopped, so the entry does not matter)") : QString());
        const auto check
            = [&](bool right, const QByteArray& message) { require(right, (message + how).toUtf8().constData()); };
        const QString mistaken = server.value(QStringLiteral("mistaken")).toString();
        check(mistaken.isEmpty(), "no film is ready before it is open: " + mistaken.toUtf8());
        check(server.value(QStringLiteral("ignored")).toBool() == ignored,
            "the server waits for this member if it should");
        if (!stopped)
            check(server.value(QStringLiteral("entry")) == entries.at(index)
                    && server.value(QStringLiteral("ready")).toBool() == ready,
                "the server knows whether this member is ready");
        f.group->setIgnoreWait(false);
    }
}

// Skipping the credits asks for the very end, where no film can stand: what is
// left there is played, or an end could not be told from a lost connection.
void groupSeeksToTheEnd()
{
    Fixture f;
    f.join();
    Access::loaded(*f.player);
    emit f.player->playbackStateChanged();
    f.group->requestSeek(600);
    const qint64 asked = f.lastAction().value(QStringLiteral("positionTicks")).toLongLong();
    require(asked == playbackPositionTicks(f.player->reachablePosition(600)) && asked < 6'000'000'000,
        "the group is asked for a place this member can reach");
    // Another client asks for the end itself.
    const int told = f.actionCount(QStringLiteral("buffering"));
    f.command(QStringLiteral("seek"), 6'000'000'000);
    Access::loaded(*f.player, f.player->reachablePosition(600), true);
    emit f.player->playbackStateChanged();
    waitUntil([&] { return f.actionCount(QStringLiteral("buffering")) > told; }, "the member reports from there");
    require(!f.lastAction(QStringLiteral("buffering")).value(QStringLiteral("buffering")).toBool()
            && f.lastAction(QStringLiteral("buffering")).value(QStringLiteral("positionTicks"))
                == QStringLiteral("6000000000"),
        "standing as close as it can counts as being there");
}

// A cut of ten minutes stands at its own end, not at the twelfth minute.
void shorterCopyStandsAtItsOwnEnd()
{
    Fixture f;
    f.join();
    Access::loaded(*f.player);
    emit f.player->playbackStateChanged();
    const int told = f.actionCount(QStringLiteral("buffering"));
    f.command(QStringLiteral("seek"), 7'200'000'000);
    Access::loaded(*f.player, f.player->reachablePosition(720), true);
    emit f.player->playbackStateChanged();
    waitUntil([&] { return f.actionCount(QStringLiteral("buffering")) > told; }, "the member reports from its end");
    require(
        f.lastAction(QStringLiteral("buffering")).value(QStringLiteral("positionTicks")).toLongLong() <= 6'000'000'000,
        "a shorter copy says where it stands");
}

// The film on screen speaks only for the entry it was started for.
void anotherEntrysFilmSaysNothing()
{
    const QString ignore = QStringLiteral("ignoreWait");
    const QString next = QStringLiteral("next");
    Fixture f;
    f.join();
    const auto opens = [&] {
        Access::opening(*f.player);
        Access::loaded(*f.player);
        emit f.player->playbackStateChanged();
    };
    // The next film cannot be had here, and the last one, which had stalled,
    // recovers.
    f.event(f.queueEvent());
    waitUntil([&] { return f.queue->count() == 3; }, "the first film is found");
    opens();
    Access::setBuffering(*f.player, true);
    QVariantMap missing = f.startEvent(3000, 0, "NextItem");
    missing.insert(QStringLiteral("items"),
        QVariantList { QVariantMap { { QStringLiteral("itemId"), QStringLiteral("missing") },
            { QStringLiteral("entryId"), QStringLiteral("entry-missing") } } });
    f.event(missing);
    waitUntil([&] { return f.server().value(QStringLiteral("ignored")).toBool(); }, "a film nobody has here");
    Access::setBuffering(*f.player, false);
    require(f.server().value(QStringLiteral("ignored")).toBool() && !f.server().value(QStringLiteral("ready")).toBool(),
        "the film before it does not speak for it");

    // The same film twice in a row. Another member ends its first copy sooner.
    QVariantMap twice = f.startEvent(4000, 0, "NewPlaylist");
    twice.insert(QStringLiteral("items"),
        QVariantList { QVariantMap { { QStringLiteral("itemId"), QStringLiteral("a") },
                           { QStringLiteral("entryId"), QStringLiteral("copy-1") } },
            QVariantMap { { QStringLiteral("itemId"), QStringLiteral("a") },
                { QStringLiteral("entryId"), QStringLiteral("copy-2") } } });
    f.event(twice);
    waitUntil([&] { return f.queue->count() == 2; }, "the first copy is found");
    opens();
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("holdItems")));
    twice.insert(QStringLiteral("at"), 5000);
    twice.insert(QStringLiteral("index"), 1);
    twice.insert(QStringLiteral("reason"), QStringLiteral("NextItem"));
    f.event(twice);
    const int waited = f.actionCount(ignore);
    Access::ended(*f.player, f.hub->scoped(f.account, QStringLiteral("a")), true);
    require(f.actionCount(next) == 0, "the end of the first copy does not skip the second");
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("findItems")));
    waitUntil([&] { return f.queue->currentIndex() == 1; }, "the second copy is found");
    SpoolTests::turn(2301);
    require(f.actionCount(ignore) == waited, "nor does the first copy's end speak for the second");
    opens();
    Access::ended(*f.player, f.hub->scoped(f.account, QStringLiteral("a")), true);
    require(f.lastAction(next).value(QStringLiteral("entryId")) == QStringLiteral("copy-2"), "its own end does");
}

// The answer to a request arrives when this member is in another group.
void answerFromTheGroupBefore()
{
    const QString ignore = QStringLiteral("ignoreWait");
    Fixture f;
    f.join();
    f.set(QStringLiteral("holdSends"), true);
    f.group->setIgnoreWait(true);
    require(f.actionCount(ignore) == 1, "the first group is asked");
    f.group->leaveGroup();
    f.join();
    const int before = f.actionCount(ignore);
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("holdSends"),
        { { QStringLiteral("value"), false }, { QStringLiteral("lost"), true } }));
    f.settle();
    Access::hurry(*f.group);
    f.settle();
    require(!f.group->ignoreWait() && f.actionCount(ignore) == before, "its late refusal changes nothing in the next");
}

// The provider answers from its own thread and may be done before the member
// who asked goes on.
void refusalBeforeTheAskingReturns()
{
    Fixture f;
    f.join();
    for (const bool wanted : { true, false }) {
        Access::refusingAtOnce(*f.group, [&] { f.group->setIgnoreWait(wanted); });
        require(f.group->ignoreWait() != wanted, "a refusal that is already there reverts the choice");
        f.group->leaveGroup();
        f.join();
        if (wanted)
            f.group->setIgnoreWait(true);
    }
}

// A correction of the drift is over in a moment and not worth a stop. What
// follows it within that moment may be.
void seekAfterACorrectionIsReported()
{
    const QString buffering = QStringLiteral("buffering");
    for (const bool sought : { true, false }) {
        Fixture f;
        f.join();
        f.event(f.queueEvent());
        waitUntil([&] { return f.queue->count() == 3; }, "the film is found");
        Access::loaded(*f.player);
        emit f.player->playbackStateChanged();
        f.command(QStringLiteral("unpause"), 1'000'000'000);
        require(f.player->seeking(), "the member catches up with the group");
        if (sought) {
            f.command(QStringLiteral("seek"), 2'000'000'000);
        } else {
            f.event(f.startEvent(3000, 2, "NextItem"));
            waitUntil([&] { return f.queue->currentIndex() == 2; }, "the next film is found");
            Access::opening(*f.player);
            Access::loaded(*f.player);
            Access::setSeeking(*f.player, true);
        }
        const int told = f.actionCount(buffering);
        SpoolTests::turn(601);
        require(f.actionCount(buffering) >= told && f.lastAction(buffering).value(buffering).toBool(),
            sought ? "a seek somebody asked for is waited for" : "so is the start of another film");
    }
}

// The group starts the film again that is still on screen, and this member
// cannot.
void failedRestartIsNotWaitedFor()
{
    Fixture f;
    f.group.reset();
    AppController app(&f.database, f.hub.get(), nullptr, f.player.get());
    f.group.reset(app.group());
    f.join();
    const auto ignored = [&] { return f.server().value(QStringLiteral("ignored")).toBool(); };
    f.event(f.queueEvent());
    waitUntil(ignored, "a film that cannot be opened is not waited for");
    Access::loaded(*f.player);
    Access::setItem(*f.player, f.hub->scoped(f.account, QStringLiteral("b")));
    emit f.player->playbackStateChanged();
    waitUntil([&] { return !ignored(); }, "the member follows again");
    f.event(f.startEvent(3000, 1, "NextItem"));
    waitUntil([&] { return ignored() || app.playbackRetrying(); }, "nor is one that cannot be started again");
    require(!f.player->sessionActive(), "and it does not go on without the group");
    f.group.release();
}

// While the group waits for somebody the film stands still here too, but
// nobody asked for a pause. When somebody does, it has to outlast the wait.
void pauseDuringAWaitOutlastsIt()
{
    const QString pause = QStringLiteral("pause");
    Fixture f;
    f.group.reset();
    AppController app(&f.database, f.hub.get(), nullptr, f.player.get());
    app.settings()->setValue(QStringLiteral("remote/acceptCommands"), true);
    f.group.reset(app.group());
    f.join();
    const auto remote = [&](const char *command) {
        emit f.hub->accountEvent(
            f.account, QStringLiteral("remote"), { { QStringLiteral("command"), QLatin1String(command) } });
    };
    Access::loaded(*f.player);
    f.hold();
    require(f.player->paused() && f.group->waitingForPlayback(), "held for another member");
    f.group->requestSeek(0);
    require(QMetaObject::invokeMethod(f.group.get(), "requestPause", Q_ARG(bool, false)),
        "the player menu can ask for Play directly");
    require(f.group->waitingForPlayback() && f.actionCount(pause) == 0,
        "Play from the beginning leaves the group free to resume after the wait");
    remote("pause");
    require(f.actionCount(pause) == 1 && !f.group->waitingForPlayback(),
        "a remote Pause during the wait reaches the group");
    remote("pause");
    require(f.actionCount(pause) == 1, "once");
    f.state(QStringLiteral("Waiting"), QStringLiteral("Pause"));
    f.state(QStringLiteral("Waiting"), QStringLiteral("Buffer"));
    require(!f.group->waitingForPlayback(), "a paused film does not wait");
    f.group->requestTogglePause();
    require(f.actionCount(QStringLiteral("unpause")) == 1 && f.actionCount(pause) == 1, "the button then means Play");
    f.state(QStringLiteral("Playing"), QStringLiteral("Unpause"));
    f.command(QStringLiteral("unpause"), 100'000'000);
    require(!f.player->paused(), "and somebody pressing Play ends the pause");

    f.hold();
    remote("unpause");
    require(f.actionCount(QStringLiteral("unpause")) == 1, "a film that will go on by itself needs no Play");
    f.group->requestTogglePause();
    require(f.actionCount(pause) == 2 && f.player->paused(), "the button during a wait means Pause");
    f.command(QStringLiteral("unpause"), 100'000'000);
    require(!f.player->paused(), "a pause the server knows of yields to its Unpause, as outside a wait");

    // Somebody presses Play while the group still waits, and then Pause.
    f.hold();
    remote("pause");
    f.group->requestTogglePause();
    f.state(QStringLiteral("Waiting"), QStringLiteral("Unpause"));
    const int pauses = f.actionCount(pause);
    remote("pause");
    require(f.actionCount(pause) == pauses + 1 && !f.group->waitingForPlayback(),
        "a Pause after a Play during the wait reaches the group");
    const int plays = f.actionCount(QStringLiteral("unpause"));
    f.group->requestTogglePause();
    require(f.actionCount(QStringLiteral("unpause")) == plays + 1, "and leaves Play to be asked for again");
    f.state(QStringLiteral("Waiting"), QStringLiteral("Unpause"));
    f.command(QStringLiteral("unpause"), 100'000'000);

    // Any other wait goes on by itself as well.
    f.command(QStringLiteral("seek"), 100'000'000);
    f.state(QStringLiteral("Waiting"), QStringLiteral("Seek"));
    remote("pause");
    require(f.actionCount(pause) == pauses + 2, "a Pause while the group seeks reaches it");
    f.command(QStringLiteral("unpause"), 100'000'000);

    // The server never hears of the pause and ends the wait.
    f.hold();
    f.set(QStringLiteral("refuse"), true);
    const int refused = f.actionCount(pause);
    remote("pause");
    require(f.actionCount(pause) == refused + 1, "the pause is refused");
    f.set(QStringLiteral("refuse"), false);
    f.command(QStringLiteral("unpause"), 100'000'000);
    require(f.player->paused() && f.actionCount(pause) == refused + 2, "the end of the wait does not overrule it");
    f.command(QStringLiteral("unpause"), 100'000'000);
    require(!f.player->paused(), "but somebody pressing Play later does");
    f.group.release();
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
    waitUntil([&] { return f.queue->count() == 3; }, "the group's item is found");
    Access::loaded(*f.player);
    emit f.player->playbackStateChanged();
    Access::ended(*f.player, {}, false);
    emit f.player->playbackStopped(f.hub->scoped(f.account, QStringLiteral("a")), 0, true, true, 1, true);
    emit f.player->playbackStopped(f.hub->scoped(f.account, QStringLiteral("b")), 0, true, true, 2, false);
    emit f.player->playbackStopped(f.hub->scoped(f.account, QStringLiteral("b")), 0, false, false, 3, false);
    require(f.actionCount(QStringLiteral("next")) == 0,
        "an item the group has moved past, an end reached while paused or seeking, and a stop do not advance it");
    emit f.player->playbackStopped(f.hub->scoped(f.account, QStringLiteral("b")), 0, true, true, 4, true);
    require(f.actionCount(QStringLiteral("next")) == 1
            && f.lastAction(QStringLiteral("next")).value(QStringLiteral("entryId")) == QStringLiteral("entry-b"),
        "reaching the end of the group's item asks the group for the next one");

    Access::loaded(*f.player);
    emit f.player->playbackStateChanged();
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

void groupOutlastsGap()
{
    Fixture f;
    f.group.reset();
    AppController app(&f.database, f.hub.get(), nullptr, f.player.get());
    app.group()->joinGroup(f.hub->scoped(f.account, "room"));
    waitUntil([&] { return app.group()->enabled(); }, "app group joins");
    f.registry->networkChanged(true);
    f.registry->networkChanged(false);
    waitUntil([&] { return f.registry->offline(); }, "connection lost");
    require(app.group()->enabled() && f.hub->source(f.account), "a gap does not end the group");
    f.registry->networkChanged(true);
    require(app.group()->enabled(), "and the group goes on afterwards");
}

void groupShuffle()
{
    Fixture f;
    f.group.reset();
    AppController app(&f.database, f.hub.get(), nullptr, f.player.get());
    app.group()->joinGroup(f.hub->scoped(f.account, QStringLiteral("room")));
    waitUntil([&] { return app.group()->enabled(); }, "app group joins");
    const auto items = QCoro::waitFor(f.hub->fetchItemsByIds(
        { f.hub->scoped(f.account, QStringLiteral("a")), f.hub->scoped(f.account, QStringLiteral("b")) }));
    require(items.size() == 2, "two titles found");
    auto again = items[1];
    again.resumeTicks = 300'000'000;
    require(app.playQueue()->playNow({ items[0], items[1], again }, 2), "start at the second occurrence");
    app.playQueue()->setShuffled(true);
    app.playQueueItem(2);
    const auto action = QStringLiteral("setQueue");
    waitUntil([&] { return !f.lastAction(action).isEmpty(); }, "the group receives the shuffled queue");
    const auto sent = f.lastAction(action);
    const auto ids = sent.value(QStringLiteral("itemIds")).toStringList();
    require(ids.size() == 3 && ids.first() == SourceHub::rawId(again.id) && ids.count(ids.first()) == 2
            && sent.value("index").toInt() == 0 && sent.value("positionTicks").toLongLong() == again.resumeTicks,
        "the selected occurrence leads the group queue with its own position");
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
    groupSeekWaitsForTheRightMember();
    lifecycleAndAccountIsolation();
    groupOutlastsGap();
    onlyOtherMembersComeAndGo();
    localRequestsAndServerReconciliation();
    queueBroadcastAndHandoff();
    stoppedBeforeTheGroupAnswers();
    for (const char *name : { "two called off", "pressed again", "overtaken", "unanswered", "refused",
             "repeat after Back", "stale answer", "lost reply", "taken and lost", "another group", "late answer",
             "same title twice", "refused after duplicate", "moved during press", "alone", "edited meanwhile" })
        newestPressCounts(name);
    for (const char *name : { "deferred unpause", "timer while alone" }) {
        newestPressCounts(name, false);
        newestPressCounts(name, true);
    }
    groupClockJump();
    clockDriftAndDisconnect();
    groupWaitsForStalledMember();
    stoppedMemberIsNotWaitedFor();
    lostMessagesAreRepeated();
    nextItemIsWaitedForFromItsAnnouncement();
    serverKnowsHowThingsStand();
    groupSeeksToTheEnd();
    shorterCopyStandsAtItsOwnEnd();
    anotherEntrysFilmSaysNothing();
    answerFromTheGroupBefore();
    refusalBeforeTheAskingReturns();
    seekAfterACorrectionIsReported();
    failedRestartIsNotWaitedFor();
    pauseDuringAWaitOutlastsIt();
    groupPolicyAndEndOfItem();
    survivingGroupReply();
    removedGroupAccount();
    groupShuffle();
    appRoutesRepeatAndSuppressesSleep();
    groupRestartOfThePlayingItem();
    appRemoteAppendGoesToGroup();
    quittingLeavesTheGroup();
    lateQueueAndDestruction();
    std::cout
        << "group-playback-controller: lifecycle, commands, queues, drift, group policy and local policy passed\n";
    return EXIT_SUCCESS;
}
