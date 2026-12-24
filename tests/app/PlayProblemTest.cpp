#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "app/ContentModelController.h"
#include "cache/DatabaseManager.h"
#include "models/MovieGridModel.h"
#include "models/WatchHistoryModel.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayQueueController.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QTemporaryDir>

#include <clocale>
#include <functional>
#include <iostream>

// A Play the viewer asked for that cannot start explains itself once, by
// name, and the reason stays with the title; anything else still toasts.
using namespace Spool;

namespace {
using SpoolTests::require;
using SpoolTests::waitUntil;

bool writeSilentWav(const QString& path, int seconds)
{
    constexpr quint32 rate = 8000;
    const quint32 bytes = rate * 2 * quint32(seconds);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    QDataStream out(&file);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32(36 + bytes);
    out.writeRawData("WAVEfmt ", 8);
    out << quint32(16) << quint16(1) << quint16(1) << rate << quint32(rate * 2) << quint16(2) << quint16(16);
    out.writeRawData("data", 4);
    out << bytes;
    const QByteArray silence(int(bytes), '\0');
    out.writeRawData(silence.constData(), int(silence.size()));
    return out.status() == QDataStream::Ok;
}

void turn(int milliseconds)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < milliseconds)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

// Two accounts with the same film. `mode` decides how resolve answers: play,
// throw a code, or answer `unavailable` with a valid or an invalid issue.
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
    QStringList toasts;

    Fixture()
    {
        require(directory.isValid(), "play problem fixture directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "fixture database");
        require(QDir::setCurrent(directory.path()), "the fixture directory is the working directory");
        auto package = ProviderFixture::package(QStringLiteral("fixture.play-problem"));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
export function createSource(configuration, host) {
    const log = [];
    let mode = configuration.mode;
    let lookup = false;
    const film = () => ({id: configuration.copy, title: 'The Same Film', type: 'Movie', year: 2020,
        runtimeTicks: '1000000000', resumeTicks: configuration.resume, playable: !lookup,
        variants: [{id: 'file', streams: [{index: 0, type: 'Video', codec: 'h264', height: 1080}]}]});
    // One file holds both episodes; a listing shows it once, as the first.
    const episode = (number) => ({id: 'e' + number, title: 'Part ' + number, type: 'Episode', seriesId: 'show',
        season: 1, episode: number, mediaFileId: 'double', runtimeTicks: '1000000000'});
    return {
        episodes() { return {items: [episode(1), episode(2)], exhausted: true}; },
        resume() { return {items: [episode(2)], exhausted: true}; },
        describe() { return {capabilities: {search: true, reporting: true}}; },
        libraries() { return {items: [{id: 'films', title: 'Films', collectionType: 'movies'}]}; },
        search() { return {items: [film()], exhausted: true}; },
        details() { return {item: film()}; },
        setMode(args) { mode = args.mode; return {}; },
        setLookup(args) { lookup = Boolean(args.lookup); return {}; },
        setIssues(args) { host.emit('status', {issues: args.issues}); return {}; },
        resolve() {
            log.push(mode);
            if (mode === 'unavailable')
                return {unavailable: {code: 'streaming_server_required', severity: 'warning',
                    summary: 'These streams are torrents, which need a streaming server.',
                    details: ['Example Add-on'], action: 'settings', actionLabel: 'Set a streaming server'}};
            if (mode === 'invalid')
                return {unavailable: {code: 'Not A Code', severity: 'warning', summary: 'Shown nowhere.'}};
            if (mode !== 'play')
                throw new Error(mode);
            return {url: configuration.media, playMethod: 'DirectPlay',
                streams: [{index: 0, type: 'Audio', codec: 'pcm_s16le', default: true}]};
        },
        report() { return {}; },
        stats() { return {log: log}; }
    };
}
)JS");
        const QString installs = directory.filePath(QStringLiteral("providers"));
        require(ProviderPackage::install(package, installs).has_value(), "fixture provider installs");
        registry = std::make_unique<ProviderRegistry>(&database);
        registry->setInstallDirectory(installs);
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        QCoro::waitFor(registry->restore());
        const auto add = [&](const char *key, const char *name, const char *copy, const char *mode,
                             const char *resume) {
            const QString media = QLatin1String(key) + QStringLiteral(".wav");
            require(writeSilentWav(directory.filePath(media), 120), "silent media writes");
            const QString id = registry->finishSetup({},
                { { QStringLiteral("module"), package.manifest.id }, { QStringLiteral("account"), QLatin1String(key) },
                    { QStringLiteral("group"), QLatin1String(key) }, { QStringLiteral("label"), QLatin1String(key) },
                    { QStringLiteral("detail"), QLatin1String(name) },
                    { QStringLiteral("configuration"),
                        QVariantMap { { QStringLiteral("copy"), QLatin1String(copy) },
                            { QStringLiteral("mode"), QLatin1String(mode) }, { QStringLiteral("media"), media },
                            { QStringLiteral("resume"), QLatin1String(resume) } } } });
            registry->useAccount(id);
            return id;
        };
        // The Loft copy was left 40 seconds in, so a plain Play of it resumes.
        den = add("den", "Den Plex", "a", "nothing_to_play", "0");
        loft = add("loft", "Loft", "b", "play", "400000000");
        waitUntil([&] { return hub->sources().size() == 2; }, "both accounts start");
        window = std::make_unique<NativeAppWindow>(QStringLiteral("play-problem-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        QFile config(directory.filePath(QStringLiteral("mpv.conf")));
        require(config.open(QIODevice::WriteOnly) && config.write("ao=null\nloop-file=inf\n") > 0,
            "silent mpv config writes");
        config.close();
        player->setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
        app = std::make_unique<AppController>(&database, hub.get(), nullptr, player.get());
        QObject::connect(
            app.get(), &AppController::toastMessage, [this](const QString& message, bool) { toasts.append(message); });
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

    void configure(const QString& account, const char *method, const QVariantMap& arguments)
    {
        QCoro::waitFor(hub->call(account, QLatin1String(method), arguments));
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

} // namespace

SPOOL_TEST_MAIN("play-problem")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication application(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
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
                == QStringLiteral("Den Plex has nothing it can play for this title.")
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
                == QStringLiteral("Den Plex has nothing it can play for this title."),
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

    // Failures the viewer did not ask for keep their toast: a launch from
    // outside and a step through the queue.
    f.press([&] { f.app->playLocalItemId(a); }, f.den, "a launch from outside fails");
    require(f.toasts.size() == 1 && f.problem().isEmpty(), "a launch from outside toasts");
    f.app->addToQueueFromItem(QCoro::waitFor(f.hub->fetchItemDetails(a)));
    waitUntil([&] { return f.app->playQueue()->count() >= 2; }, "the title joins the queue");
    f.press([&] { f.app->playQueueNext(); }, f.den, "a queue step fails");
    require(f.toasts.size() == 2 && f.problem().isEmpty(), "a queue step toasts");

    // Try again repeats exactly the request that failed, and a Play of the
    // title that starts forgets its problem. A play from a position:
    f.press([&] { f.app->playItemIdFrom(a, 300000000, 1000000000); }, f.den, "a play from a position fails");
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("play") } });
    f.app->retryPlay(a);
    // The playing item changes as soon as the Play is asked for; the problem
    // goes only once the title has started.
    waitUntil([&] { return f.remembered(a).isEmpty(); }, "a Play that starts forgets the problem");
    f.playsAt(a, 29, 38, "trying again plays from the same position");
    require(f.toasts.size() == 2,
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
    MovieGridModel watching;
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
    MovieGridModel shelf;
    shelf.setMovies({ folder });
    f.app->playFromModel(&shelf, 0);
    require(f.app->property("startingPlayItemId").toString().isEmpty(), "opening a folder starts no Play");
    std::cout << "play-problem: one explained answer per failed Play, kept until it no longer holds\n";
    return 0;
}
