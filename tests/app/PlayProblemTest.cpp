#include "../providers/ProviderFixture.h"
#include "AppTest.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "app/ArtworkService.h"
#include "app/ContentModelController.h"
#include "app/GroupPlaybackController.h"
#include "app/RemoteTargetsController.h"
#include "cache/DatabaseManager.h"
#include "models/MovieGridModel.h"
#include "models/WatchHistoryModel.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayQueueController.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QQuickImageResponse>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <functional>
#include <iostream>
#include <memory>
#include <string_view>

// A Play the viewer asked for that cannot start explains itself once, by
// name, and the reason stays with the title; anything else still toasts.
using namespace Spool;

namespace Spool {
struct PlayProblemTestAccess {
    static void posterPause(ArtworkService& art, bool expire)
    {
        auto *timer = art.openingTimer();
        bool active = false;
        QMetaObject::invokeMethod(
            timer,
            [timer, expire, &active] {
                active = timer->isActive();
                timer->setInterval(expire ? 0 : 10 * SpoolTests::kHangGuardMs);
            },
            Qt::BlockingQueuedConnection);
        SpoolTests::require(!expire || active, "the poster pause lasts until its deadline");
    }
    static void setStallClock(PlayerController& player, std::function<qint64()> clock)
    {
        player.m_stallClock = std::move(clock);
    }
    static void pollNetwork(PlayerController& player)
    {
        player.updateNetworkTransport();
    }
    static void tickBrokenStream(PlayerController& player)
    {
        player.checkBrokenStream();
    }
    // Asked for, and nothing of the place it plays from or goes to is there.
    static bool waitsForTheFirstData(PlayerController& player)
    {
        player.updateNetworkTransport();
        return player.m_demuxedUntilSeconds == 0
            && player.m_networkMetrics.value(QStringLiteral("active-streams")).toInt() > 0;
    }
    static void answerWait(GroupPlaybackController& group, int milliseconds)
    {
        group.m_answerWaitMs = milliseconds;
    }
};
} // namespace Spool

namespace {
using SpoolTests::require;
using SpoolTests::turn;
using SpoolTests::waitForCondition;
using SpoolTests::waitUntil;

bool completeWav(const QString& path)
{
    // RIFF header and 120 seconds of 8 kHz mono PCM.
    return QFileInfo(path).size() == 44 + 120 * 8000 * 2;
}

const QString& silentWav()
{
    static const QString path = QUrl(SpoolTests::silentAudio<120>().url).toLocalFile();
    return path;
}

// As the shell does when another page takes the screen, and when a sign-in ends.
void leavePage(AppController& app)
{
    app.leavePage();
}

void signInEnds(AppController& app, const QString& accountId, bool signedIn)
{
    app.playAfterSignIn(accountId, signedIn);
}

// Two accounts with the same film, or three. `mode` decides how resolve
// answers: play, throw a code, or answer `unavailable` with a valid or an
// invalid issue; `holdNext` keeps the next answer back until `release`.
class Fixture {
public:
    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    std::unique_ptr<NativeAppWindow> window;
    std::unique_ptr<PlayerController> player;
    std::unique_ptr<AppController> app;
    QString den;
    QString loft;
    QString attic;
    QStringList toasts;

