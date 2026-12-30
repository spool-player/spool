#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "app/LiveTvController.h"
#include "app/UserItemStateController.h"
#include "cache/DatabaseManager.h"
#include "common/UserErrorFormatter.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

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
    static void ended(
        AppController& app, PlayerController& player, const MovieItem& channel, const PlaybackSession& session)
    {
        playing(app, player, channel);
        player.m_session = session;
        player.m_reporter.hold(session);
        player.stopProgressReporting(false, false);
        emit player.playbackInterrupted(channel.id, 0, true, std::nullopt, false);
    }
    static void dropped(AppController& app, PlayerController& player, const MovieItem& channel)
    {
        playing(app, player, channel);
        player.m_sessionActive = false;
        emit player.playbackInterrupted(channel.id, 0, false, std::nullopt, false);
    }
};
} // namespace Spool

namespace {
using Access = LiveTvAppTestAccess;
using SpoolTests::require;
using SpoolTests::turn;
using SpoolTests::waitUntil;

// Two accounts of one module: one offers Live TV, the other has channels in
// its library but no Live TV, as an Emby server does. Tuning fails at once
// here, so a tune is counted without a player, except for the channels
// three and slow: they take a while to open their stream, which the log
// shows opening and, through its stop report, closing. A play these lose
// to never reaches the player.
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
        capabilities.append(QStringLiteral("userState"));
        manifest.insert(QStringLiteral("capabilities"), capabilities);
        package.files.insert(QStringLiteral("manifest.json"), QJsonDocument(manifest).toJson());
        package.manifest = *ProviderManifest::parse(package.files.value(QStringLiteral("manifest.json")));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
export function createSource(configuration, host) {
    const now = Date.now();
    let resolves = 0;
    let timeout = false;
    let refusal = 'tuner_unavailable';
    let channelsFail = false;
    let sessions = 0;
    const log = [];
    const streams = new Map();
    const opening = {three: 1500, slow: 6000};
    let nextAsked;
    const nextSheet = new Promise(function(resolve) { nextAsked = resolve; });
    const items = {
        one: {id: 'one', title: 'One', type: 'TvChannel', channelNumber: '1'},
        two: {id: 'two', title: 'Two', type: 'TvChannel', channelNumber: '12', favorite: true},
        three: {id: 'three', title: 'Three', type: 'TvChannel', channelNumber: '3'},
        slow: {id: 'slow', title: 'Slow', type: 'TvChannel', channelNumber: '4'},
        movie: {id: 'movie', title: 'Movie', type: 'Movie', runtimeTicks: '600000000'},
        news: {id: 'news', title: 'News', type: 'TvProgram', channelId: 'one',
            startMs: now - 60000, endMs: now + 3600000},
        film: {id: 'film', title: 'Film', type: 'TvProgram', channelId: 'one',
            startMs: now + 3600000, endMs: now + 7200000}
    };
    return {
        describe() { return {capabilities: {liveTv: configuration.live === true, userState: configuration.live === true, reporting: true}}; },
        details(args) {
            const answer = {item: items[args.itemId]};
            // The closed sheet's answer comes only once the next sheet is asked for.
            if (configuration.live && args.itemId === 'news')
                return nextSheet.then(function() { return answer; });
            if (args.itemId === 'film')
                nextAsked();
            return answer;
        },
        favorite() { return host.delay(100).then(() => { throw new Error('refused'); }); },
        channels() {
            if (channelsFail)
                throw new Error('http_503');
            return {items: [items.one, items.two], exhausted: true, total: 2};
        },
        guideRange() { return {startMs: now - 3600000, endMs: now + 86400000}; },
        resolve(args, host) {
            ++resolves;
            log.push('open ' + args.itemId + (streams.size ? ' while a stream is open' : ''));
            if (items[args.itemId].type !== 'TvChannel')
                throw new Error('playback_unavailable');
            if (timeout) {
                timeout = false;
                throw new Error('operation_timeout');
            }
            if (refusal === 'one_stream_only')
                return {unavailable: {code: refusal, severity: 'error', summary: 'One stream at a time.'}};
            if (!(args.itemId in opening))
                throw new Error(refusal);
            return host.delay(opening[args.itemId]).then(function() {
                const playSessionId = 'live-' + (++sessions);
                streams.set(playSessionId, args.itemId);
                return {url: 'https://live.invalid/' + args.itemId, live: true, playSessionId: playSessionId};
            });
        },
        report(args, host) {
            if (args.event !== 'stop')
                return {};
            return host.delay(700).then(function() {
                if (streams.delete(args.playSessionId))
                    log.push('close ' + args.itemId);
                return {};
            });
        },
        refuse(args) { refusal = args.code; return {}; },
        failChannels(args) { channelsFail = args.fail; return {}; },
        timeoutOnce() { timeout = true; return {}; },
        hold() { streams.set("held", "one"); return {}; },
        stats() { return {resolves: resolves, log: log, streams: streams.size}; }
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
        // Phones default to refusing other devices; channel keys arrive as remote commands here.
        app->settings()->setValue(QStringLiteral("remote/acceptCommands"), true);
    }

    MovieItem item(const QString& account, const char *id)
    {
        return QCoro::waitFor(hub->fetchItemDetails(hub->scoped(account, QLatin1String(id))));
    }
    QVariantMap stats()
    {
        return QCoro::waitFor(hub->call(live, QStringLiteral("stats")));
    }
    int resolves()
    {
        return stats().value(QStringLiteral("resolves")).toInt();
    }
    // The live account's opens and closes since entry `from`.
    QStringList log(qsizetype from = 0)
    {
        return stats().value(QStringLiteral("log")).toStringList().mid(from);
    }
    int streams()
    {
        return stats().value(QStringLiteral("streams")).toInt();
    }
    void remote(const char *command)
    {
        emit hub->accountEvent(
            live, QStringLiteral("remote"), { { QStringLiteral("command"), QLatin1String(command) } });
    }
};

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

// A movie picked while a channel is still opening supersedes the channel
// where the hub or the provider resolves it, before the app sees it. The
// stream the channel opened on the server is closed all the same, whichever
// account the movie comes from.
void movieMidOpenClosesTheChannel(Fixture& f)
{
    for (const QString& account : { f.live, f.library }) {
        const qsizetype from = f.log().size();
        f.app->playItemId(f.hub->scoped(f.live, QStringLiteral("three")));
        waitUntil([&] { return f.log(from).contains(QStringLiteral("open three")); }, "the channel starts opening");
        f.app->playItemId(f.hub->scoped(account, QStringLiteral("movie")));
        waitUntil([&] { return f.log(from).contains(QStringLiteral("close three")); },
            account == f.live ? "a movie from the same account, picked while a channel opens, closes its stream"
                              : "a movie from another account, picked while a channel opens, closes its stream");
        require(f.streams() == 0, "no stream is left open");
        waitUntil([&] { return !f.app->property("busy").toBool(); }, "the movie's own failure ends");
    }
}

// A channel slower to open than the release bound is waited for, not cut
// off: the next channel opens once its stream is closed, with the tuner free.
void slowOpensAreNotCutOff(Fixture& f)
{
    const qsizetype from = f.log().size();
    f.app->playItemId(f.hub->scoped(f.live, QStringLiteral("slow")));
    waitUntil([&] { return f.log(from).contains(QStringLiteral("open slow")); }, "the slow channel starts opening");
    f.app->playItemId(f.hub->scoped(f.live, QStringLiteral("two")));
    waitUntil(
        [&] {
            const QStringList log = f.log(from);
            return !log.isEmpty() && log.last().startsWith(QStringLiteral("open two"));
        },
        "the next channel still opens");
    require(f.log(from)
            == QStringList { QStringLiteral("open slow"), QStringLiteral("close slow"), QStringLiteral("open two") },
        "the slow channel's stream is closed before the next channel opens");
    require(f.streams() == 0, "no stream is left open");
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "the next channel's own failure ends");
}

