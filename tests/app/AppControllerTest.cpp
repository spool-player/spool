// AppController against a scripted provider: what a shuffled play starts
// with, what a remote "add to queue" leaves alone, and when item changes make
// the library grid fetch again.
#include "app/AppController.h"
#include "../providers/ProviderFixture.h"
#include "AppTest.h"
#include "TestWait.h"
#include "app/BrowseSessionController.h"
#include "app/ContentModelController.h"
#include "app/GroupPlaybackController.h"
#include "app/HomeModelController.h"
#include "app/RemoteTargetsController.h"
#include "app/UserItemStateController.h"
#include "cache/DatabaseManager.h"
#include "common/StorageSpace.h"
#include "models/MovieGridModel.h"
#include "platform/NativeAppWindow.h"
#include "player/MpvCore.h"
#include "player/PlayQueueController.h"
#include "player/PlayerController.h"
#include "provider/ItemStateLedger.h"
#include "provider/PlaybackSource.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSemaphore>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>

#include <algorithm>
#include <functional>
#include <iostream>
#include <mpv/client.h>
#include <qpa/qwindowsysteminterface.h>

using namespace Spool;

namespace Spool {
struct AppControllerTestAccess {
    // Reproduce the two identities of a download without touching a drive.
    static void downloaded(AppController& app, const QString& original)
    {
        auto row = app.m_playQueue->currentItem();
        row.id = original;
        app.m_playQueue->replaceCurrent(row);
        app.m_attempt->downloadedFrom = original;
    }
    static bool eligible(AppController& app)
    {
        return app.upNextEligible();
    }
    static void wake(AppController& app, qint64 steady)
    {
        app.m_lastTick = { 1000, 1000 };
        app.checkForWake({ 3'601'000, steady + 1000 });
    }
    static void foregroundTick(AppController& app)
    {
        ClockSample now;
        app.m_lastTick = { now.wall - 30'000, now.steady - 30'000 };
        app.checkForWake(now);
    }
    static void ageHome(AppController& app, qint64 ms)
    {
        app.m_homeReadAtMs -= ms;
        app.m_pageReadAtMs -= ms;
    }
    // How long until Home is read again by itself, or -1.
    static int homeDueIn(AppController& app)
    {
        return app.m_homeOutdated.remainingTime();
    }
    static void homeIsDue(AppController& app)
    {
        SpoolTests::require(app.m_homeOutdated.isActive(), "Home is to be read");
        app.m_homeOutdated.start(0);
    }
    static void interruptStream(PlayerController& player)
    {
        mpv_event_end_file end {};
        end.reason = MPV_END_FILE_REASON_EOF;
        mpv_event eof { MPV_EVENT_END_FILE, 0, 0, &end };
        player.handleMpvEvent(&eof, player.m_mpvEventGeneration, nullptr, {});
    }
    static void expireTransition(AppController& app)
    {
        auto& timer = app.m_playbackTransitionTimer;
        SpoolTests::require(timer.isActive(), "the surface deadline is armed");
        timer.stop();
        SpoolTests::require(QMetaObject::invokeMethod(&timer, "timeout"), "the surface deadline passes");
    }
    static void losePicture(PlayerController& player)
    {
        player.losePicture();
    }
    static const PlaybackSession& session(const PlayerController& player)
    {
        return player.m_session;
    }
};
} // namespace Spool

namespace {
using SpoolTests::require;
using SpoolTests::turn;
using SpoolTests::waitUntil;

class Fixture {
public:
    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    ItemStateLedger *ledger = nullptr;
    std::unique_ptr<NativeAppWindow> window;
    std::unique_ptr<PlayerController> player;
    std::unique_ptr<AppController> app;
    ProviderPackageContents package;
    QString account;
    int errorToasts = 0;

    enum class Install { Shared, Private };

    explicit Fixture(
        Install install = Install::Shared, bool reporting = true, bool secondSource = false, const QString& origin = {})
    {
        require(directory.isValid(), "fixture directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "fixture database");
        package = ProviderFixture::package(QStringLiteral("fixture.app-controller"));
        auto manifest = QJsonDocument::fromJson(package.files.value(QStringLiteral("manifest.json"))).object();
        auto capabilities = manifest.value(QStringLiteral("capabilities")).toArray();
        capabilities.append(QStringLiteral("itemActions"));
        capabilities.append(QStringLiteral("remoteTargets"));
        capabilities.append(QStringLiteral("liveTv"));
        capabilities.append(QStringLiteral("segments"));
        if (!capabilities.contains(QStringLiteral("userState")))
            capabilities.append(QStringLiteral("userState"));
        if (!reporting)
            capabilities.removeAt(capabilities.toVariantList().indexOf(QStringLiteral("reporting")));
        manifest.insert(QStringLiteral("capabilities"), capabilities);
        if (!origin.isEmpty())
            manifest.insert(QStringLiteral("origins"), QJsonArray { origin });
        package.files[QStringLiteral("manifest.json")] = QJsonDocument(manifest).toJson();
        package.manifest = *ProviderManifest::parse(package.files.value(QStringLiteral("manifest.json")));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
// Titles the server was told had stopped, for a viewer still there to ask about.
const stopped = [];
export function createSource(configuration, sourceHost) {
    const items = {};
    for (let i = 0; i < 20; ++i)
        items['m' + i] = {id: 'm' + i, title: 'Movie ' + i, type: 'Movie', runtimeTicks: '600000000'};
    items['ch1'] = {id: 'ch1', title: 'Channel 1', type: 'TvChannel', tunable: true};
    // Replies the test holds back, by call ('items:m1', 'resolve:m1'), so it
    // decides which of two requests finishes first.
    const held = {};
    let media = '', playable = [];
    function gated(call, reply) {
        if (!held[call])
            return reply();
        return new Promise(function(resume) { held[call].push(resume); }).then(reply);
    }
    // As it was when asked, however long the answer takes.
    function asAsked(call, reply) {
        const answer = JSON.stringify(reply());
        return gated(call, () => JSON.parse(answer));
    }
    const parents = [];
    const browses = [];
    const remoteCommands = [], queues = [], groupStarts = [];
    const played = [], positions = [], reports = [], starts = [], advances = [], resolved = [], asked = [];
    let answers = {};
    let offline = false;
    let listing = 'full';
    let missingPage = false;
    let lost = '';
    let expired = false;
    let reads = 0, listings = 0, homeCalls = 0;
    let away = false;
    const remoteState = {state: 'playing', positionTicks: '0', runtimeTicks: '600000000', commands: ['play', 'stop', 'seek']};
    return {
        describe() { return {capabilities: {reporting: true, itemActions: true, remoteTargets: true, userState: true, liveTv: true, segments: true, groupPlayback: true, search: true}}; },
        groupJoin() { return {}; },
        groupSend(args) {
            if (args.action === 'setQueue') groupStarts.push(args.positionTicks);
            if (args.action === 'setQueue' || args.action === 'queue') queues.push(args.itemIds.length);
            return {};
        },
        clock() { return {received: Date.now(), sent: Date.now()}; },
        channels() { return asAsked('channels', () => ({items: [items['ch1']], exhausted: true})); },
        search(args) {
            if (expired) throw new Error('http_401');
            return asAsked('search', () => ({items: Object.values(items).filter(item => item.title === args.query), exhausted: true}));
        },
        onNow() { return asAsked('onNow', () => ({items: [items['ch1']], exhausted: true})); },
        episodes() {
            return {items: Object.values(items).filter(item => item.type === 'Episode'), exhausted: true};
        },
        setListing(args) { listing = args.state; return {}; },
        fill(args) {
            for (let i = 20; i < args.count; ++i)
                items['m' + i] = {id: 'm' + i, title: 'Movie ' + i, type: 'Movie', runtimeTicks: '600000000'};
            return {};
        },
        libraries() {
            ++listings;
            ++homeCalls;
            return gated('libraries', () => {
                if (listing === 'failed') throw new Error('offline');
                return {items: listing === 'empty' ? [] : [{id: 'films', title: 'Films', collectionType: 'movies'}]};
            });
        },
        setMissingPage(args) { missingPage = args.enabled; return {}; },
        // A list that never gets to the song it is asked for: it starts over
        // on every page, goes on past its own total or has no end at all.
        setLost(args) { lost = args.how; return {}; },
        browse(args) {
            const start = Number(args.offset || args.cursor || 0);
            parents.push(args.parentType || "");
            if (args.parentId === 'dups' && args.parentType === 'Playlist')
                return {items: ['m0', 'm1', 'm0'].map(id => ({id, title: id, type: 'Audio', entryId: id})), exhausted: true};
            browses.push(start);
            if (offline) throw new Error('offline');
            if (lost && args.parentId === 'album') {
                const row = lost === 'repeats' ? 0 : start;
                const rows = Array.from({length: 100}, (_, i) => ({id: 'x' + (row + i), title: 'Song', type: 'Audio'}));
                const page = {items: rows, exhausted: start >= 60000, cursor: String(start + 100)};
                if (lost === 'huge') return Object.assign(page, {total: 60000});
                return lost === 'past' ? Object.assign(page, {total: 1000}) : page;
            }
            const all = Object.values(items).filter(item => item.type !== 'TvChannel');
            if (missingPage) return asAsked('browse', () => ({items: [], total: all.length, exhausted: true}));
            const end = start + Number(args.limit || 100);
            return asAsked(start === 200 && held.page3 ? 'page3' : 'browse', () => end < all.length
                ? {items: all.slice(start, end), total: all.length, exhausted: false, cursor: String(end), seekable: true}
                : {items: all.slice(start), total: all.length, exhausted: true});
        },
        // What a server's user-data or session events turn into.
        poke(args) {
            for (const id of args.ids)
                sourceHost.emit('changed', {itemId: id});
            return {};
        },
        announce(args) { sourceHost.emit(args.type, args.payload); return {}; },
        // What each kind of report is answered with, by event. `keeps`: items
        // remember their position, in whole seconds. `refuses`: this event has no good answer.
        answerReports(args) { answers = args; return {}; },
        position(args) {
            items[args.id].resumeTicks = String(args.ticks);
            offline = !!args.offline;
            return {};
        },
        resume() {
            ++reads;
            ++homeCalls;
            if (offline) throw new Error('offline');
            return asAsked('resume',
                () => ({items: Object.values(items).filter(item => Number(item.resumeTicks) > 0), exhausted: true}));
        },
        nextUp() { ++homeCalls; return asAsked('nextUp', () => ({items: [], exhausted: true})); },
        latest() { ++homeCalls; return asAsked('latest', () => ({items: [items.m1], exhausted: true})); },
        personItems() { return asAsked('person', () => ({items: [items.m1], exhausted: true})); },
        report(args) {
            return gated(args.event + ':' + args.itemId, () => {
                reports.push(args.event);
                if (args.event === 'stop')
                    stopped.push(args.itemId);
                if (answers.keeps && args.event !== 'start')
                    items[args.itemId].resumeTicks = String(Math.floor(args.positionTicks / 1e7) * 1e7);
                if (answers.refuses === args.event)
                    throw new Error('http_500');
                return answers[args.event] || {};
            });
        },
        drop(args) { delete items[args.id]; return {}; },
        rename(args) { items[args.id].title = args.title; return {}; },
        // What happened to an item elsewhere, without a word of it from here.
        set(args) { Object.assign(items[args.id], args.fields); return {}; },
        hold(args) { held[args.call] = held[args.call] || []; return {}; },
        release(args) {
            const waiting = held[args.call] || [];
            delete held[args.call];
            waiting.forEach(resume => resume());
            return {};
        },
        stats() {
            const waiting = {};
            for (const call in held)
                waiting[call] = held[call].length;
            return {parents, queues, groupStarts, reports, positions, stopped, starts, advances, resolved, asked, reads, listings, homeCalls, browses: browses, remoteCommands: remoteCommands, played: played, held: waiting};
        },
        details(args) { return gated('details:' + args.itemId, () => asAsked('details', () => ({item: items[args.itemId]}))); },
        played(args) {
            return gated('played:' + args.itemId, () => { played.push(args.itemId); return {}; });
        },
        favorite(args) { return gated('favorite:' + args.itemId, () => ({})); },
        progress(args) {
            return gated('position:' + args.itemId, () => {
                if (answers.refuses === 'position')
                    throw new Error('http_500');
                reports.push('clear');
                positions.push(args.itemId + '@' + args.positionTicks);
                return {};
            });
        },
        expire(args) { expired = args.enabled; return {}; },
        items(args) {
            asked.push(args.ids.join(','));
            if (expired) throw new Error('http_401');
            if (offline) throw new Error('offline');
            return gated('items:' + args.ids.join(','),
                () => ({items: args.ids.map(id => items[id]).filter(Boolean), exhausted: true}));
        },
        setMedia(args) {
            media = args.url;
            playable = args.items;
            if (args.music)
                playable.forEach(id => items[id].type = 'Audio');
            return {};
        },
        segments() { return gated("segments", () => ({segments: []})); },
        resolve(args) {
            starts.push(args.positionTicks);
            advances.push(args.itemId + (args.autoAdvance ? ' advance' : ''));
            resolved.push(args.itemId + '@' + String(args.positionTicks));
            if (media && playable.includes(args.itemId))
                return gated('resolve:' + args.itemId, () => {
                    const result = {url: media, playMethod: 'DirectPlay', streams: [{index: 0, type: 'Audio'}]};
                    if (args.itemId === 'm1')
                        result.segments = [];
                    if (args.itemId === 'm3')
                        result.playMethod = 'Transcode';
                    return result;
                });
            // Negotiation fails, so a test can see whether the app still owned
            // the request when it ended.
            return gated('resolve:' + args.itemId, () => { throw new Error('playback_unavailable'); });
        },
        itemActions() { return {actions: [{id: 'remove', label: 'Remove'}]}; },
        runItemAction(args) {
            delete items[args.itemId];
            return {changed: true, itemId: args.itemId};
        },
        setAway(args) { away = args.away; return {}; },
        remoteTargets() {
            return {targets: away ? [] : [{id: 'tv', name: 'TV', detail: 'Fixture target', commands: ['play', 'stop', 'seek'],
                origins: [], queueEditing: 'none', customControls: false}]};
        },
        remoteConnect() { return gated('connect', () => remoteState); },
        remoteState() { return remoteState; },
        remoteCommand(args) { remoteCommands.push(args.command); return gated('remote:' + args.command.action, () => ({})); }
    };
}
)JS");
        if (!reporting)
            package.files[QStringLiteral("logic/provider.mjs")].replace("reporting: true", "reporting: false");
        // Updates, uninstalls and non-default manifests need a private provider tree.
        static const QTemporaryDir shared;
        const auto& root = install == Install::Shared ? shared : directory;
        require(root.isValid(), "provider directory");
        const QString installs = root.filePath(QStringLiteral("providers"));
        if (!QDir(installs).exists())
            require(ProviderPackage::install(package, installs).has_value(), "fixture provider installs");
        const auto other = ProviderFixture::package(QStringLiteral("fixture.other"));
        if (secondSource)
            require(ProviderPackage::install(other, installs).has_value(), "second fixture provider installs");
        registry = std::make_unique<ProviderRegistry>(&database);
        registry->setInstallDirectory(installs);
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        ledger = hub->itemStates();
        hub->setPlaybackActive(true);
        QCoro::waitFor(registry->restore());
        account = registry->finishSetup({},
            { { QStringLiteral("module"), package.manifest.id }, { QStringLiteral("account"), QStringLiteral("a") },
                { QStringLiteral("group"), QStringLiteral("a") }, { QStringLiteral("label"), QStringLiteral("a") },
                { QStringLiteral("configuration"), QVariantMap {} } });
        registry->useAccount(account);
        waitUntil([&] { return hub->sources().size() == 1; }, "the account starts");
        if (secondSource) {
            registry->finishSetup({},
                { { "module", other.manifest.id }, { "account", "b" }, { "group", "b" }, { "label", "b" },
                    { "configuration", QVariantMap {} } });
            waitUntil([&] { return hub->sources().size() == 2; }, "the second account starts");
        }
        window = std::make_unique<NativeAppWindow>(QStringLiteral("app-controller-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        app = std::make_unique<AppController>(&database, hub.get(), nullptr, player.get());
        QObject::connect(app.get(), &AppController::playbackRetryMessageChanged, [this] {
            if (!retryMessage().isEmpty())
                ++errorToasts;
        });
        QObject::connect(app.get(), &AppController::errorTextChanged, [this] {
            if (!app->property("errorText").toString().isEmpty())
                ++errorToasts;
        });
        // Phones default to refusing other devices; these tests are about what they send.
        app->settings()->setValue(QStringLiteral("remote/acceptCommands"), true);
        QObject::connect(app.get(), &AppController::toastMessage, [this](const QString&, bool isError) {
            if (isError)
                ++errorToasts;
        });
    }

    // An account goes for good, or steps aside for someone else.
    void leaves(const QString& id, AccountData data)
    {
        emit hub->accountChanged(
            { id, AccountPhase::Running, data == AccountData::Forget ? AccountPhase::Gone : AccountPhase::Off, data });
    }

    // The same provider on another server.
    QString addServer(const QString& name = QStringLiteral("b"))
    {
        const auto before = hub->sources().size();
        const QString id = registry->finishSetup({},
            { { "module", package.manifest.id }, { "account", name }, { "group", name }, { "label", name },
                { "configuration", QVariantMap {} } });
        waitUntil([&] { return hub->sources().size() == before + 1; }, "another server starts");
        return id;
    }

    QVariant stat(const QString& server, const QString& name)
    {
        return QCoro::waitFor(hub->call(server, QStringLiteral("stats"))).value(name);
    }

    QString scoped(const QString& id) const
    {
        return hub->scoped(account, id);
    }

    std::vector<MovieItem> movies(int count)
    {
        QStringList ids;
        for (int i = 0; i < count; ++i)
            ids.append(scoped(QStringLiteral("m%1").arg(i)));
        return QCoro::waitFor(hub->fetchItemsByIds(ids));
    }

    QVariantMap stats()
    {
        return QCoro::waitFor(hub->call(account, QStringLiteral("stats")));
    }

    qsizetype browses()
    {
        return stats().value(QStringLiteral("browses")).toList().size();
    }

    // Another version of the provider: its sources restart.
    void update()
    {
        auto manifest = QJsonDocument::fromJson(package.files.value("manifest.json")).object();
        manifest.insert("version", "1.1.0");
        package.files["manifest.json"] = QJsonDocument(manifest).toJson();
        package.manifest = *ProviderManifest::parse(package.files.value("manifest.json"));
        QCoro::waitFor(registry->install(package));
        waitUntil([this] { return registry->sourceRunning(account); }, "the source restarts");
    }

    // Plays a film past a restart of its source. The server still has what it was
    // told by then, in whole seconds.
    void playThroughUpdate(int from = 10)
    {
        answerReports({ { "keeps", true } });
        set("m1", { { "resumeTicks", QString::number(from * 10'000'000LL) } });
        play(from + 0.6, QStringLiteral("Movie"));
        const auto now = QCoro::waitFor(hub->fetchSourceItems({ scoped("m1") })).front().resumeTicks;
        update();
        set("m1", { { "resumeTicks", QString::number(now) } });
        player->seek(from + 10);
        waitUntil([&] { return player->sampledPositionSeconds().value_or(0) >= from + 10; }, "playback moves on");
    }

    // Until release(call), the provider keeps its reply to `call` back.
    void hold(const QString& call)
    {
        QCoro::waitFor(hub->call(account, QStringLiteral("hold"), { { QStringLiteral("call"), call } }));
    }

    void release(const QString& call)
    {
        QCoro::waitFor(hub->call(account, QStringLiteral("release"), { { QStringLiteral("call"), call } }));
    }

    // How many requests for `call` the provider is holding.
    int heldCalls(const QString& call)
    {
        return stats().value(QStringLiteral("held")).toMap().value(call).toInt();
    }

    void position(qint64 ticks, bool offline = false)
    {
        QCoro::waitFor(hub->call(
            account, QStringLiteral("position"), { { "id", "m1" }, { "ticks", ticks }, { "offline", offline } }));
    }

    void set(const QString& id, const QVariantMap& fields)
    {
        QCoro::waitFor(hub->call(account, QStringLiteral("set"), { { "id", id }, { "fields", fields } }));
    }

    // Every question asked for items by their ID, as the IDs in it.
    QStringList asked()
    {
        return stats().value(QStringLiteral("asked")).toStringList();
    }

    QStringList reports()
    {
        return stats().value(QStringLiteral("reports")).toStringList();
    }

    // A Play that did not come to anything says why in a dialog of its own.
    bool toldWhy() const
    {
        return !app->property("playProblem").toMap().isEmpty();
    }

    void setMedia(const QString& url, const QStringList& items = { QStringLiteral("m1") }, bool music = true)
    {
        QCoro::waitFor(hub->call(account, "setMedia", { { "url", url }, { "items", items }, { "music", music } }));
    }

    QString enableAudio()
    {
        app->settings()->setValue("playback/threadedStreaming", false);
        const auto audio = SpoolTests::silentAudio<60>();
        setMedia(audio.url);
        configureSilentPlayback();
        return audio.url;
    }

    void configureSilentPlayback()
    {
        QFile config(directory.filePath(QStringLiteral("mpv.conf")));
        require(config.open(QIODevice::WriteOnly) && config.write("ao=null\n") == 8, "silent playback config");
        config.close();
        player->setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
    }

    void play(double from = 10, const QString& type = QStringLiteral("Audio"))
    {
        configureSilentPlayback();
        auto session = SpoolTests::silentAudio<60>();
        session.itemId = scoped(QStringLiteral("m1"));
        session.itemType = type;
        // Sound alone needs no surface to play on.
        MediaStreamInfo sound;
        sound.type = QStringLiteral("Audio");
        session.mediaStreams = { sound };
        session.startTimeTicks = playbackPositionTicks(from);
        player->play(session);
        waitUntil([&] { return player->sampledPositionSeconds().value_or(0) >= from - 1; }, "playback starts");
    }

    void remotePlay(const QStringList& ids, const QString& mode)
    {
        emit hub->accountEvent(account, QStringLiteral("remote"),
            { { QStringLiteral("command"), QStringLiteral("play") },
                { QStringLiteral("itemIds"), QVariantList(ids.cbegin(), ids.cend()) },
                { QStringLiteral("mode"), mode } });
    }

    QString retryMessage() const
    {
        return app->playbackRetryMessage();
    }

    bool busy() const
    {
        return app->property("busy").toBool();
    }

    // The queue in play order, as provider IDs.
    QStringList queue() const
    {
        QStringList ids;
        for (const auto& entry : app->playQueue()->nowPlayingQueue())
            ids.append(SourceHub::rawId(entry.itemId));
        return ids;
    }

    QString current() const
    {
        return SourceHub::rawId(app->playQueue()->currentItem().id);
    }

    // Opens the one library and shows its grid, as Home does.
    void openLibrary()
    {
        waitUntil([&] { return app->libraries()->rowCount() == 1; }, "the library list loads");
        require(app->openLibraryById(app->libraries()->libraryAt(0).id), "the library opens");
        app->browse()->setShowing(true);
        waitUntil([&] { return !app->browse()->loadingMore() && app->browse()->rowCount() > 0; },
            "the library's first page shows");
    }

    void announce(const QString& type, const QVariantMap& payload = {})
    {
        QCoro::waitFor(hub->call(account, QStringLiteral("announce"), { { "type", type }, { "payload", payload } }));
    }

    // Returns once the app has heard it: the script answers first.
    void announceState(const QString& id, const QVariantMap& state)
    {
        bool heard = false;
        const auto connection
            = QObject::connect(hub.get(), &SourceHub::userStateChanged, app.get(), [&] { heard = true; });
        announce(QStringLiteral("changed"), { { "itemId", id }, { "userState", state } });
        waitUntil([&] { return heard; }, "the hub delivers the announced state");
        QObject::disconnect(connection);
    }

    void answerReports(const QVariantMap& answers)
    {
        QCoro::waitFor(hub->call(account, QStringLiteral("answerReports"), answers));
    }

    void changeItems(const QStringList& ids)
    {
        QCoro::waitFor(hub->call(
            account, QStringLiteral("poke"), { { QStringLiteral("ids"), QVariantList(ids.cbegin(), ids.cend()) } }));
    }

    bool gridShows(const QString& id, const QString& title = {}) const
    {
        const auto& rows = app->browse()->items()->movies();
        return std::any_of(rows.cbegin(), rows.cend(), [&](const MovieItem& row) {
            return SourceHub::rawId(row.id) == id && (title.isEmpty() || row.title == title);
        });
    }
};

void remoteShuffleKeepsPositionWithItsItem()
{
    Fixture f;
    emit f.hub->accountEvent(f.account, "remote",
        { { "command", "play" }, { "mode", "shuffle" }, { "index", 0 }, { "itemIds", QVariantList { "missing", "m1" } },
            { "positionTicks", "300000000" } });
    waitUntil([&] { return !f.asked().isEmpty() && !f.busy(); }, "the shuffle settles");
    require(f.stats().value("resolved").toList().isEmpty() && f.errorToasts > 0,
        "a missing title is refused without giving its position to another title");
    emit f.hub->accountEvent(f.account, "remote",
        { { "command", "play" }, { "mode", "shuffle" }, { "index", 2 },
            { "itemIds", QVariantList { "missing", "m1", "m2" } }, { "positionTicks", "300000000" } });
    waitUntil(
        [&] { return !f.stats().value("resolved").toList().isEmpty() && !f.busy(); }, "the named shuffle settles");
    require(f.stats().value("resolved").toStringList() == QStringList { "m2@300000000" }
            && f.app->playQueue()->shuffled() && f.app->playQueue()->currentIndex() == 1,
        "the requested row keeps its position when an earlier title is gone");
}

void remoteShuffleWithDefaultIndex()
{
    Fixture f;
    // Some sources fill in zero even when the sender did not choose a row.
    QVariantMap command { { "command", "play" }, { "mode", "shuffle" }, { "index", 0 },
        { "itemIds", QVariantList { "m0", "m1", "m2" } } };
    for (const bool withPosition : { false, true }) {
        if (withPosition)
            command.insert("positionTicks", "0");
        QSet<int> starts;
        for (int trial = 0; trial < 80 && starts.size() < 3; ++trial) {
            f.app->playQueue()->clear();
            emit f.hub->accountEvent(f.account, "remote", command);
            waitUntil([&] { return f.app->playQueue()->count() == 3 && !f.busy(); }, "the remote shuffle settles");
            starts.insert(f.app->playQueue()->currentIndex());
        }
        require(starts == QSet<int> { 0, 1, 2 }, "every row can start when the sender supplies only defaults");
    }
    command.insert("index", 2);
    f.app->playQueue()->clear();
    emit f.hub->accountEvent(f.account, "remote", command);
    waitUntil([&] { return f.app->playQueue()->count() == 3 && !f.busy(); }, "the targeted shuffle settles");
    require(f.app->playQueue()->currentIndex() == 2, "a nonzero row is a target even at the beginning");
}

// Shuffle on a season, album or playlist page starts anywhere. The shuffled
// order keeps the playing item first, so a shuffle that started at row 0
// opened with the same item every time.
void shuffleStartsAnywhere()
{
    Fixture f;
    MovieGridModel model { nullptr };
    model.setMovies(f.movies(20));
    QList<int> starts;
    for (int trial = 0; trial < 8; ++trial) {
        f.app->playModel(&model, true);
        starts.append(f.app->playQueue()->currentIndex());
        require(f.app->playQueue()->shuffled() && f.queue().size() == 20 && f.queue().first() == f.current(),
            "a shuffled play is shuffled before it starts, around the item it starts with");
        waitUntil([&] { return !f.busy(); }, "the shuffled play settles");
    }
    require(std::any_of(starts.cbegin(), starts.cend(), [](int start) { return start != 0; }),
        "eight shuffled plays of 20 items do not all start with the first item");

    f.app->playModel(&model, false);
    require(!f.app->playQueue()->shuffled() && f.queue().at(1) == "m1", "ordinary Play resets the shuffle order");
    waitUntil([&] { return !f.busy(); }, "ordinary play settles");

    // A remote's "shuffle these" starts anywhere too.
    QStringList ids;
    for (int i = 0; i < 20; ++i)
        ids.append(QStringLiteral("m%1").arg(i));
    QStringList remoteStarts;
    for (int trial = 0; trial < 8; ++trial) {
        f.app->playQueue()->clear();
        f.remotePlay(ids, QStringLiteral("shuffle"));
        waitUntil([&] { return f.app->playQueue()->count() == 20; }, "the remote shuffle is queued");
        remoteStarts.append(f.current());
        waitUntil([&] { return !f.busy(); }, "the remote shuffle settles");
    }
    require(std::any_of(remoteStarts.cbegin(), remoteStarts.cend(), [](const QString& id) { return id != "m0"; }),
        "eight remote shuffles of 20 items do not all start with the first item");
}

// "Allow remote control" off: nothing another device sends gets through,
// while this device's own control still works.
void remoteControlSwitchRefusesOtherDevices()
{
    Fixture f;
    QStringList ids;
    for (int i = 0; i < 20; ++i)
        ids.append(QStringLiteral("m%1").arg(i));
    const QString allowed = QStringLiteral("remote/acceptCommands");
    f.app->playQueue()->clear();
    f.app->settings()->setValue(allowed, false);
    int navigation = 0;
    int messages = 0;
    QObject::connect(f.app.get(), &AppController::remoteUiActionRequested, f.app.get(), [&] { ++navigation; });
    QObject::connect(f.app.get(), &AppController::remoteMessageRequested, f.app.get(), [&] { ++messages; });
    const auto sendAll = [&] {
        f.remotePlay(ids, QStringLiteral("shuffle"));
        emit f.hub->accountEvent(f.account, QStringLiteral("remote"),
            { { QStringLiteral("command"), QStringLiteral("navigate") }, { QStringLiteral("to"), "home" } });
        emit f.hub->accountEvent(f.account, QStringLiteral("remote"),
            { { QStringLiteral("command"), QStringLiteral("message") }, { QStringLiteral("text"), "hello" } });
    };
    sendAll();
    require(!f.busy() && f.app->playQueue()->count() == 0 && navigation == 0 && messages == 0,
        "a device that does not allow remote control ignores every command");
    require(f.app->handleLocalControl(
                { { QStringLiteral("command"), QStringLiteral("navigate") }, { QStringLiteral("to"), "home" } })
            && navigation == 1,
        "this device's own control is not a remote one");
    f.app->settings()->setValue(allowed, true);
    sendAll();
    require(navigation == 2 && messages == 1, "allowing it again works at once");
    waitUntil([&] { return f.app->playQueue()->count() == 20 && !f.busy(); }, "and plays");
}

void connectRemote(Fixture& f, RemoteTargetsController& remote)
{
    // An offscreen application never becomes active.
    remote.setForeground(true);
    remote.setChooserVisible(true);
    waitUntil([&] { return remote.targets().size() > 1 && !remote.busy(); }, "the remote target is listed");
    remote.setChooserVisible(false);
    remote.selectTarget(f.scoped(QStringLiteral("tv")));
    waitUntil([&] { return !remote.busy() && !remote.selectedTargetId().isEmpty(); }, "the remote target connects");
    f.app->attachRemoteTargets(&remote);
}

// A shuffled play sent to a remote target leaves this device's queue as it
// was, order included.
void shuffleToRemoteKeepsLocalQueue()
{
    Fixture f;
    MovieGridModel model { nullptr };
    model.setMovies(f.movies(20));
    f.app->playModel(&model, false);
    waitUntil([&] { return !f.busy(); }, "the local play settles");
    const QStringList before = f.queue();
    require(before.size() == 20 && !f.app->playQueue()->shuffled(), "the local queue is the list in order");

    RemoteTargetsController remote(f.hub.get(), f.registry.get(), nullptr);
    connectRemote(f, remote);
    f.app->playModel(&model, true);
    waitUntil(
        [&] {
            const auto commands = f.stats().value(QStringLiteral("remoteCommands")).toList();
            return std::any_of(commands.cbegin(), commands.cend(), [](const QVariant& command) {
                return command.toMap().value(QStringLiteral("mode")) == QStringLiteral("shuffle");
            });
        },
        "the shuffled play goes to the remote target");
    waitUntil([&] { return !remote.commandBusy(); }, "the initial play settles");
    const auto actions = [&] {
        QStringList result;
        for (const auto& command : f.stats().value("remoteCommands").toList())
            result.append(command.toMap().value("action").toString());
        return result;
    };
    enum class LastPress { Stop, PlayAgain, StopOnDevice };
    for (const auto last : { LastPress::Stop, LastPress::PlayAgain, LastPress::StopOnDevice }) {
        const auto beforeSeek = actions();
        f.hold("remote:seek");
        remote.send({ { "action", "seek" }, { "positionTicks", "10000000" } });
        waitUntil([&] { return f.heldCalls("remote:seek") == 1; }, "the target is still seeking");
        f.app->playModel(&model, false);
        if (last == LastPress::StopOnDevice)
            emit f.hub->accountEvent(f.account, "remote", { { "command", "stop" } });
        else
            remote.send({ { "action", "stop" } });
        if (last == LastPress::PlayAgain)
            f.app->playModel(&model, false);
        f.release("remote:seek");
        waitUntil([&] { return !remote.commandBusy(); }, "the seek and deferred stop settle");
        QCoreApplication::sendPostedEvents(f.app.get(), QEvent::MetaCall);
        waitUntil([&] { return !remote.commandBusy(); }, "the waiting play settles");
        auto expected = beforeSeek + QStringList { "seek" };
        if (last != LastPress::StopOnDevice)
            expected.append("stop");
        if (last == LastPress::PlayAgain)
            expected.append("play");
        require(actions() == expected, "only a Play pressed after Stop can start when the target becomes idle");
    }
    f.app->attachRemoteTargets(nullptr);
    require(!f.app->playQueue()->shuffled() && f.queue() == before,
        "a shuffled play sent elsewhere leaves the local queue's order alone");
}

void localPlayEndsReconnect(bool refused)
{
    Fixture f;
    RemoteTargetsController remote(f.hub.get(), f.registry.get(), nullptr);
    connectRemote(f, remote);
    const auto setAway = [&](bool away) {
        QCoro::waitFor(f.hub->call(f.account, QStringLiteral("setAway"), { { QStringLiteral("away"), away } }));
    };
    setAway(true);
    remote.setChooserVisible(true);
    waitUntil([&] { return remote.selectedTargetId().isEmpty() && !remote.busy(); }, "the TV is lost");
    remote.setChooserVisible(false);
    if (!refused)
        f.enableAudio();
    f.hold("connect");
    setAway(false);
    remote.refreshTargets();
    waitUntil([&] { return f.heldCalls("connect") == 1; }, "the TV is answering a reconnect probe");
    require(!remote.problem().isEmpty(), "the viewer knows the TV is being sought");
    f.app->playItemId(f.scoped("m1"));
    require(remote.problem().isEmpty(), "Play here ends the search for the TV");
    f.release("connect");
    waitUntil([&] { return refused ? f.toldWhy() : f.player->playbackStarted(); }, "Play settles here");
    require(remote.selectedTargetId().isEmpty(), "the returning TV leaves the controls here");
    f.app->attachRemoteTargets(nullptr);
}

// A remote client adding to the queue cancels nothing this device is
// starting: a play still negotiating keeps going, with the append after it.
void remoteAppendKeepsPendingPlays()
{
    Fixture f;
    f.hold(QStringLiteral("resolve:m0"));
    f.app->playItemId(f.scoped(QStringLiteral("m0")));
    waitUntil([&] { return f.heldCalls(QStringLiteral("resolve:m0")) == 1; }, "the local play is negotiating");
    f.remotePlay({ QStringLiteral("m1") }, QStringLiteral("last"));
    waitUntil([&] { return f.queue() == QStringList({ QStringLiteral("m0"), QStringLiteral("m1") }); },
        "the remote append is queued after the play");
    // Its negotiation fails, so its outcome reaching the viewer shows the
    // append left the request alive.
    f.release(QStringLiteral("resolve:m0"));
    waitUntil([&] { return !f.app->property("playProblem").toMap().isEmpty(); },
        "a remote add-to-queue leaves the local play negotiating");
    require(f.current() == QStringLiteral("m0"), "the play the viewer started is still the current item");
}

// A resolve that fails leaves no loading state behind and the error on the
// player, both for a play the viewer started and for the next queued item,
// whose "Loading next item…" screen used to stay until its timeout.
void failedResolveEndsLoading()
{
    Fixture f;
    MovieGridModel model { nullptr };
    model.setMovies(f.movies(2));
    f.hold(QStringLiteral("resolve:m1"));
    f.app->playModel(&model, false);
    waitUntil([&] { return !f.app->property("playProblem").toMap().isEmpty(); }, "the first item fails to resolve");
    require(!f.busy() && !f.player->sessionActive() && !f.player->errorText().isEmpty(),
        "a play that fails to resolve stops loading and leaves the player showing the error");

    emit f.player->playbackStopped(f.scoped(QStringLiteral("m0")), 600'000'000, true, true, 0, true);
    waitUntil([&] { return f.heldCalls(QStringLiteral("resolve:m1")) == 1; }, "the queue moves to the next item");
    require(f.app->property("playbackTransition").toBool(), "the next item's loading screen shows while it resolves");
    f.release(QStringLiteral("resolve:m1"));
    waitUntil(
        [&] {
            return f.app->property("playProblem").toMap().value(QStringLiteral("itemId")).toString()
                == f.scoped(QStringLiteral("m1"));
        },
        "the next item fails to resolve");
    require(f.errorToasts == 0 && !f.busy() && !f.app->property("playbackTransition").toBool()
            && !f.player->errorText().isEmpty(),
        "a queue step that fails to resolve closes its loading screen and has the dialog only");
}

// A remote "play now" then "add to queue" start the first item with the
// second queued after it, whichever of the provider's replies comes back
// last: the play's lookup, its negotiation, or the append's lookup. The
// provider holds `last` back until `before` shows everything else is done.
void remotePlayThenAppend(const QString& last, const std::function<bool(Fixture&)>& before, const char *reached)
{
    Fixture f;
    f.hold(last);
    f.remotePlay({ QStringLiteral("m2") }, QStringLiteral("now"));
    f.remotePlay({ QStringLiteral("m3") }, QStringLiteral("last"));
    waitUntil([&] { return f.heldCalls(last) == 1 && before(f); }, reached);
    f.release(last);
    waitUntil(
        [&] { return f.errorToasts > 0 && f.queue() == QStringList({ QStringLiteral("m2"), QStringLiteral("m3") }); },
        "the remote play negotiates with the appended item queued after it");
    require(f.current() == QStringLiteral("m2") && f.errorToasts == 1,
        "remote play-now then add-to-queue starts the first item with the second queued after it");
}

void remotePlayThenAppendInAnyReplyOrder()
{
    // The append is looked up after the play, so it waits behind a slow
    // lookup rather than landing first and being replaced.
    remotePlayThenAppend(
        QStringLiteral("items:m2"), [](Fixture& f) { return f.queue().isEmpty(); }, "the play's lookup is held");
    remotePlayThenAppend(
        QStringLiteral("resolve:m2"),
        [](Fixture& f) {
            return f.errorToasts == 0 && f.queue() == QStringList({ QStringLiteral("m2"), QStringLiteral("m3") });
        },
        "the append lands while the play negotiates");
    // The order the Android emulators ran it in.
    remotePlayThenAppend(
        QStringLiteral("items:m3"),
        [](Fixture& f) { return f.errorToasts == 1 && f.queue() == QStringList({ QStringLiteral("m2") }); },
        "the play's negotiation ends before the append's lookup does");
}

// A server reports one item's change at a time (Jellyfin and Emby per
// user-data entry, this client's own marks included; Plex per session ended
// elsewhere). The grid fetches again once a burst while on screen, and once
// on its return otherwise, never for a library left behind.
void itemChangesRefreshOnlyTheGridOnScreen()
{
    Fixture f;
    f.openLibrary();

    qsizetype before = f.browses();
    f.changeItems({ QStringLiteral("m3"), QStringLiteral("m4"), QStringLiteral("m5") });
    waitUntil([&] { return f.browses() > before; }, "changes refresh the grid on screen");
    turn(1000);
    std::cout << "browse fetches for three item changes on screen: " << f.browses() - before << "\n";
    require(f.browses() == before + 1, "three changes on screen refresh the grid once");

    f.app->goHome();
    f.app->browse()->setShowing(false);
    before = f.browses();
    f.changeItems({ QStringLiteral("m3"), QStringLiteral("m4"), QStringLiteral("m5") });
    turn(1000);
    std::cout << "browse fetches for three item changes on Home: " << f.browses() - before << "\n";
    require(f.browses() == before, "item changes on Home do not refetch the library left behind");

    // Back on the same library within the cache's fresh window: the page it
    // kept is stale now, so the open fetches, and only the open does.
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("rename"),
        { { QStringLiteral("id"), QStringLiteral("m6") }, { QStringLiteral("title"), QStringLiteral("Renamed") } }));
    f.changeItems({ QStringLiteral("m6") });
    turn(200);
    require(f.browses() == before, "a rename seen on Home fetches nothing either");
    f.openLibrary();
    waitUntil([&] { return f.gridShows(QStringLiteral("m6"), QStringLiteral("Renamed")); },
        "reopening the library shows what changed while it was away");
    turn(800);
    require(f.browses() == before + 1, "reopening a stale library fetches it once");