    // `languages`: each copy has English and French sound and English subtitles.
    explicit Fixture(bool third = false, bool languages = false, bool loop = true, const QStringList& origins = {},
        ArtworkService *art = nullptr)
    {
        require(directory.isValid(), "play problem fixture directory");
        // Stopping playback writes watch history. A failure in a shared data
        // directory would add an unrelated toast to this fixture.
        qputenv("SPOOL_DATA_HOME", directory.path().toUtf8());
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "fixture database");
        require(QDir::setCurrent(directory.path()), "the fixture directory is the working directory");
        auto package = ProviderFixture::package(QStringLiteral("fixture.play-problem"));
        auto manifest = QJsonDocument::fromJson(package.files.value(QStringLiteral("manifest.json"))).object();
        auto capabilities = manifest.value(QStringLiteral("capabilities")).toArray();
        capabilities.append(QStringLiteral("remoteTargets"));
        capabilities.append(QStringLiteral("liveTv"));
        manifest.insert(QStringLiteral("capabilities"), capabilities);
        if (!origins.isEmpty())
            manifest.insert(QStringLiteral("origins"), QJsonArray::fromStringList(origins));
        package.files[QStringLiteral("manifest.json")] = QJsonDocument(manifest).toJson();
        package.manifest = *ProviderManifest::parse(package.files.value(QStringLiteral("manifest.json")));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
export function createSource(configuration, host) {
    const log = [];
    let mode = configuration.mode;
    let mediaUrl = configuration.media;
    let lookup = false;
    let resume = configuration.resume;
    let listing = true;
    let release = null;
    let holding = false;
    let missing = false;
    let joinRefused = false;
    const published = [];
    const groupActions = [];
    const reports = [];
    const remoteCommands = [];
    const remoteState = {state: 'stopped', commands: ['play', 'stop']};
    const film = () => ({id: configuration.copy, title: 'The Same Film', type: 'Movie', year: 2020,
        runtimeTicks: '1000000000', resumeTicks: resume, playable: !lookup,
        variants: [{id: 'file', streams: [{index: 0, type: 'Video', codec: 'h264', height: 1080}]}]});
    const pilot = () => ({id: 'pilot-' + configuration.copy, title: 'The Pilot', type: 'Episode', seriesId: 'show',
        season: 1, episode: 1, runtimeTicks: '1000000000', resumeTicks: '200000000',
        externalIds: {tvdb: '77'}});
    // One file holds the first two episodes; a listing shows it once, as the first.
    const episode = (number) => ({id: 'e' + number, title: 'Part ' + number, type: 'Episode', seriesId: 'show',
        season: 1, episode: number, mediaFileId: number < 3 ? 'double' : 'single', runtimeTicks: '1000000000'});
    return {
        episodes() {
            if (holding) {
                holding = false;
                return new Promise(resolve => { release = resolve; }).then(() => { throw new Error(mode); });
            }
            if (!listing) throw new Error(mode);
            return {items: configuration.languages ? [pilot()] : [episode(1), episode(2), episode(3)], exhausted: true};
        },
        resume() { return {items: [episode(2)], exhausted: true}; },
        describe() { return {capabilities: {search: true, reporting: true, remoteTargets: true,
            groupPlayback: true, liveTv: true}}; },
        guide() { throw new Error(mode); },
        libraries() {
            if (mode === "offline") throw new Error("network_error");
            if (!listing) throw new Error('http_500');
            return {items: [{id: 'films', title: 'Films', collectionType: 'movies'}]};
        },
        search(args) { return {items: [args.query.includes('pilot') ? pilot() : film()], exhausted: true}; },
        items(args) {
            if (mode === "offline") throw new Error("network_error");
            if (missing) return {items: [], exhausted: true};
            return {items: args.ids.map(id => id === 'show' ? {id: 'show', title: 'The Show', type: 'Series'}
                : String(id).startsWith('pilot') ? pilot()
                : /^e\d$/.test(id) ? episode(Number(id[1])) : film()), exhausted: true};
        },
        details(args) {
            if (mode === "offline") throw new Error("network_error");
            return {item: String(args.itemId).startsWith('pilot') ? pilot() : film()}; },
        setListing(args) { listing = Boolean(args.listing); return {}; },
        setResume(args) { resume = args.resume; return {}; },
        ping(args) { return host.http(args.url).then(answer => ({status: answer.status})); },
        holdNext() { holding = true; return {}; },
        release() { if (release) release(); release = null; return {}; },
        groupJoin(args) {
            if (joinRefused) throw new Error('http_500');
            groupActions.push({action: 'join', groupId: String(args.groupId)});
            return {};
        },
        refuseJoin(args) { joinRefused = Boolean(args.refused); return {}; },
        groupSend(args) {
            groupActions.push(args);
            if (args.action === 'setQueue') published.push(args.itemIds.map(String));
            return {};
        },
        clock() { return {received: Date.now(), sent: Date.now()}; },
        setMissing(args) { missing = Boolean(args.missing); return {}; },
        setUrl(args) { mediaUrl = String(args.url); return {}; },
        remoteTargets() {
            return {targets: [{id: 'tv', name: 'TV', detail: 'Fixture target', commands: ['play', 'stop'],
                origins: [], queueEditing: 'none', customControls: false}]};
        },
        remoteConnect() { return remoteState; },
        remoteState() { return remoteState; },
        remoteCommand(args) { remoteCommands.push(args.command); return {}; },
        setMode(args) { mode = args.mode; return {}; },
        setLookup(args) { lookup = Boolean(args.lookup); return {}; },
        setIssues(args) { host.emit('status', {issues: args.issues}); return {}; },
        resolve() {
            log.push(mode);
            if (holding) {
                holding = false;
                return new Promise(resolve => { release = resolve; }).then(() => answer());
            }
            return answer();
        },
        report(args) { reports.push(args || {}); return {}; },
        stats() { return {held: release !== null, log: log, remoteCommands: remoteCommands, published: published,
            groupActions: groupActions, reports: reports}; }
    };
    function answer() {
        if (mode === 'unavailable')
            return {unavailable: {code: 'streaming_server_required', severity: 'warning',
                summary: 'These streams are torrents, which need a streaming server.',
                details: ['Example Add-on'], action: 'settings', actionLabel: 'Set a streaming server'}};
        if (mode === 'invalid')
            return {unavailable: {code: 'Not A Code', severity: 'warning', summary: 'Shown nowhere.'}};
        if (mode === 'broken')
            return {url: mediaUrl + '.gone', playMethod: 'DirectPlay',
                streams: [{index: 0, type: 'Audio', codec: 'pcm_s16le', default: true}]};
        if (mode !== 'play')
            throw new Error(mode);
        if (configuration.languages)
            return {url: mediaUrl, playMethod: 'DirectPlay', streams: [
                {index: 0, type: 'Audio', codec: 'flac', language: 'eng', default: true},
                {index: 1, type: 'Audio', codec: 'flac', language: 'fra'},
                {index: 2, type: 'Subtitle', codec: 'subrip', language: 'eng'}]};
        return {url: mediaUrl, playMethod: 'DirectPlay', sourceBitrate: 128000,
            streams: [{index: 0, type: 'Audio', codec: 'pcm_s16le', default: true}]};
    }
}
)JS");
        // Stream origins contain a per-case port in the manifest.
        static const QTemporaryDir shared;
        const auto& root = origins.isEmpty() ? shared : directory;
        require(root.isValid(), "provider directory");
        const QString installs = root.filePath(QStringLiteral("providers"));
        if (!QDir(installs).exists())
            require(ProviderPackage::install(package, installs).has_value(), "fixture provider installs");
        registry = std::make_unique<ProviderRegistry>(&database);
        registry->setInstallDirectory(installs);
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        QCoro::waitFor(registry->restore());
        const auto add = [&](const char *key, const char *name, const char *copy, const char *mode,
                             const char *resume) {
            const QString media = languages ? QLatin1String(key) + QStringLiteral(".mka") : silentWav();
            require(languages ? QFile::copy(SpoolTests::fixturePath("tests/media/fixtures/two-languages.mka"),
                                    directory.filePath(media))
                              : completeWav(media),
                "the media file is complete");
            const QString id = registry->finishSetup({},
                { { QStringLiteral("module"), package.manifest.id }, { QStringLiteral("account"), QLatin1String(key) },
                    { QStringLiteral("group"), QLatin1String(key) }, { QStringLiteral("label"), QLatin1String(key) },
                    { QStringLiteral("detail"), QLatin1String(name) },
                    { QStringLiteral("origins"), QVariantList(origins.cbegin(), origins.cend()) },
                    { QStringLiteral("configuration"),
                        QVariantMap { { QStringLiteral("copy"), QLatin1String(copy) },
                            { QStringLiteral("mode"), QLatin1String(mode) }, { QStringLiteral("media"), media },
                            { QStringLiteral("languages"), languages },
                            { QStringLiteral("resume"), QLatin1String(resume) } } } });
            registry->useAccount(id);
            return id;
        };
        // The Loft copy was left 40 seconds in, so a plain Play of it resumes.
        den = add("den", "Den Plex", "a", "nothing_to_play", "0");
        loft = add("loft", "Loft", "b", "play", "400000000");
        if (third)
            attic = add("attic", "Attic", "c", "play", "0");
        waitUntil([&] { return hub->sources().size() == (third ? 3 : 2); }, "the accounts start");
        window = std::make_unique<NativeAppWindow>(QStringLiteral("play-problem-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        QFile config(directory.filePath(QStringLiteral("mpv.conf")));
        const QByteArray mpvConf
            = loop ? QByteArrayLiteral("ao=null\nloop-file=inf\n") : QByteArrayLiteral("ao=null\n");
        require(config.open(QIODevice::WriteOnly) && config.write(mpvConf) > 0, "silent mpv config writes");
        config.close();
        player->setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
        app = std::make_unique<AppController>(&database, hub.get(), art, player.get());
        QObject::connect(
            app.get(), &AppController::toastMessage, [this](const QString& message, bool) { toasts.append(message); });
        QObject::connect(app.get(), &AppController::playbackRetryMessageChanged, [this] {
            if (!app->playbackRetryMessage().isEmpty())
                toasts.append(app->playbackRetryMessage());
        });
        // As main.cpp connects them.
        QObject::connect(registry.get(), &ProviderRegistry::problem, app.get(), &AppController::showAccountProblem);
        QObject::connect(hub.get(), &SourceHub::homeProvidersChanged, [this] { ++accountChanges; });
    }
    int accountChanges = 0;

    // Waits until the app has seen the account's notes change.
    void setIssues(const QVariantList& issues, const char *what)
    {
        const int before = accountChanges;
        configure(den, "setIssues", { { QStringLiteral("issues"), issues } });
        waitUntil([&] { return accountChanges > before; }, what);
        turn(50);
    }

    // Playing `itemId`, loaded, with its position inside [from, to] seconds.
    void playsAt(const QString& itemId, double from, double to, const char *what)
    {
        waitUntil(
            [&] {
                const double at = player->positionSeconds();
                return player->fileLoaded() && app->playingItemId() == itemId && at >= from && at <= to;
            },
            what);
    }

    bool busy() const
    {
        return app->property("busy").toBool();
    }

    void joinGroup(const QString& account)
    {
        app->group()->joinGroup(hub->scoped(account, QStringLiteral("room")));
        waitUntil([&] { return app->group()->enabled(); }, "the group is joined");
    }

    // The group answers a published queue with the entry everyone starts.
    void groupQueue(const QString& account, const QString& rawItemId)
    {
        emit hub->accountEvent(account, QStringLiteral("group"),
            { { QStringLiteral("type"), QStringLiteral("queue") },
                { QStringLiteral("items"),
                    QVariantList { QVariantMap {
                        { QStringLiteral("itemId"), rawItemId }, { QStringLiteral("entryId"), rawItemId } } } },
                { QStringLiteral("index"), 0 }, { QStringLiteral("positionTicks"), QStringLiteral("0") } });
    }

    void groupEvent(const QString& account, const QString& type, QVariantMap event)
    {
        event.insert(QStringLiteral("type"), type);
        emit hub->accountEvent(account, QStringLiteral("group"), event);
    }

    // What the group was asked, or told, as `action` with `value` if it has one.
    qsizetype told(const QString& account, const char *action, const QVariant& value = {})
    {
        const QVariantList actions = QCoro::waitFor(hub->call(account, QStringLiteral("stats")))
                                         .value(QStringLiteral("groupActions"))
                                         .toList();
        return std::count_if(actions.cbegin(), actions.cend(), [&](const QVariant& entry) {
            const QVariantMap map = entry.toMap();
            return map.value(QStringLiteral("action")).toString() == QLatin1String(action)
                && (!value.isValid() || map.value(QStringLiteral("value")) == value);
        });
    }

    qsizetype published(const QString& account)
    {
        return QCoro::waitFor(hub->call(account, QStringLiteral("stats")))
            .value(QStringLiteral("published"))
            .toList()
            .size();
    }

    // Another device plays `rawItemId` here through its account.
    void remotePlay(const QString& account, const QString& rawItemId, const char *mode = "now")
    {
        app->settings()->setValue(QStringLiteral("remote/acceptCommands"), true);
        emit hub->accountEvent(account, QStringLiteral("remote"),
            { { QStringLiteral("command"), QStringLiteral("play") },
                { QStringLiteral("itemIds"), QVariantList { rawItemId } },
                { QStringLiteral("mode"), QLatin1String(mode) } });
    }

    void configure(const QString& account, const char *method, const QVariantMap& arguments)
    {
        QCoro::waitFor(hub->call(account, QLatin1String(method), arguments));
    }

    void refusedGuide(const char *code)
    {
        mode(den, code);
        try {
            QCoro::waitFor(registry->callSourceGuide(den, {}));
            require(false, "the guide refuses the read");
        } catch (const std::exception& error) {
            require(std::string_view(error.what()) == code, "the guide reports its own failure");
        }
    }

    qsizetype resolves(const QString& account)
    {
        return QCoro::waitFor(hub->call(account, QStringLiteral("stats"))).value(QStringLiteral("log")).toList().size();
    }

    // One press of Play, waited out until its answer has settled.
    void press(const std::function<void()>& play, const QString& account, const char *what)
    {
        const qsizetype before = resolves(account);
        play();
        waitUntil([&] { return resolves(account) > before; }, what);
        waitUntil([&] { return !app->property("busy").toBool(); }, what);
        turn(50);
    }

    void mode(const QString& account, const char *value)
    {
        configure(account, "setMode", { { QStringLiteral("mode"), QLatin1String(value) } });
    }

    // Search is what tells the hub which copies are the same title.
    void findCopies(const char *term, const QString& copy, qsizetype copies)
    {
        QCoro::waitFor(hub->searchItems(QLatin1String(term), 10));
        require(hub->alternatesOf(copy).size() == copies, "search merges every copy");
    }

    QVariantMap otherSource() const
    {
        return problem().value(QStringLiteral("otherSource")).toMap();
    }

    QVariantMap problem() const
    {
        return app->property("playProblem").toMap();
    }
    QVariantMap issue() const
    {
        return problem().value(QStringLiteral("issue")).toMap();
    }
    QVariantMap remembered(const QString& itemId) const
    {
        return app->property("playProblems").toMap().value(itemId).toMap();
    }
};

void onePressIsOneAnswer()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));

    // The regression: seven presses of Play on a title whose source has
    // nothing to play used to leave seven toasts and nothing on the page.
    for (int press = 0; press < 7; ++press)
        f.press([&] { f.app->playItemId(a); }, f.den, "a press of Play is answered");
    require(f.toasts.isEmpty(),
        qPrintable(
            QStringLiteral("no toast for the viewer's own Play, got %1: ").arg(f.toasts.size()) + f.toasts.join(u'|')));
    require(f.problem().value(QStringLiteral("itemId")).toString() == a
            && f.problem().value(QStringLiteral("accountId")).toString() == f.den
            && f.problem().value(QStringLiteral("sourceName")).toString() == QStringLiteral("Den Plex"),
        "the failed Play names its title, account and source");
    require(f.issue().value(QStringLiteral("code")).toString() == QStringLiteral("nothing_to_play")
            && f.issue().value(QStringLiteral("summary")).toString()
                == QStringLiteral("Den Plex has nothing it can play for this item.")
            && f.issue().value(QStringLiteral("action")).toString().isEmpty()
            && !f.problem().value(QStringLiteral("retry")).toBool(),
        "nothing to play reads in Spool's words, with no settings to offer and nothing to try again");
    require(f.problem().value(QStringLiteral("otherSource")).toMap().isEmpty(),
        "no other copy is offered while the title has none");
    f.app->dismissPlayProblem();
    require(f.problem().isEmpty() && f.remembered(a).value(QStringLiteral("itemId")).toString() == a,
        "closing the dialog leaves the problem with the title");

    // The provider's own answer wins, exactly as it gave it.
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("unavailable") } });
    f.press([&] { f.app->playItemId(a); }, f.den, "an unavailable answer is shown");
    require(f.issue().value(QStringLiteral("code")).toString() == QStringLiteral("streaming_server_required")
            && f.issue().value(QStringLiteral("severity")).toString() == QStringLiteral("warning")
            && f.issue().value(QStringLiteral("summary")).toString()
                == QStringLiteral("These streams are torrents, which need a streaming server.")
            && f.issue().value(QStringLiteral("details")).toStringList()
                == QStringList { QStringLiteral("Example Add-on") }
            && f.issue().value(QStringLiteral("action")).toString() == QStringLiteral("settings")
            && f.issue().value(QStringLiteral("actionLabel")).toString() == QStringLiteral("Set a streaming server"),
        "resolve's unavailable answer is the reason");
    // An answer that is not a valid issue is the bare code nothing_to_play.
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("invalid") } });
    f.press([&] { f.app->playItemId(a); }, f.den, "an invalid unavailable answer is shown");
    require(f.issue().value(QStringLiteral("code")).toString() == QStringLiteral("nothing_to_play")
            && f.issue().value(QStringLiteral("summary")).toString()
                == QStringLiteral("Den Plex has nothing it can play for this item."),
        "an invalid unavailable answer reads as nothing to play");

    // A standing note of the account with the thrown code is the reason, and
    // nothing to play offers the account's own fix.
    const QVariantMap standing { { QStringLiteral("code"), QStringLiteral("no_stream_addons") },
        { QStringLiteral("severity"), QStringLiteral("warning") },
        { QStringLiteral("summary"), QStringLiteral("No add-on on this account provides streams.") },
        { QStringLiteral("action"), QStringLiteral("settings") },
        { QStringLiteral("actionLabel"), QStringLiteral("Review add-ons") } };
    f.app->dismissPlayProblem();
    f.setIssues({ standing }, "the account gains a note");
    require(f.remembered(a).isEmpty(), "a changed account note forgets a problem whose dialog is closed");
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("no_stream_addons") } });
    f.press([&] { f.app->playItemId(a); }, f.den, "a standing issue's code is shown");
    require(f.issue().value(QStringLiteral("code")).toString() == QStringLiteral("no_stream_addons")
            && f.issue().value(QStringLiteral("summary")).toString()
                == QStringLiteral("No add-on on this account provides streams.")
            && f.issue().value(QStringLiteral("actionLabel")).toString() == QStringLiteral("Review add-ons"),
        "a thrown code that names a standing issue is that issue");
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("nothing_to_play") } });
    f.press([&] { f.app->playItemId(a); }, f.den, "nothing to play with an account note");
    require(f.issue().value(QStringLiteral("code")).toString() == QStringLiteral("nothing_to_play")
            && f.issue().value(QStringLiteral("action")).toString() == QStringLiteral("settings")
            && f.issue().value(QStringLiteral("actionLabel")).toString() == QStringLiteral("Review add-ons"),
        "nothing to play offers the account's first note with an action");
    // A provider often reports the cause as the failed Play returns. Behind
    // the dialog nothing can have been fixed, so a note that changes then
    // keeps the dialog and the problem.
    QVariantMap reworded = standing;
    reworded.insert(QStringLiteral("summary"), QStringLiteral("No add-on on this account can play streams."));
    f.setIssues({ reworded }, "the account's note changes while the dialog is up");
    require(f.problem().value(QStringLiteral("itemId")).toString() == a,
        "a note that changes behind the dialog does not close it");
    f.app->dismissPlayProblem();
    require(!f.remembered(a).isEmpty(), "closing the dialog leaves the line");
    f.setIssues({}, "the account's notes clear after the dialog closed");
    require(f.remembered(a).isEmpty(), "a change once the dialog is closed forgets the problem");

    // A restart of the account forgets it too.
    f.press([&] { f.app->playItemId(a); }, f.den, "a press before the restart");
    require(!f.remembered(a).isEmpty(), "the problem is remembered before the restart");
    f.app->dismissPlayProblem();
    f.registry->retryAccount(f.den);
    waitUntil([&] { return f.remembered(a).isEmpty(); }, "restarting the account forgets the problem");
    waitUntil([&] { return f.hub->source(f.den) != nullptr; }, "the account is back");

    // Another copy is offered only once it is known to play.
    const auto film = [&](const char *what) {
        const auto found = QCoro::waitFor(f.hub->searchItems(QStringLiteral("same film"), 10));
        require(found.size() == 1 && f.hub->alternatesOf(a).size() == 2, what);
    };
    f.configure(f.loft, "setLookup", { { QStringLiteral("lookup"), true } });
    film("search merges both copies while the other only lists the film");
    f.press([&] { f.app->playItemId(a); }, f.den, "a press while the other copy only lists the film");
    require(f.problem().value(QStringLiteral("otherSource")).toMap().isEmpty(),
        "a copy with nothing to play is not offered");
    f.configure(f.loft, "setLookup", { { QStringLiteral("lookup"), false } });
    film("search merges both playable copies");
    f.press([&] { f.app->playItemId(a); }, f.den, "a press with another playable copy");
    const QVariantMap other = f.problem().value(QStringLiteral("otherSource")).toMap();
    require(other.value(QStringLiteral("itemId")).toString() == b
            && other.value(QStringLiteral("name")).toString() == QStringLiteral("Loft"),
        "the other playable copy is offered by name");
    const qsizetype loftResolves = f.resolves(f.loft);
    f.app->playOtherSource();
    waitUntil([&] { return f.resolves(f.loft) > loftResolves; }, "the other copy is asked to play");
    waitUntil([&] { return f.player->fileLoaded() && f.app->playingItemId() == b; }, "the other copy plays");
    require(f.problem().isEmpty(), "playing the other copy closes the dialog");
    require(!f.remembered(a).isEmpty(), "the title's own copy keeps its problem");
    f.playsAt(b, 39, 60, "a plain Play of the other copy resumes where it was left");

    // "Play from" repeats what was asked: a restart starts the other copy
    // from the beginning, and a carried position carries on.
    f.press([&] { f.app->playItemId(a, true); }, f.den, "a restart fails");
    qsizetype asked = f.resolves(f.loft);
    f.app->playOtherSource();
    waitUntil([&] { return f.resolves(f.loft) > asked; }, "the other copy is asked to restart");
    f.playsAt(b, 0, 15, "a restart played from another copy starts from the beginning");
    f.press([&] { f.app->playItemIdFrom(a, 300000000, 1000000000); }, f.den, "a play from a position fails");
    asked = f.resolves(f.loft);
    f.app->playOtherSource();
    waitUntil([&] { return f.resolves(f.loft) > asked; }, "the other copy is asked to play from the position");
    f.playsAt(b, 29, 38, "a position carried to the failed copy goes on to the other copy");

    // A launch from outside keeps its toast; a step through the queue is the
    // viewer's.
    f.press([&] { f.app->playLocalItemId(a); }, f.den, "a launch from outside fails");
    require(f.toasts.size() == 1 && f.problem().isEmpty(), "a launch from outside toasts");
    f.app->addToQueueFromItem(QCoro::waitFor(f.hub->fetchItemDetails(a)));
    waitUntil([&] { return f.app->playQueue()->count() >= 2; }, "the title joins the queue");
    require(f.toasts.size() == 2, "which is said");
    f.toasts.removeLast();
    f.press([&] { f.app->playQueueNext(); }, f.den, "a queue step fails");
    require(f.toasts.size() == 1 && f.problem().value(QStringLiteral("itemId")).toString() == a,
        "a queue step gets the dialog");

    // Try again repeats exactly the request that failed, and a Play of the
    // title that starts forgets its problem. A play from a position:
    f.press([&] { f.app->playItemIdFrom(a, 300000000, 1000000000); }, f.den, "a play from a position fails");
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("play") } });
    f.app->retryPlay(a);
    // The playing item changes as soon as the Play is asked for; the problem
    // goes only once the title has started.
    waitUntil([&] { return f.remembered(a).isEmpty(); }, "a Play that starts forgets the problem");
    f.playsAt(a, 29, 38, "trying again plays from the same position");
    require(f.toasts.size() == 1,
        qPrintable(QStringLiteral("no toast after the Play starts, got: ") + f.toasts.join(u'|')));

    // A play from watch history, which keeps its own position.
    f.app->stopPlayback();
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("nothing_to_play") } });
    const MovieItem aItem = QCoro::waitFor(f.hub->fetchItemDetails(a));
    const MovieItem bItem = QCoro::waitFor(f.hub->fetchItemDetails(b));
    // main.cpp names the accounts history covers; here that is both.
    f.app->watchHistory()->setAccounts({ f.den, f.loft }, { f.den, f.loft });
    f.app->watchHistory()->record(f.den, aItem, 500000000, 1000000000, false);
    require(f.app->watchHistory()->resumePosition(f.den, a).has_value(), "the history entry is kept");
    f.press([&] { f.app->playFromHistory(f.den, a); }, f.den, "a play from history fails");
    require(f.problem().value(QStringLiteral("itemId")).toString() == a, "a failed play from history explains itself");
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("play") } });
    f.app->retryPlay();
    f.playsAt(a, 49, 58, "trying again plays from the history position");

    // A play from a list starts the list at the same row again, or plays the
    // title alone once the row holds something else.
    MovieGridModel *list = f.app->content()->detailSeasons();
    for (const bool rowHolds : { true, false }) {
        f.app->stopPlayback();
        f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("nothing_to_play") } });
        list->setMovies({ bItem, aItem });
        f.press([&] { f.app->playFromModel(list, 1); }, f.den, "a play from a list fails");
        require(
            f.problem().value(QStringLiteral("itemId")).toString() == a, "a failed play from a list explains itself");
        if (!rowHolds)
            list->setMovies({ bItem });
        f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("play") } });
        f.app->retryPlay();
        f.playsAt(a, 0, 60, "trying again plays the title");
        require(f.app->playQueue()->count() == (rowHolds ? 2 : 1),
            rowHolds ? "trying again starts the list at the same row" : "a row that changed plays the title alone");
    }

    f.app->stopPlayback();

    // Continue Watching holds the second half of a double episode, whose file
    // plays as the first: the failure is still the pressed title's.
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("nothing_to_play") } });
    f.app->dismissPlayProblem();
    f.toasts.clear();
    MovieGridModel watching(nullptr);
    watching.setMovies(QCoro::waitFor(f.hub->fetchResumeItems(10)));
    int half = -1;
    for (int row = 0; row < watching.count(); ++row) {
        if (watching.movieAt(row).id == f.hub->scoped(f.den, QStringLiteral("e2")))
            half = row;
    }
    require(half >= 0, "Continue Watching lists the second half");
    const QString pressed = watching.movieAt(half).id;
    f.press([&] { f.app->playFromModel(&watching, half); }, f.den, "a play from Continue Watching fails");
    require(f.problem().value(QStringLiteral("itemId")).toString() == pressed && f.toasts.isEmpty(),
        "a failed play from Continue Watching explains itself, under the title that was pressed");
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("play") } });
    f.app->retryPlay();
    waitUntil([&] { return f.player->fileLoaded() && f.remembered(pressed).isEmpty(); },
        "once its file starts, the title's problem goes");
    f.app->stopPlayback();

    // The item menu's Play finds the title's row, or plays it alone once it
    // has left the list; the source menu plays the copy that was picked.
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("nothing_to_play") } });
    f.configure(f.loft, "setMode", { { QStringLiteral("mode"), QStringLiteral("nothing_to_play") } });
    const struct {
        const char *what;
        std::function<void()> play;
        const QString& account;
        const QString& title;
    } presses[] = {
        { "Play in the menu of a row", [&] { f.app->playFromModel(list, list->rowCount() - 1); }, f.loft, b },
        { "Play in the menu of a title that left its list", [&] { f.app->playItemId(a); }, f.den, a },
        { "a copy picked in the source menu", [&] { f.app->playItemIdFrom(b, 300000000, 1000000000); }, f.loft, b },
    };
    list->setMovies({ aItem, bItem });
    for (const auto& press : presses) {
        f.app->dismissPlayProblem();
        f.press(press.play, press.account, press.what);
        require(
            f.problem().value(QStringLiteral("itemId")).toString() == press.title && f.toasts.isEmpty(), press.what);
    }

    // A request that finds the server down also marks the account. The dialog
    // says so for the Play; the account's own notice would say it twice.
    f.app->dismissPlayProblem();
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("http_500") } });
    f.press([&] { f.app->playItemId(a); }, f.den, "a Play meets a server that is down");
    require(f.problem().value(QStringLiteral("itemId")).toString() == a && f.toasts.isEmpty(),
        "a server that is down is explained once");
    f.app->showAccountProblem(QStringLiteral("Can't connect."), true, f.den);
    require(f.toasts.size() == 1, "the account's notice still shows while no Play is starting");
    f.toasts.clear();

    // So does one that finds the sign-in expired, whose fix is signing in.
    f.app->dismissPlayProblem();
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("http_401") } });
    f.press([&] { f.app->playItemId(a); }, f.den, "a Play meets an expired sign-in");
    require(f.problem().value(QStringLiteral("itemId")).toString() == a && f.toasts.isEmpty()
            && f.issue().value(QStringLiteral("action")).toString() == QStringLiteral("signIn"),
        "an expired sign-in is explained once, with its fix");

    // Back from the player opens the title's page out of the play queue, so
    // Play there starts from the queue's own row.
    f.app->dismissPlayProblem();
    require(f.app->playQueue()->currentItem().id == a, "the failed title is the queue's row");
    const int queueRow = f.app->playQueue()->currentIndex();
    f.press([&] { f.app->playFromModel(f.app->playQueue(), queueRow); }, f.den, "a Play from the queue's page fails");
    require(f.problem().value(QStringLiteral("itemId")).toString() == a && f.toasts.isEmpty(),
        "a Play from the page the player returns to explains itself");
    f.press([&] { f.app->retryPlay(); }, f.den, "trying again repeats it");
    require(f.problem().value(QStringLiteral("itemId")).toString() == a && f.toasts.isEmpty(),
        "trying again from that page explains itself");

    // Closing the source's own picker calls the Play off: nothing went wrong.
    f.app->dismissPlayProblem();
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("playback_cancelled") } });
    f.press([&] { f.app->playItemId(a); }, f.den, "a Play is called off");
    require(f.problem().isEmpty() && f.toasts.isEmpty() && f.app->property("startingPlayItemId").toString().isEmpty(),
        "a Play the viewer called off says nothing");

    // A row that only opens a folder starts no Play, so nothing spins.
    MovieItem folder = aItem;
    folder.id = f.hub->scoped(f.den, QStringLiteral("folder"));
    folder.itemType = QStringLiteral("Folder");
    MovieGridModel shelf(nullptr);
    shelf.setMovies({ folder });
    f.app->playFromModel(&shelf, 0);
    require(f.app->property("startingPlayItemId").toString().isEmpty(), "opening a folder starts no Play");
}