void rejoinWaitsForStop(Fixture& f)
{
    const MovieItem one = f.item(f.live, "one");
    QCoro::waitFor(f.hub->call(f.live, QStringLiteral("hold")));
    PlaybackSession session;
    session.itemId = one.id;
    session.itemType = one.itemType;
    session.live = true;
    session.playSessionId = QStringLiteral("held");
    const qsizetype from = f.log().size();
    Access::ended(*f.app, *f.player, one, session);
    waitUntil([&] { return f.log(from).size() >= 2; }, "the stop and the rejoin both arrive");
    require(f.log(from) == QStringList { "close one", "open one" }, "rejoin waits for the old tuner");
    f.app->stopPlayback();
}

// A dropped channel is rejoined after a pause, unless Stop or Back came in
// the meantime: then nothing tunes, and no tuner is taken, after the user left.
void reconnectHonoursStop(Fixture& f)
{
    const MovieItem channel = f.item(f.live, "one");
    const int before = f.resolves();
    QCoro::waitFor(f.hub->call(f.live, QStringLiteral("timeoutOnce")));
    Access::dropped(*f.app, *f.player, channel);
    require(f.app->property("busy").toBool() && f.app->reconnectingLive()
            && f.app->property("busyText").toString() == AppController::tr("Reconnecting…"),
        "the dropped channel says it is reconnecting");
    waitUntil([&] { return f.resolves() == before + 1; }, "a dropped channel is tuned again after a pause");
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "the failed reconnect ends");

    require(f.resolves() == before + 2, "an open nobody answered may hold a tuner, so only one more follows it");
    Access::dropped(*f.app, *f.player, channel);
    f.player->stopWithReason(QStringLiteral("user"));
    turn(3000);
    require(f.resolves() == before + 2, "after Stop, the pending reconnect gives up");

    f.app->liveTv()->notePlaying(channel);
    Access::dropped(*f.app, *f.player, channel);
    f.remote("channelUp");
    require(!f.app->reconnectingLive(), "a step cancels the rejoin immediately");
    waitUntil([&] { return f.resolves() == before + 3; }, "the next channel is tried");
    require(f.log().last() == "open two", "only the new channel opens after the step");
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "a manual tune still fails at once");
}