    // Back from an item's details after acting on it.
    int changes = 0;
    QObject::connect(f.hub.get(), &SourceHub::contentChanged, [&changes](const QString&) { ++changes; });
    f.app->browse()->setShowing(false);
    before = f.browses();
    f.hub->runItemAction(QStringLiteral("remove"), f.scoped(QStringLiteral("m3")), QStringLiteral("Movie"), {}, {});
    waitUntil([&] { return changes == 1; }, "the item action reports its change");
    turn(800);
    require(
        f.browses() == before && f.gridShows(QStringLiteral("m3")), "an action on item details fetches nothing yet");
    f.app->browse()->setShowing(true);
    waitUntil([&] { return !f.gridShows(QStringLiteral("m3")); }, "Back to the grid drops the removed item");
    turn(800);
    std::cout << "browse fetches on returning after an item action: " << f.browses() - before << "\n";
    require(f.browses() == before + 1, "Back to the grid refreshes it once");
}

// Opens a playlist from the listing it is in, as its card does.
void openPlaylist(Fixture& f)
{
    MovieItem item;
    item.id = f.scoped(QStringLiteral("list"));
    item.title = QStringLiteral("Road trip");
    item.itemType = QStringLiteral("Playlist");
    MovieGridModel listing(f.ledger);
    listing.setMovies({ item });
    f.app->playFromModel(&listing, 0);
}

// Taking an entry out of the playlist on screen, from its menu or the editor.
void editedPlaylistRefreshesInPlace()
{
    Fixture f;
    f.app->browse()->setShowing(true);
    // An account that joined is announced once, which refreshes the open grid
    // and loads the libraries. Only refreshes after that belong to the edit.
    waitUntil([&] { return f.app->libraries()->rowCount() == 1; }, "the account's own announcement is over");
    openPlaylist(f);
    waitUntil([&] { return f.gridShows(QStringLiteral("m5")); }, "the playlist shows");
    int fewest = f.app->browse()->rowCount();
    QObject::connect(f.app->browse()->items(), &MovieGridModel::countChanged,
        [&] { fewest = std::min(fewest, f.app->browse()->rowCount()); });
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("drop"), { { QStringLiteral("id"), QStringLiteral("m5") } }));
    const auto before = f.browses();
    f.hub->collectionChanged(f.scoped(QStringLiteral("list")));
    waitUntil([&] { return !f.gridShows(QStringLiteral("m5")); }, "the playlist on screen drops the removed entry");
    turn(800);
    std::cout << "browse fetches for one playlist edit: " << f.browses() - before << ", fewest rows: " << fewest
              << "\n";
    require(f.browses() == before + 1, "one playlist edit fetches the grid once");
    require(fewest == 19, "the rows are replaced without blanking the grid");
}

// One grid serves every listing. Back to a grid another visit replaced shows
// what was there, not whatever was browsed last.
void backShowsTheListingLeft()
{
    Fixture f;
    f.openLibrary();
    const QVariantMap library = f.app->browsePlace();
    const auto browses = f.browses();
    require(!f.app->returnToBrowse(library) && f.browses() == browses, "a listing still there is left alone");

    const auto shows = [&](const QString& kind, const QString& title) {
        return f.app->browse()->viewKind() == kind && f.app->browse()->title() == title;
    };
    f.app->openNamedCollection(
        QStringLiteral("genre"), QStringLiteral("Drama"), QStringLiteral("movies"), f.scoped(QStringLiteral("m2")));
    const QVariantMap genre = f.app->browsePlace();
    openPlaylist(f);
    const QVariantMap list = f.app->browsePlace();

    require(f.app->returnToBrowse(library) && shows(QStringLiteral("library"), QStringLiteral("Films")),
        "Back shows the library again");
    waitUntil([&] { return !f.app->browse()->loadingMore() && f.app->browse()->rowCount() == 20; },
        "the library's rows return");
    require(f.app->returnToBrowse(genre) && shows(QStringLiteral("genre"), QStringLiteral("Drama"))
            && f.app->browse()->libraryCollectionType() == QStringLiteral("movies"),
        "Forward shows the genre again");
    require(f.app->returnToBrowse(list) && shows(QStringLiteral("playlist"), QStringLiteral("Road trip"))
            && f.app->browse()->containerId() == f.scoped(QStringLiteral("list")),
        "a playlist returns as an editable list");
    require(!f.app->returnToBrowse({}) && shows(QStringLiteral("playlist"), QStringLiteral("Road trip")),
        "a route with no recorded place changes nothing");

    // The same library again, in another random order: Back has its own.
    f.app->openLibraryById(f.scoped(QStringLiteral("films")));
    f.app->browse()->setSort(QStringLiteral("Random"), QStringLiteral("Ascending"));
    const int visit = f.app->browse()->visit();
    f.app->refreshLibrary();
    require(f.app->browse()->visit() == visit, "a refresh is the same visit");
    const QVariantMap shuffled = f.app->browsePlace();
    f.app->openLibraryById(f.scoped(QStringLiteral("films")));
    require(f.app->browse()->visit() != visit, "opened again it is another");
    require(f.app->browse()->seed() != shuffled.value(QStringLiteral("browseSeed")).toString(), "with another order");
    require(f.app->returnToBrowse(shuffled)
            && f.app->browse()->seed() == shuffled.value(QStringLiteral("browseSeed")).toString(),
        "Back shows the order that was left");
}

// A genre has no ID to say whose it is. It stays with the server of the title
// it was opened from, whatever is opened from another one meanwhile.
void aGenreStaysWithItsAccount()
{
    Fixture f(Fixture::Install::Shared, true, true);
    const auto sources = f.hub->sources();
    const auto other = std::ranges::find_if(sources, [&](Provider *source) { return source->id() != f.account; });
    const auto openOther = [&] {
        const auto id = f.hub->scoped((*other)->id(), QStringLiteral("film"));
        f.app->content()->loadItemDetail(id);
        waitUntil([&] { return f.app->content()->detailItem().id == id && !f.app->content()->detailItemBusy(); },
            "a title of the other server opens");
    };
    auto *browse = f.app->browse();
    const auto settled = [&] { return !browse->loadingMore() && browse->rowCount() > 0; };
    const auto ours = [&] {
        const auto& rows = browse->items()->movies();
        return rows.size() == 20
            && std::ranges::all_of(rows, [&](const MovieItem& row) { return f.hub->accountOf(row.id) == f.account; });
    };
    f.app->openNamedCollection("genre", "Drama", "movies", f.scoped("m2"));
    waitUntil(settled, "the genre shows");
    const QVariantMap genre = f.app->browsePlace();
    openOther();
    int fewest = browse->rowCount();
    QObject::connect(browse->items(), &MovieGridModel::countChanged, f.app.get(),
        [&] { fewest = std::min(fewest, browse->rowCount()); });
    const auto before = f.browses();
    emit f.hub->contentChanged({});
    waitUntil([&] { return f.browses() > before && settled(); }, "the genre is refreshed from its own server");
    require(ours() && fewest == 20, "a refresh keeps the genre's rows, without emptying it first");
    openPlaylist(f);
    openOther();
    require(f.app->returnToBrowse(genre), "Back returns to the genre");
    waitUntil(settled, "the genre shows again");
    require(ours(), "with the titles of its own server");
}

void movieDetailsPrepareOnlyKnownUnmeteredMedia()
{
    QTcpServer origin;
    require(origin.listen(QHostAddress::LocalHost), "the movie server listens");
    const QUrl address(QStringLiteral("http://127.0.0.1:%1").arg(origin.serverPort()));
    Fixture f(Fixture::Install::Private, true, false, address.toString());
    QList<QUrl> wanted;
    QObject::connect(f.hub->playback(), &PlaybackSource::mediaOriginWanted, f.app.get(),
        [&](const QUrl& url, const QString&) { wanted.append(url); });
    const auto open = [&](const QString& id) {
        f.app->content()->loadItemDetail(f.scoped(id));
        waitUntil([&] { return f.app->content()->detailItem().id == f.scoped(id); }, "movie details load");
    };
    open("m0");
    require(wanted.isEmpty(), "a server never used for playback is not guessed");
    f.registry->rememberPlaybackOrigin(f.account, address);
    f.hub->setMetered(true);
    open("m1");
    require(wanted.isEmpty(), "metered browsing opens no media connection");
    f.hub->setMetered(false);
    open("m2");
    require(wanted == QList<QUrl> { address }, "details prepare only the last approved media origin");
}

// The core is still being built when the account goes. It must not connect to
// a server the viewer has just left.
void removedAccountGetsNoEarlyConnection()
{
    QTcpServer origin;
    require(origin.listen(QHostAddress::LocalHost), "the movie server listens");
    const QUrl address(QStringLiteral("http://127.0.0.1:%1").arg(origin.serverPort()));
    Fixture f(Fixture::Install::Private, true, false, address.toString());
    f.registry->rememberPlaybackOrigin(f.account, address);
    // The builds wait for their thread until the test lets them go.
    auto& threads = MpvCore::threads();
    const int limit = threads.maxThreadCount();
    threads.setMaxThreadCount(1);
    QSemaphore gate;
    threads.start([&gate] { gate.acquire(); });
    f.app->content()->loadItemDetail(f.scoped("m1"));
    waitUntil([&] { return f.app->content()->detailItem().id == f.scoped("m1"); }, "movie details load");
    f.registry->removeAccount(f.account);
    require(f.registry->removingAccount(f.account), "the removal is still being saved");
    gate.release();
    threads.setMaxThreadCount(limit);
    turn(1500);
    require(!origin.hasPendingConnections(), "a server the viewer left gets no connection");
}

void movieDetailsPrepareOnlyForThisScreen()
{
    const QUrl address(QStringLiteral("http://127.0.0.1:9"));
    Fixture f(Fixture::Install::Private, true, false, address.toString());
    f.registry->rememberPlaybackOrigin(f.account, address);
    int wanted = 0;
    QObject::connect(f.hub->playback(), &PlaybackSource::mediaOriginWanted, f.app.get(),
        [&](const QUrl&, const QString&) { ++wanted; });
    const auto open = [&](const QString& id) {
        f.app->content()->loadItemDetail(f.scoped(id));
        waitUntil([&] { return f.app->content()->detailItem().id == f.scoped(id); }, "movie details load");
    };
    using WindowSystem = QWindowSystemInterface;
    const auto before = QGuiApplication::applicationState();
    WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationHidden);
    open("m0");
    WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(before);
    require(wanted == 0, "details that arrive in the background prepare nothing");
    RemoteTargetsController remote(f.hub.get(), f.registry.get(), nullptr);
    connectRemote(f, remote);
    open("m1");
    require(wanted == 0, "a film that will play on another device prepares nothing here");
    f.app->attachRemoteTargets(nullptr);
    open("m2");
    require(wanted == 1, "a film for this screen prepares its server");
}

void movieStartUsesPageCredits()
{
    Fixture f;
    MovieGridModel model(nullptr);
    model.setMovies(f.movies(2));
    f.app->content()->loadItemDetail(f.scoped("m1"));
    waitUntil([&] { return f.app->content()->detailItem().id == f.scoped("m1"); }, "the movie details load");
    f.hold("details:m1");
    f.hold("resolve:m1");
    f.app->playFromModel(&model, 1);
    waitUntil([&] { return f.heldCalls("resolve:m1") == 1; }, "the movie is being negotiated");
    require(f.heldCalls("details:m1") == 0, "the page already supplied the credits, even when empty");
    f.app->cancelPendingPlayback();
    f.release("resolve:m1");
}

void playbackAsksOnlyForMissingSegments()
{
    Fixture f;
    f.setMedia(f.enableAudio(), { "m1", "m2" });
    f.hold("segments");
    f.app->playItemId(f.scoped("m1"));
    waitUntil([&] { return f.player->playbackStarted(); }, "the first item starts");
    require(f.heldCalls("segments") == 0, "resolve already supplied the segments, even when empty");
    f.app->playItemId(f.scoped("m2"));
    waitUntil([&] { return f.heldCalls("segments") == 1; }, "a missing segment list is requested");
    f.release("segments");
}

// The server converts a film from the moment it is asked for, and only a stop
// report ends that.
void leavingBeforeThePictureEndsTheConversion()
{
    Fixture f;
    f.setMedia(f.enableAudio(), { "m2", "m3" });
    const auto leave = [&](const QString& id) {
        QMetaObject::Connection opened;
        opened = QObject::connect(f.player.get(), &PlayerController::sessionActiveChanged, f.player.get(), [&] {
            QObject::disconnect(opened);
            QMetaObject::invokeMethod(f.player.get(), &PlayerController::stop, Qt::QueuedConnection);
        });
        f.app->playItemId(f.scoped(id));
        waitUntil([&] { return !opened; }, "the film opens");
        waitUntil([&] { return !f.player->sessionActive(); }, "and is left at once");
        require(!f.player->playbackStarted(), "before its first picture");
        turn(200);
        return f.reports();
    };
    require(leave("m2").isEmpty(), "a plain file that never showed was never played");
    require(leave("m3") == QStringList { "stop" }, "a conversion nobody watches is ended");
}