// A Play from this device's history stays on this device, at the place the
// history kept, whichever copy plays it.
void historyStaysOnThisDevice()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
    f.findCopies("same film", a, 2);
    const MovieItem aItem = QCoro::waitFor(f.hub->fetchItemDetails(a));
    f.app->watchHistory()->setAccounts({ f.den, f.loft }, { f.den, f.loft });
    f.app->watchHistory()->record(f.den, aItem, 700000000, 1000000000, false);

    RemoteTargetsController remote(f.hub.get(), f.registry.get(), nullptr);
    // An offscreen application never becomes active.
    remote.setForeground(true);
    remote.setChooserVisible(true);
    waitUntil([&] { return remote.targets().size() > 1 && !remote.busy(); }, "the remote target is listed");
    remote.setChooserVisible(false);
    remote.selectTarget(f.hub->scoped(f.loft, QStringLiteral("tv")));
    waitUntil([&] { return !remote.busy() && !remote.selectedTargetId().isEmpty(); }, "the remote target connects");
    f.app->attachRemoteTargets(&remote);

    f.press([&] { f.app->playFromHistory(f.den, a); }, f.den, "a play from history fails");
    require(f.otherSource().value(QStringLiteral("itemId")).toString() == b, "the other copy is offered");
    f.app->playOtherSource();
    turn(400);
    const auto commands = [&](const QString& account) {
        return QCoro::waitFor(f.hub->call(account, QStringLiteral("stats")))
            .value(QStringLiteral("remoteCommands"))
            .toList()
            .size();
    };
    require(commands(f.loft) == 0 && commands(f.den) == 0, "nothing from the history goes to the other device");
    f.playsAt(b, 69, 80, "the other copy plays here, from the place the history kept");
    f.app->attachRemoteTargets(nullptr);
}

// The button plays the copy it names, for as long as it names it.
void theButtonPlaysTheCopyItNames()
{
    Fixture f(true);
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
    const QString c = f.hub->scoped(f.attic, QStringLiteral("c"));
    f.findCopies("same film", a, 3);
    const auto offered = [&] { return f.otherSource().value(QStringLiteral("itemId")).toString(); };
    f.press([&] { f.app->playItemId(a); }, f.den, "a Play fails with two other copies");
    const QString first = offered();
    require(first == b || first == c, "another copy is offered");
    // Ranking may move behind the dialog; the button's words have not.
    f.hub->noteHeavyBuffering(first);
    f.app->playOtherSource();
    waitUntil([&] { return f.player->fileLoaded() && f.app->playingItemId() != a; }, "a copy plays");
    require(f.app->playingItemId() == first, "the copy the button named is the one that plays");
    f.app->stopPlayback();

    // A copy whose server drops out is no longer offered, and comes back.
    f.app->dismissPlayProblem();
    f.configure(f.attic, "setLookup", { { QStringLiteral("lookup"), true } });
    f.findCopies("same film", a, 3);
    f.press([&] { f.app->playItemId(a); }, f.den, "a Play fails with one other copy that plays");
    require(offered() == b, "the copy that plays is offered");
    f.configure(f.loft, "setListing", { { QStringLiteral("listing"), false } });
    QCoro::waitFor(f.hub->fetchLibraries());
    waitUntil([&] { return offered().isEmpty(); }, "a copy whose server dropped out leaves the dialog");
    require(!f.problem().isEmpty(), "the dialog stays");
    f.configure(f.loft, "setListing", { { QStringLiteral("listing"), true } });
    QCoro::waitFor(f.hub->fetchLibraries());
    waitUntil([&] { return offered() == b; }, "the copy is offered again once its server answers");
    f.app->playOtherSource();
    waitUntil([&] { return f.player->fileLoaded() && f.app->playingItemId() == b; }, "and the button plays it");
}

// "Play from" goes on where the viewer was, in the languages they had.
void theOtherCopyResumesWhereTheViewerWas()
{
    Fixture f(false, true);
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
    f.findCopies("same film", a, 2);
    f.mode(f.den, "play");
    f.app->playItemIdFrom(a, 750000000, 1000000000);
    f.playsAt(a, 74, 90, "the first copy plays");
    waitUntil([&] { return f.player->audioTracks().size() == 2 && f.player->subtitleTracks().size() == 2; },
        "its languages are known");
    f.player->selectAudio(1);
    f.player->selectSubtitle(1);
    waitUntil([&] { return f.player->selectedAudioIndex() == 1 && f.player->selectedSubtitleIndex() == 1; },
        "the viewer picks French with English subtitles");
    f.app->stopPlayback();
    waitUntil([&] { return !f.player->sessionActive(); }, "the first copy stops");

    f.mode(f.den, "http_403");
    f.press([&] { f.app->playItemId(a); }, f.den, "its server refuses to resume it");
    f.app->playOtherSource();
    f.playsAt(b, 74, 95, "the other copy goes on where the viewer was, not at its own old place");
    waitUntil([&] { return f.player->selectedAudioIndex() == 1 && f.player->selectedSubtitleIndex() == 1; },
        "in French with English subtitles");
    f.app->stopPlayback();

    // An episode's languages are kept for its series, across restarts.
    const QString pilotA = f.hub->scoped(f.den, QStringLiteral("pilot-a"));
    const QString pilotB = f.hub->scoped(f.loft, QStringLiteral("pilot-b"));
    f.findCopies("the pilot", pilotA, 2);
    f.database.saveSeriesTrackPreference({ f.den, f.hub->scoped(f.den, QStringLiteral("show")) }, TrackKind::Subtitle,
        SeriesTrackPreference { QStringLiteral("lang:en"), 1, false });
    f.press([&] { f.app->playItemId(pilotA); }, f.den, "its server refuses an episode");
    f.app->playOtherSource();
    f.playsAt(pilotB, 19, 40, "the other server's episode plays from the same place");
    waitUntil([&] { return f.player->selectedSubtitleIndex() == 1; }, "with the subtitles the series is watched with");
}

