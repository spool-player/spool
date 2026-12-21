// AppController against a scripted provider: what a shuffled play starts
// with, what a remote "add to queue" leaves alone, and when item changes make
// the library grid fetch again.
#include "app/AppController.h"
#include "../player/AudioSession.h"
#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/BrowseSessionController.h"
#include "app/ContentModelController.h"
#include "app/GroupPlaybackController.h"
#include "app/HomeModelController.h"
#include "app/RemoteTargetsController.h"
#include "app/UserItemStateController.h"
#include "cache/DatabaseManager.h"
#include "models/MovieGridModel.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayQueueController.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <algorithm>
#include <clocale>
#include <functional>
#include <iostream>

using namespace Spool;

namespace {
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
    std::unique_ptr<AppController> app;
    QString account;
    int errorToasts = 0;

    explicit Fixture(bool reporting = true, bool secondSource = false)
    {
        require(directory.isValid(), "fixture directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "fixture database");
        auto package = ProviderFixture::package(QStringLiteral("fixture.app-controller"));
        auto manifest = QJsonDocument::fromJson(package.files.value(QStringLiteral("manifest.json"))).object();
        auto capabilities = manifest.value(QStringLiteral("capabilities")).toArray();
        capabilities.append(QStringLiteral("itemActions"));
        capabilities.append(QStringLiteral("remoteTargets"));
        capabilities.append(QStringLiteral("liveTv"));
        if (!capabilities.contains(QStringLiteral("userState")))
            capabilities.append(QStringLiteral("userState"));
        if (!reporting)
            capabilities.removeAt(capabilities.toVariantList().indexOf(QStringLiteral("reporting")));
        manifest.insert(QStringLiteral("capabilities"), capabilities);
        package.files[QStringLiteral("manifest.json")] = QJsonDocument(manifest).toJson();
        package.manifest = *ProviderManifest::parse(package.files.value(QStringLiteral("manifest.json")));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
export function createSource(configuration, sourceHost) {
    const items = {};
    for (let i = 0; i < 20; ++i)
        items['m' + i] = {id: 'm' + i, title: 'Movie ' + i, type: 'Movie', runtimeTicks: '600000000'};
    items['ch1'] = {id: 'ch1', title: 'Channel 1', type: 'TvChannel', tunable: true};
    // Replies the test holds back, by call ('items:m1', 'resolve:m1'), so it
    // decides which of two requests finishes first.
    const held = {};
    function gated(call, reply) {
        if (!held[call])
            return reply();
        return new Promise(function(resume) { held[call].push(resume); }).then(reply);
    }
    const browses = [];
    const remoteCommands = [];
    const played = [], reports = [], starts = [], resolved = [];
    let offline = false;
    let listing = 'full';
    let missingPage = false;
    let reads = 0;
    const remoteState = {state: 'stopped', commands: ['play', 'stop']};
    return {
        describe() { return {capabilities: {reporting: true, itemActions: true, remoteTargets: true, userState: true, liveTv: true, groupPlayback: true}}; },
        groupJoin() { return {}; },
        groupSend() { return {}; },
        clock() { return {received: Date.now(), sent: Date.now()}; },
        channels() { return {items: [items['ch1']], exhausted: true}; },
        setListing(args) { listing = args.state; return {}; },
        libraries() {
            if (listing === 'failed') throw new Error('offline');
            return {items: listing === 'empty' ? [] : [{id: 'films', title: 'Films', collectionType: 'movies'}]};
        },
        setMissingPage(args) { missingPage = args.enabled; return {}; },
        browse(args) {
            browses.push(String(args.parentId) + '@' + String(args.startIndex) + '+' + String(args.limit));
            const all = Object.keys(items).map(id => items[id]);
            if (missingPage) return {items: [], total: all.length, exhausted: true};
            const start = Number(args.startIndex || 0);
            const limit = Number(args.limit || 100);
            return {items: all.slice(start, start + limit), total: all.length, exhausted: start + limit >= all.length};
        },
        // What a server's user-data or session events turn into.
        poke(args) {
            for (const id of args.ids)
                sourceHost.emit('changed', {itemId: id});
            return {};
        },
        position(args) {
            items[args.id].resumeTicks = String(args.ticks);
            offline = !!args.offline;
            return {};
        },
        resume() {
            ++reads;
            if (offline) throw new Error('offline');
            return {items: Object.values(items).filter(item => Number(item.resumeTicks) > 0), exhausted: true};
        },
        nextUp() { return {items: [], exhausted: true}; },
        report(args) {
            return gated(args.event + ':' + args.itemId, () => {
                reports.push(args.event);
                return {};
            });
        },
        rename(args) { items[args.id].title = args.title; return {}; },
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
            return {reports, starts, resolved, reads, browses: browses, remoteCommands: remoteCommands, played: played, held: waiting};
        },
        details(args) { return {item: items[args.itemId]}; },
        played(args) {
            return gated('played:' + args.itemId, () => { played.push(args.itemId); return {}; });
        },
        favorite() { return {}; },
        progress() { reports.push('clear'); return {}; },
        items(args) {
            return gated('items:' + args.ids.join(','),
                () => ({items: args.ids.map(id => items[id]).filter(Boolean), exhausted: true}));
        },
        resolve(args) {
            starts.push(args.positionTicks);
            resolved.push(args.itemId + '@' + String(args.positionTicks));
            // Negotiation fails, so a test can see whether the app still owned
            // the request when it ended.
            return gated('resolve:' + args.itemId, () => { throw new Error('playback_unavailable'); });
        },
        itemActions() { return {actions: [{id: 'remove', label: 'Remove'}]}; },
        runItemAction(args) {
            delete items[args.itemId];
            return {changed: true, itemId: args.itemId};
        },
        remoteTargets() {
            return {targets: [{id: 'tv', name: 'TV', detail: 'Fixture target', commands: ['play', 'stop'],
                origins: [], queueEditing: 'none', customControls: false}]};
        },
        remoteConnect() { return remoteState; },
        remoteState() { return remoteState; },
        remoteCommand(args) { remoteCommands.push(args.command); return {}; }
    };
}
)JS");
        if (!reporting)
            package.files[QStringLiteral("logic/provider.mjs")].replace("reporting: true", "reporting: false");
        const QString installs = directory.filePath(QStringLiteral("providers"));
        require(ProviderPackage::install(package, installs).has_value(), "fixture provider installs");
        const auto other = ProviderFixture::package(QStringLiteral("fixture.other"));
        if (secondSource)
            require(ProviderPackage::install(other, installs).has_value(), "second fixture provider installs");
        registry = std::make_unique<ProviderRegistry>(&database);
        registry->setInstallDirectory(installs);
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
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
        QObject::connect(app.get(), &AppController::toastMessage, [this](const QString&, bool isError) {
            if (isError)
                ++errorToasts;
        });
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