// An item changed on another device while its details are open.
void itemChangesRefreshOpenDetails()
{
    Fixture f;
    f.app->content()->loadItemDetail(f.scoped(QStringLiteral("m2")));
    waitUntil([&] { return f.app->content()->detailItem().title == QStringLiteral("Movie 2"); }, "the details load");
    QCoro::waitFor(f.hub->call(f.account, QStringLiteral("rename"),
        { { QStringLiteral("id"), QStringLiteral("m2") }, { QStringLiteral("title"), QStringLiteral("Renamed") } }));
    f.changeItems({ QStringLiteral("m2") });
    waitUntil([&] { return f.app->content()->detailItem().title == QStringLiteral("Renamed"); },
        "the open details follow the change");
}

// Pulling Home down fetches it again, though everything on it has loaded.
void pullingHomeDownReloadsIt()
{
    Fixture f;
    const auto reads = [&f] { return f.stats().value(QStringLiteral("reads")).toInt(); };
    auto *home = f.app->home();
    waitUntil([&] { return !home->loading() && reads() > 0; }, "Home loads");
    const int before = reads();
    f.position(100'000'000);
    f.app->goHome();
    turn(300);
    require(reads() == before, "coming back to a loaded Home asks for nothing");
    // A fast reply can end the refresh before the call returns.
    f.hold("libraries");
    f.app->refreshHome();
    require(home->loading(), "the pull is seen to be under way");
    f.release("libraries");
    waitUntil([&] { return !home->loading(); }, "the refresh ends");
    require(reads() > before && home->resumeItems()->rowCount() == 1, "a refresh shows what is new on the server");

    f.position(100'000'000, true);
    f.app->refreshHome();
    waitUntil([&] { return !home->loading(); }, "a refresh that fails ends too");
    require(home->resumeItems()->rowCount() == 1, "and keeps the row it could not replace");
}

// A playlist or a folder belongs to no library, and is refreshed all the same.
void refreshOfflineKeepsTheListing()
{
    Fixture f;
    f.openLibrary();
    f.app->openNamedCollection(
        QStringLiteral("genre"), QStringLiteral("Drama"), QStringLiteral("movies"), f.scoped(QStringLiteral("m2")));
    waitUntil([&] { return !f.app->browse()->loadingMore() && f.app->browse()->rowCount() > 0; }, "the listing shows");
    const int rows = f.app->browse()->rowCount();
    f.position(0, true);
    f.app->refreshLibrary();
    require(f.app->browse()->rowCount() == rows, "the listing stays while it is fetched again");
    waitUntil([&] { return !f.app->browse()->loadingMore(); }, "the refresh fails");
    require(f.app->browse()->rowCount() == rows, "a refresh without a connection keeps what is there");
}

// Back while something is on its way to playing calls it off, whichever step
// it has reached, and leaves a stream that is only changing alone.
void backCallsOffAPendingPlay()
{
    for (const QString step : { QStringLiteral("details:m1"), QStringLiteral("resolve:m1") }) {
        Fixture f;
        f.hold(step);
        require(!f.app->cancelPendingPlayback(), "with nothing pending Back is not taken");
        f.app->playItemId(f.scoped(QStringLiteral("m1")));
        waitUntil([&] { return f.heldCalls(step) == 1; }, "the server is slow to answer");
        if (step.startsWith("resolve"))
            require(f.app->property("busyText").toString() == QStringLiteral("Starting…"), "a short start message");
        require(f.app->cancelPendingPlayback() && !f.busy(), "Back ends the wait");
        f.release(step);
        turn(300);
        require(!f.busy() && !f.player->sessionActive() && f.errorToasts == 0 && !f.toldWhy(),
            "the late answer starts nothing");
    }

    {
        Fixture f;
        const auto call = QStringLiteral("resolve:m1");
        f.app->playItemId(f.scoped("m1"));
        waitUntil([&] { return !f.busy(); }, "the first attempt finishes");
        f.hold(call);
        emit f.player->playbackLoadFailed(
            f.scoped("m1"), 0, QStringLiteral("Unsupported codec"), true, std::nullopt, false);
        waitUntil([&] { return f.heldCalls(call) == 1; }, "a second version is requested");
        require(f.app->property("busyText").toString() == QStringLiteral("Trying another version…")
                && f.app->cancelPendingPlayback(),
            "Cancel works during the second request");
        f.release(call);
        turn(300);
        require(!f.busy() && !f.player->sessionActive() && !f.app->playbackRetrying() && f.retryMessage().isEmpty(),
            "the second answer cannot reopen playback");
    }

    // Between two items, with the player already gone.
    Fixture f;
    MovieGridModel model { nullptr };
    model.setMovies(f.movies(2));
    f.app->playModel(&model, false);
    waitUntil([&] { return f.toldWhy(); }, "the first item ends");
    f.hold(QStringLiteral("resolve:m1"));
    emit f.player->playbackStopped(f.scoped(QStringLiteral("m0")), 600'000'000, true, true, 0, true);
    waitUntil([&] { return f.heldCalls(QStringLiteral("resolve:m1")) == 1; }, "the next item is being resolved");
    require(f.app->cancelPendingPlayback(), "Back is taken between items");
    require(!f.app->property("playbackTransition").toBool() && !f.busy(), "and ends the gap");
    f.release(QStringLiteral("resolve:m1"));
    turn(300);
    require(f.errorToasts == 0 && !f.player->sessionActive(), "the next item does not come after it");
    require(f.queue().size() == 2, "and the queue is still there");

    // What a group plays next opens here on the group's word.
    Fixture g;
    g.app->group()->joinGroup(g.scoped("room"));
    waitUntil([&] { return g.app->group()->enabled(); }, "the fixture joins the group");
    g.app->playQueue()->playNow(g.movies(2), 1, false);
    g.hold(QStringLiteral("resolve:m1"));
    emit g.app->group()->queuePlaybackRequested(0);
    waitUntil([&] { return g.heldCalls(QStringLiteral("resolve:m1")) == 1; }, "the group's next film is resolved");
    require(g.app->cancelPendingPlayback() && !g.busy(), "Back is taken there too");
    g.release(QStringLiteral("resolve:m1"));
    turn(300);
    require(!g.player->sessionActive() && !g.toldWhy(), "nothing plays here");
    // That the group stops waiting for it is GroupPlaybackControllerTest's.
    require(g.app->group()->enabled() && g.queue().size() == 2, "and the member and the queue stay in the group");
}

// The library list and a page of films were asked for before the play, and
// answer while it is still being negotiated. They say nothing about the play.
void otherRepliesLeaveAPendingPlay()
{
    for (const QString reply : { QStringLiteral("libraries"), QStringLiteral("browse") }) {
        Fixture f;
        f.openLibrary();
        f.hold(reply);
        f.hold(QStringLiteral("resolve:m1"));
        if (reply == QStringLiteral("browse"))
            f.app->refreshLibrary();
        else
            f.app->refreshHome();
        waitUntil([&] { return f.heldCalls(reply) == 1; }, "the list is asked for");
        f.app->playItemId(f.scoped(QStringLiteral("m1")));
        waitUntil([&] { return f.heldCalls(QStringLiteral("resolve:m1")) == 1; }, "the film is being negotiated");
        f.release(reply);
        turn(300);
        require(f.busy(), "the list's reply leaves the film's message up");
        require(f.app->cancelPendingPlayback() && !f.busy(), "and Back still calls the film off");
        f.release(QStringLiteral("resolve:m1"));
        turn(300);
        require(!f.player->sessionActive() && f.errorToasts == 0 && !f.toldWhy(), "so it does not start later");
    }
}

// Negotiated is not playing yet: the first bytes of the file can take seconds.
void backCallsOffAPlayUntilItsFirstPicture()
{
    QTcpServer origin;
    require(origin.listen(QHostAddress::LocalHost), "the slow server listens");
    const QString address = QStringLiteral("http://127.0.0.1:%1").arg(origin.serverPort());
    Fixture f(Fixture::Install::Private, true, false, address);
    QFile audio(QUrl(f.enableAudio()).toLocalFile());
    require(audio.open(QIODevice::ReadOnly), "the audio reads");
    const QByteArray body = audio.readAll();
    QList<QPointer<QTcpSocket>> waiting;
    QObject::connect(&origin, &QTcpServer::newConnection, &origin, [&] {
        while (auto *socket = origin.nextPendingConnection())
            waiting.append(socket);
    });
    const auto playSlowly = [&] {
        waiting.clear();
        f.app->playItemId(f.scoped(QStringLiteral("m1")));
        waitUntil([&] { return f.player->sessionActive() && !waiting.isEmpty(); }, "the player waits for the file");
    };
    f.setMedia(address + QStringLiteral("/slow.wav"));

    playSlowly();
    require(f.app->cancelPendingPlayback(), "Back calls off a film whose file has not come");
    require(!f.player->sessionActive() && !f.player->visible(), "and the player goes");
    require(!f.app->cancelPendingPlayback(), "once");

    playSlowly();
    const auto answer = [&](QTcpSocket *socket) {
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: " + QByteArray::number(body.size())
            + "\r\nConnection: close\r\n\r\n" + body);
        socket->disconnectFromHost();
    };
    waitUntil(
        [&] {
            for (auto& socket : waiting) {
                if (socket && socket->bytesAvailable() > 0) {
                    socket->readAll();
                    answer(socket);
                }
            }
            return f.player->fileLoaded() && f.player->sampledPositionSeconds().value_or(0) > 0;
        },
        "the file comes and plays");
    require(!f.app->cancelPendingPlayback() && f.player->sessionActive(), "what plays is no longer on its way");
    f.app->stopPlayback();
}

// A swipe over the picture is about what is on now: the next episode as well,
// but not the film after the player was closed.
void levelsForNowEndWithThePlayer()
{
    Fixture f;
    f.setMedia(f.enableAudio(), { QStringLiteral("m1"), QStringLiteral("m2") });
    f.player->setVolume(70);
    f.player->setMuted(true);
    f.remotePlay({ QStringLiteral("m1"), QStringLiteral("m2") }, QStringLiteral("now"));
    waitUntil([&] { return f.current() == QStringLiteral("m1") && f.player->positionSeconds() > 0; }, "m1 plays");

    // The player answers for each step of a swipe, later than the next one.
    QList<int> heard;
    const auto listening = QObject::connect(
        f.player.get(), &PlayerController::volumeChanged, f.player.get(), [&] { heard.append(f.player->volume()); });
    for (int level = 60; level >= 30; --level) {
        f.player->setLevelsForNow(level, false);
        QThread::msleep(5);
    }
    turn(200);
    QObject::disconnect(listening);
    require(std::is_sorted(heard.crbegin(), heard.crend()) && f.player->volume() == 30 && !f.player->muted(),
        "an answer to an earlier step takes nothing back");

    f.player->seek(f.player->durationSeconds() - 0.5);
    waitUntil([&] { return f.current() == QStringLiteral("m2") && f.player->fileLoaded(); }, "m2 follows by itself");
    turn(200);
    require(f.player->volume() == 30 && !f.player->muted(), "the next one is as loud");
    f.app->stopPlayback();
    waitUntil([&] { return f.player->volume() == 70 && f.player->muted(); }, "closing the player ends it");

    // So does a next one that cannot be played: the player closes then.
    f.remotePlay({ QStringLiteral("m1"), QStringLiteral("m3") }, QStringLiteral("now"));
    waitUntil([&] { return f.current() == QStringLiteral("m1") && f.player->positionSeconds() > 0; }, "m1 plays");
    f.player->setLevelsForNow(30, false);
    f.player->seek(f.player->durationSeconds() - 0.5);
    waitUntil([&] { return !f.player->visible() && f.player->volume() == 70; }, "m3 fails and the player closes");

    // Anything set elsewhere is meant to stay, for the part it sets.
    f.app->playItemId(f.scoped(QStringLiteral("m1")));
    waitUntil([&] { return f.player->fileLoaded() && !f.busy(); }, "m1 plays again");
    f.player->setLevelsForNow(20, false);
    f.player->setVolume(55);
    f.app->stopPlayback();
    waitUntil([&] { return !f.player->sessionActive() && f.player->muted(); }, "the mute comes back");
    turn(100);
    require(f.player->volume() == 55, "the volume somebody chose stays");

    // Also when it is what the swipe had already reached.
    f.app->playItemId(f.scoped(QStringLiteral("m1")));
    waitUntil([&] { return f.player->fileLoaded() && !f.busy(); }, "m1 plays once more");
    f.player->setLevelsForNow(20, false);
    int asked = 0;
    const auto asking
        = QObject::connect(f.player.get(), &PlayerController::volumeRequested, f.player.get(), [&] { ++asked; });
    f.player->setVolume(20);
    QObject::disconnect(asking);
    require(asked == 1, "a swipe still going on hears of it");
    f.app->stopPlayback();
    waitUntil([&] { return !f.player->sessionActive() && f.player->muted(); }, "the mute comes back again");
    turn(100);
    require(f.player->volume() == 20, "and stays");
}

void backLeavesTheCurrentStreamAlone()
{
    Fixture f;
    f.enableAudio();
    f.app->playItemId(f.scoped(QStringLiteral("m1")));
    waitUntil([&] { return f.player->fileLoaded() && !f.app->playbackStarting(); }, "music plays");
    f.setMedia({});
    f.hold(QStringLiteral("resolve:m1"));
    f.app->selectStreamingQuality(1'000'000, 0);
    waitUntil([&] { return f.heldCalls(QStringLiteral("resolve:m1")) == 1; }, "its quality is changing");
    require(!f.app->cancelPendingPlayback() && f.player->sessionActive(), "Back is not about the music's quality");
    f.release(QStringLiteral("resolve:m1"));
    waitUntil([&] { return !f.busy(); }, "the change ends");

    // Something else being looked up behind it is called off; the music is not.
    f.hold(QStringLiteral("details:m2"));
    f.app->playItemId(f.scoped(QStringLiteral("m2")));
    waitUntil([&] { return f.heldCalls(QStringLiteral("details:m2")) == 1; }, "a film is looked up");
    require(f.app->cancelPendingPlayback() && !f.busy() && f.player->sessionActive(), "the music plays on");
    f.release(QStringLiteral("details:m2"));
    turn(300);
    require(f.current() == QStringLiteral("m1") && f.player->sessionActive(), "and stays what is playing");
    f.app->stopPlayback();
}

// A change that carries the item's state needs no fetch; one that does not, or
// that cannot be read, still gets one. An event this build does not know is
// ignored.
void sourceStatesReplaceFetches()
{
    bool received = false;
    Fixture f;
    f.position(100'000'000);
    f.app->home()->refreshPlaybackRows();
    auto *rows = f.app->home()->resumeItems();
    waitUntil([&] { return rows->count() == 1 && !f.app->home()->loading(); }, "resume shelf loaded");
    turn(700);
    const auto reads = [&] { return f.stats().value("reads").toInt(); };
    const auto settled = [&] {
        turn(900);
        return reads();
    };
    const int before = settled();
    f.announce("somethingNewer", { { "itemId", "m1" }, { "userState", QVariantMap { { "played", true } } } });
    require(settled() == before && rows->count() == 1 && rows->get(0).resumeTicks == 100'000'000 && !f.errorToasts,
        "an unknown event changes nothing");

    // The script reply can be ready before its queued event reaches the hub.
    QObject::connect(f.hub.get(), &SourceHub::userStateChanged, [&] { received = true; });
    const auto announcePosition = [&] {
        received = false;
        f.announce("changed",
            { { "itemId", "m1" },
                { "userState", QVariantMap { { "played", false }, { "resumeTicks", "300000000" } } } });
        waitUntil([&] { return received; }, "the hub delivers the announced position");
    };
    announcePosition();
    require(rows->count() == 1 && rows->get(0).resumeTicks == 300'000'000, "the announced position shows at once");
    require(settled() == before && rows->count() == 1 && rows->get(0).resumeTicks == 300'000'000, "and needs no fetch");
    f.announce("changed", { { "itemId", "m1" }, { "userState", QVariantMap { { "played", "yes" } } } });
    waitUntil([&] { return reads() > before && rows->count() == 1 && rows->get(0).resumeTicks == 100'000'000; },
        "a state that cannot be read is an ordinary change");

    // A mark still on its way to the source outranks what it announces.
    f.hold("played:m1");
    f.app->itemState()->setPlayed(f.scoped("m1"), true);
    waitUntil([&] { return f.heldCalls("played:m1") == 1; }, "the viewer's mark is on its way");
    announcePosition();
    require(settled() && rows->count() == 1 && rows->get(0).resumeTicks == 100'000'000,
        "nothing the source announces is applied over an unsaved mark");
    f.position(0);
    f.release("played:m1");
    waitUntil([&] { return !f.app->itemState()->writesPending(); }, "the mark lands");

    // One that adds a row has the rows read, not the item again.
    turn(3000); // Until the mark has settled and its own refresh is over.
    require(!rows->count(), "the watched item is not in Continue Watching");
    const auto asked = f.asked();
    const int settledReads = reads();
    f.position(300'000'000);
    announcePosition();
    waitUntil([&] { return rows->count() == 1 && rows->get(0).resumeTicks == 300'000'000; },
        "an announced position brings the item back");
    require(settled() > settledReads && f.asked() == asked, "without a second question for the item");
}

// The grid on screen is fetched again for a state that decides what it lists or
// in which order, and for no other.
void sourceStatesRefreshTheGridTheyDecide()
{
    Fixture f;
    f.position(100'000'000);
    f.app->home()->refreshPlaybackRows();
    auto *rows = f.app->home()->resumeItems();
    waitUntil([&] { return rows->count() == 1 && !f.app->home()->loading(); }, "resume shelf loaded");
    f.openLibrary();
    turn(700);
    const auto fetches = [&](const QVariantMap& state, bool expected) {
        const auto before = f.browses();
        f.announce("changed", { { "itemId", "m1" }, { "userState", state } });
        if (expected)
            waitUntil([&] { return f.browses() > before; }, "a state the grid depends on fetches it");
        turn(1000);
        return f.browses() - before;
    };
    const QVariantMap partway { { "played", false }, { "resumeTicks", "200000000" } };
    require(fetches(partway, false) == 0, "a new position leaves a grid sorted by name alone");
    require(fetches({ { "favorite", true } }, true) == 1, "a favourite may join or leave the grid");
    const auto before = f.browses();
    f.app->browse()->setSort("DatePlayed", "Descending");
    waitUntil([&] { return f.browses() > before && !f.app->browse()->loadingMore(); }, "the grid is sorted again");
    turn(700);
    require(fetches(partway, true) == 1, "a grid sorted by when things were played follows each play");
    f.app->browse()->setSort("SortName", "Ascending");
}

// However a change to an item gets here, every copy of it the app holds shows it.
void stateReachesEveryCopy()
{
    constexpr qint64 position = 200'000'000;
    Fixture f;
    const QString id = f.scoped("m1");
    auto *home = f.app->home();
    auto *content = f.app->content();
    auto *search = f.app->search();
    auto *queue = f.app->playQueue();
    f.openLibrary();
    waitUntil([&] { return !home->loading() && home->latestLibraryRows().size() == 1; }, "the library's row loads");
    content->loadItemDetail(id);
    content->loadPersonItems(f.scoped("somebody"));
    waitUntil([&] { return !content->detailItemBusy() && content->personItemRows().size() == 1; }, "the details load");

    const MovieItem item = content->detailItem();
    const auto row = [](const QVariant& section) {
        return qobject_cast<MovieGridModel *>(section.toMap().value(QStringLiteral("model")).value<QObject *>());
    };
    std::vector<MovieGridModel *> lists { f.app->browse()->items(), row(home->latestLibraryRows().front()),
        row(content->personItemRows().front()) };
    MovieGridModel anyOther(f.ledger);
    for (auto *list :
        { home->resumeItems(), home->nextUpItems(), content->detailSeasons(), content->detailSeasonOptions(),
            content->detailSimilarItems(), content->detailTrailers(), content->detailExtras(), content->linkedItems(),
            search->movieResults(), search->seriesResults(), search->episodeResults(), search->otherResults(),
            search->suggestions(), f.app->liveTv()->channels(), f.app->liveTv()->onNow(), &anyOther }) {
        list->setMovies({ item });
        lists.push_back(list);
    }
    require(queue->playNow(std::vector { item }, 0), "the item is queued");
    f.app->itemState()->setMenuItem(QVariant::fromValue(item));

    const auto everywhere = [&](const UserState& expected, qsizetype holding) {
        const auto agrees = [&](const MovieItem& copy) {
            return copy.played == expected.played && copy.favorite == expected.favorite
                && copy.resumeTicks == expected.resumeTicks;
        };
        return agrees(content->detailItem()) && agrees(queue->itemAt(0)) && agrees(f.app->itemState()->menuItem())
            && holding == std::count_if(lists.cbegin(), lists.cend(), [&](const MovieGridModel *list) {
                   const auto& rows = list->movies();
                   const auto copy = std::find_if(
                       rows.cbegin(), rows.cend(), [&](const MovieItem& candidate) { return candidate.id == id; });
                   return copy != rows.cend() && agrees(*copy);
               });
    };
    const auto all = std::ssize(lists);
    auto *state = f.app->itemState();
    state->keep(id, { .favorite = true });
    require(everywhere({ .played = false, .favorite = true, .resumeTicks = 0 }, all), "a favourite shows everywhere");
    home->resumeItems()->setMovies({ content->detailItem() });
    state->keep(id, { .resumeTicks = position });
    require(
        everywhere({ .played = false, .favorite = true, .resumeTicks = position }, all), "a position shows everywhere");
    state->keep(id, { .played = true });
    require(everywhere({ .played = true, .favorite = true, .resumeTicks = 0 }, all - 2) && !home->resumeItems()->count()
            && !home->nextUpItems()->count(),
        "a watched item shows it everywhere, and leaves Continue Watching and Next Up");
    state->keep(id, { .resumeTicks = position });
    require(everywhere({ .played = true, .favorite = true, .resumeTicks = position }, all - 2),
        "beginning a watched item again leaves it watched everywhere");
    emit f.hub->userStateChanged(id, { .played = false, .resumeTicks = 2 * position });
    require(everywhere({ .played = false, .favorite = true, .resumeTicks = 2 * position }, all - 2),
        "marked unwatched elsewhere and begun again, it shows both");

    // Then another device has its say, of this item and one that only the grid shows.
    f.set("m1", { { "played", false }, { "favorite", false }, { "resumeTicks", "150000000" } });
    auto before = f.asked().size();
    f.changeItems({ "m1", "m2", "m1" });
    const UserState changed { .played = false, .favorite = false, .resumeTicks = 150'000'000 };
    waitUntil([&] { return everywhere(changed, all - 1); }, "a change made elsewhere shows everywhere");
    require(f.asked().mid(before) == QStringList { "m1,m2" }, "one question covers the burst and every copy");

    state->setFavorite(id, true);
    waitUntil([&] { return !state->writesPending(); }, "the source accepts a heart");
    before = f.asked().size();
    f.changeItems({ "m1" });
    turn(1000);
    require(f.asked().size() == before, "nothing is asked of an item whose own change still settles");
    f.set("m1", { { "favorite", true }, { "resumeTicks", "250000000" } });
    waitUntil([&] { return everywhere({ .played = false, .favorite = true, .resumeTicks = 250'000'000 }, all - 1); },
        "that waits until it has");

    // The library's first page is kept for its return.
    f.app->goHome();
    f.app->browse()->setShowing(false);
    turn(1000);
    f.set("m1", { { "played", true }, { "favorite", false }, { "resumeTicks", "0" } });
    f.changeItems({ "m1" });
    waitUntil([&] { return f.app->browse()->items()->movieAt(1).played; }, "a change arrives away from the library");
    f.hold("items:m1");
    require(f.app->openLibraryById(f.app->libraries()->libraryAt(0).id), "the library opens again");
    const MovieItem kept = f.app->browse()->items()->movieAt(1);
    require(kept.id == id && kept.played && !kept.favorite, "its kept page shows the change from the start");
}

// After a while away anything may have changed. What is asked for then has a
// limit, begins with the short lists and leaves out those that are fetched
// again anyway.
void largeChangesAreBounded()
{
    Fixture f;
    f.openLibrary();
    MovieGridModel wall(f.ledger);
    std::vector<MovieItem> many(500);
    for (size_t i = 0; i < many.size(); ++i)
        many[i].id = f.scoped(QStringLiteral("x%1").arg(i));
    wall.setMovies(many);
    MovieGridModel shelf(f.ledger);
    shelf.setMovies(f.movies(2));
    f.set("m2", { { "played", true } });
    const auto before = f.asked().size();
    const auto ids = [&] { return f.asked().mid(before).join(',').split(',', Qt::SkipEmptyParts); };
    f.announce("userStateStale");
    waitUntil([&] { return !ids().isEmpty(); }, "a stale account is asked for its items");
    turn(1500);
    const QStringList first = ids();
    require(first.size() == 200 && QSet(first.cbegin(), first.cend()).size() == 200, "a limited number of them, once");
    require(first.contains("m0") && first.contains("m1"), "with the short list among them");
    require(!first.contains("m2") && f.app->browse()->items()->movieAt(2).played, "the grid was fetched again instead");
}

// What was done here stays with the account it was done in, until that
// account's own source has answered for the item.
void keptStateStaysWithItsAccount()
{
    Fixture f(Fixture::Install::Private, true, true);
    const QString id = f.scoped("m1");
    const MovieItem movie = f.movies(2).back();
    f.app->itemState()->setFavorite(id, true);
    waitUntil([&] { return !f.app->itemState()->writesPending(); }, "the source accepts the heart");
    // Its lists never say so.
    const auto shows = [&] { return QCoro::waitFor(f.hub->fetchItemDetails(id)).favorite; };
    require(shows(), "an accepted heart outranks the source's lists");

    int removed = 0;
    QObject::connect(f.registry.get(), &ProviderRegistry::accountRemoved, [&] { ++removed; });
    for (Provider *source : f.hub->sources())
        if (source->id() != f.account)
            f.registry->removeAccount(source->id());
    require(shows(), "staging another account's removal leaves this one's heart");
    waitUntil([&] { return removed == 1; }, "the other account is removed");
    require(shows(), "and so does its end");

    turn(2200); // Until its own write is trusted.
    f.package.files["logic/provider.mjs"]
        .replace("let expired = false", "let expired = true")
        .replace("if (expired) throw new Error('http_401')", "if (expired) throw new Error('offline')");
    f.update();
    turn(900);
    require(shows(), "a source that restarts and does not answer changes nothing");

    f.app->itemState()->setMenuItem(QVariant::fromValue(movie));
    f.app->liveTv()->onNow()->setMovies({ movie });
    // Home keeps a row like this even when no source lists it.
    auto *resume = f.app->home()->resumeItems();
    f.app->home()->upsertResumeItem(movie, 200'000'000);
    f.app->itemState()->keep(id, { .resumeTicks = 200'000'000 });
    require(resume->count() == 1, "the first viewer has begun the film");
    const auto second = f.registry->finishSetup({},
        { { "module", f.package.manifest.id }, { "account", "b" }, { "group", "a" }, { "label", "b" },
            { "configuration", QVariantMap {} } });
    waitUntil([&] { return f.registry->sourceRunning(second); }, "another viewer signs in and takes over");
    f.app->home()->refreshPlaybackRows();
    turn(200);
    require(f.app->itemState()->menuItem().id.isEmpty() && !f.app->liveTv()->onNow()->count() && !resume->count(),
        "who sees nothing of the first");
    f.registry->useAccount(f.account);
    waitUntil([&] { return f.registry->sourceRunning(f.account) && shows(); }, "which is there on the first's return");

    QCoro::waitFor(f.hub->call(f.account, "expire", { { "enabled", false } }));
    f.app->itemState()->refreshFromSource();
    waitUntil([&] { return !shows(); }, "the source's first answer for the item counts");
}