// A copy that refused is not the way out of the next refusal.
void everyCopyRefusesOnce()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
    f.findCopies("same film", a, 2);
    f.mode(f.den, "http_403");
    f.mode(f.loft, "http_403");
    f.press([&] { f.app->playItemId(a); }, f.den, "the first copy refuses");
    require(f.otherSource().value(QStringLiteral("itemId")).toString() == b, "the other copy is offered");
    f.press([&] { f.app->playOtherSource(); }, f.loft, "the other copy refuses");
    require(f.otherSource().isEmpty(), "a copy that has refused is not offered again");
    const auto allRefused = [&] {
        return f.issue().value(QStringLiteral("summary")).toString()
            == QStringLiteral("Den Plex and Loft couldn’t play this item.")
            && f.issue().value(QStringLiteral("action")).toString().isEmpty()
            && f.problem().value(QStringLiteral("retry")).toBool() && f.otherSource().isEmpty();
    };
    require(allRefused(), "one sentence says no copy plays, with nothing but Try again and Close");
    require(f.issue().value(QStringLiteral("details")).toStringList().size() == 2, "each copy's reason is under it");
    require(f.remembered(b).value(QStringLiteral("issue")).toMap().value(QStringLiteral("summary")).toString()
            == QStringLiteral("Loft doesn’t allow this account to play this item."),
        "the copy's own page keeps its own reason");
    f.press([&] { f.app->retryPlay(); }, f.loft, "trying again asks once more");
    require(allRefused(), "and is answered the same way");
    f.app->dismissPlayProblem();

    // Trying again asks the copy it can help, and never starts the round over.
    f.mode(f.den, "http_500");
    f.press([&] { f.app->playItemId(a); }, f.den, "the first copy's server is in trouble");
    f.press([&] { f.app->playOtherSource(); }, f.loft, "the other copy still refuses");
    require(allRefused(), "one answer for both again");
    const qsizetype loft = f.resolves(f.loft);
    for (int i = 0; i < 2; ++i) {
        f.press([&] { f.app->retryPlay(); }, f.den, "trying again asks the copy that may have recovered");
        require(allRefused() && f.resolves(f.loft) == loft, "still one answer for every copy");
    }
    f.app->dismissPlayProblem();
    // A new press is a new attempt.
    f.press([&] { f.app->playItemId(a); }, f.den, "a new press of Play");
    require(f.otherSource().value(QStringLiteral("itemId")).toString() == b, "offers the other copy again");
    require(f.toasts.isEmpty(), "none of it toasts");
}

// The dialog is about one attempt: whatever plays next takes it away.
void theDialogGoesWhenSomethingElsePlays()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
    f.press([&] { f.app->playItemId(a); }, f.den, "a Play fails");
    f.app->playLocalItemId(b);
    waitUntil([&] { return f.player->fileLoaded() && f.app->playingItemId() == b; }, "another title plays");
    require(f.problem().isEmpty(), "a title played from elsewhere takes the dialog away");
    require(!f.remembered(a).isEmpty(), "the title's page keeps the reason");
    f.app->stopPlayback();
    f.press([&] { f.app->playItemId(a); }, f.den, "the Play fails again");
    f.app->playLocalFiles({ QUrl::fromLocalFile(silentWav()) });
    require(f.problem().isEmpty() && !f.remembered(a).isEmpty(), "so does a file opened from outside");
}

// Play on an album, a show or a season is a press of Play like any other.
void containersExplainThemselves()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    const QString show = f.hub->scoped(f.den, QStringLiteral("show"));
    const QString season = f.hub->scoped(f.den, QStringLiteral("season"));
    MovieGridModel *tracks = f.app->content()->detailSeasons();
    const QString second = f.hub->scoped(f.den, QStringLiteral("pilot-a"));
    tracks->setMovies({ QCoro::waitFor(f.hub->fetchItemDetails(a)), QCoro::waitFor(f.hub->fetchItemDetails(second)) });
    f.press([&] { f.app->playModel(tracks, false); }, f.den, "an album fails");
    require(f.problem().value(QStringLiteral("itemId")).toString() == a && f.toasts.isEmpty(),
        "an album that can't start explains itself");
    f.press([&] { f.app->retryPlay(); }, f.den, "trying the album again");
    const auto *queue = f.app->playQueue();
    require(!f.problem().isEmpty() && f.toasts.isEmpty() && queue->count() == 2 && queue->currentIndex() == 0
            && queue->itemAt(0).id == a && queue->itemAt(1).id == second,
        "trying again plays the whole album again, in its order");
    const struct {
        QString seriesId;
        QString seasonId;
        const QString& pressed;
    } presses[] { { show, {}, show }, { show, season, season } };
    for (const auto& press : presses) {
        f.app->dismissPlayProblem();
        f.press([&] { f.app->playEpisodicContainer(press.seriesId, press.seasonId); }, f.den, "a show fails");
        require(f.problem().value(QStringLiteral("itemId")).toString() == press.pressed && f.toasts.isEmpty(),
            "a show or season whose episode can't start explains itself, under what was pressed");
        f.press([&] { f.app->retryPlay(); }, f.den, "trying the show again");
        require(f.problem().value(QStringLiteral("itemId")).toString() == press.pressed && f.toasts.isEmpty(),
            "trying again is the same request");
        // The listing itself can be what fails.
        f.app->dismissPlayProblem();
        f.configure(f.den, "setListing", { { QStringLiteral("listing"), false } });
        f.app->playEpisodicContainer(press.seriesId, press.seasonId);
        waitUntil([&] { return !f.app->property("busy").toBool(); }, "the listing answers");
        require(f.problem().value(QStringLiteral("itemId")).toString() == press.pressed && f.toasts.isEmpty(),
            "a listing that can't be read explains itself too");
        f.configure(f.den, "setListing", { { QStringLiteral("listing"), true } });
    }
    f.app->dismissPlayProblem();
    f.mode(f.den, "play");
    f.app->playEpisodicContainer(show, {});
    waitUntil([&] { return f.player->fileLoaded() && f.remembered(show).isEmpty(); },
        "a show that starts forgets its problem");
}

// Presses that land while a Play is on its way belong to it.
void onePlayAtATime()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    f.mode(f.den, "http_500");
    MovieGridModel watching(nullptr);
    watching.setMovies({ QCoro::waitFor(f.hub->fetchItemDetails(a)) });
    const auto settle = [&](const char *what) {
        f.configure(f.den, "release", {});
        waitUntil([&] { return !f.app->property("busy").toBool(); }, what);
        turn(100);
    };
    f.configure(f.den, "holdNext", {});
    f.app->playFromModel(&watching, 0);
    waitUntil([&] { return f.resolves(f.den) == 1; }, "the server is asked");
    f.app->playFromModel(&watching, 0);
    f.app->playItemId(a);
    turn(100);
    settle("the server answers");
    require(f.resolves(f.den) == 1, "a second tap on a title that is starting asks nothing");
    require(f.problem().value(QStringLiteral("itemId")).toString() == a && f.toasts.isEmpty(),
        "and the first tap is still answered");

    // Something another device adds to the queue is not a Play.
    f.app->dismissPlayProblem();
    f.app->settings()->setValue(QStringLiteral("remote/acceptCommands"), true);
    f.configure(f.den, "holdNext", {});
    f.app->playItemId(a);
    waitUntil([&] { return f.resolves(f.den) == 2; }, "the server is asked again");
    emit f.hub->accountEvent(f.loft, QStringLiteral("remote"),
        { { QStringLiteral("command"), QStringLiteral("play") },
            { QStringLiteral("itemIds"), QVariantList { QStringLiteral("b") } },
            { QStringLiteral("mode"), QStringLiteral("last") } });
    turn(100);
    settle("the server answers again");
    require(f.problem().value(QStringLiteral("itemId")).toString() == a && f.toasts.isEmpty(),
        "adding to the queue meanwhile leaves the Play its answer");
}

void aRefusedFilmKeepsItsExplanation()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    QObject::disconnect(f.hub.get(), &Provider::sessionStarted, f.app.get(), nullptr);
    const auto details = [&] { QCoro::waitFor(f.registry->callSourceItem(f.den, "details", { { "itemId", "b" } })); };
    const auto play = [&](const char *code) {
        f.mode(f.den, code);
        f.app->playItemId(a);
        waitUntil([&] { return !f.problem().isEmpty(); }, "the refusal is explained");
        f.app->dismissPlayProblem();
        require(!f.remembered(a).isEmpty(), "the title keeps the explanation");
    };
    play("http_500");
    const auto explanation = f.remembered(a);
    details();
    require(f.remembered(a) == explanation, "another title loading cannot fix this film");
    f.refusedGuide("network_error");
    details();
    require(f.remembered(a) == explanation, "even an outage ending cannot fix a refused film");

    play("offline");
    require(f.registry->phase(f.den) == AccountPhase::Failed, "the server is still away");
    f.mode(f.den, "play");
    details();
    require(f.remembered(a).isEmpty(), "recovery clears an explanation about the outage itself");
}

void oneBrokenReadDoesNotRestartTheAccount()
{
    Fixture f;
    // Only the reads below should run during this sequence.
    QObject::disconnect(f.hub.get(), &Provider::sessionStarted, f.app.get(), nullptr);
    int recoveries = 0;
    QObject::connect(f.hub.get(), &SourceHub::sourceAvailable, f.app.get(), [&](const QString& id) {
        if (id == f.den)
            ++recoveries;
    });
    const auto details = [&] { QCoro::waitFor(f.registry->callSourceItem(f.den, "details", { { "itemId", "a" } })); };
    int warnings = 0;
    for (int minute = 0; minute < 10; ++minute) {
        f.refusedGuide("http_503");
        warnings += f.registry->phase(f.den) == AccountPhase::Failed;
        details();
    }
    require(!warnings && !recoveries, "a broken guide never takes the account down and wakes retries");
    f.refusedGuide("http_503");
    f.refusedGuide("http_502");
    require(f.registry->phase(f.den) == AccountPhase::Failed, "consecutive gateway failures mark the account");
    details();
    require(f.registry->phase(f.den) == AccountPhase::Running && recoveries == 1, "one recovery wakes retries once");
}

// A server that answers again is no reason to pull the dialog from under OK.
void recoveryWaitsForTheDialog()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    f.configure(f.den, "setListing", { { QStringLiteral("listing"), false } });
    QCoro::waitFor(f.hub->fetchLibraries());
    f.press([&] { f.app->playItemId(a); }, f.den, "a Play fails on a server in trouble");
    f.configure(f.den, "setListing", { { QStringLiteral("listing"), true } });
    QCoro::waitFor(f.hub->fetchLibraries());
    turn(50);
    require(f.problem().value(QStringLiteral("itemId")).toString() == a, "the dialog stays when the server answers");
    f.app->dismissPlayProblem();
    require(f.remembered(a).isEmpty(), "once closed, the reason no longer holds");
}

// Signing in again goes on with what the viewer asked to play.
void signingInGoesOnWithThePlay()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    const auto signIn = [&] {
        const QPointer<Provider> before(f.hub->source(f.den));
        f.registry->retryAccount(f.den);
        waitUntil([&] { return f.hub->source(f.den) && f.hub->source(f.den) != before; }, "the account is back");
        f.mode(f.den, "play");
        signInEnds(*f.app, f.den, true);
    };
    f.mode(f.den, "http_401");
    f.press([&] { f.app->playItemIdFrom(a, 600000000, 1000000000); }, f.den, "the sign-in has expired");
    f.app->keepPlayForSignIn();
    f.app->dismissPlayProblem();
    signIn();
    f.playsAt(a, 59, 75, "after signing in, the title goes on where it was asked to");
    f.app->stopPlayback();

    // Anything played meanwhile is what the viewer wants now.
    f.mode(f.den, "http_401");
    f.press([&] { f.app->playItemId(a); }, f.den, "the sign-in expires again");
    f.app->keepPlayForSignIn();
    f.app->playLocalItemId(f.hub->scoped(f.loft, QStringLiteral("b")));
    waitUntil([&] { return f.player->fileLoaded(); }, "another title plays instead");
    const qsizetype before = f.resolves(f.den);
    f.mode(f.den, "play");
    signInEnds(*f.app, f.den, true);
    turn(200);
    require(f.resolves(f.den) == before, "a sign-in finished later does not take the player over");
}

// Three answers, and never two for one failure.
void everyFailureHasOneAnswer()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
    f.findCopies("same film", a, 2);

    // The viewer's Play, whose file never opens.
    f.mode(f.den, "broken");
    f.app->playItemId(a);
    waitUntil([&] { return !f.problem().isEmpty(); }, "a file that never opens gets the dialog");
    turn(100);
    require(f.problem().value(QStringLiteral("itemId")).toString() == a && f.toasts.isEmpty(),
        "and no toast with Try again next to it");
    require(f.issue().value(QStringLiteral("summary")).toString()
            == QStringLiteral("Spool could not play the file Den Plex sent."),
        "it says that the file is the trouble");
    require(!f.app->property("busy").toBool() && !f.app->playbackRetrying()
            && !f.app->property("playbackTransition").toBool(),
        "nothing keeps loading");
    require(f.otherSource().value(QStringLiteral("itemId")).toString() == b,
        "the other copy is offered for a broken file too");
    f.app->playOtherSource();
    waitUntil([&] { return f.player->fileLoaded() && f.player->playbackItemId() == b; }, "the other copy plays");
    require(f.problem().isEmpty() && f.toasts.isEmpty(), "its start ends the attempt");

    // Playback that had started and broke.
    f.player->stopWithReason(QStringLiteral("the stream broke"));
    emit f.player->playbackLoadFailed(b, 250'000'000, QStringLiteral("Stream lost"), false, std::nullopt, false);
    turn(100);
    require(f.toasts.size() == 1 && !f.app->playbackRetryMessage().isEmpty() && f.problem().isEmpty(),
        "a stream that breaks offers Try again once, without the dialog");

    // The account's own notice adds nothing while Spool reconnects.
    f.toasts.clear();
    f.mode(f.loft, "http_500");
    f.configure(f.loft, "holdNext", {});
    emit f.player->playbackInterrupted(b, 250'000'000, true, std::nullopt, false);
    require(f.app->playbackRetrying(), "Spool reconnects on its own");
    f.app->showAccountProblem(QStringLiteral("Can't connect to Loft."), true, f.loft);
    require(f.toasts.isEmpty(), "the account's notice waits for the reconnect");
    turn(50);
    f.configure(f.loft, "release", {});
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "the reconnect gives up");
    require(f.toasts.size() == 1 && !f.app->playbackRetryMessage().isEmpty() && f.problem().isEmpty(),
        "a reconnect that gives up offers Try again once");

    // Something that went on by itself.
    f.toasts.clear();
    f.app->stopPlayback();
    f.mode(f.den, "http_403");
    f.app->playQueue()->playNow(std::vector { QCoro::waitFor(f.hub->fetchItemDetails(a)) }, 0, false);
    f.app->playQueueItem(0);
    waitUntil([&] { return !f.problem().isEmpty(); }, "a queue step that fails gets the dialog");
    turn(100);
    require(f.toasts.isEmpty() && !f.busy(), "and no toast next to it");
}

