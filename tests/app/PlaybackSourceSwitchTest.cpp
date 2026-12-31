#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "app/UserItemStateController.h"
#include "cache/DatabaseManager.h"
#include "models/MovieGridModel.h"
#include "platform/NativeAppWindow.h"
#include "platform/PlatformCapabilities.h"
#include "player/PlayerController.h"
#include "provider/PortableProvider.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"

#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QUrl>

#include <mpv/client.h>

#include <clocale>
#include <cmath>
#include <functional>
#include <iostream>
#include <sstream>

using namespace Spool;

namespace Spool {
// Heavy buffering cannot be staged with a local file; the offer it leads to
// is asked for directly.
struct PlaybackSourceSwitchTestAccess {
    static void endFile(PlayerController& player, bool completed, bool interrupted = false)
    {
        const auto id = player.playbackItemId();
        const auto ticks = player.resumeTicks();
        const auto paused = player.pauseRequested();
        player.scheduleMpvTeardown();
        player.stopProgressReporting(!completed && !interrupted, completed);
        if (interrupted)
            emit player.playbackInterrupted(id, ticks, true, {}, paused);
    }
    static void heavyBuffering(AppController& app)
    {
        app.offerBetterSource(app.m_activePlaybackItem.id);
    }
    // Nor can a stop for data: the player is made to say that its picture waits.
    static void waitsForData(PlayerController& player)
    {
        player.setMediaKind(QStringLiteral("video"));
        player.setBuffering(true);
    }
    static void playsAgain(PlayerController& player)
    {
        player.setBuffering(false);
    }
    static void remote(AppController& app, const QString& account, const QVariantMap& command)
    {
        app.handleRemoteCommand(account, command);
    }
    static bool awaitingReply(const AppController& app)
    {
        return !app.m_askedAccounts.isEmpty();
    }
    static void missingFile(PlayerController& player)
    {
        player.scheduleMpvTeardown();
        player.stopProgressReporting(true, false, false, 404);
    }
    static void pausedTick(PlayerController& player)
    {
        player.sendProgressReport(
            true, player.m_session.playSessionId.isEmpty() ? QStringLiteral("track") : QStringLiteral("tick"));
    }
    static bool reporting(const PlayerController& player)
    {
        return player.m_progressTimer.isActive();
    }
    static void forgetOffers(AppController& app)
    {
        app.m_offeredSourcePrompts.clear();
    }
    static void describeStart(std::ostream& out, const AppController& app, const PlayerController& player)
    {
        out << " busy=" << app.m_busy << " active=" << player.sessionActive() << " loaded=" << player.m_fileLoaded
            << " selecting=" << player.m_initialTrackSelectionPending << " adding=" << player.m_initialSubtitleAdds
            << " awaiting=" << player.awaitedTracks().any() << " audio=" << player.selectedAudioIndex()
            << " paused=" << player.paused() << " position=" << player.positionSeconds();
    }
    // Nothing is under way: every request has its answer, the stream that plays
    // brought what was chosen, and the player shows what mpv has selected.
    static bool settled(const AppController& app, const PlayerController& player)
    {
        if (app.m_busy || !player.m_fileLoaded || player.m_initialTrackSelectionPending
            || player.m_initialSubtitleAdds > 0 || player.awaitedTracks().any())
            return false;
        mpv_node node {};
        if (mpv_get_property(player.m_mpvLifecycle.handle(), "track-list", MPV_FORMAT_NODE, &node) < 0)
            return false;
        ParsedPlaybackTracks tracks = PlaybackTrackParser::parseTracks(&node);
        mpv_free_node_contents(&node);
        const bool listed = tracks.selectedAudioIndex >= 0;
        PlaybackTrackParser::addSourceStreams(tracks, player.m_session);
        PlaybackTrackState mpv;
        mpv.applyParsedTracks(tracks);
        return listed && player.audioTracks() == mpv.audioTracks() && player.subtitleTracks() == mpv.subtitleTracks()
            && player.selectedAudioIndex() == mpv.selectedAudioIndex()
            && player.selectedSubtitleIndex() == mpv.selectedSubtitleIndex();
    }
};
} // namespace Spool

namespace {
using Access = PlaybackSourceSwitchTestAccess;
using SpoolTests::require;
using SpoolTests::turn;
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
    QTcpServer origin;
    QString first;
    QString second;

    Fixture()
    {
        require(directory.isValid(), "source switch fixture directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "fixture database");
        require(QDir::setCurrent(directory.path()), "the fixture directory is the working directory");
        require(origin.listen(QHostAddress::LocalHost), "local missing file fixture");
        auto package = ProviderFixture::withManifest(ProviderFixture::package(QStringLiteral("fixture.source-switch")),
            { { "capabilities", QJsonArray { "search", "reporting", "remoteTargets", "streamQuality" } },
                { "origins", QJsonArray { QStringLiteral("http://127.0.0.1:%1").arg(origin.serverPort()) } } });
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
// No video stream: this test has no surface to show one on.
const sourceStreams = [{index: 1, type: 'Audio', codec: 'ac3', language: 'eng', title: 'English - AC3 - 5.1', default: true},
    {index: 2, type: 'Audio', codec: 'ac3', language: 'fre', title: 'French - AC3 - 5.1'},
    {index: 3, type: 'Subtitle', codec: 'pgssub', language: 'eng', title: 'English - PGS'},
    {index: 4, type: 'Audio', codec: 'ac3', language: 'jpn', title: 'Japanese - AC3 - 5.1'}];
const textFile = {index: 5, type: 'Subtitle', codec: 'srt', language: 'eng', title: 'English text', external: true};
export function createSource(configuration, host) {
    const log = [];
    let transfer = {};
    let runtime = '1000000000';
    let failing = false;
    let detailCount = 0;
    let detailsWait = false;
    const waitingDetails = [];
    let headers = {};
    // How this server answers a play, when a test sets it: the method, whether
    // a title (`bare`) or the episode list (`unlisted`) leaves its streams out,
    // the tracks it refuses, whether it says which ones it took (`silent`) or
    // takes its own (`deaf`), whether its stream starts at the position, and
    // whether a subtitle file comes with it (`text`), the quality it refuses
    // (`badQuality`) or sends a broken stream for (`brokenQuality`), whether it
    // draws a subtitle unasked or `always` (`draws`), whether its answer leaves
    // the streams out (`unnamed`), whether the original with every track inside
    // can be played (`original`), and how the film marks its picture subtitle
    // (`marks`: default or forced). `stream` is where its conversions are, one
    // for each request, `elsewhere` what another device left behind, and
    // `source` what it says of the file: its bitrate and height.
    let mode = {};
    const reports = [];
    let holding = false;
    let held = [];
    const film = () => ({id: configuration.copy, title: 'The Same Film', type: 'Movie', year: 2020,
        runtimeTicks: runtime,
        variants: mode.versions ? twoFiles(configuration.copy)
            : [{id: 'file', streams: [{index: 0, type: 'Video', codec: configuration.codec, height: 1080}]}]});
    const listedStreams = () => sourceStreams
        .map(stream => stream.index === 1 && mode.extra ? Object.assign({}, stream, {title: mode.extra}) : stream)
        .map(stream => stream.index === 3 && mode.marks ? Object.assign({[mode.marks]: true}, stream) : stream)
        .concat(mode.text ? [Object.assign({url: configuration.text}, textFile)] : []);
    const twoFiles = id => [
        {id: 'large-' + id, label: 'UHD', runtimeTicks: runtime,
            streams: [{index: 0, type: 'Video', codec: 'hevc', height: 2160, rangeType: 'HDR10'}].concat(listedStreams())},
        {id: 'small-' + id, label: 'HD', runtimeTicks: mode.otherCut ? '1500000000' : runtime,
            streams: [{index: 0, type: 'Video', codec: 'h264', height: 1080}].concat(listedStreams())}];
    const episode = (id, listed) => ({id: id, title: id, type: 'Episode', seriesId: 'series', season: 1,
        episode: id === 'episode' ? 1 : 2, runtimeTicks: runtime, versionCount: mode.count,
        variants: mode.versions && listed ? twoFiles(id) : listed ? [{id: 'file', streams: listedStreams()}] : []});
    const converted = args => {
        const audio = mode.deaf ? 1 : args.audioStreamIndex === undefined ? 1 : args.audioStreamIndex;
        const drawn = mode.draws === 'always' || mode.draws && args.subtitleStreamIndex === undefined
            || !mode.deaf && args.subtitleStreamIndex === 3 ? 3 : -1;
        return Object.assign({segments: mode.otherCut ? [{type:'Outro', startTicks:'800000000', endTicks:'900000000'}] : undefined,
            segmentsVariantId: mode.scopedMarks ? args.variantId : undefined,
            playSessionId: mode.stream ? String(log.length) : undefined,
            url: mode.stream ? mode.stream + log.length + '.m3u8' : mode.gone && args.variantId.startsWith('large-') ? mode.gone : mode.brokenQuality === args.maxBitrate ? 'missing.wav'
                : mode.original ? 'film-tracks.mka' : configuration.media,
            playMethod: mode.answer, headers: headers, source: mode.source,
            variantId: args.variantId || (mode.versions ? 'large-' + args.itemId : 'file'),
            timelineOriginTicks: mode.fromPosition ? String(args.positionTicks) : '0',
            streams: mode.unnamed ? [] : listedStreams()},
            mode.silent || mode.answer === 'DirectPlay' ? {} : {audioStreamIndex: audio, subtitleStreamIndex: drawn});
    };
    return {
        describe() { return {capabilities: {search: true, reporting: true, remoteTargets: true, streamQuality: true}}; },
        remoteTargets() {
            return {targets: [{id: 'tv', name: 'TV', commands: ['play'], origins: [], queueEditing: 'none',
                customControls: false}]};
        },
        remoteConnect() { return {state: 'stopped', commands: ['play']}; },
        remoteState() { return {state: 'stopped', commands: ['play']}; },
        remoteCommand(args) { transfer = args.command; return {}; },
        transfer() { return transfer; },
        libraries() { return {items: [{id: 'films', title: 'Films', collectionType: 'movies'}]}; },
        search() { return {items: [film()], exhausted: true}; },
        details(args) {
            ++detailCount;
            const item = args.itemId.startsWith('episode') ? episode(args.itemId, !mode.bare) : film();
            return detailsWait ? new Promise(done => waitingDetails.push(() => done({item: item}))) : {item: item};
        },
        items(args) {
            return {items: args.ids.map(id => mode.movieRow && id === configuration.copy
                ? Object.assign(film(), {variants: [], versionCount: mode.count}) : Object.assign(episode(id, true), mode.elsewhere)),
                exhausted: true};
        },
        holdDetails(args) {
            detailsWait = Boolean(args.holding);
            if (!detailsWait) waitingDetails.splice(0).forEach(done => done());
            return {held: waitingDetails.length};
        },
        episodes() { return {items: ['episode', 'episode2'].map(id => episode(id, !mode.unlisted)), exhausted: true}; },
        setAnswer(args) { mode = args; return {}; },
        hold(args) { holding = args.holding; if (!holding) held.splice(0).forEach(done => done()); return {}; },
        setRuntime(args) { runtime = args.runtime; return {}; },
        failResolves(args) { failing = Boolean(args.failing); return {}; },
        setHeaders(args) { headers = args.headers || {}; return {}; },
        resolve(args) {
            log.push({itemId: args.itemId, positionTicks: String(args.positionTicks), variantId: args.variantId,
                audio: args.audioStreamIndex, subtitle: args.subtitleStreamIndex, bitrate: args.maxBitrate});
            if (mode.missing && args.variantId.startsWith('large-'))
                throw new Error(mode.missingCode);
            if (failing)
                throw new Error('source_unavailable');
            if (mode.answer) {
                const done = () => {
                    if (mode.badQuality === args.maxBitrate)
                        throw new Error('quality_unavailable');
                    if ((mode.refuse || []).some(index => index === args.audioStreamIndex || index === args.subtitleStreamIndex))
                        throw new Error(mode.code || 'playback_unavailable');
                    return converted(args);
                };
                return holding ? new Promise(answered => held.push(answered)).then(done) : done();
            }
            return {url: configuration.media, playMethod: 'DirectPlay', headers: headers,
                streams: [{index: 0, type: 'Audio', codec: 'pcm_s16le', default: true}]};
        },
        report(args) { reports.push(args); return {}; },
        stats() { return {log: log, reports: reports, detailCount: detailCount}; }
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
                            { QStringLiteral("text"), directory.filePath(QStringLiteral("elsewhere/text.srt")) },
                            { QStringLiteral("media"), media } } } });
            registry->useAccount(id);
            return id;
        };
        first = add("first", "a", "h264");
        second = add("second", "b", "hevc");
        waitUntil([&] { return hub->sources().size() == 2; }, "both servers start");
        // Every track the provider lists, in one file: audio 1, 2 and 4, subtitle 3.
        require(QFile::copy(SpoolTests::fixturePath("tests/fixtures/film-tracks.mka"),
                    directory.filePath(QStringLiteral("film-tracks.mka"))),
            "the film with every track is copied");
        window = std::make_unique<NativeAppWindow>(QStringLiteral("source-switch-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        QFile config(directory.filePath(QStringLiteral("mpv.conf")));
        require(config.open(QIODevice::WriteOnly) && config.write("ao=null\nloop-file=inf\ncache-secs=10\n") > 0,
            "silent mpv config writes");
        config.close();
        useOwnMpvConfig(true);
        app = std::make_unique<AppController>(&database, hub.get(), nullptr, player.get());
        QObject::connect(player.get(), &PlayerController::playbackStateChanged, player.get(), [this] {
            if (player->fileLoaded() && !m_loaded)
                ++m_opened;
            m_loaded = player->fileLoaded();
        });
    }

    // Waits for a new stream. What plays says nothing: the one before stays
    // loaded while the server answers, already under the name of the next.
    void opens(const std::function<void()>& press, const char *what)
    {
        const int before = m_opened;
        press();
        waitUntil([&] { return m_opened > before; }, what);
    }

    // With one, Spool leaves it to mpv which subtitle comes on by itself.
    void useOwnMpvConfig(bool own)
    {
        player->setMpvConfigPolicy(own ? MpvConfigPolicy { MpvConfigPolicy::Mode::Custom, directory.path() }
                                       : MpvConfigPolicy { MpvConfigPolicy::Mode::Disabled, {} });
    }

    void configure(const QString& account, const char *method, const QVariantMap& arguments)
    {
        QCoro::waitFor(hub->call(account, QLatin1String(method), arguments));
    }

    QVariantList resolves(const QString& account)
    {
        return QCoro::waitFor(hub->call(account, QStringLiteral("stats"))).value(QStringLiteral("log")).toList();
    }

private:
    int m_opened = 0;
    bool m_loaded = false;
};