// One change made on another device, answered once: every page shows it.
void firstAnswerCountsEverywhere()
{
    Fixture f;
    const QString id = f.scoped("m1");
    f.set("m1", { { "favorite", true }, { "resumeTicks", "100000000" } });
    f.app->home()->refreshPlaybackRows();
    f.openLibrary();
    auto *rows = f.app->home()->resumeItems();
    const auto grid = [&] { return f.app->browse()->items()->movieAt(1); };
    waitUntil([&] { return rows->count() == 1 && !f.app->home()->loading(); }, "resume shelf loaded");
    require(grid().id == id && grid().favorite && rows->get(0).favorite, "the item starts as a favourite");
    f.app->itemState()->setFavorite(id, false);
    waitUntil([&] { return !f.app->itemState()->writesPending(); }, "the heart is removed here");
    require(!grid().favorite && !rows->get(0).favorite, "and nowhere left");
    turn(2200); // Until its own write is trusted.

    f.set("m1", { { "favorite", true }, { "resumeTicks", "300000000" } });
    f.changeItems({ "m1" });
    waitUntil([&] { return rows->get(0).resumeTicks == 300'000'000 && grid().resumeTicks == 300'000'000; },
        "progress made elsewhere arrives");
    require(rows->get(0).favorite && grid().favorite, "together with the heart put back there");
}

// An answer asked for before a change arrives with it.
void answersCarryLaterChanges()
{
    Fixture f(Fixture::Install::Private, true, true);
    const auto other = [&] {
        for (Provider *source : f.hub->sources())
            if (source->id() != f.account)
                return source->id();
        return QString();
    }();
    const QStringList ids { f.scoped("m1"), SourceHub::scoped(other, "quick") };
    f.hold("items:m1");
    auto answer = f.hub->fetchItemsByIds(ids);
    waitUntil([&] { return f.heldCalls("items:m1") == 1; }, "one account keeps the other waiting");
    turn(100);
    for (const QString& id : ids) {
        f.app->itemState()->keep(id, { .favorite = true });
        f.app->itemState()->keep(id, { .played = true });
    }
    f.release("items:m1");
    const auto items = QCoro::waitFor(std::move(answer));
    require(
        items.size() == 2 && std::ranges::all_of(items, [](const auto& item) { return item.played && item.favorite; }),
        "every item carries what was done while the answer was on its way");
}

// A source announces a change while a page waits for an answer it was asked for
// before that, and answers with the older state.
void olderAnswersGetWhatWasAnnounced()
{
    Fixture f;
    auto *home = f.app->home();
    auto *content = f.app->content();
    auto *browse = f.app->browse();
    auto *search = f.app->search();
    waitUntil([&] { return !home->loading() && home->latestLibraryRows().size() == 1; }, "Home loads");
    const auto firstRow = [](const QVariantList& rows) {
        const auto *model
            = qobject_cast<MovieGridModel *>(rows.value(0).toMap().value(QStringLiteral("model")).value<QObject *>());
        return model && model->count() ? model->movieAt(0) : MovieItem();
    };
    const auto inList
        = [](const MovieGridModel *model, int row) { return row < model->count() ? model->movieAt(row) : MovieItem(); };
    struct Page {
        const char *name;
        QString call;
        QString item;
        std::function<void()> open;
        std::function<bool()> loading;
        std::function<MovieItem()> shown;
    };
    const std::vector<Page> pages {
        { "details", "details", "m2", [&] { content->loadItemDetail(f.scoped("m2")); },
            [&] { return content->detailItemBusy(); }, [&] { return content->detailItem(); } },
        { "a person", "person", "m1", [&] { content->loadPersonItems(f.scoped("somebody")); },
            [&] { return content->personItemsBusy(); }, [&] { return firstRow(content->personItemRows()); } },
        { "Home's library row", "latest", "m1", [&] { emit f.hub->contentChanged({}); },
            [&] { return home->loading(); }, [&] { return firstRow(home->latestLibraryRows()); } },
        { "a grid", "browse", "m3",
            [&, visit = 0]() mutable {
                f.app->openNamedCollection("genre", QStringLiteral("Drama %1").arg(++visit), "movies", f.scoped("m2"));
            },
            [&] { return browse->loadingMore(); }, [&] { return inList(browse->items(), 3); } },
        { "search", "search", "m4", [&] { search->search("Movie 4"); }, [&] { return search->busy(); },
            [&] { return inList(search->movieResults(), 0); } },
        { "Live TV", "channels", "ch1", [&] { f.app->liveTv()->refresh(); }, [&] { return f.app->liveTv()->loading(); },
            [&] { return inList(f.app->liveTv()->channels(), 0); } },
    };
    const auto asked = [&](const Page& page, const char *change, const QVariantMap& state) {
        f.hold(page.call);
        page.open();
        waitUntil([&] { return f.heldCalls(page.call) > 0; }, page.name);
        f.set(page.item, state);
        f.announceState(page.item, state);
        f.release(page.call);
        waitUntil([&] { return !page.loading(); }, page.name);
        const MovieItem shown = page.shown();
        const std::string rule = std::string(page.name) + change;
        require(shown.id == f.scoped(page.item) && shown.played == state.value("played").toBool()
                && shown.favorite == state.value("favorite").toBool(),
            rule.c_str());
    };
    for (const Page& page : pages) {
        asked(page, " shows a mark announced meanwhile", { { "played", true }, { "favorite", true } });
        asked(page, " shows it taken back", { { "played", false }, { "favorite", false } });
    }
}

// Told only that an item changed, the app has to ask, also when no page has the
// item yet.
void searchShowsWhatChangedMeanwhile()
{
    Fixture f;
    f.hold("search");
    f.app->search()->search("Movie 5");
    waitUntil([&] { return f.heldCalls("search") > 0; }, "a search is on its way");
    f.set("m5", { { "played", true } });
    f.changeItems({ "m5" });
    waitUntil([&] { return f.asked().contains("m5"); }, "an item that no page has yet is asked for");
    f.release("search");
    const auto *results = f.app->search()->movieResults();
    waitUntil([&] { return results->count() == 1 && results->movieAt(0).played; },
        "a result shows what changed while it was on its way");
}

void searchGridFollowsAccounts()
{
    Fixture f(Fixture::Install::Private, true, true);
    waitUntil([&] { return f.app->libraries()->rowCount() == 2; }, "both libraries have opened");
    QCoro::waitFor(f.hub->call(f.account, "expire", { { "enabled", true } }));
    f.app->openSearchKind("Movie 5", "movies", "Movies");
    auto *grid = f.app->browse();
    waitUntil([&] { return !grid->loadingMore() && grid->rowCount() == 1 && grid->gridSearch()->needsSignIn(); },
        "See all offers sign-in beside the other account's film");
    const auto renewed = f.registry->finishSetup(
        {}, { { "module", f.package.manifest.id }, { "account", "a" }, { "group", "a" }, { "label", "a" } });
    require(renewed == f.account, "signing in again keeps the account");
    waitUntil([&] { return !grid->loadingMore() && grid->rowCount() == 2 && grid->gridSearch()->warning().isEmpty(); },
        "See all refreshes when sign-in succeeds");
    f.registry->removeAccount(f.account);
    waitUntil(
        [&] { return !grid->loadingMore() && grid->rowCount() == 1; }, "the removed account's film leaves See all");
    require(grid->items()->get(0).title != "Movie 5" && grid->gridSearch()->warning().isEmpty(),
        "the remaining account's movie stays without a warning");
}

// The next launch begins with what Home saved.
void homeSavesWhatWasAnnounced()
{
    Fixture f;
    auto *home = f.app->home();
    waitUntil([&] { return !home->loading() && home->latestLibraryRows().size() == 1; }, "Home loads");
    f.hold("latest");
    f.hold("nextUp");
    emit f.hub->contentChanged({});
    waitUntil([&] { return f.heldCalls("latest") && f.heldCalls("nextUp"); }, "its shelves are on their way");
    f.release("latest"); // Home waits for the other one with it.
    f.announceState("m1", { { "played", true } });
    f.release("nextUp");
    waitUntil([&] { return !home->loading(); }, "they arrive");
    const auto saved = QCoro::waitFor(
        f.database.loadHomePayloadAsync(f.hub->homeScopeKey({}), HomeModelController::kHomePayloadSchemaVersion));
    const auto row = saved.value("latestRows").toArray().at(0).toObject().value("items").toArray();
    require(row.size() == 1 && row.at(0).toObject().value("played").toBool(), "Home is saved as it is shown");
}

// The rows of a long library come in parts, as they are scrolled to.
void laterRowsGetWhatWasAnnounced()
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 1500 } }));
    f.openLibrary();
    auto *browse = f.app->browse();
    waitUntil([&] { return browse->items()->isLoaded(1499); }, "the far end is fetched for the letters");
    int refreshes = 0;
    QObject::connect(browse, &BrowseSessionController::refreshRequested, browse, [&] { ++refreshes; });
    const auto before = f.browses();
    f.hold("browse");
    browse->prefetchVisibleRange(610, 640);
    waitUntil([&] { return f.heldCalls("browse") == 3; }, "rows further down are on their way, and their neighbours");
    const QVariantMap mark { { "played", true }, { "favorite", true } };
    f.set("m622", mark);
    f.announceState("m622", mark);
    waitUntil([&] { return f.heldCalls("browse") == 4; }, "a mark has the first page fetched again");
    for (const int wanted : { 2, 3 }) {
        f.announceState("m1", { { "favorite", wanted == 2 } });
        waitUntil([&] { return refreshes == wanted; }, "and so do the next ones");
    }
    require(f.heldCalls("browse") == 4, "which wait for that page instead of beginning anew");
    f.release("browse");
    waitUntil([&] { return browse->items()->isLoaded(622); }, "the rows arrive");
    const MovieItem shown = browse->items()->movieAt(622);
    require(
        shown.id == f.scoped("m622") && shown.played && shown.favorite, "with the mark that was announced meanwhile");
    waitUntil([&] { return refreshes == 4 && !browse->loadingMore(); }, "one refresh follows for all the others");
    require(f.browses() == before + 5, "and nothing was asked for twice");

    // Too many to ask about one by one, and nothing said of what they are now.
    QStringList changed;
    for (int i = 900; i < 1200; ++i)
        changed.append(QStringLiteral("m%1").arg(i));
    f.hold("browse");
    browse->prefetchVisibleRange(1010, 1040);
    waitUntil([&] { return f.heldCalls("browse") == 3; }, "more rows are on their way");
    for (const QString& id : std::as_const(changed))
        f.set(id, { { "played", true } });
    f.changeItems(changed);
    f.release("browse");
    waitUntil(
        [&] {
            for (int row = 900; row < 1200; ++row)
                if (!browse->items()->movieAt(row).played)
                    return false;
            return true;
        },
        "rows that were on their way show a change nobody described");

    // A source started anew under the same account has as many rows as before.
    f.set("m1020", { { "title", "On screen" } });
    f.hold("browse");
    browse->prefetchVisibleRange(1310, 1340);
    waitUntil([&] { return f.heldCalls("browse") > 0; }, "the old source is asked for more");
    f.set("m1320", { { "title", "On its way" } });
    emit f.hub->contentChanged({});
    f.release("browse");
    waitUntil([&] { return browse->items()->movieAt(1320).title == "On its way"; },
        "what the old source still answers is asked for again");
    browse->prefetchVisibleRange(1010, 1040);
    waitUntil([&] { return browse->items()->movieAt(1020).title == "On screen"; },
        "and so are the rows it had answered, once they are looked at");
}

// The shelves of Home land together, so one waits for another.
void continueWatchingWaitsWithWhatWasAnnounced()
{
    Fixture f;
    f.position(100'000'000);
    auto *home = f.app->home();
    auto *rows = home->resumeItems();
    home->refreshPlaybackRows();
    waitUntil([&] { return rows->count() == 1 && !home->loading(); }, "Continue Watching loads");
    // Each answer brings a film more, which tells that it has arrived.
    f.set("m2", { { "resumeTicks", "100000000" } });
    f.hold("nextUp");
    home->refreshPlaybackRows();
    waitUntil([&] { return f.heldCalls("nextUp") > 0; }, "the other shelf keeps it waiting");
    f.announceState("m1", { { "played", false }, { "resumeTicks", "300000000" } });
    require(rows->get(0).resumeTicks == 300'000'000, "the announced position shows at once");
    f.release("nextUp");
    waitUntil([&] { return rows->count() == 2; }, "the older answer arrives");
    require(rows->get(0).resumeTicks == 300'000'000, "and leaves it");
    f.set("m3", { { "resumeTicks", "100000000" } });
    f.hold("nextUp");
    home->refreshPlaybackRows();
    waitUntil([&] { return f.heldCalls("nextUp") > 0; }, "it waits once more");
    f.announceState("m1", { { "played", true }, { "resumeTicks", "0" } });
    f.release("nextUp");
    const auto lists = [&](const char *id) {
        return std::ranges::any_of(rows->movies(), [&](const MovieItem& item) { return item.id == f.scoped(id); });
    };
    waitUntil([&] { return lists("m3"); }, "the next one arrives");
    require(!lists("m1"), "nor does one bring back what was watched to the end meanwhile");
}

// What a source answers to a report reaches the cards like anything else it
// says: not over a change of the viewer's own that it does not have yet.
void reportAnswersReachTheCards()
{
    Fixture f;
    f.position(100'000'000);
    f.app->home()->refreshPlaybackRows();
    auto *rows = f.app->home()->resumeItems();
    waitUntil([&] { return rows->count() == 1 && !f.app->home()->loading(); }, "resume shelf loaded");
    turn(700);
    f.app->playQueue()->playNow(f.movies(2), 1);
    // From here on its list cannot be read, so only an answer moves the card.
    f.position(100'000'000, true);
    f.play();
    const auto state = [](const QVariantMap& fields) { return QVariantMap { { "userState", fields } }; };
    f.answerReports({ { "progress", state({ { "favorite", true } }) } });
    f.player->setPaused(true);
    waitUntil([&] { return rows->get(0).favorite; }, "an answer reaches the card");

    f.hold("favorite:m1");
    f.app->itemState()->setFavorite(f.scoped("m1"), true);
    waitUntil([&] { return f.heldCalls("favorite:m1") == 1; }, "the viewer's mark is on its way");
    f.answerReports({ { "progress", state({ { "favorite", false } }) } });
    const auto answered = f.reports().count("progress");
    f.player->setPaused(false);
    waitUntil([&] { return f.reports().count("progress") > answered; }, "the next report is answered");
    turn(100);
    require(rows->get(0).favorite, "but not over a mark the source does not have yet");
    f.release("favorite:m1");
    waitUntil([&] { return !f.app->itemState()->writesPending(); }, "the mark lands");
    turn(2200); // Its own echo is not trusted before this.

    f.hold("progress:m1");
    f.hold("stop:m1");
    f.answerReports({ { "progress", state({ { "resumeTicks", "50000000" } }) },
        { "stop", state({ { "resumeTicks", "330000000" } }) } });
    f.player->setPaused(true);
    waitUntil([&] { return f.heldCalls("progress:m1") == 1; }, "a report is on its way");
    f.player->stop();
    waitUntil([&] { return !f.player->sessionActive(); }, "the viewer stops");
    const qint64 stoppedAt = rows->get(0).resumeTicks;
    f.release("progress:m1");
    waitUntil([&] { return f.heldCalls("stop:m1") == 1; }, "the stop follows it");
    require(stoppedAt > 50'000'000 && rows->get(0).resumeTicks == stoppedAt,
        "an answer from before the stop does not move the card back");
    f.release("stop:m1");
    waitUntil([&] { return rows->get(0).resumeTicks == 330'000'000; }, "the stop's own answer does");
}

