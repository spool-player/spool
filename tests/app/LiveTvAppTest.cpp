#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "app/LiveTvController.h"
#include "cache/DatabaseManager.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

using namespace Spool;

namespace Spool {
// Stands in for what a live channel playing, and its stream dropping, leave
// behind, without an mpv core.
struct LiveTvAppTestAccess {
    static void playing(AppController& app, PlayerController& player, const MovieItem& channel)
    {
        app.m_activePlaybackItem = channel;
        app.m_activePlaybackLive = true;
        app.m_liveReconnects = 0;
        player.m_sessionActive = true;
        player.m_session.itemId = channel.id;
        player.m_session.live = true;
    }
    static void dropped(AppController& app, PlayerController& player, const MovieItem& channel)
    {
        playing(app, player, channel);
        player.m_sessionActive = false;
        emit player.playbackInterrupted(channel.id, 0, false, std::nullopt);
    }
};
} // namespace Spool

namespace {
using Access = LiveTvAppTestAccess;
using SpoolTests::require;
using SpoolTests::waitUntil;

// Two accounts of one module: one offers Live TV, the other has channels in
// its library but no Live TV, as an Emby server does. Tuning always fails
// here, so a tune is counted without a player.
class Fixture {
public:
    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    std::unique_ptr<NativeAppWindow> window;
    std::unique_ptr<PlayerController> player;
    std::unique_ptr<AppController> app;
    QString live;
    QString library;

    Fixture()
    {
        require(directory.isValid(), "live tv fixture directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "live tv fixture database");
        auto package = ProviderFixture::package(QStringLiteral("fixture.live-tv-app"));
        QJsonObject manifest = QJsonDocument::fromJson(package.files.value(QStringLiteral("manifest.json"))).object();
        QJsonArray capabilities = manifest.value(QStringLiteral("capabilities")).toArray();
        capabilities.append(QStringLiteral("liveTv"));
        manifest.insert(QStringLiteral("capabilities"), capabilities);
        package.files.insert(QStringLiteral("manifest.json"), QJsonDocument(manifest).toJson());
        package.manifest = *ProviderManifest::parse(package.files.value(QStringLiteral("manifest.json")));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
export function createSource(configuration, host) {
    const now = Date.now();
    let resolves = 0;
    const items = {
        one: {id: 'one', title: 'One', type: 'TvChannel', channelNumber: '1'},
        two: {id: 'two', title: 'Two', type: 'TvChannel', channelNumber: '2'},
        news: {id: 'news', title: 'News', type: 'TvProgram', channelId: 'one',
            startMs: now - 60000, endMs: now + 3600000},
        film: {id: 'film', title: 'Film', type: 'TvProgram', channelId: 'one',
            startMs: now + 3600000, endMs: now + 7200000}
    };
    return {
        describe() { return {capabilities: {liveTv: configuration.live === true}}; },
        details(args) { return {item: items[args.itemId]}; },
        channels() { return {items: [items.one, items.two], exhausted: true, total: 2}; },
        guideRange() { return {startMs: now - 3600000, endMs: now + 86400000}; },
        resolve() { ++resolves; throw new Error('tuner_unavailable'); },
        stats() { return {resolves: resolves}; }
    };
}
)JS");
        const QString installs = directory.filePath(QStringLiteral("providers"));
        require(ProviderPackage::install(package, installs).has_value(), "live tv fixture provider installs");
        registry = std::make_unique<ProviderRegistry>(&database);
        registry->setInstallDirectory(installs);
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        hub->setPlaybackActive(true);
        QCoro::waitFor(registry->restore());
        const auto add = [&](const char *key, bool offersLiveTv) {
            const QString id = registry->finishSetup({},
                { { QStringLiteral("module"), package.manifest.id }, { QStringLiteral("account"), QLatin1String(key) },
                    { QStringLiteral("group"), QLatin1String(key) }, { QStringLiteral("label"), QLatin1String(key) },
                    { QStringLiteral("configuration"), QVariantMap { { QStringLiteral("live"), offersLiveTv } } } });
            registry->useAccount(id);
            return id;
        };
        live = add("live", true);
        library = add("library", false);
        waitUntil([&] { return hub->sources().size() == 2 && hub->capabilities().testFlag(Provider::LiveTv); },
            "both accounts start, one offering Live TV");
        window = std::make_unique<NativeAppWindow>(QStringLiteral("live-tv-app-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        app = std::make_unique<AppController>(&database, hub.get(), nullptr, player.get());
    }

    MovieItem item(const QString& account, const char *id)
    {
        return QCoro::waitFor(hub->fetchItemDetails(hub->scoped(account, QLatin1String(id))));
    }
    int resolves()
    {
        return QCoro::waitFor(hub->call(live, QStringLiteral("stats"))).value(QStringLiteral("resolves")).toInt();
    }
    void remote(const char *command)
    {
        emit hub->accountEvent(
            live, QStringLiteral("remote"), { { QStringLiteral("command"), QLatin1String(command) } });
    }
};

void turn(int milliseconds)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < milliseconds)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

// Only an account offering Live TV tunes its channels and airing programmes.
// Elsewhere, as on an Emby server, a channel keeps its details page; with
// accounts of both kinds, each is judged on its own.
void tuningFollowsTheItemsOwnAccount(Fixture& f)
{
    require(f.item(f.live, "one").isPlayable() && f.item(f.live, "news").isPlayable(),
        "a channel and the programme on now tune on an account offering Live TV");
    require(!f.item(f.live, "film").isPlayable(), "a programme later on opens its details instead");
    require(!f.item(f.library, "one").isPlayable() && !f.item(f.library, "news").isPlayable(),
        "on an account without Live TV, channels and programmes do not tune");
    const QString liveLibrary = f.hub->scoped(f.live, QStringLiteral("tv"));
    const QString otherLibrary = f.hub->scoped(f.library, QStringLiteral("tv"));
    require(f.app->liveTv()->offers(liveLibrary) && !f.app->liveTv()->offers(otherLibrary),
        "each Live TV library opens the lineup only where its own account offers Live TV");
}

// A dropped channel is rejoined after a pause, unless Stop or Back came in
// the meantime: then nothing tunes, and no tuner is taken, after the user left.
void reconnectHonoursStop(Fixture& f)
{
    const MovieItem channel = f.item(f.live, "one");
    Access::dropped(*f.app, *f.player, channel);
    require(f.app->property("busy").toBool(), "the dropped channel says it is reconnecting");
    waitUntil([&] { return f.resolves() == 1; }, "a dropped channel is tuned again after a pause");
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "the failed reconnect ends");