// A Play belongs to the page it was asked from, until its first picture.
void leavingThePageCallsThePlayOff()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    f.mode(f.den, "http_500");
    f.press([&] { f.app->playItemId(a); }, f.den, "a Play fails");
    const auto retryThenLeave = [&] {
        const qsizetype before = f.resolves(f.den);
        f.configure(f.den, "holdNext", {});
        f.app->retryPlay();
        waitUntil([&] { return f.resolves(f.den) > before; }, "the slow server is asked again");
        leavePage(*f.app);
        require(!f.busy(), "leaving the page ends the wait");
        f.configure(f.den, "release", {});
        turn(200);
    };
    retryThenLeave();
    require(f.problem().isEmpty() && f.toasts.isEmpty(), "a refusal that comes later opens no dialog on another page");
    f.press([&] { f.app->playItemId(a); }, f.den, "the Play fails again");
    f.mode(f.den, "play");
    retryThenLeave();
    require(!f.player->sessionActive(), "and a stream that comes later does not start there");

    // Only the viewer's own Play belongs to a page.
    f.configure(f.den, "holdNext", {});
    const qsizetype before = f.resolves(f.den);
    f.remotePlay(f.den, QStringLiteral("a"));
    waitUntil([&] { return f.resolves(f.den) > before; }, "another device plays something here");
    leavePage(*f.app);
    f.configure(f.den, "release", {});
    waitUntil([&] { return f.player->fileLoaded(); }, "what another device asked for goes on");
}

// An account's first failure has a notice of its own, but not for a Play that
// is no longer wanted: the page after Back has nothing to do with it.
void aCalledOffPlaySaysNothing()
{
    for (const char *failure : { "http_401", "http_500" }) {
        Fixture f;
        f.mode(f.den, failure);
        f.configure(f.den, "holdNext", {});
        f.app->playItemId(f.hub->scoped(f.den, QStringLiteral("a")));
        waitUntil([&] { return f.resolves(f.den) == 1; }, "the server is asked for the first time");
        leavePage(*f.app);
        f.configure(f.den, "release", {});
        turn(200);
        require(f.problem().isEmpty() && f.toasts.isEmpty(), "its first refusal is not shown on the next page");
    }
    // A show or a season left before its episodes came.
    for (const char *season : { "", "season" }) {
        Fixture f;
        f.mode(f.den, "http_401");
        f.configure(f.den, "holdNext", {});
        const QString seasonId = *season ? f.hub->scoped(f.den, QLatin1String(season)) : QString();
        f.app->playEpisodicContainer(f.hub->scoped(f.den, QStringLiteral("show")), seasonId);
        waitUntil([&] { return QCoro::waitFor(f.hub->call(f.den, QStringLiteral("stats"))).value("held").toBool(); },
            "the server is asked for the episodes");
        leavePage(*f.app);
        f.configure(f.den, "release", {});
        turn(200);
        require(f.problem().isEmpty() && f.toasts.isEmpty(), "their refusal is not shown on the next page");
    }
}

// What happened to each request, printed only when a check on them fails.
class RequestTimes {
public:
    RequestTimes()
    {
        m_clock.start();
    }
    void note(const QString& what)
    {
        m_lines.append(QStringLiteral("%1 ms: %2").arg(m_clock.elapsed(), 6).arg(what));
    }
    void require(bool condition, const char *message) const
    {
        if (!condition)
            std::cerr << qPrintable(m_lines.join(QLatin1Char('\n'))) << '\n';
        SpoolTests::require(condition, message);
    }

private:
    QElapsedTimer m_clock;
    QStringList m_lines;
};

// Notes each connection and the request on it, also of those no check looks at.
class NotingServer final : public QTcpServer {
public:
    RequestTimes *times = nullptr;
    QString name;

protected:
    void incomingConnection(qintptr descriptor) override
    {
        auto *socket = new QTcpSocket(this);
        socket->setSocketDescriptor(descriptor);
        const QString who = QStringLiteral("%1 connection %2").arg(name).arg(++m_connections);
        times->note(who + QStringLiteral(" accepted"));
        connect(socket, &QTcpSocket::readyRead, this, [this, socket, who] {
            if (socket->canReadLine())
                times->note(who + QStringLiteral(" asks ")
                    + QString::fromLatin1(socket->peek(64).split('\r').first().split(' ').value(1)));
        });
        addPendingConnection(socket);
    }

private:
    int m_connections = 0;
};

void postersWaitForPlay()
{
    struct Pictures : ArtworkSource {
        NotingServer server;
        ImageResource resolveImage(const QUrl&) const override
        {
            return { QUrl(imageUrl({ .maxWidth = 200 })), {} };
        }
        QString imageUrl(const ImageRequest& request) const override
        {
            return QStringLiteral("http://127.0.0.1:%1/%2").arg(server.serverPort()).arg(request.maxWidth);
        }
    };
    enum class End { Picture, Failure, Cancel, Silent };
    for (End end : { End::Picture, End::Failure, End::Cancel, End::Silent }) {
        // The provider may answer when this round is over.
        const auto times = std::make_shared<RequestTimes>();
        Pictures pictures;
        pictures.server.times = times.get();
        pictures.server.name = QStringLiteral("poster server:");
        require(pictures.server.listen(QHostAddress::LocalHost), "poster server listens");
        // The provider asks its own server for something at the same time.
        NotingServer source;
        source.times = times.get();
        source.name = QStringLiteral("provider server:");
        require(source.listen(QHostAddress::LocalHost), "provider server listens");
        QObject::connect(&source, &QTcpServer::newConnection, [&source] {
            auto *socket = source.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, [socket] {
                if (!socket->canReadLine())
                    return;
                socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                socket->disconnectFromHost();
            });
        });
        const QString origin = QStringLiteral("http://127.0.0.1:%1").arg(source.serverPort());
        ArtworkService art({}, 0, 4 * 1024 * 1024, 1, nullptr);
        art.setSource(&pictures);
        art.setDownloadLimit(1);
        // A slow start may outlast the real pause. Let only the silent case
        // reach the deadline, once the player has shown its first picture.
        PlayProblemTestAccess::posterPause(art, false);
        Fixture f(false, false, true, { origin }, &art);
        MovieItem film;
        film.id = f.hub->scoped(f.den, QStringLiteral("a"));
        f.mode(f.den, end == End::Failure ? "http_500" : "play");
        f.configure(f.den, "holdNext", {});
        times->note(QStringLiteral("Play"));
        QObject::connect(f.app.get(), &AppController::playbackStartingChanged, f.app.get(), [&] {
            times->note(f.app->playbackStarting() ? QStringLiteral("Play starts") : QStringLiteral("Play has ended"));
        });
        f.app->playItemId(film.id);
        const auto request = [&](const QString& url) {
            const QString path = QUrl(url).path();
            times->note(path + QStringLiteral(" asked for"));
            std::unique_ptr<QQuickImageResponse> image(art.requestImageResponse(url, QSize(32, 18)));
            QObject::connect(
                image.get(), &QQuickImageResponse::finished, image.get(), [times, path, image = image.get()] {
                    times->note(path + QStringLiteral(" answered: ") + image->errorString());
                });
            return image;
        };
        const auto other = request(pictures.imageUrl({ .maxWidth = 320 }));
        const auto poster = request(art.itemUrl(film, false, 400));
        // Home shows another title with the same picture before it is looked up.
        MovieItem sibling;
        sibling.id = f.hub->scoped(f.loft, QStringLiteral("sibling"));
        art.itemUrl(sibling, false, 400);
        times->note(QStringLiteral("provider request asked for"));
        f.hub->call(f.den, QStringLiteral("ping"), { { QStringLiteral("url"), origin + QStringLiteral("/ping") } })
            .then([times](const QVariantMap&) { times->note(QStringLiteral("provider request answered")); },
                [times](const std::exception&) { times->note(QStringLiteral("provider request failed")); });
        const auto next = [&](const auto& image) {
            // A failed download never reaches the server. Waiting on the socket alone
            // would mistake the next poster after the pause expires for the failed one.
            times->require(waitForCondition([&] {
                return pictures.server.hasPendingConnections() || !image->errorString().isEmpty();
            }),
                "poster reaches the server");
            times->require(image->errorString().isEmpty(),
                qPrintable(QStringLiteral("poster failed before reaching the server: ") + image->errorString()));
            auto *socket = pictures.server.nextPendingConnection();
            times->require(waitForCondition([&] { return socket->canReadLine(); }), "poster requested");
            const auto line = socket->readLine();
            socket->write("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            socket->disconnectFromHost();
            return line;
        };
        const auto first = next(poster);
        // Whether the film's poster connects or fails now tells if it was
        // held back or already on its way.
        if (!first.startsWith("GET /400 "))
            waitForCondition(
                [&] { return pictures.server.hasPendingConnections() || !poster->errorString().isEmpty(); }, 2000);
        times->require(!first.startsWith("HEAD "), "a media preconnect reached the poster server");
        times->require(!first.startsWith("GET /320 "),
            f.app->playbackStarting() ? "the other poster passed while Play was still starting"
                                      : "Play ended before the film poster arrived");
        times->require(first.startsWith("GET /400 "), "only the film poster passes while Play waits");
        const auto path = f.directory.filePath(QStringLiteral("local.png"));
        QImage image(4, 4, QImage::Format_RGB32);
        image.fill(Qt::black);
        require(image.save(path), "local poster written");
        const auto local = request(QUrl::fromLocalFile(path).toString());
        bool ready = false;
        QObject::connect(local.get(), &QQuickImageResponse::finished, [&] { ready = true; });
        waitUntil([&] { return ready; }, "a local poster loads during Play");
        require(local->errorString().isEmpty(), "the local poster decoded");
        const auto preview = request(QStringLiteral("spool-artwork://fixture/preview/chapter"));
        times->require(next(preview).startsWith("GET /200 "), "a chapter preview passes the waiting poster");
        waitUntil([&] { return f.resolves(f.den) == 1; }, "the film is opening");
        if (end == End::Cancel)
            f.app->stopPlayback();
        // Lose the player's answer, leaving the controller in Opening.
        if (end == End::Silent)
            QObject::disconnect(f.player.get(), &PlayerController::playbackStateChanged, f.app.get(), nullptr);
        f.configure(f.den, "release", {});
        if (end == End::Silent) {
            waitUntil([&] { return f.player->playbackStarted(); }, "the silent player starts");
            PlayProblemTestAccess::posterPause(art, true);
        }
        times->require(next(other).startsWith("GET /320 "), "the waiting poster goes on by itself");
        require(f.app->playbackStarting() == (end == End::Silent), "only a silent start outlasts the pause");
        if (end == End::Picture || end == End::Silent)
            require(f.player->playbackStarted(), "the player reached the first picture");
        f.app->stopPlayback();
    }
}

// From the press to the first picture there is one start, however often the
// button is pressed.
void aPressUntilTheFirstPicture()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    f.mode(f.den, "play");
    bool between = false;
    const auto connection = QObject::connect(f.app.get(), &AppController::busyChanged, [&] {
        // The server has answered; the file is not open yet.
        if (f.busy() || between || f.resolves(f.den) == 0 || f.player->fileLoaded())
            return;
        between = true;
        QMetaObject::invokeMethod(f.app.get(), [&] { f.app->playItemId(a); }, Qt::QueuedConnection);
    });
    f.app->playItemId(a);
    waitUntil([&] { return between && f.player->fileLoaded(); }, "the title plays");
    turn(200);
    QObject::disconnect(connection);
    require(f.resolves(f.den) == 1, "a press while the file opens starts nothing more");
    f.app->stopPlayback();
    f.app->playItemId(a);
    waitUntil([&] { return f.resolves(f.den) == 2 && f.player->fileLoaded(); }, "after a stop it is a new Play");

    // Another quality before the first picture opens another stream for the
    // same start, which owns the player until that one shows something.
    f.app->stopPlayback();
    // Queue the change as the session opens, before the player can post its
    // first picture. A poll can see both events in the same event-loop turn.
    bool changed = false;
    const auto opening = QObject::connect(
        f.player.get(), &PlayerController::sessionActiveChanged, f.app.get(),
        [&] {
            if (changed || !f.player->sessionActive())
                return;
            require(f.app->playbackStarting() && !f.player->playbackStarted(), "but no picture yet");
            changed = true;
            f.app->selectStreamingQuality(4'000'000, 0);
        },
        Qt::QueuedConnection);
    f.app->playItemId(a);
    waitUntil([&] { return changed; }, "the player has the title");
    QObject::disconnect(opening);
    waitUntil(
        [&] {
            require(f.app->playbackStarting() || f.player->playbackStarted(), "one start until the first picture");
            return f.resolves(f.den) == 4 && f.player->playbackStarted();
        },
        "the other stream plays");
    waitUntil([&] { return !f.app->playbackStarting(); }, "and ends the start");
}

// A sign-in that fails ends the Play that waited for it.
void aFailedSignInForgetsThePlay()
{
    Fixture f;
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    f.mode(f.den, "http_401");
    f.press([&] { f.app->playItemId(a); }, f.den, "the sign-in has expired");
    f.app->keepPlayForSignIn();
    f.app->dismissPlayProblem();
    signInEnds(*f.app, f.den, false);
    f.mode(f.den, "play");
    const qsizetype before = f.resolves(f.den);
    signInEnds(*f.app, f.den, true);
    turn(200);
    require(f.resolves(f.den) == before && !f.busy(), "signing in later, from Accounts, plays nothing");
}

