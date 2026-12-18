// AppController against a scripted provider: what a shuffled play starts
// with, what a remote "add to queue" leaves alone, and when item changes make
// the library grid fetch again.
#include "app/AppController.h"
#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/BrowseSessionController.h"
#include "app/ContentModelController.h"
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

    Fixture()
    {
        require(directory.isValid(), "fixture directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "fixture database");
        auto package = ProviderFixture::package(QStringLiteral("fixture.app-controller"));
        auto manifest = QJsonDocument::fromJson(package.files.value(QStringLiteral("manifest.json"))).object();
        auto capabilities = manifest.value(QStringLiteral("capabilities")).toArray();
        capabilities.append(QStringLiteral("itemActions"));
        capabilities.append(QStringLiteral("remoteTargets"));
        if (!capabilities.contains(QStringLiteral("userState")))
            capabilities.append(QStringLiteral("userState"));
        manifest.insert(QStringLiteral("capabilities"), capabilities);
        package.files[QStringLiteral("manifest.json")] = QJsonDocument(manifest).toJson();
        package.manifest = *ProviderManifest::parse(package.files.value(QStringLiteral("manifest.json")));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
export function createSource(configuration, sourceHost) {
    const items = {};
    for (let i = 0; i < 20; ++i)
        items['m' + i] = {id: 'm' + i, title: 'Movie ' + i, type: 'Movie', runtimeTicks: '600000000'};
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
    const played = [];
    const remoteState = {state: 'stopped', commands: ['play', 'stop']};
    return {
        describe() { return {capabilities: {reporting: true, itemActions: true, remoteTargets: true, userState: true}}; },
        libraries() { return {items: [{id: 'films', title: 'Films', collectionType: 'movies'}]}; },
        browse(args) {
            browses.push(String(args.parentId) + '@' + String(args.startIndex) + '+' + String(args.limit));
            const all = Object.keys(items).map(id => items[id]);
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
            return {browses: browses, remoteCommands: remoteCommands, played: played, held: waiting};
        },
        details(args) { return {item: items[args.itemId]}; },
        played(args) {
            return gated('played:' + args.itemId, () => { played.push(args.itemId); return {}; });
        },
        favorite() { return {}; },
        progress() { return {}; },
        items(args) {
            return gated('items:' + args.ids.join(','),
                () => ({items: args.ids.map(id => items[id]).filter(Boolean), exhausted: true}));
        },
        resolve(args) {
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
        const QString installs = directory.filePath(QStringLiteral("providers"));
        require(ProviderPackage::install(package, installs).has_value(), "fixture provider installs");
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
        window = std::make_unique<NativeAppWindow>(QStringLiteral("app-controller-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        app = std::make_unique<AppController>(&database, hub.get(), nullptr, player.get());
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

    void remotePlay(const QStringList& ids, const QString& mode)
    {
        emit hub->accountEvent(account, QStringLiteral("remote"),
            { { QStringLiteral("command"), QStringLiteral("play") },
                { QStringLiteral("itemIds"), QVariantList(ids.cbegin(), ids.cend()) },
                { QStringLiteral("mode"), mode } });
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

} // namespace

SPOOL_TEST_MAIN("app-controller")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication application(argc, argv);
    shuffleStartsAnywhere();
    shuffleToRemoteKeepsLocalQueue();
    remoteAppendKeepsPendingPlays();
    remotePlayThenAppendInAnyReplyOrder();
    itemChangesRefreshOnlyTheGridOnScreen();
    itemChangesRefreshOpenDetails();
    quittingFinishesReports();
    std::cout << "app-controller: shuffle, remote queueing and browse refresh passed\n";
    return 0;
}