// A server that converts a video sends one audio track and draws picture
// subtitles into the picture, so it has to be told which ones. Each scenario
// starts with nothing playing and nothing remembered for the series.
class Converted {
public:
    explicit Converted(Fixture& fixture)
        : f(fixture)
        , episode(f.hub->scoped(f.first, QStringLiteral("episode")))
        , next(f.hub->scoped(f.first, QStringLiteral("episode2")))
        , count(f.resolves(f.first).size())
    {
        const SeriesTrackScope scope { f.first, f.hub->scoped(f.first, QStringLiteral("series")) };
        f.database.saveSeriesTrackPreference(scope, TrackKind::Audio, {});
        f.database.saveSeriesTrackPreference(scope, TrackKind::Subtitle, {});
        toasts = QObject::connect(
            f.app.get(), &AppController::toastMessage, [this](const QString& text) { said += text; });
        answer();
    }
    ~Converted()
    {
        QObject::disconnect(toasts);
        hold(false);
        stop();
        f.configure(f.first, "setAnswer", {});
    }

    void answer(QVariantMap mode = {})
    {
        if (!mode.contains(QStringLiteral("answer")))
            mode.insert(QStringLiteral("answer"), QStringLiteral("Transcode"));
        f.configure(f.first, "setAnswer", mode);
    }
    void refuse(int stream, const QString& code = {})
    {
        answer({ { QStringLiteral("refuse"), QVariantList { stream } }, { QStringLiteral("code"), code } });
    }
    void hold(bool holding)
    {
        f.configure(f.first, "hold", { { QStringLiteral("holding"), holding } });
    }
    void play(const QString& item)
    {
        f.app->playItemIdFrom(item, 0, 0);
    }
    void stop()
    {
        f.app->stopPlayback();
        waitUntil([&] { return !f.player->sessionActive(); }, "converted playback stops");
    }
    void asked(qsizetype more, const char *what)
    {
        count += more;
        waitUntil([&] { return f.resolves(f.first).size() >= count; }, what);
    }
    // Waits for the next resolves and the play after them, and checks what the
    // last one asked for and that there were no others.
    QVariantMap resolvedWith(const QVariant& audio, const QVariant& subtitle, const char *what, qsizetype more = 1)
    {
        asked(more, what);
        settles(what);
        const QVariantList log = f.resolves(f.first);
        const QVariantMap last = log.constLast().toMap();
        if (log.size() != count || last.value(QStringLiteral("audio")) != audio
            || last.value(QStringLiteral("subtitle")) != subtitle)
            std::cerr << "resolves " << log.size() << " of " << count << ", audio "
                      << last.value(QStringLiteral("audio")).toString().toStdString() << ", subtitle "
                      << last.value(QStringLiteral("subtitle")).toString().toStdString() << "\n";
        require(log.size() == count && last.value(QStringLiteral("audio")) == audio
                && last.value(QStringLiteral("subtitle")) == subtitle,
            what);
        return last;
    }
    // A request keeps the app busy from the press to its answer, so once this
    // holds, none is on its way.
    void settles(const char *what)
    {
        waitUntil([&] { return Access::settled(*f.app, *f.player); }, what);
    }
    // Counts the requests so far as seen.
    void catchUp()
    {
        count = f.resolves(f.first).size();
    }
    void nothingResolves(const char *what)
    {
        settles(what);
        noMoreRequests(what);
    }
    void noMoreRequests(const char *what)
    {
        require(f.resolves(f.first).size() == count, what);
    }

    Fixture& f;
    const QString episode;
    const QString next;
    const QVariant none;
    QStringList said;

private:
    QMetaObject::Connection toasts;
    qsizetype count;
};

constexpr int kEnglish = 0;
constexpr int kFrench = 1;
constexpr int kJapanese = 2;

void choosingTracks(Fixture& f)
{
    Converted c(f);
    // From the file itself to a smaller stream: the tracks that were playing.
    c.answer({ { QStringLiteral("answer"), QStringLiteral("DirectPlay") } });
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "a first play without a choice names no track");
    require(f.player->audioTracks().size() == 1, "direct play lists what mpv found");
    c.answer();
    f.app->selectStreamingQuality(4'000'000, 720);
    require(
        c.resolvedWith(1, -1, "a quality change names the tracks that were playing").value(QStringLiteral("variantId"))
            == QStringLiteral("file"),
        "the numbers come with the file they belong to");
    c.stop();

    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "a converted play without a choice names no track");
    require(f.player->audioTracks()
                == QStringList { QStringLiteral("English - AC3 - 5.1"), QStringLiteral("French - AC3 - 5.1"),
                    QStringLiteral("Japanese - AC3 - 5.1") }
            && f.player->selectedAudioIndex() == kEnglish
            && f.player->subtitleTracks() == QStringList { QStringLiteral("Off"), QStringLiteral("English - PGS") }
            && f.player->selectedSubtitleIndex() == 0,
        "the menus of a converted stream list the source's tracks");
    require(!f.player->canBeSecondSubtitle(1), "a subtitle the server draws cannot be a second one");

    f.player->setPaused(true);
    f.player->seek(6.0);
    waitUntil([&] { return std::abs(f.player->positionSeconds() - 6.0) < 0.5 && !f.player->seeking(); },
        "the converted stream reaches six seconds");
    // Held: the answer may come before the press returns.
    c.hold(true);
    f.player->selectAudio(kFrench);
    require(f.app->property("busy").toBool(), "the viewer is told the audio is changing");
    // Pressed again before the server answers.
    f.player->selectAudio(kFrench);
    c.hold(false);
    const QVariantMap french = c.resolvedWith(2, -1, "an audio track the stream lacks is asked for once");
    require(std::llabs(french.value(QStringLiteral("positionTicks")).toString().toLongLong() - 60'000'000) < 5'000'000
            && f.player->paused(),
        "the new stream starts where the old one was, still paused");
    require(f.player->selectedAudioIndex() == kFrench, "the menu shows the track that plays");
    f.player->selectAudio(kFrench);
    c.nothingResolves("the playing audio is not asked for again");

    f.player->selectSubtitle(1);
    c.resolvedWith(2, 3, "a picture subtitle is asked for, with the audio kept");
    require(f.player->selectedSubtitleIndex() == 1, "a subtitle in the picture shows as selected");
    f.player->selectSubtitle(1);
    c.nothingResolves("the drawn subtitle is not asked for again");
    f.app->selectStreamingQuality(8'000'000, 1080);
    c.resolvedWith(2, 3, "a quality change keeps both choices");
    f.player->selectSubtitle(0);
    c.resolvedWith(2, -1, "Off takes the subtitle out of the picture");
    f.player->selectSubtitle(0);
    c.nothingResolves("Off is asked for once");
}

// What the series remembers goes with the first request when the title lists
// its streams, and with a second one only when just the answer does.
void rememberedTracks(Fixture& f)
{
    const QVariantMap listed { { QStringLiteral("bare"), true } };
    const QVariantMap unlisted { { QStringLiteral("bare"), true }, { QStringLiteral("unlisted"), true } };
    Converted c(f);
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "nothing is remembered yet");
    f.player->selectAudio(kFrench);
    c.resolvedWith(2, -1, "French is chosen");
    c.stop();

    c.answer(listed);
    c.play(c.next);
    c.resolvedWith(2, c.none, "a row from Home finds its tracks in the episode list: one request");
    require(f.player->selectedAudioIndex() == kFrench, "and shows as selected");
    c.stop();
    c.answer(unlisted);
    c.play(c.episode);
    c.resolvedWith(2, c.none, "a title nothing lists the streams of is asked for once more", 2);
    c.stop();

    c.answer(listed);
    c.play(c.episode);
    c.resolvedWith(2, c.none, "French again");
    f.player->selectAudio(kEnglish);
    c.resolvedWith(1, -1, "back to English");
    f.player->selectSubtitle(1);
    c.resolvedWith(1, 3, "a picture subtitle");
    f.player->selectSubtitle(0);
    c.resolvedWith(1, -1, "Off is remembered");
    c.stop();
    f.database.saveSeriesTrackPreference(
        { f.first, f.hub->scoped(f.first, QStringLiteral("series")) }, TrackKind::Audio, {});
    c.answer(unlisted);
    c.play(c.episode);
    c.resolvedWith(c.none, -1, "a remembered Off never needs a second request");
}

// A track the server refuses is not remembered, and never stops an episode.
void refusedTracks(Fixture& f)
{
    const QString sorry = QStringLiteral("The server could not send that audio or subtitle track.");
    Converted c(f);
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "the first episode plays");
    c.refuse(4);
    f.player->selectAudio(kJapanese);
    c.resolvedWith(4, -1, "Japanese is asked for");
    require(f.player->selectedAudioIndex() == kEnglish, "and refused: English plays on");
    require(c.said == QStringList { sorry }, "and the viewer is told");
    c.said.clear();
    c.refuse(4, QStringLiteral("http_429"));
    f.player->selectAudio(kJapanese);
    c.resolvedWith(4, -1, "Japanese is asked for again");
    require(c.said == QStringList { QStringLiteral("Too many requests. Try again in a moment.") },
        "a busy server has refused nothing");
    c.said.clear();
    c.refuse(4);
    f.player->selectAudio(kJapanese);
    c.resolvedWith(4, -1, "a refused track can be tried again");
    c.stop();
    c.said.clear();
    c.play(c.next);
    c.resolvedWith(c.none, c.none, "the refused choice was not remembered");
    require(c.said.isEmpty(), "and nothing is said about it");

    // Remembered while the server still gave it.
    c.answer();
    f.player->selectAudio(kJapanese);
    c.resolvedWith(4, -1, "Japanese plays and is remembered");
    c.stop();
    c.refuse(4);
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "a refused remembered track is left out", 2);
    require(c.said == QStringList { sorry }, "and the viewer is told once");
    c.stop();
    c.said.clear();
    c.answer({ { QStringLiteral("bare"), true }, { QStringLiteral("unlisted"), true },
        { QStringLiteral("refuse"), QVariantList { 4 } } });
    c.play(c.next);
    c.asked(2, "asked without, then with the remembered track");
    c.settles("the first answer plays when the second is a refusal");
    c.nothingResolves("without a third request");
    require(
        f.player->selectedAudioIndex() == kEnglish && c.said == QStringList { sorry }, "and the viewer is told once");
}