// A group plays from one account: other copies are no way out, and what it
// cannot play ends the viewer's Play with one message.
void aGroupPlaysFromItsOwnServer()
{
    Fixture f(false, true);
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
    f.findCopies("same film", a, 2);
    f.joinGroup(f.den);
    // Given to the group, answered by it, and playing here for it.
    f.mode(f.den, "play");
    f.app->playItemId(a);
    waitUntil([&] { return f.published(f.den) == 1; }, "the group is given the title");
    require(f.app->playbackStarting() && !f.player->sessionActive(), "and it waits for the group");
    f.groupQueue(f.den, QStringLiteral("a"));
    waitUntil([&] { return f.player->playbackStarted() && !f.app->playbackStarting(); }, "the group starts it");
    require(f.app->playingItemId() == a && f.toasts.isEmpty(), "here as well");
    f.app->stopPlayback();
    f.mode(f.den, "http_403");
    f.app->playItemId(a);
    waitUntil([&] { return f.published(f.den) == 2; }, "the group is given the title once more");
    f.groupQueue(f.den, QStringLiteral("a"));
    waitUntil([&] { return !f.problem().isEmpty(); }, "its server refuses it");
    turn(100);
    require(f.otherSource().isEmpty(), "a copy the group cannot play is not offered");
    f.app->dismissPlayProblem();

    // The group's own server may no longer have it.
    f.configure(f.den, "setMissing", { { QStringLiteral("missing"), true } });
    f.app->playItemId(a);
    waitUntil([&] { return f.published(f.den) == 3; }, "the group is given the title again");
    f.groupQueue(f.den, QStringLiteral("a"));
    waitUntil([&] { return !f.busy(); }, "a title the group cannot fetch ends the Play");
    turn(100);
    require(f.toasts.size() + (f.problem().isEmpty() ? 0 : 1) == 1, "with one message");
    f.app->dismissPlayProblem();
    f.toasts.clear();
    f.configure(f.den, "setMissing", { { QStringLiteral("missing"), false } });

    // A copy from elsewhere is refused here, and the group's own is the way out.
    f.app->playItemId(b);
    waitUntil([&] { return !f.problem().isEmpty(); }, "a copy from another server is refused");
    require(f.issue().value(QStringLiteral("summary")).toString().contains(QStringLiteral("group"))
            && f.otherSource().value(QStringLiteral("itemId")).toString() == a && f.toasts.isEmpty(),
        "because of the group, whose own copy is offered");
    f.app->dismissPlayProblem();

    // An episode with a place to resume at goes to the group like any other.
    const QString pilot = f.hub->scoped(f.den, QStringLiteral("pilot-a"));
    const qsizetype before = f.published(f.den);
    f.app->playItemIdFrom(pilot, 300000000, 1000000000);
    waitUntil([&] { return !f.busy() || f.published(f.den) > before; }, "an episode is played from its place");
    require(f.published(f.den) == before + 1, "the group is given the episode");
    f.app->group()->leaveGroup();
    waitUntil([&] { return !f.busy(); }, "leaving the group ends the wait for it");
}

// The first failure of an account has its own notice; a Play that asked for it
// already says so, whoever asked.
void oneMessageWhoeverAsked()
{
    for (const char *failure : { "http_401", "http_500" }) {
        for (const bool remote : { false, true }) {
            Fixture f;
            const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
            f.mode(f.den, failure);
            if (remote) {
                f.remotePlay(f.den, QStringLiteral("a"));
            } else {
                f.app->playQueue()->playNow(std::vector { QCoro::waitFor(f.hub->fetchItemDetails(a)) }, 0, false);
                f.app->playQueueItem(0);
            }
            waitUntil([&] { return !f.app->playbackRetryMessage().isEmpty() || !f.problem().isEmpty(); },
                "the failure is shown");
            turn(100);
            require(f.toasts.size() == (remote ? 1 : 0) && f.problem().isEmpty() == remote,
                remote ? "another device's Play that fails toasts once"
                       : "a queue step that fails has the dialog only");
        }
    }
    Fixture f;
    for (const char *mode : { "now", "last" }) {
        f.toasts.clear();
        f.remotePlay(f.den, QStringLiteral("show"), mode);
        turn(300);
        require(!f.busy() && f.toasts.size() == 1, "what the queue does not take is refused aloud");
    }
    f.joinGroup(f.den);
    f.toasts.clear();
    f.remotePlay(f.den, QStringLiteral("show"), "last");
    turn(300);
    require(f.toasts.size() == 1, "in a group too");
}

// Each server that refused is asked again exactly as it was asked before.
void tryAgainRepeatsWhatWasRefused()
{
    Fixture f(false, true);
    const QString show = f.hub->scoped(f.den, QStringLiteral("show"));
    const QString pilotA = f.hub->scoped(f.den, QStringLiteral("pilot-a"));
    f.findCopies("the pilot", pilotA, 2);
    f.mode(f.den, "http_500");
    f.mode(f.loft, "http_403");
    f.press([&] { f.app->playEpisodicContainer(show); }, f.den, "a show's episode fails for now");
    f.press([&] { f.app->playOtherSource(); }, f.loft, "the other server refuses its copy");
    require(f.issue().value(QStringLiteral("code")).toString() == QStringLiteral("no_copy_plays"),
        "one answer for both servers");
    f.press([&] { f.app->retryPlay(); }, f.den, "trying again");
    require(f.problem().value(QStringLiteral("itemId")).toString() == show, "plays the show again, not one episode");
}

// Whatever else refused, a sign-in that expired is something to do.
void theFixOutlivesLaterRefusals()
{
    for (const bool expiredFirst : { true, false }) {
        Fixture f;
        const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
        f.findCopies("same film", a, 2);
        f.mode(f.den, expiredFirst ? "http_401" : "http_403");
        f.mode(f.loft, expiredFirst ? "http_403" : "http_401");
        f.press([&] { f.app->playItemId(a); }, f.den, "the first server refuses");
        f.press([&] { f.app->playOtherSource(); }, f.loft, "the second server refuses");
        const QString expired = expiredFirst ? f.den : f.loft;
        require(f.issue().value(QStringLiteral("details")).toStringList().size() == 2, "both reasons are given");
        require(f.issue().value(QStringLiteral("action")).toString() == QStringLiteral("signIn")
                && f.issue().value(QStringLiteral("actionLabel")).toString()
                    == (expiredFirst ? QStringLiteral("Sign in to Den Plex again")
                                     : QStringLiteral("Sign in to Loft again"))
                && f.problem().value(QStringLiteral("accountId")).toString() == expired,
            "the button signs in to the server whose sign-in expired, by name");
        require(!f.problem().value(QStringLiteral("retry")).toBool(), "asking again without signing in is no help");
        // Signing in goes on with that server's copy.
        f.app->keepPlayForSignIn();
        f.app->dismissPlayProblem();
        const QPointer<Provider> before(f.hub->source(expired));
        f.registry->retryAccount(expired);
        waitUntil([&] { return f.hub->source(expired) && f.hub->source(expired) != before; }, "the account is back");
        f.mode(expired, "play");
        signInEnds(*f.app, expired, true);
        waitUntil([&] { return f.player->fileLoaded(); }, "the title plays after signing in");
        require(f.hub->accountOf(f.app->playingItemId()) == expired, "from the server signed in to");
    }
}

// Cases A (keeps breaking), B (server vanishes mid-film), C (server silent),
// plus group playback: all open the 120 dialog with Try again from the same
// place and another version where available, without marking watched or
// advancing the queue.
struct StreamOrigin {
    QTcpServer server;
    QByteArray body;
    qint64 available = 0;
    struct Reply {
        QPointer<QTcpSocket> socket;
        qint64 next;
        qint64 end;
    };
    QList<Reply> replies;
    QByteArray refusal; // the status line's end, while the server refuses the file
    QByteArray playlist; // answered even then, for any .m3u8
    int refused = 0;

    explicit StreamOrigin(const QString& path)
    {
        QFile file(path);
        require(file.open(QIODevice::ReadOnly), "stream origin fixture opens");
        body = file.readAll();
        require(server.listen(QHostAddress::LocalHost), "stream origin listens");
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            QTcpSocket *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] { answer(socket); });
        });
    }
    QString origin() const
    {
        return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    }
    QString url() const
    {
        return origin() + QStringLiteral("/film.wav");
    }
    void answer(QTcpSocket *socket)
    {
        const QByteArray request = socket->readAll();
        if (!playlist.isEmpty() && request.split(' ').value(1).endsWith(".m3u8")) {
            socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                + QByteArray::number(playlist.size()) + "\r\n\r\n" + playlist);
            socket->disconnectFromHost();
            return;
        }
        if (!refusal.isEmpty()) {
            ++refused;
            socket->write("HTTP/1.1 " + refusal + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            socket->disconnectFromHost();
            return;
        }
        const qsizetype range = request.toLower().indexOf("range: bytes=");
        const QList<QByteArray> bounds
            = range < 0 ? QList<QByteArray> { "0", "" } : request.mid(range + 13).split('\r').first().split('-');
        const qint64 first = bounds.at(0).toLongLong();
        const qint64 end
            = bounds.at(1).isEmpty() ? body.size() : qMin<qint64>(body.size(), bounds.at(1).toLongLong() + 1);
        socket->write(
            "HTTP/1.1 206 Partial Content\r\nAccept-Ranges: bytes\r\nContent-Type: audio/wav\r\nContent-Range: bytes "
            + QByteArray::number(first) + '-' + QByteArray::number(end - 1) + '/' + QByteArray::number(body.size())
            + "\r\nContent-Length: " + QByteArray::number(end - first) + "\r\n\r\n");
        if (request.startsWith("HEAD"))
            return;
        replies.append({ socket, first, end });
        send(available);
    }
    void send(qint64 upTo)
    {
        available = qMax(available, upTo);
        for (Reply& reply : replies) {
            const qint64 end = qMin(reply.end, available);
            if (reply.socket && reply.next < end) {
                reply.socket->write(body.mid(reply.next, end - reply.next));
                reply.next = end;
            }
        }
    }
    void dropAll()
    {
        for (const Reply& reply : std::as_const(replies))
            if (reply.socket)
                reply.socket->disconnectFromHost();
        replies.clear();
    }
    void lose()
    {
        server.close();
        for (const Reply& reply : std::as_const(replies))
            if (reply.socket)
                reply.socket->abort();
        replies.clear();
    }
};

