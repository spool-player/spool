#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "cache/DatabaseManager.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"

#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QTemporaryDir>
#include <QUrl>

#include <clocale>
#include <cmath>
#include <iostream>

using namespace Spool;

namespace Spool {
// Heavy buffering cannot be staged with a local file; the offer it leads to
// is asked for directly.
struct PlaybackSourceSwitchTestAccess {
    static void heavyBuffering(AppController& app)
    {
        app.offerBetterSource(app.m_activePlaybackItem.id);
    }
    static void forgetOffers(AppController& app)
    {
        app.m_offeredSourcePrompts.clear();
    }
};
} // namespace Spool

namespace {
using Access = PlaybackSourceSwitchTestAccess;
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

// Two servers with the same film. Each plays a silent file of its own and
// records what it was asked to resolve.
class Fixture {
public:
    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    std::unique_ptr<NativeAppWindow> window;
    std::unique_ptr<PlayerController> player;
    std::unique_ptr<AppController> app;
    QString first;
    QString second;

    Fixture()
    {
        require(directory.isValid(), "source switch fixture directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "fixture database");
        require(QDir::setCurrent(directory.path()), "the fixture directory is the working directory");
        auto package = ProviderFixture::package(QStringLiteral("fixture.source-switch"));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
export function createSource(configuration, host) {
    const log = [];
    let runtime = '1000000000';
    let failing = false;
    let holding = false;
    const held = [];
    let headers = {};
    const film = () => ({id: configuration.copy, title: 'The Same Film', type: 'Movie', year: 2020,
        runtimeTicks: runtime,
        variants: [{id: 'file', streams: [{index: 0, type: 'Video', codec: configuration.codec, height: 1080}]}]});
    return {
        describe() { return {capabilities: {search: true, reporting: true}}; },
        libraries() { return {items: [{id: 'films', title: 'Films', collectionType: 'movies'}]}; },
        search() { return {items: [film()], exhausted: true}; },
        details() {
            if (!holding) return {item: film()};
            return new Promise(resolve => held.push(() => resolve({item: film()})));
        },
        holdDetails(args) {
            holding = Boolean(args.holding);
            if (!holding) held.splice(0).forEach(fn => fn());
            return {held: held.length};
        },
        setRuntime(args) { runtime = args.runtime; return {}; },
        failResolves(args) { failing = Boolean(args.failing); return {}; },
        setHeaders(args) { headers = args.headers || {}; return {}; },
        resolve(args) {
            log.push({itemId: args.itemId, positionTicks: String(args.positionTicks)});
            if (failing)
                throw new Error('source_unavailable');
            return {url: configuration.media, playMethod: 'DirectPlay', headers: headers,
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
        const auto add = [&](const char *key, const char *copy, const char *codec) {
            // Relative to the working directory: a Windows drive letter
            // would read as a URL scheme.
            const QString media = QLatin1String(key) + QStringLiteral(".wav");
            require(writeSilentWav(directory.filePath(media), 120), "silent media writes");
            const QString id = registry->finishSetup({},
                { { QStringLiteral("module"), package.manifest.id }, { QStringLiteral("account"), QLatin1String(key) },
                    { QStringLiteral("group"), QLatin1String(key) }, { QStringLiteral("label"), QLatin1String(key) },
                    { QStringLiteral("configuration"),
                        QVariantMap { { QStringLiteral("copy"), QLatin1String(copy) },
                            { QStringLiteral("codec"), QLatin1String(codec) },
                            { QStringLiteral("media"), media } } } });
            registry->useAccount(id);
            return id;
        };
        first = add("first", "a", "h264");
        second = add("second", "b", "hevc");
        waitUntil([&] { return hub->sources().size() == 2; }, "both servers start");
        window = std::make_unique<NativeAppWindow>(QStringLiteral("source-switch-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        QFile config(directory.filePath(QStringLiteral("mpv.conf")));
        require(config.open(QIODevice::WriteOnly) && config.write("ao=null\nloop-file=inf\n") > 0,
            "silent mpv config writes");
        config.close();
        player->setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
        app = std::make_unique<AppController>(&database, hub.get(), nullptr, player.get());
    }

    void configure(const QString& account, const char *method, const QVariantMap& arguments)
    {
        QCoro::waitFor(hub->call(account, QLatin1String(method), arguments));
    }

    QVariantList resolves(const QString& account)
    {
        return QCoro::waitFor(hub->call(account, QStringLiteral("stats"))).value(QStringLiteral("log")).toList();
    }
};

} // namespace

SPOOL_TEST_MAIN("playback-source-switch")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication application(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    Fixture f;
    const QString a = f.hub->scoped(f.first, QStringLiteral("a"));
    const QString b = f.hub->scoped(f.second, QStringLiteral("b"));
    const auto found = QCoro::waitFor(f.hub->searchItems(QStringLiteral("same film"), 10));
    require(found.size() == 1 && f.hub->alternatesOf(found.front().id).size() == 2,
        "search shows the film once and keeps both copies");

    // Resuming from another copy's progress starts this copy at the same
    // point of its own length: 4 s into a 50 s cut is 8 s into this 100 s one.
    constexpr qint64 second = 10'000'000;
    // The old file stays loaded until the new one has an answer.
    bool closed = false;
    QObject::connect(f.player.get(), &PlayerController::playbackStateChanged, f.app.get(),
        [&] { closed = closed || !f.player->fileLoaded(); });
    bool again = false;
    const auto pressing = QObject::connect(f.player.get(), &PlayerController::playbackStateChanged, f.app.get(), [&] {
        if (again || !f.player->fileLoaded())
            return;
        again = true;
        closed = false;
        require(!f.player->playbackStarted() && f.app->playbackStarting(), "the file is open and shows nothing yet");
        f.app->playItemIdFrom(a, 4 * second, 50 * second);
        require(f.app->startingPlayItemId() == a, "Play on a title that ran dry before its first picture starts it");
        f.app->playItemIdFrom(a, 4 * second, 50 * second);
    });
    f.app->playItemIdFrom(a, 4 * second, 50 * second);
    waitUntil([&] { return again && closed && (f.player->fileLoaded() || !f.player->errorText().isEmpty()); },
        "the first copy loads, from a new stream");
    QObject::disconnect(pressing);
    require(f.resolves(f.first).size() == 2, "and one alone, however often it is pressed");
    require(f.player->fileLoaded() && f.app->playingItemId() == a, qPrintable(f.player->errorText()));
    require(f.resolves(f.first).constLast().toMap().value(QStringLiteral("positionTicks")).toString().toLongLong()
            == 8 * second,
        "a copy chosen on details resumes from the progress the page showed, scaled to its length");
    require(f.app->playbackAlternates() == f.hub->alternatesOf(a), "the player offers both copies");

    // A lookup started for an earlier playback has nothing to say about this one.
    int offers = 0;
    const auto counting
        = QObject::connect(f.app.get(), &AppController::bufferingPromptChanged, f.app.get(), [&] { ++offers; });
    f.configure(f.second, "holdDetails", { { QStringLiteral("holding"), true } });
    Access::heavyBuffering(*f.app);
    const qsizetype plays = f.resolves(f.first).size();
    closed = false;
    f.app->playItemIdFrom(a, 4 * second, 50 * second);
    waitUntil([&] { return closed && f.player->fileLoaded(); }, "the film starts again");
    require(f.resolves(f.first).size() == plays + 1, "with one new stream");
    f.configure(f.second, "holdDetails", { { QStringLiteral("holding"), false } });
    turn(200);
    require(offers == 0, "no offer from before the restart");
    QObject::disconnect(counting);
    // The offer needs a copy that should play better than the one buffering.
    // Each copy's details are fetched first, so each offer is decided at once.
    QCoro::waitFor(f.hub->sourceChoices(a));
    f.hub->setVideoCodecs({ QStringLiteral("h264") }, true);
    Access::heavyBuffering(*f.app);
    turn(50);
    require(f.app->bufferingPrompt().isEmpty(), "no offer when the only other copy can't be decoded here");
    f.hub->setVideoCodecs({}, false);
    Access::heavyBuffering(*f.app);
    waitUntil([&] { return !f.app->bufferingPrompt().isEmpty(); }, "heavy buffering offers the other copy");
    const QVariantMap offer = f.app->bufferingPrompt();
    require(offer.value(QStringLiteral("itemId")).toString() == b
            && offer.value(QStringLiteral("message"))
                .toString()
                .startsWith(QStringLiteral("Buffering a lot. Switch to")),
        "the offer names the better copy");
    f.app->dismissBufferingPrompt();
    Access::heavyBuffering(*f.app);
    turn(50);
    require(f.app->bufferingPrompt().isEmpty(), "a dismissed offer does not come back for the same film");

    // A switch that fails to start leaves everything on the copy still playing.
    f.configure(f.second, "failResolves", { { QStringLiteral("failing"), true } });
    Access::forgetOffers(*f.app);
    Access::heavyBuffering(*f.app);
    waitUntil([&] { return !f.app->bufferingPrompt().isEmpty(); }, "another film gets its own offer");
    f.app->acceptBufferingPrompt();
    waitUntil([&] { return !f.resolves(f.second).isEmpty() && !f.app->property("busy").toBool(); },
        "the failed switch finishes");
    Access::heavyBuffering(*f.app);
    turn(50);
    require(f.app->bufferingPrompt().isEmpty(), "an accepted offer is not made again for the same film either");
    require(f.player->sessionActive() && f.app->playbackRetryMessage().isEmpty(),
        "a failed source switch cannot offer to restart the original copy");
    // Quality settings are read for the account playback requests go to.
    QString preferencesAccount;
    f.hub->setPlaybackPreferenceResolver([&](const QString& account) {
        preferencesAccount = account;
        return QVariantMap {};
    });
    f.hub->autoDescription();
    require(f.app->playingItemId() == a && f.app->playQueue()->currentItem().id == a && f.player->fileLoaded()
            && preferencesAccount == f.first,
        "after a failed switch the player, queue and source still belong to the first copy");
    f.hub->setPlaybackPreferenceResolver({});
    f.configure(f.second, "failResolves", { { QStringLiteral("failing"), false } });

    // The other copy is a longer cut: the switch keeps the moment, not the second.
    f.configure(f.second, "setRuntime", { { QStringLiteral("runtime"), QStringLiteral("1500000000") } });
    f.player->seek(6.0);
    waitUntil([&] { return std::abs(f.player->positionSeconds() - 6.0) < 0.5 && !f.player->seeking(); },
        "the first copy reaches six seconds");
    const qint64 at = playbackPositionTicks(f.player->positionSeconds());
    const qsizetype firstResolves = f.resolves(f.first).size();
    f.app->switchPlaybackSource(b);
    waitUntil([&] { return !f.resolves(f.second).isEmpty(); }, "the other server resolves its copy");
    waitUntil([&] { return f.player->fileLoaded() && f.app->playingItemId() == b; }, "the other copy plays");
    const QVariantMap resolved = f.resolves(f.second).constLast().toMap();
    require(resolved.value(QStringLiteral("itemId")).toString() == QStringLiteral("b")
            // Playback runs on while the log is read: within a second of 9 s, not 6.
            && std::llabs(resolved.value(QStringLiteral("positionTicks")).toString().toLongLong() - at * 3 / 2)
                < second,
        "the other copy starts at the same point of its longer cut");
    require(f.app->playQueue()->currentItem().id == b, "the queue now holds the copy that plays");
    require(f.resolves(f.first).size() == firstResolves, "the first server is not asked again");
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "the switch finishes");

    // Replacing the offline download library while a download is playing must keep
    // that play running while still clearing stale playback account tracking.
    {
        const QString downloadOne = f.directory.filePath(QStringLiteral("dl-one.wav"));
        const QString downloadTwo = f.directory.filePath(QStringLiteral("dl-two.wav"));
        require(writeSilentWav(downloadOne, 120) && writeSilentWav(downloadTwo, 120), "download wav fixtures write");
        const QString stateRoot = f.directory.filePath(QStringLiteral("offline-state"));
        const QString offlineAccountId = QStringLiteral("spool-downloads");
        std::unique_ptr<LocalProvider> offlineLibrary;
        const auto mountDownloads = [&](const QVariantList& files) {
            f.hub->replaceSource(offlineAccountId, [&]() -> Provider * {
                offlineLibrary.reset();
                offlineLibrary
                    = std::make_unique<LocalProvider>(offlineAccountId, QStringList {}, nullptr, files, stateRoot);
                return offlineLibrary.get();
            });
        };
        const auto downloadEntry = [](const QString& path, const QString& title) {
            return QVariantMap { { QStringLiteral("path"), path },
                { QStringLiteral("metadata"),
                    QVariantMap { { QStringLiteral("title"), title },
                        { QStringLiteral("type"), QStringLiteral("Audio") },
                        { QStringLiteral("container"), QStringLiteral("wav") } } } };
        };
        mountDownloads({ downloadEntry(downloadOne, QStringLiteral("Download One")) });
        offlineLibrary->scan();
        const auto downloadedItems = QCoro::waitFor(offlineLibrary->fetchLatestItems());
        require(downloadedItems.size() == 1, "download fixture indexed");
        const QString dlItemId = f.hub->scoped(offlineAccountId, downloadedItems.front().id);
        f.app->playItemIdFrom(dlItemId, 0, 0);
        waitUntil(
            [&] { return f.player->fileLoaded() && f.app->playingItemId() == dlItemId; }, "download playback starts");
        mountDownloads({ downloadEntry(downloadOne, QStringLiteral("Download One")),
            downloadEntry(downloadTwo, QStringLiteral("Download Two")) });
        turn(100);
        require(f.player->sessionActive() && f.player->fileLoaded() && f.app->playingItemId() == dlItemId
                && f.player->errorText().isEmpty(),
            "replacing spool-downloads while playing a download leaves that play running");
        f.app->stopPlayback();
        waitUntil([&] { return !f.player->sessionActive(); }, "download playback stops");
        f.hub->removeSource(offlineAccountId);
    }

    // Removing and re-adding the same account must clear Playback::m_account so
    // the next play reconnects credentialsChanged to the new provider instance.
    {
        f.app->playItemIdFrom(a, 0, 0);
        waitUntil([&] { return f.player->fileLoaded() && f.app->playingItemId() == a; },
            "first account loads before removal");
        f.app->stopPlayback();
        waitUntil([&] { return !f.player->sessionActive(); }, "first account stops before removal");

        f.registry->setAccountEnabled(f.first, false);
        waitUntil([&] { return !f.hub->source(f.first); }, "first account is removed from SourceHub");
        f.registry->setAccountEnabled(f.first, true);
        waitUntil([&] { return f.hub->source(f.first) != nullptr; }, "first account is re-added to SourceHub");

        int credentialUpdates = 0;
        const auto watcher = QObject::connect(
            f.hub->playback(), &PlaybackSource::credentialsChanged, [&credentialUpdates] { ++credentialUpdates; });
        f.configure(f.first, "setHeaders",
            { { QStringLiteral("headers"),
                QVariantMap { { QStringLiteral("Authorization"), QStringLiteral("Bearer v2") } } } });
        f.app->playItemIdFrom(a, 0, 0);
        waitUntil([&] { return f.player->fileLoaded() && f.app->playingItemId() == a; },
            "re-added first account loads playback");
        QCoreApplication::processEvents();
        QObject::disconnect(watcher);
        require(credentialUpdates >= 1, "re-pointing playback to a re-added account must reconnect credentialsChanged");
        f.app->stopPlayback();
        waitUntil([&] { return !f.player->sessionActive(); }, "re-added account playback stops");
    }

    std::cout << "playback-source-switch: offer, dismissal and a switch at the same position passed\n";
    return 0;
}
