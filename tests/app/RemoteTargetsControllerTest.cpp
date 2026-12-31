#include "app/RemoteTargetsController.h"
#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "cache/DatabaseManager.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QFile>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>
#include <cstdlib>
#include <functional>
#include <iostream>

using namespace Spool;

namespace Spool {
struct RemoteTargetsControllerTestAccess {
    static void setClock(RemoteTargetsController& controller, std::function<qint64()> clock)
    {
        controller.m_clockNow = std::move(clock);
    }
    static void revokeSeek(RemoteTargetsController& controller)
    {
        auto commands = controller.m_state.value("commands").toStringList();
        commands.removeAll("seek");
        controller.m_state.insert("commands", commands);
    }
    static void tickQueueRefresh(RemoteTargetsController& controller)
    {
        controller.handleQueueRefreshTick();
    }
};
} // namespace Spool

namespace {
using Access = RemoteTargetsControllerTestAccess;
using SpoolTests::require;
void waitUntil(const std::function<bool()>& condition, const char *message, int deadline = 5000)
{
    SpoolTests::waitForEvent(condition, deadline);
    require(condition(), message);
}
void elapse(int milliseconds)
{
    bool elapsed = false;
    QTimer::singleShot(milliseconds, [&] { elapsed = true; });
    waitUntil([&] { return elapsed; }, "event window passes", milliseconds + 2000);
}
template <typename T> QString failure(QCoro::Task<T> task)
{
    try {
        QCoro::waitFor(std::move(task));
    } catch (const std::exception& error) {
        return QString::fromUtf8(error.what());
    }
    return {};
}
QStringList entries(const RemoteTargetsController& remote)
{
    QStringList result;
    for (const auto& row : remote.queue())
        result.append(row.toMap().value("entryId").toString());
    return result;
}
}

