#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "cache/DatabaseManager.h"
#include "platform/NativeAppWindow.h"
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
        runtimeTicks: '1000000000', playable: !lookup,
        variants: [{id: 'file', streams: [{index: 0, type: 'Video', codec: 'h264', height: 1080}]}]});
    return {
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
        const auto add = [&](const char *key, const char *name, const char *copy, const char *mode) {
            const QString media = QLatin1String(key) + QStringLiteral(".wav");
            require(writeSilentWav(directory.filePath(media), 120), "silent media writes");
            const QString id = registry->finishSetup({},
                { { QStringLiteral("module"), package.manifest.id }, { QStringLiteral("account"), QLatin1String(key) },
                    { QStringLiteral("group"), QLatin1String(key) }, { QStringLiteral("label"), QLatin1String(key) },
                    { QStringLiteral("detail"), QLatin1String(name) },
                    { QStringLiteral("configuration"),
                        QVariantMap { { QStringLiteral("copy"), QLatin1String(copy) },
                            { QStringLiteral("mode"), QLatin1String(mode) }, { QStringLiteral("media"), media } } } });
            registry->useAccount(id);
            return id;
        };
        den = add("den", "Den Plex", "a", "nothing_to_play");
        loft = add("loft", "Loft", "b", "play");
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
    f.configure(f.den, "setIssues", { { QStringLiteral("issues"), QVariantList { standing } } });
    waitUntil([&] { return f.remembered(a).isEmpty(); }, "a changed account note forgets the problem");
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
    f.configure(f.den, "setIssues", { { QStringLiteral("issues"), QVariantList {} } });
    waitUntil([&] { return f.remembered(a).isEmpty() && f.problem().isEmpty(); },
        "clearing the account's notes forgets the problem and closes its dialog");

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

    // Failures the viewer did not ask for keep their toast: a launch from
    // outside and a step through the queue.
    f.press([&] { f.app->playLocalItemId(a); }, f.den, "a launch from outside fails");
    require(f.toasts.size() == 1 && f.problem().isEmpty(), "a launch from outside toasts");
    f.app->addToQueueFromItem(QCoro::waitFor(f.hub->fetchItemDetails(a)));
    waitUntil([&] { return f.app->playQueue()->count() >= 2; }, "the title joins the queue");
    f.press([&] { f.app->playQueueNext(); }, f.den, "a queue step fails");
    require(f.toasts.size() == 2 && f.problem().isEmpty(), "a queue step toasts");

    // A Play of the title that starts forgets its problem.
    f.configure(f.den, "setMode", { { QStringLiteral("mode"), QStringLiteral("play") } });
    f.app->retryPlay(a);
    // The playing item changes as soon as the Play is asked for; the problem
    // goes only once the title has started.
    waitUntil([&] { return f.remembered(a).isEmpty(); }, "a Play that starts forgets the problem");
    waitUntil([&] { return f.player->fileLoaded() && f.app->playingItemId() == a; }, "trying again plays the title");
    require(f.toasts.size() == 2,
        qPrintable(QStringLiteral("no toast after the Play starts, got: ") + f.toasts.join(u'|')));
    std::cout << "play-problem: one explained answer per failed Play, kept until it no longer holds\n";
    return 0;
}
