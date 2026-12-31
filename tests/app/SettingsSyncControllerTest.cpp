#include "app/SettingsSyncController.h"
#include "../cache/DatabaseManagerTestAccess.h"
#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/AudioLibrarySync.h"
#include "app/SettingsController.h"
#include "app/SettingsSchema.h"
#include "app/SettingsSyncDocument.h"
#include "cache/DatabaseManager.h"
#include "cache/StateCopy.h"
#include "platform/DeviceIdentity.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QLocale>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QTranslator>
#include <QUuid>
#include <algorithm>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>

using namespace Spool;
namespace Doc = Spool::SettingsSyncDocument;
namespace {
using SpoolTests::require;
void waitUntil(const std::function<bool()>& condition, const char *message, int timeoutMs = 10000)
{
    SpoolTests::waitForCondition(condition, timeoutMs);
    require(condition(), message);
}
QVariantMap entry(QVariant value, const QString& clock = QStringLiteral("100"), QChar nonce = QLatin1Char('a'))
{
    return { { "value", value }, { "clock", clock }, { "nonce", QString(32, nonce) } };
}
QVariantMap document(QVariantMap entries)
{
    return { { "format", 1 }, { "entries", entries } };
}
QVariantMap records(const QVariantMap& stats)
{
    return stats.value("document").toMap().value("entries").toMap();
}
QVariant remoteValue(const QVariantMap& stats, const QString& key)
{
    return records(stats).value(key).toMap().value("value");
}

struct Server {
    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    Server()
    {
        require(directory.isValid(), "fixture temporary directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath("credentials").toUtf8());
        require(database.initialize(directory.filePath("registry.sqlite")), "registry database");
        auto package = ProviderFixture::package(QStringLiteral("fixture.settings"));
        auto manifest = QJsonDocument::fromJson(package.files.value("manifest.json")).object();
        manifest.insert("capabilities", QJsonArray { "settingsStorage", "playbackPreferences" });
        package.files["manifest.json"] = QJsonDocument(manifest).toJson();
        package.manifest = *ProviderManifest::parse(package.files.value("manifest.json"));
        QFile script(SpoolTests::fixturePath("tests/providers/fixtures/settings-sync.mjs"));
        require(script.open(QIODevice::ReadOnly), "stateful settings fixture opens");
        package.files["logic/provider.mjs"] = script.readAll();
        const auto installs = directory.filePath("providers");
        require(ProviderPackage::install(package, installs).has_value(), "fixture installs");
        registry = std::make_unique<ProviderRegistry>(&database);
        QObject::connect(registry.get(), &ProviderRegistry::problem,
            [](const QString& message) { std::cerr << "provider startup: " << message.toStdString() << '\n'; });
        registry->setInstallDirectory(installs);
        registry->loadModules();
        QCoro::waitFor(registry->restore());
    }
    QString add(const QString& name, QVariantMap config = {}, bool wait = true, const QString& group = {})
    {
        const auto id = registry->finishSetup({},
            { { "module", "fixture.settings" }, { "account", name }, { "group", group }, { "label", name },
                { "configuration", config } });
        registry->useAccount(id);
        if (wait)
            waitUntil([&] { return registry->sourceRunning(id); }, "source becomes active", 30000);
        return id;
    }
    QVariantMap call(const QString& id, const QString& operation, QVariantMap args = {})
    {
        return QCoro::waitFor(registry->callSource(id, operation, args));
    }
    QVariantMap stats(const QString& id)
    {
        return call(id, "stats");
    }
    void configure(const QString& id, QVariantMap args)
    {
        call(id, "configure", args);
    }
};
struct Replica {
    DatabaseManager database;
    std::unique_ptr<SettingsController> settings;
    std::unique_ptr<SettingsSyncController> sync;
    int cycles = 0;
    Replica(Server& server, const QString& name, const QByteArray& deviceId = {}, PlayerController *player = nullptr,
        std::shared_ptr<StateCopyStore> copy = {})
    {
        const auto replicaDirectory = server.directory.filePath(name);
        require(QDir().mkpath(replicaDirectory), "replica directory");
        require(
            database.initialize(QDir(replicaDirectory).filePath("cache.sqlite"), std::move(copy)), "replica database");
        settings = std::make_unique<SettingsController>(&database, player, nullptr);
        attach(server.registry.get(), deviceId);
        QCoro::waitFor(settings->loadLocalAsync());
    }
    void attach(ProviderRegistry *registry, const QByteArray& deviceId = {})
    {
        sync = std::make_unique<SettingsSyncController>(settings.get(), &database, registry, nullptr, deviceId);
        settings->attachSync(sync.get());
        QObject::connect(sync.get(), &SettingsSyncController::cycleFinished, [&] { ++cycles; });
    }
    void load()
    {
        QCoro::waitFor(sync->loadLocalAsync());
    }
    void start()
    {
        load();
        waitUntil([&] { return cycles > 0 && !sync->busy(); }, "bootstrap completes");
    }
    void cycle()
    {
        // An attempt already running (such as one superseded by a source
        // switch) began before this request; its cycleFinished is not ours.
        waitUntil([&] { return !sync->busy(); }, "earlier sync attempt settles");
        const int before = cycles;
        sync->retry();
        waitUntil([&] { return cycles > before && !sync->busy(); }, "explicit sync attempt completes");
    }
    void edit(const QString& key, QVariant value)
    {
        QCoro::waitFor(settings->applyValues({ { key, value } }, ChangeOrigin::User));
    }
    QVariantMap state(const QString& key) const
    {
        return sync->states().value(key).toMap();
    }
    QVariantMap ledger()
    {
        return QJsonDocument::fromJson(
            QCoro::waitFor(database.loadSettingAsync("settingsSync/state/" + sync->accountId())).toUtf8())
            .object()
            .toVariantMap();
    }
};

void outputStaysLocal()
{
    Server server;
    const auto key = QStringLiteral("settings/audioDelayMs");
    const auto account = server.add("output", { { "document", document({ { key, entry(250) } }) } });
    Replica first(server, "first");
    first.start();
    first.sync->setSettingsEnabled({ key, "playback/maxStreamingHeight" }, true);
    first.edit(key, 100);
    first.edit("playback/maxStreamingHeight", "720");
    first.cycle();
    Replica second(server, "second");
    second.start();
    second.sync->setSettingsEnabled({ key, "playback/maxStreamingHeight" }, true);
    second.cycle();
    require(!first.state(key).value("eligible").toBool() && first.settings->value(key).toInt() == 100
            && second.settings->value(key).toInt() == 0 && remoteValue(server.stats(account), key).toInt() == 250
            && second.settings->value("playback/maxStreamingHeight") == "720",
        "device opt-in shares streaming limits but neither imports nor replaces output calibration");
}

void bootstrapAndChannels()
{
    Server server;
    const auto account = server.add("one",
        { { "document",
              document({ { "theme/reducedMotion", entry(true) },
                  { "future/newOption", entry(QVariantMap { { "nested", 7 } }) },
                  { "appearance/uiScalePercent", entry(175) },
                  { "playback/mpvConfigDirectory", entry("/private/path") }, { "credentials/token", entry("secret") },
                  { "client/deviceId", entry("installation-id") },
                  { "tls/trusted/example/certificatePem", entry("private trust") },
                  { "uiSession/snapshot", entry(QVariantMap { { "itemId", "private-item" } }) } }) },
            { "native",
                QVariantMap { { "audioLanguage", "fr" }, { "audioMode", "Smart" }, { "subtitleLanguage", "eng" },
                    { "subtitleMode", "OnlyForced" } } } });
    Replica replica(server, "local");
    replica.start();
    require(replica.sync->enabled() && replica.sync->accountId() == account,
        "sync is default-on and chooses the eligible account");
    require(replica.settings->value("theme/reducedMotion").toBool(), "existing remote portable value wins bootstrap");
    require(QLocale::codeToLanguage(replica.settings->value("audio/language").toString()) == QLocale::French,
        "native language wins bootstrap");
    require(replica.settings->uiScalePercent() == 100, "remote scale cannot cross the local-only boundary");
    auto stats = server.stats(account);
    require(stats.value("preferenceWrites").toList().isEmpty(), "native bootstrap does not echo a remote read");
    require(!records(stats).contains("audio/language") && !records(stats).contains("appearance/uiScalePercent")
            && !records(stats).contains("playback/mpvConfigDirectory") && !records(stats).contains("credentials/token"),
        "native fields and known Never/sensitive keys are absent from outgoing documents");
    require(!records(stats).contains("client/deviceId")
            && !records(stats).contains("tls/trusted/example/certificatePem")
            && !records(stats).contains("uiSession/snapshot"),
        "canonical identity, certificate trust and session-recovery stores never survive an outgoing merge");
    require(records(stats).value("future/newOption").toMap().value("value").toMap().value("nested").toInt() == 7,
        "unknown bounded future data survives initialization writes");
    require(replica.state("audio/language").value("backend") == "native"
            && replica.state("theme/reducedMotion").value("backend") == "spool",
        "writable native mapping takes precedence");
    replica.edit("audio/language", "deu");
    replica.edit("theme/reducedMotion", false);
    replica.cycle();
    stats = server.stats(account);
    require(QLocale::codeToLanguage(stats.value("native").toMap().value("audioLanguage").toString()) == QLocale::German
            && !remoteValue(stats, "theme/reducedMotion").toBool(),
        "one local native edit and one document edit reach their authoritative channels");
    require(replica.state("audio/language").value("status") == "synced"
            && replica.state("theme/reducedMotion").value("status") == "synced",
        "confirmed readbacks expose synchronized state");

    server.configure(account, { { "writable", QVariantList { "audioMode", "subtitleLanguage", "subtitleMode" } } });
    replica.cycle();
    require(replica.state("audio/language").value("backend") == "spool",
        "read-only native field falls back only to real application storage");
    replica.edit("audio/language", "ita");
    replica.cycle();
    stats = server.stats(account);
    require(QLocale::codeToLanguage(remoteValue(stats, "audio/language").toString()) == QLocale::Italian
            && QLocale::codeToLanguage(stats.value("native").toMap().value("audioLanguage").toString())
                == QLocale::German,
        "fallback does not also write a read-only native preference");
}

void provisionalAndReadbackRaces()
{
    Server server;
    const auto account
        = server.add("races", { { "document", document({ { "theme/reducedMotion", entry(true, "100") } }) } });
    server.configure(account, { { "options", QVariantMap { { "blockedOperations", QVariantList { "dataRead" } } } } });
    Replica replica(server, "races");
    replica.load();
    waitUntil([&] { return server.stats(account).value("blockedResponses").toMap().value("dataRead").toInt() == 1; },
        "bootstrap read awaits an explicit release");
    replica.edit("theme/reducedMotion", true);
    replica.edit("theme/reducedMotion", false);
    require(replica.ledger()
                .value("keys")
                .toMap()
                .value("theme/reducedMotion")
                .toMap()
                .value("intent")
                .toMap()
                .value("provisional")
                .toBool(),
        "in-flight bootstrap edits are durably provisional, not prematurely clocked");
    server.configure(account, { { "options", QVariantMap { { "blockedOperations", QVariantList {} } } } });
    waitUntil([&] { return replica.cycles > 0 && !replica.sync->busy(); }, "provisional bootstrap finishes");
    replica.cycle();
    require(replica.sync->settingConflicts().contains("theme/reducedMotion"), "unknown baseline requires a choice");
    replica.sync->resolveSettingConflicts({ "theme/reducedMotion" }, true);
    replica.cycle();
    const auto saved = records(server.stats(account)).value("theme/reducedMotion").toMap();
    require(!saved.value("value").toBool() && Doc::compareClocks(saved.value("clock").toString(), "100") > 0,
        "a provisional edit is stamped above the remote clock observed after it was committed");

    server.configure(
        account, { { "options", QVariantMap { { "blockedOperations", QVariantList { "preferencesWrite" } } } } });
    replica.edit("audio/language", "fra");
    replica.sync->retry();
    waitUntil(
        [&] { return server.stats(account).value("blockedResponses").toMap().value("preferencesWrite").toInt() == 1; },
        "native write awaits an explicit release");
    replica.edit("audio/language", "deu");
    server.configure(account, { { "options", QVariantMap { { "blockedOperations", QVariantList {} } } } });
    waitUntil([&] { return !replica.sync->busy(); }, "older native readback settles");
    require(replica.ledger().value("keys").toMap().value("audio/language").toMap().contains("intent"),
        "an old native write cannot acknowledge a later generation");
    replica.cycle();
    require(QLocale::codeToLanguage(server.stats(account).value("native").toMap().value("audioLanguage").toString())
            == QLocale::German,
        "later native edit survives the earlier readback");

    server.configure(account, { { "options", QVariantMap { { "blockedOperations", QVariantList { "dataWrite" } } } } });
    replica.edit("theme/reducedMotion", true);
    replica.sync->retry();
    waitUntil([&] { return server.stats(account).value("blockedResponses").toMap().value("dataWrite").toInt() == 1; },
        "document write awaits an explicit release");
    replica.edit("theme/reducedMotion", false);
    server.configure(account, { { "options", QVariantMap { { "blockedOperations", QVariantList {} } } } });
    waitUntil([&] { return !replica.sync->busy(); }, "older document cycle settles");
    replica.cycle();
    require(!remoteValue(server.stats(account), "theme/reducedMotion").toBool(),
        "document readback cannot erase a newer generation");
}

void editsWhileSourceUnloaded()
{
    Server server;
    const auto account = server.add("waiting");
    waitUntil([&] { return server.registry->accountSaved(account); }, "the account is saved");
    ProviderRegistry waiting(&server.database);
    Replica local(server, "local");
    local.start();
    Replica peer(server, "peer");
    peer.start();

    local.attach(&waiting);
    local.load();
    local.edit("theme/reducedMotion", true);
    QCoro::waitFor(waiting.restore());
    require(waiting.phase(account) == AccountPhase::Waiting && local.sync->status() == "unloaded",
        "the selected account is kept without its source");
    local.edit("theme/accent", "1");
    local.edit("theme/technicalMetadata", "Hidden");
    peer.edit("theme/accent", "2");
    peer.cycle();

    local.attach(server.registry.get());
    local.load();
    local.cycle();
    const auto stats = server.stats(account);
    require(
        remoteValue(stats, "theme/technicalMetadata") == "Hidden" && remoteValue(stats, "theme/reducedMotion").toBool(),
        "unopposed edits before and after registry restore reach the account when its source returns");
    require(local.sync->settingConflicts().contains("theme/accent") && local.settings->value("theme/accent") == "1"
            && remoteValue(stats, "theme/accent") == "2",
        "an edit while the source is unloaded competes with the peer's edit");
}

void inactiveViewerEdits()
{
    Server server;
    ProviderRegistry waiting(&server.database);
    const auto account = server.add("primary", {}, true, "same");
    Replica first(server, "first");
    first.start();
    first.sync->setForeground(false);
    first.edit("theme/accent", "1");
    const auto other = server.add("other", {}, true, "same");
    first.edit("theme/accent", "0");
    first.edit("theme/accent", "2");
    waitUntil([&] { return server.registry->accountSaved(other); }, "the viewer switch is saved");
    QCoro::waitFor(waiting.restore());
    first.attach(&waiting);
    first.load();
    require(waiting.phase(account) == AccountPhase::Waiting && !waiting.expectedAccountIds().contains(account),
        "the unloaded sync viewer is still switched off");
    first.edit("theme/reducedMotion", true);
    first.attach(server.registry.get());
    first.sync->setForeground(false);
    first.load();
    server.registry->useAccount(account);
    waitUntil([&] { return server.registry->sourceRunning(account); }, "sync viewer returns");
    first.sync->setForeground(true);
    first.cycle();
    Replica peer(server, "peer");
    peer.start();
    require(peer.settings->value("theme/accent") == "1" && remoteValue(server.stats(account), "theme/accent") == "1"
            && !remoteValue(server.stats(account), "theme/reducedMotion").toBool(),
        "only the selected viewer's offline edits reach the account");
}

void onlyViewerSwitchedOff(bool otherSource)
{
    Server server;
    const auto account = server.add("alone");
    Replica first(server, "first");
    first.start();
    first.sync->setForeground(false);
    server.registry->setAccountEnabled(account, false);
    require(server.registry->expectedAccountIds().isEmpty(), "no other viewer is selected");
    if (otherSource)
        server.add("unrelated", {}, true, "another server");
    first.edit("theme/reducedMotion", true);
    first.edit("theme/accent", "1");
    server.registry->useAccount(account);
    waitUntil([&] { return server.registry->sourceRunning(account); }, "the only viewer returns");
    Replica peer(server, "peer");
    peer.start();
    peer.edit("theme/accent", "2");
    peer.cycle();
    first.sync->setForeground(true);
    first.cycle();
    require(remoteValue(server.stats(account), "theme/reducedMotion").toBool(),
        "the returning viewer keeps the local edit");
    require(first.sync->settingConflicts().contains("theme/accent"), "competing edits still ask");
}

void competingEdits()
{
    Server server;
    const auto account = server.add("both");
    Replica first(server, "first");
    first.start();
    Replica second(server, "second");
    second.start();
    first.sync->setForeground(false);
    first.edit("theme/accent", "1");
    first.edit("audio/language", "fra");
    second.edit("theme/accent", "2");
    second.edit("audio/language", "deu");
    second.cycle();
    first.sync->setForeground(true);
    first.cycle();
    const auto choices = first.sync->settingConflicts();
    require(choices.size() == 2 && choices.contains("theme/accent") && choices.contains("audio/language"),
        "ordinary sync asks about competing edits on both channels");
    first.sync->resolveSettingConflicts(choices.keys(), true);
    first.cycle();
    second.cycle();
    require(second.settings->value("theme/accent") == "1"
            && second.settings->value("audio/language") == first.settings->value("audio/language"),
        "one answer settles both edits");
    second.sync->setForeground(false);
    second.edit("theme/accent", "2");
    second.edit("theme/accent", "1");
    first.edit("theme/accent", "0");
    first.cycle();
    second.sync->setForeground(true);
    second.cycle();
    require(second.sync->settingConflicts().isEmpty() && second.settings->value("theme/accent") == "0"
            && remoteValue(server.stats(account), "theme/accent") == "0",
        "an edit undone before sync leaves only the peer's change");

    // A fresh edit with a smaller clock is still a change.
    auto remote = records(server.stats(account));
    remote.insert("theme/accent", entry("2", "1"));
    server.configure(account, { { "document", document(remote) } });
    first.edit("theme/accent", "1");
    first.cycle();
    require(first.sync->settingConflicts().contains("theme/accent")
            && remoteValue(server.stats(account), "theme/accent") == "2",
        "a higher local stamp cannot break a tie");
    first.sync->resolveSettingConflicts({ "theme/accent" }, false);
    first.cycle();
    second.cycle();
    require(first.settings->value("theme/accent") == "2" && second.settings->value("theme/accent") == "2",
        "a remote-only change wins even with a lower clock");
    second.edit("theme/accent", "1");
    first.edit("theme/accent", "1");
    second.cycle();
    first.cycle();
    require(first.sync->settingConflicts().isEmpty() && remoteValue(server.stats(account), "theme/accent") == "1",
        "matching edits converge without asking");
}

void alternatingEdits()
{
    Server server;
    const auto account = server.add("weak");
    Replica first(server, "first");
    first.start();
    Replica second(server, "second");
    second.start();
    const QString key = "theme/accent";
    QVariantMap old;
    for (int n = 0; n < 6; ++n) {
        auto& writer = n % 2 ? second : first;
        auto& reader = n % 2 ? first : second;
        const QString value = QString::number((n + 1) % 3);
        writer.edit(key, value);
        writer.cycle();
        reader.cycle();
        require(reader.settings->value(key) == value, "the other device sees each edit");
        if (!n)
            old = records(server.stats(account));
    }
    require(first.ledger().value("keys").toMap().value(key).toMap().value("seen").toMap().size() == 2,
        "one clock per writer suffices");
    server.configure(account, { { "document", document(old) } });
    first.cycle();
    second.cycle();
    require(first.settings->value(key) == "0" && second.settings->value(key) == "0"
            && remoteValue(server.stats(account), key) == "0",
        "even the first replaced copy stays retired");
    old.insert(key, entry("2", "1", QLatin1Char('f')));
    server.configure(account, { { "document", document(old) } });
    first.cycle();
    second.cycle();
    require(first.settings->value(key) == "2" && second.settings->value(key) == "2",
        "a device with a new local ledger can start counting again");
}

// A server answers with a copy from two changes ago.
void olderCopyReturns()
{
    Server server;
    const auto account = server.add("older");
    Replica replica(server, "older");
    replica.start();
    const auto put = [&](const char *value, const char *clock) {
        auto remote = records(server.stats(account));
        remote.insert("theme/accent", entry(value, clock));
        server.configure(account, { { "document", document(remote) } });
        replica.cycle();
    };
    put("2", "1001");
    put("1", "1002");
    put("0", "1003");
    require(replica.settings->value("theme/accent") == "0", "the changes of another device arrive");
    put("2", "1001");
    require(replica.settings->value("theme/accent") == "0" && remoteValue(server.stats(account), "theme/accent") == "0",
        "the last change stays and is written back");
}

void staleReadBeforeWrite()
{
    Server server;
    const auto account = server.add("weak");
    Replica first(server, "first");
    first.start();
    Replica second(server, "second");
    second.start();
    server.configure(account, { { "options", QVariantMap { { "blockNextRead", true } } } });
    first.edit("theme/reducedMotion", true);
    first.sync->retry();
    waitUntil([&] { return server.stats(account).value("blockedResponses").toMap().contains("heldRead"); },
        "one device holds an old snapshot");
    second.edit("theme/accent", "2");
    second.cycle();
    server.configure(account, {});
    waitUntil([&] { return !first.sync->busy(); }, "stale reader finishes");
    const auto stats = server.stats(account);
    require(remoteValue(stats, "theme/reducedMotion").toBool(), "the stale reader sent its edit");
    require(
        remoteValue(stats, "theme/accent") == "2", "a stale reader preserves the edit of a device that already left");
    const auto agreed = records(stats);
    auto lost = agreed;
    lost.remove("theme/reducedMotion");
    server.configure(account, { { "document", document(lost) } });
    first.cycle();
    require(records(server.stats(account)) == agreed, "the next refresh repairs a lost write without a new edit");

    server.configure(account, { { "options", QVariantMap { { "blockNextPreferenceRead", true } } } });
    first.edit("audio/language", "fra");
    first.sync->retry();
    waitUntil([&] { return server.stats(account).value("blockedResponses").toMap().contains("heldRead"); },
        "one device holds old preferences");
    second.edit("audio/language", "deu");
    second.cycle();
    server.configure(account, {});
    first.cycle();
    require(first.sync->settingConflicts().contains("audio/language")
            && QLocale::codeToLanguage(server.stats(account).value("native").toMap().value("audioLanguage").toString())
                == QLocale::German,
        "a preference change during a stale read is not overwritten");
}

void weakConvergenceAndCas()
{
    Server server;
    const auto account = server.add("weak");
    Replica first(server, "first");
    first.start();
    Replica second(server, "second");
    second.start();
    first.edit("theme/reducedMotion", true);
    first.cycle();
    const auto acknowledged = records(server.stats(account)).value("theme/reducedMotion");
    auto raced = records(server.stats(account));
    raced.remove("theme/reducedMotion");
    raced.insert("theme/technicalMetadata", entry("Hidden", "10000", QLatin1Char('b')));
    server.configure(account, { { "document", document(raced) } });
    second.cycle();
    first.cycle();
    second.cycle();
    const auto converged = records(server.stats(account));
    require(converged.value("theme/reducedMotion") == acknowledged
            && converged.value("theme/technicalMetadata") == raced.value("theme/technicalMetadata"),
        "retained acknowledged maxima repair weak overwrites while preserving another device's different-key edit");
    require(first.settings->value("theme/technicalMetadata") == "Hidden"
            && second.settings->value("theme/reducedMotion").toBool(),
        "two independent local replicas converge after reconnecting");

    server.configure(
        account, { { "options", QVariantMap { { "overwriteCount", 2 }, { "concurrentDocument", document({}) } } } });
    first.edit("theme/reducedMotion", false);
    const int before = server.stats(account).value("writes").toList().size();
    first.cycle();
    require(server.stats(account).value("writes").toList().size() == before + 2
            && first.state("theme/reducedMotion").value("status") == "error",
        "weak writes stop after two raced readbacks");
    require(first.ledger().value("replica").toMap().value("entries").toMap().contains("theme/reducedMotion"),
        "missing readback never erases the durable per-key maximum");
    first.cycle();
    require(!remoteValue(server.stats(account), "theme/reducedMotion").toBool(),
        "later explicit refresh repairs without requiring a new edit");

    const auto cas = server.add("cas", { { "cas", true } });
    first.sync->setAccountId(cas);
    require(first.sync->accountId() == account && first.sync->accountChangePending(),
        "source selection requires confirmation");
    first.sync->confirmAccountChange(true);
    first.cycle();
    const auto competing = document({ { "future/concurrent", entry("retained", "500") } });
    server.configure(
        cas, { { "options", QVariantMap { { "conflictOnce", true }, { "concurrentDocument", competing } } } });
    first.edit("theme/reducedMotion", true);
    first.cycle();
    require(remoteValue(server.stats(cas), "future/concurrent") == "retained"
            && remoteValue(server.stats(cas), "theme/reducedMotion").toBool(),
        "a real CAS conflict rereads and merges the competing revision");
    const auto casWrites = server.stats(cas).value("writes").toList();
    require(casWrites.last().toMap().contains("expectedRevision"), "CAS uses the actual backend revision");
}

void unsentEditSurvivesSyncPause()
{
    Server server;
    const auto account = server.add("pause");
    const auto key = QStringLiteral("theme/reducedMotion");
    {
        Replica replica(server, "paused");
        replica.start();
        replica.edit(key, true);
        replica.sync->setEnabled(false);
        replica.database.flush();
        require(!remoteValue(server.stats(account), key).toBool(), "the edit was not sent before switching sync off");
    }
    Replica resumed(server, "paused");
    resumed.load();
    require(!resumed.sync->enabled(), "sync stays off across restart");
    resumed.sync->setEnabled(true);
    resumed.cycle();
    require(resumed.settings->value(key).toBool() && remoteValue(server.stats(account), key).toBool(),
        "an unsent change survives turning sync off, restarting and turning it back on");
}

void pausedEditSurvivesAnotherWindow()
{
    Server server;
    const auto account = server.add("shared");
    const auto key = QStringLiteral("theme/reducedMotion");
    {
        Replica first(server, "shared-state");
        first.start();
        first.sync->setEnabled(false);
        first.database.flush();
        Replica other(server, "shared-state");
        other.load();
        require(!other.sync->enabled(), "both windows have sync switched off");
        first.edit(key, true);
        const auto pending = first.ledger().value("keys").toMap().value(key);
        other.edit("theme/technicalMetadata", "Hidden");
        require(other.ledger().value("keys").toMap().value(key) == pending,
            "saving a different setting preserves the other window's edit");
        other.sync->setSettingEnabled("i18n/locale", false);
        other.database.flush();
    }
    Replica resumed(server, "shared-state");
    resumed.load();
    resumed.sync->setEnabled(true);
    resumed.cycle();
    require(resumed.settings->value(key).toBool() && remoteValue(server.stats(account), key).toBool(),
        "changing a different exclusion in another window preserves an unsent edit");
}

void excludedLocalEditSurvivesReEnabling()
{
    Server server;
    const auto account
        = server.add("exclude-restore", { { "document", document({ { "theme/reducedMotion", entry(true) } }) } });
    Replica replica(server, "exclude-restore-local");
    replica.start();
    require(replica.settings->value("theme/reducedMotion").toBool(), "the remote value bootstraps");
    // The viewer stops syncing one setting, then changes it on this device.
    replica.sync->setSettingEnabled("theme/reducedMotion", false);
    replica.edit("theme/reducedMotion", false);
    replica.cycle();
    require(!replica.settings->value("theme/reducedMotion").toBool(), "the local change stays while excluded");
    require(remoteValue(server.stats(account), "theme/reducedMotion").toBool(), "an excluded setting is never pushed");
    require(replica.sync->status() == "synced", "an excluded edit does not leave sync permanently pending");
    // Turning that setting's sync back on must not throw the change away.
    replica.sync->setSettingEnabled("theme/reducedMotion", true);
    replica.cycle();
    require(!replica.settings->value("theme/reducedMotion").toBool()
            && !remoteValue(server.stats(account), "theme/reducedMotion").toBool(),
        "a change made while a setting was excluded survives re-enabling its sync");
}

void watchedThresholdStaysOnThisDevice()
{
    Server server;
    const auto key = QStringLiteral("playback/watchedThresholdPercent");
    const auto account = server.add("threshold", { { "document", document({ { key, entry(80) } }) } });
    {
        Replica previous(server, "threshold");
        QCoro::waitFor(previous.settings->applyValues({ { key, 70 } }, ChangeOrigin::RemoteSync));
    }
    Replica resumed(server, "threshold");
    resumed.start();
    require(!resumed.state(key).value("enabled").toBool() && resumed.settings->value(key).toInt() == 70,
        "the last synced threshold stays as this device's starting value");
    resumed.edit(key, 75);
    resumed.cycle();
    require(remoteValue(server.stats(account), key).toInt() == 80, "a local edit leaves the remote threshold alone");
}

void firstOptInAfterEdit()
{
    Server server;
    const auto key = QStringLiteral("playback/maxStreamingHeight");
    const auto account = server.add("opt-in", { { "document", document({ { key, entry("2160") } }) } });
    {
        Replica replica(server, "opt-in");
        replica.start();
        require(!replica.state(key).value("enabled").toBool(), "resolution is device-only by default");
        replica.edit(key, "720");
    }
    Replica resumed(server, "opt-in");
    resumed.start();
    resumed.sync->setSettingEnabled(key, true);
    resumed.cycle();
    require(resumed.sync->settingConflicts().contains(key) && remoteValue(server.stats(account), key) == "2160"
            && resumed.settings->value(key) == "720",
        "first opt-in asks before replacing an unseen account value");
    resumed.sync->deferSettingConflicts();
    resumed.edit(key, "1080");
    resumed.cycle();
    require(resumed.sync->settingConflicts().contains(key) && remoteValue(server.stats(account), key) == "2160"
            && resumed.settings->value(key) == "1080",
        "editing again after Decide later still asks before replacing the account value");
    resumed.sync->resolveSettingConflicts({ key }, false);
    resumed.cycle();
    require(resumed.settings->value(key) == "2160", "the unseen account value can be chosen");
}

void editBeforeOptInIsAnswered()
{
    Server server;
    const auto key = QStringLiteral("playback/maxStreamingHeight");
    const auto account = server.add("opt-in-wait", { { "document", document({ { key, entry("2160") } }) } });
    Replica replica(server, "opt-in-wait");
    replica.start();
    server.configure(account, { { "options", QVariantMap { { "blockedOperations", QVariantList { "dataRead" } } } } });
    replica.sync->setSettingEnabled(key, true);
    waitUntil([&] { return server.stats(account).value("blockedResponses").toMap().value("dataRead").toInt() == 1; },
        "the opt-in read awaits an explicit release");
    replica.edit(key, "720");
    server.configure(account, { { "options", QVariantMap { { "blockedOperations", QVariantList {} } } } });
    replica.cycle();
    require(replica.sync->settingConflicts().contains(key) && remoteValue(server.stats(account), key) == "2160"
            && replica.settings->value(key) == "720",
        "an edit made before the account first answers cannot replace its unseen value");
    replica.sync->resolveSettingConflicts({ key }, true);
    replica.cycle();
    require(remoteValue(server.stats(account), key) == "720", "the device's value is sent once chosen");
}

void newerAccountChoiceDuringPause()
{
    Server server;
    const auto key = QStringLiteral("theme/technicalMetadata");
    const auto account = server.add("newer");
    Replica replica(server, "newer");
    replica.start();
    replica.sync->setSettingEnabled(key, false);
    replica.edit(key, "Hidden");
    auto entries = records(server.stats(account));
    entries.insert(key, entry("Future choice", "10000"));
    server.configure(account, { { "document", document(entries) } });
    replica.sync->resetSettingOverrides();
    replica.cycle();
    require(replica.sync->settingConflicts().value(key).toMap().value("account") == "Future choice"
            && records(server.stats(account)).value(key) == entries.value(key),
        "a newer build's choice waits for an answer even when this build cannot apply it");
    replica.sync->resolveSettingConflicts({ key }, false);
    replica.cycle();
    require(replica.sync->settingConflicts().isEmpty()
            && records(server.stats(account)).value(key) == entries.value(key)
            && replica.settings->value(key) == "Hidden",
        "keeping an unsupported account choice neither replaces it nor applies it here");
}

void ownUploadBeforePause()
{
    Server server;
    const auto key = QStringLiteral("theme/technicalMetadata");
    const auto account = server.add("own-upload");
    {
        Replica replica(server, "own-upload");
        replica.start();
        server.configure(
            account, { { "options", QVariantMap { { "blockedOperations", QVariantList { "dataWrite" } } } } });
        replica.edit(key, "Hidden");
        replica.sync->retry();
        waitUntil(
            [&] { return remoteValue(server.stats(account), key) == "Hidden"; }, "the upload lands before its reply");
        replica.sync->setEnabled(false);
        server.configure(account, { { "options", QVariantMap { { "blockedOperations", QVariantList {} } } } });
        replica.edit(key, "On details only");
        replica.database.flush();
    }
    Replica resumed(server, "own-upload");
    resumed.load();
    resumed.sync->setEnabled(true);
    resumed.cycle();
    require(resumed.sync->settingConflicts().isEmpty() && remoteValue(server.stats(account), key) == "On details only",
        "the last upload from this device is not a competing edit after a pause and restart");
}

void reselectWhilePausing()
{
    // A viewer picks 1, restores 0, then excludes accent and explicitly picks
    // 1 again. The account changes to 2. Interrupt the restore at each boundary.
    bool preserved = true;
    for (const QString scenario : { "together", "alone", "native" }) {
        const bool native = scenario == "native";
        const QString key = native ? "subtitles/mode" : "theme/accent";
        const QString read = native ? "preferencesRead" : "dataRead";
        const QString write = native ? "preferencesWrite" : "dataWrite";
        QVariantMap here { { key, native ? "Smart" : "1" } };
        QVariantMap there { { key, native ? "Always" : "2" } };
        if (scenario == "together") {
            here.insert("subtitles/textColor", "#ffff00");
            here.insert("theme/technicalMetadata", "Hidden");
            there.insert("subtitles/textColor", "#00ffff");
            there.insert("theme/technicalMetadata", "On details only");
        }
        for (const QString stage : { "saving", "reading", "writing", "readback", "settled" }) {
            Server server;
            const auto account = server.add("reselect");
            Replica replica(server, "device");
            replica.start();
            const auto original = replica.settings->value(key);
            replica.edit(key, here.value(key));
            replica.cycle();
            require(replica.state(key).value("status") == "synced", "the earlier choice was acknowledged");

            const auto hold = [&](const QString& operation) {
                const QVariantList blocked = operation.isEmpty() ? QVariantList {} : QVariantList { operation };
                server.configure(account, { { "options", QVariantMap { { "blockedOperations", blocked } } } });
            };
            const auto awaitReply = [&](const QString& operation) {
                waitUntil([&] { return server.stats(account).value("blockedResponses").toMap().contains(operation); },
                    "the restore reaches its selected sync boundary");
            };
            if (stage == "saving") {
                replica.settings->setValue(key, original);
            } else if (stage == "settled") {
                replica.edit(key, original);
                replica.cycle();
            } else {
                const auto operation = stage == "reading" ? read : write;
                hold(operation);
                replica.edit(key, original);
                replica.sync->retry();
                awaitReply(operation);
                if (stage == "readback") {
                    hold(read);
                    awaitReply(read);
                }
            }

            replica.sync->setSettingsEnabled(here.keys(), false);
            for (auto it = here.cbegin(); it != here.cend(); ++it)
                replica.settings->setValue(it.key(), it.value());
            hold({});
            auto stats = server.stats(account);
            if (native) {
                auto values = stats.value("native").toMap();
                values.insert("subtitleMode", there.value(key));
                server.configure(account, { { "native", values } });
            } else {
                auto entries = records(stats);
                for (auto it = there.cbegin(); it != there.cend(); ++it)
                    entries.insert(it.key(), entry(it.value(), "1000000"));
                server.configure(account, { { "document", document(entries) } });
            }
            replica.sync->resetSettingOverrides();
            replica.cycle();
            replica.cycle(); // An unanswered conflict must survive another read.
            stats = server.stats(account);
            const auto conflicts = replica.sync->settingConflicts();
            std::cerr << scenario.toStdString() << "/" << stage.toStdString();
            for (auto it = here.cbegin(); it != here.cend(); ++it) {
                const auto device = replica.settings->value(it.key());
                const auto remote
                    = native ? stats.value("native").toMap().value("subtitleMode") : remoteValue(stats, it.key());
                std::cerr << " " << it.key().toStdString() << "=" << device.toString().toStdString() << "/"
                          << remote.toString().toStdString() << (conflicts.contains(it.key()) ? " asked" : " silent");
                const bool bothChanged = it.key() != key || stage == "settled";
                preserved &= conflicts.contains(it.key()) == bothChanged && remote == there.value(it.key())
                    && device == (bothChanged ? it.value() : remote);
            }
            std::cerr << '\n';
        }
    }
    require(preserved, "only a change from the last acknowledged value competes with the remote edit");
}

void evictionReturnsAnOldEdit()
{
    struct Copy final : StateCopyStore {
        QByteArray data;
        QByteArray read() override
        {
            return data;
        }
        bool write(const QByteArray& bytes) override
        {
            data = bytes;
            return true;
        }
    };
    Server server;
    const auto account = server.add("evicted");
    const auto details = QStringLiteral("theme/technicalMetadata");
    const auto language = QStringLiteral("audio/language");
    const auto french = QLocale::languageToCode(QLocale::French, QLocale::ISO639Part2);
    const auto german = QLocale::languageToCode(QLocale::German, QLocale::ISO639Part2);
    const auto store = std::make_shared<Copy>();
    QByteArray waiting;
    {
        Replica first(server, "before", {}, nullptr, store);
        first.start();
        QCoro::waitFor(first.database.saveSettings({ { QString(ProviderAccountsKey),
            QStringLiteral(R"({"format":2,"accounts":[{"id":"%1"}]})").arg(account) } }));
        first.edit(details, "Hidden");
        first.edit(language, french);
        first.database.flush();
        waiting = store->data;
        first.cycle();
        require(remoteValue(server.stats(account), details) == "Hidden"
                && server.stats(account).value("native").toMap().value("audioLanguage") == french,
            "both edits are confirmed after the copy was made");
    }
    Replica other(server, "other");
    other.start();
    other.edit(details, "On details only");
    other.edit(language, german);
    other.cycle();
    store->data = waiting;
    Replica restored(server, "after", {}, nullptr, store);
    restored.start();
    restored.cycle();
    require(restored.ledger().value("keys").toMap().contains(details), "the copy brought the edits back");
    require(remoteValue(server.stats(account), details) == "On details only",
        "a returned document edit loses to the newer one");
    require(server.stats(account).value("native").toMap().value("audioLanguage") == german,
        "a returned provider preference does not undo a newer choice unasked");
}

// Stands in for a catalogue that spells one choice another way.
class ChoiceTranslator final : public QTranslator {
public:
    bool isEmpty() const override
    {
        return false;
    }
    QString translate(const char *context, const char *source, const char *, int) const override
    {
        return qstrcmp(context, "SettingsSchema") == 0 && qstrcmp(source, "Never") == 0 ? QStringLiteral("Not ever")
                                                                                        : QString();
    }
};

void conflictsAfterSyncPause()
{
    Server server;
    const auto account = server.add("both");
    const auto details = QStringLiteral("theme/technicalMetadata");
    const auto language = QStringLiteral("audio/language");
    const auto french = QLocale::languageToCode(QLocale::French, QLocale::ISO639Part2);
    const auto german = QLocale::languageToCode(QLocale::German, QLocale::ISO639Part2);
    {
        Replica first(server, "paused");
        first.start();
        first.edit(details, "Hidden"); // Still unsent when sync stops.
        first.sync->setEnabled(false);
        first.edit(language, french);
        first.database.flush();
    }
    Replica other(server, "other");
    other.start();
    other.edit(details, "On details only");
    other.edit(language, german);
    other.edit("theme/reducedMotion", true);
    other.cycle();
    {
        Replica resumed(server, "paused");
        resumed.load();
        resumed.sync->setEnabled(true);
        resumed.cycle();
        resumed.cycle();
        const auto conflicts = resumed.sync->settingConflicts();
        require(conflicts.size() == 2 && conflicts.value(details).toMap().value("device") == "Never"
                && conflicts.value(details).toMap().value("account") == "Details page only"
                && conflicts.value(language).toMap().value("device") == "French"
                && conflicts.value(language).toMap().value("account") == "German",
            "sync resumption asks about both native and document edits after a restart");
        ChoiceTranslator translator;
        QCoreApplication::installTranslator(&translator);
        require(resumed.sync->settingConflicts().value(details).toMap().value("device") == "Not ever",
            "the question names the choices as the settings page does");
        QCoreApplication::removeTranslator(&translator);
        require(resumed.settings->value("theme/reducedMotion").toBool() && resumed.settings->value(details) == "Hidden"
                && resumed.settings->value(language) == french
                && remoteValue(server.stats(account), details) == "On details only"
                && server.stats(account).value("native").toMap().value("audioLanguage") == german,
            "unopposed changes flow while conflicts leave both copies untouched");
    }
    Replica restarted(server, "paused");
    restarted.start();
    require(restarted.sync->settingConflicts().size() == 2, "unanswered choices survive a restart");
    restarted.sync->resolveSettingConflicts({ details }, false);
    restarted.sync->resolveSettingConflicts({ language }, true);
    restarted.cycle();
    require(restarted.settings->value(details) == "On details only"
            && remoteValue(server.stats(account), details) == "On details only"
            && server.stats(account).value("native").toMap().value("audioLanguage") == french
            && restarted.sync->settingConflicts().isEmpty(),
        "each answer selects only that setting's winner");
    restarted.sync->setSettingEnabled(details, false);
    restarted.edit(details, "Hidden");
    other.edit(details, "Always");
    other.cycle();
    restarted.sync->resetSettingOverrides();
    restarted.cycle();
    require(restarted.sync->settingConflicts().contains(details), "reset asks again on a later conflict");
    other.edit(details, "On details only");
    other.cycle();
    restarted.sync->resolveSettingConflicts({ details }, true);
    restarted.cycle();
    require(restarted.sync->settingConflicts().contains(details)
            && remoteValue(server.stats(account), details) == "On details only",
        "a choice cannot overwrite another change made since the prompt");
}

void optOutSourceAndRestart()
{
    Server server;
    const auto a = server.add("A");
    const auto b = server.add("B", { { "document", document({ { "theme/reducedMotion", entry(true) } }) } });
    auto replica = std::make_unique<Replica>(server, "persisted");
    replica->start();
    replica->sync->setSettingEnabled("theme/reducedMotion", false);
    replica->edit("theme/reducedMotion", true);
    replica->cycle();
    require(!remoteValue(server.stats(a), "theme/reducedMotion").toBool(),
        "per-key opt-out keeps a local edit off the server");
    auto remote = records(server.stats(a));
    remote.insert("theme/reducedMotion", entry(false, "10000"));
    server.configure(a, { { "document", document(remote) } });
    replica->edit("theme/technicalMetadata", "Hidden");
    replica->cycle();
    require(records(server.stats(a)).value("theme/reducedMotion") == remote.value("theme/reducedMotion"),
        "opted-out writes carry latest remote records, never a retained local winner");
    replica->sync->setSettingEnabled("theme/reducedMotion", true);
    replica->cycle();
    require(replica->settings->value("theme/reducedMotion").toBool()
            && remoteValue(server.stats(a), "theme/reducedMotion").toBool()
            && replica->sync->settingConflicts().isEmpty()
            && Doc::compareClocks(
                   records(server.stats(a)).value("theme/reducedMotion").toMap().value("clock").toString(), "10000")
                > 0,
        "a higher stamp with the same value leaves only the excluded local edit to send");
    replica->edit("theme/reducedMotion", false);
    replica->cycle();

    server.configure(a, { { "options", QVariantMap { { "offline", true } } } });
    replica->edit("theme/reducedMotion", true);
    replica->cycle();
    require(replica->state("theme/reducedMotion").value("status") == "offline",
        "an unreachable backend is distinguished from invalid data while its source remains active");
    require(replica->ledger().value("keys").toMap().value("theme/reducedMotion").toMap().contains("intent"),
        "offline local intent is durable");
    replica.reset();
    replica = std::make_unique<Replica>(server, "persisted");
    replica->start();
    server.configure(a, { { "options", QVariantMap { { "offline", false } } } });
    replica->cycle();
    require(remoteValue(server.stats(a), "theme/reducedMotion").toBool(),
        "restart/reconnect to same source retains dirty intent");

    server.configure(a, { { "options", QVariantMap { { "offline", true } } } });
    replica->edit("theme/reducedMotion", false);
    replica->sync->setAccountId(b);
    replica->sync->confirmAccountChange(false);
    require(replica->sync->accountId() == a, "cancelled source switch retains authority");
    replica->sync->setAccountId(b);
    replica->sync->confirmAccountChange(true);
    replica->cycle();
    require(
        replica->settings->value("theme/reducedMotion").toBool(), "destination source bootstraps its own remote state");
    server.configure(a, { { "options", QVariantMap { { "offline", false } } } });
    replica->sync->setAccountId(a);
    replica->sync->confirmAccountChange(true);
    replica->cycle();
    require(
        replica->settings->value("theme/reducedMotion").toBool(), "A to B to A discards A's departing unsent intent");
    replica->sync->setEnabled(false);
    replica->edit("theme/reducedMotion", false);
    const int writes = server.stats(a).value("writes").toList().size();
    replica.reset();
    replica = std::make_unique<Replica>(server, "persisted");
    replica->load();
    require(!replica->sync->enabled() && !replica->settings->value("theme/reducedMotion").toBool(),
        "off plus local edit plus restart never replays the remote replica");
    require(server.stats(a).value("writes").toList().size() == writes, "disabled restart performs no network writes");
    replica->sync->setEnabled(true);
    replica->cycle();
    require(!remoteValue(server.stats(a), "theme/reducedMotion").toBool(),
        "an edit made while sync was off survives re-enabling after restart");
    server.registry->removeAccount(a);
    waitUntil([&] { return !replica->sync->busy(); }, "removed source pauses");
    require(replica->sync->accountId() == a && !replica->sync->summary().isEmpty(),
        "removing the selected source retains an explicit selection prompt instead of importing B");
}

void invalidLocalState()
{
    Server server;
    const auto id = server.add("retry");
    Replica replica(server, "invalid");
    const QString ledger = "settingsSync/state/" + id;
    const QVariantMap saved { { "settingsSync/accountId", id }, { "settingsSync/enabled", "false" },
        { "settingsSync/overrides", "{invalid" },
        { "settingsSync/audioFilterRecovery", QStringLiteral(R"({"%1":{"key":"private"}})").arg(id) },
        { ledger, R"({"format":1,"counter":"42","keys":{},"replica":{"format":1,"entries":{}}})" } };
    QCoro::waitFor(replica.database.saveSettings(saved));
    replica.load();
    require(replica.sync->status() == "saveFailed", "invalid controls pause sync");
    bool retried = false;
    QObject::connect(replica.sync.get(), &SettingsSyncController::changed, [&] { retried = true; });
    replica.sync->retry();
    replica.sync->retry();
    waitUntil([&] { return retried; }, "retry reads the controls again");
    replica.edit("theme/reducedMotion", true);
    require(replica.sync->status() == "saveFailed"
            && QCoro::waitFor(replica.database.loadValuesAsync(saved.keys())) == saved,
        "retry and local edits cannot replace unread sync controls or ledger with defaults");
    replica.database.saveSetting("settingsSync/overrides", "{}");
    replica.sync->retry();
    waitUntil([&] { return replica.sync->status() == "off"; }, "retry recovers a repaired setting");
    replica.edit("theme/reducedMotion", false);
    require(replica.ledger().value("counter") == "42", "the original ledger was read");
}

void removalDuringLoad()
{
    Server server;
    const auto id = server.add("loading");
    waitUntil([&] { return server.registry->accountSaved(id); }, "the loading account is saved");
    Replica replica(server, "loading-state");
    replica.database.saveSetting("settingsSync/enabled", "false");
    const auto controls = QStringList { "settingsSync/overrides", "settingsSync/audioFilterRecovery" };
    for (const auto& key : controls)
        replica.database.saveSetting(key, QStringLiteral(R"({"%1":{"key":"private"}})").arg(id));

    // Hold the replica's read until the independent registry has committed.
    // No subsequent account event can rescue a missed reconciliation.
    QSemaphore resume;
    DatabaseManagerTestAccess::inspect(replica.database, [&] {
        QMetaObject::invokeMethod(
            QAbstractEventDispatcher::instance(), [&] { resume.acquire(); }, Qt::QueuedConnection);
    });
    auto loading = replica.sync->loadLocalAsync();
    server.registry->removeAccount(id);
    waitUntil([&] { return !server.registry->keptAccountIds().contains(id) && !server.registry->accountSaved(id); },
        "the removal commits while the replica is still loading");
    resume.release();
    QCoro::waitFor(std::move(loading));
    for (const auto& key : controls)
        require(!QCoro::waitFor(replica.database.loadSettingAsync(key)).contains(id),
            "load completion retires sync data removed during the read");
}

void removedAccountControls()
{
    Server server;
    const auto a = server.add("a");
    const auto b = server.add("b");
    Replica replica(server, "removal");
    const auto controls
        = { QStringLiteral("settingsSync/overrides"), QStringLiteral("settingsSync/audioFilterRecovery") };
    replica.database.saveSetting("settingsSync/accountId", a);
    replica.database.saveSetting("settingsSync/enabled", "false");
    const QJsonObject recovery { { "key", "saved-key" }, { "outputSecret", "saved-secret" } };
    const QJsonObject exclusions { { "theme/reducedMotion", false } };
    for (const auto& key : controls) {
        const auto row = key.endsWith("overrides") ? exclusions : recovery;
        replica.database.saveSetting(
            key, QString::fromUtf8(QJsonDocument(QJsonObject { { a, row }, { b, row } }).toJson()));
    }
    replica.load();
    for (const auto& id : { b, a }) {
        server.registry->removeAccount(id);
        waitUntil([&] { return !server.registry->keptAccountIds().contains(id) && !server.registry->accountSaved(id); },
            "the account removal was saved");
        for (const auto& key : controls) {
            const auto rows
                = QJsonDocument::fromJson(QCoro::waitFor(replica.database.loadSettingAsync(key)).toUtf8()).object();
            require(!rows.contains(id) && rows.contains(a) == (id == b),
                "only the removed account loses its exclusions and recovery secrets");
        }
    }
    require(QCoro::waitFor(replica.database.loadSettingAsync("settingsSync/accountId")) == a,
        "the selected-account tombstone prevents automatic import");
}

void editDeferralMalformedAndPolicy()
{
    Server server;
    const auto account = server.add("policy");
    Replica replica(server, "policy");
    replica.start();
    replica.sync->beginEdit("theme/reducedMotion");
    auto remote = records(server.stats(account));
    remote.insert("theme/reducedMotion", entry(true, "10000"));
    server.configure(account, { { "document", document(remote) } });
    replica.cycle();
    require(
        !replica.settings->value("theme/reducedMotion").toBool(), "incoming value is deferred while the row is edited");
    replica.sync->endEdit("theme/reducedMotion", false);
    waitUntil([&] { return replica.settings->value("theme/reducedMotion").toBool(); },
        "cancel/no-change applies queued remote value");
    replica.sync->beginEdit("theme/reducedMotion");
    replica.edit("theme/reducedMotion", false);
    const auto writeCount = server.stats(account).value("writes").toList().size();
    replica.cycle();
    require(server.stats(account).value("writes").toList().size() == writeCount,
        "editing pauses outgoing intent for that row");
    replica.sync->endEdit("theme/reducedMotion", true);
    replica.cycle();
    require(!remoteValue(server.stats(account), "theme/reducedMotion").toBool(),
        "completed user edit wins over queued remote application");

    remote = records(server.stats(account));
    remote.insert("theme/technicalMetadata", entry("Future Unsupported Choice", "20000"));
    remote.insert("subtitles/font", entry("system:RemoteDeviceOnlyFont", "20001"));
    server.configure(account, { { "document", document(remote) } });
    replica.cycle();
    require(replica.settings->value("theme/technicalMetadata") != "Future Unsupported Choice"
            && !replica.settings->value("subtitles/font").toString().startsWith("system:"),
        "unsupported enum and unopted system font remain unapplied rather than clamped");
    replica.edit("theme/reducedMotion", true);
    replica.cycle();
    require(records(server.stats(account)).value("theme/technicalMetadata") == remote.value("theme/technicalMetadata")
            && records(server.stats(account)).value("subtitles/font") == remote.value("subtitles/font"),
        "unsupported values and remote device font survive unrelated writes intact");
    replica.edit("subtitles/font", "system:LocalDeviceFont");
    replica.cycle();
    require(remoteValue(server.stats(account), "subtitles/font") == "system:RemoteDeviceOnlyFont",
        "a local system font cancels unsent font intent without explicit opt-in");
    remote = records(server.stats(account));
    remote.insert("subtitles/font", entry("interface", "30000"));
    server.configure(account, { { "document", document(remote) } });
    replica.edit("subtitles/font", "");
    replica.cycle();
    require(remoteValue(server.stats(account), "subtitles/font") == "interface"
            && replica.settings->value("subtitles/font") == "interface",
        "returning to bundled font re-enables remote-first rather than stamping the local fallback");

    for (const auto& invalid : { QVariantMap { { "format", 2 }, { "entries", QVariantMap {} } },
             document({ { "theme/reducedMotion",
                 QVariantMap { { "value", false }, { "clock", "bad" }, { "nonce", "invalid" } } } }),
             document({ { "future/oversized", entry(QString(66000, QLatin1Char('x'))) } }) }) {
        server.configure(account, { { "document", invalid } });
        const auto before = server.stats(account).value("writes").toList().size();
        replica.edit("theme/reducedMotion", !replica.settings->value("theme/reducedMotion").toBool());
        const auto local = replica.settings->value("theme/reducedMotion");
        replica.cycle();
        require(server.stats(account).value("writes").toList().size() == before
                && replica.settings->value("theme/reducedMotion") == local
                && replica.state("theme/reducedMotion").value("status") == "error",
            "malformed/unknown-format document stops writes and preserves local values");
    }
}

void interruptedBootstrapAndSourceCancellation()
{
    Server server;
    const auto a = server.add("pending A", { { "document", document({ { "theme/reducedMotion", entry(false) } }) } });
    const auto b
        = server.add("pending B", { { "document", document({ { "theme/reducedMotion", entry(true, "500") } }) } });
    const auto holdRead = [&](bool hold) {
        const QStringList blocked = hold ? QStringList { "dataRead" } : QStringList {};
        server.configure(a, { { "options", QVariantMap { { "blockedOperations", blocked } } } });
    };
    const auto pending = [&] { return server.stats(a).value("blockedResponses").toMap().contains("dataRead"); };
    holdRead(true);
    auto replica = std::make_unique<Replica>(server, "interrupted");
    replica->load();
    waitUntil(pending, "initial read is pending");
    replica->edit("theme/reducedMotion", true);
    replica.reset();
    holdRead(false);
    replica = std::make_unique<Replica>(server, "interrupted");
    replica->start();
    require(replica->sync->settingConflicts().contains("theme/reducedMotion"), "restart keeps the unknown baseline");
    replica->sync->resolveSettingConflicts({ "theme/reducedMotion" }, true);
    replica->cycle();
    const auto restored = records(server.stats(a)).value("theme/reducedMotion").toMap();
    require(restored.value("value").toBool() && Doc::compareClocks(restored.value("clock").toString(), "100") > 0,
        "restart during bootstrap retains provisional value and stamps after the first successful observation");

    auto remote = records(server.stats(a));
    remote.insert("theme/reducedMotion", entry(false, "10000"));
    server.configure(a, { { "document", document(remote) } });
    holdRead(true);
    replica->sync->retry();
    waitUntil(pending, "old source read starts");
    replica->sync->setAccountId(b);
    replica->sync->confirmAccountChange(true);
    holdRead(false);
    waitUntil(
        [&] {
            return replica->sync->accountId() == b && !replica->sync->busy()
                && replica->state("theme/reducedMotion").value("status") == "synced";
        },
        "new selected source bootstraps");
    require(replica->settings->value("theme/reducedMotion").toBool(),
        "late old-source data cannot apply after a confirmed authority change");
    const auto before = server.stats(b).value("writes").toList().size();
    replica->sync->setForeground(false);
    replica->edit("theme/reducedMotion", false);
    replica->sync->retry();
    require(server.stats(b).value("writes").toList().size() == before,
        "suspended synchronization does not dispatch even an explicit pending edit");
    replica->sync->setForeground(true);
    replica->cycle();
    require(!remoteValue(server.stats(b), "theme/reducedMotion").toBool(),
        "foreground retry resumes the durable suspended intent");
}

void editsDuringEveryAttempt()
{
    Server server;
    const auto account = server.add("busy hands");
    Replica replica(server, "busy hands");
    replica.start();
    const auto key = QStringLiteral("theme/accent");
    const auto answered = [&](const char *operation) {
        return server.stats(account).value("blockedResponses").toMap().value(operation).toInt() > 0;
    };
    // Each call lets the held reply go and holds the next one.
    const auto hold = [&](const QStringList& operations) {
        server.configure(account, { { "options", QVariantMap { { "blockedOperations", operations } } } });
    };
    hold({ "dataWrite" });
    replica.edit(key, "1");
    waitUntil([&] { return answered("dataWrite"); }, "the first upload is on its way");
    replica.edit(key, "2");
    const int rounds = replica.cycles;
    hold({ "dataRead" });
    waitUntil([&] { return answered("dataRead"); }, "the first upload is read back");
    hold({ "dataWrite" });
    waitUntil([&] { return answered("dataWrite"); }, "the second edit is uploaded");
    require(replica.cycles == rounds, "the same round uploads the second edit");
    replica.edit(key, "0");
    hold({});
    waitUntil([&] { return remoteValue(server.stats(account), key) == "0"; },
        "an edit during both attempts of a round follows without a pause", 15000);
    waitUntil([&] { return !replica.sync->busy(); }, "the following round ends");
    require(replica.sync->status() == "synced" && replica.sync->problemDetail().isEmpty(),
        "the viewer's own edits are not reported as a sync failure");
}

void syncRecoversWithoutHome()
{
    Server server;
    const auto account = server.add("one",
        { { "options", QVariantMap { { "networkFailures", 1 } } },
            { "document", document({ { "theme/reducedMotion", entry(true) } }) } });
    Replica replica(server, "local");
    replica.start();
    require(replica.sync->status() == "failed", "a network error marks the account unreachable");
    // The same refresh as the foreground timer, with no library request or manual retry.
    replica.sync->refresh();
    waitUntil([&] { return !replica.sync->busy() && replica.settings->value("theme/reducedMotion").toBool(); },
        "the periodic refresh recovers the account and imports settings");
    require(server.registry->phase(account) == AccountPhase::Running, "the successful read clears the outage");
}

void refusedSettingsWrite(bool native)
{
    Server server;
    const auto account = server.add("one");
    Replica replica(server, "local");
    replica.start();
    server.configure(account, { { "options", QVariantMap { { "refuseWrites", true } } } });
    const QString key = native ? "audio/language" : "theme/reducedMotion";
    replica.edit(key, native ? QVariant("deu") : QVariant(true));
    replica.cycle();
    require(server.registry->phase(account) == AccountPhase::Running, "a refused save leaves the account reachable");
    require(replica.state(key).value("status") == "error", "the refusal is reported on the unsaved setting");
    const auto saved = [&] {
        const auto stats = server.stats(account);
        return native ? QLocale::codeToLanguage(stats.value("native").toMap().value("audioLanguage").toString())
                == QLocale::German
                      : remoteValue(stats, key).toBool();
    };
    require(!saved(), "the server refused the edit");
    server.configure(account, { { "options", QVariantMap { { "refuseWrites", false } } } });
    replica.cycle();
    require(saved(), "the next sync sends the waiting edit");
}

void successEndsThePauseAfterAFailure()
{
    Server server;
    const auto account = server.add("back again");
    Replica replica(server, "back again");
    replica.start();
    const auto offline
        = [&](bool value) { server.configure(account, { { "options", QVariantMap { { "offline", value } } } }); };
    offline(true);
    replica.cycle();
    require(replica.sync->status() == "offline", "a source that is away is noticed");
    offline(false);
    replica.cycle();
    require(replica.sync->status() == "synced", "Retry reaches the source again");
    replica.edit("theme/reducedMotion", true);
    waitUntil([&] { return remoteValue(server.stats(account), "theme/reducedMotion").toBool(); },
        "an edit after a successful round does not wait out the earlier failure", 15000);
}

void unsupportedPlatformAndSmallStore()
{
    Server server;
    const auto account = server.add("platform");
    Replica replica(server, "platform");
    replica.start();
    auto remote = records(server.stats(account));
    QString unsupported;
    QVariant unsupportedValue;
    for (const auto& spec : settingSpecs()) {
        if (spec.syncPolicy != SettingSyncPolicy::Never && !settingSupportedOnPlatform(spec)) {
            unsupported = QString::fromLatin1(spec.key);
            unsupportedValue = settingDefaultValue(spec);
            remote.insert(unsupported, entry(unsupportedValue, "10000"));
            break;
        }
    }
    require(!unsupported.isEmpty(), "schema provides a setting for a different platform");
    server.configure(account, { { "document", document(remote) } });
    replica.sync->setSettingEnabled(unsupported, true);
    replica.cycle();
    require(!replica.state(unsupported).value("eligible").toBool()
            && records(server.stats(account)).value(unsupported) == remote.value(unsupported),
        "unsupported platform values are preserved but cannot be opted into or applied");

    const auto small = server.add("bounded store", { { "maxBytes", 512 } });
    replica.sync->setAccountId(small);
    replica.sync->confirmAccountChange(true);
    replica.cycle();
    require(server.stats(small).value("writes").toList().isEmpty()
            && replica.state("theme/reducedMotion").value("status") == "error",
        "provider's smaller document budget rejects writes without discarding durable local intent");
}

void persistentSelectionOrder()
{
    Server server;
    const auto first = server.add("Z first connection", { { "describeDelay", 200 } }, false);
    const auto second = server.add("A second connection", {}, false);
    Replica replica(server, "ordered");
    replica.load();
    waitUntil([&] { return server.registry->sourceRunning(second); }, "later fast source starts");
    // Slow runners can finish the first describe while Replica is loading.
    // Either waiting for it or already selecting it is correct; the second
    // account must never become the authority just because it replied first.
    require(replica.sync->accountId().isEmpty() || replica.sync->accountId() == first,
        "earlier starting source is not overtaken by alphabetical or response order");
    waitUntil([&] { return replica.cycles > 0 && !replica.sync->busy(); }, "earlier source resolves");
    require(replica.sync->accountId() == first, "persistent first connected eligible source owns sync");
    server.registry->setAccountEnabled(first, false);
    require(replica.sync->accountId() == first, "disabling selected source never automatically switches authority");
}

void unavailableNativePreferencesUseSpoolStorage()
{
    Server server;
    const auto account = server.add("storage fallback");
    server.configure(account,
        { { "options", QVariantMap { { "preferencesUnavailable", true } } },
            { "document", document({ { "audio/language", entry("eng") } }) } });
    Replica replica(server, "fallback");
    replica.start();
    require(replica.state("audio/language").value("backend") == "spool"
            && replica.settings->value("audio/language") == "eng",
        "an absent native preference endpoint uses available application storage with remote-first authority");
    replica.edit("audio/trackMode", "Smart");
    replica.cycle();
    const auto state = server.stats(account);
    require(remoteValue(state, "audio/trackMode") == "Smart" && state.value("preferenceWrites").toList().isEmpty(),
        "fallback writes only the Spool channel, never the unavailable service preference writer");
}

void automaticSelectionPrefersStorage()
{
    Server server;
    server.add("preferences only",
        { { "capabilities", QVariantMap { { "playbackPreferences", true }, { "settingsStorage", false } } } });
    const auto storage = server.add("storage and preferences");
    Replica replica(server, "prefer-storage");
    replica.start();
    require(replica.sync->accountId() == storage, "automatic sync selection prefers accounts with document storage");
}

void boundedFutureKeysSurviveRestart()
{
    Server server;
    QVariantMap future;
    for (int index = 0; index < 513; ++index)
        future.insert(QStringLiteral("future/key%1").arg(index), entry(index));
    const auto account = server.add("future fields", { { "document", document(future) } });
    {
        Replica replica(server, "future-replica");
        replica.start();
        require(replica.state("theme/reducedMotion").value("status") == "synced",
            "a bounded document with many unknown future fields remains writable");
    }
    Replica restarted(server, "future-replica");
    restarted.start();
    require(restarted.state("theme/reducedMotion").value("status") == "synced",
        "every accepted bounded replica can be restored after restart");
    const auto retained = records(server.stats(account));
    for (auto it = future.cbegin(); it != future.cend(); ++it)
        require(retained.value(it.key()) == it.value(), "unknown future records survive local restart unchanged");
}

QVariantMap libraryRecords(const QVariantMap& stats)
{
    return stats.value("snapshots")
        .toMap()
        .value(QLatin1String(AudioLibrarySync::LibraryDocument))
        .toMap()
        .value("value")
        .toMap()
        .value("entries")
        .toMap();
}
QVariant libraryValue(const QVariantMap& stats, const QString& key)
{
    return libraryRecords(stats).value(key).toMap().value("value");
}
QStringList chainNames(Replica& replica)
{
    QStringList names;
    for (const auto& row : replica.settings->audioFilters())
        names.append(row.toMap().value("name").toString());
    return names;
}
AudioFilters::Profile profileOf(Replica& replica)
{
    QString error;
    const auto profile
        = AudioFilters::decodeProfile(replica.settings->value(AudioFilters::ProfileKey).toString(), error);
    require(profile.has_value(), "the local audio profile decodes");
    return *profile;
}

void pausedChainDeletionNeedsConsent()
{
    Server server;
    const auto account = server.add("paused chains");
    const auto key = QString::fromLatin1(AudioFilters::ProfileKey);
    const auto g2 = QString::fromLatin1(AudioFilters::G2Id);
    Replica first(server, "desktop");
    first.start();
    auto profile = AudioFilters::defaults();
    profile.filters.first().name = "My chain";
    first.edit(key, AudioFilters::encodeProfile(profile));
    first.cycle();
    Replica second(server, "tv");
    second.start();
    for (bool all : { false, true }) {
        const auto toggle = [&](bool on) {
            if (all)
                second.sync->setEnabled(on);
            else
                second.sync->setSettingEnabled(key, on);
        };
        toggle(false);
        require(second.settings->removeAudioFilter(g2).isEmpty(), "delete an excluded chain locally");
        toggle(true);
        second.cycle();
        first.cycle();
        require(second.sync->audioLibraryChoicePending() && profileOf(first).find(g2)
                && !libraryValue(server.stats(account), "chain/" + g2).isNull(),
            "rejoining a library asks before uploading a deletion made while paused");
        second.sync->resolveAudioLibraryChoice("account");
        second.cycle();
        require(profileOf(second).find(g2), "choosing the account restores the deleted chain");
    }
}

void unreadableProfileBackup()
{
    Server server;
    const auto account = server.add("unreadable", { { "cas", true } });
    const auto key = QString::fromLatin1(AudioFilters::ProfileKey);
    for (bool disableSync : { false, true }) {
        Replica replica(server, disableSync ? "disable-sync" : "disable-recovery", "device");
        replica.start();
        auto profile = AudioFilters::defaults();
        profile.outputs.insert(
            AudioFilters::outputKey("speakers"), { "Speakers", { { profile.filters.first().id, true } } });
        replica.edit(key, AudioFilters::encodeProfile(profile));
        replica.sync->setAudioFilterRecoveryEnabled(true);
        replica.cycle();
        const auto stats = server.stats(account);
        require(stats.value("snapshots").toMap().size() == 2, "an output stack is backed up alongside the library");
        const auto before = stats.value("snapshotDeletes").toInt();
        QCoro::waitFor(replica.database.saveSettings({ { key, R"({"version":999})" } }));
        QCoro::waitFor(replica.settings->loadLocalAsync());
        replica.cycle();
        require(server.stats(account).value("snapshotDeletes").toInt() == before,
            "an unreadable audio profile alone leaves its backup intact");
        const int cycles = replica.cycles;
        if (disableSync)
            replica.sync->setEnabled(false);
        else
            replica.sync->setAudioFilterRecoveryEnabled(false);
        waitUntil([&] { return replica.cycles > cycles && !replica.sync->busy(); }, "revocation triggers a sync cycle");
        require(server.stats(account).value("snapshotDeletes").toInt() == before + 1,
            "explicit revocation removes the backup even when the profile is unreadable");
    }
}

void audioLibrarySyncsByChainAndOutputsByDevice()
{
    const QString key = QString::fromLatin1(AudioFilters::ProfileKey);
    const QString saltKey = QLatin1String(AudioLibrarySync::SaltKey);
    const QByteArray device = "sample-device-a";
    const QByteArray scope = R"(["fixture.settings","audio filters"])";
    auto profile = AudioFilters::defaults();
    auto& eq = profile.filters[4];
    const auto eqId = eq.id;
    const auto eqChain = eq.chain;
    eq.name = QStringLiteral("Portable EQ");
    eq.starred = true;
    profile.defaultStack.entries.prepend({ eqId, true });
    // A Bluetooth sink names its MAC and a personal name: neither may leave.
    const QString rawOutput = QStringLiteral("pulse/bluez_output.AC_80_0A_11_22_33.1");
    const QString outputName = QStringLiteral("Sam's AirPods");
    const auto output = AudioFilters::outputKey(rawOutput);
    profile.outputs.insert(output, { outputName, { { eqId, true } } });

    Server server;
    const auto account = server.add("audio filters", { { "cas", true } });
    Replica first(server, "first", device);
    first.start();
    first.edit(key, AudioFilters::encodeProfile(profile));
    first.cycle();
    auto stats = server.stats(account);
    require(libraryValue(stats, "chain/" + eqId).toMap().value("name") == "Portable EQ"
            && libraryValue(stats, "stack").toList().value(0).toMap().value("id") == eqId
            && !records(stats).contains(key) && !libraryRecords(stats).contains(saltKey)
            && stats.value("snapshots").toMap().size() == 1 && first.state(key).value("status") == "synced",
        "chains and the default stack sync in the library document, with no device key before consent");

    {
        Replica older(server, "older");
        const QString unreadable = QStringLiteral(R"({"version":999})");
        QCoro::waitFor(older.database.saveSettings({ { key, unreadable } }));
        QCoro::waitFor(older.settings->loadLocalAsync());
        older.start();
        require(QCoro::waitFor(older.database.loadSettingAsync(key)) == unreadable
                && !chainNames(older).contains("Portable EQ")
                && libraryRecords(server.stats(account)) == libraryRecords(stats),
            "sync leaves an unreadable device profile and the account library alone");
    }

    Replica second(server, "second");
    second.start();
    const auto row = second.settings->audioFilterStack({}).first().toMap();
    require(row.value("name") == "Portable EQ" && row.value("enabled").toBool() && row.value("starred").toBool()
            && !second.settings->hasAudioFilterStack(output),
        "another device gets the library and the default stack, not this device's output stacks");

    auto firstEdit = profileOf(first);
    firstEdit.filters[0].name = QStringLiteral("Light from first");
    first.edit(key, AudioFilters::encodeProfile(firstEdit));
    auto secondEdit = profileOf(second);
    secondEdit.filters[1].name = QStringLiteral("Standard from second");
    second.edit(key, AudioFilters::encodeProfile(secondEdit));
    first.cycle();
    second.cycle();
    first.cycle();
    for (auto *replica : { &first, &second })
        require(
            chainNames(*replica).contains("Light from first") && chainNames(*replica).contains("Standard from second"),
            "edits to different chains on two devices both survive");

    const auto g2 = QString::fromLatin1(AudioFilters::G2Id);
    require(second.settings->removeAudioFilter(g2).isEmpty(), "remove a chain on the second device");
    second.cycle();
    first.cycle();
    first.cycle();
    stats = server.stats(account);
    require(!chainNames(first).contains("G2 speakers") && libraryRecords(stats).contains("chain/" + g2)
            && libraryValue(stats, "chain/" + g2).isNull() && !profileOf(first).find(g2),
        "a deleted chain leaves a tombstone, disappears everywhere and stays deleted");

    auto rows = libraryRecords(stats);
    auto hostile = rows.value("chain/" + eqId).toMap();
    auto hostileChain = hostile.value("value").toMap();
    hostileChain.insert("chain", "volume=1,amovie=secret");
    hostile.insert("value", hostileChain);
    hostile.insert("clock", "100000");
    rows.insert("chain/" + eqId, hostile);
    const auto revision = stats.value("snapshots")
                              .toMap()
                              .value(QLatin1String(AudioLibrarySync::LibraryDocument))
                              .toMap()
                              .value("revision")
                              .toInt();
    server.configure(account,
        { { "snapshots",
            QVariantMap { { QLatin1String(AudioLibrarySync::LibraryDocument),
                QVariantMap { { "revision", revision + 1 }, { "value", document(rows) } } } } } });
    first.cycle();
    require(profileOf(first).find(eqId) && profileOf(first).find(eqId)->chain == eqChain
            && libraryValue(server.stats(account), "chain/" + eqId).toMap().value("chain") == "volume=1,amovie=secret",
        "a chain this device rejects never applies here and is not deleted for others");
    hostile.insert("value", libraryValue(stats, "chain/" + eqId));
    hostile.insert("clock", "100001");
    rows.insert("chain/" + eqId, hostile);
    server.configure(account,
        { { "snapshots",
            QVariantMap { { QLatin1String(AudioLibrarySync::LibraryDocument),
                QVariantMap { { "revision", revision + 3 }, { "value", document(rows) } } } } } });
    first.cycle();

    first.sync->setAudioFilterRecoveryEnabled(true);
    first.cycle();
    stats = server.stats(account);
    const auto salt = libraryValue(stats, saltKey).toString();
    require(Doc::validNonce(salt), "consent adds a random 128-bit salt to the library");
    const auto bytes = QByteArray::fromHex(salt.toLatin1());
    const auto deviceKey = DeviceIdentity::audioDeviceDocumentKey(device, bytes, scope);
    require(!deviceKey.isEmpty() && deviceKey != DeviceIdentity::audioDeviceDocumentKey("sample-device-b", bytes, scope)
            && deviceKey
                != DeviceIdentity::audioDeviceDocumentKey(device, bytes, R"(["other.provider","audio filters"])")
            && DeviceIdentity::audioDeviceDocumentKey({}, bytes, scope).isEmpty(),
        "the device document key depends on the salt, device, provider and account");
    const auto outputs
        = stats.value("snapshots").toMap().value(deviceKey).toMap().value("value").toMap().value("entries").toMap();
    // The HMAC key needs the platform ID: the account's salt alone cannot
    // test guesses at an output name.
    const auto outputSecret = DeviceIdentity::audioOutputSecret(device, bytes, scope);
    const auto digest = AudioLibrarySync::outputDigest(output, outputSecret);
    const auto stored = outputs.value("output/" + digest).toMap().value("value").toMap();
    require(stored.value("stack").toList().value(0).toMap().value("id") == eqId && !stored.contains("description")
            && outputSecret != DeviceIdentity::audioOutputSecret("sample-device-b", bytes, scope)
            && !outputs.contains("output/" + AudioLibrarySync::outputDigest(output, salt)),
        "with consent, this device's output stacks sync in its own document, keyed by an HMAC under device-local "
        "material");
    const auto everything = QJsonDocument::fromVariant(stats.value("snapshots")).toJson(QJsonDocument::Compact);
    for (const QByteArray& secret : { rawOutput.toUtf8(), QByteArray("AC_80_0A"), QByteArray("AirPods"), device })
        require(!everything.contains(secret),
            ("no document holds the raw output, its name or the device ID: " + secret).constData());

    {
        // Builds before digests wrote raw output keys with names into this
        // document; the next write removes them.
        auto deviceDocument = stats.value("snapshots").toMap().value(deviceKey).toMap();
        auto rows = deviceDocument.value("value").toMap().value("entries").toMap();
        rows.insert("output/" + output,
            entry(QVariantMap { { "description", outputName }, { "stack", QVariantList {} } }, "1"));
        server.configure(account,
            { { "snapshots",
                QVariantMap { { deviceKey,
                    QVariantMap { { "revision", deviceDocument.value("revision").toInt() + 1 },
                        { "value", document(rows) } } } } } });
        first.cycle();
        const auto cleaned = QJsonDocument::fromVariant(server.stats(account).value("snapshots")).toJson();
        require(!cleaned.contains("AC_80_0A") && !cleaned.contains("AirPods")
                && first.settings->audioFilterStack(output).value(0).toMap().value("id") == eqId,
            "a raw output key left by an earlier build is removed, name and all, and the stack stays");
    }
    {
        const auto deviceReads
            = [&] { return server.stats(account).value("keyReads").toMap().value(deviceKey).toInt(); };
        const int reads = deviceReads();
        // The reinstall rebuilds the output's name from its own output list.
        PlayerController player(nullptr, nullptr, nullptr, {});
        player.setPlatformAudioRoute(rawOutput, outputName, false, {});
        Replica reinstalled(server, "reinstalled", device, &player);
        reinstalled.start();
        require(chainNames(reinstalled).contains("Portable EQ") && !reinstalled.settings->hasAudioFilterStack(output)
                && deviceReads() == reads,
            "a reinstall gets the library but reads no device document before consent");
        reinstalled.sync->setAudioFilterRecoveryEnabled(true);
        reinstalled.cycle();
        require(reinstalled.settings->hasAudioFilterStack(output)
                && reinstalled.settings->audioFilterStack(output).first().toMap().value("name") == "Portable EQ"
                && profileOf(reinstalled).outputs.value(output).description == outputName,
            "after consent a reinstall recovers its output stacks and names them from its own outputs");
    }

    const auto writes = [&] { return server.stats(account).value("keyWrites").toMap().value(deviceKey).toInt(); };
    const int before = writes();
    server.configure(account, { { "options", QVariantMap { { "blockedOperations", QVariantList { deviceKey } } } } });
    auto changed = profileOf(first);
    changed.outputs[output].entries.first().enabled = false;
    first.edit(key, AudioFilters::encodeProfile(changed));
    first.sync->retry();
    waitUntil([&] { return server.stats(account).value("blockedResponses").toMap().contains(deviceKey); },
        "the backup read is in flight");
    first.sync->setAudioFilterRecoveryEnabled(false);
    server.configure(account, { { "options", QVariantMap { { "blockedOperations", QVariantList {} } } } });
    waitUntil([&] { return server.stats(account).value("snapshotDeletes").toInt() == 1 && !first.sync->busy(); },
        "revocation still schedules deletion");
    require(writes() == before, "revoking recovery during a read prevents a new backup write");
    stats = server.stats(account);
    require(!stats.value("snapshots").toMap().contains(deviceKey) && stats.value("snapshotDeletes").toInt() == 1
            && first.settings->hasAudioFilterStack(output),
        "revoking consent deletes the device document and keeps the output stacks locally");

    const auto joining = [&](const char *name, const char *choice) {
        auto own = AudioFilters::defaults();
        own.filters.append(own.filters.first());
        own.filters.last().id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        own.filters.last().name = QString::fromLatin1(name);
        auto replica = std::make_unique<Replica>(server, QString::fromLatin1(name));
        replica->edit(key, AudioFilters::encodeProfile(own));
        replica->start();
        require(replica->sync->audioLibraryChoicePending()
                && !libraryRecords(server.stats(account)).contains("chain/" + own.filters.last().id),
            "a device with different saved chains asks before touching the account's");
        replica->sync->resolveAudioLibraryChoice(QString::fromLatin1(choice));
        replica->cycle();
        require(!replica->sync->audioLibraryChoicePending(), "the choice is consumed");
        return std::make_pair(std::move(replica), own.filters.last().id);
    };
    {
        const auto [merged, id] = joining("Merged chain", "merge");
        require(chainNames(*merged).contains("Merged chain") && chainNames(*merged).contains("Portable EQ")
                && !libraryValue(server.stats(account), "chain/" + id).isNull(),
            "merging keeps both libraries on the device and in the account");
    }
    {
        const auto [adopted, id] = joining("Adopted chain", "account");
        require(!chainNames(*adopted).contains("Adopted chain") && chainNames(*adopted).contains("Merged chain")
                && !libraryRecords(server.stats(account)).contains("chain/" + id),
            "using the account's chains replaces this device's and changes nothing remotely");
    }
    {
        const auto [replaced, id] = joining("Replacing chain", "device");
        stats = server.stats(account);
        require(chainNames(*replaced).contains("Replacing chain") && !chainNames(*replaced).contains("Merged chain")
                && !libraryValue(stats, "chain/" + id).isNull() && libraryRecords(stats).contains("chain/" + eqId)
                && libraryValue(stats, "chain/" + eqId).toMap().value("name") != "Portable EQ",
            "replacing with this device's chains overwrites the account's");
    }

    const auto single = server.add("single document", { { "cas", true }, { "maxDocuments", 1 } });
    Replica local(server, "single-document");
    local.start();
    local.sync->setAudioFilterRecoveryEnabled(true);
    require(local.sync->audioFilterRecoveryEnabled(), "consent is given for the first account");
    local.sync->setAccountId(single);
    local.sync->confirmAccountChange(true);
    require(!local.sync->audioFilterRecoveryEnabled(),
        "consent to a device document does not carry over to another account");
    local.edit(key, AudioFilters::encodeProfile(profile));
    local.cycle();
    require(local.state(key).value("status") == "unsupported"
            && server.stats(single).value("snapshots").toMap().isEmpty()
            && !records(server.stats(single)).contains(key),
        "an account that keeps one document leaves the audio library on the device");
}

namespace LibraryCases {
    const QString LightId = QStringLiteral("f550763b-cc6d-493f-b5df-fac39ab83fe5");
    const QString MaximumId = QStringLiteral("c532e7a9-3872-4179-8522-e392efcf5eb5");