void aStreamThatBreaksShowsTheDialog()
{
    constexpr qint64 secondBytes = 8000 * 2;
    const QString& wavPath = silentWav();
    require(completeWav(wavPath), "stream fixture wav");
    enum class Case { Vanished, Silent };
    for (const Case kind : { Case::Vanished, Case::Silent }) {
        StreamOrigin origin(wavPath);
        StreamOrigin healthy(wavPath);
        healthy.send(healthy.body.size());
        Fixture f(false, false, false, { origin.origin(), healthy.origin() });
        const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
        const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
        f.findCopies("same film", a, 2);
        origin.send(28 * secondBytes);
        f.mode(f.den, "play");
        f.configure(f.den, "setUrl", { { QStringLiteral("url"), origin.url() } });
        qint64 clockMs = 10'000;
        PlayProblemTestAccess::setStallClock(*f.player, [&] { return clockMs; });
        // Queue a second item after the film to prove a break never advances.
        bool watched = false, reachedEnd = false;
        qint64 stoppedTicks = -1;
        QObject::connect(f.player.get(), &PlayerController::playbackStopped, f.player.get(),
            [&](const QString& id, qint64 ticks, bool w, bool end, quint64, bool) {
                if (id == a) {
                    stoppedTicks = ticks;
                    watched = w;
                    reachedEnd = end;
                }
            });
        f.app->playItemIdFrom(a, 240'000'000, 1'000'000'000);
        waitUntil([&] { return f.player->playbackStarted() && f.player->positionSeconds() > 24.3; }, "film plays");
        // Append another item to the queue while playing.
        f.app->addToQueueFromItem(QCoro::waitFor(f.hub->fetchItemDetails(b)));
        require(f.app->playQueue()->count() == 2, "a next queue item is waiting");
        f.toasts.clear();

        if (kind == Case::Silent) {
            waitUntil(
                [&] {
                    PlayProblemTestAccess::pollNetwork(*f.player);
                    return f.player->buffering();
                },
                "case C buffers silently");
            PlayProblemTestAccess::tickBrokenStream(*f.player);
            for (int s = 0; s < 60; ++s) {
                clockMs += 1000;
                PlayProblemTestAccess::tickBrokenStream(*f.player);
            }
        } else {
            origin.lose();
            waitUntil([&] { return !f.problem().isEmpty(); }, "case B opens the dialog");
        }

        waitUntil([&] { return !f.problem().isEmpty(); }, "broken stream opens the 120 dialog");
        require(f.issue().value(QStringLiteral("code")).toString() == QStringLiteral("stream_broken")
                && f.issue().value(QStringLiteral("summary")).toString()
                    == QStringLiteral("The stream from Den Plex stopped coming through.")
                && f.problem().value(QStringLiteral("retry")).toBool(),
            "the dialog explains the broken stream with Try again");
        require(f.otherSource().value(QStringLiteral("itemId")).toString() == b,
            "another version is offered where the source has one");
        require(!watched && !reachedEnd && stoppedTicks >= 240'000'000,
            "the film is not marked watched and its place is kept");
        const QString server = kind == Case::Vanished ? QStringLiteral("Vanished") : QStringLiteral("Silent");
        require(f.app->playQueue()->currentItem().id == a,
            qPrintable(server + QStringLiteral(": the queue stays on the film that broke")));
        require(!f.player->sessionActive(),
            qPrintable(server + QStringLiteral(": the failed session has ended when the dialog opens")));
        require(f.toasts.isEmpty(),
            qPrintable(server + QStringLiteral(": the dialog needs no toast, got ") + f.toasts.join(u'|')));

        // Try again (or Play from Loft on Case C) resumes from the same place.
        if (kind == Case::Silent) {
            f.app->playOtherSource();
            f.playsAt(b, 23, 35, "Play from other version resumes from the same place");
        } else {
            f.configure(f.den, "setUrl", { { QStringLiteral("url"), healthy.url() } });
            f.app->retryPlay();
            f.playsAt(a, 23, 35, "Try again resumes from the same place");
            require(f.app->playQueue()->count() == 2 && f.app->playQueue()->currentIndex() == 0
                    && f.app->playQueue()->itemAt(0).id == a && f.app->playQueue()->itemAt(1).id == b,
                "Try again keeps the queue and the place in it");
        }
        require(f.problem().isEmpty(), "playing closes the dialog");
        f.app->stopPlayback();
        f.player->teardownMpv();
    }

    // Opening another page or pressing Back while Reconnecting... must not stop
    // a running track or film; it is getting playback back, not a fresh start.
    {
        StreamOrigin healthy(wavPath);
        healthy.send(healthy.body.size());
        Fixture f(false, false, false, { healthy.origin() });
        const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
        f.mode(f.den, "play");
        f.configure(f.den, "setUrl", { { QStringLiteral("url"), healthy.url() } });
        f.app->playItemId(a);
        waitUntil([&] { return f.player->playbackStarted() && !f.app->playbackStarting(); }, "track plays");
        f.configure(f.den, "holdNext", {});
        emit f.player->playbackInterrupted(a, 350'000'000, true, std::nullopt, false);
        require(f.app->playbackRetrying(), "Spool begins reconnecting");
        require(!f.app->callOffPlay(), "Back during Reconnecting must not call off playback");
        leavePage(*f.app);
        require(f.app->playbackRetrying(), "opening another page during Reconnecting must not stop playback");
        f.configure(f.den, "release", {});
        f.playsAt(a, 34, 45, "playback resumes after leaving the page during Reconnecting");
        f.app->stopPlayback();
        f.player->teardownMpv();
    }

    // Group playback: a broken stream releases the group (ignoreWait=true),
    // opens the dialog for the viewer's Play, and offers no other account.
    {
        StreamOrigin origin(wavPath);
        origin.send(4 * secondBytes);
        Fixture f(false, false, false, { origin.origin() });
        const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
        f.findCopies("same film", a, 2);
        f.mode(f.den, "play");
        f.configure(f.den, "setUrl", { { QStringLiteral("url"), origin.url() } });
        f.joinGroup(f.den);
        f.app->playItemId(a);
        waitUntil([&] { return f.published(f.den) == 1; }, "group is given the title");
        f.groupQueue(f.den, QStringLiteral("a"));
        waitUntil([&] { return f.player->playbackStarted() && !f.app->playbackStarting(); }, "group plays the title");
        // Unpause so the group is actively playing.
        f.player->setPaused(false);
        waitUntil([&] { return !f.player->paused() && f.player->positionSeconds() > 0.3; }, "group advances");
        origin.lose();
        waitUntil([&] { return !f.problem().isEmpty(); }, "group broken stream opens the dialog");
        require(f.issue().value(QStringLiteral("code")).toString() == QStringLiteral("stream_broken")
                && f.otherSource().isEmpty(),
            "in a group no other account is offered");
        const QVariantList actions = QCoro::waitFor(f.hub->call(f.den, QStringLiteral("stats")))
                                         .value(QStringLiteral("groupActions"))
                                         .toList();
        const bool released = std::any_of(actions.cbegin(), actions.cend(), [](const QVariant& entry) {
            const QVariantMap map = entry.toMap();
            return map.value(QStringLiteral("action")).toString() == QLatin1String("ignoreWait")
                && map.value(QStringLiteral("value")).toBool();
        });
        require(released, "a broken stream tells the group not to wait for this member");
        f.player->teardownMpv();
    }
}

// Ticks the check through `seconds` of a clock of its own.
struct StallClock {
    PlayerController& player;
    qint64 ms = QDeadlineTimer::current().deadline(); // the player's own, until it runs ahead
    explicit StallClock(PlayerController& watched)
        : player(watched)
    {
        PlayProblemTestAccess::setStallClock(player, [this] { return ms; });
    }
    ~StallClock()
    {
        PlayProblemTestAccess::setStallClock(player, {});
    }
    void pass(int seconds)
    {
        PlayProblemTestAccess::tickBrokenStream(player);
        for (int s = 0; s < seconds && player.sessionActive(); ++s) {
            ms += 1000;
            PlayProblemTestAccess::tickBrokenStream(player);
        }
    }
};

bool saysTheStreamBroke(const Fixture& f, const QString& itemId)
{
    return f.problem().value(QStringLiteral("itemId")).toString() == itemId
        && f.issue().value(QStringLiteral("code")).toString() == QStringLiteral("stream_broken")
        && f.problem().value(QStringLiteral("retry")).toBool() && f.toasts.isEmpty();
}

// The queue's next item is the viewer's as much as the one they pressed Play
// on, whether they asked for it or the one before it ended.
void theNextItemThatBreaksShowsTheDialog()
{
    const QString& wavPath = silentWav();
    require(completeWav(wavPath), "next item wav");
    enum class By { Next, End, EndMidFilm };
    for (const By by : { By::Next, By::End, By::EndMidFilm }) {
        StreamOrigin first(wavPath), second(wavPath);
        first.send(first.body.size());
        Fixture f(false, false, false, { first.origin(), second.origin() });
        const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
        const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
        f.mode(f.den, "play");
        f.configure(f.den, "setUrl", { { QStringLiteral("url"), first.url() } });
        f.configure(f.loft, "setUrl", { { QStringLiteral("url"), second.url() } });
        f.configure(f.loft, "setResume", { { QStringLiteral("resume"), QStringLiteral("0") } });
        const MovieItem film = QCoro::waitFor(f.hub->fetchItemDetails(a));
        const MovieItem next = QCoro::waitFor(f.hub->fetchItemDetails(b));
        f.app->playQueue()->playNow(std::vector { film, next, film }, 0, false);
        f.app->playFromModel(f.app->playQueue(), 0);
        waitUntil([&] { return f.player->playbackStarted() && !f.app->playbackStarting(); }, "the first item plays");
        if (by == By::EndMidFilm)
            second.send(20 * 16'000);
        StallClock clock(*f.player);
        if (by == By::Next)
            f.app->playQueueNext();
        else
            f.player->seek(119.7);
        if (by == By::EndMidFilm) {
            f.playsAt(b, 0.3, 5, "the next item plays");
            f.player->seek(40);
            waitUntil([&] { return PlayProblemTestAccess::waitsForTheFirstData(*f.player); },
                "it is sent to where nothing comes from");
        } else {
            waitUntil(
                [&] {
                    return f.player->playbackItemId() == b && !second.replies.isEmpty()
                        && PlayProblemTestAccess::waitsForTheFirstData(*f.player);
                },
                "the next item is opening");
        }
        clock.pass(59);
        require(f.problem().isEmpty() && f.player->sessionActive(), "59 s of silence are no end");
        clock.pass(3);
        waitUntil([&] { return !f.problem().isEmpty() || !f.toasts.isEmpty(); }, "the next item gives up");
        turn(100);
        require(saysTheStreamBroke(f, b), "the next item that breaks explains itself in the dialog, not in a toast");
        const auto *queue = f.app->playQueue();
        require(!f.player->sessionActive() && !f.busy() && !f.app->property("playbackTransition").toBool()
                && queue->count() == 3 && queue->currentIndex() == 1,
            "the player is closed and the queue stays where it is");
        require(f.problem().value(QStringLiteral("next")).toBool(), "the dialog can go on to the next in the queue");
        if (by == By::Next) {
            f.app->playQueueNext();
            f.playsAt(a, 0, 20, "Next from the dialog plays the one after");
            require(f.problem().isEmpty() && queue->currentIndex() == 2 && queue->count() == 3, "and the dialog goes");
        } else {
            second.send(second.body.size());
            f.app->retryPlay();
            by == By::End ? f.playsAt(b, 0, 20, "Try again starts the next item")
                          : f.playsAt(b, 39, 60, "Try again goes to where it broke");
            require(f.problem().isEmpty() && queue->currentIndex() == 1 && queue->count() == 3,
                "Try again keeps the queue and the place in it");
        }
        f.app->stopPlayback();
        f.player->teardownMpv();
    }
}

// Next beyond the queue finds an episode of its own, and that one has failed.
void nextBeyondTheQueueIsItsOwnEpisode()
{
    const QString& wavPath = silentWav();
    require(completeWav(wavPath), "episode wav");
    StreamOrigin first(wavPath), second(wavPath);
    first.send(first.body.size());
    Fixture f(false, false, false, { first.origin(), second.origin() });
    f.mode(f.den, "play");
    f.configure(f.den, "setUrl", { { QStringLiteral("url"), first.url() } });
    const auto episodes = QCoro::waitFor(f.hub->fetchEpisodes(f.hub->scoped(f.den, QStringLiteral("show"))));
    const QString next = f.hub->scoped(f.den, QStringLiteral("e3"));
    auto *queue = f.app->playQueue();
    queue->playNow(std::vector { episodes.at(0) }, 0, false);
    f.app->playFromModel(queue, 0);
    waitUntil([&] { return f.player->playbackStarted() && !f.app->playbackStarting(); }, "the first episode plays");
    f.configure(f.den, "setUrl", { { QStringLiteral("url"), second.url() } });
    f.app->playQueueNext();
    waitUntil(
        [&] {
            return f.player->playbackItemId() == next && !second.replies.isEmpty()
                && PlayProblemTestAccess::waitsForTheFirstData(*f.player);
        },
        "the next episode is opening");
    StallClock(*f.player).pass(62);
    waitUntil([&] { return !f.problem().isEmpty(); }, "the next episode gives up");
    require(saysTheStreamBroke(f, next), "the dialog is about the episode that failed");
    f.app->addToQueueFromItem(QCoro::waitFor(f.hub->fetchItemDetails(f.hub->scoped(f.loft, QStringLiteral("b")))));
    require(queue->count() == 3, "another title is queued");
    second.send(second.body.size());
    f.app->retryPlay();
    f.playsAt(next, 0, 60, "Try again plays that episode");
    require(queue->count() == 3 && queue->currentIndex() == 1, "Try again keeps what was added to the queue");
    f.app->stopPlayback();
    f.player->teardownMpv();
}

// Try again joins the group anew, which may refuse, or have gone on to another
// title: one answer either way, and none about the title before.
void aRetryTakesWhatTheGroupHasNow()
{
    const QString& wavPath = silentWav();
    require(completeWav(wavPath), "group retry wav");
    enum class Answer { Refused, ToldNo, Moved };
    for (const Answer answer : { Answer::Refused, Answer::ToldNo, Answer::Moved }) {
        StreamOrigin origin(wavPath);
        Fixture f(false, false, false, { origin.origin() });
        const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
        f.mode(f.den, "play");
        f.configure(f.den, "setUrl", { { QStringLiteral("url"), origin.url() } });
        f.joinGroup(f.den);
        f.app->playItemId(a);
        waitUntil([&] { return f.published(f.den) == 1; }, "the group is given the film");
        f.groupEvent(f.den, QStringLiteral("state"),
            { { QStringLiteral("state"), QStringLiteral("Waiting") },
                { QStringLiteral("reason"), QStringLiteral("Buffer") } });
        f.groupQueue(f.den, QStringLiteral("a"));
        waitUntil(
            [&] { return f.player->playbackItemId() == a && PlayProblemTestAccess::waitsForTheFirstData(*f.player); },
            "the film opens for the group");
        StallClock(*f.player).pass(62);
        waitUntil([&] { return !f.problem().isEmpty(); }, "the film gives up");

        PlayProblemTestAccess::answerWait(*f.app->group(), 2000);
        const auto joined = f.told(f.den, "join");
        f.configure(f.den, "refuseJoin", { { QStringLiteral("refused"), answer == Answer::Refused } });
        int answers = 0;
        bool closed = false;
        QObject::connect(f.app.get(), &AppController::playProblemChanged, f.app.get(), [&] {
            if (f.problem().isEmpty())
                closed = true;
            else
                ++answers;
        });
        f.app->retryPlay();
        // A refusal can be there before the call returns, and opens it again.
        require(closed, "Try again closes the dialog");
        if (answer != Answer::Refused)
            waitUntil([&] { return f.told(f.den, "join") == joined + 1; }, "the group is asked");
        if (answer == Answer::Moved) {
            origin.send(origin.body.size());
            f.groupQueue(f.den, QStringLiteral("e2"));
            waitUntil([&] { return f.player->fileLoaded(); }, "what the group has now plays");
            require(f.player->playbackItemId() != a || f.app->playingItemId() != a, "and not the film before it");
            turn(2500);
            require(answers == 0 && f.toasts.isEmpty(), "nothing is said about the film before it");
        } else {
            if (answer == Answer::ToldNo)
                f.groupEvent(
                    f.den, QStringLiteral("error"), { { QStringLiteral("code"), QStringLiteral("group_missing") } });
            waitUntil([&] { return !f.problem().isEmpty(); }, "a refused join is explained");
            require(f.problem().value(QStringLiteral("itemId")).toString() == a
                    && f.issue().value(QStringLiteral("code")).toString() != QStringLiteral("timeout")
                    && f.problem().value(QStringLiteral("retry")).toBool(),
                "with the reason, for the film that was asked for");
            turn(2500);
            require(answers == 1 && f.toasts.isEmpty() && !f.busy(), "once, and nothing after it");
        }
        f.app->stopPlayback();
        f.player->teardownMpv();
    }
}

// Nothing was sent, so the file is not to blame.
void aStreamThatNeverOpensIsNoBadFile()
{
    QString gone;
    {
        QTcpServer server;
        require(server.listen(QHostAddress::LocalHost), "a port is free");
        gone = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    }
    Fixture f(false, false, false, { gone });
    f.mode(f.den, "play");
    f.configure(f.den, "setUrl", { { QStringLiteral("url"), gone + QStringLiteral("/film.wav") } });
    const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
    f.app->playItemId(a);
    waitUntil([&] { return !f.problem().isEmpty(); }, "a stream that cannot be opened is explained");
    require(saysTheStreamBroke(f, a), "in the words for a stream, not for a file");
}

// Emby answers 500 now and then when another stream has just been dropped. The
// file is asked for once more; what the server refuses for good is not.
void aServerFaultAtTheStartIsAskedAgainOnce()
{
    StreamOrigin origin(silentWav());
    origin.send(origin.body.size());
    Fixture f(false, false, false, { origin.origin() });
    f.configure(f.loft, "setUrl", { { QStringLiteral("url"), origin.url() } });
    const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
    int times = 0;
    // Decided when the server has been asked for the stream, before it is opened.
    QObject::connect(f.player.get(), &PlayerController::playbackStateChanged, &origin.server, [&] {
        if (!f.player->sessionActive() && !origin.refusal.isEmpty() && --times <= 0)
            origin.refusal.clear();
    });
    const auto refuse = [&](const char *with, int starts) {
        times = starts;
        origin.refusal = with;
    };
    qsizetype before = 0;
    for (const char *fault : { "500 Internal Server Error", "503 Service Unavailable" }) {
        refuse(fault, 1);
        before = f.resolves(f.loft);
        f.app->playItemId(b);
        f.playsAt(b, 38, 60, "a film whose stream was refused once plays from its place");
        waitUntil(
            [&] { return f.player->playbackStarted() && !f.app->playbackStarting(); }, "it has its first picture");
        require(f.resolves(f.loft) == before + 2, "it was opened twice");
        require(f.problem().isEmpty() && f.toasts.isEmpty(), "and nothing was said");
        f.app->stopPlayback();
    }
    for (const auto& [answer, opens] : { std::pair { "500 Internal Server Error", 2 }, { "403 Forbidden", 1 },
             { "404 Not Found", 1 }, { "429 Too Many Requests", 1 } }) {
        refuse(answer, 100);
        before = f.resolves(f.loft);
        f.app->playItemId(b);
        // A persistent 500 can spend the transport's five-second retry budget
        // twice, once for each stream the app asks the server to open.
        require(SpoolTests::waitForCondition([&] { return !f.problem().isEmpty(); }, 20000),
            "a stream that stays refused is explained");
        turn(1500);
        require(saysTheStreamBroke(f, b), "in the words for a stream");
        require(f.resolves(f.loft) == before + opens, answer);
        f.app->dismissPlayProblem();
        origin.refusal.clear();
    }
    // Stop ends the wait.
    refuse("500 Internal Server Error", 100);
    before = f.resolves(f.loft);
    f.app->playItemId(b);
    waitUntil([&] { return f.app->playbackRetrying(); }, "it waits before it asks again");
    f.app->stopPlayback();
    turn(1500);
    require(f.resolves(f.loft) == before + 1 && !f.player->sessionActive() && f.problem().isEmpty(),
        "a stopped film is not opened again");
    f.player->teardownMpv();
}

// A converted film comes in pieces. mpv asks for a refused piece as long as if
// earlier ones still played, 15 seconds, at 0, 0.25, 0.75, 1.75, 3.75, 7.75 and
// 11.75 s. Nothing plays yet, so the sixth refusal is enough.
void aConversionThatNeverStartsIsAskedAgainSooner()
{
    StreamOrigin origin(silentWav());
    origin.playlist = "#EXTM3U\n#EXT-X-TARGETDURATION:18\n#EXTINF:18,\nfilm.ts\n#EXTINF:18,\nnext.ts\n#EXT-X-ENDLIST\n";
    origin.refusal = "500 Internal Server Error";
    Fixture f(false, false, false, { origin.origin() });
    f.configure(f.loft, "setUrl", { { QStringLiteral("url"), origin.origin() + QStringLiteral("/film.m3u8") } });
    const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
    const qsizetype before = f.resolves(f.loft);
    f.app->playItemId(b);
    require(SpoolTests::waitForCondition([&] { return !f.problem().isEmpty(); }, 60000),
        "a conversion that never starts is explained");
    require(saysTheStreamBroke(f, b) && f.resolves(f.loft) == before + 2, "after a second stream, as for a plain file");
    std::cout << "refused pieces: " << origin.refused << std::endl;
    require(origin.refused <= 12, "the server is not asked for the first piece as if the film were running");
    f.player->teardownMpv();
}

// What nobody watches does not leave a dialog behind: music that goes on in the
// mini player, and what another device plays here, until somebody takes over.
void nobodyWatchingGetsNoDialog()
{
    const QString& wavPath = silentWav();
    require(completeWav(wavPath), "unwatched wav");
    enum class Way { Minimized, Remote, RemoteThenNext, PressedMinimized };
    for (const Way way : { Way::Minimized, Way::Remote, Way::RemoteThenNext, Way::PressedMinimized }) {
        StreamOrigin first(wavPath), second(wavPath);
        first.send(first.body.size());
        Fixture f(false, false, false, { first.origin(), second.origin() });
        const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
        const QString b = f.hub->scoped(f.loft, QStringLiteral("b"));
        f.mode(f.den, "play");
        f.configure(f.den, "setUrl", { { QStringLiteral("url"), first.url() } });
        f.configure(f.loft, "setUrl", { { QStringLiteral("url"), second.url() } });
        f.configure(f.loft, "setResume", { { QStringLiteral("resume"), QStringLiteral("0") } });
        const bool minimized = way == Way::Minimized || way == Way::PressedMinimized;
        if (minimized)
            f.app->playItemId(a);
        else
            f.remotePlay(f.den, QStringLiteral("a"));
        waitUntil([&] { return f.player->playbackStarted() && !f.app->playbackStarting(); }, "the first track plays");
        f.app->addToQueueFromItem(QCoro::waitFor(f.hub->fetchItemDetails(b)));
        require(f.app->playQueue()->count() == 2, "another track is queued");
        f.toasts.clear();
        if (minimized)
            require(f.app->setProperty("playerMinimized", true), "the shell says that the player is minimised");
        StallClock clock(*f.player);
        if (way == Way::PressedMinimized)
            f.app->playItemId(b);
        else if (way == Way::RemoteThenNext)
            f.app->playQueueNext();
        else
            f.player->seek(119.7);
        waitUntil(
            [&] {
                return f.player->playbackItemId() == b && !second.replies.isEmpty()
                    && PlayProblemTestAccess::waitsForTheFirstData(*f.player);
            },
            "the next track is opening");
        clock.pass(62);
        waitUntil([&] { return !f.problem().isEmpty() || !f.toasts.isEmpty(); }, "the next track gives up");
        turn(100);
        if (way == Way::PressedMinimized || way == Way::RemoteThenNext) {
            require(saysTheStreamBroke(f, b), "what the viewer asked for here explains itself");
        } else {
            require(f.problem().isEmpty() && f.toasts.size() == 1, "what nobody watches says so once and is gone");
            require(!f.player->sessionActive() && f.app->playQueue()->count() == 2
                    && f.app->playQueue()->currentIndex() == 1,
                "and the queue stays where it is");
            second.send(second.body.size());
            f.app->retryPlayback();
            f.playsAt(b, 0, 20, "Try again plays the track");
        }
        f.app->stopPlayback();
        f.player->teardownMpv();
    }
}

// The group holds everybody until the member it waits for is ready, so a member
// whose stream is dead must say so although it stands still.
void aDeadStreamDoesNotHoldTheGroup()
{
    const QString& wavPath = silentWav();
    require(completeWav(wavPath), "group wav");
    enum class Held { Start, Seek, Pause, Other };
    for (const Held held : { Held::Start, Held::Seek, Held::Pause, Held::Other }) {
        StreamOrigin origin(wavPath);
        Fixture f(false, false, false, { origin.origin() });
        const QString a = f.hub->scoped(f.den, QStringLiteral("a"));
        f.mode(f.den, "play");
        f.configure(f.den, "setUrl", { { QStringLiteral("url"), origin.url() } });
        const auto state = [&](const char *name, const char *reason) {
            f.groupEvent(f.den, QStringLiteral("state"),
                { { QStringLiteral("state"), QLatin1String(name) },
                    { QStringLiteral("reason"), QLatin1String(reason) } });
        };
        const auto command = [&](const char *name, qint64 ticks) {
            f.groupEvent(f.den, QStringLiteral("command"),
                { { QStringLiteral("command"), QLatin1String(name) },
                    { QStringLiteral("positionTicks"), QString::number(ticks) },
                    { QStringLiteral("entryId"), QStringLiteral("a") } });
        };
        f.joinGroup(f.den);
        if (held != Held::Start)
            origin.send((held == Held::Other ? 120 : 20) * 16'000);
        f.app->playItemId(a);
        waitUntil([&] { return f.published(f.den) == 1; }, "the group is given the film");
        state("Waiting", "Buffer");
        f.groupQueue(f.den, QStringLiteral("a"));
        StallClock clock(*f.player);
        if (held == Held::Start) {
            waitUntil(
                [&] {
                    return f.player->playbackItemId() == a && PlayProblemTestAccess::waitsForTheFirstData(*f.player);
                },
                "the film opens for the group");
        } else {
            waitUntil([&] { return f.player->fileLoaded(); }, "the film is ready");
            state("Playing", "Unpause");
            command("unpause", 0);
            waitUntil([&] { return !f.player->paused() && f.player->positionSeconds() > 0.3; }, "the group plays");
            if (held == Held::Other) {
                state("Waiting", "Buffer");
                command("pause", 10'000'000);
                waitUntil(
                    [&] { return f.player->paused() && !f.player->seeking(); }, "the group waits for somebody else");
                clock.pass(300);
                require(f.player->sessionActive() && f.problem().isEmpty(), "a member that is ready does not give up");
                f.player->teardownMpv();
                continue;
            }
            if (held == Held::Seek) {
                state("Waiting", "Seek");
                command("seek", 600'000'000);
            } else {
                // Somebody pauses the film here where nothing comes any more.
                command("seek", 600'000'000);
                state("Paused", "Pause");
                command("pause", 600'000'000);
            }
            waitUntil([&] { return PlayProblemTestAccess::waitsForTheFirstData(*f.player); },
                "the group goes where nothing comes from");
        }
        // The seek can reach the network before mpv confirms the pause.
        waitUntil([&] { return f.player->paused(); }, "the group holds the film");
        clock.pass(59);
        require(f.problem().isEmpty() && f.player->sessionActive(), "59 s of silence are no end");
        clock.pass(3);
        turn(100);
        if (held == Held::Pause) {
            clock.pass(120);
            require(f.player->sessionActive() && f.problem().isEmpty(), "a pause somebody asked for may last");
            f.player->teardownMpv();
            continue;
        }
        require(saysTheStreamBroke(f, a), "the member that is waited for gives up");
        waitUntil([&] { return f.told(f.den, "ignoreWait", true) == 1; }, "and the group goes on without it");
        require(!f.problem().value(QStringLiteral("next")).toBool(), "the queue is not this member's to move");

        // Try again takes the member back into what the group plays by now, and
        // neither gives the group a new queue nor pulls it back.
        const auto published = f.published(f.den), joined = f.told(f.den, "join");
        origin.send(origin.body.size());
        f.app->retryPlay();
        waitUntil([&] { return f.told(f.den, "join") == joined + 1 || f.published(f.den) != published; },
            "Try again asks the group");
        require(f.published(f.den) == published, "Try again does not replace the group's queue");
        f.groupEvent(f.den, QStringLiteral("joined"),
            { { QStringLiteral("groupId"), QStringLiteral("room") },
                { QStringLiteral("state"), QStringLiteral("Playing") } });
        emit f.hub->accountEvent(f.den, QStringLiteral("group"),
            { { QStringLiteral("type"), QStringLiteral("queue") },
                { QStringLiteral("items"),
                    QVariantList { QVariantMap { { QStringLiteral("itemId"), QStringLiteral("a") },
                        { QStringLiteral("entryId"), QStringLiteral("a") } } } },
                { QStringLiteral("index"), 0 }, { QStringLiteral("positionTicks"), QStringLiteral("700000000") } });
        f.playsAt(a, 69, 80, "it is where the group is");
        require(f.problem().isEmpty(), "and the dialog is gone");
        f.app->stopPlayback();
        f.player->teardownMpv();
    }
}

void playProblemStart(QGuiApplication&)
{
    postersWaitForPlay();
    onePressIsOneAnswer();
    historyStaysOnThisDevice();
    theButtonPlaysTheCopyItNames();
    theOtherCopyResumesWhereTheViewerWas();
    everyCopyRefusesOnce();
    theDialogGoesWhenSomethingElsePlays();
    containersExplainThemselves();
    onePlayAtATime();
    aRefusedFilmKeepsItsExplanation();
    oneBrokenReadDoesNotRestartTheAccount();
    recoveryWaitsForTheDialog();
    signingInGoesOnWithThePlay();
    everyFailureHasOneAnswer();
    leavingThePageCallsThePlayOff();
    aCalledOffPlaySaysNothing();
    aPressUntilTheFirstPicture();
    aFailedSignInForgetsThePlay();
    aGroupPlaysFromItsOwnServer();
}

void playProblemRecovery(QGuiApplication&)
{
    oneMessageWhoeverAsked();
    tryAgainRepeatsWhatWasRefused();
    theFixOutlivesLaterRefusals();
    aStreamThatBreaksShowsTheDialog();
    theNextItemThatBreaksShowsTheDialog();
    nextBeyondTheQueueIsItsOwnEpisode();
    aRetryTakesWhatTheGroupHasNow();
    aStreamThatNeverOpensIsNoBadFile();
    nobodyWatchingGetsNoDialog();
    aDeadStreamDoesNotHoldTheGroup();
}

void playProblemServerRetry(QGuiApplication&)
{
    aServerFaultAtTheStartIsAskedAgainOnce();
    aConversionThatNeverStartsIsAskedAgainSooner();
}

[[maybe_unused]] const bool playProblemServerRetryRegistered
    = SpoolTests::registerTest("play-problem-server-retry", SpoolTests::runAppTest<playProblemServerRetry>);
[[maybe_unused]] const bool playProblemStartRegistered
    = SpoolTests::registerTest("play-problem-start", SpoolTests::runAppTest<playProblemStart>);
[[maybe_unused]] const bool playProblemRecoveryRegistered
    = SpoolTests::registerTest("play-problem-recovery", SpoolTests::runAppTest<playProblemRecovery>);
} // namespace