// However often a source says it may have missed changes, its lists are read
// at once and then at most every few seconds.
void refreshAfterSleep()
{
    for (const auto elapsed : { 30'000, 3'600'000 }) {
        Fixture f;
        f.position(100'000'000);
        f.app->home()->refreshPlaybackRows();
        auto *rows = f.app->home()->resumeItems();
        waitUntil([&] { return rows->count() == 1 && !f.app->home()->loading(); }, "resume shelf loaded");
        f.position(200'000'000);
        int wakes = 0;
        QObject::connect(f.app.get(), &AppController::woke, f.app.get(), [&] { ++wakes; });
        AppControllerTestAccess::wake(*f.app, elapsed);
        require(wakes == 1, "one wake is reported even with the window still active");
        waitUntil([&] { return rows->count() == 1 && rows->get(0).resumeTicks == 200'000'000; },
            "a gap refreshes the still active window");
    }
}

// Home is read as a whole after a sleep, a reconnect and a long absence, once
// for all accounts, and stays on screen meanwhile. A short one changes nothing.
void homeIsReadAgainAfterAnAbsence()
{
    Fixture f;
    const QString second = f.addServer();
    auto *home = f.app->home();
    const auto listings = [&] {
        return f.stats().value("listings").toInt()
            + QCoro::waitFor(f.hub->call(second, "stats")).value("listings").toInt();
    };
    waitUntil(
        [&] { return !home->loading() && home->libraries()->rowCount() == 2 && home->latestLibraryRows().size() == 2; },
        "both servers are on Home");
    turn(700);
    int emptied = 0;
    QObject::connect(home, &HomeModelController::latestLibraryRowsChanged, home,
        [&] { emptied += home->latestLibraryRows().size() != 2 || home->libraries()->rowCount() != 2; });
    int before = listings();
    const auto readOnce = [&](const char *when) {
        waitUntil([&] { return listings() == before + 2 && !home->loading(); }, when);
        turn(2500);
        require(listings() == before + 2, "and each server is asked once");
        before = listings();
    };
    using WindowSystem = QWindowSystemInterface;
    const auto comeBack = [] {
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationInactive);
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
    };

    f.app->goHome();
    comeBack();
    turn(500);
    require(listings() == before, "a short switch to another app asks for nothing");
    f.announce("userStateStale");
    turn(2500);
    require(listings() == before, "nor does a reconnect right after a reading");

    AppControllerTestAccess::ageHome(*f.app, 11 * 60'000);
    f.app->goHome();
    readOnce("a visit to Home after a long time reads it again");
    AppControllerTestAccess::ageHome(*f.app, 11 * 60'000);
    comeBack();
    readOnce("so does a return to the window");
    AppControllerTestAccess::ageHome(*f.app, 2 * 60'000);
    f.announce("userStateStale");
    QCoro::waitFor(f.hub->call(second, "announce", { { "type", "userStateStale" }, { "payload", QVariantMap {} } }));
    readOnce("a reconnect of both servers is one reading");
    AppControllerTestAccess::wake(*f.app, 3'600'000);
    readOnce("and so is a wake");
    require(emptied == 0, "nothing on screen goes away for it");
}

// A source without a library has answered too, as the downloads mostly do.
void sourceWithoutLibrariesDoesNotKeepHomeOld()
{
    Fixture f;
    const QString empty = f.addServer();
    QCoro::waitFor(f.hub->call(empty, "setListing", { { "state", "empty" } }));
    auto *home = f.app->home();
    turn(700);
    f.app->refreshHome();
    waitUntil([&] { return !home->loading() && f.app->libraryRetries() == 0 && home->libraries()->rowCount() == 1; },
        "one of two sources has a library");
    turn(700);
    const auto listings = [&] { return f.stats().value("listings").toInt(); };
    int before = listings();
    f.announce("userStateStale");
    f.app->goHome();
    turn(500);
    require(listings() == before, "a visit to Home soon after asks for no libraries");
    require(AppControllerTestAccess::homeDueIn(*f.app) > 10'000,
        "and leaves the reading that waits for the end of the minute");
    AppControllerTestAccess::homeIsDue(*f.app);
    waitUntil([&] { return listings() == before + 1 && !home->loading(); }, "which then comes");
    turn(3000); // The items that the reconnect left open.

    before = listings();
    const int rows = f.stats().value("reads").toInt();
    AppControllerTestAccess::ageHome(*f.app, 11 * 60'000);
    f.app->goHome();
    waitUntil([&] { return listings() == before + 1 && f.stats().value("reads").toInt() == rows + 1; },
        "a visit after a long time reads the rows as well");
}

// Three servers that come back together cost one reading of Home.
void reconnectsShareOneReading()
{
    Fixture f;
    const QStringList servers { f.account, f.addServer("b"), f.addServer("c") };
    auto *home = f.app->home();
    waitUntil([&] { return !home->loading() && home->latestLibraryRows().size() == 3; }, "three servers are on Home");
    turn(1000);
    const auto calls = [&] {
        int total = 0;
        for (const QString& server : servers)
            total += f.stat(server, "homeCalls").toInt();
        return total;
    };
    const auto cost = [&](int before) {
        waitUntil([&] { return calls() >= before + 12 && !home->loading(); }, "Home is read again");
        turn(6500);
        return calls() - before;
    };
    AppControllerTestAccess::ageHome(*f.app, 2 * 60'000);
    int before = calls();
    for (const QString& server : servers)
        QCoro::waitFor(
            f.hub->call(server, "announce", { { "type", "userStateStale" }, { "payload", QVariantMap {} } }));
    const int reconnected = cost(before);
    before = calls();
    AppControllerTestAccess::wake(*f.app, 3'600'000);
    const int woken = cost(before);
    turn(5000);
    before = calls();
    AppControllerTestAccess::wake(*f.app, 3'600'000);
    for (const QString& server : servers)
        QCoro::waitFor(
            f.hub->call(server, "announce", { { "type", "userStateStale" }, { "payload", QVariantMap {} } }));
    const int both = cost(before);
    qInfo() << "home calls: reconnect" << reconnected << "wake" << woken << "both" << both;
    require(reconnected == 12, "a listing, two feeds and the latest titles of each server");
    require(woken == 12, "and no more after a sleep");
    require(both == 12, "nor when the servers reconnect as it ends");
}

// Home is read neither behind a film nor while the next one starts.
void homeWaitsForTheFilm()
{
    Fixture f;
    f.setMedia(f.enableAudio(), { "m0", "m1" });
    auto *home = f.app->home();
    waitUntil([&] { return !home->loading() && home->latestLibraryRows().size() == 1; }, "Home is read");
    turn(700);
    auto items = f.movies(2);
    for (auto& item : items)
        item.itemType = "Audio";
    f.app->playQueue()->playNow(items, 0);
    f.app->playQueueItem(0);
    waitUntil([&] { return f.player->playbackStarted(); }, "the first item starts");
    const auto listings = [&] { return f.stats().value("listings").toInt(); };
    const auto calls = [&] { return f.stats().value("homeCalls").toInt(); };
    const int before = listings();
    f.app->refreshHome();
    waitUntil([&] { return listings() == before + 1 && !home->loading(); }, "Home can be read by hand");
    AppControllerTestAccess::wake(*f.app, 3'600'000);
    AppControllerTestAccess::homeIsDue(*f.app);
    turn(500);
    const int read = calls();
    require(f.player->visible() && listings() == before + 1, "nothing is read behind a film");
    f.hold("resolve:m1");
    f.player->seek(59.5);
    waitUntil([&] { return f.heldCalls("resolve:m1") == 1 && !f.player->visible(); }, "the next one is asked for");
    turn(2000); // Long enough for the items that changed meanwhile.
    AppControllerTestAccess::homeIsDue(*f.app);
    turn(100);
    require(calls() == read && AppControllerTestAccess::homeDueIn(*f.app) < 0, "nor is anything while it starts");
    f.release("resolve:m1");
    waitUntil([&] { return f.player->playbackStarted(); }, "the next one starts");
    f.app->stopPlayback();
    waitUntil([&] { return !f.player->visible(); }, "the player closes");
    const int due = AppControllerTestAccess::homeDueIn(*f.app);
    require(due >= 0 && due <= 5000, "then Home is due");
    waitUntil([&] { return listings() == before + 2 && !home->loading(); }, "Home is read once nothing plays");
    turn(1500);
    qInfo() << "home calls: after films" << calls() - read;
    require(calls() == read + 4, "its rows with it, and not a second time");
}

// One slow server holds back only its own part of Home.
void lateServerDoesNotHoldHomeUp()
{
    Fixture f;
    const QString second = f.addServer();
    auto *home = f.app->home();
    auto *resume = home->resumeItems();
    const auto on = [&](const QString& account, const QString& call, const QVariantMap& arguments) {
        QCoro::waitFor(f.hub->call(account, call, arguments));
    };
    const auto position = [&](const QString& account, qint64 ticks, bool offline = false) {
        on(account, "position", { { "id", "m1" }, { "ticks", ticks }, { "offline", offline } });
    };
    const auto shown = [&](const QString& account) -> qint64 {
        for (const MovieItem& item : resume->movies()) {
            if (item.id == f.hub->scoped(account, "m1"))
                return item.resumeTicks;
        }
        return 0;
    };
    const auto order = [&] {
        QStringList ids;
        for (const MovieItem& item : resume->movies())
            ids.append(item.id);
        for (const QVariant& row : home->latestLibraryRows())
            ids.append(row.toMap().value("libraryId").toString());
        for (int row = 0; row < home->libraries()->rowCount(); ++row)
            ids.append(home->libraries()->get(row).value("libraryId").toString());
        return ids;
    };
    const auto saved = [&] {
        return QCoro::waitFor(
            f.database.loadHomePayloadAsync(f.hub->homeScopeKey({}), HomeModelController::kHomePayloadSchemaVersion))
            .value("resumeItems")
            .toArray();
    };
    turn(700); // Both servers have joined.
    position(f.account, 100'000'000);
    position(second, 100'000'000);
    f.app->refreshHome();
    waitUntil([&] { return !home->loading() && shown(f.account) && shown(second); }, "both servers are on Home");
    const QStringList before = order();
    require(before.size() == 6 && saved().size() == 2, "with a film, a library and its latest titles each");

    const QStringList calls { "libraries", "resume", "nextUp", "latest" };
    for (const QString& call : calls)
        f.hold(call);
    position(f.account, 300'000'000);
    position(second, 200'000'000);
    f.app->refreshHome();
    waitUntil([&] { return shown(second) == 200'000'000; }, "the healthy server's rows are there without the late one");
    require(home->loading() && f.heldCalls("libraries") == 1, "which has yet to answer");
    require(order() == before && shown(f.account) == 100'000'000, "and keeps what it had, in its place");
    home->refreshPlaybackRows();
    turn(2000);
    require(saved().size() == 2, "the saved Home still has the late server's rows");
    for (const QString& call : calls)
        f.release(call);
    waitUntil([&] { return !home->loading() && shown(f.account) == 300'000'000; }, "the late server's answer is added");
    require(order() == before, "in the usual order");
    waitUntil(
        [&] {
            const auto items = saved();
            return items.size() == 2 && std::all_of(items.cbegin(), items.cend(), [](const QJsonValue& item) {
                return item.toObject().value("resumeTicks").toVariant().toLongLong() > 100'000'000;
            });
        },
        "and the whole of Home is saved");

    // Away for a while, and back with other rows but the same libraries.
    on(f.account, "setListing", { { "state", "failed" } });
    position(f.account, 300'000'000, true);
    f.app->refreshHome();
    waitUntil([&] { return !home->loading(); }, "Home is read without a server that is down");
    require(order() == before, "whose rows stay");
    position(f.account, 400'000'000);
    on(f.account, "setListing", { { "state", "full" } });
    waitUntil([&] { return shown(f.account) == 400'000'000; }, "its new rows come when it is back");
}

void staleSourcesAreReadOnceABurst()
{
    Fixture f;
    f.position(100'000'000);
    f.app->home()->refreshPlaybackRows();
    auto *rows = f.app->home()->resumeItems();
    waitUntil([&] { return rows->count() == 1 && !f.app->home()->loading(); }, "resume shelf loaded");
    turn(700);
    const auto reads = [&] { return f.stats().value("reads").toInt(); };
    const int before = reads();
    f.position(200'000'000);
    f.announce("userStateStale");
    waitUntil(
        [&] { return rows->count() == 1 && rows->get(0).resumeTicks == 200'000'000; }, "a stale account is read again");
    const int first = reads();
    for (int i = 0; i < 5; ++i)
        f.announce("userStateStale");
    turn(1500);
    require(first > before && reads() == first, "a burst waits");
    waitUntil([&] { return reads() > first; }, "and is read once afterwards");
    const int second = reads();
    turn(1500);
    require(reads() == second, "one read answers the whole burst");
}

void transferRepeatedTitle()
{
    Fixture f;
    f.enableAudio();
    const auto items = f.movies(2);
    auto *queue = f.app->playQueue();
    require(queue->playNow({ items[1], items[0], items[1] }, 2), "the same song is queued twice");
    f.app->playQueueItem(2);
    waitUntil([&] { return f.player->playbackStarted(); }, "the second occurrence plays");
    RemoteTargetsController remote(f.hub.get(), f.registry.get(), nullptr);
    connectRemote(f, remote);
    f.app->transferPlaybackToRemote();
    waitUntil([&] { return !remote.commandBusy(); }, "the transfer settles");
    const auto sent = f.stats().value("remoteCommands").toList().value(0).toMap();
    require(sent.value("action") == "play" && sent.value("index").toInt() == 2
            && sent.value("itemIds").toStringList() == QStringList { "m1", "m0", "m1" },
        "the playing occurrence of a repeated title transfers at the cursor");
}

void transferAfterFailedNext()
{
    Fixture f;
    f.setMedia(f.enableAudio(), { "m0" });
    auto items = f.movies(2);
    for (auto& item : items)
        item.itemType = "Audio";
    f.app->playQueue()->playNow(items, 0);
    f.app->playQueueItem(0);
    waitUntil([&] { return f.player->playbackStarted(); }, "the first track plays");
    f.app->setProperty("playerMinimized", true);
    f.player->seek(25);
    waitUntil([&] { return f.player->sampledPositionSeconds().value_or(0) >= 24; }, "the track advances");
    f.app->stepLocalPlaybackQueue(1);
    waitUntil([&] { return f.errorToasts == 1; }, "the second track fails to resolve");
    require(f.player->playbackItemId() == f.scoped("m0") && f.current() == "m0",
        "the first track is still playing, and Next leads to the second one again");

    RemoteTargetsController remote(f.hub.get(), f.registry.get(), nullptr);
    connectRemote(f, remote);
    const int errors = f.errorToasts;
    f.app->playQueue()->playNow({ items[0], items[1], items[0] }, 1);
    f.app->transferPlaybackToRemote();
    require(f.errorToasts > errors && f.stats().value("remoteCommands").toList().isEmpty(),
        "an ambiguous playing row away from the cursor is explained instead of guessed");
    const int afterAmbiguous = f.errorToasts;
    f.app->playQueue()->playNow(items[1]);
    f.app->transferPlaybackToRemote();
    require(f.errorToasts > afterAmbiguous && f.stats().value("remoteCommands").toList().isEmpty(),
        "a missing playing row is explained too");
    items[0].playlistItemId = "new-entry";
    f.app->playQueue()->playNow(items, 1);
    f.app->transferPlaybackToRemote();
    waitUntil([&] { return !remote.commandBusy(); }, "the transfer settles");
    const auto sent = f.stats().value("remoteCommands").toList().value(0).toMap();
    require(sent.value("action") == "play" && sent.value("index").toInt() == 0
            && sent.value("itemIds").toStringList().value(0) == "m0"
            && sent.value("positionTicks").toLongLong() >= 240'000'000,
        "the transfer names the playing track and its position");
}

// A source is told which plays the viewer did not ask for.
void advancingSaysSo()
{
    Fixture f;
    const auto resolved = [&](qsizetype count) {
        waitUntil([&] { return f.stats().value("advances").toList().size() == count && !f.busy(); }, "a play resolves");
        return f.stats().value("advances").toStringList().last();
    };
    f.app->playQueue()->playNow(f.movies(4), 0);
    f.app->playQueueItem(1);
    require(resolved(1) == "m1", "a queued item the viewer picked is a play of its own");
    f.play();
    f.player->seek(59.5);
    require(resolved(2) == "m2 advance", "an item that ended moves on by itself");
    f.app->playQueueNext();
    require(resolved(3) == "m3 advance", "\"next\" continues the queue");
    f.app->playQueuePrevious();
    require(resolved(4) == "m2", "\"previous\" does not");
}

void sourceEndedPlayExplainsItself()
{
    Fixture f;
    f.app->playQueue()->playNow(f.movies(3), 1);
    f.play();
    f.answerReports({ { "progress",
        QVariantMap { { "ended",
            QVariantMap { { "code", "stream_limit" }, { "severity", "error" },
                { "summary", "Too many streams are playing." } } } } } });
    f.player->setPaused(true);
    waitUntil([&] { return !f.player->sessionActive() && f.errorToasts == 1 && f.reports().count("stop") > 0; },
        "the source ends the play");
    turn(300);
    require(f.player->errorText() == "Too many streams are playing." && f.reports().count("stop") == 1
            && f.stats().value("advances").toList().isEmpty() && f.current() == "m1",
        "the viewer sees why, the play stops once and the queue stays where it is");
}

// Closing the app waits for a write on its way to the source, but not forever.
void quittingFinishesReports()
{
    Fixture f;
    const auto playedItems = [&f] { return f.stats().value(QStringLiteral("played")).toStringList(); };
    QElapsedTimer elapsed;
    elapsed.start();
    f.app->finishReports(20000);
    require(elapsed.elapsed() < 5000, "with nothing to send, quitting does not wait");

    f.hold(QStringLiteral("played:m1"));
    f.app->itemState()->setPlayed(f.scoped(QStringLiteral("m1")), true);
    waitUntil([&] { return f.heldCalls(QStringLiteral("played:m1")) == 1; }, "the write reaches the provider");
    f.app->finishReports(50);
    require(playedItems().isEmpty(), "a source that does not answer cannot hold the app open");
    QTimer::singleShot(100, f.app.get(), [&f] { f.release(QStringLiteral("played:m1")); });
    f.app->finishReports(20000);
    require(playedItems() == QStringList { QStringLiteral("m1") }, "quitting waits for the write to land");
}

void queueFollowsSource()
{
    Fixture f;
    f.position(100'000'000);
    f.app->playQueue()->playNow(f.movies(2), 0);
    f.position(400'000'000);
    f.changeItems({ QStringLiteral("m1") });
    turn(900);
    f.app->playQueueItem(1);
    waitUntil([&] { return !f.busy(); }, "queue playback negotiated");
    require(f.stats().value("starts").toStringList() == QStringList { "400000000" },
        "selecting a queued movie resumes at the new remote position");
    f.app->playFromModel(f.app->playQueue(), 1, true);
    waitUntil([&] { return !f.busy(); }, "explicit restart negotiated");
    require(f.stats().value("starts").toStringList().last() == "0", "explicit play from start stays at zero");
}

void signOutTakesOnlyItsOwnItems()
{
    Fixture f;
    const QString other = "fedcba98-0000-4000-8000-000000000009";
    auto items = f.movies(3);
    auto last = items.back();
    last.id = SourceHub::scoped(other, "keep");
    items.push_back(last);
    const auto saved = [&] { return QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")); };
    f.app->playQueue()->playNow(items, 0);
    f.app->playQueue()->setRepeatMode("RepeatAll");
    f.app->playQueue()->flushPersistence();
    f.leaves(other, AccountData::Forget);
    require(!saved().contains(last.id) && saved().contains(f.scoped("m1")), "only that account leaves the saved queue");
    require(f.queue().size() == 3, "signing out of another account leaves the queue alone");
    require(f.app->playQueue()->repeatMode() == "RepeatNone", "a queue that lost a row does not start over");
    f.leaves(f.account, AccountData::Forget);
    require(f.queue().isEmpty(), "signing out takes the account's own items out of the queue");
    require(saved().isEmpty(), "the last sign-out also clears the saved queue");

    MovieItem file;
    file.id = "local-playlist:1";
    file.itemType = "Video";
    f.app->playQueue()->playNow(std::vector { file }, 0);
    emit f.hub->homeOwnersChanged({});
    require(f.app->playQueue()->count() == 1, "a file opened from this device belongs to no account");
}

// An account whose source is not installed can share the digits an item ID starts
// with. It has no say over the running one's.
void lookalikeLeaves()
{
    Fixture f;
    const QString lookalike = f.account.first(8) + QStringLiteral("-0000-4000-8000-000000000009");
    f.app->playQueue()->playNow(f.movies(2), 0);
    f.app->playQueue()->setRepeatMode("RepeatAll");
    f.app->playQueue()->flushPersistence();
    f.app->liveTv()->refreshOnNow();
    waitUntil([&] { return f.app->liveTv()->onNow()->count() == 1; }, "something is on now");
    f.play();
    for (const auto data : { AccountData::Hide, AccountData::Suspend, AccountData::Forget }) {
        f.leaves(lookalike, data);
        require(f.player->sessionActive() && f.queue().size() == 2 && f.app->liveTv()->onNow()->count() == 1
                && f.app->playQueue()->repeatMode() == "RepeatAll"
                && QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")).contains(f.scoped("m1")),
            "another account with the same digits stops nothing and takes nothing");
    }
}

void queueWaitsForSignIn()
{
    Fixture f;
    PlayQueueController before(nullptr);
    before.setPersistenceDatabase(&f.database);
    before.playNow(f.movies(2), 1);
    before.flushPersistence();
    const auto expire
        = [&](bool enabled) { QCoro::waitFor(f.hub->call(f.account, "expire", { { "enabled", enabled } })); };
    expire(true);
    emit f.hub->startupSourcesReady();
    auto *queue = f.app->playQueue();
    waitUntil([&] { return queue->hasDeferredRestore(); }, "a rejected sign-in defers queue restoration");
    require(
        !queue->count() && QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")).contains(f.scoped("m1")),
        "a 401 hides the queue without erasing it");
    expire(false);
    f.play();
    emit f.hub->sourceAvailable(f.account);
    turn(100);
    require(!queue->count(), "restoration does not change the queue during playback");
    f.player->stop();
    waitUntil([&] { return queue->count() == 2 && queue->currentIndex() == 1; },
        "renewed sign-in restores the saved row once playback stops");
}

void watchedWriteSurvivesRestart(bool update)
{
    Fixture f(Fixture::Install::Private);
    f.hold("played:m1");
    f.app->itemState()->setPlayed(f.scoped("m1"), true);
    waitUntil([&] { return f.heldCalls("played:m1") == 1; }, "the old instance has not acknowledged the mark");
    if (update)
        f.update();
    else
        f.registry->restartAccount(f.account, { { "address", "another" } });
    // An interrupted mark can now be pending in the durable outbox.
    waitUntil(
        [&] { return !f.app->itemState()->writesPending() && !f.stats().value("played").toStringList().isEmpty(); },
        "the replacement account acknowledges the mark");
    require(f.stats().value("played").toStringList() == QStringList { "m1" } && !f.errorToasts,
        "the new source received the mark once");
}

void restartingAccountWaitsForAuthorization()
{
    Fixture f;
    auto *queue = f.app->playQueue();
    queue->playNow(f.movies(3), 1);
    queue->setRepeatMode("RepeatAll");
    f.leaves(f.account, AccountData::Suspend);
    const auto stored = [&] { return QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")); };
    require(!queue->count() && queue->hasDeferredRestore() && stored().contains(f.scoped("m1")),
        "a restart hides locked titles immediately and keeps their saved IDs");
    emit f.hub->sourceAvailable(f.account);
    waitUntil([&] { return queue->count() == 3; }, "an authorized source restores its queue");
    require(queue->currentIndex() == 1 && queue->repeatMode() == "RepeatAll", "restart keeps the cursor and repeat");
    f.leaves(f.account, AccountData::Suspend);
    f.registry->setAccountEnabled(f.account, false);
    require(!queue->count() && stored().contains(f.scoped("m1")), "turning off hides and keeps a queue");
    emit f.hub->sourceAvailable("another");
    turn(100);
    require(!queue->count() && stored().contains(f.scoped("m1")), "another account cannot reveal or prune hidden rows");
    f.registry->setAccountEnabled(f.account, true);
    waitUntil([&] { return queue->count() == 3; }, "turning the account back on restores the queue");
}

void switchProfiles()
{
    Fixture f;
    const auto second = f.registry->finishSetup({},
        { { "module", f.package.manifest.id }, { "account", "b" }, { "group", "a" }, { "label", "b" },
            { "configuration", QVariantMap {} } });
    waitUntil([&] { return f.registry->sourceRunning(second); }, "second profile starts");
    f.registry->useAccount(f.account);
    waitUntil([&] { return f.registry->sourceRunning(f.account); }, "first profile is selected");
    auto *queue = f.app->playQueue();
    queue->playNow(f.movies(2), 1);
    f.hold("played:m1");
    f.app->itemState()->setPlayed(f.scoped("m1"), true);
    waitUntil([&] { return f.heldCalls("played:m1") == 1; }, "first profile has a pending watched mark");
    f.registry->useAccount(second);
    waitUntil([&] { return f.registry->sourceRunning(second); }, "switch to second profile");
    // A library request started before the switch can report recovery late.
    emit f.hub->sourceAvailable(f.account);
    turn(100);
    require(!queue->count() && queue->currentEntry().isEmpty() && !f.app->itemState()->writesPending() && !f.errorToasts
            && QCoro::waitFor(f.hub->call(second, "stats")).value("played").toList().isEmpty(),
        "the second viewer sees no queue, pending writes or notice and receives no watched mark");
    const auto secondId = SourceHub::scoped(second, "m0");
    queue->playNow(QCoro::waitFor(f.hub->fetchItemsByIds({ secondId })), 0);
    queue->flushPersistence();
    require(queue->count() == 1 && queue->currentItem().id == secondId
            && QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")).contains(f.scoped("m1")),
        "playing as a second viewer leaves the first viewer's saved rows alone");
    f.registry->useAccount(f.account);
    waitUntil(
        [&] {
            return queue->count() == 2 && !f.app->itemState()->writesPending()
                && !f.stats().value("played").toStringList().isEmpty();
        },
        "switching back restores only the first profile and finishes its pending write");
    require(queue->itemAt(1).id == f.scoped("m1") && f.stats().value("played").toStringList() == QStringList { "m1" },
        "the first profile receives its own watched mark once");
    queue->clear();
    f.registry->useAccount(second);
    waitUntil([&] { return queue->count() == 1 && queue->currentItem().id == secondId; },
        "clearing a queue does not clear another profile's queue");
}

void failedRemovalKeepsViewer()
{
    Fixture f;
    const auto witness = f.registry->finishSetup({},
        { { "module", f.package.manifest.id }, { "account", "b" }, { "group", "b" }, { "label", "b" },
            { "configuration", QVariantMap {} } });
    waitUntil([&] { return f.hub->source(witness); }, "someone else watches from another server");
    auto *queue = f.app->playQueue();
    queue->playNow(f.movies(2), 1);
    queue->flushPersistence();
    const SeriesTrackScope scope { f.account, f.scoped("series") };
    const SeriesTrackPreference off;
    f.database.saveSeriesTrackPreference(scope, TrackKind::Subtitle, off);
    f.hold("played:m1");
    f.app->itemState()->setPlayed(f.scoped("m1"), true);
    waitUntil([&] { return f.heldCalls("played:m1") == 1 && f.registry->accountSaved(f.account); },
        "fixture has a saved account and one unacknowledged write");
    auto db = QSqlDatabase::addDatabase("QSQLITE", "fail-removal");
    db.setDatabaseName(f.directory.filePath("state.sqlite"));
    require(db.open(), "open the account database to reject the next removal");
    const auto execute = [&](const QString& sql) {
        QSqlQuery query(db);
        require(query.exec(sql), "install or remove the failing account-list trigger");
    };
    execute("CREATE TRIGGER fail_removal BEFORE UPDATE ON kv WHEN new.key = 'providers/accounts/2' "
            "BEGIN SELECT RAISE(ABORT, 'refuse removal'); END");
    f.play();
    f.app->setSleepTimerMinutes(5);
    int removed = 0;
    QObject::connect(f.registry.get(), &ProviderRegistry::accountRemoved, [&] { ++removed; });
    MovieItem favourite;
    favourite.id = f.scoped("m2");
    f.app->itemState()->keep(favourite.id, { .favorite = true });
    const auto kept = [&] {
        MovieItem copy = favourite;
        f.ledger->overlay(copy);
        return copy.favorite;
    };
    // As Home's page does.
    const auto *onNow = f.app->liveTv()->onNow();
    QObject::connect(f.app->home(), &HomeModelController::loadingChanged, f.app->liveTv(), [&] {
        if (!f.app->home()->loading())
            f.app->liveTv()->refreshOnNow();
    });
    f.app->liveTv()->refreshOnNow();
    waitUntil([&] { return onNow->count() == 2; }, "both servers have something on now");
    f.hold("items:m0");
    f.remotePlay({ "m0" }, "last");
    waitUntil([&] { return f.heldCalls("items:m0") == 1; }, "another device adds to the queue");
    f.hold("onNow");
    auto question = f.hub->fetchOnNow(20);
    // Home asks as well when its page has just finished loading.
    waitUntil([&] { return f.heldCalls("onNow") > 0; }, "both servers are asked something");
    execute("BEGIN IMMEDIATE"); // The removal waits to be saved until this ends.
    f.registry->removeAccount(f.account);
    require(!queue->count() && !f.app->itemState()->writesPending() && onNow->count() == 1
            && onNow->get(0).id == SourceHub::scoped(witness, "ch1"),
        "removal immediately hides the viewer's state");
    f.release("onNow");
    const auto answer = QCoro::waitFor(std::move(question));
    require(answer.size() == 1 && answer.front().id == SourceHub::scoped(witness, "ch1"),
        "what both were asked before is answered without them");
    const int refused = f.errorToasts;
    f.release("items:m0");
    waitUntil([&] { return queue->count() || f.errorToasts > refused; }, "what the other device added is answered");
    require(f.registry->removingAccount(f.account) && !queue->count(), "and does not bring the queue back");
    execute("COMMIT");
    waitUntil([&] { return queue->count() == 2 && f.registry->sourceRunning(f.account); },
        "a rejected removal restores the viewer and queue in the same session");
    waitUntil([&] { return onNow->count() == 2; }, "and what is on now at their server");
    require(kept(), "with what was done in it");
    require(f.player->sessionActive() && f.app->sleepTimerMode() == "timed",
        "a rejected removal leaves playback and its sleep timer running");
    require(!removed && queue->currentIndex() == 1 && f.registry->accountSaved(f.account)
            && QCoro::waitFor(f.database.loadSeriesTrackPreferences(scope)).subtitle == off
            && QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")).contains(f.scoped("m1")),
        "a failed save retires neither account, saved queue nor series preferences");
    f.release("played:m1");
    waitUntil([&] { return !f.app->itemState()->writesPending(); }, "the original mark is acknowledged");
    require(f.stats().value("played").toStringList().contains("m1"), "a failed removal keeps the watched write");
    // No source becomes available when a disabled viewer's removal fails.
    // A later sign-in during playback is a normal deferred restore.
    f.player->stop();
    f.registry->setAccountEnabled(f.account, false);
    f.registry->removeAccount(f.account);
    waitUntil([&] { return !f.registry->removingAccount(f.account); }, "the disabled viewer's removal fails");
    f.play();
    f.registry->setAccountEnabled(f.account, true);
    waitUntil([&] { return f.registry->sourceRunning(f.account); }, "the viewer signs back in");
    turn(100);
    require(!queue->count(), "a later sign-in cannot restore a failed removal's queue over ongoing playback");
    f.player->stop();
    waitUntil([&] { return queue->count() == 2; }, "stopping playback restores the queue after sign-in");
    f.play();
    f.app->setSleepTimerMinutes(5);
    execute("DROP TRIGGER fail_removal");
    db = {};
    QSqlDatabase::removeDatabase("fail-removal");
    const auto stops
        = [&] { return QCoro::waitFor(f.hub->call(witness, "stats")).value("stopped").toStringList().size(); };
    const auto before = stops();
    f.registry->removeAccount(f.account);
    waitUntil([&] { return removed == 1; }, "the same removal can be retried");
    require(!f.player->sessionActive() && f.app->sleepTimerMode() == "off", "the saved removal stops playback");
    waitUntil([&] { return stops() == before + 1; }, "the removed viewer's server hears where playback stopped");
    require(!queue->count() && QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")).isEmpty()
            && !QCoro::waitFor(f.database.loadSeriesTrackPreferences(scope)).subtitle,
        "a saved retry removes the queue and track choice");
}

void uninstallForgetsQueue()
{
    Fixture f(Fixture::Install::Private);
    f.app->playQueue()->playNow(f.movies(2), 0);
    f.app->playQueue()->flushPersistence();
    f.hold("played:m1");
    f.app->itemState()->setPlayed(f.scoped("m1"), true);
    waitUntil([&] { return f.heldCalls("played:m1") == 1; }, "an unacknowledged mark is pending at uninstall");
    f.registry->setAccountEnabled(f.account, false);
    QCoro::waitFor(f.registry->uninstall("fixture.app-controller"));
    int published = 0;
    QObject::connect(f.ledger, &ItemStateLedger::changed, [&] { ++published; });
    f.app->itemState()->keepAccount(f.account);
    turn(50);
    require(!published && !f.app->itemState()->writesPending() && !f.errorToasts,
        "a removed account never retries or publishes its held mark");
    require(f.queue().isEmpty() && QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")).isEmpty(),
        "uninstall clears the module's visible and saved queue");
}

void fullStorageIsSaidOnce()
{
    Fixture f;
    QList<bool> notices;
    int toasts = 0;
    QObject::connect(
        f.app.get(), &AppController::storageNotice, [&](const QString&, bool shown) { notices.append(shown); });
    QObject::connect(f.app.get(), &AppController::toastMessage, [&] { ++toasts; });
    const QString full(StorageSpace::FullNotice);
    emit f.database.recoveryNotice(full);
    emit f.database.recoveryNotice(full);
    require(notices == QList<bool> { true } && !toasts, "a full disk is said once, not at every refused save");
    emit f.player->sessionActiveChanged();
    require(notices == QList<bool> { true, false }, "and the notice goes when there is room again");
    emit f.database.recoveryNotice(full);
    require(notices.size() == 2 && !toasts, "it does not come back this session");
}

void filteredFirstPage()
{
    Fixture f;
    f.openLibrary();
    auto *browse = f.app->browse();
    QCoro::waitFor(f.hub->call(f.account, "setMissingPage", { { "enabled", true } }));
    browse->setQueryValue("watched", "watched");
    waitUntil([&] { return !browse->loadingMore(); }, "locally filtered page settles");
    require(browse->loadFailed(), "local filtering must not hide a missing first page with a positive total");
    QCoro::waitFor(f.hub->call(f.account, "setMissingPage", { { "enabled", false } }));
    browse->retry();
    waitUntil([&] { return !browse->loadingMore(); }, "filtered page retry settles");
    require(!browse->loadFailed() && browse->rowCount() == 0, "a valid page with no matching items is empty");
}

void confirmEmptyLibraries()
{
    Fixture f(Fixture::Install::Private, true, true);
    auto *libraries = f.app->libraries();
    waitUntil([&] { return libraries->rowCount() == 2 && !f.app->home()->loading(); }, "both accounts have libraries");
    const auto refresh = [&](const QString& state) {
        QCoro::waitFor(f.hub->call(f.account, "setListing", { { "state", state } }));
        emit f.hub->contentChanged({});
        waitUntil([&] { return !f.app->home()->loading(); }, "library refresh settles");
    };
    refresh("empty");
    require(libraries->rowCount() == 2 && f.app->libraryRetries() == 1,
        "an unexpected empty listing keeps that account's libraries and starts a retry");
    refresh("full");
    require(
        libraries->rowCount() == 2 && f.app->libraryRetries() == 0, "a recovered account cancels the pending removal");
    refresh("failed");
    require(
        libraries->rowCount() == 2 && f.app->libraryRetries() == 1, "a failed request also keeps the last libraries");
    refresh("empty");
    require(libraries->rowCount() == 2 && f.app->libraryRetries() == 1,
        "a failed listing does not count as an empty answer");
    refresh("failed");
    require(libraries->rowCount() == 2, "a failure never confirms an empty answer");
    refresh("empty");
    require(f.app->libraryRetries() == 0, "a failure in between does not forget the first empty answer");
    require(libraries->rowCount() == 1 && f.hub->accountOf(libraries->libraryAt(0).id) != f.account,
        "confirmed removal clears only the empty account's libraries");
}

void failedFeedPreservesState()
{
    Fixture f;
    auto *home = f.app->home();
    waitUntil([&] { return home->settled() && !home->loading(); }, "the first Home load is complete");
    f.position(100'000'000);
    home->refreshPlaybackRows();
    auto *rows = home->resumeItems();
    waitUntil([&] { return rows->count() == 1; }, "resume shelf loaded");
    auto item = rows->get(0);
    f.app->itemState()->keep(item.id, { .resumeTicks = 200'000'000 });
    // The refresh asks for the item first. Both that lookup and the resume
    // feed must fail. Next Up still answers, so its empty row tells us when
    // the shelves have landed.
    auto *nextUp = home->nextUpItems();
    nextUp->setMovies({ item });
    f.position(0, true);
    f.hold("nextUp");
    const int before = f.stats().value("reads").toInt();
    f.app->itemState()->refreshFromSource();
    waitUntil([&] { return f.heldCalls("nextUp") && f.stats().value("reads").toInt() > before; },
        "offline refresh attempted");
    f.release("nextUp");
    waitUntil([&] { return !nextUp->count(); }, "the offline refresh finishes");
    require(rows->count() == 1, "a failed feed retains the resume row");
    require(rows->get(0).resumeTicks == 200'000'000, "the row still shows the local position");
    require(f.ledger->overlay(item), "a failed lookup retains the local override");
    require(item.resumeTicks == 200'000'000, "the override still holds the local position");
    f.position(0);
    f.app->itemState()->refreshFromSource();
    waitUntil([&] { return !rows->count(); }, "a successful empty feed clears the old row");
    require(!f.ledger->overlay(item), "successful feed releases local state");
}

void sourceHiddenFromHomeStillReconciles()
{
    // Home never hides its only source.
    Fixture f(Fixture::Install::Private, true, true);
    f.position(100'000'000);
    auto item = f.movies(2).at(1);
    require(f.app->home()->setProviderShown(QStringLiteral("fixture.app-controller"), false), "the source is hidden");
    require(!f.app->home()->includesItem(item.id), "the account is hidden from Home");
    f.app->itemState()->keep(item.id, { .resumeTicks = 200'000'000 });
    f.changeItems({ "m1" });
    waitUntil(
        [&] { return !f.ledger->overlay(item); }, "a change elsewhere reaches an account that Home does not show");
}

void stopAndEdit()
{
    Fixture f;
    f.play();
    f.hold("stop:m1");
    f.player->stop();
    waitUntil([&] { return f.heldCalls("stop:m1") == 1; }, "the playback stop reached the provider");
    f.app->itemState()->clearProgress(f.scoped("m1"));
    f.app->itemState()->setPlayed(f.scoped("m1"), true);
    turn(100);
    require(!f.reports().contains("clear") && f.stats().value("played").toList().empty(),
        "a manual mutation waits for the outstanding stop");
    f.release("stop:m1");
    waitUntil([&] { return !f.app->itemState()->writesPending(); }, "the manual writes finish");
    require(f.reports().endsWith("clear") && !f.stats().value("played").toList().empty(),
        "clear and played land after stop");
}

void editAfterFailedStop()
{
    Fixture f;
    auto item = f.movies(2).at(1);
    const auto other = f.scoped("m0");
    item.coveredItemIds = { item.id, other };
    f.app->itemState()->recordPlaybackStopped(item, item.id, 100'000'000, false, {}, 7);
    f.app->itemState()->clearProgress(item.id);
    waitUntil([&] { return !f.app->itemState()->writesPending(); }, "clear succeeds after failed stop");
    f.changeItems({ "m1", "m0" });
    MovieItem probe;
    probe.id = item.id;
    waitUntil([&] { return !f.ledger->overlay(probe); }, "a successful edit supersedes a failed stop for that item");
    probe.id = other;
    require(f.ledger->overlay(probe), "the other covered item remains protected");
}

void stopAcceptance(bool reporting)
{
    Fixture f(Fixture::Install::Private, reporting);
    auto item = f.movies(2).at(1);
    f.play();
    f.hold("stop:m1");
    f.player->stop();
    require(f.ledger->overlay(item) && item.resumeTicks > 0, "the stop protects a local resume point");
    if (reporting) {
        waitUntil([&] { return f.heldCalls("stop:m1") == 1; }, "stop held for acceptance");
        f.changeItems({ "m1" });
        turn(700);
        require(f.ledger->overlay(item), "an echo cannot release an in-flight stop");
        f.release("stop:m1");
        waitUntil([&] { return !f.ledger->overlay(item); }, "a real accepted stop releases the override");
    } else {
        turn(2700);
        f.app->itemState()->refreshFromSource();
        turn(800);
        require(f.ledger->overlay(item), "a non-reporting account keeps its local resume point");
    }
}

// A source can restart, as for an update, while its item plays on. The one that
// takes its place never saw that play begin.
void stopOutlivesItsSource(bool watched)
{
    Fixture f(Fixture::Install::Private);
    f.player->setWatchedThresholdPercent(50);
    f.playThroughUpdate(watched ? 40 : 10);
    MovieItem item = f.movies(2).at(1);
    f.player->stop();
    require(f.ledger->overlay(item) && item.played == watched && (item.resumeTicks > 0) != watched,
        "the viewer sees where playback ended");
    const auto told = [&](const char *kind) { return f.stats().value(kind).toStringList(); };
    waitUntil([&] { return !told(watched ? "played" : "positions").isEmpty(); }, "the new source hears of it");
    f.set("m1", { { "played", watched }, { "resumeTicks", QString::number(item.resumeTicks) } });
    waitUntil([&] { return !f.ledger->overlay(item); }, "and then answers for the item again");
    require(told(watched ? "played" : "positions")
                == QStringList { watched ? QStringLiteral("m1") : "m1@" + QString::number(item.resumeTicks) }
            && told(watched ? "positions" : "played").isEmpty() && !f.reports().contains("stop") && !f.errorToasts,
        "it heard it once");

    // Seen on another device since.
    f.app->content()->loadItemDetail(item.id);
    waitUntil([&] { return !f.app->content()->detailItemBusy(); }, "its details load");
    f.set("m1", { { "played", false }, { "resumeTicks", "450000000" } });
    f.changeItems({ "m1" });
    waitUntil(
        [&] {
            const MovieItem now = f.app->content()->detailItem();
            return !now.played && now.resumeTicks == 450'000'000;
        },
        "a later change from elsewhere shows");
}

// Where playback ended is the weakest word on an item once the source it was
// meant for has gone. The question to the next one is held back here, so each
// newer word comes before its answer.
void lostStopGivesWay()
{
    const auto check = [](const char *rule, const std::function<void(Fixture&)>& newer, const QStringList& told = {}) {
        Fixture f(Fixture::Install::Private);
        f.playThroughUpdate();
        f.hold("items:m1");
        f.player->stop();
        newer(f);
        f.release("items:m1");
        waitUntil([&] { return !f.app->itemState()->writesPending(); }, "what is left to say is said");
        turn(50);
        require(f.stats().value("positions").toStringList() == told && !f.errorToasts, rule);
    };
    const auto elsewhere = [](const QVariantMap& state) { return [state](Fixture& f) { f.set("m1", state); }; };
    check("progress cleared at once stays cleared",
        [](Fixture& f) { f.app->itemState()->clearProgress(f.scoped("m1")); }, { "m1@0" });
    check("a replay has the last word", [](Fixture& f) {
        f.play(30, "Movie");
        f.player->stop();
        waitUntil([&] { return f.reports().endsWith("stop"); }, "the replay is reported");
    });
    check("so has an announcement", [](Fixture& f) {
        waitUntil([&] { return f.heldCalls("items:m1") == 1; }, "the next source is asked");
        turn(2100); // Longer than anything is given to settle.
        f.announceState("m1", { { "resumeTicks", "450000000" } });
    });
    check("so has a position from another device", elsewhere({ { "resumeTicks", "50000000" } }));
    check("so has a mark from another device", elsewhere({ { "played", true } }));
    check("a source that takes no position is no news",
        [](Fixture& f) { f.answerReports({ { "refuses", "position" } }); });
    check("an item the source no longer has is left alone",
        [](Fixture& f) { QCoro::waitFor(f.hub->call(f.account, "drop", { { "id", "m1" } })); });
}

// The same while the item has an edit on its way, or the source is away.
void lostStopWaits()
{
    const auto positions = [](Fixture& f) { return f.stats().value("positions").toStringList(); };
    const auto pause = [](Fixture& f) {
        emit f.hub->accountChanged({ f.account, AccountPhase::Running, AccountPhase::Starting, AccountData::Hold });
    };
    {
        Fixture f(Fixture::Install::Private);
        f.playThroughUpdate();
        f.hold("favorite:m1");
        f.app->itemState()->setFavorite(f.scoped("m1"), true);
        f.player->stop();
        f.play(30, "Movie");
        f.player->stop();
        waitUntil([&] { return f.reports().endsWith("stop"); }, "the replay is reported");
        f.release("favorite:m1");
        waitUntil([&] { return !f.app->itemState()->writesPending(); }, "the favourite is saved");
        require(positions(f).isEmpty(), "a stop cannot wait behind an edit and then undo a replay");
    }
    for (const bool changed : { false, true }) {
        Fixture f(Fixture::Install::Private);
        f.playThroughUpdate();
        pause(f);
        f.player->stop();
        turn(50);
        require(
            positions(f).isEmpty() && f.asked().filter("m1").size() <= 1, "nobody is asked while the source is away");
        if (changed)
            f.set("m1", { { "resumeTicks", "450000000" } });
        emit f.hub->sourceAvailable(f.account);
        waitUntil([&] { return !f.app->itemState()->writesPending(); }, "the source that is back is asked");
        require(positions(f).size() == (changed ? 0 : 1), "and is told unless another device was there first");
    }
    {
        Fixture f(Fixture::Install::Private);
        f.playThroughUpdate();
        f.hold("items:m1");
        f.player->stop();
        waitUntil([&] { return f.heldCalls("items:m1") == 1; }, "the source is asked");
        pause(f);
        f.release("items:m1");
        turn(50);
        f.set("m1", { { "resumeTicks", "450000000" } });
        emit f.hub->sourceAvailable(f.account);
        waitUntil([&] { return !f.app->itemState()->writesPending(); }, "the source is back");
        require(positions(f).isEmpty(), "an answer from before a pause is too old to act on");
    }
    {
        Fixture f(Fixture::Install::Private);
        f.playThroughUpdate();
        pause(f);
        f.player->stop();
        turn(50);
        f.app->itemState()->forgetAccount(f.account);
        emit f.hub->sourceAvailable(f.account);
        turn(100);
        require(positions(f).isEmpty(), "nothing is left to say for an account that was removed");
    }
    {
        Fixture f(Fixture::Install::Private);
        f.playThroughUpdate();
        f.hold("position:m1");
        f.player->stop();
        waitUntil([&] { return f.heldCalls("position:m1") == 1; }, "the position is on its way");
        pause(f);
        f.set("m1", { { "resumeTicks", "450000000" } });
        emit f.hub->sourceAvailable(f.account);
        f.release("position:m1");
        turn(100);
        require(positions(f).size() == 1 && !f.app->itemState()->writesPending(), "and is not sent a second time");
    }
}

void previewPressureDuringPlayback()
{
    Fixture f;
    f.play(20, "Movie");
    int trims = 0;
    QObject::connect(f.app.get(), &AppController::releasePreviewMemory, [&] { ++trims; });
    f.app->onMemoryPressure("normal");
    require(trims == 0, "normal memory leaves previews alone");
    f.app->onMemoryPressure("low");
    f.app->onMemoryPressure("critical");
    require(trims == 2 && f.player->sessionActive(), "both warnings reach previews during playback");
}

// The server has the stop, but its answer never came.
void refusedStopIsNotRepeated()
{
    Fixture f(Fixture::Install::Private);
    f.answerReports({ { "keeps", true }, { "refuses", "stop" } });
    f.play(20, "Movie");
    f.player->setPaused(true); // So the stop repeats what was told before.
    waitUntil([&] { return f.player->paused() && f.reports().contains("progress"); }, "the pause is reported");
    f.player->stop();
    waitUntil([&] { return f.reports().contains("stop"); }, "the stop arrives");
    const auto kept = QCoro::waitFor(f.hub->fetchSourceItems({ f.scoped("m1") })).front().resumeTicks;
    f.update();
    f.set("m1", { { "resumeTicks", QString::number(kept) } });
    turn(5500); // The second attempt.
    require(kept >= 200'000'000 && f.stats().value("positions").toList().isEmpty() && !f.reports().contains("stop"),
        "a stop its server has already is not sent again");
}

void failedPlaybackLeavesWithItsAccount()
{
    // Told in a toast behind the pages, in the dialog in front of the viewer.
    for (const bool minimized : { true, false }) {
        Fixture f;
        f.app->setProperty("playerMinimized", minimized);
        const auto told = [&] {
            return minimized ? !f.retryMessage().isEmpty() : !f.app->property("playProblem").toMap().isEmpty();
        };
        waitUntil([&] { return f.registry->accountSaved(f.account); }, "the account is saved");
        f.app->playQueue()->playNow(f.movies(2), 1, false);
        f.app->playQueueItem(1);
        waitUntil(told, "a failed play can be tried again");
        f.hub->replaceSource(f.account, {}); // As when the source breaks down.
        require(told() && f.app->playingItemId() == f.scoped("m1"), "its source may come back");
        QString shown = f.app->playingItemId();
        QObject::connect(f.app.get(), &AppController::playbackSourcesChanged, [&] { shown = f.app->playingItemId(); });
        f.registry->removeAccount(f.account);
        waitUntil([&] { return f.registry->phase(f.account) == AccountPhase::Gone; }, "the account is removed");
        f.app->dismissPlayProblem(); // An open dialog closes first.
        require(!told() && f.app->property("playProblems").toMap().isEmpty() && f.retryMessage().isEmpty()
                && shown.isEmpty(),
            "nothing of the play outlives the account");
    }
}

// The app can be gone before the removal is saved. Another viewer is off, so
// the queue as a whole cannot be restored next time either.
void quitDuringRemoval()
{
    Fixture f;
    const auto other = f.registry->finishSetup({},
        { { "module", f.package.manifest.id }, { "account", "b" }, { "group", "b" }, { "label", "b" },
            { "configuration", QVariantMap {} } });
    waitUntil(
        [&] {
            return f.registry->sourceRunning(other) && f.registry->accountSaved(other)
                && f.registry->accountSaved(f.account);
        },
        "both accounts are saved");
    const auto kept = SourceHub::scoped(other, "m2");
    const auto items = QCoro::waitFor(f.hub->fetchItemsByIds({ f.scoped("m1"), kept }));
    const auto saved = [&] { return QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")); };
    f.app->playQueue()->playNow(items, 0);
    f.registry->setAccountEnabled(other, false);
    f.registry->removeAccount(f.account);
    f.app->shutdown();
    f.app.reset();
    f.player.reset();
    f.hub.reset();
    f.registry.reset();
    require(saved().contains(f.scoped("m1")), "nobody was left to clean the queue");

    ProviderRegistry registry(&f.database);
    registry.setInstallDirectory(f.directory.filePath("providers"));
    registry.loadModules();
    SourceHub hub(&registry);
    PlayerController player(f.window.get(), hub.playback(), nullptr, QString());
    AppController app(&f.database, &hub, nullptr, &player);
    QCoro::waitFor(registry.restore());
    turn(100);
    require(registry.keptAccountIds() == QSet<QString> { other }, "the removal was saved");
    require(!saved().contains(f.scoped("m1")) && saved().contains(kept),
        "the next start takes the removed viewer's rows out, and only theirs");
}

void groupKeepsItsQueue()
{
    Fixture f;
    f.app->group()->joinGroup(f.scoped("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "the fixture joins the group");
    f.app->playQueue()->playNow(f.movies(2), 1, false);
    f.leaves(f.account, AccountData::Hide);
    require(f.app->group()->enabled() && f.queue().size() == 2, "a group's queue waits for the removal to be saved");
    f.leaves(f.account, AccountData::Forget);
    require(!f.app->group()->enabled() && f.queue().isEmpty(), "and goes with the group");
}

void removalStopsOwnedPlayback()
{
    Fixture f(Fixture::Install::Private);
    f.play();
    f.app->setSleepTimerMinutes(5);
    f.leaves("another-account", AccountData::Forget);
    require(f.player->sessionActive() && f.app->sleepTimerMode() == "timed", "unrelated playback keeps its timer");
    QCoro::waitFor(f.registry->uninstall("fixture.app-controller"));
    require(!f.player->sessionActive() && f.app->sleepTimerMode() == "off", "uninstall stops playback and its timer");
}

void lifecycle(QGuiApplication& application)
{
    {
        Fixture f(Fixture::Install::Private);
        f.playThroughUpdate();
        // The first sample after the seek can already be past its target.
        const double landed = *f.player->sampledPositionSeconds();
        waitUntil(
            [&] { return f.player->sampledPositionSeconds().value_or(0) > landed; }, "playback advances before exit");
        QTimer::singleShot(0, &application, &QCoreApplication::quit);
        application.exec();
        f.app.reset(); // Asking the source would run what was left undone.
        require(f.stats().value("positions").toList().size() == 1,
            "application exit tells a source that took over where playback ended");
    }
    Fixture f;
    f.play();
    f.app->playQueue()->addToQueue(f.movies(3).back());
    emit application.applicationStateChanged(Qt::ApplicationHidden);
    require(QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")).contains(f.scoped("m2")),
        "hiding the app flushes the last queue edit before the debounce timer");
    turn(400);
    require(f.reports().contains("progress"), "hiding the application reports playback without waiting for a tick");
    emit application.applicationStateChanged(Qt::ApplicationActive);
    f.hold("stop:m1");
    QTimer::singleShot(0, &application, &QCoreApplication::quit);
    QTimer::singleShot(200, f.app.get(), [&] { f.release("stop:m1"); });
    application.exec();
    require(!f.player->sessionActive() && f.reports().endsWith("stop"),
        "application exit stops playback and drains the held stop");
}

void sleepTimerDeadlines()
{
    PlaybackStopPolicy timer;
    require(timer.setDuration(240, 1000) && !timer.setDuration(241, 1000), "the longest preset is four hours");
    require(timer.extend(2250) && timer.remainingSeconds(2250) == 15299, "add fifteen minutes to the running timer");
    require(!timer.takeExpired(15300999) && !timer.extend(15301000) && timer.takeExpired(15301000),
        "extension keeps the original fractional second and cannot revive an expired timer");
    require(!timer.extend(0) && timer.setAfterCurrent("item") && !timer.extend(0) && timer.takeCompleted("item"),
        "only elapsed-time timers can be extended");
}

void episodeDelays()
{
    Fixture f;
    f.setMedia(f.enableAudio(),
        { QStringLiteral("m0"), QStringLiteral("m1"), QStringLiteral("m2"), QStringLiteral("m3") }, false);
    auto items = f.movies(4);
    for (int i = 0; i < 3; ++i) {
        items[i].itemType = "Episode";
        items[i].seriesId = f.scoped(i < 2 ? "series" : "another");
    }
    f.app->playQueue()->playNow(items, 0);
    const auto start = [&](int index) {
        f.app->playQueueItem(index);
        waitUntil([&] { return f.player->fileLoaded() && f.player->playbackItemId() == items[index].id; },
            "the next file loads");
    };
    start(0);
    f.player->setFileAudioDelayMs(125);
    f.player->setSubtitleDelayMs(-350);
    start(1);
    require(f.player->fileAudioDelayMs() == 125 && f.player->subtitleDelayMs() == -350,
        "both delays follow episodes of one series");
    f.app->stopPlayback();
    start(0);
    require(!f.player->fileAudioDelayMs() && !f.player->subtitleDelayMs(), "stopping ends the session");
    f.player->setFileAudioDelayMs(90);
    f.player->setSubtitleDelayMs(-220);
    f.player->seek(59.5);
    waitUntil([&] { return f.player->fileLoaded() && f.player->playbackItemId() == items[1].id; },
        "the first episode ends and the second starts");
    require(f.player->fileAudioDelayMs() == 90 && f.player->subtitleDelayMs() == -220,
        "automatic advance keeps both delays after the previous player closes");
    start(2);
    require(!f.player->fileAudioDelayMs() && !f.player->subtitleDelayMs(), "another series starts in sync");
    f.player->setFileAudioDelayMs(-50);
    f.player->setSubtitleDelayMs(100);
    start(3);
    require(!f.player->fileAudioDelayMs() && !f.player->subtitleDelayMs(), "a film starts in sync");
    f.player->setFileAudioDelayMs(125);
    f.player->setSubtitleDelayMs(-350);
    f.hold("resolve:m3");
    AppControllerTestAccess::losePicture(*f.player);
    waitUntil([&] { return !f.player->sessionActive() && f.heldCalls("resolve:m3") == 1; },
        "recovery negotiates after the old session closes");
    f.release("resolve:m3");
    waitUntil([&] { return f.player->fileLoaded(); }, "the film rejoins");
    require(
        f.player->fileAudioDelayMs() == 125 && f.player->subtitleDelayMs() == -350, "a rejoin keeps both file delays");
    f.app->stopPlayback();
    start(3);
    require(
        !f.player->fileAudioDelayMs() && !f.player->subtitleDelayMs(), "a new play of the same film starts in sync");
}

void minimizedQueueGap()
{
    Fixture f;
    const auto media = f.enableAudio();
    f.setMedia(media, { "m0", "m1", "m2" });
    auto items = f.movies(3);
    for (auto& item : items)
        item.itemType = "Audio";
    f.app->playQueue()->playNow(items, 0);
    f.app->playQueueItem(0);
    waitUntil([&] { return f.player->playbackStarted(); }, "the first song starts");
    f.app->setProperty("playerMinimized", true);
    f.player->seek(35);
    waitUntil(
        [&] { return f.player->sampledPositionSeconds().value_or(0) >= 34; }, "the song has played enough to rejoin");
    f.player->setFileAudioDelayMs(100);
    f.player->setSubtitleDelayMs(-225);
    f.hold("resolve:m0");
    AppControllerTestAccess::interruptStream(*f.player);
    waitUntil([&] { return f.heldCalls("resolve:m0") == 1; }, "the first song reconnects");
    AppControllerTestAccess::expireTransition(*f.app);
    require(f.app->property("playbackTransition").toBool(), "reconnecting past the surface deadline keeps the bar");
    f.release("resolve:m0");
    waitUntil([&] { return f.player->playbackStarted(); }, "the first song returns");
    require(f.player->fileAudioDelayMs() == 100 && f.player->subtitleDelayMs() == -225,
        "a broken stream rejoins with both file delays");
    f.hold("resolve:m1");
    f.hold("resolve:m2");
    f.player->seek(59.5);
    waitUntil([&] { return f.heldCalls("resolve:m1") == 1; }, "the first song ends");
    const auto gap = [&] { return !f.player->visible() && f.app->property("playbackTransition").toBool(); };
    require(gap(), "the bar stays while the next song loads");
    f.app->stepLocalPlaybackQueue(1);
    waitUntil([&] { return f.heldCalls("resolve:m2") == 1; }, "Next skips the loading song");
    require(gap(), "Next between songs keeps the bar");
    f.setMedia(media, { "m2" }); // The previous song will no longer play.
    f.app->stepLocalPlaybackQueue(-1);
    waitUntil([&] { return f.heldCalls("resolve:m1") == 2; }, "Previous goes back to the loading song");
    require(gap(), "Previous between songs keeps the bar");
    QObject::connect(f.app.get(), &AppController::playbackRetryMessageChanged, [&] {
        if (!f.retryMessage().isEmpty())
            f.app->stepLocalPlaybackQueue(1);
    });
    f.release("resolve:m1");
    waitUntil([&] { return f.heldCalls("resolve:m2") == 2; }, "the failed song is skipped");
    require(gap(), "skipping a failed song keeps the bar");
    f.app->stopPlayback();
    f.release("resolve:m2");
    require(!gap() && !f.app->playbackStarting(), "Stop closes the bar and cancels the pending song");
}

void groupTrackTransitions()
{
    Fixture f;
    f.setMedia(f.enableAudio(), { "m1", "m2" });
    f.app->playItemId(f.scoped("m1"));
    waitUntil([&] { return f.player->fileLoaded(); }, "the first track starts");
    f.app->setProperty("playerMinimized", true);
    f.app->group()->joinGroup(f.scoped("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "the listener joins a group");
    const auto transition = [&] { return f.app->property("playbackTransition").toBool(); };
    f.app->playQueue()->playNow(f.movies(3), 2, false);
    // A fast reply can make the new player visible before the signal returns.
    f.hold("resolve:m2");
    emit f.app->group()->queuePlaybackRequested(0);
    require(!f.player->visible() && transition(), "the bar stays up while the group switches tracks");
    f.release("resolve:m2");
    waitUntil([&] { return f.player->fileLoaded() && f.player->playbackItemId() == f.scoped("m2") && !transition(); },
        "the group track opens and ends the transition");
    emit f.player->playbackStopped(f.scoped("m2"), 600'000'000, true, true, 0, true);
    require(transition(), "at the end of a track the bar waits for the group");
    const QVariantList entries { QVariantMap { { "entryId", "first" }, { "itemId", "m1" } },
        QVariantMap { { "entryId", "last" }, { "itemId", "m2" } } };
    for (const QString mode : { "RepeatAll", "RepeatOne", "RepeatNone" }) {
        f.app->group()->handleEvent(
            f.account, { { "type", "queue" }, { "items", entries }, { "index", 1 }, { "repeatMode", mode } });
        require(f.app->group()->hasEntry("last"), "the group supplied the track order");
        emit f.player->playbackStopped(f.scoped("m2"), 600'000'000, true, true, 0, true);
        require(transition() == (mode != "RepeatNone"), "only repeat keeps the bar after the last group track");
    }
    f.app->stopPlayback();
}

void replaceMinimizedAudio()
{
    Fixture f;
    f.setMedia(f.enableAudio(), { QStringLiteral("m1"), QStringLiteral("m2") });
    f.play(20, "AudioBook");
    f.app->setProperty("playerMinimized", true);
    int expansions = 0;
    QObject::connect(f.app.get(), &AppController::expandPlayerRequested, [&] { ++expansions; });
    qint64 stoppedAt = 0;
    QObject::connect(f.player.get(), &PlayerController::playbackStopped, [&](const QString& id, qint64 ticks) {
        if (id == f.scoped("m1"))
            stoppedAt = ticks;
    });
    f.app->playItemId(f.scoped("m2"));
    waitUntil(
        [&] {
            return f.player->fileLoaded() && f.player->playbackItemId() == f.scoped("m2")
                && f.reports().contains("stop");
        },
        "a new selection replaces the book and reports its stop");
    require(expansions == 1 && stoppedAt >= 190'000'000, "a new Play opens the player and keeps the book's position");
    auto next = f.movies(2).back();
    next.itemType = "Audio";
    f.app->playQueue()->addToQueue(next);
    f.app->stepLocalPlaybackQueue(1);
    waitUntil([&] { return f.player->fileLoaded() && f.player->playbackItemId() == next.id; }, "next song starts");
    require(expansions == 1, "stepping the queue stays minimized");
    f.remotePlay({ "m2", "m1" }, "now");
    const auto loaded
        = [&](const QString& id) { return f.player->fileLoaded() && f.player->playbackItemId() == f.scoped(id); };
    waitUntil([&] { return loaded("m2"); }, "the phone starts a new list");
    const bool opened = expansions == 2;
    for (const QString command : { "next", "previous" }) {
        emit f.hub->accountEvent(f.account, "remote", { { "command", command } });
        waitUntil([&] { return loaded(command == "next" ? "m1" : "m2"); }, "the phone steps through the list");
    }
    require(opened && expansions == 2, "only the new list from the phone opens the player");
    f.app->stopPlayback();
}

void failedQualityChangeKeepsPlaying()
{
    Fixture f;
    f.enableAudio();
    f.app->playItemId(f.scoped("m1"));
    waitUntil([&] { return f.player->fileLoaded(); }, "provider audio starts");
    f.player->setPaused(true);
    waitUntil([&] { return f.player->paused(); }, "the player acknowledges pause before the quality change");
    f.player->setFileAudioDelayMs(125);
    f.setMedia({});
    f.app->selectStreamingQuality(1'000'000, 0);
    waitUntil([&] { return !f.busy() && f.errorToasts == 1; }, "quality negotiation reports its failure");
    require(f.retryMessage().isEmpty() && f.player->sessionActive() && f.player->errorText().isEmpty(),
        "a failed quality change reports a plain error over the still active session");
    f.app->retryPlayback();
    require(!f.busy() && f.player->paused() && f.player->fileAudioDelayMs() == 125
            && f.stats().value("resolved").toList().size() == 2,
        "retry cannot restart the paused stream or discard its delay");
    require(f.app->streamingQualityOptions().front().toMap().value("selected").toBool(),
        "a rejected quality restores the previous override");
    f.app->stopPlayback();
}

void retryUsesTrackDefaults(bool failLoad, bool minimized)
{
    Fixture f;
    f.app->setProperty("playerMinimized", minimized); // Then a toast has the retry, else the dialog.
    const auto media = f.enableAudio();
    f.setMedia(media, { QStringLiteral("m1"), QStringLiteral("m2") });
    // What another film played says nothing about this one.
    f.app->playItemId(f.scoped("m2"));
    waitUntil([&] { return f.player->fileLoaded() && !f.busy(); }, "another film plays");
    f.player->awaitTracks({ 3, 7 });
    f.setMedia(failLoad ? QUrl::fromLocalFile(f.directory.filePath("missing.wav")).toString() : QString());
    f.set("m1", { { "played", true } });
    f.app->playQueue()->playNow(f.movies(2), 1, false);
    f.app->playQueueItem(1);
    waitUntil(
        [&] { return minimized ? !f.retryMessage().isEmpty() : !f.app->property("playProblem").toMap().isEmpty(); },
        "failed negotiation or load offers retry");
    f.setMedia(media);
    if (minimized)
        f.app->retryPlayback();
    else
        f.app->retryPlay();
    waitUntil([&] { return f.player->sessionActive() && f.player->playbackItemId() == f.scoped("m1"); },
        "the retry negotiates successfully");
    const auto& session = AppControllerTestAccess::session(*f.player);
    require(!session.restoreStreams.any() && session.audioStreamIndex == -1 && session.subtitleStreamIndex == -1,
        "retry before track selection leaves both indexes to defaults and remembered preferences");
    require(session.played, "a session knows the mark its item had");
    f.app->stopPlayback();
}

void remoteStartInGroup()
{
    for (const auto& [ticks, expected] : { std::pair { "100000000", "100000000" }, std::pair { "700000000", "0" } }) {
        Fixture f;
        f.app->group()->joinGroup(f.scoped("room"));
        waitUntil([&] { return f.app->group()->enabled(); }, "join before receiving a remote play");
        emit f.hub->accountEvent(f.account, "remote",
            { { "command", "play" }, { "itemIds", QVariantList { "m1" } }, { "positionTicks", ticks } });
        const auto starts = [&] { return f.stats().value("groupStarts").toStringList(); };
        waitUntil([&] { return !starts().isEmpty(); }, "the group receives the remote start");
        require(starts().first() == expected, "a remote start must fit the group's film");
    }
}

void groupKeepsItsCut()
{
    Fixture f;
    f.enableAudio();
    f.app->group()->joinGroup(f.scoped("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "join the group for a shared film");
    auto movies = f.movies(2);
    auto& movie = movies.back();
    MediaSourceInfo version;
    version.id = "original";
    version.runtimeTicks = movie.runtimeTicks;
    movie.mediaSources.append(version);
    version.id = "longer";
    version.runtimeTicks *= 2;
    movie.mediaSources.append(version);
    f.hub->chooseVersion(movie, 1, &f.database);
    f.app->playQueue()->playNow(movies, 1, false);
    emit f.app->group()->queuePlaybackRequested(100'000'000);
    waitUntil([&] { return f.player->fileLoaded(); }, "group playback starts");
    require(f.stats().value("resolved").toList().first() == "m1@100000000"
            && AppControllerTestAccess::session(*f.player).mediaSourceId == "original",
        "the group's timeline wins");
}

void groupRestoresFailedQuality()
{
    Fixture f;
    f.enableAudio();
    f.app->group()->joinGroup(f.scoped("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "quality fixture joins the group");
    f.app->playQueue()->playNow(f.movies(2), 1, false);
    emit f.app->group()->queuePlaybackRequested(0);
    waitUntil([&] { return f.player->fileLoaded(); }, "group audio starts");
    const auto missing = QUrl::fromLocalFile(f.directory.filePath("missing.wav")).toString();
    f.setMedia(missing);
    f.app->selectStreamingQuality(1'000'000, 0);
    waitUntil([&] { return !f.busy() && !f.player->sessionActive(); }, "replacement fails to load");
    require(f.app->group()->enabled() && f.retryMessage().isEmpty() && !f.app->playbackRetrying()
            && f.app->streamingQualityOptions().front().toMap().value("selected").toBool()
            && f.stats().value("resolved").toList().size() == 2,
        "a group restores the original quality without restarting independently");
}

void retryPlaybackPreservesPositionLiveEdgeAndQueue()
{
    Fixture f;
    f.app->setProperty("playerMinimized", true); // The toast's retry; the dialog has its own.
    // 1. Item in the middle of a queue keeps queue, index, and saved position.
    auto queueItems = f.movies(3);
    queueItems[1].resumeTicks = 123'000'000;
    f.app->playQueue()->playNow(queueItems, 1, false);
    f.app->playQueueItem(1);
    waitUntil([&] { return f.errorToasts == 1; }, "middle queue item fails initial resolve");
    require(f.current() == QStringLiteral("m1") && f.app->playQueue()->currentIndex() == 1
            && f.queue() == QStringList({ QStringLiteral("m0"), QStringLiteral("m1"), QStringLiteral("m2") }),
        "queue and currentIndex stay on the middle item after failure");

    require(!f.player->sessionActive() && f.retryMessage() == f.player->errorText() && !f.retryMessage().isEmpty(),
        "the failed provider negotiation offers its error in the retry toast after the player closes");
    f.hold(QStringLiteral("resolve:m1"));
    f.app->retryPlayback();
    f.app->retryPlayback();
    waitUntil([&] { return f.heldCalls(QStringLiteral("resolve:m1")) > 0; }, "retry reaches the provider");
    require(f.app->playbackRetrying() && f.retryMessage().isEmpty() && f.heldCalls(QStringLiteral("resolve:m1")) == 1,
        "an outstanding retry has no button and a second press cannot negotiate twice");
    f.release(QStringLiteral("resolve:m1"));
    waitUntil([&] { return !f.busy(); }, "manual retry settles");
    require(!f.app->playbackRetrying() && !f.retryMessage().isEmpty()
            && f.stats().value("resolved").toStringList().last() == "m1@123000000",
        "the failed retry keeps the original resume point and offers another attempt");

    // A break further into the same item supersedes its original resume point.
    emit f.player->playbackLoadFailed(
        f.scoped(QStringLiteral("m1")), 250'000'000, QStringLiteral("Stream lost"), false, std::nullopt, false);
    require(!f.app->playbackRetrying() && !f.retryMessage().isEmpty(), "a broken stream offers a manual retry");
    require(QMetaObject::invokeMethod(f.app.get(), "retryPlayback"), "AppController exposes retryPlayback()");
    waitUntil([&] { return !f.busy() && !f.retryMessage().isEmpty(); }, "manual retry re-resolves the failed item");
    const QStringList resolvedAfterQueue = f.stats().value(QStringLiteral("resolved")).toStringList();
    require(resolvedAfterQueue.last() == QStringLiteral("m1@250000000"),
        "manual retry restarts the same middle queue item at the same position");
    require(f.app->playQueue()->currentIndex() == 1
            && f.queue() == QStringList({ QStringLiteral("m0"), QStringLiteral("m1"), QStringLiteral("m2") }),
        "manual retry preserves queue order and current index");

    // 2. Automatic codec fallback sets playbackRetrying until it gives up.
    int extraToasts = 0;
    const auto notice
        = QObject::connect(f.app.get(), &AppController::toastMessage, [&](const QString&, bool) { ++extraToasts; });
    f.hold(QStringLiteral("resolve:m1"));
    emit f.player->playbackLoadFailed(
        f.scoped(QStringLiteral("m1")), 250'000'000, QStringLiteral("Unsupported codec"), true, std::nullopt, false);
    waitUntil([&] { return f.heldCalls(QStringLiteral("resolve:m1")) == 1; }, "codec fallback auto-retry started");
    require(f.app->property("playbackRetrying").toBool(), "playbackRetrying is true while Spool retries on its own");
    QObject::disconnect(notice);
    require(extraToasts == 0 && !f.app->property("busyText").toString().isEmpty(),
        "codec fallback explains itself in the busy notice without queuing a stale toast");
    f.release(QStringLiteral("resolve:m1"));
    waitUntil([&] { return !f.retryMessage().isEmpty(); }, "codec fallback attempt fails");
    require(!f.app->property("playbackRetrying").toBool(), "playbackRetrying clears once auto-retry fails");

    // 3. Live channel retries at position 0 (live edge).
    f.app->playQueue()->playNow(QCoro::waitFor(f.hub->fetchItemsByIds({ f.scoped("ch1") })), 0, false);
    // A quick failure would already offer the new channel's retry.
    f.hold("resolve:ch1");
    f.app->playQueueItem(0);
    require(f.retryMessage().isEmpty(), "a different play immediately retires the previous retry action");
    waitUntil([&] { return f.heldCalls("resolve:ch1") == 1; }, "the live channel is being resolved");
    f.release("resolve:ch1");
    waitUntil([&] { return !f.busy() && !f.retryMessage().isEmpty(); }, "live channel fails initial resolve");
    require(QMetaObject::invokeMethod(f.app.get(), "retryPlayback"), "live retry invokes retryPlayback()");
    waitUntil([&] { return !f.busy() && !f.retryMessage().isEmpty(); }, "live channel retry re-resolves");
    const QStringList resolvedAfterLive = f.stats().value(QStringLiteral("resolved")).toStringList();
    require(resolvedAfterLive.last() == QStringLiteral("ch1@0"), "live channel retry starts at live edge (0)");

    f.hold("resolve:ch1");
    f.app->retryPlayback();
    waitUntil([&] { return f.heldCalls("resolve:ch1") == 1; }, "manual tune is held");
    f.app->stopPlayback();
    require(!f.app->playbackRetrying() && !f.busy(), "Stop cancels a manual retry");
    f.release("resolve:ch1");
    f.app->playQueue()->playNow(f.movies(3), 2, false);
    f.app->playQueueItem(2);
    waitUntil([&] { return !f.busy() && !f.retryMessage().isEmpty(); }, "the new playback attempt fails");
    f.leaves(f.account, AccountData::Forget);
    require(f.retryMessage().isEmpty(), "signing out dismisses retry");
    f.app->retryPlayback();
    require(!f.busy(), "a dismissed retry cannot reopen a signed-out source");
}

void groupOwnsPlaybackRetry()
{
    Fixture f;
    f.app->setProperty("playerMinimized", true); // Then a toast has the retry.
    f.app->playQueue()->playNow(f.movies(2), 1, false);
    f.app->playQueueItem(1);
    waitUntil([&] { return f.errorToasts == 1; }, "the provider refuses playback before joining");
    f.app->setProperty("playerMinimized", false);
    f.app->group()->joinGroup(f.scoped("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "the fixture joins the group");
    require(f.retryMessage().isEmpty(), "joining the group dismisses a previous solo retry");
    f.app->retryPlayback();
    require(!f.busy() && !f.app->playbackRetrying(), "group playback cannot be retried independently");
    emit f.player->playbackInterrupted(f.scoped("m1"), 150'000'000, true, std::nullopt, false);
    require(!f.app->playbackRetrying() && f.retryMessage().isEmpty() && f.errorToasts == 2,
        "group interruptions show a plain error without a local retry");
}

void playlistEpisode()
{
    Fixture f;
    f.set("m0", { { "type", "Episode" }, { "seriesId", "show" }, { "season", 1 }, { "episode", 1 } });
    openPlaylist(f);
    waitUntil([&] { return f.gridShows("m1"); }, "the playlist opens");
    f.app->playFromModel(f.app->browse()->items(), 0);
    waitUntil([&] { return !f.busy(); }, "the episode play settles");
    require(f.queue().size() == 20 && f.queue().at(1) == "m1", "an episode keeps its playlist successor");
}

void emptyLastPage(bool episode)
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 101 } }));
    if (episode) {
        f.set("m99", { { "type", "Episode" }, { "seriesId", "show" }, { "season", 1 }, { "episode", 1 } });
        f.set("m100", { { "type", "Episode" }, { "seriesId", "show" }, { "season", 1 }, { "episode", 2 } });
    }
    bool ended = false;
    QObject observer;
    QObject::connect(f.app.get(), &AppController::toastMessage, &observer,
        [&](const QString& text, bool) { ended |= text == AppController::tr("End of queue."); });
    openPlaylist(f);
    waitUntil([&] { return f.gridShows("m99"); }, "the first page opens");
    QCoro::waitFor(f.hub->call(f.account, "setMissingPage", { { "enabled", true } }));
    f.hold("browse");
    f.app->playFromModel(f.app->browse()->items(), 99);
    waitUntil([&] { return f.current() == "m99" && f.heldCalls("browse") == 1; }, "the final page is pending");
    QMetaObject::invokeMethod(f.app.get(), "playQueueNext");
    f.release("browse");
    if (episode)
        waitUntil([&] { return f.current() == "m100"; }, "Next on an empty final page finds the series successor");
    else
        waitUntil([&] { return ended && f.current() == "m99"; }, "Next at the last film explains the end of the queue");
}

void pageBoundary(bool offline)
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 305 } }));
    openPlaylist(f);
    waitUntil([&] { return f.gridShows("m99"); }, "the last row of the first page is available");
    const auto before = f.browses();
    f.hold("browse");
    // Otherwise the fixture refuses the next film while the page retry waits.
    f.hold("resolve:m101");
    f.app->playFromModel(f.app->browse()->items(), 99);
    waitUntil([&] { return f.current() == "m99" && f.heldCalls("browse") == 1; }, "page two is pending");
    QMetaObject::invokeMethod(f.app.get(), "playQueueNext");
    QMetaObject::invokeMethod(f.app.get(), "playQueueNext");
    if (offline)
        f.position(0, true);
    bool warned = false;
    QObject observer;
    QObject::connect(f.app.get(), &AppController::toastMessage, &observer, [&](const QString& text, bool) {
        warned |= text == AppController::tr("Could not load the rest of the queue.");
    });
    QElapsedTimer outage;
    outage.start();
    f.release("browse");
    if (offline) {
        waitUntil([&] { return warned; }, "a failed page is reported");
        require(outage.elapsed() >= 1000, "a brief outage gets time to clear before retrying");
        // Home can refresh its first page during the retry delay.
        auto pages = f.stats().value("browses").toList().mid(before);
        pages.removeAll(0);
        require(pages == QVariantList { 100, 200, 200 }, "retry the failed third page once");
        require(f.queue().size() == 200 && f.current() == "m101", "keep the loaded rows and the remembered steps");
    } else {
        waitUntil([&] { return f.queue().size() == 305; }, "the whole list arrives");
        require(f.current() == "m101", "every Next at the edge counts");
    }
    f.release("resolve:m101");
}

void longPlaylist()
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 305 } }));
    openPlaylist(f);
    waitUntil([&] { return f.gridShows("m5"); }, "the first page opens");
    f.hold("browse");
    f.app->playFromModel(f.app->browse()->items(), 5);
    waitUntil([&] { return f.current() == "m5"; }, "the selected row starts before the next page arrives");
    waitUntil([&] { return f.heldCalls("browse") == 1; }, "a background page is underway");
    emit f.hub->accountEvent(f.account, "remote", { { "command", "next" } });
    waitUntil([&] { return f.current() == "m6"; }, "remote Next steps inside the list");
    f.release("browse");
    waitUntil([&] { return f.queue().size() == 305; }, "all pages reach the queue");
    require(f.current() == "m6" && f.queue().at(100) == "m100" && f.queue().last() == "m304",
        "background pages preserve order and the current row");
    waitUntil([&] { return !f.busy(); }, "play settles");

    f.hold("browse");
    f.app->playModel(f.app->browse()->items(), true);
    waitUntil([&] { return f.heldCalls("browse") == 1; }, "shuffle requests more rows");
    const auto first = f.current();
    bool intermediate = false;
    QObject observer;
    QObject::connect(f.app->playQueue(), &PlayQueueController::queueChanged, &observer, [&] {
        const int rows = f.app->playQueue()->count();
        intermediate |= rows > 100 && rows < 305;
    });
    f.release("browse");
    waitUntil([&] { return f.queue().size() == 305; }, "shuffle fills the queue");
    require(f.queue().first() == first && f.queue().indexOf("m304") >= 0
            && f.queue().mid(1, 99).filter(QRegularExpression(QStringLiteral("^m[0-9]{3}$"))).size() > 0,
        "shuffle keeps the current track and mixes new rows into the rest");
    require(!intermediate, "shuffle publishes the remaining pages together");
    waitUntil([&] { return !f.busy(); }, "shuffle settles");

    f.hold("browse");
    f.app->playModel(f.app->browse()->items(), false);
    waitUntil([&] { return f.heldCalls("browse") == 1; }, "another list starts to fill");
    f.app->playQueue()->clear();
    f.release("browse");
    f.stats();
    require(f.queue().isEmpty(), "a late page cannot repopulate a cleared queue");
}

void stopDuringShuffle()
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 305 } }));
    openPlaylist(f);
    waitUntil([&] { return f.gridShows("m5"); }, "the playlist opens");
    f.hold("page3");
    f.app->playModel(f.app->browse()->items(), true);
    waitUntil([&] { return f.heldCalls("page3") == 1; }, "the third page is delayed");
    f.app->stopPlayback();
    f.release("page3");
    f.stats();
    require(f.queue().size() == 200, "stopping preserves the shuffled pages received before Stop");
}