// What the viewer waits for is kept apart from what plays, one per kind.
void quickChanges(Fixture& f)
{
    Converted c(f);
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "English plays");
    c.hold(true);
    f.player->selectAudio(kFrench);
    c.asked(1, "French is asked for");
    f.player->selectAudio(kEnglish);
    c.hold(false);
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "the late answer is dropped");
    c.nothingResolves("going back to the playing track asks for nothing");
    require(f.player->selectedAudioIndex() == kEnglish && f.player->fileLoaded(), "and English played throughout");

    c.hold(true);
    f.player->selectAudio(kJapanese);
    c.asked(1, "Japanese is asked for");
    f.player->selectSubtitle(1);
    c.hold(false);
    c.resolvedWith(4, 3, "a subtitle chosen meanwhile keeps the audio still waited for");
    require(f.player->selectedAudioIndex() == kJapanese && f.player->selectedSubtitleIndex() == 1, "both play");

    // From Japanese: French, then English, which the server refuses.
    c.refuse(1);
    c.hold(true);
    f.player->selectAudio(kFrench);
    c.asked(1, "French is asked for from Japanese");
    f.player->selectAudio(kEnglish);
    c.hold(false);
    c.resolvedWith(1, 3, "English replaces it");
    require(f.player->selectedAudioIndex() == kJapanese, "and is refused: Japanese plays on");
    f.player->selectAudio(kFrench);
    c.resolvedWith(2, 3, "French can still be chosen");
    require(f.player->selectedAudioIndex() == kFrench, "and plays");
}

// The menu shows what plays, not what was asked for.
void providersThatIgnoreTheChoice(Fixture& f)
{
    Converted c(f);
    for (const char *kind : { "deaf", "silent" }) {
        c.answer({ { QLatin1String(kind), true } });
        c.play(c.episode);
        c.resolvedWith(c.none, c.none, "a provider that knows no choices plays");
        const int playing = f.player->selectedAudioIndex();
        require(playing == (qstrcmp(kind, "deaf") == 0 ? kEnglish : -1), "an unknown track is not guessed");
        f.player->selectAudio(kFrench);
        c.asked(1, "French is asked for");
        c.settles("the ignored choice ends");
        c.nothingResolves("without asking again by itself");
        require(f.player->selectedAudioIndex() == playing, "the menu does not claim French");
        f.player->selectAudio(kFrench);
        c.asked(1, "it can be tried again");
        c.settles("the second try ends");
        f.player->selectSubtitle(1);
        c.asked(1, "a picture subtitle is asked for");
        c.settles("that ends too");
        c.nothingResolves("without asking again by itself");
        require(f.player->selectedSubtitleIndex() == (qstrcmp(kind, "deaf") == 0 ? 0 : -1),
            "the menu claims neither the subtitle nor Off when nobody says");
        c.stop();
        c.answer();
        c.play(c.next);
        c.resolvedWith(c.none, c.none, "what never played is not remembered");
        c.stop();
    }

    // Off is believed unless the server says otherwise, and can be repeated.
    c.answer({ { QStringLiteral("silent"), true } });
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "a silent provider plays");
    f.player->selectSubtitle(1);
    c.asked(1, "a picture subtitle is asked for");
    c.settles("the picture subtitle ends unconfirmed");
    f.app->selectStreamingQuality(4'000'000, 720);
    c.resolvedWith(c.none, 3, "a quality change still asks for it");
    f.player->selectSubtitle(0);
    c.asked(1, "Off is asked for");
    c.settles("Off ends");
    require(f.player->selectedSubtitleIndex() == 0, "Off shows as chosen");
    c.stop();
    c.play(c.next);
    c.resolvedWith(c.none, -1, "and is remembered");
}

constexpr int kPicture = 1;
constexpr int kText = 2;

void writeText(Fixture& f)
{
    QFile text(f.directory.filePath(QStringLiteral("elsewhere/text.srt")));
    require(QDir().mkpath(QStringLiteral("elsewhere")) && text.open(QIODevice::WriteOnly)
            && text.write("1\n00:00:00,000 --> 00:02:00,000\nHello\n\n") > 0,
        "subtitle fixture writes");
}

// A subtitle in the picture leaves it only with the stream: whatever is
// chosen next would show on top of it.
void subtitlesAfterOneInThePicture(Fixture& f)
{
#ifdef Q_OS_WIN
    // The host takes a drive letter for another origin and drops the file.
    Q_UNUSED(f)
#else
    // Not in the film's folder, where mpv would find it by itself.
    writeText(f);
    for (const bool silent : { true, false }) {
        Converted c(f);
        c.answer({ { QStringLiteral("text"), true }, { QStringLiteral("silent"), silent } });
        c.play(c.episode);
        c.resolvedWith(c.none, c.none, "the film plays");
        waitUntil([&] { return f.player->subtitleTracks().size() == 3; }, "the subtitle file is listed");
        f.player->selectSubtitle(kPicture);
        c.asked(1, "a picture subtitle is asked for");
        c.settles("and settles");
        f.app->selectStreamingQuality(silent ? 3'000'000 : 5'000'000, 720);
        c.resolvedWith(silent ? c.none : QVariant(1), 3, "a quality change keeps it");
        require(f.player->selectedSubtitleIndex() == (silent ? -1 : kPicture), "it is ticked once it is confirmed");
        f.player->selectSubtitle(kText);
        c.resolvedWith(silent ? c.none : QVariant(1), 5, "a text subtitle first needs a stream without the drawn one");
        require(f.player->selectedSubtitleIndex() == kText, "and then shows");
        f.player->selectSubtitle(0);
        c.nothingResolves("Off hides a subtitle file at once");
        require(f.player->selectedSubtitleIndex() == 0, "and is ticked");
        f.player->selectSubtitle(kText);
        c.nothingResolves("which comes back at once");
        f.player->selectSubtitle(kPicture);
        c.asked(1, "the picture subtitle again");
        c.settles("settles again");
        f.player->selectSubtitle(0);
        c.resolvedWith(silent ? c.none : QVariant(1), -1, "Off needs a stream without it too");
        require(f.player->selectedSubtitleIndex() == 0, "and is ticked then");
    }
    // Nobody chose, and nobody says what the server drew by itself.
    Converted c(f);
    c.answer({ { QStringLiteral("text"), true }, { QStringLiteral("silent"), true } });
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "the film plays with what the server likes");
    waitUntil([&] { return f.player->subtitleTracks().size() == 3; }, "the subtitle file is listed");
    f.player->selectSubtitle(kText);
    c.resolvedWith(c.none, 5, "a text subtitle does not go over one the server may have drawn");
    require(f.player->selectedSubtitleIndex() == kText, "and shows");
#endif
}

// The original holds every track, so a choice there plays at once and nobody
// waits for it. A smaller stream on its way was asked for the tracks before.
void localChoicesDuringAQualityChange(Fixture& f)
{
    int bitrate = 2'000'000;
    const auto change = [&](bool silent, const char *what, const QVariant& audio, const QVariant& subtitle,
                            const std::function<void()>& choose) {
        Converted c(f);
        const bool text = subtitle == QVariant(5);
#ifdef Q_OS_WIN
        // The host takes a drive letter for another origin and drops the file.
        if (text)
            return;
#endif
        QVariantMap mode { { QStringLiteral("text"), text }, { QStringLiteral("silent"), silent },
            { QStringLiteral("original"), true }, { QStringLiteral("answer"), QStringLiteral("DirectPlay") } };
        c.answer(mode);
        c.play(c.episode);
        c.resolvedWith(c.none, c.none, "the original plays");
        waitUntil([&] { return f.player->audioTracks().size() == 3 && f.player->subtitleTracks().size() == 2 + text; },
            "the original lists every track");
        f.player->selectAudio(kEnglish);
        f.player->selectSubtitle(kPicture);
        c.nothingResolves("which play without asking");
        mode.remove(QStringLiteral("original"));
        mode.remove(QStringLiteral("answer"));
        c.answer(mode);
        c.hold(true);
        f.app->selectStreamingQuality(bitrate += 100'000, 720);
        c.asked(1, "a smaller stream is asked for");
        choose();
        require(!f.player->awaitedTracks().any(), "the choice plays at once");
        c.hold(false);
        c.resolvedWith(audio, subtitle, what);
        if (!silent)
            require(f.player->wantedStreams() == StreamChoice { audio.toInt(), subtitle.toInt() }, what);
        c.nothingResolves("and the stream that brings it is the last one");
    };
    writeText(f);
    for (const bool silent : { false, true }) {
        change(silent, "text chosen meanwhile is not laid over the old subtitle", 1, 5,
            [&] { f.player->selectSubtitle(kText); });
        change(silent, "Off chosen meanwhile stays off", 1, -1, [&] { f.player->selectSubtitle(0); });
        change(silent, "audio chosen meanwhile is kept", 2, 3, [&] { f.player->selectAudio(kFrench); });
    }
}

// mpv may have listed its tracks just before it hears of a choice. That list
// names the tracks of before, and a stream that breaks then is asked for anew
// with what the viewer chose.
void choicesAgainstAnOlderList(Fixture& f)
{
    Converted c(f);
    c.answer({ { QStringLiteral("original"), true }, { QStringLiteral("answer"), QStringLiteral("DirectPlay") } });
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "the original plays");
    waitUntil([&] { return f.player->audioTracks().size() == 3 && f.player->subtitleTracks().size() == 2; },
        "the original lists every track");
    f.player->selectAudio(kJapanese);
    f.player->selectSubtitle(kPicture);
    // Lets the list with these get here first. Without it the check is only easier to pass.
    QThread::msleep(100);
    f.player->selectAudio(kFrench);
    f.player->selectSubtitle(0);
    int lists = 0;
    const auto listing = QObject::connect(f.player.get(), &PlayerController::tracksChanged, f.app.get(), [&] {
        ++lists;
        require(f.player->selectedAudioIndex() == kFrench && f.player->selectedSubtitleIndex() == 0
                && f.player->wantedStreams() == StreamChoice { 2, -1 },
            "an older track list does not undo a choice");
    });
    waitUntil([&] { return lists > 0; }, "mpv lists its tracks");
    QObject::disconnect(listing);
    emit f.player->playbackInterrupted(c.episode, 20'000'000, true, std::nullopt, false);
    c.resolvedWith(2, -1, "a reconnect asks for the choice");
}

// The server refuses the tracks, and draws a subtitle into what it sends
// instead. Text goes over that no more than when the viewer presses it.
void fallbackAfterARefusal(Fixture& f)
{
#ifdef Q_OS_WIN
    Q_UNUSED(f)
#else
    writeText(f);
    for (const bool reconnect : { false, true }) {
        for (const bool textRefused : { false, true }) {
            Converted c(f);
            c.answer({ { QStringLiteral("text"), true } });
            c.play(c.episode);
            c.resolvedWith(c.none, c.none, "the film plays");
            waitUntil([&] { return f.player->subtitleTracks().size() == 3; }, "the subtitle file is listed");
            f.player->selectAudio(kFrench);
            c.resolvedWith(2, -1, "French is chosen");
            waitUntil([&] { return f.player->subtitleTracks().size() == 3; }, "the subtitle file is listed again");
            f.player->selectSubtitle(kText);
            c.nothingResolves("the text shows at once");
            c.answer({ { QStringLiteral("text"), true }, { QStringLiteral("draws"), true },
                { QStringLiteral("refuse"), textRefused ? QVariantList { 2, 5 } : QVariantList { 2 } } });
            if (reconnect) {
                emit f.player->playbackInterrupted(c.episode, 20'000'000, true, std::nullopt, false);
            } else {
                c.stop();
                c.play(c.next);
            }
            c.resolvedWith(
                1, 5, "after the refusal and a stream without a choice, the text asks for one of its own", 3);
            require(f.player->selectedAudioIndex() == kEnglish
                    && f.player->selectedSubtitleIndex() == (textRefused ? kPicture : kText),
                "one subtitle shows: the text, or the drawn one when the text is refused too");
            c.nothingResolves("and that was the last request");
        }
    }
#endif
}