    QStringList reports()
    {
        return stats().value(QStringLiteral("reports")).toStringList();
    }

    void play()
    {
        QFile config(directory.filePath(QStringLiteral("mpv.conf")));
        require(config.open(QIODevice::WriteOnly) && config.write("ao=null\n") == 8, "silent playback config");
        config.close();
        player->setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
        auto session = SpoolTests::audioSession(directory.path(), QStringLiteral("audio"), 60);
        session.itemId = scoped(QStringLiteral("m1"));
        session.startTimeTicks = 100'000'000;
        player->play(session);
        waitUntil([&] { return player->sampledPositionSeconds().value_or(0) >= 9; }, "playback starts at ten seconds");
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

void turn(int milliseconds)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < milliseconds)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

// Shuffle on a season, album or playlist page starts anywhere. The shuffled
// order keeps the playing item first, so a shuffle that started at row 0
// opened with the same item every time.
void shuffleStartsAnywhere()
{
    Fixture f;
    MovieGridModel model;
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

// A shuffled play sent to a remote target leaves this device's queue as it
// was, order included.
void shuffleToRemoteKeepsLocalQueue()
{
    Fixture f;
    MovieGridModel model;
    model.setMovies(f.movies(20));
    f.app->playModel(&model, false);
    waitUntil([&] { return !f.busy(); }, "the local play settles");
    const QStringList before = f.queue();
    require(before.size() == 20 && !f.app->playQueue()->shuffled(), "the local queue is the list in order");

    RemoteTargetsController remote(f.hub.get(), f.registry.get(), nullptr);
    // An offscreen application never becomes active.
    remote.setForeground(true);
    remote.setChooserVisible(true);
    waitUntil([&] { return remote.targets().size() > 1 && !remote.busy(); }, "the remote target is listed");
    remote.setChooserVisible(false);
    remote.selectTarget(f.scoped(QStringLiteral("tv")));
    waitUntil([&] { return !remote.busy() && !remote.selectedTargetId().isEmpty(); }, "the remote target connects");
    f.app->attachRemoteTargets(&remote);
    f.app->playModel(&model, true);
    waitUntil(
        [&] {
            const auto commands = f.stats().value(QStringLiteral("remoteCommands")).toList();
            return std::any_of(commands.cbegin(), commands.cend(), [](const QVariant& command) {
                return command.toMap().value(QStringLiteral("mode")) == QStringLiteral("shuffle");
            });
        },
        "the shuffled play goes to the remote target");
    f.app->attachRemoteTargets(nullptr);
    require(!f.app->playQueue()->shuffled() && f.queue() == before,
        "a shuffled play sent elsewhere leaves the local queue's order alone");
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
    waitUntil([&] { return f.errorToasts > 0; }, "a remote add-to-queue leaves the local play negotiating");
    require(f.current() == QStringLiteral("m0"), "the play the viewer started is still the current item");
}

// A resolve that fails leaves no loading state behind and the error on the
// player, both for a play the viewer started and for the next queued item,
// whose "Loading next item…" screen used to stay until its timeout.
void failedResolveEndsLoading()
{
    Fixture f;
    MovieGridModel model;
    model.setMovies(f.movies(2));
    f.hold(QStringLiteral("resolve:m1"));
    f.app->playModel(&model, false);
    waitUntil([&] { return f.errorToasts == 1; }, "the first item fails to resolve");
    require(!f.busy() && !f.player->sessionActive() && !f.player->errorText().isEmpty(),
        "a play that fails to resolve stops loading and leaves the player showing the error");

    emit f.player->playbackStopped(f.scoped(QStringLiteral("m0")), 600'000'000, true, true, 0, true);
    waitUntil([&] { return f.heldCalls(QStringLiteral("resolve:m1")) == 1; }, "the queue moves to the next item");
    require(f.app->property("playbackTransition").toBool(), "the next item's loading screen shows while it resolves");
    f.release(QStringLiteral("resolve:m1"));
    waitUntil([&] { return f.errorToasts == 2; }, "the next item fails to resolve");
    require(!f.busy() && !f.app->property("playbackTransition").toBool() && !f.player->errorText().isEmpty(),
        "a queue step that fails to resolve closes its loading screen");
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
    f.app->playQueue()->playNow(f.movies(3), 0);
    f.app->revokeAccountIdentity(QStringLiteral("fedcba98-0000-4000-8000-000000000009"));
    require(f.queue().size() == 3, "signing out of another account leaves the queue alone");
    f.app->revokeAccountIdentity(f.account);
    require(f.queue().isEmpty(), "signing out takes the account's own items out of the queue");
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
    Fixture f(true, true);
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
    f.position(100'000'000);
    f.app->home()->refreshPlaybackRows();
    auto *rows = f.app->home()->resumeItems();
    waitUntil([&] { return rows->count() == 1; }, "resume shelf loaded");
    auto item = rows->get(0);
    f.app->itemState()->applyResumeTicks(item.id, 200'000'000);
    f.position(0, true);
    const int before = f.stats().value("reads").toInt();
    f.app->itemState()->refreshFromSource();
    waitUntil([&] { return f.stats().value("reads").toInt() > before; }, "offline refresh attempted");
    turn(200);
    require(rows->count() == 1 && f.hub->applyLocalPlaybackState(item) && item.resumeTicks == 200'000'000,
        "a failed feed retains its rows and local override");
    f.position(0);
    f.app->itemState()->refreshFromSource();
    waitUntil([&] { return !rows->count(); }, "a successful empty feed clears the old row");
    require(!f.hub->applyLocalPlaybackState(item), "successful feed releases local state");
}

void sourceHiddenFromHomeStillReconciles()
{
    // Home never hides its only source.
    Fixture f(true, true);
    f.position(100'000'000);
    auto item = f.movies(2).at(1);
    require(f.app->home()->setProviderShown(QStringLiteral("fixture.app-controller"), false), "the source is hidden");
    require(!f.app->home()->includesItem(item.id), "the account is hidden from Home");
    f.app->itemState()->applyResumeTicks(item.id, 200'000'000);
    f.changeItems({ "m1" });
    waitUntil([&] { return !f.hub->applyLocalPlaybackState(item); },
        "a change elsewhere reaches an account that Home does not show");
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
    turn(3200);
    MovieItem probe;
    probe.id = item.id;
    require(!f.hub->applyLocalPlaybackState(probe), "a successful edit supersedes a failed stop for that item");
    probe.id = other;
    require(f.hub->applyLocalPlaybackState(probe), "the other covered item remains protected");
}

void stopAcceptance(bool reporting)
{
    Fixture f(reporting);
    auto item = f.movies(2).at(1);
    f.play();
    f.hold("stop:m1");
    f.player->stop();
    require(f.hub->applyLocalPlaybackState(item) && item.resumeTicks > 0, "the stop protects a local resume point");
    if (reporting) {
        waitUntil([&] { return f.heldCalls("stop:m1") == 1; }, "stop held for acceptance");
        f.changeItems({ "m1" });
        turn(700);
        require(f.hub->applyLocalPlaybackState(item), "an echo cannot release an in-flight stop");
        f.release("stop:m1");
        waitUntil([&] { return !f.hub->applyLocalPlaybackState(item); }, "a real accepted stop releases the override");
    } else {
        turn(2700);
        f.app->itemState()->refreshFromSource();
        turn(800);
        require(f.hub->applyLocalPlaybackState(item), "a non-reporting account keeps its local resume point");
    }
}

void lifecycle(QGuiApplication& application)
{
    Fixture f;
    f.play();
    emit application.applicationStateChanged(Qt::ApplicationHidden);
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

void retryPlaybackPreservesPositionLiveEdgeAndQueue()
{
    Fixture f;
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
        f.scoped(QStringLiteral("m1")), 250'000'000, QStringLiteral("Stream lost"), false, -1, -1, std::nullopt);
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
    f.hold(QStringLiteral("resolve:m1"));
    emit f.player->playbackLoadFailed(
        f.scoped(QStringLiteral("m1")), 250'000'000, QStringLiteral("Unsupported codec"), true, -1, -1, std::nullopt);
    waitUntil([&] { return f.heldCalls(QStringLiteral("resolve:m1")) == 1; }, "codec fallback auto-retry started");
    require(f.app->property("playbackRetrying").toBool(), "playbackRetrying is true while Spool retries on its own");
    f.release(QStringLiteral("resolve:m1"));
    waitUntil([&] { return !f.retryMessage().isEmpty(); }, "codec fallback attempt fails");
    require(!f.app->property("playbackRetrying").toBool(), "playbackRetrying clears once auto-retry fails");

    // 3. Live channel retries at position 0 (live edge).
    f.app->playItemId(f.scoped(QStringLiteral("ch1")));
    require(f.retryMessage().isEmpty(), "a different play immediately retires the previous retry action");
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
    f.app->playItemId(f.scoped("m2"));
    waitUntil([&] { return !f.busy() && !f.retryMessage().isEmpty(); }, "the new playback attempt fails");
    f.app->revokeAccountIdentity(f.account);
    require(f.retryMessage().isEmpty(), "signing out dismisses retry");
    f.app->retryPlayback();
    require(!f.busy(), "a dismissed retry cannot reopen a signed-out source");
}

void groupOwnsPlaybackRetry()
{
    Fixture f;
    f.app->playItemId(f.scoped("m1"));
    waitUntil([&] { return f.errorToasts == 1; }, "the provider refuses playback before joining");
    f.app->group()->joinGroup(f.scoped("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "the fixture joins the group");
    require(f.retryMessage().isEmpty(), "joining the group dismisses a previous solo retry");
    f.app->retryPlayback();
    require(!f.busy() && !f.app->playbackRetrying(), "group playback cannot be retried independently");
    emit f.player->playbackInterrupted(f.scoped("m1"), 150'000'000, true, std::nullopt);
    require(!f.app->playbackRetrying() && f.retryMessage().isEmpty() && f.errorToasts == 2,
        "group interruptions show a plain error without a local retry");
}

} // namespace

SPOOL_TEST_MAIN("app-controller")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication application(argc, argv);
    std::setlocale(LC_NUMERIC, "C"); // mpv refuses any other.
    shuffleStartsAnywhere();
    shuffleToRemoteKeepsLocalQueue();
    remoteAppendKeepsPendingPlays();
    failedResolveEndsLoading();
    remotePlayThenAppendInAnyReplyOrder();
    itemChangesRefreshOnlyTheGridOnScreen();
    itemChangesRefreshOpenDetails();
    quittingFinishesReports();
    queueFollowsSource();
    signOutTakesOnlyItsOwnItems();
    confirmEmptyLibraries();
    filteredFirstPage();
    failedFeedPreservesState();
    sourceHiddenFromHomeStillReconciles();
    stopAndEdit();
    editAfterFailedStop();
    stopAcceptance(true);
    stopAcceptance(false);
    retryPlaybackPreservesPositionLiveEdgeAndQueue();
    groupOwnsPlaybackRetry();
    lifecycle(application);
    std::cout << "app-controller: shuffle, remote queueing, failed plays and browse refresh passed\n";
    return 0;
}