void longGroupPlaylist()
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 305 } }));
    openPlaylist(f);
    waitUntil([&] { return f.gridShows("m5"); }, "the playlist opens");
    f.app->group()->joinGroup(f.scoped("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "the group joins");
    f.app->playFromModel(f.app->browse()->items(), 5);
    waitUntil([&] { return !f.stats().value("queues").toList().isEmpty(); }, "the group receives the list");
    const auto queues = f.stats().value("queues").toList();
    require(queues.size() == 1 && queues.first().toInt() == 305, "one group command carries the entire playlist");
}

void lateAlbumTrack()
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 305 } }));
    f.set("m231", { { "type", "Audio" }, { "albumId", "album" } });
    MovieGridModel shelf(f.ledger);
    shelf.setMovies(QCoro::waitFor(f.hub->fetchItemsByIds({ f.scoped("m231") })));
    f.hold("browse");
    f.app->playFromModel(&shelf, 0);
    waitUntil([&] { return f.current() == "m231"; }, "a late song starts without waiting for its album");
    f.release("browse");
    waitUntil([&] { return f.queue().size() == 305; }, "album pages around a late song join the queue");
    require(f.app->playQueue()->currentIndex() == 231 && f.queue().at(232) == "m232",
        "a song beyond the first two pages has the right neighbours");
}