// A server that lists no streams and draws a subtitle whatever it is asked.
void discoveryEnds(Fixture& f)
{
    Converted c(f);
    f.database.saveSeriesTrackPreference(
        { f.first, f.hub->scoped(f.first, QStringLiteral("series")) }, TrackKind::Subtitle, SeriesTrackPreference {});
    c.answer({ { QStringLiteral("bare"), true }, { QStringLiteral("unlisted"), true },
        { QStringLiteral("unnamed"), true }, { QStringLiteral("draws"), QStringLiteral("always") } });
    c.play(c.episode);
    c.asked(2, "Off is asked for once more");
    // Without streams it passes for a video, which this test cannot show.
    waitUntil([&] { return !f.app->playProblem().isEmpty() && !f.app->property("busy").toBool(); },
        "and then the answer goes to the player");
    c.noMoreRequests("without a third request");
}

void newerSeekWins(Fixture& f)
{
    Converted c(f);
    c.answer({ { QStringLiteral("fromPosition"), true } });
    f.app->playItemIdFrom(c.episode, 300'000'000, 1'000'000'000);
    c.settles("the stream starts at thirty seconds");
    f.player->setPaused(true);
    waitUntil([&] { return f.player->paused() && f.player->sampledPositionSeconds().value_or(0) >= 29; },
        "paused in the stream");
    c.catchUp();
    c.hold(true);
    f.player->seek(10);
    c.asked(1, "going back needs a new stream");
    f.player->seek(45);
    waitUntil([&] { return std::abs(f.player->sampledPositionSeconds().value_or(0) - 45) < 0.5; },
        "the later seek lands inside the old stream");
    require(!f.app->property("busy").toBool(), "the accepted seek ends the wait before the old reply");
    c.hold(false);
    waitUntil([&] { return !Access::awaitingReply(*f.app); }, "the earlier stream reply comes back");
    c.settles("the player settles");
    require(f.player->positionSeconds() > 44, "the newer seek stands");
}

// The film runs on while the server answers.
void positionAtTheHandover(Fixture& f)
{
    for (const bool fromPosition : { false, true }) {
        Converted c(f);
        c.answer({ { QStringLiteral("fromPosition"), fromPosition } });
        c.play(c.episode);
        c.resolvedWith(c.none, c.none, "the film plays");
        c.hold(true);
        const double before = f.player->positionSeconds();
        f.player->selectAudio(kFrench);
        c.asked(1, "French is asked for");
        waitUntil([&] { return f.player->positionSeconds() > before + 1.0; }, "the film runs on");
        // Both streams run on with the clock, so each is read at the change:
        // the old one as the app has its answer, before it saves the progress.
        std::optional<double> left;
        std::optional<double> entered;
        QElapsedTimer since;
        const auto leaving = QObject::connect(f.app.get(), &AppController::busyChanged, f.app.get(), [&] {
            if (left)
                return;
            left = f.player->positionSeconds();
            since.start();
        });
        const auto entering
            = QObject::connect(f.player.get(), &PlayerController::playbackStateChanged, f.app.get(), [&] {
                  if (left && !entered && !f.player->fileLoaded())
                      entered = f.player->positionSeconds();
              });
        c.hold(false);
        c.settles("French plays");
        QObject::disconnect(leaving);
        QObject::disconnect(entering);
        require(f.player->selectedAudioIndex() == kFrench && left && entered, "in a stream of its own");
        const double after = f.player->positionSeconds();
        const double ran = since.elapsed() / 1000.0;
        const bool goesOn = std::abs(*entered - *left) <= 0.5 && after >= *left - 0.5 && after <= *left + 0.5 + ran;
        if (!goesOn)
            std::cerr << "handover at " << *left << ", went on at " << *entered << ", " << ran << " s later at "
                      << after << "\n";
        require(goesOn, "the new stream goes on where the film is");
    }
}

// A quality that fails is not the fault of a track chosen meanwhile.
void choicesWhileSomethingFails(Fixture& f)
{
    constexpr int kGood = 6'000'000;
    constexpr int kBad = 1'500'000;
    for (const bool paused : { false, true })
        for (const char *problem : { "badQuality", "brokenQuality" }) {
            Converted c(f);
            f.app->selectStreamingQuality(kGood, 1080);
            c.answer({ { QLatin1String(problem), kBad } });
            c.play(c.episode);
            c.resolvedWith(c.none, c.none, "English plays");
            if (paused) {
                f.player->setPaused(true);
                waitUntil([&] { return f.player->paused(); }, "the viewer pauses before changing quality");
            }
            c.hold(true);
            f.app->selectStreamingQuality(kBad, 480);
            c.asked(1, "another quality is asked for");
            f.player->selectAudio(kFrench);
            c.hold(false);
            const QVariantMap last
                = c.resolvedWith(2, -1, "the choice is asked for with that quality, then with the one before", 2);
            require(last.value(QStringLiteral("bitrate")).toInt() == kGood, "the quality is restored");
            require(f.player->paused() == paused, "the restored quality keeps the pause state");
            require(f.player->selectedAudioIndex() == kFrench && !f.player->awaitedTracks().any()
                    && f.app->playbackRetryMessage().isEmpty(),
                "and the chosen audio plays");
        }

    // Try again repeats what was asked for, a choice from another device
    // included: in the dialog of a press, and in the player after any other start.
    for (const bool pressed : { true, false }) {
        Converted c(f);
        const auto failed
            = [&] { return pressed ? !f.app->playProblem().isEmpty() : !f.app->playbackRetryMessage().isEmpty(); };
        const auto tryAgain = [&] { pressed ? f.app->retryPlay() : f.app->retryPlayback(); };
        const auto start = [&](qint64 position) {
            if (pressed)
                return f.app->playItemIdFrom(c.episode, position, 0);
            Access::remote(*f.app, f.first,
                { { QStringLiteral("command"), QStringLiteral("play") },
                    { QStringLiteral("itemIds"), QStringList { QStringLiteral("episode") } },
                    { QStringLiteral("positionTicks"), position } });
        };
        c.hold(true);
        start(200'000'000);
        c.asked(1, "a film is asked for");
        Access::remote(*f.app, f.first,
            { { QStringLiteral("command"), QStringLiteral("audioTrack") }, { QStringLiteral("index"), 4 } });
        f.configure(f.first, "failResolves", { { QStringLiteral("failing"), true } });
        c.hold(false);
        c.asked(1, "and again with the audio chosen meanwhile");
        waitUntil(failed, "a film that does not start offers Try again");
        f.configure(f.first, "failResolves", { { QStringLiteral("failing"), false } });
        c.catchUp();
        tryAgain();
        // The dialog also carries the tracks this film last played with.
        const QVariantMap again
            = c.resolvedWith(4, pressed ? QVariant(-1) : c.none, "Try again asks for the chosen audio");
        require(again.value(QStringLiteral("positionTicks")).toString() == QStringLiteral("200000000")
                && f.player->selectedAudioIndex() == kJapanese,
            "at the position it was to start from");
        c.stop();
        if (pressed)
            continue;

        // The same film again: what it played last time is not this start's.
        f.database.saveSeriesTrackPreference(
            { f.first, f.hub->scoped(f.first, QStringLiteral("series")) }, TrackKind::Audio, {});
        f.configure(f.first, "failResolves", { { QStringLiteral("failing"), true } });
        start(0);
        waitUntil(failed, "a second play fails to start");
        f.configure(f.first, "failResolves", { { QStringLiteral("failing"), false } });
        c.catchUp();
        tryAgain();
        c.resolvedWith(c.none, c.none, "Try again starts it as a first play would");
    }
}

void automaticSound(Fixture& f)
{
    f.useOwnMpvConfig(false);
    SubtitlePreferences preferences;
    preferences.audioMode = QStringLiteral("Smart");
    preferences.audioLanguage = QStringLiteral("eng");
    f.player->setSubtitlePreferences(preferences);
    {
        Converted c(f);
        c.answer({ { "extra", "Director's commentary" } });
        c.play(c.episode);
        c.resolvedWith(2, c.none, "the only English track is commentary, so the original plays");
        require(f.player->selectedAudioIndex() == kFrench, "the ordinary audio is ticked");
        f.app->selectStreamingQuality(2'800'000, 720);
        c.resolvedWith(2, -1, "reopening the stream keeps the ordinary audio");
        c.stop();
        preferences.audioLanguage = QStringLiteral("jpn");
        f.player->setSubtitlePreferences(preferences);
        c.answer({ { "bare", true }, { "unlisted", true } });
        c.play(c.next);
        c.resolvedWith(4, c.none, "a converted stream can reveal a preferred dub", 2);
    }
    f.player->setSubtitlePreferences({});
    f.useOwnMpvConfig(true);
}

// The film marks a subtitle to come on by itself. In a converted stream only
// the server can show it: it is asked, but nobody chose anything to remember.
void markedSubtitles(Fixture& f)
{
    f.useOwnMpvConfig(false);
    const auto marks
        = [](const char *mark) { return QVariantMap { { QStringLiteral("marks"), QLatin1String(mark) } }; };
    {
        Converted c(f);
        c.play(c.next);
        c.resolvedWith(c.none, c.none, "without a mark no subtitle is asked for");
        c.stop();
        c.answer(marks("default"));
        c.play(c.episode);
        c.resolvedWith(c.none, 3, "a subtitle marked default comes with the first request");
        require(f.player->selectedSubtitleIndex() == kPicture, "and is ticked");
        f.app->selectStreamingQuality(2'500'000, 720);
        c.resolvedWith(1, 3, "another quality keeps it");
        c.stop();
        c.answer();
        c.play(c.next);
        c.resolvedWith(c.none, c.none, "an episode without a mark is not asked for one: nothing was remembered");
        require(f.player->selectedSubtitleIndex() == 0, "and shows none");
        c.stop();

        c.answer(marks("default"));
        c.play(c.episode);
        c.resolvedWith(c.none, 3, "the mark counts again");
        f.player->selectSubtitle(0);
        c.resolvedWith(1, -1, "Off is a choice");
        c.stop();
        c.play(c.next);
        c.resolvedWith(c.none, -1, "which is remembered and wins over the mark");
    }
    // Which forced subtitle helps depends on the sound, which the answer names.
    SubtitlePreferences forced;
    forced.mode = QStringLiteral("OnlyForced");
    f.player->setSubtitlePreferences(forced);
    {
        Converted c(f);
        c.answer(marks("forced"));
        c.play(c.episode);
        c.resolvedWith(c.none, 3, "a forced subtitle in the language of the sound is asked for", 2);
        require(f.player->selectedSubtitleIndex() == kPicture, "and is ticked");
        c.stop();
        f.player->setSubtitlePreferences({});
        c.answer();
        c.play(c.next);
        c.resolvedWith(c.none, c.none, "and not remembered");
        c.stop();

        // A server that refuses it is asked once, and says so once.
        c.said.clear();
        c.answer({ { QStringLiteral("marks"), QStringLiteral("default") },
            { QStringLiteral("refuse"), QVariantList { 3 } } });
        c.play(c.episode);
        c.resolvedWith(c.none, c.none, "without the subtitle the film still plays", 2);
        require(c.said.size() == 1, "and the viewer is told once");
    }
    f.useOwnMpvConfig(true);
}

// Another device may choose before the film has loaded.
void remoteChoiceBeforeLoading(Fixture& f)
{
    Converted c(f);
    const auto remote = [&](const char *name, int index) {
        Access::remote(*f.app, f.first,
            { { QStringLiteral("command"), QLatin1String(name) }, { QStringLiteral("index"), index } });
    };
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "the film plays");
    f.player->selectAudio(kFrench);
    c.resolvedWith(2, -1, "French is remembered");
    c.hold(true);
    c.play(c.next);
    c.asked(1, "the next episode is asked for");
    remote("audioTrack", 1);
    remote("audioTrack", 4);
    remote("subtitleTrack", 3);
    c.hold(false);
    c.resolvedWith(4, 3, "the last choices made while the server answered are asked for");
    require(f.app->playingItemId() == c.next && f.player->selectedAudioIndex() == kJapanese
            && f.player->selectedSubtitleIndex() == 1,
        "and play in the film they were made for");
    c.stop();

    // Queued as the film opens, so ahead of anything mpv can say about it.
    bool loading = false;
    const auto opening = QObject::connect(f.player.get(), &PlayerController::sessionActiveChanged, f.app.get(), [&] {
        QMetaObject::invokeMethod(
            f.app.get(),
            [&] {
                loading = f.player->playbackItemId() == c.episode && !f.player->fileLoaded();
                remote("audioTrack", 2);
            },
            Qt::QueuedConnection);
    });
    c.play(c.episode);
    c.asked(1, "remembered tracks are asked for");
    c.resolvedWith(2, 3, "a choice made while the film loads is not lost");
    QObject::disconnect(opening);
    require(loading, "the film was open and had not loaded");
    require(f.player->selectedAudioIndex() == kFrench, "and plays");
}

