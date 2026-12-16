// AppController against a scripted provider: what a shuffled play starts
// with, what a remote "add to queue" leaves alone, and when item changes make
// the library grid fetch again.
#include "app/AppController.h"
#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/BrowseSessionController.h"
#include "app/RemoteTargetsController.h"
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
        manifest.insert(QStringLiteral("capabilities"), capabilities);
        package.files[QStringLiteral("manifest.json")] = QJsonDocument(manifest).toJson();
        package.manifest = *ProviderManifest::parse(package.files.value(QStringLiteral("manifest.json")));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
export function createSource(configuration, sourceHost) {
    const items = {};
    for (let i = 0; i < 20; ++i)
        items['m' + i] = {id: 'm' + i, title: 'Movie ' + i, type: 'Movie', runtimeTicks: '600000000'};
    // Negotiating 'slow' takes a while.
    items.slow = {id: 'slow', title: 'Slow', type: 'Movie', runtimeTicks: '600000000'};
    const browses = [];
    const remoteCommands = [];
    const remoteState = {state: 'stopped', commands: ['play', 'stop']};
    return {
        describe() { return {capabilities: {reporting: true, itemActions: true, remoteTargets: true}}; },
        libraries() { return {items: [{id: 'films', title: 'Films', collectionType: 'movies'}]}; },
        browse(args) {
            browses.push(String(args.parentId) + '@' + String(args.startIndex) + '+' + String(args.limit));
            const all = Object.keys(items).filter(id => id !== 'slow').map(id => items[id]);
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
        stats() { return {browses: browses, remoteCommands: remoteCommands}; },
        details(args) { return {item: items[args.itemId]}; },
        items(args) { return {items: args.ids.map(id => items[id]).filter(Boolean), exhausted: true}; },
        resolve(args, host) {
            // Negotiation fails, so a test can see whether the app still owned
            // the request when it ended.
            return host.delay(args.itemId === 'slow' ? 1500 : 0).then(function() {
                throw new Error('playback_unavailable');
            });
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
// starting: not a play still negotiating, not a remote "play now" still being
// looked up.
void remoteAppendKeepsPendingPlays()
{
    {
        Fixture f;
        f.app->playItemId(f.scoped(QStringLiteral("slow")));
        waitUntil([&] { return f.busy(); }, "the slow play starts");
        turn(300);
        f.remotePlay({ QStringLiteral("m1") }, QStringLiteral("last"));
        waitUntil([&] { return f.queue() == QStringList({ QStringLiteral("slow"), QStringLiteral("m1") }); },
            "the remote append is queued after the play");
        require(f.errorToasts == 0, "the slow play is still negotiating");
        // Its negotiation fails, so its outcome reaching the viewer shows the
        // append left the request alive.
        waitUntil([&] { return f.errorToasts > 0; }, "a remote add-to-queue leaves the local play negotiating");
        require(f.current() == QStringLiteral("slow"), "the play the viewer started is still the current item");
    }
    {
        Fixture f;
        f.remotePlay({ QStringLiteral("m2") }, QStringLiteral("now"));
        f.remotePlay({ QStringLiteral("m3") }, QStringLiteral("last"));
        waitUntil([&] { return f.errorToasts > 0; }, "the remote play is negotiated");
        require(f.queue() == QStringList({ QStringLiteral("m2"), QStringLiteral("m3") })
                && f.current() == QStringLiteral("m2"),
            "remote play-now then add-to-queue starts the first item with the second queued after it");
    }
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
    itemChangesRefreshOnlyTheGridOnScreen();
    std::cout << "app-controller: shuffle, remote queueing and browse refresh passed\n";
    return 0;
}