void songBeyondServerSearchLimit()
{
    QTemporaryDir music;
    require(music.isValid(), "a local folder");
    for (int i = 1; i <= 20002; ++i) {
        QFile file(music.filePath(QStringLiteral("%1 Song.mp3").arg(i)));
        require(file.open(QIODevice::WriteOnly) && file.write("song") == 4, "a local song");
    }
    LocalProvider local("local-music", { music.path() }, nullptr, {}, music.filePath("state"));
    local.scan();
    Fixture f;
    f.hub->addSource(&local);
    const auto found = QCoro::waitFor(local.searchItems("20001 Song"));
    require(found.size() == 1, "the song is in the folder");
    MovieGridModel shelf(f.ledger);
    shelf.setMovies(QCoro::waitFor(f.hub->fetchItemsByIds({ f.hub->scoped(local.id(), found.front().id) })));
    f.app->playFromModel(&shelf, 0);
    auto *queue = f.app->playQueue();
    waitUntil([&] { return queue->count() > 1 && queue->canGoNext(); }, "a known folder continues past page 200");
    require(queue->itemAt(queue->currentIndex() + 1).title == "20002 Song", "the next song follows");
}

void songBeyondTheLimit()
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 5300 } }));
    f.set("m5200", { { "type", "Audio" }, { "albumId", "album" } });
    MovieGridModel shelf(f.ledger);
    shelf.setMovies(QCoro::waitFor(f.hub->fetchItemsByIds({ f.scoped("m5200") })));
    f.app->playFromModel(&shelf, 0);
    waitUntil([&] { return f.queue().size() > 1 && f.queue().last() == "m5299"; }, "a song far down finds its folder");
    const auto rows = f.queue();
    const int at = f.app->playQueue()->currentIndex();
    require(f.current() == "m5200" && rows.size() <= 5000 && at >= 1000 && rows.at(at - 1) == "m5199"
            && rows.at(at + 1) == "m5201",
        "the songs around it join the queue");
}

// The album does not hold the song it is said to be on.
void songThatIsNotThere()
{
    for (const auto& [how, most] :
        { std::pair("repeats", 2), std::pair("past", 10), std::pair("huge", 200), std::pair("endless", 200) }) {
        Fixture f;
        f.set("m1", { { "type", "Audio" }, { "albumId", "album" } });
        QCoro::waitFor(f.hub->call(f.account, "setLost", { { "how", how } }));
        MovieGridModel shelf(f.ledger);
        shelf.setMovies(QCoro::waitFor(f.hub->fetchItemsByIds({ f.scoped("m1") })));
        f.app->playFromModel(&shelf, 0);
        waitUntil([&] { return f.browses() > 0; }, "the album of the song is read");
        qsizetype asked = 0;
        waitUntil(
            [&] {
                const auto before = std::exchange(asked, f.browses());
                SpoolTests::waitForEvent([] { return false; }, 500);
                return f.browses() == before;
            },
            "the search ends");
        std::cout << "pages read for a song that is not there (" << how << "): " << asked << "\n";
        require(asked <= most, "a song that is not there is not looked for without end");
        require(f.queue() == QStringList { "m1" }, "and plays alone");
    }
}

void queueingSaysSo()
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 205 } }));
    QStringList said;
    QObject observer;
    QObject::connect(
        f.app.get(), &AppController::toastMessage, &observer, [&](const QString& text, bool) { said.append(text); });
    MovieItem list;
    list.id = f.scoped("list");
    list.title = "Long List";
    list.itemType = "Playlist";
    f.hold("page3");
    f.app->addToQueueFromItem(list);
    f.app->addToQueueFromItem(list);
    waitUntil([&] { return f.heldCalls("page3") > 0; }, "a long list is on its way");
    require(said == QStringList { AppController::tr("Adding %1…").arg("Long List") }, "the press is answered at once");
    f.release("page3");
    waitUntil([&] { return f.queue().size() >= 205; }, "the list is queued");
    SpoolTests::waitForEvent([] { return false; }, 300);
    require(f.queue().size() == 205, "a second press while it loads adds nothing");
    require(said.size() == 2 && said.last() == AppController::tr("Added to the queue."), "its end is said");
    f.app->addToQueueFromItem(list);
    waitUntil([&] { return f.queue().size() == 410; }, "it can be added again afterwards");
}

void queueHasRoomFor(bool group)
{
    Fixture f;
    const int limit = group ? 1000 : 5000;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", limit + 150 } }));
    QStringList said;
    QObject observer;
    QObject::connect(
        f.app.get(), &AppController::toastMessage, &observer, [&](const QString& text, bool) { said.append(text); });
    if (group) {
        f.app->group()->joinGroup(f.scoped("room"));
        waitUntil([&] { return f.app->group()->enabled(); }, "the group joins");
    }
    MovieItem list;
    list.id = f.scoped("list");
    list.itemType = "Playlist";
    f.app->addToQueueFromItem(list);
    const auto cut = AppController::tr("The queue is full. Only the first %1 were added.").arg(limit);
    waitUntil([&] { return said.contains(cut); }, "a list that is too long says so");
    if (group) {
        waitUntil([&] { return !f.stats().value("queues").toList().isEmpty(); }, "the group hears of it");
        require(f.stats().value("queues").toList() == QVariantList { limit }, "a group gets no more than it can hold");
        return;
    }
    require(f.queue().size() == limit && f.queue().last() == "m4999", "the queue ends at its limit");
    f.app->addToQueueFromItem(list);
    waitUntil([&] { return f.app->property("errorText").toString() == AppController::tr("The queue is full."); },
        "a full queue takes no more");
    require(f.queue().size() == limit, "and stays as it is");
}

void lostPageOfAList()
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 305 } }));
    f.hold("page3");
    const auto before = f.browses();
    MovieItem list;
    list.id = f.scoped("list");
    list.itemType = "Playlist";
    f.app->addToQueueFromItem(list);
    waitUntil([&] { return f.heldCalls("page3") == 1; }, "the third page is on its way");
    f.position(0, true);
    f.release("page3");
    waitUntil([&] { return f.stats().value("browses").toList().mid(before).contains(300); }, "the fourth page fails");
    f.position(0, false);
    waitUntil([&] { return f.queue().size() == 305; }, "a lost page is asked for again");
    QString error;
    try {
        QCoro::waitFor(f.hub->fetchPlayableList("deadbeef:list", "Playlist", "test"));
    } catch (const std::exception& problem) {
        error = QString::fromUtf8(problem.what());
    }
    require(error == "source_unavailable", "a list of an account that is gone is not an empty one");
}

void sameListAgain()
{
    Fixture f;
    QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 105 } }));
    openPlaylist(f);
    waitUntil([&] { return f.gridShows("m5"); }, "the playlist opens");
    auto *queue = f.app->playQueue();
    f.app->playFromModel(f.app->browse()->items(), 5);
    waitUntil([&] { return f.queue().size() == 105 && !f.busy(); }, "the playlist plays");
    queue->setRepeatMode("RepeatAll");
    f.app->playFromModel(f.app->browse()->items(), 7);
    waitUntil([&] { return f.queue().size() == 105 && f.current() == "m7" && !f.busy(); }, "another row plays");
    require(queue->repeatMode() == "RepeatAll" && !queue->shuffled(), "another row of the same list keeps repeat");
    queue->setShuffled(true);
    f.app->playFromModel(f.app->browse()->items(), 9);
    waitUntil([&] { return f.queue().size() == 105 && f.current() == "m9" && !f.busy(); }, "a third row plays");
    require(queue->repeatMode() == "RepeatAll" && queue->shuffled(), "and shuffle");
    f.app->playModel(f.app->browse()->items(), false);
    waitUntil([&] { return f.queue().size() == 105 && f.current() == "m0" && !f.busy(); }, "Play starts the list");
    require(!queue->shuffled(), "the Play button plays in order");
    queue->setShuffled(true);
    MovieGridModel shelf(f.ledger);
    shelf.setMovies(f.movies(1));
    f.app->playFromModel(&shelf, 0);
    waitUntil([&] { return f.queue().size() == 1 && !f.busy(); }, "a film alone plays");
    require(queue->repeatMode() == "RepeatNone" && !queue->shuffled(), "another list ends both");
}