    Access::dropped(*f.app, *f.player, channel);
    f.player->stopWithReason(QStringLiteral("user"));
    turn(3000);
    require(f.resolves() == 1, "after Stop, the pending reconnect gives up");
}

// A server's channel up or down changes a channel that is playing and
// leaves anything else alone.
void remoteZapsOnlyLivePlayback(Fixture& f)
{
    LiveTvController *live = f.app->liveTv();
    live->refresh();
    waitUntil([&] { return !live->loading() && live->channels()->count() == 2; }, "the lineup loads");
    const MovieItem one = live->channels()->movieAt(0);
    live->notePlaying(one);
    f.player->stopWithReason(QStringLiteral("user"));
    const int before = f.resolves();
    f.remote("channelUp");
    turn(LiveTvController::kZapSettleMs + 500);
    require(f.resolves() == before && live->targetChannel().id == one.id,
        "channel up from the server does nothing while nothing live plays");

    Access::playing(*f.app, *f.player, one);
    f.remote("channelUp");
    require(live->targetChannel().id == live->channels()->movieAt(1).id, "channel up moves on while a channel plays");
    waitUntil([&] { return f.resolves() == before + 1; }, "and tunes the next channel");
}

} // namespace

SPOOL_TEST_MAIN("live-tv-app")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication application(argc, argv);
    Fixture fixture;
    tuningFollowsTheItemsOwnAccount(fixture);
    reconnectHonoursStop(fixture);
    remoteZapsOnlyLivePlayback(fixture);
    std::cout << "live-tv-app: tuning by account, reconnect after Stop and remote zapping passed\n";
    return 0;
}