// Count host operations from a row. The film's credits lookup is independent
// of version selection, and already happened when the page supplied the cast.
void startRequests(Fixture& f)
{
    Converted c(f);
    auto *provider = static_cast<PortableProvider *>(f.hub->source(f.first));
    const auto flags = provider->capabilities();
    const auto stats = [&] { return QCoro::waitFor(f.hub->call(f.first, "stats")); };
    const auto play = [&](const QString& type, bool listed, bool credits, int details) {
        MovieItem row;
        row.id = f.hub->scoped(f.first, type == "Episode" ? "episode" : "a");
        row.itemType = type;
        row.title = type;
        if (credits)
            row.people.append(PersonItem {});
        if (listed) {
            MediaSourceInfo file;
            file.id = "file";
            row.mediaSources.append(file);
        }
        MovieGridModel model { nullptr };
        model.setMovies({ row });
        const auto before = stats();
        f.opens([&] { f.app->playFromModel(&model, 0, false); }, "play a row");
        const auto after = stats();
        require(after.value("detailCount").toInt() - before.value("detailCount").toInt() == details
                && after.value("log").toList().size() == before.value("log").toList().size() + 1,
            "one resolve and only the expected details request");
        c.stop();
    };
    play("Movie", false, false, 1);
    play("Episode", false, false, 0);
    provider->setCapabilities(flags | Provider::StreamQuality);
    play("Movie", false, false, 1);
    for (const int count : { 0, 1, 2 }) {
        QVariantMap mode { { "movieRow", true } };
        if (count)
            mode.insert("count", count);
        c.answer(mode);
        const auto movies = QCoro::waitFor(f.hub->fetchItemsByIds({ f.hub->scoped(f.first, "a") }));
        require(movies.size() == 1 && movies.front().mediaSources.isEmpty(), "a list row omits the files");
        require(f.hub->needsVersionDetails(movies.front()) == (count > 1),
            "only a known choice of files can delay playback");
        MovieGridModel model { nullptr };
        model.setMovies(movies);
        for (bool hold : { false, true }) {
            const auto before = stats();
            f.configure(f.first, "holdDetails", { { "holding", hold } });
            f.opens([&] { f.app->playFromModel(&model, 0, false); }, "the film opens even with details held");
            const auto after = stats();
            require(after.value("detailCount").toInt() == before.value("detailCount").toInt() + 1,
                "the film asks once for details, including credits");
            const auto log = after.value("log").toList();
            require(log.size() == before.value("log").toList().size() + 1
                    && log.last().toMap().value("variantId").toString().isEmpty() == (hold || count < 2),
                "only timely details for a known multi-file row name a file");
            f.configure(f.first, "holdDetails", { { "holding", false } });
            c.settles("late film details leave the stream alone");
            require(f.resolves(f.first).size() == log.size(), "late film details do not trigger a second resolve");
            c.stop();
        }
    }
    c.answer();
    play("Movie", true, true, 0);
    play("Episode", true, false, 0);
    play("Audio", false, false, 0);
    play("Trailer", false, false, 0);
    provider->setCapabilities(flags);
}