// A refusal that says why is not asked for again. One that does not is, and
// the last answer is what the viewer reads.
void refusedRejoinsSayWhy(Fixture& f)
{
    const MovieItem channel = f.item(f.live, "one");
    f.app->liveTv()->cancelPending();
    const auto rejoin = [&](const char *code) {
        QCoro::waitFor(
            f.hub->call(f.live, QStringLiteral("refuse"), { { QStringLiteral("code"), QLatin1String(code) } }));
        const int before = f.resolves();
        Access::dropped(*f.app, *f.player, channel);
        waitUntil([&] { return !f.app->property("busy").toBool(); }, "the reconnect ends");
        return std::pair(f.resolves() - before, f.app->playbackRetryMessage());
    };
    for (const char *code : { "http_403", "http_401", "item_not_found", "one_stream_only" }) {
        const auto [opens, message] = rejoin(code);
        require(opens == 1, "a clear refusal after a drop is not asked for again");
        const QString reason = code == QLatin1String("one_stream_only")
            ? QStringLiteral("One stream at a time.")
            : UserErrorFormatter::format(QLatin1String(code), UserErrorFormatter::Context::Playback);
        require(message == reason, "and is explained as it is after a press");
    }
    const auto [opens, message] = rejoin("tuner_unavailable");
    require(opens == 3 && message.contains(QStringLiteral("tuners")), "a busy tuner is tried three times and named");
}

// Presses while a channel reconnects all count, and the player keeps the
// screen until the channel they lead to plays or fails.
void stepsWhileReconnecting(Fixture& f)
{
    LiveTvController *live = f.app->liveTv();
    live->refresh();
    waitUntil([&] { return !live->loading() && live->channels()->count() == 2; }, "the lineup loads");
    const MovieItem one = live->channels()->movieAt(0);
    const QString two = live->channels()->movieAt(1).id;
    const auto held
        = [&] { return f.app->property("playbackTransition").toBool() && f.app->property("changingChannel").toBool(); };
    const auto drop = [&] {
        live->cancelPending();
        live->notePlaying(one);
        Access::dropped(*f.app, *f.player, one);
    };
    drop();
    int released = 0;
    const auto listening
        = QObject::connect(f.app.get(), &AppController::playbackTransitionChanged, [&] { ++released; });
    f.remote("channelUp");
    require(held() && !f.app->reconnectingLive() && live->targetChannel().id == two,
        "a press while reconnecting steps on and keeps the player on screen");
    f.remote("channelUp");
    require(held() && live->targetChannel().id == one.id, "and so does the next one");
    f.remote("channelUp");
    const qsizetype from = f.log().size();
    waitUntil([&] { return !f.log(from).isEmpty(); }, "the channel stepped to opens");
    require(f.log(from) == QStringList { "open two" }, "only the channel settled on opens");
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "its refusal ends");
    require(!held() && released == 1, "the player keeps the screen until then, without a gap");
    QObject::disconnect(listening);

    drop();
    f.remote("channelUp");
    const int before = f.resolves();
    require(f.app->cancelPendingPlayback() && !held() && !live->stepping(), "Back ends a step that is still gathering");
    turn(LiveTvController::kZapSettleMs + 300);
    require(f.resolves() == before, "which then opens nothing");

    drop();
    f.remote("channelUp");
    f.app->playItemId(f.hub->scoped(f.live, QStringLiteral("movie")));
    require(!held(), "a film chosen instead is no channel change");
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "the film's own failure ends");
}