void seriesRewatch()
{
    Fixture f;
    f.set("m0",
        { { "type", "Episode" }, { "seriesId", "show" }, { "season", 1 }, { "episode", 12 }, { "played", true },
            { "datePlayed", "2026-12-01T10:00:00Z" } });
    f.set("m1",
        { { "type", "Episode" }, { "seriesId", "show" }, { "episode", 13 }, { "played", true },
            { "datePlayed", "2026-12-02T10:00:00Z" }, { "resumeTicks", "150000000" } });
    f.app->playEpisodicContainer(f.scoped("show"));
    waitUntil([&] { return !f.stats().value("resolved").toStringList().isEmpty(); }, "series Play asks for a stream");
    require(
        f.queue() == QStringList({ "m0", "m1" }) && f.stats().value("resolved").toStringList().last() == "m1@150000000",
        "an episode without a season stays in the run and resumes on a rewatch");
}

void specialQueues()
{
    Fixture f;
    f.set("m0", { { "type", "Episode" }, { "seriesId", "show" }, { "episode", 1 } });
    for (int i = 1; i <= 4; ++i)
        f.set(QStringLiteral("m%1").arg(i),
            { { "type", "Episode" }, { "seriesId", "show" }, { "season", i % 2 }, { "episode", (i + 1) / 2 } });
    const auto show = f.scoped("show");
    const auto rows = QCoro::waitFor(f.hub->fetchEpisodes(show));
    require(rows.size() == 5 && rows[0].id == f.scoped("m1") && rows[1].id == f.scoped("m3")
            && rows[2].id == f.scoped("m0") && rows[3].id == f.scoped("m2") && rows[4].id == f.scoped("m4"),
        "the catalog puts unknown seasons before specials and keeps each run in provider order");
    f.app->playEpisodicContainer(show);
    waitUntil([&] { return !f.busy() && f.current() == "m1"; }, "series play starts with the first numbered season");
    require(f.queue() == QStringList({ "m1", "m3", "m0" }), "regular playback ends before specials");
    MovieGridModel list(f.ledger);
    list.setMovies(rows);
    f.app->playFromModel(&list, 3);
    waitUntil([&] { return !f.busy() && f.current() == "m2"; }, "special play settles");
    require(f.queue() == QStringList({ "m2", "m4" }), "a deliberately played special stays among specials");
}

void replayEpisodes(bool fromSeries)
{
    Fixture f;
    const auto media = f.enableAudio();
    for (int i = 0; i < 3; ++i)
        f.set(QStringLiteral("m%1").arg(i),
            { { "type", "Episode" }, { "seriesId", "show" }, { "season", 1 }, { "episode", i + 1 },
                { "played", !fromSeries || i == 0 }, { "runtimeTicks", "600000000" } });
    f.setMedia(media, { "m0", "m1", "m2" }, false);
    f.app->settings()->setValue("playback/autoAdvanceEpisodes", true);
    if (fromSeries)
        f.app->playEpisodicContainer(f.scoped("show"));
    else {
        require(f.app->playQueue()->playNow(f.movies(3), 0), "the whole series is queued again");
        f.app->playQueueItem(0);
    }
    const auto playing = [&](const QString& id) {
        waitUntil([&] { return f.player->playbackItemId() == f.scoped(id) && f.player->playbackStarted(); },
            "the chosen episode starts");
    };
    playing(fromSeries ? "m1" : "m0");
    for (const auto& id : fromSeries ? QStringList { "m2" } : QStringList { "m1", "m2" }) {
        f.player->seek(55);
        waitUntil([&] { return f.app->upNextItem().id == f.scoped(id); }, "the next episode is offered in order");
        f.app->playUpNext();
        playing(id);
    }
    f.player->stop();
}

void watchedDuringPlayback(bool manual, bool watchedAgain = false)
{
    Fixture f;
    const auto media = f.enableAudio();
    for (int i = 0; i < 3; ++i)
        f.set(QStringLiteral("m%1").arg(i),
            { { "type", "Episode" }, { "seriesId", "show" }, { "season", 1 }, { "episode", i + 1 },
                { "runtimeTicks", "600000000" } });
    f.setMedia(media, { "m0", "m1", "m2" }, false);
    f.app->settings()->setValue("playback/autoAdvanceEpisodes", true);
    auto *queue = f.app->playQueue();
    require(queue->playNow(f.movies(3), 0, manual), "three episodes are queued");
    f.app->playQueueItem(0);
    waitUntil([&] { return f.player->playbackStarted(); }, "the first episode starts");
    f.set("m1", { { "played", true } });
    f.player->seek(55);
    waitUntil([&] { return !f.app->upNextItem().id.isEmpty(); }, "the next episode is offered");
    const auto expected = f.scoped(manual ? "m1" : "m2");
    require(f.app->upNextItem().id == expected && queue->itemAt(queue->advanceIndex()).id == expected,
        "an episode watched elsewhere is skipped only in an automatic run");
    if (!manual) {
        f.hold("items:m1,m2");
        f.player->setPaused(true);
        waitUntil(
            [&] { return !f.player->positionAdvancing() && f.app->upNextItem().id.isEmpty(); }, "the countdown pauses");
        f.player->setPaused(false);
        waitUntil([&] { return f.heldCalls("items:m1,m2") == 1; }, "the next episodes are checked again");
        require(f.app->upNextItem().id == expected, "the offer stays while the source is answering");
        if (watchedAgain)
            f.set("m2", { { "played", true } });
        f.release("items:m1,m2");
        if (watchedAgain) {
            waitUntil([&] { return queue->advanceIndex() < 0 && f.app->upNextItem().id.isEmpty(); },
                "the answer withdraws the offer when both episodes have been watched");
            f.player->stop();
            return;
        }
    }
    f.app->playUpNext();
    waitUntil([&] { return f.player->playbackItemId() == expected; }, "the offered episode plays next");
    f.player->stop();
}

// Queued beside a playing episode: it starts by itself, in the bar, whatever
// the viewer has said about the automatic next episode.
void queueWhileWatching(bool dismissed)
{
    Fixture f;
    const auto media = f.enableAudio();
    for (int i = 0; i < 3; ++i)
        f.set(QStringLiteral("m%1").arg(i),
            { { "type", "Episode" }, { "seriesId", "show" }, { "season", 1 }, { "episode", i + 1 },
                { "runtimeTicks", "600000000" } });
    f.set("m3", { { "type", "Movie" }, { "runtimeTicks", "600000000" } });
    f.setMedia(media, { "m0", "m1", "m2", "m3" }, false);
    f.app->settings()->setValue("playback/autoAdvanceEpisodes", dismissed);
    auto items = f.movies(4);
    const MovieItem film = items.back();
    items.pop_back();
    auto *queue = f.app->playQueue();
    require(queue->playNow(items, 0), "a series is queued");
    f.app->playQueueItem(0);
    waitUntil([&] { return f.player->playbackStarted(); }, "the episode starts");
    int expansions = 0;
    QStringList toasts;
    QObject::connect(f.app.get(), &AppController::expandPlayerRequested, [&] { ++expansions; });
    QObject::connect(f.app.get(), &AppController::toastMessage, [&](const QString& text) { toasts.append(text); });
    if (dismissed) {
        f.player->seek(55);
        waitUntil([&] { return f.app->upNextItem().id == f.scoped("m1"); }, "the next episode is offered");
        f.app->dismissUpNext();
    }
    f.app->setProperty("playerMinimized", true);
    f.app->addToQueueFromItem(film);
    require(
        toasts == QStringList { QStringLiteral("“%1” plays next.").arg(film.title) }, "the viewer hears when it plays");
    require(f.queue() == QStringList({ "m0", "m3", "m1", "m2" }), "the film comes before the automatic episodes");
    f.app->addToQueueFromItem(items[2]);
    require(toasts.last() == QStringLiteral("“%1” plays after “%2”.").arg(items[2].title, film.title)
            && f.queue() == QStringList({ "m0", "m3", "m2", "m1" }),
        "an episode of the series that is picked too comes right after the film");
    f.player->seek(59.5);
    waitUntil([&] { return f.player->playbackItemId() == film.id && f.player->playbackStarted(); },
        "the queued film starts at the end");
    require(expansions == 0, "without taking the screen");
    f.player->seek(59.5);
    waitUntil([&] { return f.player->playbackItemId() == f.scoped("m2") && f.player->playbackStarted(); },
        "the picked episode follows the film");
    f.player->seek(59.5);
    waitUntil([&] { return !f.player->sessionActive() || f.player->playbackItemId() != f.scoped("m2"); },
        "the picked episode ends");
    if (dismissed)
        waitUntil([&] { return f.player->playbackItemId() == f.scoped("m1"); }, "then the series goes on");
    else
        require(
            !f.player->sessionActive() && !f.app->playbackStarting() && !f.app->property("playbackTransition").toBool(),
            "with automatic episodes off the series does not start again by itself");
    f.app->stopPlayback();
}

void creditsBesideThePages()
{
    Fixture f;
    const auto media = f.enableAudio();
    for (int i = 0; i < 2; ++i)
        f.set(QStringLiteral("m%1").arg(i),
            { { "type", "Episode" }, { "seriesId", "show" }, { "season", 1 }, { "episode", i + 1 },
                { "runtimeTicks", "600000000" } });
    f.setMedia(media, { "m0", "m1" }, false);
    f.app->settings()->setValue("playback/autoAdvanceEpisodes", true);
    require(f.app->playQueue()->playNow(f.movies(2), 0), "two episodes are queued");
    f.app->playQueueItem(0);
    waitUntil([&] { return f.player->playbackStarted(); }, "the episode starts");
    MediaSegment credits;
    credits.id = credits.type = QStringLiteral("Outro");
    credits.startTicks = playbackPositionTicks(20);
    credits.endTicks = playbackPositionTicks(60);
    f.player->setMediaSegments(f.player->playbackItemId(), { credits });
    f.player->seek(22);
    waitUntil([&] { return f.app->upNextHasCredits(); }, "the credits offer the next episode");
    f.app->setProperty("playerMinimized", true);
    f.player->seek(24);
    waitUntil([&] { return !f.player->seeking() && f.player->positionSeconds() > 24.3; }, "the credits go on");
    require(!f.app->upNextHasCredits() && f.app->upNextItem().id.isEmpty(),
        "beside the pages nothing cuts the credits short");
    f.app->setProperty("playerMinimized", false);
    waitUntil([&] { return f.app->upNextHasCredits(); }, "back in the full player the offer returns");
    f.app->stopPlayback();
}

enum class PendingCase { RemoveAddition, RemoteNext, RemoveSource, PageBoundary, RemoveCurrent, Download };

void pendingPlay(PendingCase scenario)
{
    Fixture f;
    auto& app = *f.app;
    auto& queue = *app.playQueue();
    const auto media = f.enableAudio();
    const auto playing
        = [&](const QString& id) { return f.player->playbackStarted() && f.player->playbackItemId() == f.scoped(id); };
    if (scenario == PendingCase::PageBoundary) {
        QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 105 } }));
        f.setMedia(media, { "m98", "m99", "m100" });
        openPlaylist(f);
        waitUntil([&] { return f.gridShows("m99"); }, "the first page arrives");
        f.hold("browse");
        f.hold("resolve:m99");
        app.playFromModel(app.browse()->items(), 98);
        waitUntil([&] { return playing("m98") && f.heldCalls("browse"); }, "the page is still loading");
        app.playQueueNext();
        waitUntil([&] { return f.heldCalls("resolve:m99"); }, "the last song is opening");
        app.playQueueNext();
        f.release("browse");
        waitUntil([&] { return f.heldCalls("resolve:m99") > 1 || playing("m100"); }, "both steps settle");
        require(playing("m100"), "the second Next crosses the page boundary");
        f.release("resolve:m99");
    } else {
        const auto other = scenario == PendingCase::RemoveAddition || scenario == PendingCase::RemoveSource
            ? f.addServer()
            : QString();
        if (scenario == PendingCase::Download) {
            for (int i = 0; i < 2; ++i)
                f.set(QStringLiteral("m%1").arg(i),
                    { { "type", "Episode" }, { "seriesId", "show" }, { "season", 1 }, { "episode", i + 1 } });
            app.settings()->setValue("playback/autoAdvanceEpisodes", true);
        }
        f.setMedia(media, { "m0", "m2" }, false);
        require(queue.playNow(f.movies(3), 0), "three titles are ready");
        if (scenario == PendingCase::Download)
            f.hold("resolve:m0");
        app.playQueueItem(0);
        if (scenario == PendingCase::Download) {
            waitUntil([&] { return f.heldCalls("resolve:m0"); }, "the copy is opening");
            AppControllerTestAccess::downloaded(app, f.scoped("original"));
            f.release("resolve:m0");
        }
        waitUntil([&] { return playing("m0") && !app.playbackStarting(); }, "the first title plays");
        if (scenario == PendingCase::RemoveAddition) {
            f.hold("resolve:m2");
            app.playItemId(f.scoped("m2"));
            waitUntil([&] { return f.heldCalls("resolve:m2"); }, "a replacement waits");
            app.addToQueueFromItem(QCoro::waitFor(f.hub->fetchItemDetails(f.hub->scoped(other, "m4"))));
            f.leaves(other, AccountData::Forget);
            f.release("resolve:m2");
            waitUntil([&] { return playing("m2"); }, "the replacement plays");
            require(f.queue() == QStringList({ "m2" }), "a removed account cannot return in a waiting addition");
        } else if (scenario == PendingCase::RemoteNext) {
            f.hold("resolve:m4");
            f.remotePlay({ "m4" }, "now");
            waitUntil([&] { return f.heldCalls("resolve:m4"); }, "a remote title waits");
            app.stepLocalPlaybackQueue(1);
            f.release("resolve:m4");
            waitUntil([&] { return !app.playbackStarting(); }, "the remote title is refused");
            require(playing("m0") && f.current() == "m0" && queue.count() == 3, "Next cannot publish a refused list");
        } else if (scenario == PendingCase::RemoveSource) {
            QCoro::waitFor(f.hub->call(other, "hold", { { "call", "resolve:m4" } }));
            app.playItemId(f.hub->scoped(other, "m4"));
            waitUntil(
                [&] { return f.stat(other, "held").toMap().value("resolve:m4").toInt(); }, "the other source waits");
            f.leaves(other, AccountData::Forget);
            require(playing("m0") && app.playingItemId() == f.scoped("m0"), "removal keeps the playing identity");
            QCoro::waitFor(f.hub->call(other, "release", { { "call", "resolve:m4" } }));
        } else if (scenario == PendingCase::RemoveCurrent) {
            app.removeQueueItem(0);
            waitUntil([&] { return !app.playbackStarting(); }, "the replacement is refused");
            require(playing("m0") && f.current() == "m0" && queue.nextIndex() == 1,
                "a failed removal leaves its successor next");
        } else {
            require(AppControllerTestAccess::eligible(app), "the downloaded episode offers Up Next");
            app.playQueueNext();
            waitUntil([&] { return !app.playbackStarting(); }, "the next episode is refused");
            require(AppControllerTestAccess::eligible(app), "the downloaded episode still offers Up Next");
        }
    }
    app.stopPlayback();
}

void appBrowseAndQueue(QGuiApplication&)
{
    for (const auto scenario : { PendingCase::RemoveAddition, PendingCase::RemoteNext, PendingCase::RemoveSource,
             PendingCase::PageBoundary, PendingCase::RemoveCurrent, PendingCase::Download })
        pendingPlay(scenario);
    queueWhileWatching(false);
    queueWhileWatching(true);
    creditsBesideThePages();
    replayEpisodes(false);
    replayEpisodes(true);
    watchedDuringPlayback(false);
    watchedDuringPlayback(false, true);
    watchedDuringPlayback(true);
    {
        Fixture f;
        MovieGridModel model(nullptr);
        model.setMovies(f.movies(2));
        bool cancelled = false;
        QObject::connect(f.app->playQueue(), &PlayQueueController::queueChanged, &model, [&] {
            if (!cancelled && f.app->playbackStarting()) {
                cancelled = true;
                f.app->stopPlayback();
            }
        });
        f.app->playFromModel(&model, 1);
        require(cancelled && !f.busy() && !f.app->playbackStarting(), "Stop during queue replacement ends the start");
    }

    {
        Fixture f;
        auto db = QSqlDatabase::addDatabase("QSQLITE", "startup-read");
        db.setDatabaseName(f.directory.filePath("state.sqlite"));
        require(db.open() && QSqlQuery(db).exec("ALTER TABLE kv RENAME TO unavailable"), "fail startup snapshot");
        f.app->initialize();
        waitUntil([&] { return f.app->initialized() || !f.app->startupError().isEmpty(); }, "startup settles");
        require(!f.app->initialized() && !f.app->startupError().isEmpty(),
            "a failed settings read stops startup before creating a new identity");
        require(QSqlQuery(db).exec("ALTER TABLE unavailable RENAME TO kv"), "restore settings");
        db = {};
        QSqlDatabase::removeDatabase("startup-read");
    }
    {
        Fixture f;
        QCoro::waitFor(f.hub->call(f.account, "fill", { { "count", 105 } }));
        auto album = f.movies(1).front();
        album.itemType = "MusicAlbum";
        f.app->addToQueueFromItem(album);
        waitUntil([&] { return f.queue().size() == 105; }, "a whole album queues");
        album.itemType = "Playlist";
        f.app->playNextFromItem(album);
        waitUntil([&] { return f.queue().size() == 210; }, "a playlist inserts next");
        require(f.queue().at(1) == "m0" && f.queue().at(105) == "m104", "play next keeps list order");
    }
    {
        Fixture f;
        MovieItem playlist;
        playlist.id = f.scoped("dups");
        playlist.itemType = "Playlist";
        f.app->addToQueueFromItem(playlist);
        auto *queue = f.app->playQueue();
        waitUntil([&] { return queue->count() == 3; }, "a playlist can repeat the same entry ID");
        require(f.queue() == QStringList { "m0", "m1", "m0" } && queue->itemAt(0).playlistItemId == "m0"
                && queue->itemAt(2).playlistItemId == "m0" && queue->reportingEntryId(0) != queue->reportingEntryId(2),
            "the original entry IDs and order survive while reports distinguish the rows");
    }
    specialQueues();
    seriesRewatch();
    playlistEpisode();
    longPlaylist();
    pageBoundary(false);
    pageBoundary(true);
    emptyLastPage(true);
    emptyLastPage(false);
    stopDuringShuffle();
    longGroupPlaylist();
    lateAlbumTrack();
    songBeyondTheLimit();
    songBeyondServerSearchLimit();
    songThatIsNotThere();
    queueingSaysSo();
    queueHasRoomFor(false);
    queueHasRoomFor(true);
    lostPageOfAList();
    sameListAgain();
    sleepTimerDeadlines();
    episodeDelays();
    minimizedQueueGap();
    groupTrackTransitions();
    replaceMinimizedAudio();
    remoteShuffleWithDefaultIndex();
    remoteShuffleKeepsPositionWithItsItem();
    shuffleStartsAnywhere();
    remoteControlSwitchRefusesOtherDevices();
    shuffleToRemoteKeepsLocalQueue();
    localPlayEndsReconnect(false);
    localPlayEndsReconnect(true);
    remoteAppendKeepsPendingPlays();
    failedResolveEndsLoading();
    remotePlayThenAppendInAnyReplyOrder();
    itemChangesRefreshOnlyTheGridOnScreen();
    editedPlaylistRefreshesInPlace();
    backShowsTheListingLeft();
    aGenreStaysWithItsAccount();
    movieDetailsPrepareOnlyKnownUnmeteredMedia();
    removedAccountGetsNoEarlyConnection();
    movieDetailsPrepareOnlyForThisScreen();
    movieStartUsesPageCredits();
    playbackAsksOnlyForMissingSegments();
    leavingBeforeThePictureEndsTheConversion();
    itemChangesRefreshOpenDetails();
    pullingHomeDownReloadsIt();
    refreshOfflineKeepsTheListing();
    backCallsOffAPendingPlay();
    otherRepliesLeaveAPendingPlay();
    backCallsOffAPlayUntilItsFirstPicture();
    backLeavesTheCurrentStreamAlone();
    levelsForNowEndWithThePlayer();
    transferRepeatedTitle();
    transferAfterFailedNext();
    advancingSaysSo();
    sourceEndedPlayExplainsItself();
    quittingFinishesReports();
    queueFollowsSource();
    signOutTakesOnlyItsOwnItems();
    lookalikeLeaves();
    queueWaitsForSignIn();
    watchedWriteSurvivesRestart(true);
    watchedWriteSurvivesRestart(false);
    switchProfiles();
    restartingAccountWaitsForAuthorization();
    failedRemovalKeepsViewer();
    uninstallForgetsQueue();
    confirmEmptyLibraries();
    fullStorageIsSaidOnce();
    filteredFirstPage();
    failedFeedPreservesState();
    sourceHiddenFromHomeStillReconciles();
}

void missedPosition(bool returning)
{
    Fixture f;
    using WindowSystem = QWindowSystemInterface;
    WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
    auto *home = f.app->home();
    waitUntil(
        [&] { return !home->loading() && home->libraries()->rowCount() == 1 && home->latestLibraryRows().size() == 1; },
        "the first Home load is complete");
    f.position(100'000'000);
    home->refreshPlaybackRows();
    auto *rows = home->resumeItems();
    waitUntil([&] { return rows->count() == 1 && rows->get(0).resumeTicks == 100'000'000 && !home->loading(); },
        "the first place is on Home");
    const auto before = f.stats();
    f.position(450'000'000);
    AppControllerTestAccess::ageHome(*f.app, returning ? 70'000 : 200'000);
    if (returning) {
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationInactive);
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
    } else {
        AppControllerTestAccess::foregroundTick(*f.app);
        AppControllerTestAccess::foregroundTick(*f.app);
    }
    waitUntil([&] { return rows->count() == 1 && rows->get(0).resumeTicks == 450'000'000 && !home->loading(); },
        "the position changed elsewhere without an event");
    waitUntil([&] { return f.stats().value("reads").toInt() > before.value("reads").toInt() && !home->loading(); },
        "resume requested");
    const auto after = f.stats();
    const auto delta = [&](const char *key) { return after.value(key).toInt() - before.value(key).toInt(); };
    std::cout << "foreground " << returning << " reads " << delta("reads") << " Home calls " << delta("homeCalls")
              << " listings " << delta("listings") << " item batches "
              << f.asked().size() - before.value("asked").toList().size() << "\n";
    require(delta("reads") == 1 && !delta("listings"), "one resume read, without listing the libraries");
}

void appSourceState(QGuiApplication&)
{
    missedPosition(false);
    {
        Fixture f;
        QCoro::waitFor(f.hub->fetchBrowsePage(BrowseDescriptor::playlist(f.scoped("list")), 0, 10, {}, std::nullopt));
        QCoro::waitFor(
            f.hub->fetchBrowsePage(BrowseDescriptor::artistAlbums(f.scoped("artist")), 0, 10, {}, std::nullopt));
        require(f.stats().value("parents").toStringList() == QStringList { "Playlist", "MusicArtist" },
            "browse identifies playlist and artist parents");
    }
    sourceStatesReplaceFetches();
    sourceStatesRefreshTheGridTheyDecide();
    stateReachesEveryCopy();
    largeChangesAreBounded();
}

void appStateRefresh(QGuiApplication&)
{
    missedPosition(true);
    {
        Fixture f;
        f.set("m0", { { "type", "Audio" }, { "resumeTicks", "300000000" } });
        f.set("m1", { { "type", "AudioBook" }, { "resumeTicks", "300000000" } });
        auto rows = f.movies(2);
        f.app->playQueue()->playNow(rows, 0);
        for (int index : { 0, 1 }) {
            f.app->playQueueItem(index);
            waitUntil([&] { return !f.busy(); }, "audio resolves");
        }
        require(f.stats().value("starts").toStringList() == QStringList { "0", "300000000" },
            "songs start at zero and audiobooks keep their place");
        f.app->itemState()->recordPlaybackStopped(rows[0], rows[0].id, 200000000, false, {}, 0);
        require(!f.app->playQueue()->itemAt(0).resumeTicks, "a skip leaves no song position");
    }
    // Podcasts and mixes that a source calls Audio, one without a length.
    for (const auto& [runtime, place] : { std::pair { 10800, 6000 }, std::pair { 0, 6000 } }) {
        Fixture f;
        f.set("m0",
            { { "type", "Audio" }, { "runtimeTicks", QString::number(runtime * 10'000'000LL) },
                { "resumeTicks", QString::number(place * 10'000'000LL) } });
        const auto rows = f.movies(1);
        f.app->playItemId(rows[0].id);
        waitUntil([&] { return !f.busy() && !f.stats().value("starts").toList().isEmpty(); }, "it is played");
        require(f.stats().value("starts").toStringList() == QStringList { "60000000000" },
            "a long podcast goes on at its place");
        f.app->itemState()->recordPlaybackStopped(rows[0], rows[0].id, 61'000'000'000, false, {}, 0);
        require(f.app->playQueue()->itemAt(0).resumeTicks == 61'000'000'000, "and keeps the one it was left at");
    }
    keptStateStaysWithItsAccount();
    firstAnswerCountsEverywhere();
    answersCarryLaterChanges();
    olderAnswersGetWhatWasAnnounced();
    searchGridFollowsAccounts();
    searchShowsWhatChangedMeanwhile();
    homeSavesWhatWasAnnounced();
    laterRowsGetWhatWasAnnounced();
    continueWatchingWaitsWithWhatWasAnnounced();
    reportAnswersReachTheCards();
    refreshAfterSleep();
    staleSourcesAreReadOnceABurst();
    homeIsReadAgainAfterAnAbsence();
    sourceWithoutLibrariesDoesNotKeepHomeOld();
    reconnectsShareOneReading();
    homeWaitsForTheFilm();
    lateServerDoesNotHoldHomeUp();
}

void appStopAndRetry(QGuiApplication& application)
{
    stopAndEdit();
    editAfterFailedStop();
    stopAcceptance(true);
    stopAcceptance(false);
    stopOutlivesItsSource(false);
    stopOutlivesItsSource(true);
    lostStopGivesWay();
    lostStopWaits();
    previewPressureDuringPlayback();
    refusedStopIsNotRepeated();
    failedPlaybackLeavesWithItsAccount();
    quitDuringRemoval();
    groupKeepsItsQueue();
    retryUsesTrackDefaults(false, false);
    retryUsesTrackDefaults(false, true);
    retryUsesTrackDefaults(true, false);
    retryUsesTrackDefaults(true, true);
    failedQualityChangeKeepsPlaying();
    remoteStartInGroup();
    groupKeepsItsCut();
    groupRestoresFailedQuality();
    retryPlaybackPreservesPositionLiveEdgeAndQueue();
    groupOwnsPlaybackRetry();
    removalStopsOwnedPlayback();
    lifecycle(application);
}

[[maybe_unused]] const bool appBrowseAndQueueRegistered
    = SpoolTests::registerTest("app-browse-and-queue", SpoolTests::runAppTest<appBrowseAndQueue>);
[[maybe_unused]] const bool appSourceStateRegistered
    = SpoolTests::registerTest("app-source-state", SpoolTests::runAppTest<appSourceState>);
[[maybe_unused]] const bool appStateRefreshRegistered
    = SpoolTests::registerTest("app-state-refresh", SpoolTests::runAppTest<appStateRefresh>);
[[maybe_unused]] const bool appStopAndRetryRegistered
    = SpoolTests::registerTest("app-stop-and-retry", SpoolTests::runAppTest<appStopAndRetry>);
} // namespace