void fileChoices(Fixture& f)
{
    Converted c(f);
    for (const int count : { 0, 2 }) {
        c.answer({ { "unlisted", true }, { "bare", true }, { "count", count } });
        c.play(c.episode);
        c.settles("an episode with no listed files plays");
        f.configure(f.first, "holdDetails", { { "holding", true } });
        const auto before = f.resolves(f.first).size();
        f.opens([&] { f.app->playQueueNext(); }, "a queued episode starts even with details held");
        const auto held = QCoro::waitFor(f.hub->call(f.first, "holdDetails", { { "holding", true } }));
        require(held.value("held").toInt() == (count > 1 ? 1 : 0), "only a known multi-file episode gets a lookup");
        f.configure(f.first, "holdDetails", { { "holding", false } });
        c.settles("a late details reply leaves playback alone");
        const auto log = f.resolves(f.first);
        require(log.size() == before + 1 && log.last().toMap().value("variantId").toString().isEmpty(),
            "the server's default file plays once");
        c.stop();
    }
    auto& origin = f.origin;
    QByteArray status;
    const auto listener = QObject::connect(&origin, &QTcpServer::newConnection, &origin, [&] {
        auto *socket = origin.nextPendingConnection();
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, status] {
            socket->readAll();
            socket->write("HTTP/1.1 " + status + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            socket->disconnectFromHost();
        });
    });
    for (const auto code : { "404 Not Found", "410 Gone" }) {
        status = code;
        const auto before = f.resolves(f.first).size();
        c.answer(
            { { "versions", true }, { "gone", QStringLiteral("http://127.0.0.1:%1/gone").arg(origin.serverPort()) } });
        f.opens([&] { c.play(c.episode); }, "a missing HTTP file falls through");
        const auto log = f.resolves(f.first);
        require(
            log.size() == before + 2 && log.last().toMap().value("variantId") == "small-episode", "one open per file");
        c.stop();
    }
    QObject::disconnect(listener);
    for (const auto code : { "http_403", "http_401", "network_error" }) {
        const auto before = f.resolves(f.first).size();
        c.answer({ { "versions", true }, { "missing", true }, { "missingCode", code } });
        c.play(c.episode);
        waitUntil([&] { return !f.app->property("busy").toBool() && f.resolves(f.first).size() > before; },
            "account failure settles");
        require(
            f.resolves(f.first).size() == before + 1 && !f.player->sessionActive(), "account failure stops at once");
        c.stop();
    }
    for (const auto code :
        { "selected_variant_unavailable", "selected_variant_unplayable", "multipart_playback_unsupported" }) {
        const auto before = f.resolves(f.first).size();
        c.answer({ { "versions", true }, { "missing", true }, { "missingCode", code } });
        f.opens([&] { c.play(c.episode); }, "a missing first file falls through to the other version");
        auto log = f.resolves(f.first);
        require(log.size() == before + 2 && log.last().toMap().value("variantId") == "small-episode",
            "a missing file is tried only once");
        c.stop();
    }
    f.hub->setVideoCodecs({ QStringLiteral("h264") }, true);
    c.answer({ { "versions", true }, { "otherCut", true } });
    f.opens([&] { c.play(c.episode); }, "a different cut stays out of automatic selection");
    require(f.resolves(f.first).last().toMap().value("variantId") == "large-episode", "the first length stays");
    c.settles("the other cut can be chosen");
    f.opens([&] { f.app->selectVersion(c.episode, "small-episode", true, false); }, "choose the longer file");
    c.settles("longer file plays");
    require(!f.player->creditsStartSeconds(), "item markers stay out of the longer cut");
    f.opens([&] { f.player->selectAudio(kJapanese); }, "Japanese audio loads");
    c.settles("Japanese audio is remembered");
    require(f.player->selectedAudioIndex() == kJapanese, "Japanese audio plays");
    c.stop();
    c.answer({ { "versions", true }, { "otherCut", true }, { "scopedMarks", true }, { "refuse", QVariantList { 4 } } });
    const auto requests = f.resolves(f.first).size();
    f.opens([&] { f.app->playItemIdFrom(c.episode, 300'000'000, 1'000'000'000); }, "resume without the refused track");
    const auto resumed = f.resolves(f.first);
    require(resumed.size() == requests + 2, "a refused track is retried once");
    require(resumed.at(requests).toMap().value("audio") == 4 && !resumed.last().toMap().value("audio").isValid(),
        "leave out the refused remembered track");
    require(resumed.last().toMap().value("variantId") == "small-episode"
            && resumed.last().toMap().value("positionTicks") == "300000000",
        "the longer cut retains its place");
    require(f.player->creditsStartSeconds() == 80, "this file's own markers are usable");
    c.settles("can return to automatic");
    f.opens([&] { f.app->selectVersion(c.episode, {}, true, false); }, "reset the longer cut");
    c.stop();
    c.answer({ { "versions", true } });
    f.opens([&] { c.play(c.episode); }, "the supported version plays");
    require(f.resolves(f.first).last().toMap().value("variantId") == "small-episode", "avoid the unsupported codec");
    c.settles("the version picker is ready");
    f.opens([&] { f.app->selectVersion(c.episode, "large-episode", true, false); }, "the selected file plays");
    c.stop();
    f.opens([&] { c.play(c.next); }, "the next episode uses the same edition");
    require(f.resolves(f.first).last().toMap().value("variantId") == "large-episode2", "the series remembers UHD");
    c.settles("the next version picker is ready");
    f.opens([&] { f.app->selectVersion(c.next, {}, true, false); }, "Automatic returns to the supported version");
    require(f.resolves(f.first).last().toMap().value("variantId") == "small-episode2", "Automatic resets the pick");
    c.stop();
    f.hub->setVideoCodecs({}, false);
}

// What becomes of a choice when the place, the tracks or the file list come from elsewhere.
void keptChoices(Fixture& f)
{
    Converted c(f);
    const auto last = [&] { return f.resolves(f.first).last().toMap(); };
    c.answer({ { "versions", true }, { "otherCut", true } });
    f.opens([&] { c.play(c.episode); }, "the first file plays");
    c.settles("the longer one can be chosen");
    f.opens([&] { f.app->selectVersion(c.episode, "small-episode", true, false); }, "choose the longer file");
    c.stop();
    f.opens([&] { f.app->playItemIdFrom(c.next, 300'000'000, 1'000'000'000); }, "the next episode resumes");
    require(last().value("variantId") == "small-episode2" && last().value("positionTicks") == "300000000",
        "an episode that follows the series choice keeps its place");
    c.settles("Japanese can be chosen");
    f.opens([&] { f.player->selectAudio(kJapanese); }, "Japanese audio loads");
    c.settles("Japanese is remembered");
    c.stop();

    c.answer({ { "versions", true }, { "otherCut", true }, { "refuse", QVariantList { 4 } }, { "code", "http_403" } });
    auto before = f.resolves(f.first).size();
    f.opens([&] { c.play(c.next); }, "a forbidden track does not stop the episode");
    const auto log = f.resolves(f.first);
    require(log.size() == before + 2 && log.at(before).toMap().value("audio") == 4 && !last().value("audio").isValid()
            && last().value("variantId") == "small-episode2",
        "the same file plays without it");
    c.settles("can return to automatic");
    f.opens([&] { f.app->selectVersion(c.next, {}, true, false); }, "forget the series choice");
    c.stop();

    // A film started from a row that does not list its files.
    auto *provider = static_cast<PortableProvider *>(f.hub->source(f.first));
    const auto flags = provider->capabilities();
    provider->setCapabilities(flags | Provider::StreamQuality);
    c.answer({ { "versions", true }, { "movieRow", true } });
    const auto film = f.hub->scoped(f.first, "a");
    MovieGridModel model { nullptr };
    model.setMovies(QCoro::waitFor(f.hub->fetchItemsByIds({ film })));
    const auto play = [&](const char *what) { f.opens([&] { f.app->playFromModel(&model, 0, false); }, what); };
    const auto rows = [&] { return f.app->versionRows(film, true); };
    const auto holdDetails = [&](bool holding) { f.configure(f.first, "holdDetails", { { "holding", holding } }); };
    int menus = 0;
    const auto changed
        = QObject::connect(f.app.get(), &AppController::playbackSourcesChanged, [&] { menus = int(rows().size()); });
    c.said.clear();
    holdDetails(true);
    play("the film plays before its details");
    c.settles("the film runs");
    require(rows().isEmpty() && last().value("variantId").toString().isEmpty(), "the server chose the file");
    before = f.resolves(f.first).size();
    holdDetails(false);
    waitUntil([&] { return menus == 3; }, "the details bring the version menu");
    require(rows().at(1).toMap().value("playing").toBool() && f.resolves(f.first).size() == before && c.said.isEmpty(),
        "and leave the film alone");
    f.opens([&] { f.app->selectVersion(film, "small-a", true, false); }, "choose the other file");
    c.stop();

    play("the choice counts from the row too");
    require(last().value("variantId") == "small-a" && c.said.isEmpty(), "the details came in time");
    c.stop();
    holdDetails(true);
    play("the server's file plays when they do not");
    require(last().value("variantId").toString().isEmpty() && c.said.size() == 1, "and the viewer is told once");
    c.settles("the server's file runs");
    holdDetails(false);
    waitUntil([&] { return menus == 3; }, "late details still bring the menu");
    require(rows().at(1).toMap().value("playing").toBool() && rows().at(2).toMap().value("selected").toBool(),
        "it shows the running file and the choice");
    f.opens([&] { f.app->selectStreamingQuality(8'000'000, 0); }, "another quality");
    require(last().value("variantId") == "large-a", "stays on the running file");
    c.settles("the choice can be taken up");
    f.opens([&] { f.app->selectVersion(film, "small-a", true, false); }, "take the chosen file");
    require(last().value("variantId") == "small-a", "the choice still stands");
    c.settles("back to automatic");
    f.opens([&] { f.app->selectVersion(film, {}, true, false); }, "forget the film's choice");
    c.stop();
    QObject::disconnect(changed);
    provider->setCapabilities(flags);
}

// A place in the last part of the longer cut lies behind the end of the shorter
// one, whose length the rows give. It counts until the file that plays is known.
void placesInTheLongerCut(Fixture& f)
{
    constexpr qint64 place = 1'100'000'000;
    const QString beyond = QString::number(place);
    Converted c(f);
    const QVariantMap files { { "versions", true }, { "otherCut", true } };
    const QVariantMap bareRow { { "versions", true }, { "otherCut", true }, { "movieRow", true } };
    const auto film = f.hub->scoped(f.first, "a");
    const auto last = [&] { return f.resolves(f.first).last().toMap(); };
    const auto resumes = [&](const QString& file, const char *what) {
        if (last().value("variantId") != file || last().value("positionTicks") != beyond)
            std::cerr << "asked for " << last().value("variantId").toString().toStdString() << " at "
                      << last().value("positionTicks").toString().toStdString() << "\n";
        require(last().value("variantId") == file && last().value("positionTicks") == beyond, what);
    };
    c.answer(files);
    f.opens([&] { c.play(film); }, "the shorter cut plays");
    c.settles("the longer one can be chosen");
    f.opens([&] { f.app->selectVersion(film, "small-a", true, false); }, "choose the longer cut");
    c.stop();

    auto *home = f.app->home()->resumeItems();
    for (const auto& row : { bareRow, files }) {
        c.answer(row);
        MovieGridModel model { nullptr };
        std::vector<MovieItem> items { row.contains("movieRow")
                ? QCoro::waitFor(f.hub->fetchItemsByIds({ film })).front()
                : QCoro::waitFor(f.hub->fetchItemDetails(film)) };
        items.front().resumeTicks = place;
        model.setMovies(items);
        f.opens([&] { f.app->playFromModel(&model, 0, false); }, "the film goes on from a row");
        resumes("small-a", "a row keeps the place in the longer cut");
        c.stop();
        // What Stop leaves behind, for Home and the queue.
        f.app->itemState()->recordPlaybackStopped(items.front(), film, place, false, {}, 0);
        require(home->rowCount() > 0 && home->movieAt(0).id == film && home->movieAt(0).resumeTicks == place,
            "the film stays in Continue watching");
        f.opens([&] { f.app->playFromModel(home, 0, false); }, "the film goes on from Home");
        resumes("small-a", "Home keeps the place in the longer cut");
        c.stop();
        f.app->itemState()->recordPlaybackStopped(items.front(), film, place, false, {}, 0);
        f.opens([&] { f.app->playFromModel(f.app->playQueue(), 0, false); }, "the film goes on from the queue");
        resumes("small-a", "the queue keeps the place after a stop");
        c.stop();
    }
    c.answer(files);
    f.opens([&] { f.app->playItemIdFrom(film, place, 1'000'000'000); }, "the film goes on from its page");
    resumes("small-a", "the page keeps it too");
    c.stop();

    {
        c.answer(bareRow);
        auto items = QCoro::waitFor(f.hub->fetchItemsByIds({ film }));
        items.front().resumeTicks = place;
        MovieGridModel model { nullptr };
        model.setMovies(items);
        RemoteTargetsController remote(f.hub.get(), f.registry.get(), nullptr);
        remote.setForeground(true);
        remote.setChooserVisible(true);
        waitUntil([&] { return remote.targets().size() > 1 && !remote.busy(); }, "the remote targets are listed");
        remote.setChooserVisible(false);
        remote.selectTarget(f.hub->scoped(f.first, "tv"));
        waitUntil([&] { return !remote.busy() && !remote.selectedTargetId().isEmpty(); }, "the device connects");
        f.app->attachRemoteTargets(&remote);
        f.app->playFromModel(&model, 0, false);
        waitUntil([&] { return !remote.commandBusy(); }, "the other device answers");
        require(QCoro::waitFor(f.hub->call(f.first, "transfer")).value("positionTicks").toString() == beyond,
            "another device is told the place as it is");
        f.app->attachRemoteTargets(nullptr);
        remote.selectTarget({});
    }

    // Without a choice the shorter cut plays, and ends before that place.
    c.answer(files);
    f.opens([&] { c.play(film); }, "the film plays again");
    c.settles("automatic can be chosen");
    f.opens([&] { f.app->selectVersion(film, {}, true, false); }, "back to automatic");
    c.stop();
    for (const auto& row : { bareRow, files }) {
        c.answer(row);
        std::vector<MovieItem> items { row.contains("movieRow")
                ? QCoro::waitFor(f.hub->fetchItemsByIds({ film })).front()
                : QCoro::waitFor(f.hub->fetchItemDetails(film)) };
        items.front().resumeTicks = place;
        MovieGridModel model { nullptr };
        model.setMovies(items);
        f.opens([&] { f.app->playFromModel(&model, 0, false); }, "the shorter cut plays from a row");
        require(last().value("positionTicks") == "0", "from the start, as it has no such place");
        c.stop();
    }

    // The next episode follows the choice made for its series.
    f.opens([&] { c.play(c.episode); }, "an episode plays");
    c.settles("its longer cut can be chosen");
    f.opens([&] { f.app->selectVersion(c.episode, "small-episode", true, false); }, "an episode's longer cut plays");
    c.stop();
    for (const bool listed : { true, false }) {
        auto mode = files;
        mode.insert("unlisted", !listed);
        c.answer(mode);
        auto items = QCoro::waitFor(f.hub->fetchItemsByIds({ c.next }));
        items.front().resumeTicks = place;
        MovieGridModel model { nullptr };
        model.setMovies(items);
        f.app->itemState()->recordPlaybackStopped(items.front(), c.next, place, false, {}, 0);
        f.opens([&] { f.app->playFromModel(&model, 0, false); }, "the next episode goes on");
        resumes("small-episode2", "a series choice keeps the place");
        c.stop();
        f.app->itemState()->recordPlaybackStopped(f.app->playQueue()->currentItem(), c.next, place, false, {}, 0);
        const int row = f.app->playQueue()->currentIndex();
        f.opens([&] { f.app->playFromModel(f.app->playQueue(), row, false); }, "the queue goes on after a stop");
        resumes("small-episode2", "and so does the queue");
        c.stop();
    }
}

// Converts silence for whoever asks, and has nothing left of a conversion that
// it ended.
class Conversions {
public:
    explicit Conversions(QTcpServer& origin)
    {
        // A phone connects ahead of a play, also while nobody listens here. One such
        // connection left waiting would get every later request the wrong socket.
        while (auto *stale = origin.nextPendingConnection()) {
            stale->abort();
            stale->deleteLater();
        }
        QObject::connect(&origin, &QTcpServer::newConnection, &m_context, [this, &origin] {
            auto *socket = origin.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, &m_context, [this, socket] {
                if (!socket->peek(socket->bytesAvailable()).contains("\r\n\r\n"))
                    return;
                const QByteArray path = socket->readAll().split(' ').value(1);
                ++requests;
                // What the player learns from three missing pieces must do.
                if (!gone && refused == 3 && conversionOf(path) <= m_ended)
                    return;
                const QByteArray body = answer(path);
                socket->write((body.isEmpty() ? "HTTP/1.1 404 Not Found" : "HTTP/1.1 200 OK")
                    + QByteArrayLiteral("\r\nContent-Length: ") + QByteArray::number(body.size())
                    + "\r\nConnection: close\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });
    }
    void end()
    {
        m_ended = m_latest;
        refused = 0;
    }
    int requests = 0;
    bool gone = false;
    int refused = 0;

private:
    // "/3.m3u8" is the third conversion and "/3/17.ts" a piece of it.
    static int conversionOf(const QByteArray& path)
    {
        return path.mid(1).split('.').first().split('/').first().toInt();
    }
    QByteArray answer(const QByteArray& path)
    {
        constexpr int kPacket = 188;
        constexpr int kFrames = 36;
        constexpr double kSeconds = kFrames * 1024 / 7350.0;
        const int conversion = conversionOf(path);
        m_latest = std::max(m_latest, conversion);
        if (gone || conversion <= m_ended) {
            ++refused;
            return {};
        }
        if (path.endsWith(".m3u8")) {
            QByteArray list = "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:6\n#EXT-X-PLAYLIST-TYPE:VOD\n";
            for (int piece = 0; piece < 20; ++piece)
                list += "#EXTINF:" + QByteArray::number(kSeconds, 'f', 6) + ",\n" + QByteArray::number(conversion) + '/'
                    + QByteArray::number(piece) + ".ts\n";
            return list + "#EXT-X-ENDLIST\n";
        }
        const int piece = path.split('/').last().split('.').first().toInt();
        const auto ticks = quint64(piece * kSeconds * 90000);
        // One MPEG-TS packet each for the program list, the program and three
        // for its sound, which is the same silent AAC frame over and over.
        QByteArray sound = QByteArray::fromHex("000001c00000808005");
        for (const quint64 bits :
            { 0x21 | ((ticks >> 29) & 14), ticks >> 22, (ticks >> 14) | 1, ticks >> 7, (ticks << 1) | 1 })
            sound += char(bits);
        sound += QByteArray::fromHex("fff17040017ffc01182007").repeated(kFrames);
        QByteArray body
            = QByteArray::fromHex("474000100000b00d0001c100000001f0002ab104b2").leftJustified(kPacket, '\xff')
            + QByteArray::fromHex("475000100002b0120001c10000e100f0000fe100f000b69bc0d9")
                  .leftJustified(kPacket, '\xff');
        for (qsizetype at = 0; at < sound.size(); at += kPacket - 4) {
            const QByteArray part = sound.mid(at, kPacket - 4);
            const qsizetype space = kPacket - 4 - part.size();
            body += QByteArray::fromHex(at == 0 ? "474100" : "470100") + char(space ? 0x30 : 0x10);
            if (space)
                body += QByteArray(1, char(space - 1)) + QByteArray(1, '\0').leftJustified(space - 1, '\xff', true);
            body += part;
        }
        return body;
    }

    QObject m_context;
    int m_latest = 0;
    int m_ended = 0;
};

// Another quality or track is a new stream, but no new pause: what was watched
// elsewhere since stays the newer place.
void changedWhilePaused(Fixture& f)
{
    Conversions server(f.origin);
    const QVariantMap streams { { "stream", QStringLiteral("http://127.0.0.1:%1/").arg(f.origin.serverPort()) } };
    const auto reports = [&] {
        return QCoro::waitFor(f.hub->call(f.first, QStringLiteral("stats"))).value(QStringLiteral("reports")).toList();
    };
    qint64 bitrate = 5'000'000;
    for (const QString change : { "converted", "direct", "version", "missing" }) {
        const bool converted = change == "converted";
        const bool versions = change == "version" || change == "missing";
        for (const bool closed : { true, false }) {
            Converted c(f);
            const auto usual
                = converted ? streams : QVariantMap { { "answer", "DirectPlay" }, { "versions", versions } };
            c.answer(usual);
            f.app->playItemIdFrom(c.episode, 150'000'000, 1'000'000'000);
            c.settles("the film plays");
            auto before = reports().size();
            f.player->setPaused(true);
            waitUntil(
                [&] {
                    const auto told = reports().mid(before);
                    return f.player->paused() && !f.hub->inFlightRequests()
                        && std::ranges::any_of(told, [](const QVariant& report) {
                               const auto row = report.toMap();
                               return row.value("event") == "progress" && row.value("paused").toBool();
                           });
                },
                "and is paused");
            const auto hereSeconds = f.player->positionSeconds();
            before = reports().size();
            auto elsewhere = usual;
            elsewhere.insert("elsewhere",
                QVariantMap { { "resumeTicks", "850000000" },
                    { "datePlayed", QDateTime::currentDateTimeUtc().addSecs(60).toString(Qt::ISODateWithMs) } });
            c.answer(elsewhere);
            if (closed) {
                bool taken = false;
                const auto listener = QObject::connect(f.player->reporter(), &PlaybackReporter::placeTaken,
                    [&](const QString& item) { taken |= item == c.episode; });
                Access::pausedTick(*f.player);
                waitUntil([&] { return taken && !f.hub->inFlightRequests(); }, "the source has the newer play");
                QObject::disconnect(listener);
            }
            c.catchUp();
            if (change == "version") {
                const auto current = f.resolves(f.first).last().toMap().value("variantId");
                f.app->selectVersion(
                    c.episode, current == "small-episode" ? "large-episode" : "small-episode", true, false);
            } else if (change == "missing")
                Access::missingFile(*f.player);
            else
                f.app->selectStreamingQuality(bitrate++, 720);
            c.asked(1, "the replacement is requested");
            c.settles("which opens");
            waitUntil([&] { return Access::reporting(*f.player) && !f.hub->inFlightRequests(); },
                "and has said all it has to say");
            require(f.player->paused() && std::abs(f.player->positionSeconds() - hereSeconds) < 2,
                "the picture stays paused here");
            for (const auto& report : reports().mid(before)) {
                const auto row = report.toMap();
                const bool here = row.value("positionTicks").toLongLong() < 800'000'000;
                if (here && !row.value("failed").toBool()) {
                    std::cerr << change.toStdString() << " closed " << closed << ": "
                              << row.value("event").toString().toStdString() << "\n";
                    require(false, "no report undoes the newer place");
                }
            }
            const auto paused = reports().size();
            if (converted)
                server.end(); // A long pause without heartbeats expires this stream too.
            f.player->setPaused(false);
            if (converted) {
                c.asked(1, "Play opens a fresh conversion");
                c.settles("the new conversion is ready");
                require(!server.refused, "Play never asks the expired conversion for pieces");
            }
            waitUntil(
                [&] {
                    const auto told = reports().mid(paused);
                    return std::ranges::any_of(told, [](const QVariant& report) {
                        const auto row = report.toMap();
                        return row.value("event") == "progress" && !row.value("paused").toBool();
                    });
                },
                "Play is the newest again, and told");
            f.app->stopPlayback();
            waitUntil([&] { return !f.player->sessionActive() && !f.hub->inFlightRequests(); }, "the film is left");
        }
    }
}

// A title refused in between ends neither the play that is paused nor what is
// known of its place: its next stream still leaves the newer one alone.
void refusedWhilePaused(Fixture& f)
{
    const auto reports = [&] {
        return QCoro::waitFor(f.hub->call(f.first, QStringLiteral("stats"))).value(QStringLiteral("reports")).toList();
    };
    qint64 bitrate = 3'000'000;
    for (const bool noticed : { true, false }) {
        Converted c(f);
        const QVariantMap usual { { "answer", "DirectPlay" } };
        c.answer(usual);
        f.app->playItemIdFrom(c.episode, 150'000'000, 1'000'000'000);
        c.settles("the first episode plays");
        auto before = reports().size();
        f.player->setPaused(true);
        waitUntil(
            [&] {
                return !f.hub->inFlightRequests() && std::ranges::any_of(reports().mid(before), [](const auto& report) {
                    return report.toMap().value("paused").toBool();
                });
            },
            "and is paused");
        const auto here = f.player->positionSeconds();
        before = reports().size();
        auto elsewhere = usual;
        elsewhere.insert("elsewhere",
            QVariantMap { { "resumeTicks", "850000000" },
                { "datePlayed", QDateTime::currentDateTimeUtc().addSecs(60).toString(Qt::ISODateWithMs) } });
        c.answer(elsewhere);
        if (noticed) {
            bool taken = false;
            QObject listener;
            QObject::connect(f.player->reporter(), &PlaybackReporter::placeTaken, &listener,
                [&](const QString& item) { taken |= item == c.episode; });
            Access::pausedTick(*f.player);
            waitUntil([&] { return taken && !f.hub->inFlightRequests(); }, "the source has the newer place");
        }
        f.configure(f.first, "failResolves", { { "failing", true } });
        const auto asked = f.resolves(f.first).size();
        f.app->playItemId(c.next);
        waitUntil([&] { return f.resolves(f.first).size() > asked && !f.app->playbackStarting(); },
            "the next episode is refused");
        f.configure(f.first, "failResolves", { { "failing", false } });
        f.app->dismissPlayProblem();
        require(f.player->playbackItemId() == c.episode && f.player->paused(), "the first one stays, paused");
        f.opens([&] { f.app->selectStreamingQuality(bitrate++, 720); }, "its other quality opens");
        c.settles("and is ready");
        waitUntil([&] { return Access::reporting(*f.player) && !f.hub->inFlightRequests(); }, "all is said");
        require(f.player->paused() && std::abs(f.player->positionSeconds() - here) < 2, "it is paused where it was");
        c.stop();
        waitUntil([&] { return !f.hub->inFlightRequests(); }, "the film is left");
        for (const auto& report : reports().mid(before)) {
            const auto row = report.toMap();
            require(row.value("failed").toBool() || row.value("positionTicks").toLongLong() > 800'000'000,
                "no report undoes the newer place");
        }
    }
}

// A film that stops for long goes to a lower quality by itself only when it
// has measured the line, while it waited, as too slow for it.
void longStopOnASlowLine(Fixture& f)
{
    Converted c(f);
    f.app->selectStreamingQuality(0, 0);
    const QVariantMap file { { QStringLiteral("bitrate"), 20'000'000 }, { QStringLiteral("height"), 1080 } };
    c.answer({ { QStringLiteral("answer"), QStringLiteral("DirectPlay") }, { QStringLiteral("source"), file } });
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "the film plays as it is");
    c.answer({ { QStringLiteral("source"), file } });
    // A stop right after a start or a jump is a refill. This one comes later.
    turn(3'500);
    Access::waitsForData(*f.player);
    turn(9'500);
    require(f.player->buffering(), "the film still waits");
    c.noMoreRequests("a long stop on a line nothing is known of leaves the film as it is");
    // What the film measured while it waited: 3 Mbit/s arrived, all the line
    // gave. The player says so of a film that comes over the network; this
    // one is a file on the disk.
    const QUrl server(QStringLiteral("http://127.0.0.1:%1").arg(f.origin.serverPort()));
    require(f.registry->updateLinkEstimate(
                f.first, server, [](LinkEstimate& link, qint64 now) { return link.limited(3'000'000, now); }),
        "the line to the film's server is measured as slow");
    require(c.resolvedWith(1, -1, "a film that waits on a line too slow for it is asked for again")
                .value(QStringLiteral("bitrate"))
                .toLongLong()
            == 2'000'000,
        "at the highest quality that three quarters of the measured line carry");
    // Nothing is known of the line again for what plays after this.
    f.registry->updateLinkEstimate(f.first, server, [](LinkEstimate& link, qint64) {
        link = {};
        return true;
    });
    c.stop();
    f.app->selectStreamingQuality(0, 0);
}

// A film that stops three times goes to a lower quality although nothing says
// where the line's limit is. It then goes under what did arrive.
void threeStopsOnALineWithoutALimit(Fixture& f)
{
    Converted c(f);
    f.app->selectStreamingQuality(0, 0);
    const QVariantMap file { { QStringLiteral("bitrate"), 20'000'000 }, { QStringLiteral("height"), 1080 } };
    c.answer({ { QStringLiteral("answer"), QStringLiteral("DirectPlay") }, { QStringLiteral("source"), file } });
    c.play(c.episode);
    c.resolvedWith(c.none, c.none, "the film plays as it is");
    c.answer({ { QStringLiteral("source"), file } });
    // The best four seconds brought 8 Mbit/s from the film's server. That is
    // no limit: the film was never seen to wait at a steady rate.
    const QUrl server(QStringLiteral("http://127.0.0.1:%1").arg(f.origin.serverPort()));
    require(f.registry->updateLinkEstimate(
                f.first, server, [](LinkEstimate& link, qint64 now) { return link.delivered(8'000'000, now); })
            && f.hub->linkCeiling(f.first) == 0,
        "something arrived from the film's server, and nothing says that the line carries no more");
    // What arrives in a film's first twenty seconds says nothing of the line.
    turn(20'500);
    for (int stop = 0; stop < 2; ++stop) {
        Access::waitsForData(*f.player);
        turn(300);
        Access::playsAgain(*f.player);
        turn(300);
    }
    c.noMoreRequests("two stops leave the film as it is");
    Access::waitsForData(*f.player);
    require(c.resolvedWith(1, -1, "a film that stops for the third time is asked for again")
                .value(QStringLiteral("bitrate"))
                .toLongLong()
            == 6'000'000,
        "at the highest quality under three quarters of what arrived, not merely under half the film");
    f.registry->updateLinkEstimate(f.first, server, [](LinkEstimate& link, qint64) {
        link = {};
        return true;
    });
    c.stop();
    f.app->selectStreamingQuality(0, 0);
}

// A server ends a conversion when the film goes on elsewhere, and by itself
// after a long pause. The film goes on in a new one, as the same play.
void conversionsThatEnded(Fixture& f)
{
    Conversions server(f.origin);
    const QVariantMap streams { { "stream", QStringLiteral("http://127.0.0.1:%1/").arg(f.origin.serverPort()) } };
    const auto reports = [&] {
        return QCoro::waitFor(f.hub->call(f.first, QStringLiteral("stats"))).value(QStringLiteral("reports")).toList();
    };
    const auto count = [&](const char *event, qsizetype from, const char *transition = nullptr) {
        const auto all = reports().mid(from);
        return std::count_if(all.cbegin(), all.cend(), [&](const QVariant& report) {
            const auto row = report.toMap();
            return row.value("event") == event && (!transition || row.value("transition").toString() == transition);
        });
    };
    int stops = 0;
    const auto listener
        = QObject::connect(f.player.get(), &PlayerController::playbackStopped, f.player.get(), [&stops] { ++stops; });
    for (const bool givesWay : { true, false }) {
        for (const QString action : { "play", "seek", "seek-play", "play-seek", "twice" }) {
            if (!givesWay && action != "play" && action != "seek")
                continue;
            const double target = action == "play" ? 30 : 80;
            Converted c(f);
            c.answer(streams);
            const int requests = server.requests;
            const int refused = server.refused;
            f.app->playItemIdFrom(c.episode, 300'000'000, 1'000'000'000);
            if (!SpoolTests::waitForCondition([&] { return Access::settled(*f.app, *f.player); })) {
                std::ostringstream message;
                message << "the converted film plays, givesWay=" << givesWay << " action=" << action.toStdString()
                        << " requests=" << server.requests - requests << " refused=" << server.refused - refused;
                Access::describeStart(message, *f.app, *f.player);
                message << " said=" << c.said.join(QStringLiteral(" | ")).toStdString();
                SpoolTests::failRequirement(message.str().c_str());
            }
            qsizetype before = reports().size();
            f.player->setPaused(true);
            waitUntil([&] { return f.player->paused() && count("progress", before) > 0; }, "and is paused");
            before = reports().size();
            if (givesWay) {
                auto elsewhere = streams;
                elsewhere.insert("elsewhere",
                    QVariantMap { { "resumeTicks", "500000000" },
                        { "datePlayed", QDateTime::currentDateTimeUtc().addSecs(60).toString(Qt::ISODateWithMs) } });
                c.answer(elsewhere);
                Access::pausedTick(*f.player);
                waitUntil([&] { return count("stop", before) == 1; }, "the session is closed for the newer play");
                before = reports().size();
            }
            server.end();
            stops = 0;
            c.catchUp();
            if (action == "play" || action == "seek") {
                if (action == "play")
                    f.player->setPaused(false);
                else
                    f.player->seek(target);
                c.asked(1, "the film goes on in a new conversion");
            } else {
                c.hold(true);
                if (action == "play-seek")
                    f.player->setPaused(false);
                else
                    f.player->keepInStep(action == "twice" ? 60 : target);
                c.asked(1, "the replacement is being prepared");
                if (action == "seek-play")
                    f.player->setPaused(false);
                else
                    f.player->keepInStep(target);
                c.hold(false);
            }
            c.settles("which opens");
            waitUntil([&] { return count("start", before) > 0; }, "and is reported");
            const auto place = f.resolves(f.first).constLast().toMap().value("positionTicks").toLongLong() / 1e7;
            if (std::abs(place - target) > 12 || place < target - 1)
                std::cerr << "asked for " << place << " instead of " << target << "\n";
            require(place >= target - 1 && place < target + 12, "from the place the viewer wants");
            require(f.player->paused() == (action == "seek" || action == "twice"), "playing or paused, as before");
            require(count("start", before) == 1 && count("start", before, "restart") == 1
                    && count("stop", before) == count("stop", before, "restart"),
                "as the same play, which is not counted again");
            // The player first learns of an end nobody told it from a missing piece.
            require(!givesWay || !server.refused, "without asking for the pieces that are gone");
            require(stops == 1, "the film ended once, for the new stream");
        }
    }
    {
        Converted c(f);
        c.answer(streams);
        f.app->playItemIdFrom(c.episode, 300'000'000, 1'000'000'000);
        c.settles("the last working conversion opens");
        const auto before = reports().size();
        f.player->setPaused(true);
        waitUntil([&] { return f.player->paused() && count("progress", before) && !f.hub->inFlightRequests(); },
            "the conversion pauses");
        server.gone = true;
        c.catchUp();
        f.player->seek(80);
        c.asked(1, "a missing piece prompts a new conversion");
        waitUntil([&] { return !f.player->sessionActive() && !f.app->property("busy").toBool(); },
            "a missing replacement ends the play");
        require(!f.player->errorText().isEmpty() || !c.said.isEmpty(), "the viewer hears why playback ended");
        c.noMoreRequests("a missing replacement is not negotiated again");
        server.gone = false;
    }
    // Nothing is left to go back to when the server has no new one.
    Converted c(f);
    c.answer(streams);
    f.app->playItemIdFrom(c.episode, 300'000'000, 1'000'000'000);
    c.settles("the converted film plays once more");
    f.player->setPaused(true);
    waitUntil([&] { return f.player->paused(); }, "and is paused again");
    server.end();
    f.configure(f.first, "failResolves", { { "failing", true } });
    f.player->seek(80);
    waitUntil([&] { return !f.player->sessionActive() && !f.app->property("busy").toBool(); },
        "a refused conversion ends the play");
    f.configure(f.first, "failResolves", { { "failing", false } });
    QObject::disconnect(listener);
}

} // namespace

SPOOL_TEST_MAIN("playback-source-switch")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication application(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    {
        // Home leaves out an account whose server failed, as this one's does later.
        Fixture cuts;
        placesInTheLongerCut(cuts);
    }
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
    // Each copy's details are asked for in turn: once these are here, whatever
    // was looked up before them has been decided.
    const auto offersDecided = [&] { QCoro::waitFor(f.hub->sourceChoices(a)); };
    offersDecided();
    require(offers == 0, "no offer from before the restart");
    QObject::disconnect(counting);
    // The offer needs a copy that should play better than the one buffering.
    f.hub->setVideoCodecs({ QStringLiteral("h264") }, true);
    Access::heavyBuffering(*f.app);
    offersDecided();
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
    offersDecided();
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
    offersDecided();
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

    auto queued = f.app->playQueue()->currentItem();
    queued.playlistItemId = "first-entry";
    f.app->playQueue()->replaceCurrent(queued);
    // The other copy is a longer cut: the switch keeps the moment, not the second.
    f.configure(f.second, "setRuntime", { { QStringLiteral("runtime"), QStringLiteral("1500000000") } });
    const auto secondReports
        = [&] { return QCoro::waitFor(f.hub->call(f.second, QStringLiteral("stats"))).value("reports").toList(); };
    const auto beforeSwitch = secondReports().size();
    f.configure(f.second, "setAnswer",
        { { "answer", "Transcode" }, { "fromPosition", true },
            { "elsewhere",
                QVariantMap { { "resumeTicks", "900000000" },
                    { "datePlayed", QDateTime::currentDateTimeUtc().addSecs(60).toString(Qt::ISODateWithMs) } } } });
    f.configure(f.second, "hold", { { "holding", true } });
    const qsizetype firstResolves = f.resolves(f.first).size();
    const qsizetype secondResolves = f.resolves(f.second).size();
    f.configure(f.second, "holdDetails", { { QStringLiteral("holding"), true } });
    f.opens(
        [&] {
            f.app->switchPlaybackSource(b);
            f.player->setPaused(true);
            waitUntil([&] { return f.player->paused(); }, "the viewer pauses while the other copy is found");
            f.player->seek(60);
            waitUntil([&] { return std::abs(f.player->sampledPositionSeconds().value_or(0) - 60) < 0.5; },
                "the first copy reaches one minute");
            f.configure(f.second, "holdDetails", { { QStringLiteral("holding"), false } });
            waitUntil([&] { return f.resolves(f.second).size() > secondResolves; }, "the other stream is requested");
            f.player->seek(20);
            waitUntil([&] { return std::abs(f.player->sampledPositionSeconds().value_or(0) - 20) < 0.5; },
                "the viewer goes back while the other server answers");
            f.configure(f.second, "hold", { { "holding", false } });
        },
        "the other copy plays");
    require(f.player->paused(), "the new copy keeps the pause");
    const auto requests = f.resolves(f.second);
    require(f.app->playingItemId() == b && requests.size() == secondResolves + 2,
        "a new position before the stream starts needs a second stream");
    const QVariantMap resolved = requests.at(secondResolves).toMap();
    require(resolved.value(QStringLiteral("itemId")).toString() == QStringLiteral("b")
            // A minute and a half into this one, not a minute.
            && std::llabs(resolved.value("positionTicks").toLongLong() - 90 * second) < second,
        "the details lookup follows the seek to one minute");
    require(std::llabs(requests.constLast().toMap().value("positionTicks").toLongLong() - 30 * second) < second
            && std::abs(f.player->positionSeconds() - 30) < 0.5,
        "the other copy starts at the latest point of its longer cut");
    waitUntil([&] { return Access::reporting(*f.player) && !f.hub->inFlightRequests(); }, "the paused switch settles");
    require(secondReports().size() == beforeSwitch, "the other copy keeps its newer place while paused");
    f.player->setPaused(false);
    waitUntil([&] { return secondReports().size() > beforeSwitch; }, "playing here counts on the new copy");
    require(secondReports().at(beforeSwitch).toMap().value("event") == "start"
            && secondReports().at(beforeSwitch).toMap().value("transition").toString().isEmpty(),
        "the first start on this copy counts");
    f.configure(f.second, "setAnswer", {});
    require(f.app->playQueue()->currentItem().id == b, "the queue now holds the copy that plays");
    require(f.resolves(f.first).size() == firstResolves, "the first server is not asked again");
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "the switch finishes");

    {
        require(f.app->playQueue()->currentItem().playlistItemId.isEmpty(), "the new copy replaces the old entry ID");
        RemoteTargetsController remote(f.hub.get(), f.registry.get(), nullptr);
        remote.setForeground(true);
        remote.setChooserVisible(true);
        waitUntil([&] { return remote.targets().size() > 1 && !remote.busy(); }, "the remote targets are listed");
        remote.setChooserVisible(false);
        remote.selectTarget(f.hub->scoped(f.second, "tv"));
        waitUntil([&] { return !remote.busy() && !remote.selectedTargetId().isEmpty(); }, "the other account connects");
        f.app->attachRemoteTargets(&remote);
        f.app->transferPlaybackToRemote();
        waitUntil([&] { return !remote.commandBusy(); }, "transfer after switching copies settles");
        const auto sent = QCoro::waitFor(f.hub->call(f.second, "transfer"));
        require(sent.value("action") == "play" && sent.value("itemIds").toStringList() == QStringList { "b" }
                && sent.value("index").toInt() == 0 && sent.value("positionTicks").toLongLong() >= 29 * second,
            "the other account receives its copy at the new position");
        f.app->attachRemoteTargets(nullptr);
    }

    enum class End { Failed, Interrupted, Completed, Stopped };
    for (const auto end : { End::Failed, End::Interrupted, End::Completed, End::Stopped }) {
        f.opens([&] { f.app->playItemIdFrom(a, 40 * second, 100 * second); }, "the first copy plays");
        waitUntil([&] { return f.player->sampledPositionSeconds().value_or(0) >= 39; }, "the film has resumed");
        const bool converted = end == End::Interrupted;
        f.configure(f.second, "setAnswer",
            { { "answer", converted ? "Transcode" : "DirectPlay" }, { "fromPosition", converted } });
        f.configure(f.second, "hold", { { "holding", true } });
        const auto asked = f.resolves(f.second).size();
        f.app->switchPlaybackSource(b);
        waitUntil([&] { return f.resolves(f.second).size() > asked; }, "the other server is answering");
        if (end == End::Completed || end == End::Stopped) {
            if (end == End::Completed)
                Access::endFile(*f.player, true);
            else
                f.app->stopPlayback();
            f.configure(f.second, "hold", { { "holding", false } });
            waitUntil([&] { return !Access::awaitingReply(*f.app); }, "the late answer settles");
            require(!f.player->sessionActive() && !f.app->playbackStarting(), "an ended film stays stopped");
        } else {
            f.player->setPaused(true);
            f.player->seek(20);
            waitUntil(
                [&] {
                    return f.player->paused() && std::abs(f.player->sampledPositionSeconds().value_or(0) - 20) < 0.5;
                },
                "the viewer pauses and seeks back during the switch");
            Access::endFile(*f.player, false, end == End::Interrupted);
            f.opens([&] { f.configure(f.second, "hold", { { "holding", false } }); }, "the replacement opens");
            require(f.app->playingItemId() == b && std::abs(f.player->positionSeconds() - 30) < 0.5,
                "the switch keeps the last seek in the broken copy, scaled to the longer cut");
            require(f.player->paused(), "the pause survives the broken stream");
            f.app->stopPlayback();
        }
        f.configure(f.second, "setAnswer", {});
    }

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
            return QVariantMap { { QStringLiteral("downloadId"), title }, { QStringLiteral("path"), path },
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
        f.opens([&] { f.app->playItemIdFrom(dlItemId, 0, 0); }, "download playback starts");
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
        f.opens([&] { f.app->playItemIdFrom(a, 0, 0); }, "first account loads before removal");
        require(f.app->playingItemId() == a, "and plays its own copy");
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
        f.opens([&] { f.app->playItemIdFrom(a, 0, 0); }, "re-added first account loads playback");
        require(f.app->playingItemId() == a, "and plays its copy again");
        QCoreApplication::processEvents();
        QObject::disconnect(watcher);
        require(credentialUpdates >= 1, "re-pointing playback to a re-added account must reconnect credentialsChanged");
        f.app->stopPlayback();
        waitUntil([&] { return !f.player->sessionActive(); }, "re-added account playback stops");
    }

    startRequests(f);
    fileChoices(f);
    keptChoices(f);
    choosingTracks(f);
    rememberedTracks(f);
    refusedTracks(f);
    quickChanges(f);
    providersThatIgnoreTheChoice(f);
    subtitlesAfterOneInThePicture(f);
    localChoicesDuringAQualityChange(f);
    choicesAgainstAnOlderList(f);
    fallbackAfterARefusal(f);
    discoveryEnds(f);
    newerSeekWins(f);
    positionAtTheHandover(f);
    choicesWhileSomethingFails(f);
    automaticSound(f);
    markedSubtitles(f);
    remoteChoiceBeforeLoading(f);
    conversionsThatEnded(f);
    changedWhilePaused(f);
    refusedWhilePaused(f);
    longStopOnASlowLine(f);
    threeStopsOnALineWithoutALimit(f);
    Access::remote(*f.app, f.first, { { "command", "volume" }, { "value", 42 } });
    require(f.player->volume() == 42, "the remote sets the player volume");
    const auto saved = [&] { return QCoro::waitFor(f.database.loadSettingAsync(QStringLiteral("playback/volume"))); };
    if (platformCapabilities().hasDesktopPointer)
        waitUntil([&] { return saved() == "42"; }, "a remote volume choice is saved locally");
    else {
        f.app->settings()->flushLevels();
        require(saved().isEmpty(), "a remote volume choice stays out of storage without desktop controls");
    }

    std::cout << "playback-source-switch: offer, dismissal and a switch at the same position passed\n";
    return 0;
}
