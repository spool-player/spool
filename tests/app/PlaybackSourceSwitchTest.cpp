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
// No video stream: this test has no surface to show one on.
const sourceStreams = [{index: 1, type: 'Audio', codec: 'ac3', language: 'eng', title: 'English - AC3 - 5.1', default: true},
    {index: 2, type: 'Audio', codec: 'ac3', language: 'fre', title: 'French - AC3 - 5.1'},
    {index: 3, type: 'Subtitle', codec: 'pgssub', language: 'eng', title: 'English - PGS'}];
export function createSource(configuration, host) {
    const log = [];
    let runtime = '1000000000';
    let failing = false;
    let headers = {};
    // What this server answers a play with, when a test sets it.
    let answer = null;
    let bare = false;
    const film = () => ({id: configuration.copy, title: 'The Same Film', type: 'Movie', year: 2020,
        runtimeTicks: runtime,
        variants: [{id: 'file', streams: [{index: 0, type: 'Video', codec: configuration.codec, height: 1080}]}]});
    const episode = () => ({id: 'episode', title: 'Pilot', type: 'Episode', seriesId: 'series', season: 1, episode: 1,
        runtimeTicks: runtime, variants: bare ? [] : [{id: 'file', streams: sourceStreams}]});
    return {
        describe() { return {capabilities: {search: true, reporting: true}}; },
        libraries() { return {items: [{id: 'films', title: 'Films', collectionType: 'movies'}]}; },
        search() { return {items: [film()], exhausted: true}; },
        details(args) { return {item: args.itemId === 'episode' ? episode() : film()}; },
        episodes() { return {items: [episode()], exhausted: true}; },
        setAnswer(args) { answer = args.answer || null; bare = Boolean(args.bare); return {}; },
        setRuntime(args) { runtime = args.runtime; return {}; },
        failResolves(args) { failing = Boolean(args.failing); return {}; },
        setHeaders(args) { headers = args.headers || {}; return {}; },
        resolve(args) {
            log.push({itemId: args.itemId, positionTicks: String(args.positionTicks), variantId: args.variantId,
                audio: args.audioStreamIndex, subtitle: args.subtitleStreamIndex});
            if (failing)
                throw new Error('source_unavailable');
            if (answer)
                return {url: configuration.media, playMethod: answer, variantId: 'file', headers: headers,
                    streams: sourceStreams};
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

// A server that converts a video sends one audio track and draws picture
// subtitles into the picture, so it has to be told which ones.
void convertedStreamTests(Fixture& f)
{
    const QString episode = f.hub->scoped(f.first, QStringLiteral("episode"));
    const QVariant none;
    qsizetype count = f.resolves(f.first).size();
    // Waits for the next resolve and its play, and checks it was the only one.
    const auto resolvedWith = [&](const QVariant& audio, const QVariant& subtitle, const char *what) {
        ++count;
        waitUntil([&] { return f.resolves(f.first).size() >= count; }, what);
        waitUntil([&] { return f.player->fileLoaded() && !f.app->property("busy").toBool(); }, what);
        turn(100);
        const QVariantList log = f.resolves(f.first);
        const QVariantMap last = log.constLast().toMap();
        require(log.size() == count && last.value(QStringLiteral("audio")) == audio
                && last.value(QStringLiteral("subtitle")) == subtitle,
            what);
        return last;
    };
    const auto nothingResolves = [&](const char *what) {
        turn(200);
        require(f.resolves(f.first).size() == count && !f.app->property("busy").toBool(), what);
    };
    const auto stop = [&] {
        f.app->stopPlayback();
        waitUntil([&] { return !f.player->sessionActive(); }, "converted playback stops");
    };
    const auto answer = [&](const char *method, bool bare = false) {
        f.configure(f.first, "setAnswer",
            { { QStringLiteral("answer"), QLatin1String(method) }, { QStringLiteral("bare"), bare } });
    };

    // From the file itself to a smaller stream: the tracks that were playing.
    answer("DirectPlay");
    f.app->playItemIdFrom(episode, 0, 0);
    resolvedWith(none, none, "a first play without a choice names no track");
    require(f.player->audioTracks().size() == 1, "direct play lists what mpv found");
    answer("Transcode");
    f.app->selectStreamingQuality(4'000'000, 720);
    require(
        resolvedWith(1, -1, "a quality change names the tracks that were playing").value(QStringLiteral("variantId"))
            == QStringLiteral("file"),
        "the numbers come with the file they belong to");
    stop();

    f.app->playItemIdFrom(episode, 0, 0);
    resolvedWith(none, none, "a converted play without a choice names no track");
    require(f.player->audioTracks()
                == QStringList { QStringLiteral("English - AC3 - 5.1"), QStringLiteral("French - AC3 - 5.1") }
            && f.player->selectedAudioIndex() == 0
            && f.player->subtitleTracks() == QStringList { QStringLiteral("Off"), QStringLiteral("English - PGS") }
            && f.player->selectedSubtitleIndex() == 0,
        "the menus of a converted stream list the source's tracks");
    require(!f.player->canBeSecondSubtitle(1), "a subtitle the server draws cannot be a second one");

    f.player->setPaused(true);
    f.player->seek(6.0);
    waitUntil([&] { return std::abs(f.player->positionSeconds() - 6.0) < 0.5 && !f.player->seeking(); },
        "the converted stream reaches six seconds");
    f.player->selectAudio(1);
    require(f.app->property("busy").toBool(), "the viewer is told the audio is changing");
    // Pressed again before the server answers.
    f.player->selectAudio(1);
    const QVariantMap french = resolvedWith(2, none, "an audio track the stream lacks is asked for once");
    require(std::llabs(french.value(QStringLiteral("positionTicks")).toString().toLongLong() - 60'000'000) < 5'000'000
            && f.player->paused(),
        "the new stream starts where the old one was, still paused");
    require(f.player->selectedAudioIndex() == 1, "the menu shows the track that plays");
    f.player->selectAudio(1);
    nothingResolves("the playing audio is not asked for again");

    f.player->selectSubtitle(1);
    resolvedWith(2, 3, "a picture subtitle is asked for, with the audio kept");
    require(f.player->selectedSubtitleIndex() == 1, "a subtitle in the picture shows as selected");
    f.player->selectSubtitle(1);
    nothingResolves("the drawn subtitle is not asked for again");
    f.app->selectStreamingQuality(8'000'000, 1080);
    resolvedWith(2, 3, "a quality change keeps both choices");
    f.player->selectSubtitle(0);
    resolvedWith(2, -1, "Off takes the subtitle out of the picture");
    f.player->selectSubtitle(0);
    nothingResolves("Off is asked for once");

    // A server that refuses leaves the stream that plays, and can be asked again.
    f.configure(f.first, "failResolves", { { QStringLiteral("failing"), true } });
    f.player->selectAudio(0);
    ++count;
    waitUntil([&] { return f.resolves(f.first).size() == count && !f.app->property("busy").toBool(); },
        "a refused track change ends");
    require(f.player->fileLoaded() && f.player->selectedAudioIndex() == 1, "the playing track stays selected");
    f.configure(f.first, "failResolves", { { QStringLiteral("failing"), false } });
    f.player->selectAudio(0);
    resolvedWith(1, -1, "a refused track can be chosen again");
    f.player->selectAudio(1);
    resolvedWith(2, -1, "and changed back");
    stop();

    // What the series remembers goes with the first request when the title
    // lists its streams, and with a second one when only the answer does.
    f.app->playItemIdFrom(episode, 0, 0);
    resolvedWith(2, -1, "a remembered track is asked for from the start");
    require(f.player->selectedAudioIndex() == 1, "and shows as selected");
    stop();
    answer("Transcode", true);
    f.app->playItemIdFrom(episode, 0, 0);
    ++count;
    resolvedWith(2, -1, "a title without a stream list is asked for once more");
    stop();
    answer("DirectPlay", true);
    f.app->playItemIdFrom(episode, 0, 0);
    resolvedWith(none, none, "direct play is not");
    stop();
    f.configure(f.first, "setAnswer", {});
}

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
    f.app->playItemIdFrom(a, 4 * second, 50 * second);
    waitUntil([&] { return f.player->fileLoaded() || !f.player->errorText().isEmpty(); }, "the first copy loads");
    require(f.player->fileLoaded() && f.app->playingItemId() == a, qPrintable(f.player->errorText()));
    require(f.resolves(f.first).constLast().toMap().value(QStringLiteral("positionTicks")).toString().toLongLong()
            == 8 * second,
        "a copy chosen on details resumes from the progress the page showed, scaled to its length");
    require(f.app->playbackAlternates() == f.hub->alternatesOf(a), "the player offers both copies");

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
    f.app->switchPlaybackSource(b);
    waitUntil([&] { return !f.resolves(f.second).isEmpty() && !f.app->property("busy").toBool(); },
        "the failed switch finishes");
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

    convertedStreamTests(f);

    std::cout << "playback-source-switch: offer, dismissal and a switch at the same position passed\n";
    return 0;
}