// A channel key whose list cannot be loaded says so over the player.
void channelKeysExplainAMissingLineup(Fixture& f)
{
    LiveTvController *live = f.app->liveTv();
    const MovieItem one = f.item(f.live, "one");
    const auto fail = [&](bool fails) {
        QCoro::waitFor(f.hub->call(f.live, QStringLiteral("failChannels"), { { QStringLiteral("fail"), fails } }));
    };
    fail(true);
    QStringList toasts;
    const auto listening = QObject::connect(
        f.app.get(), &AppController::toastMessage, [&](const QString& message, bool) { toasts.append(message); });
    const auto settled = [&] { return !live->loading(); };
    live->setAccountId({});
    live->notePlaying(one);
    waitUntil(settled, "the first reading fails");
    require(toasts.isEmpty() && live->loadFailed(), "a list nobody asked for fails quietly");
    Access::playing(*f.app, *f.player, one);
    f.remote("channelUp");
    waitUntil(settled, "the list fails for the key");
    require(toasts.size() == 1, "a channel key says that the list could not be loaded");
    live->enterDigit(1);
    waitUntil([&] { return settled() && live->pendingNumber().isEmpty(); }, "the list fails for the number");
    require(toasts.size() == 2, "and so does a number");
    Access::dropped(*f.app, *f.player, one);
    f.remote("channelUp");
    waitUntil(settled, "the list fails while reconnecting");
    waitUntil([&] { return !f.app->property("playbackTransition").toBool(); }, "the player gives the screen back");
    QObject::disconnect(listening);
    fail(false);
    live->refresh();
    waitUntil([&] { return settled() && live->channels()->count() == 2; }, "the lineup comes back");
    f.app->stopPlayback();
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

// Presses and digits still gathering when Stop or Back comes tune nothing
// once the viewer has left.
void stopDropsGatheringPresses(Fixture& f)
{
    LiveTvController *live = f.app->liveTv();
    live->refresh();
    waitUntil([&] { return !live->loading() && live->channels()->count() == 2; }, "the lineup loads");
    const MovieItem one = live->channels()->movieAt(0);
    live->notePlaying(one);
    const int before = f.resolves();
    require(live->channelUp() && live->targetChannel().id == live->channels()->movieAt(1).id,
        "channel up waits for more presses");
    f.player->stopWithReason(QStringLiteral("user"));
    require(live->targetChannel().id == one.id, "Stop forgets the channel the presses were heading for");
    live->enterDigit(1);
    require(live->pendingNumber() == QStringLiteral("1"), "a digit that starts a longer number waits for more");
    f.player->stopWithReason(QStringLiteral("user"));
    require(live->pendingNumber().isEmpty(), "Stop forgets the digits too");
    turn(LiveTvController::kNumberEntryMs + 500);
    require(f.resolves() == before, "and neither tunes a channel after the viewer has left");
}

// A channel pressed in the lineup, or a programme on now pressed in a row,
// explains itself under what was pressed when it cannot start. A channel
// reached by zapping toasts, over the player.
void pressedChannelsExplainThemselves(Fixture& f)
{
    LiveTvController *live = f.app->liveTv();
    live->refresh();
    waitUntil([&] { return !live->loading() && live->channels()->count() == 2; }, "the lineup loads");
    const MovieItem one = live->channels()->movieAt(0);
    MovieGridModel row(nullptr);
    row.setMovies({ f.item(f.live, "news") });
    QStringList toasts;
    const auto listening = QObject::connect(
        f.app.get(), &AppController::toastMessage, [&toasts](const QString& message, bool) { toasts.append(message); });
    const auto retries = QObject::connect(f.app.get(), &AppController::playbackRetryMessageChanged, [&] {
        if (!f.app->playbackRetryMessage().isEmpty())
            toasts.append(f.app->playbackRetryMessage());
    });
    const auto problemOf = [&](const std::function<void()>& play) {
        f.app->dismissPlayProblem();
        const int before = f.resolves();
        play();
        waitUntil([&] { return f.resolves() == before + 1; }, "the channel is asked for");
        waitUntil([&] { return !f.app->property("busy").toBool(); }, "the channel's failure ends");
        return f.app->property("playProblem").toMap().value(QStringLiteral("itemId")).toString();
    };
    require(problemOf([&] { live->playChannel(0); }) == one.id && toasts.isEmpty(),
        "a channel pressed in the lineup explains itself");
    const auto summary = [&] {
        return f.app->playProblem().value(QStringLiteral("issue")).toMap().value(QStringLiteral("summary")).toString();
    };
    require(summary().contains(QStringLiteral("tuners")), "a refused channel explains a busy tuner");
    QCoro::waitFor(f.hub->call(f.live, QStringLiteral("timeoutOnce")));
    require(problemOf([&] { f.app->playFromModel(&row, 0); }) == row.movieAt(0).id && toasts.isEmpty(),
        "a programme on now explains itself, not its channel");
    require(summary().contains(QStringLiteral("tuners")), "an unanswered On now start explains a busy tuner");
    Access::playing(*f.app, *f.player, one);
    require(problemOf([&] { live->channelUp(); }).isEmpty() && toasts.size() == 1, "zapping toasts once");
    require(toasts.last().contains(QStringLiteral("tuners")), "a refused zap explains a busy tuner");
    QObject::disconnect(listening);
    QObject::disconnect(retries);
}

void channelMenuBeforeLineup(Fixture& f)
{
    auto *state = f.app->itemState();
    MovieItem programme;
    programme.channelId = f.hub->scoped(f.live, QStringLiteral("two"));
    programme.tunable = true;
    const auto channel = f.app->liveTv()->channelForProgramme(programme);
    require(channel.id == programme.channelId && f.hub->userItemStateAvailable(channel.id)
            && !f.hub->userItemStateAvailable(f.hub->scoped(f.library, QStringLiteral("movie"))),
        "a channel menu checks its own source");
    state->setMenuItem(QVariant::fromValue(channel));
    waitUntil([&] { return state->menuItem().favorite; }, "On now finds a channel already marked on the server");
    state->setMenuItem({});
}

void refusedChannelFavorite(Fixture& f)
{
    auto *live = f.app->liveTv();
    live->refresh();
    waitUntil([&] { return !live->loading() && live->channels()->count() == 2; }, "channels for favourites");
    auto *state = f.app->itemState();
    const auto channel = live->channels()->movieAt(0);
    state->setMenuItem(QVariant::fromValue(channel));
    state->setFavorite(channel.id, true);
    require(live->channels()->movieAt(0).favorite, "the channel heart changes before the server answers");
    waitUntil([&] { return !state->writesPending(); }, "the source refuses the channel heart");
    require(!live->channels()->movieAt(0).favorite, "a refused channel heart goes back");
    state->setMenuItem({});
}

void programmeDetails(Fixture& f)
{
    auto *live = f.app->liveTv();
    const QString film = f.hub->scoped(f.live, QStringLiteral("film"));
    QStringList received;
    const auto connection = QObject::connect(live, &LiveTvController::programmeDetailsReady,
        [&](const MovieItem& item, bool failed) { received.append(failed ? QStringLiteral("error") : item.id); });
    live->requestProgramme(f.hub->scoped(f.live, QStringLiteral("news")));
    live->cancelProgramme();
    live->requestProgramme(film);
    waitUntil([&] { return !received.isEmpty(); }, "a programme sheet gets details");
    require(received == QStringList { film }, "a closed sheet cannot supply the next sheet's details");
    live->requestProgramme(f.hub->scoped(f.live, QStringLiteral("missing")));
    waitUntil([&] { return received.size() == 2; }, "missing programme reports a failure");
    require(received.last() == QStringLiteral("error"), "details failure is explicit");
    QObject::disconnect(connection);
}

} // namespace

SPOOL_TEST_MAIN("live-tv-app")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication application(argc, argv);
    Fixture fixture;
    channelMenuBeforeLineup(fixture);
    refusedChannelFavorite(fixture);
    programmeDetails(fixture);
    tuningFollowsTheItemsOwnAccount(fixture);
    movieMidOpenClosesTheChannel(fixture);
    slowOpensAreNotCutOff(fixture);
    stopDropsGatheringPresses(fixture);
    rejoinWaitsForStop(fixture);
    reconnectHonoursStop(fixture);
    refusedRejoinsSayWhy(fixture);
    stepsWhileReconnecting(fixture);
    channelKeysExplainAMissingLineup(fixture);
    remoteZapsOnlyLivePlayback(fixture);
    pressedChannelsExplainThemselves(fixture);
    std::cout << "live-tv-app: tuning by account, superseded opens, reconnect, remote zapping and Stop passed\n";
    return 0;
}