SPOOL_TEST_MAIN("remote-targets")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "temporary storage");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath("credentials").toUtf8());
    DatabaseManager database;
    require(database.initialize(directory.filePath("cache.sqlite")), "database opens");
    auto package = ProviderFixture::package("fixture.remote");
    auto manifest = QJsonDocument::fromJson(package.files.value("manifest.json")).object();
    manifest.insert("capabilities", QJsonArray { "remoteTargets", "originGrants" });
    package.files["manifest.json"] = QJsonDocument(manifest).toJson();
    package.manifest = *ProviderManifest::parse(package.files.value("manifest.json"));
    QFile script(SpoolTests::fixturePath("tests/providers/fixtures/remote-targets.mjs"));
    require(script.open(QIODevice::ReadOnly), "remote fixture opens");
    package.files["logic/provider.mjs"] = script.readAll();
    const auto installs = directory.filePath("providers");
    require(ProviderPackage::install(package, installs).has_value(), "remote fixture installs");
    ProviderRegistry registry(&database);
    registry.setRuntimeEnvironment({ { "id", "self-device" } }, {});
    registry.setInstallDirectory(installs);
    registry.loadModules();
    SourceHub hub(&registry);
    QCoro::waitFor(registry.restore());
    QStringList accounts;
    for (int n = 0; n < 5; ++n) {
        const QString account = registry.finishSetup({},
            { { "module", "fixture.remote" }, { "account", QString::number(n) },
                { "label", QStringLiteral("Account %1").arg(n == 4 ? 3 : n) },
                { "detail", QStringLiteral("Server %1").arg(n) }, { "configuration", QVariantMap() } });
        registry.useAccount(account);
        waitUntil([&] { return hub.source(account) != nullptr; }, "remote source starts");
        accounts.append(account);
        QCoro::waitFor(hub.call(account, "setup", { { "listDelay", n == 0 ? 300 : 30 } }));
    }
    const QString account = accounts.first();
    {
        MovieItem episode;
        episode.id = hub.scoped(account, "episode");
        episode.itemType = "Episode";
        episode.seriesName = "Northern Lights";
        episode.seasonNumber = 2;
        episode.episodeNumber = 5;
        episode.runtimeTicks = 27000000000LL;
        const auto row = hub.remoteQueueRow(episode);
        require(row.value("subtitle") == "Northern Lights · S02E05"
                && row.value("runtimeTicks").toLongLong() == episode.runtimeTicks,
            "queue episode shows series, code and duration");

        episode.episodeNumberEnd = 6;
        require(hub.remoteQueueRow(episode).value("subtitle") == "Northern Lights · S02E05–E06",
            "a double episode includes both episode numbers");

        MovieItem track;
        track.id = hub.scoped(account, "track");
        track.itemType = "Audio";
        track.albumArtist = "Night Train";
        track.year = 2023;
        require(hub.remoteQueueRow(track).value("subtitle") == track.albumArtist, "queue track shows the artist");

        MovieItem film;
        film.id = hub.scoped(account, "film");
        film.itemType = "Movie";
        film.year = 2024;
        require(hub.remoteQueueRow(film).value("subtitle") == "2024", "queue film shows the year");
    }
    const QString targetA = hub.scoped(account, "a");
    const QString targetB = hub.scoped(account, "b");
    const auto stats = [&] { return QCoro::waitFor(hub.call(account, "stats")); };
    RemoteTargetsController remote(&hub, &registry, nullptr);
    require(remote.available() && remote.targets().first().toMap().value("isLocal").toBool()
            && remote.selectedTargetId().isEmpty(),
        "outbound support exposes local-first selection without restoring a target");
    const auto localSelection = remote.selection();
    int listingActive = 0;
    int listingMaximum = 0;
    const auto listEvents = QObject::connect(
        &hub, &SourceHub::accountEvent, [&](const QString&, const QString& type, const QVariantMap& payload) {
            if (type == "fixtureRemoteList") {
                listingActive += payload.value("active").toBool() ? 1 : -1;
                listingMaximum = std::max(listingMaximum, listingActive);
            }
        });
    remote.setChooserVisible(true);
    waitUntil([&] { return remote.targets().size() > 1; }, "fast accounts publish progressively");
    require(remote.busy() && !remote.commandBusy() && stats().value("lists").toInt() == 1,
        "one slow discovery does not hold fast account results behind it");
    waitUntil([&] { return !remote.busy(); }, "all discovery completes");
    require(remote.targets().size() == 11, "self target is excluded separately for each account");
    for (const auto& target : remote.targets()) {
        const auto row = target.toMap();
        const int index = accounts.indexOf(row.value("accountId").toString());
        if (index >= 0)
            require(
                row.value("detail").toString().startsWith(QStringLiteral("Server %1 · ").arg(index)) == (index >= 3),
                "only matching device lines include the server name");
    }
    for (const auto& id : accounts)
        require(QCoro::waitFor(hub.call(id, "stats")).value("lists").toInt() == 1,
            "each eligible account participates in bounded discovery");
    require(listingMaximum == 4 && listingActive == 0,
        "discovery uses at most four concurrent account requests and eventually drains all five");
    QObject::disconnect(listEvents);
    remote.setChooserVisible(false);
    const auto select = [&](const QString& target = QString()) {
        remote.selectTarget(target.isEmpty() ? targetA : target);
        waitUntil([&] { return !remote.busy(); }, "selection connects");
        require(!remote.selectedTargetId().isEmpty(), "selection succeeds");
    };
    const auto setup = [&](QVariantMap options = {}) {
        remote.disconnectTarget();
        remote.setQueueVisible(false);
        remote.setChooserVisible(false);
        remote.setForeground(true);
        QCoro::waitFor(hub.call(account, "setup", options));
        remote.setChooserVisible(true);
        waitUntil([&] { return !remote.busy(); }, "fresh discovery settles");
        remote.setChooserVisible(false);
    };
    const auto configure = [&](QVariantMap options) { QCoro::waitFor(hub.call(account, "configure", options)); };
    const auto publish = [&](QVariantMap options = {}) { QCoro::waitFor(hub.call(account, "publish", options)); };
    const auto settledCommand = [&] { waitUntil([&] { return !remote.busy(); }, "command settles"); };
    select();
    require(!remote.isCurrent(localSelection) && stats().value("commands").toList().isEmpty(),
        "selection invalidates a prospective local handoff but does not play or transfer media");
    require(remote.state().value("item").toMap().value("id") == hub.scoped(account, "a-movie")
            && !remote.state().contains("volume"),
        "media IDs are account scoped and unknown volume is not fabricated");
    QString observedOwner;
    QString observedTarget;
    const auto remoteEvents = QObject::connect(
        &hub, &SourceHub::accountEvent, [&](const QString& owner, const QString& type, const QVariantMap& payload) {
            if (type == "remoteChanged") {
                observedOwner = owner;
                observedTarget = payload.value("targetId").toString();
            }
        });
    publish({ { "targetId", "b" } });
    waitUntil([&] { return observedOwner == account && observedTarget == targetB; },
        "outbound events cross the hub with scoped target identity");
    QCoro::waitFor(hub.call(accounts[1], "publish", { { "targetId", "a" } }));
    waitUntil([&] { return observedOwner == accounts[1] && observedTarget == hub.scoped(accounts[1], "a"); },
        "the other account's event reaches the hub");
    require(stats().value("stateReads").toList().isEmpty(),
        "another target or another account cannot invalidate the selected target");
    QObject::disconnect(remoteEvents);
    const auto selected = remote.selection();
    require(!QCoro::waitFor(remote.play(
                selected, { hub.scoped(account, "movie"), hub.scoped(accounts[1], "movie") }, 0, "0", "now"))
            && stats().value("commands").toList().isEmpty(),
        "mixed-account play is rejected before a backend request or queue mutation");
    require(QCoro::waitFor(remote.play(selected, { hub.scoped(account, "movie"), hub.scoped(account, "movie") }, 1,
                "9007199254740993", "now")),
        "accepted same-account remote start returns true");
    const auto playCommand = stats().value("commands").toList().last().toMap();
    require(playCommand.value("itemIds").toStringList() == QStringList({ "movie", "movie" })
            && playCommand.value("positionTicks").toString() == "9007199254740993"
            && playCommand.value("index").toInt() == 1,
        "outbound play preserves duplicate occurrences, raw IDs and exact ticks");
    require(!QCoro::waitFor(remote.play(selected, { hub.scoped(account, "movie") }, 0, "9223372036854775808", "now"))
            && stats().value("commands").toList().size() == 1,
        "overflow ticks are rejected without HTTP/provider command work");
    remote.send({ { "action", "audioTrack" }, { "trackId", QVariant::fromValue(nullptr) } });
    settledCommand();
    require(stats().value("commands").toList().size() == 1, "null audio selection is rejected");
    remote.send({ { "action", "subtitleTrack" }, { "trackId", QVariant::fromValue(nullptr) } });
    settledCommand();
    require(stats().value("commands").toList().last().toMap().value("trackId").isNull(),
        "subtitle Off remains explicit null at the provider boundary");
    QPointer<ProviderUiContext> advanced;
    const auto pickerEvent = QObject::connect(&registry, &ProviderRegistry::componentRequested,
        [&](QObject *context) { advanced = qobject_cast<ProviderUiContext *>(context); });
    remote.openAdvancedControls();
    waitUntil([&] { return !advanced.isNull(); }, "advanced controls request a real provider picker presentation");
    remote.selectTarget(targetB);
    waitUntil([&] { return !remote.busy(); }, "target switch closes old controls");
    require(!advanced || advanced->closed(),
        "changing target cancels the old provider controls context and its pending operations");
    QObject::disconnect(pickerEvent);

    setup({ { "connectDelay", 150 } });
    remote.selectTarget(targetA);
    remote.selectTarget(targetB);
    waitUntil([&] { return !remote.busy(); }, "replacement selection completes");
    require(remote.selectedTargetId() == targetB && remote.state().value("title") == "b",
        "an old target connection cannot overwrite a newer target state");
    require(!QCoro::waitFor(remote.play(selected, { hub.scoped(account, "movie") }, 0, "0", "now")),
        "captured stale selection cannot start media");

    setup({ { "commandDelay", 120 } });
    select();
    bool released = false;
    const auto busyObserver
        = QObject::connect(&remote, &RemoteTargetsController::busyChanged, [&] { released = !remote.busy(); });
    remote.send({ { "action", "pause" } });
    remote.send({ { "action", "pause" } });
    remote.seekRelativeMs(10000);
    Access::revokeSeek(remote);
    settledCommand();
    QObject::disconnect(busyObserver);
    require(released, "a refused queued seek releases controls");
    require(stats().value("commands").toList().size() == 1, "a second pause while the first runs is refused");
    waitUntil([&] { return !stats().value("stateReads").toList().isEmpty() && remote.positionTicks() == "10000000"; },
        "a refused queued seek refreshes the actual position immediately", 1000);

    setup({ { "commandDelay", 120 } });
    select();
    remote.seekRelativeMs(10000);
    remote.send({ { "action", "volume" }, { "value", 20 } });
    remote.send({ { "action", "seek" }, { "positionTicks", "210000000" } });
    remote.send({ { "action", "volume" }, { "value", 75 } });
    const bool optimisticVolume = remote.state().value("volume").toInt() == 75;
    settledCommand();
    const auto changes = stats().value("commands").toList();
    require(optimisticVolume && changes.size() == 3 && changes[1].toMap().value("action") == "volume"
            && changes[1].toMap().value("value").toInt() == 75
            && changes[2].toMap().value("positionTicks") == "210000000",
        "a volume burst behind a seek publishes and sends only the last value without losing a pending seek");

    for (const auto& last : { "pause", "stop" }) {
        setup({ { "commandDelay", 120 } });
        select();
        remote.send({ { "action", "volume" }, { "value", 30 } });
        remote.send({ { "action", "pause" } });
        remote.send({ { "action", "unpause" } });
        remote.send({ { "action", last } });
        settledCommand();
        const auto sent = stats().value("commands").toList();
        require(sent.size() == 2 && sent.last().toMap().value("action") == last,
            "only the last transport request follows a busy command");
    }

    qint64 skipClock = 1000;
    Access::setClock(remote, [&] { return skipClock; });
    setup({ { "commandDelay", 120 }, { "uncertainAction", "volume" } });
    select();
    remote.send({ { "action", "volume" }, { "value", 30 } });
    remote.send({ { "action", "stop" } });
    settledCommand();
    require(stats().value("commands").toList().size() == 2 && remote.problem().isEmpty(),
        "a successful stop clears the preceding error");

    for (const auto& action : { "pause", "stop" }) {
        setup({ { "commandDelay", 120 }, { "uncertain", QString(action) == "stop" } });
        select();
        remote.send({ { "action", "volume" }, { "value", 30 } });
        remote.send({ { "action", action } });
        skipClock += 5001;
        settledCommand();
        require(stats().value("commands").toList().size() == 1 && remote.problem().contains("was not sent"),
            "a playback command that waited too long is reported and never sent");
        waitUntil([&] { return remote.state().value("state") == "playing"; },
            "the actual playback state returns after a dropped command");
    }

    setup({ { "commandDelay", 120 } });
    select();
    remote.send({ { "action", "seek" }, { "positionTicks", remote.runtimeTicks() } });
    const auto end = remote.runtimeTicks().toLongLong() - 6'000'000;
    require(remote.positionTicks().toLongLong() == end, "a remote jump leaves the local player's end margin");
    remote.seekRelativeMs(10000);
    settledCommand();
    require(stats().value("commands").toList().last().toMap().value("positionTicks").toLongLong() == end,
        "a queued skip keeps the same end margin");

    setup({ { "commandDelay", 120 } });
    select();
    skipClock += 2500;
    remote.seekRelativeMs(10000);
    require(remote.positionTicks() == "135000000", "skips start at the playing clock between polls");
    skipClock += 500;
    remote.seekRelativeMs(-10000);
    require(remote.positionTicks() == "40000000", "a queued skip advances from the optimistic clock");
    settledCommand();

    setup({ { "commandDelay", 120 } });
    select();
    remote.seekRelativeMs(10000);
    remote.seekRelativeMs(10000);
    remote.seekRelativeMs(10000);
    require(remote.busy() && remote.commandBusy() && remote.positionTicks() == "310000000",
        "rapid seeks publish the latest target immediately");
    settledCommand();
    const auto seeks = stats().value("commands").toList();
    require(seeks.size() == 2 && seeks.last().toMap().value("positionTicks") == "310000000",
        "a burst sends only the first and final destinations, in order");

    remote.seekRelativeMs(-10000);
    remote.seekRelativeMs(-10000);
    select(targetB);
    elapse(250);
    require(remote.positionTicks() == "10000000" && stats().value("commands").toList().size() <= 3,
        "changing targets discards queued seeks");

    Access::setClock(remote, {});
    setup({ { "stateDelay", 150 }, { "ignoreCommands", true } });
    select();
    publish();
    waitUntil([&] { return stats().value("stateReads").toList().size() == 1; }, "old snapshot is in flight");
    remote.send({ { "action", "seek" }, { "positionTicks", "4000000000" } });
    settledCommand();
    remote.send({ { "action", "pause" } });
    settledCommand();
    elapse(400);
    require(remote.positionTicks() == "4000000000" && remote.state().value("state") == "paused",
        "optimistic seek and pause both survive pre-command and stale post-command snapshots");
    publish({ { "state", QVariantMap { { "state", "paused" }, { "positionTicks", "4000000000" } } } });
    elapse(250);
    configure({ { "stateDelay", 0 } });
    publish({ { "state", QVariantMap { { "state", "playing" }, { "positionTicks", "4100000000" } } } });
    waitUntil([&] { return remote.positionTicks() == "4100000000" && remote.state().value("state") == "playing"; },
        "backend confirmation releases optimism for later genuine changes");

    setup({ { "ignoreCommands", true } });
    select();
    remote.send({ { "action", "seek" }, { "positionTicks", "4000000000" } });
    settledCommand();
    publish({ { "state", QVariantMap { { "currentEntryId", "second" }, { "positionTicks", "0" } } } });
    waitUntil([&] { return remote.state().value("currentEntryId") == "second"; }, "the next entry starts");
    require(remote.positionTicks() == "0", "a new occurrence does not inherit an unanswered seek");

    setup({ { "ack", true }, { "ignoreCommands", true }, { "staleAck", true } });
    select();
    remote.send({ { "action", "pause" } });
    settledCommand();
    publish();
    elapse(100);
    require(remote.state().value("state") == "paused",
        "old controller acknowledgements cannot roll back a pending command");
    configure({ { "staleAck", false } });
    publish();
    waitUntil([&] { return remote.state().value("state") == "playing"; },
        "genuine command sequence acknowledgement ends optimism");

    setup({ { "ignoreCommands", true } });
    select();
    remote.setControlsVisible(true);
    remote.send({ { "action", "pause" } });
    settledCommand();
    waitUntil([&] { return remote.state().value("state") == "playing"; },
        "an ignored command yields to target truth after the bounded confirmation window", 11000);
    remote.setControlsVisible(false);

    setup();
    select();
    require(stats().value("queueReads").toList().isEmpty(), "closed queues are never fetched during connection");
    remote.setQueueVisible(true);
    waitUntil([&] { return !remote.queueBusy(); }, "first queue page completes");
    require(entries(remote) == QStringList({ "first", "second" }) && remote.queueHasMore(),
        "queue pages preserve duplicate media as distinct occurrences");
    remote.requestQueuePage(false);
    waitUntil([&] { return !remote.queueBusy(); }, "continuation queue page completes");
    require(entries(remote) == QStringList({ "first", "second", "third" }) && !remote.queueHasMore(),
        "advancing empty pages do not terminate a queue");
    remote.send({ { "action", "queueRemove" }, { "entryId", "second" } });
    settledCommand();
    waitUntil([&] { return !remote.queueBusy() && entries(remote) == QStringList({ "first", "third" }); },
        "removing second occurrence preserves first and refreshes authoritative entries");
    const int queueReads = stats().value("queueReads").toList().size();
    publish();
    elapse(100);
    require(stats().value("queueReads").toList().size() == queueReads,
        "position/state polls do not refetch a queue whose genuine revision is unchanged");
    publish({ { "revision", true } });
    waitUntil([&] { return stats().value("queueReads").toList().size() > queueReads && !remote.queueBusy(); },
        "a real queue revision refreshes the open queue");
    remote.setQueueVisible(false);
    const int closedReads = stats().value("queueReads").toList().size();
    publish({ { "revision", true } });
    elapse(100);
    require(stats().value("queueReads").toList().size() == closedReads,
        "even a changed revision does not load a closed queue");
    setup({ { "uncertain", true } });
    select();
    remote.setQueueVisible(true);
    waitUntil([&] { return !remote.queueBusy(); }, "queue loads before uncertain mutation");
    remote.send({ { "action", "queueRemove" }, { "entryId", "second" } });
    settledCommand();
    waitUntil([&] { return !remote.queueBusy() && entries(remote) == QStringList({ "first", "third" }); },
        "an uncertain committed mutation is read back rather than rolled back");
    require(stats().value("commands").toList().size() == 1 && !remote.problem().isEmpty(),
        "an uncertain mutation is never automatically repeated or reported as confirmed");
    setup();
    select();
    remote.setQueueVisible(true);
    waitUntil([&] { return !remote.queueBusy(); }, "queue loads before movement");
    remote.send({ { "action", "queueMove" }, { "entryId", "second" }, { "index", 0 },
        { "afterEntryId", QVariant::fromValue(nullptr) } });
    settledCommand();
    waitUntil([&] { return !remote.queueBusy() && entries(remote) == QStringList({ "second", "first" }); },
        "movement identifies the exact duplicate occurrence and uses the post-removal first-position anchor");
    remote.send({ { "action", "queueMove" }, { "entryId", "first" }, { "index", 0 }, { "afterEntryId", "second" } });
    settledCommand();
    require(stats().value("commands").toList().size() == 1,
        "an inconsistent destination index and anchor never reach the backend");
    setup({ { "unsupported", true } });
    select();
    remote.send({ { "action", "pause" } });
    settledCommand();
    require(
        stats().value("commands").toList().isEmpty(), "missing target capabilities reject commands before dispatch");
    setup({ { "failPlay", true } });
    select();
    require(!QCoro::waitFor(remote.play(remote.selection(), { hub.scoped(account, "movie") }, 0, "0", "now")),
        "unsupported delegated playback cannot report an accepted start");
    waitUntil([&] { return !remote.state().value("commands").toStringList().contains("play"); },
        "failed play refreshes current peer capabilities");
    require(remote.selectedTargetId() == targetA && !remote.problem().isEmpty(),
        "remote_play_unavailable keeps an otherwise supported peer attached with a nonfatal problem");
    remote.send({ { "action", "pause" } });
    settledCommand();
    waitUntil([&] { return remote.state().value("state") == "paused"; },
        "supported transport remains usable after delegated playback is unavailable");
    setup({ { "unknownFields", true } });
    select();
    require(!remote.state().contains("positionTicks") && !remote.state().contains("runtimeTicks")
            && !remote.state().contains("volume") && !remote.state().contains("preview"),
        "undefined optional provider fields remain unknown rather than rejecting a valid target or fabricating values");
    for (const auto& mode : { "badCursor", "badEntries", "forever" }) {
        setup({ { QLatin1String(mode), true } });
        select();
        remote.setQueueVisible(true);
        waitUntil([&] { return !remote.queueBusy(); }, "invalid queue page fails boundedly");
        require(remote.queue().isEmpty() && !remote.problem().isEmpty(),
            "invalid cursors/occurrences cannot leave editable stale queue entries");
        if (QByteArray(mode) == "forever")
            require(stats().value("queueReads").toList().size() == 256,
                "advancing empty remote queue pages hit the collector ceiling");
    }
    setup({ { "noRevision", true } });
    select();
    remote.setQueueVisible(true);
    waitUntil([&] { return !remote.queueBusy(); }, "revisionless queue opens");
    const int initialReads = stats().value("queueReads").toList().size();
    publish({ { "events", 20 } });
    elapse(250);
    require(stats().value("queueReads").toList().size() == initialReads,
        "revisionless state invalidations do not amplify into queue requests");
    waitUntil([&] { return stats().value("queueReads").toList().size() > initialReads; },
        "an open revisionless queue refreshes on its five-second cadence", 6500);
    remote.setQueueVisible(false);
    remote.setForeground(false);
    const auto background = stats();
    publish({ { "events", 20 } });
    elapse(3200);
    require(stats().value("stateReads") == background.value("stateReads")
            && stats().value("queueReads") == background.value("queueReads"),
        "background state stops poll and queue work, including pushed invalidations");
    remote.setForeground(true);
    waitUntil(
        [&] { return stats().value("stateReads").toList().size() > background.value("stateReads").toList().size(); },
        "foreground resumes the selected target only");

    // Deterministic timer-jitter and double-refresh guard checks.
    {
        qint64 fakeNow = 10'000;
        Access::setClock(remote, [&] { return fakeNow; });
        struct ClockReset {
            RemoteTargetsController& controller;
            ~ClockReset()
            {
                Access::setClock(controller, {});
            }
        } resetClock { remote };

        setup({ { "noRevision", true } });
        select();
        remote.setQueueVisible(true);
        waitUntil([&] { return !remote.queueBusy(); }, "revisionless queue opens under fake clock");
        int reads = stats().value("queueReads").toList().size();

        fakeNow = 10'000 + 2'500;
        Access::tickQueueRefresh(remote);
        require(!remote.queueBusy() && stats().value("queueReads").toList().size() == reads,
            "premature periodic tick well before the five-second deadline is ignored");

        fakeNow = 10'000 + 4'749;
        Access::tickQueueRefresh(remote);
        require(!remote.queueBusy() && stats().value("queueReads").toList().size() == reads,
            "periodic tick outside timer slack before the deadline is ignored");

        fakeNow = 10'000 + 4'999;
        Access::tickQueueRefresh(remote);
        waitUntil([&] { return !remote.queueBusy() && stats().value("queueReads").toList().size() == reads + 1; },
            "periodic tick 1 ms early before the deadline refreshes instead of skipping an interval", 1000);
        reads = stats().value("queueReads").toList().size();

        fakeNow = 14'999 + 4'750;
        Access::tickQueueRefresh(remote);
        waitUntil([&] { return !remote.queueBusy() && stats().value("queueReads").toList().size() == reads + 1; },
            "periodic tick within coarse timer granularity of the deadline refreshes immediately", 1000);
        reads = stats().value("queueReads").toList().size();

        fakeNow = 19'749 + 3'000;
        remote.requestQueuePage(true);
        waitUntil([&] { return !remote.queueBusy() && stats().value("queueReads").toList().size() == reads + 1; },
            "manual queue refresh completes");
        reads = stats().value("queueReads").toList().size();

        fakeNow = 24'749;
        Access::tickQueueRefresh(remote);
        require(!remote.queueBusy() && stats().value("queueReads").toList().size() == reads,
            "periodic tick does not double-refresh shortly after a manual refresh");

        fakeNow = 22'749 + 4'999;
        Access::tickQueueRefresh(remote);
        waitUntil([&] { return !remote.queueBusy() && stats().value("queueReads").toList().size() == reads + 1; },
            "due periodic tick after a manual refresh fires even when 1 ms early", 1000);
        reads = stats().value("queueReads").toList().size();

        fakeNow = 27'748 + 1'000;
        remote.send({ { "action", "queueRemove" }, { "entryId", "second" } });
        settledCommand();
        waitUntil([&] { return !remote.queueBusy() && stats().value("queueReads").toList().size() == reads + 1; },
            "command-driven queue refresh completes");
        reads = stats().value("queueReads").toList().size();

        fakeNow = 27'748 + 5'000;
        Access::tickQueueRefresh(remote);
        require(!remote.queueBusy() && stats().value("queueReads").toList().size() == reads,
            "periodic tick does not double-refresh shortly after a command-driven refresh");

        setup();
        select();
        remote.setQueueVisible(true);
        waitUntil([&] { return !remote.queueBusy(); }, "revisioned queue opens under fake clock");
        reads = stats().value("queueReads").toList().size();
        fakeNow += 10'000;
        Access::tickQueueRefresh(remote);
        require(!remote.queueBusy() && stats().value("queueReads").toList().size() == reads,
            "revisioned queue ignores periodic refresh ticks");
        remote.setQueueVisible(false);
    }

    setup({ { "origin", "http://127.0.0.1:23456" } });
    remote.selectTarget(targetA);
    waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "target origin consent opens before connect");
    require(stats().value("connects").toList().isEmpty()
            && registry.networkConsent().value("origin") == "http://127.0.0.1:23456"
            && registry.networkConsent().value("unencrypted").toBool(),
        "no peer is contacted before exact account origin consent with HTTP warning");
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), false);
    waitUntil([&] { return !remote.busy(); }, "denied target selection settles");
    require(remote.selectedTargetId().isEmpty() && stats().value("connects").toList().isEmpty(),
        "denial leaves target detached and performs no remote connection");
    remote.selectTarget(targetA);
    waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "target origin can be explicitly retried");
    const auto staleConsent = registry.networkConsent().value("id").toString();
    remote.disconnectTarget();
    registry.resolveNetworkConsent(staleConsent, true);
    elapse(50);
    require(registry.networkConsent().isEmpty() && stats().value("connects").toList().isEmpty(),
        "detaching cancels outstanding consent and late approval cannot connect");
    remote.selectTarget(targetA);
    waitUntil([&] { return !registry.networkConsent().isEmpty(); }, "fresh selection requests origin");
    registry.resolveNetworkConsent(registry.networkConsent().value("id").toString(), true);
    waitUntil([&] { return !remote.busy(); }, "approved target connects without source restart");
    require(remote.selectedTargetId() == targetA
            && registry.accountOriginAllowed(account, QUrl("http://127.0.0.1:23456/image"))
            && !registry.accountOriginAllowed(account, QUrl("https://never-grant.invalid/image")),
        "only the selected preferred origin is granted, not every discovered address");
    configure({ { "preview", "http://127.0.0.1:23456/tile/{index}.jpg" } });
    const auto approvedPreview = QCoro::waitFor(hub.remoteState(targetA, false, "preview-check"));
    require(approvedPreview.contains("preview"), "approved-origin numeric tile descriptors are exposed");
    configure({ { "preview", "https://never-grant.invalid/tile/{index}.jpg" } });
    require(failure(hub.remoteState(targetA, false, "preview-check")) == "invalid_remote_response",
        "unapproved previews are rejected before rendering a network image");
    configure({ { "preview", "http://127.0.0.{index}:23456/tile.jpg" } });
    require(failure(hub.remoteState(targetA, false, "preview-check")) == "invalid_remote_response",
        "numeric placeholder substitution cannot change a preview authority");
    setup({ { "badTracks", true } });
    remote.selectTarget(targetA);
    waitUntil([&] { return !remote.busy(); }, "oversized tracks rejected");
    require(remote.selectedTargetId().isEmpty() && remote.state().isEmpty(),
        "a target exceeding the 128-track bound never publishes unsafe state");
    setup({ { "tooMany", true } });
    const auto boundedTargets = remote.targets();
    require(std::none_of(boundedTargets.begin(), boundedTargets.end(),
                [&](const QVariant& row) { return row.toMap().value("accountId") == account; }),
        "oversized per-account target results do not enter the chooser");

    setup({ { "detail", "Spool for webOS · Account 0" } });
    const auto dedupedTargets = remote.targets();
    const auto dedupedTarget = std::find_if(dedupedTargets.begin(), dedupedTargets.end(),
        [&](const QVariant& row) { return row.toMap().value("id") == targetA; });
    require(dedupedTarget != dedupedTargets.end(), "target with user detail is present");
    const QString dedupedDetail = dedupedTarget->toMap().value("detail").toString();
    require(dedupedDetail.count(QStringLiteral("Account 0")) == 1
            && dedupedDetail.endsWith(QStringLiteral(" — Spool for webOS")),
        "device line names the user once without repeating it from the provider detail");

    setup();
    select();
    configure({ { "stateDelay", 150 } });
    publish({ { "events", 30 } });
    elapse(400);
    require(stats().value("stateReads").toList().size() <= 2,
        "target invalidation bursts coalesce with the pending state read");
    configure({ { "gone", true } });
    publish();
    waitUntil([&] { return remote.selectedTargetId().isEmpty(); }, "vanished target detaches");
    require(remote.state().isEmpty() && remote.queue().isEmpty() && !remote.problem().isEmpty(),
        "a disappeared target clears its models and offers explicit local selection without fallback playback");
    require(remote.problem().contains("Lost a"), "a vanished target is remembered by name");
    remote.setForeground(false);
    configure({ { "gone", false } });
    remote.setForeground(true);
    waitUntil([&] { return remote.selectedTargetId() == targetA && !remote.busy(); },
        "returning to the foreground reconnects even with the chooser hidden");
    require(remote.problem().isEmpty() && stats().value("commands").toList().isEmpty(),
        "reconnecting clears the warning without transferring playback");
    const auto lose = [&] {
        configure({ { "gone", true } });
        publish();
        waitUntil([&] { return remote.selectedTargetId().isEmpty(); }, "lost the selected device");
        configure({ { "gone", false } });
    };
    const auto devices = [](QString a, QString b) {
        return QVariantMap { { "devices", QVariantMap { { "a", a }, { "b", b } } }, { "name", "Living room" } };
    };
    setup(devices("tv", "other"));
    select();
    lose();
    configure(devices("other", "third"));
    remote.refreshTargets();
    waitUntil([&] { return !remote.busy(); }, "other devices discovered");
    require(remote.selectedTargetId().isEmpty() && stats().value("connects").toList().size() == 1,
        "a reused session id, shared name or another account cannot identify the lost device");
    configure(devices("tv", "tv"));
    remote.refreshTargets();
    waitUntil([&] { return !remote.busy(); }, "ambiguous discovery completed");
    require(stats().value("connects").toList().size() == 1, "two matching sessions do not choose for the viewer");
    configure(devices("other", "tv"));
    remote.refreshTargets();
    waitUntil([&] { return remote.selectedTargetId() == targetB; }, "the same device returns under a new session");
    require(remote.problem().isEmpty() && stats().value("commands").toList().isEmpty(),
        "switching to the new session sends no playback commands");

    setup();
    select();
    lose();
    configure({ { "connectDelay", 150 } });
    remote.refreshTargets();
    waitUntil([&] { return stats().value("connects").toList().size() == 2; }, "reconnection in flight");
    remote.selectTarget({});
    elapse(250);
    require(remote.selectedTargetId().isEmpty() && remote.problem().isEmpty(),
        "choosing this device cancels even a pending reconnect");
    setup();
    select();
    lose();
    select(targetB);
    remote.setChooserVisible(true);
    waitUntil([&] { return !remote.busy(); }, "discovery after changing device");
    require(
        remote.selectedTargetId() == targetB && remote.problem().isEmpty(), "a new choice supersedes the lost target");

    qint64 now = 0;
    Access::setClock(remote, [&] { return now; });
    setup();
    select();
    lose();
    configure({ { "disappear", true } });
    now += 181000;
    remote.setChooserVisible(true);
    waitUntil([&] { return !remote.busy(); }, "retry deadline reached");
    require(!remote.problem().isEmpty() && !remote.problem().contains("Reconnecting"),
        "the ordinary warning replaces the retry message");
    configure({ { "disappear", false } });
    remote.refreshTargets();
    waitUntil([&] { return !remote.busy(); }, "discovery after deadline");
    require(remote.selectedTargetId().isEmpty() && remote.problem().isEmpty()
            && stats().value("connects").toList().size() == 1,
        "a later sighting clears the warning without reconnecting past the deadline");
    Access::setClock(remote, {});
    setup();
    select();
    QCoro::waitFor(hub.call(account, "dropCapabilities"));
    waitUntil([&] { return remote.selectedTargetId().isEmpty(); }, "capability support loss detaches");
    require(!remote.isCurrent(selected) && remote.state().isEmpty(),
        "source/capability generations invalidate captured play selections");
    for (const auto& other : accounts)
        registry.setAccountEnabled(other, false);
    remote.disconnectTarget();
    require(
        !remote.available(), "without an active negotiated account or recovery problem the outbound feature is hidden");
    return 0;
}