    int libraryRevision(Server& server, const QString& account)
    {
        return server.stats(account)
            .value("snapshots")
            .toMap()
            .value(QLatin1String(AudioLibrarySync::LibraryDocument))
            .toMap()
            .value("revision")
            .toInt();
    }
    // Replaces the library document as another client would.
    void putLibrary(Server& server, const QString& account, const QVariantMap& rows)
    {
        server.configure(account,
            { { "snapshots",
                QVariantMap { { QLatin1String(AudioLibrarySync::LibraryDocument),
                    QVariantMap {
                        { "revision", libraryRevision(server, account) + 1 }, { "value", document(rows) } } } } } });
    }
    QVariantMap definitionOf(const AudioFilters::Filter& filter)
    {
        auto map = filter.definition().toVariantMap();
        map.insert("id", filter.id);
        map.insert("starred", filter.starred);
        return map;
    }
    QVariantMap row(const QString& id, bool enabled)
    {
        return { { "id", id }, { "enabled", enabled } };
    }
    AudioFilters::Filter copyOf(const AudioFilters::Filter& filter, const QString& name)
    {
        auto copy = filter;
        copy.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        copy.name = name;
        copy.starred = false;
        return copy;
    }
    QStringList liveChains(const QVariantMap& rows)
    {
        QStringList ids;
        for (auto it = rows.cbegin(); it != rows.cend(); ++it)
            if (it.key().startsWith("chain/") && !it.value().toMap().value("value").isNull())
                ids.append(it.key().mid(6));
        return ids;
    }
    const AudioFilters::StackEntry *entryOf(const AudioFilters::Stack& stack, const QString& id)
    {
        const auto it = std::find_if(
            stack.entries.cbegin(), stack.entries.cend(), [&id](const auto& entry) { return entry.id == id; });
        return it == stack.entries.cend() ? nullptr : &*it;
    }
}

void audioLibraryDegradesInsteadOfStalling()
{
    using namespace LibraryCases;
    const QString key = QString::fromLatin1(AudioFilters::ProfileKey);
    Server server;
    const auto account = server.add("degrading library", { { "cas", true } });
    Replica first(server, "degrade-first");
    first.start();
    // A saved library in the account, which the second device then joins.
    // Night · Standard is on, so a louder Light pushes the union past 30 dB.
    const QString standardId = QString::fromLatin1(AudioFilters::NightModeId);
    auto seeded = AudioFilters::defaults();
    seeded.filters.first().name = QStringLiteral("Seeded");
    seeded.defaultStack.entries = { { standardId, true } };
    first.edit(key, AudioFilters::encodeProfile(seeded));
    first.cycle();
    Replica second(server, "degrade-second");
    second.start();

    // The reviewer's case: at the same time, one device enables Night · Light
    // and the other turns Light up by 24 dB. Each profile is valid alone; the
    // union is past the 30 dB budget.
    require(first.settings->setAudioFilterEnabled(LightId, true).isEmpty(), "enable Night · Light on the first device");
    auto loud = profileOf(second);
    auto light = std::find_if(loud.filters.begin(), loud.filters.end(), [](const auto& f) { return f.id == LightId; });
    light->chain += QStringLiteral(",volume=16");
    require(AudioFilters::validateProfile(loud).isEmpty(), "the louder Light is valid on its own device");
    second.edit(key, AudioFilters::encodeProfile(loud));
    first.cycle();
    second.cycle();
    first.cycle();
    second.cycle();
    auto rows = libraryRecords(server.stats(account));
    bool accountEnablesLight = false;
    for (const auto& value : rows.value("stack").toMap().value("value").toList())
        accountEnablesLight |= value.toMap().value("id") == LightId && value.toMap().value("enabled").toBool();
    require(accountEnablesLight
            && rows.value("chain/" + LightId)
                .toMap()
                .value("value")
                .toMap()
                .value("chain")
                .toString()
                .endsWith("volume=16"),
        "the account keeps both edits");
    for (auto *replica : { &first, &second }) {
        const auto composed = profileOf(*replica);
        require(AudioFilters::validateProfile(composed).isEmpty() && replica->state(key).value("status") == "synced",
            "each device composes the union within the budget");
        const auto *standard = entryOf(composed.defaultStack, standardId);
        const auto *lightRow = entryOf(composed.defaultStack, LightId);
        require(standard && standard->enabled && lightRow && !lightRow->enabled,
            "Light, the row past the budget, plays disabled here while Standard stays on");
        QString note;
        for (const auto& value : replica->settings->audioFilterStack({}))
            if (value.toMap().value("id") == LightId)
                note = value.toMap().value("syncNote").toString();
        require(note == "Turned off: the combined boost would exceed 30 dB",
            ("the stack row says why sync turned it off: " + note).toStdString().c_str());
        require(replica->sync->audioLibraryNotice().contains("the combined boost would exceed 30 dB")
                && replica->state(key).value("help").toString().contains("30 dB"),
            "the sync status names the turned-off row and why");
    }
    const int settled = libraryRevision(server, account);
    first.cycle();
    second.cycle();
    first.cycle();
    require(libraryRevision(server, account) == settled, "devices stop rewriting the library once it degrades");
    auto renamed = profileOf(second);
    auto standard = std::find_if(renamed.filters.begin(), renamed.filters.end(),
        [](const auto& f) { return f.id == QLatin1String(AudioFilters::NightModeId); });
    standard->name = QStringLiteral("Standard renamed later");
    second.edit(key, AudioFilters::encodeProfile(renamed));
    second.cycle();
    first.cycle();
    require(chainNames(first).contains("Standard renamed later"), "a later edit on one device reaches the other");

    // A document from a build with a larger budget: a 40-step chain and a
    // stack past 30 dB. This build leaves the chain out and disables the
    // last loud row, and writes nothing back.
    const auto defaults = AudioFilters::defaults();
    const auto maximum = *std::find_if(
        defaults.filters.cbegin(), defaults.filters.cend(), [](const auto& f) { return f.id == MaximumId; });
    auto future = copyOf(maximum, QStringLiteral("Future chain"));
    future.chain = QStringList(40, QStringLiteral("volume=1")).join(u',');
    future.finalizer.clear();
    const auto louder = copyOf(maximum, QStringLiteral("Louder copy"));
    Server newerServer;
    const auto newer = newerServer.add("newer budget", { { "cas", true } });
    QVariantMap newerRows { { "chain/" + MaximumId, entry(definitionOf(maximum), "101") },
        { "chain/" + louder.id, entry(definitionOf(louder), "102") },
        { "chain/" + future.id, entry(definitionOf(future), "103") },
        { "stack", entry(QVariantList { row(MaximumId, true), row(future.id, true), row(louder.id, true) }, "104") } };
    newerServer.configure(newer,
        { { "snapshots",
            QVariantMap { { QLatin1String(AudioLibrarySync::LibraryDocument),
                QVariantMap { { "revision", 1 }, { "value", document(newerRows) } } } } } });
    Replica older(newerServer, "older-build");
    older.start();
    older.cycle();
    auto composed = profileOf(older);
    require(composed.find(MaximumId) && composed.find(louder.id) && !composed.find(future.id)
            && entryOf(composed.defaultStack, MaximumId)->enabled && !entryOf(composed.defaultStack, louder.id)->enabled
            && older.state(key).value("status") == "synced",
        "a newer budget's library composes here: the unusable chain is left out and the last loud row disabled");
    require(libraryRevision(newerServer, newer) == 1, "reading it writes nothing back");

    // L3: an edit to the default stack keeps the rows this build could not
    // play, as the account has them.
    require(older.settings->moveAudioFilter(MaximumId, 1).isEmpty(), "reorder the default stack on the older build");
    older.cycle();
    QVariantList uploaded = libraryRecords(newerServer.stats(newer)).value("stack").toMap().value("value").toList();
    QStringList order;
    for (const auto& value : uploaded)
        order.append(value.toMap().value("id").toString() + (value.toMap().value("enabled").toBool() ? "+" : "-"));
    require(order.contains(future.id + "+") && order.contains(louder.id + "+") && order.contains(MaximumId + "+")
            && libraryRecords(newerServer.stats(newer))
                    .value("chain/" + future.id)
                    .toMap()
                    .value("value")
                    .metaType()
                    .id()
                == QMetaType::QVariantMap,
        ("an older build's stack edit keeps unknown and budget-disabled rows as the account has them: "
            + order.join(u' '))
            .toStdString()
            .c_str());
}

void audioLibraryMergeStaysComposable()
{
    using namespace LibraryCases;
    const QString key = QString::fromLatin1(AudioFilters::ProfileKey);
    const auto library = [](const char *prefix) {
        auto profile = AudioFilters::defaults();
        const auto base = profile.filters.first();
        while (profile.filters.size() < 36)
            profile.filters.append(
                copyOf(base, QStringLiteral("%1 %2").arg(QLatin1String(prefix)).arg(profile.filters.size())));
        return profile;
    };
    Server server;
    const auto account = server.add("merge limits", { { "cas", true } });
    Replica owner(server, "merge-owner");
    owner.start();
    owner.edit(key, AudioFilters::encodeProfile(library("Owner")));
    owner.cycle();
    const int before = libraryRevision(server, account);

    Replica joiner(server, "merge-joiner");
    const auto own = library("Joiner");
    joiner.edit(key, AudioFilters::encodeProfile(own));
    joiner.start();
    require(joiner.sync->audioLibraryChoicePending(), "the joiner is asked how to combine libraries");
    const auto counts = joiner.sync->audioLibraryChoiceCounts();
    require(counts.value("account").toInt() == 30 && counts.value("device").toInt() == 30,
        "the choice says how many chains each side would lose");
    joiner.sync->resolveAudioLibraryChoice("merge");
    joiner.cycle();
    const auto rows = libraryRecords(server.stats(account));
    require(joiner.sync->audioLibraryChoicePending() && !joiner.sync->audioLibraryChoiceProblem().isEmpty()
            && libraryRevision(server, account) == before && !rows.contains("chain/" + own.filters.last().id)
            && chainNames(joiner).contains(own.filters.last().name),
        "merging 36 and 36 chains writes nothing, keeps the device's chains and asks again");
}

void audioDeviceDocumentIsBestEffort()
{
    const QString key = QString::fromLatin1(AudioFilters::ProfileKey);
    Server server;
    const auto account = server.add("full account", { { "cas", true } });
    Replica first(server, "full-first");
    first.start();
    auto seeded = AudioFilters::defaults();
    seeded.filters.first().name = QStringLiteral("Seeded");
    first.edit(key, AudioFilters::encodeProfile(seeded));
    first.cycle();
    Replica second(server, "full-second", "full-second-device");
    second.start();
    auto withOutput = profileOf(second);
    withOutput.outputs.insert(
        QStringLiteral("pulse/speakers"), { QStringLiteral("Speakers"), { { withOutput.filters.first().id, true } } });
    second.edit(key, AudioFilters::encodeProfile(withOutput));
    second.cycle();
    // The account has room for the library only.
    server.configure(account, { { "options", QVariantMap { { "documentLimit", 1 } } } });
    second.sync->setAudioFilterRecoveryEnabled(true);
    auto renamed = profileOf(first);
    renamed.filters.first().name = QStringLiteral("Renamed while full");
    first.edit(key, AudioFilters::encodeProfile(renamed));
    first.cycle();
    second.cycle();
    require(chainNames(second).contains("Renamed while full"),
        "a device document that cannot be written still lets the library apply");
    require(second.sync->deviceDocumentProblem().contains(QStringLiteral("no room")),
        "the device says its output stacks stay local because the account is full");
}

void awayEditsSurviveAPrune()
{
    using namespace LibraryCases;
    const QString key = QString::fromLatin1(AudioFilters::ProfileKey);
    Server server;
    const auto account = server.add("away edits", { { "cas", true } });
    Replica first(server, "away-edits-first");
    first.start();
    auto seeded = AudioFilters::defaults();
    seeded.filters.first().name = QStringLiteral("Seeded");
    first.edit(key, AudioFilters::encodeProfile(seeded));
    first.cycle();
    Replica away(server, "away-edits-away");
    away.start();
    // While away (in the background, so no sync runs): rename a chain and
    // create one.
    away.sync->setForeground(false);
    auto offline = profileOf(away);
    for (auto& filter : offline.filters)
        if (filter.id == QLatin1String(AudioFilters::NightModeId))
            filter.name = QStringLiteral("Renamed while away");
    offline.filters.append(copyOf(offline.filters.first(), QStringLiteral("Created while away")));
    away.edit(key, AudioFilters::encodeProfile(offline));
    for (int batch = 0; batch < 6; ++batch) {
        auto profile = profileOf(first);
        const auto base = profile.filters.first();
        for (int index = 0; index < 50; ++index)
            profile.filters.append(copyOf(base, QStringLiteral("Batch %1-%2").arg(batch).arg(index)));
        first.edit(key, AudioFilters::encodeProfile(profile));
        first.cycle();
        auto trimmed = profileOf(first);
        trimmed.filters.removeIf([](const auto& filter) { return filter.name.startsWith(QLatin1String("Batch ")); });
        first.edit(key, AudioFilters::encodeProfile(trimmed));
        first.cycle();
    }
    require(libraryRecords(server.stats(account)).contains(QLatin1String(AudioLibrarySync::EpochKey)),
        "another device's prune renewed the epoch");
    require(!chainNames(first).contains("Created while away"), "the away device's edits have not reached the account");
    away.sync->setForeground(true);
    away.cycle();
    away.cycle();
    first.cycle();
    for (auto *replica : { &away, &first })
        require(
            chainNames(*replica).contains("Renamed while away") && chainNames(*replica).contains("Created while away"),
            "a rename and a new chain made while away survive the resync on every device");
}

void prunedDeletionsStayDeleted()
{
    using namespace LibraryCases;
    const QString key = QString::fromLatin1(AudioFilters::ProfileKey);
    Server server;
    const auto account = server.add("pruning", { { "cas", true } });
    Replica first(server, "prune-first");
    first.start();
    auto seeded = AudioFilters::defaults();
    seeded.filters.first().name = QStringLiteral("Seeded");
    first.edit(key, AudioFilters::encodeProfile(seeded));
    first.cycle();
    Replica away(server, "prune-away");
    away.start();
    const auto g2 = QString::fromLatin1(AudioFilters::G2Id);
    require(chainNames(away).contains("G2 speakers"), "the away device has the chain about to be deleted");
    away.sync->setForeground(false);

    require(first.settings->removeAudioFilter(g2).isEmpty(), "delete a chain while the other device is away");
    first.cycle();
    // Push the tombstone count past the prune threshold.
    for (int batch = 0; batch < 6; ++batch) {
        auto profile = profileOf(first);
        const auto base = profile.filters.first();
        for (int index = 0; index < 50; ++index)
            profile.filters.append(copyOf(base, QStringLiteral("Batch %1-%2").arg(batch).arg(index)));
        first.edit(key, AudioFilters::encodeProfile(profile));
        first.cycle();
        auto trimmed = profileOf(first);
        trimmed.filters.removeIf([](const auto& filter) { return filter.name.startsWith(QLatin1String("Batch ")); });
        first.edit(key, AudioFilters::encodeProfile(trimmed));
        first.cycle();
    }
    const auto rows = libraryRecords(server.stats(account));
    require(!rows.contains("chain/" + g2) && rows.contains(QLatin1String(AudioLibrarySync::EpochKey)),
        "past the threshold the tombstones are pruned and the epoch renewed");
    away.sync->setForeground(true);
    away.cycle();
    away.cycle();
    require(!libraryRecords(server.stats(account)).contains("chain/" + g2) && !chainNames(away).contains("G2 speakers"),
        "a device away during the prune takes the account's library instead of bringing the chain back");
}

}

SPOOL_TEST_MAIN("settings-sync-controller")
{
    QCoreApplication app(argc, argv);
    syncRecoversWithoutHome();
    refusedSettingsWrite(false);
    refusedSettingsWrite(true);
    outputStaysLocal();
    bootstrapAndChannels();
    provisionalAndReadbackRaces();
    editsWhileSourceUnloaded();
    onlyViewerSwitchedOff(false);
    onlyViewerSwitchedOff(true);
    inactiveViewerEdits();
    competingEdits();
    alternatingEdits();
    olderCopyReturns();
    staleReadBeforeWrite();
    weakConvergenceAndCas();
    unsentEditSurvivesSyncPause();
    pausedEditSurvivesAnotherWindow();
    excludedLocalEditSurvivesReEnabling();
    watchedThresholdStaysOnThisDevice();
    firstOptInAfterEdit();
    editBeforeOptInIsAnswered();
    newerAccountChoiceDuringPause();
    ownUploadBeforePause();
    reselectWhilePausing();
    conflictsAfterSyncPause();
    evictionReturnsAnOldEdit();
    optOutSourceAndRestart();
    invalidLocalState();
    removalDuringLoad();
    removedAccountControls();
    editDeferralMalformedAndPolicy();
    persistentSelectionOrder();
    interruptedBootstrapAndSourceCancellation();
    successEndsThePauseAfterAFailure();
    editsDuringEveryAttempt();
    unsupportedPlatformAndSmallStore();
    boundedFutureKeysSurviveRestart();
    unavailableNativePreferencesUseSpoolStorage();
    automaticSelectionPrefersStorage();
    pausedChainDeletionNeedsConsent();
    unreadableProfileBackup();
    audioLibrarySyncsByChainAndOutputsByDevice();
    audioLibraryDegradesInsteadOfStalling();
    audioLibraryMergeStaysComposable();
    audioDeviceDocumentIsBestEffort();
    prunedDeletionsStayDeleted();
    awayEditsSurviveAPrune();
    return EXIT_SUCCESS;
}
