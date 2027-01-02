#include "player/PlayerController.h"
#include "AudioSession.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "app/AudioChainFile.h"
#include "app/SettingsController.h"
#include "app/UserItemStateController.h"
#include "cache/DatabaseManager.h"
#include "common/DriveTask.h"
#include "common/HomeNetwork.h"
#include "common/TlsTrust.h"
#include "common/UserErrorFormatter.h"
#include "platform/NativeAppWindow.h"
#include "platform/PlatformCapabilities.h"
#include "platform/PlatformPaths.h"
#include "platform/android/AndroidVideoPause.h"
#include "player/AudioFilters.h"
#include "player/MpvVideoItem.h"
#include "player/PlayQueueController.h"
#include "provider/ItemStateLedger.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderStore.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"

#include <QCoroFuture>
#include <QCoroTask>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaMethod>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QPointer>
#include <QProcessEnvironment>
#include <QPromise>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSettings>
#include <QSslKey>
#include <QSslServer>
#include <QSslSocket>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <qpa/qwindowsysteminterface.h>

#include <algorithm>
#include <atomic>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <future>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <utility>
#include <vector>

extern "C" {
#include <mpv/client.h>
}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
#include "LentFiles.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Spool {
namespace {

    // Until mpv has done all it was asked before. Through a client of its own: the
    // thread that reads the player's events would take the wakeup of this one.
    void settle(mpv_handle *handle)
    {
        auto *client = mpv_create_client(handle, nullptr);
        mpv_get_property_async(client, 0, "pause", MPV_FORMAT_FLAG);
        mpv_wait_async_requests(client);
        mpv_destroy(client);
    }

    // A source that only says where its media comes from.
    class MediaOriginSource final : public PlaybackSource {
    public:
        explicit MediaOriginSource(QUrl origin)
            : m_origin(std::move(origin))
        {
        }

        QByteArray mediaRequestHeaders() const override
        {
            return {};
        }
        QUrl mediaOrigin() const override
        {
            return m_origin;
        }
        bool signedIn() const override
        {
            return true;
        }
        QCoro::Task<PlaybackSession> resolvePlayback(MovieItem, bool, bool, StreamChoice) override
        {
            co_return {};
        }
        QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString, QString) override
        {
            co_return {};
        }
        QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString) override
        {
            co_return {};
        }
        QCoro::Task<PlaybackReply> reportPlaybackStart(PlaybackSession, double, int, bool) override
        {
            co_return {};
        }
        QCoro::Task<PlaybackReply> reportPlaybackProgress(PlaybackSession, qint64, bool, double, int, bool) override
        {
            co_return {};
        }
        QCoro::Task<PlaybackReply> reportPlaybackStopped(PlaybackSession, qint64, bool, double) override
        {
            co_return {};
        }
        void updatePlaybackNetworkProfile(const QUrl&, const QVariantMap& sample) override
        {
            lineSamples.push_back(sample);
        }

        // What the player told of the line while it played.
        std::vector<QVariantMap> lineSamples;

    private:
        QUrl m_origin;
    };

} // namespace

struct PlayerControllerTestAccess {
    static void timelineClicks(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_sessionActive = true;
        player.m_session.url = QStringLiteral("https://media.example/film.mkv");
        player.m_seekRanges = { QPointF(95, 103) };
        player.m_sessionNetworkProfile[QStringLiteral("transport-samples")]
            = QVariantList { QVariantMap { { "path-rtt-ms", 300.0 } } };
        const auto click = [&](double target, double delay) {
            player.m_positionTracker.reset(100);
            player.m_positionTracker.setDuration(500);
            player.m_networkMetrics[QStringLiteral("transport-samples")]
                = delay > 0 ? QVariantList { QVariantMap { { "path-rtt-ms", delay } } } : QVariantList {};
            player.seekTimeline(target);
            return player.m_pendingSeekFlags;
        };
        struct Film {
            double mbps;
            double interval;
            double lineMbps;
            bool keyframe;
        };
        for (const Film film : { Film { 25, 4, 95, true }, Film { 25, 5, 95, true }, Film { 8, 5, 35, true },
                 Film { 8, 5, 60, false }, Film { 80, 1, 95, false }, Film { 10, 10.4, 95, true } }) {
            player.m_session.sourceBitrate = qint64(film.mbps * 1e6);
            player.m_keyframeInterval = film.interval;
            player.m_networkMetrics[QStringLiteral("capacity-bytes-per-second")] = film.lineMbps * 1e6 / 8;
            require(click(150, 0) == "absolute+exact" && click(150, 99.9) == "absolute+exact",
                "unknown and nearby paths keep an expensive timeline click exact");
            const auto expected = film.keyframe ? "absolute+keyframes" : "absolute+exact";
            require(click(150, 100) == expected && click(50, 200) == expected,
                "only costly distant jumps can use a keyframe in either direction");
            require(click(96, 200) == "absolute+exact", "a cached distant click stays exact");
            require(click(104, 200) == "absolute+exact", "a short forward click must not jump behind the viewer");
        }
    }

    static void tvMemoryPolling(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
        player.m_sessionActive = true;
        player.m_session.url = QStringLiteral("https://media.example/film.mkv");
        player.setMediaKind(QStringLiteral("video"));
        require(player.m_streamingMemoryTimer.interval() == 1000, "a TV network film checks memory every second");
        player.setMediaKind(QStringLiteral("audio"));
        require(player.m_streamingMemoryTimer.interval() == 5000, "network music keeps the five-second poll");
        player.m_session.url = QStringLiteral("file:///films/download.mkv");
        player.setMediaKind(QStringLiteral("video"));
        require(player.m_streamingMemoryTimer.interval() == 5000, "a downloaded film keeps the five-second poll");
        player.m_localPlaylist = true;
        player.m_localEntryId = 1;
        player.setLocalPlaylist({ QVariantMap { { "id", "1" }, { "filename", "https://media.example/next.mkv" } } });
        require(player.m_streamingMemoryTimer.interval() == 1000, "the next video can be a link in the same playlist");
    }

    static void firstDistantRequest(NativeAppWindow& window)
    {
        using SpoolTests::require;
        constexpr qint64 mib = 1024 * 1024;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
        player.m_sessionActive = true;
        player.m_sessionThreadedStreaming = true;
        player.m_mediaKind = QStringLiteral("video");
        player.m_pressureSample.start();
        PlatformMemoryPolicy policy;
        policy.lowMemoryBytes = 2560 * mib;
        const PlatformStreamingMemoryState memory { 700 * mib, true, 2048 * mib, 870 * mib };
        player.applyStreamingMemory(memory, policy);
        require(player.m_extraMemoryAllowanceBytes == 144 * mib, "a film opens with the normal TV ceiling");
        player.m_networkMetrics
            = { { QStringLiteral("active-streams"), 1 }, { QStringLiteral("primary-origin-match"), true },
                  { QStringLiteral("requested-range-grant-bytes"), 448 * mib } };
        player.applyStreamingMemory(memory, policy);
        require(player.m_extraMemoryAllowanceBytes == 400 * mib && player.m_jointExtraGrantBytes == 400 * mib,
            "the first distant request gets the available room immediately, leaving space for the decoder");
    }

    static void starfishListWait(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
        player.m_starfishVideoOutput = true;
        player.m_localPlaylist = true;
        player.m_localEntryId = 1;
        player.m_sessionActive = true;
        char id[] = "id", filename[] = "filename", path[] = "playlist-path";
        char film[] = "https://media.example/film.mkv", list[] = "films.m3u";
        char *keys[] = { id, filename, path };
        mpv_node fields[] = { { { .int64 = 1 }, MPV_FORMAT_INT64 }, { { .string = film }, MPV_FORMAT_STRING },
            { { .string = list }, MPV_FORMAT_STRING }, { { .int64 = 2 }, MPV_FORMAT_INT64 },
            { { .string = film }, MPV_FORMAT_STRING } };
        mpv_node_list first { 3, fields, keys }, second { 2, fields + 3, keys };
        mpv_node rows[] = { { { .list = &first }, MPV_FORMAT_NODE_MAP }, { { .list = &second }, MPV_FORMAT_NODE_MAP } };
        mpv_node_list entries { 2, rows, nullptr };
        mpv_node node { { .list = &entries }, MPV_FORMAT_NODE_ARRAY };
        mpv_event_property property { "playlist", MPV_FORMAT_NODE, &node };
        mpv_event reply { MPV_EVENT_GET_PROPERTY_REPLY, 0, 0x706c000000000000ULL, &property };
        player.handleMpvEvent(&reply, player.m_mpvEventGeneration, nullptr, {});
        require(player.m_session.url == QString::fromUtf8(film) && player.useQueueStall(),
            "a film inside a local list needs the queue waiting sign");
        player.m_localEntryId = 2;
        player.refreshLocalPlaylist();
        require(!player.useQueueStall(), "the same link appended directly has its own Starfish wait");
    }

    static void starfishPlaylist(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        const QUrl film(QStringLiteral("https://media.example/film.mkv"));
        const QUrl local = QUrl::fromLocalFile(QStringLiteral("/films/local.mkv"));
        const QUrl song(QStringLiteral("https://media.example/song.mp3"));
        const QByteArray wait("cache-pause=yes,cache-pause-initial=no,cache-pause-wait=1");
        player.m_starfishVideoOutput = true;
        player.loadLocalFiles(player.localFiles({ film, local, song }), 12.5);
        const auto& edits = player.m_playlistEdits;
        require(edits.first().command
                == QByteArrayList { "loadfile", film.toEncoded(), "append", "-1", "start=12.500," + wait },
            "an external Starfish film keeps both its resume position and its network wait");
        require(
            !edits.at(1).command.last().contains("cache-pause") && !edits.at(2).command.last().contains("cache-pause"),
            "a mixed playlist leaves local films and audio links alone");
        player.loadLocalFiles(player.localFiles({ QUrl(QStringLiteral("http://media.example/watch")) }));
        require(edits.last().command.last() == wait, "a film appended later gets its own wait");
        player.m_starfishVideoOutput = false;
        player.loadLocalFiles(player.localFiles({ film }));
        require(!edits.last().command.last().contains("cache-pause"), "other video outputs keep their existing policy");
    }

    static void folderScan(NativeAppWindow& window, const QString& path)
    {
        PlayerController player(&window, nullptr, nullptr, {});
        const auto before = Async::driveThreads.size();
        player.routeLoad({ "loadfile", path.toUtf8(), "replace" }, [](QByteArrayList) { });
        SpoolTests::require(Async::driveThreads.size() == before + 1,
            "a subtitle folder scan uses a drive thread so a dead mount cannot hold the global pool at exit");
    }

    static void checkRoute(PlayerController& player, const QUrl& url, const QByteArray& option)
    {
        const QByteArrayList command { "loadfile", url.toEncoded(), "replace" };
        QByteArrayList submitted;
        player.routeLoad(command, [&](QByteArrayList load) { submitted = std::move(load); });
        auto expected = command;
        if (!option.isEmpty())
            expected += { "-1", "curl-allow-home=" + option };
        SpoolTests::require(SpoolTests::waitForCondition([&] { return !submitted.isEmpty(); }) && submitted == expected,
            "the route carries the expected home permission");
    }

    static void networkSwitch(NativeAppWindow& window)
    {
        using SpoolTests::require;
        const QUrl url("http://own.invalid/movie");
        HomeNetwork::setApprovedServers({ url });
        QHostInfo info;
        info.setAddresses({ QHostAddress("203.0.113.7") });
        int queries = 0;
        HomeNetwork::setLookup([&](const QString&, QObject *, auto found) {
            ++queries;
            found(info);
        });
        const auto cleanup = qScopeGuard([] {
            HomeNetwork::setLookup({});
            HomeNetwork::setApprovedServers({});
        });
        const auto prepare = [&](PlayerController& player) {
            player.m_sessionActive = true;
            player.m_session.url = url.toString();
            player.m_adoptedMpvMetadata.emplace();
            player.m_sessionThreadedStreaming = true;
            auto *handle = mpv_create();
            require(handle && mpv_set_option_string(handle, "config", "no") >= 0 && mpv_initialize(handle) >= 0
                    && player.m_mpvLifecycle.adopt(MpvCore::own(handle), [](mpv_event *) { }),
                "an idle core takes routes");
        };
        PlayerController mobile(&window, nullptr, nullptr, {});
        prepare(mobile);
        mobile.m_sessionThreadedStreaming = false;
        checkRoute(mobile, url, {});
        require(!queries, "standard networking needs no DNS lookup");
        mobile.m_sessionThreadedStreaming = true;
        checkRoute(mobile, url, "no");
        mobile.m_fileLoaded = true;
        mobile.m_positionTracker.setDuration(120);
        mobile.m_positionTracker.update(45);
        bool interrupted = false;
        QObject::connect(&mobile, &PlayerController::playbackInterrupted, &mobile, [&] { interrupted = true; });
        info.setAddresses({ QHostAddress("192.168.1.7") });
        HomeNetwork::networkChanged();
        mpv_event_log_message denied { "curl", "error", "Home network connection denied.", MPV_LOG_LEVEL_ERROR };
        mpv_event log { MPV_EVENT_LOG_MESSAGE, 0, 0, &denied };
        mobile.handleMpvEvent(&log, mobile.m_mpvEventGeneration, nullptr, {});
        require(mobile.sessionActive(), "a refused reconnect alone does not stop playback");
        mpv_event_end_file end {};
        end.reason = MPV_END_FILE_REASON_EOF;
        mpv_event eof { MPV_EVENT_END_FILE, 0, 0, &end };
        mobile.handleMpvEvent(&eof, mobile.m_mpvEventGeneration, nullptr, {});
        require(interrupted, "a broken film can resume after changing networks");
        PlayerController wifi(&window, nullptr, nullptr, {});
        prepare(wifi);
        checkRoute(wifi, url, "yes");
        require(queries == 2, "the new load looks up the server again on Wi-Fi");
        // No system tells of every VPN.
        info.setAddresses({ QHostAddress("203.0.113.7") });
        checkRoute(wifi, url, "no");
        info.setAddresses({ QHostAddress("100.64.0.7") });
        checkRoute(wifi, url, "yes");
    }

    static int selectedRequests(const PlayerController& player)
    {
        return player.m_networkMetrics.value(QStringLiteral("selected-requests")).toInt();
    }

    static bool watchingMemory(const PlayerController& player)
    {
        return player.m_streamingMemoryTimer.isActive();
    }

    static void interruptedAudio(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_sessionActive = true;
        player.m_mediaKind = QStringLiteral("audio");
        const auto interrupt = [&] {
            player.m_paused = false;
            player.pauseForInterruption();
            require(player.paused(), "an interruption pauses playback");
        };
        interrupt();
        player.setPaused(true);
        require(!player.takeInterruptionResume(true, true), "a second Pause or lost route cancels automatic resume");
        interrupt();
        ++player.m_playGeneration;
        require(!player.takeInterruptionResume(true, true), "a replacement play never inherits an interruption");
        interrupt();
        require(player.takeInterruptionResume(true, false) && !player.takeInterruptionResume(true, false),
            "uninterrupted intent lets audio resume once while locked");
        interrupt();
        require(!player.takeInterruptionResume(false, true), "a denied resume stays paused");
        player.pauseForInterruption();
        require(!player.takeInterruptionResume(true, true), "an already paused player stays paused");
        player.m_mediaKind = QStringLiteral("video");
        interrupt();
        require(!player.takeInterruptionResume(true, false), "video cannot resume behind the lock screen");
        player.m_sessionActive = false;
    }

    static void androidVideoFocus(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_sessionActive = true;
        player.m_mediaKind = QStringLiteral("video");
        player.m_paused = false;
        qint64 token = 0;
        AndroidVideoFocus focus(player, [&](qint64 request) { token = request; });
        focus.update(true);
        require(!token, "a silent film leaves other music alone");
        ParsedPlaybackTracks tracks;
        tracks.audioIds = { 1 };
        tracks.audioLabels = { QStringLiteral("Sound") };
        tracks.selectedAudioIndex = 0;
        player.m_tracks.applyParsedTracks(tracks);
        player.setMuted(true);
        focus.update(true);
        require(!token, "a muted film leaves other music alone");
        player.setMuted(false);
        focus.update(true);
        require(token, "an audible film requests focus");
        const auto first = token;
        focus.changed(first, AndroidVideoFocus::TransientLoss, true);
        focus.changed(first, AndroidVideoFocus::TransientLoss, true);
        require(player.paused() && token == first, "the call pauses the film and keeps its focus listener");
        focus.changed(first, AndroidVideoFocus::Gain, true);
        require(!player.paused(), "a visible film resumes after the call");
        focus.changed(first, AndroidVideoFocus::TransientLoss, true);
        focus.changed(first, AndroidVideoFocus::Loss, true);
        focus.changed(first, AndroidVideoFocus::Gain, true);
        require(player.paused() && !token, "unplugging during a call cancels resume and releases focus");
        player.setPaused(false);
        focus.update(true);
        focus.changed(first, AndroidVideoFocus::Loss, true);
        require(!player.paused() && token && token != first, "a stale loss cannot pause a new request");
        const auto interrupted = token;
        focus.changed(interrupted, AndroidVideoFocus::TransientLoss, true);
        player.setPaused(false);
        focus.update(true);
        const auto duringCall = token;
        require(duringCall && duringCall != interrupted && !player.paused(), "Play during a call requests focus again");
        // Android can refuse without sending a focus change.
        focus.update(true);
        require(token == duringCall && !player.paused(), "playback continues without polling for focus");
        player.setPaused(true);
        focus.update(true);
        player.setPaused(false);
        focus.update(true);
        require(token && token != duringCall, "the next Play retries focus");
        focus.changed(token, AndroidVideoFocus::TransientLoss, true);
        player.setPaused(true);
        focus.changed(token, AndroidVideoFocus::Gain, true);
        require(player.paused() && !token, "the viewer's pause wins over a call ending");
        player.setPaused(false);
        focus.update(true);
        focus.changed(token, AndroidVideoFocus::TransientLoss, true);
        focus.changed(token, AndroidVideoFocus::Gain, false);
        require(player.paused() && !token, "a film never resumes behind Home");
        player.setPaused(false);
        focus.update(true);
        focus.changed(token, AndroidVideoFocus::Loss, true);
        require(player.paused() && !token, "another player taking focus pauses the film for good");
        player.setPaused(false);
        focus.update(true);
        player.m_sessionActive = false;
        focus.update(true);
        require(!token, "stop or hand-off gives focus back");
    }

    static void queueVideoEnd(PlayerController& player, bool& delivered)
    {
        const auto generation = player.m_mpvEventGeneration;
        QMetaObject::invokeMethod(
            &player,
            [&player, generation, &delivered] {
                mpv_event_end_file end {};
                end.reason = MPV_END_FILE_REASON_ERROR;
                end.error = MPV_ERROR_VO_INIT_FAILED;
                mpv_event event { MPV_EVENT_END_FILE, 0, 0, &end };
                player.handleMpvEvent(&event, generation, player.m_mpvLifecycle.handle(), {});
                delivered = true;
            },
            Qt::QueuedConnection);
    }

    static void holdRetiringCore(PlayerController& player, std::promise<void>& retired)
    {
        player.m_retiringMpv = retired.get_future().share();
        player.m_retiringLimit = QDeadlineTimer(QDeadlineTimer::Forever);
    }

    static std::weak_ptr<MpvCore> core(const PlayerController& player)
    {
        return player.m_mpvLifecycle.core();
    }

    static bool showsPicture(const PlayerController& player)
    {
        return player.m_picture == PlayerController::Picture::Shown;
    }

    static void losePicture(PlayerController& player)
    {
        player.losePicture();
    }

    // As the platform does when mpv has taken the surface of a return.
    static void checkPicture(PlayerController& player)
    {
        player.checkPicture();
    }

    static void failVideoOutput(PlayerController& player)
    {
        player.handleVideoRenderError(QStringLiteral("Video output failed."));
    }

    static void setAliveMisses(PlayerController& player, int misses)
    {
        player.m_aliveMisses = misses;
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

    static double demuxedUntil(PlayerController& player)
    {
        return player.m_demuxedUntilSeconds;
    }

    static bool ranDry(const PlayerController& player)
    {
        // The demuxer can run out while the output still has sound to play.
        // Wait for a whole network tick without a new time-pos sample.
        return player.m_demuxedUntilSeconds > 0 && player.m_networkBufferSeconds < 1.0
            && player.sampledPositionSeconds() && player.positionSampleAgeMs() >= player.m_networkTimer.interval();
    }

    static void lookOften(PlayerController& player)
    {
        player.m_networkTimer.setInterval(10);
    }

    static void emulateStarfishLoad(PlayerController& player)
    {
        QObject::connect(&player, &PlayerController::sessionActiveChanged, &player,
            [&player] { player.m_starfishVideoOutput = player.sessionActive(); });
    }

    static void useStarfishWaitingSign(PlayerController& player)
    {
        // Keep the real PC null output. Only the controller sees the TV route.
        player.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
        player.m_starfishVideoOutput = false;
        SpoolTests::require(player.useQueueStall(), "other webOS outputs use the queue detector");
        player.m_starfishVideoOutput = true;
        SpoolTests::require(!player.useQueueStall(), "Starfish alone owns the waiting sign for a network film");
        player.m_networkTimer.setInterval(100);
    }

    static void refusedPlaybackSpeed(NativeAppWindow& window);
    static void runAudioLayoutContract(NativeAppWindow& window, const QString& mediaPath);
    static void runMixerLayoutContract(NativeAppWindow& window, const QString& mediaPath);
    static void runSavedLevels(NativeAppWindow& window);
    static void runPreparedWebOSAudioContract(NativeAppWindow& window);
    static void runFailedAudioFilterFallbackContract(NativeAppWindow& window, const QString& mediaPath);
    static void runAudioFilterTrialContract(NativeAppWindow& window);
    static void runRuntimeOptionsKeepPreparedCoreContract(NativeAppWindow& window, const QString& configDirectory);
    static void runPlayerOptionsContract(NativeAppWindow& window, const QString& directory);
    static void runSubtitleLiftContract(NativeAppWindow& window, const QString& directory);
    static void runRestartDelaysContract(NativeAppWindow& window, const QString& directory);
    static void runConvertedTrackContract(NativeAppWindow& window, const QString& directory);
    static void runAudioOutputObservationContract(NativeAppWindow& window, const QString& mediaPath);
    static void runFailedTrustWriteContract(NativeAppWindow& window, const QString& directory);

    static bool retriedCurrentEntry(const PlayerController& player)
    {
        return player.m_audioFilterRetryEntry == player.m_localEntryId;
    }

    static void installBrokenFilter(PlayerController& player)
    {
        player.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
        player.setAudioFilterChain({ QStringLiteral("no_such_filter=1"), {} });
    }

    static QTimer& progressTimer(PlayerController& player)
    {
        return player.m_progressTimer;
    }

    static void coalesceSeek(PlayerController& player)
    {
        // Count a second seek, but let mpv deliver a single restart.
        player.m_positionTracker.beginBlindSeek(player.pauseRequested());
        player.m_seekWatchdogTimer.setInterval(200);
    }

    static void leaveSeekOpen(PlayerController& player)
    {
        // mpv finishes some paused seeks, to the start of a film with sound
        // for one, only once the film resumes.
        player.m_seeking = player.m_mpvSeeking = true;
        player.m_positionTracker.beginBlindSeek(player.pauseRequested());
        player.m_seekWatchdogTimer.start(200);
    }

    static void changeStream(PlayerController& player)
    {
        player.m_reporter.setStreamIndexes(99, 99);
        player.updateReportedStreamSelection(true);
    }

    static bool holdsCore(const PlayerController& player)
    {
        return player.m_mpvLifecycle.handle();
    }

    static void runAudioDeviceContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        const auto pulse = QStringLiteral("pulse/alsa_output.usb-speaker");
        const auto pipewire = QStringLiteral("pipewire/alsa_output.usb-speaker");
        const auto name = QStringLiteral("USB speaker");
        player.setPlatformAudioRoute(pulse, name, true);
        const auto idle = player.audioFilterOutput();
        require(!idle.isEmpty(), "resolve the system default sink before mpv starts playback");
        auto profile = AudioFilters::defaults();
        profile.outputs[idle] = { name, { { QString::fromLatin1(AudioFilters::G2Id), true } } };
        const auto expected = AudioFilters::activeChain(profile, idle);
        player.m_mpvAudioDriver = QStringLiteral("pipewire");
        require(player.audioFilterOutput() == idle,
            "opening the AO must not drop the default while enumeration catches up");
        player.m_mpvAudioDevices = { { pipewire, name } };
        require(AudioFilters::activeChain(profile, player.audioFilterOutput()) == expected
                && player.audioFilterOutputs().size() == 1,
            "the idle override survives PipeWire negotiation and the picker has just one sink");
        player.m_mpvAudioDevice = pipewire;
        require(player.audioFilterOutput() == idle, "an explicit mpv device uses the same stable key");
        player.m_mpvAudioDevice.clear();
        player.setPlatformAudioRoute(QStringLiteral("pulse/other"), QStringLiteral("Other"), true);
        player.m_mpvAudioDevices.insert(QStringLiteral("pipewire/other"), QStringLiteral("Other"));
        require(AudioFilters::activeChain(profile, player.audioFilterOutput()).isEmpty(),
            "an output change selects the new sink's default stack");
    }

    static void runSeekWatchdogContract(NativeAppWindow& window, PlaybackSource& source)
    {
        PlayerController player(&window, &source, nullptr, {});
        player.m_sessionActive = player.m_fileLoaded = player.m_seekDispatchReady = true;
        player.m_session.itemId = QStringLiteral("film");
        player.m_positionTracker.update(6);
        player.startProgressReporting();
        player.m_positionTracker.beginSeek(12);
        QMetaObject::invokeMethod(&player.m_seekWatchdogTimer, "timeout", Qt::DirectConnection);
        player.setPositionSeconds(12);
        QMetaObject::invokeMethod(&player.m_progressTimer, "timeout", Qt::DirectConnection);
        player.setVolume(player.volume() == 50 ? 51 : 50);
        changeStream(player);
        player.applyMpvPauseState(true);
        player.setPositionSeconds(12);
        player.applyMpvPauseState(false);
        player.setPositionSeconds(12);
        player.setPositionSeconds(12.02);
        player.setPositionSeconds(12.04);
        player.stop();
    }

    // A film that waits for data takes all the line gives, so what arrives
    // then is about what the line carries. That holds only for a file read as
    // it stands. Every player here waits and gets the same steady 4 Mbit/s.
    static void lineSeenOnlyByAFileThatWaits(NativeAppWindow& window)
    {
        using SpoolTests::require;
        struct Playing {
            const char *what;
            const char *method;
            bool live;
            bool paused;
            bool seeking;
            qint64 filmBitrate;
            bool seesTheLine;
            std::unique_ptr<MediaOriginSource> source = {};
            std::unique_ptr<PlayerController> player = {};
        };
        Playing playing[] = {
            { "a file that waits for data sees the line at its limit", "DirectPlay", false, false, false, 20'000'000,
                true },
            { "live television comes as it is broadcast: its waiting says nothing of the line", "DirectPlay", true,
                false, false, 20'000'000, false },
            { "a film the server repacks waits for the server as well", "DirectStream", false, false, false, 20'000'000,
                false },
            { "so does a film the server converts", "Transcode", false, false, false, 20'000'000, false },
            { "a paused film does not wait for data", "DirectPlay", false, true, false, 20'000'000, false },
            { "a jump waits for a new connection", "DirectPlay", false, false, true, 20'000'000, false },
            { "a film that waits although more arrives than it needs is not held up by the line", "DirectPlay", false,
                false, false, 2'000'000, false },
        };
        const QUrl origin(QStringLiteral("https://films.invalid"));
        for (Playing& one : playing) {
            one.source = std::make_unique<MediaOriginSource>(origin);
            one.player = std::make_unique<PlayerController>(&window, one.source.get(), nullptr, QString());
            PlayerController& player = *one.player;
            player.m_idleStreamingMemoryTimer.stop();
            player.m_idleMpvPreparationEnabled = false;
            player.m_sessionActive = player.m_fileLoaded = player.m_buffering = true;
            player.m_paused = one.paused;
            player.m_seeking = one.seeking;
            player.m_session.playMethod = QString::fromLatin1(one.method);
            player.m_session.live = one.live;
            player.m_session.sourceBitrate = one.filmBitrate;
            player.m_networkOrigin = origin;
        }
        const auto starved = [](const Playing& one) {
            qint64 rate = 0;
            for (const QVariantMap& sample : one.source->lineSamples)
                rate = std::max(rate, sample.value(QStringLiteral("starved-bits-per-second")).toLongLong());
            return rate;
        };
        // mpv's count of received bytes, as the player reads it: 500 bytes for
        // each millisecond that has passed, whenever the reading happens.
        QElapsedTimer clock;
        clock.start();
        // A film's first twenty seconds say nothing of the line, so this takes half a minute.
        while (starved(playing[0]) == 0 && clock.elapsed() < 45'000) {
            for (Playing& one : playing) {
                char name[] = "copy-in-bytes";
                char *names[] = { name };
                mpv_node count {};
                count.format = MPV_FORMAT_INT64;
                count.u.int64 = clock.elapsed() * 500;
                mpv_node_list fields {};
                fields.num = 1;
                fields.values = &count;
                fields.keys = names;
                mpv_node metrics {};
                metrics.format = MPV_FORMAT_NODE_MAP;
                metrics.u.list = &fields;
                mpv_event_property property { "curl-transport-metrics", MPV_FORMAT_NODE, &metrics };
                mpv_event reply { MPV_EVENT_GET_PROPERTY_REPLY, 0, 0x6375726c73746174ULL, &property };
                one.player->handleMpvEvent(&reply, one.player->m_mpvEventGeneration, nullptr, {});
                QCoreApplication::processEvents();
            }
            SpoolTests::turn(250);
        }
        for (Playing& one : playing) {
            const qint64 rate = starved(one);
            require(!one.source->lineSamples.empty()
                    && one.source->lineSamples.back().value(QStringLiteral("delivered-bits-per-second")).toLongLong()
                        > 3'000'000,
                "whatever plays, what arrived is told as what the line carries at least");
            require(one.seesTheLine ? rate > 3'000'000 && rate < 5'000'000 : rate == 0, one.what);
            one.player->m_sessionActive = false;
        }
    }

    static void runEndedConversionSeekContract(NativeAppWindow& window)
    {
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_sessionActive = player.m_fileLoaded = player.m_paused = true;
        player.m_session.itemId = QStringLiteral("film");
        player.m_session.playMethod = QStringLiteral("Transcode");
        qint64 replacement = -1;
        QObject::connect(&player, &PlayerController::playbackSeekOutsideStream, &player,
            [&](const QString&, qint64 ticks) { replacement = ticks; });
        player.seek(80);
        // mpv can clear seeking for the initial load while the jump still waits for its first restart.
        player.m_seeking = false;
        player.noteConversionEnded();
        SpoolTests::require(replacement == 800'000'000, "a paused jump still needs its new conversion before restart");
    }

    static void runInterruptedSeekContract(NativeAppWindow& window, PlaybackSource& source)
    {
        using SpoolTests::require;
        PlayerController player(&window, &source, nullptr, {});
        player.m_sessionActive = player.m_fileLoaded = player.m_seekDispatchReady = true;
        player.m_session.itemId = QStringLiteral("film");
        auto& clock = player.m_positionTracker;
        clock.setDuration(40.0);
        clock.update(6.0);
        player.startProgressReporting();
        // Let the restart queue its time-pos read. Supply just one sample.
        auto *handle = mpv_create();
        require(handle && mpv_set_option_string(handle, "config", "no") >= 0 && mpv_initialize(handle) >= 0
                && player.m_mpvLifecycle.adopt(MpvCore::own(handle), [](mpv_event *) { }),
            "interrupted seek fixture adopts an idle core");
        clock.beginSeek(39.0);
        clock.seekQueued(clock.issuedSeeks());
        clock.seekStarted();
        player.m_paused = true; // Paused while waiting for the seek's data.

        qint64 saved = -1;
        qint64 retry = -1;
        QObject::connect(
            &player, &PlayerController::playbackStopped, &player, [&](const QString&, qint64 ticks) { saved = ticks; });
        QObject::connect(&player, &PlayerController::playbackInterrupted, &player,
            [&](const QString&, qint64 ticks) { retry = ticks; });

        const auto generation = player.m_mpvEventGeneration;
        mpv_event restart { MPV_EVENT_PLAYBACK_RESTART, 0, 0, nullptr };
        player.handleMpvEvent(&restart, generation, nullptr, {});
        player.setPositionSeconds(39.0, true);
        player.reportForBackground();
        require(player.sampledPositionSeconds() == 39.0, "mpv reported the landed target once");
        mpv_event_end_file end {};
        end.reason = MPV_END_FILE_REASON_EOF;
        mpv_event eof { MPV_EVENT_END_FILE, 0, 0, &end };
        player.handleMpvEvent(&eof, generation, nullptr, {});
        require(retry == 390'000'000, "an interruption retries the jump");
        require(saved == 60'000'000, "an interrupted jump preserves the last played position");

        PlaybackSession session = player.m_session;
        session.startTimeTicks = retry;
        session.runtimeTicks = 400'000'000;
        for (int attempt = 2; attempt <= 3; ++attempt) {
            // Supply events synchronously before the replacement core opens.
            player.play(session, true, true);
            player.m_fileLoaded = player.m_seekDispatchReady = true;
            player.startProgressReporting();
            player.setPositionSeconds(39.0);
            player.reportForBackground();
            saved = retry = -1;
            player.handleMpvEvent(&eof, player.m_mpvEventGeneration, nullptr, {});
            require(retry == 390'000'000 && saved == 60'000'000, "a retry that breaks again preserves both positions");
        }
    }

    static void runParkedSeekContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        for (bool pending : { false, true }) {
            PlayerController player(&window, nullptr, nullptr, {});
            player.m_sessionActive = player.m_fileLoaded = true;
            player.m_session.itemId = QStringLiteral("film");
            player.m_positionTracker.update(6);
            player.m_paused = !pending;
            if (pending) {
                player.m_pauseCommandState = QStringLiteral("queued");
                player.m_pauseCommandTarget = true;
            }
            player.seek(39);
            auto& clock = player.m_positionTracker;
            player.m_pendingSeek = false;
            player.m_seekDispatchReady = true;
            clock.seekQueued(clock.issuedSeeks());
            clock.seekStarted();
            mpv_event restart { MPV_EVENT_PLAYBACK_RESTART, 0, 0, nullptr };
            player.handleMpvEvent(&restart, player.m_mpvEventGeneration, nullptr, {});
            player.setPositionSeconds(39);
            qint64 saved = -1;
            QObject::connect(&player, &PlayerController::playbackStopped, &player,
                [&](const QString&, qint64 ticks) { saved = ticks; });
            player.stopWithReason(QStringLiteral("app-shutdown"));
            require(saved == 390'000'000, "closing keeps a jump made during a pause, even one pending in mpv");
        }
    }

    // A film whose core owes no answer is not given up.
    static void runRefusedQuestionContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        auto *handle = mpv_create();
        require(handle && mpv_set_option_string(handle, "config", "no") >= 0 && mpv_initialize(handle) >= 0,
            "an idle core starts");
        QSemaphore replies, resume;
        require(player.m_mpvLifecycle.adopt(MpvCore::own(handle),
                    [&](mpv_event *event) {
                        if (event->event_id == MPV_EVENT_GET_PROPERTY_REPLY) {
                            replies.release();
                            if (event->reply_userdata == 1)
                                resume.acquire();
                        }
                    }),
            "the player takes the core");
        // Park the reader on one reply before filling the queue. Otherwise
        // taking that first reply can make room for the filter command.
        require(mpv_get_property_async(handle, 1, "pause", MPV_FORMAT_FLAG) >= 0
                && replies.tryAcquire(1, SpoolTests::kHangGuardMs),
            "the reader holds the first reply");
        int queued = 0;
        int result;
        while ((result = mpv_get_property_async(handle, 0, "pause", MPV_FORMAT_FLAG)) >= 0)
            ++queued;
        require(result == MPV_ERROR_EVENT_QUEUE_FULL, "mpv refuses a question because the queue is full");
        player.m_sessionActive = true;
        for (int tick = 0; tick < 100; ++tick)
            player.checkMpvAnswers();
        require(player.m_sessionActive, "a full event queue does not end the film");
        // Nor does a filter that mpv would not take count as set.
        const auto before = player.m_audioFilterSerial;
        player.setAudioFilterChain({ QStringLiteral("anull"), {} });
        player.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
        player.refreshAudioFilters();
        require(player.m_appliedAudioFilter.isEmpty(), "a filter that mpv refused is not set");
        require(player.m_audioFilterSerial == before, "a refused submission cannot supersede an earlier reply");
        resume.release();
        require(replies.tryAcquire(queued, SpoolTests::kHangGuardMs), "the queue drains before the filter changes");
        SpoolTests::waitUntil(
            [&] {
                player.refreshAudioFilters();
                return player.m_audioFilterSerial > before;
            },
            "it is set once mpv takes it");
        // This fixture holds back mpv's replies. Deliver success for the add, then failure for the removal.
        const auto answer = [&](int error) {
            mpv_event reply { MPV_EVENT_COMMAND_REPLY, error, 0x6166000000000000ULL | player.m_audioFilterSerial,
                nullptr };
            player.handleMpvEvent(&reply, player.m_mpvEventGeneration, handle, {});
        };
        const auto added = player.m_audioFilterSerial;
        player.setAudioFilterChain({});
        require(player.m_audioFilterSerial == added, "the removal waits for the pending add");
        answer(0);
        const auto installed = player.m_appliedAudioFilter;
        require(!installed.isEmpty() && player.m_audioFilterSerial == added + 1, "the add is confirmed before removal");
        answer(MPV_ERROR_COMMAND);
        require(player.m_appliedAudioFilter == installed, "refused removal leaves the confirmed filter in place");
        const auto refused = player.m_audioFilterSerial;
        player.refreshAudioFilters();
        require(player.m_audioFilterSerial == refused + 1, "the next refresh retries a refused removal");
        answer(0);
        require(player.m_appliedAudioFilter.isEmpty(), "a successful removal clears the filter");
        player.m_sessionActive = false;

        // Its late end would take the picture from the next film.
        player.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
        player.teardownMpv();
        require(player.m_retiringLimit.isForever(), "on a TV the next film waits for the last core to let go");
    }

    // What counts against a core that owes an answer, and what does not.
    static void runAliveContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        using WindowSystem = QWindowSystemInterface;
        PlayerController player(&window, nullptr, nullptr, {});
        auto *handle = mpv_create();
        require(handle && mpv_set_option_string(handle, "config", "no") >= 0 && mpv_initialize(handle) >= 0,
            "an idle core starts");
        QSemaphore reading;
        require(player.m_mpvLifecycle.adopt(MpvCore::own(handle),
                    [&, generation = player.m_mpvEventGeneration](mpv_event *event) {
                        reading.acquire();
                        // The answers themselves are left out.
                        if (event->event_id == MPV_EVENT_COMMAND_REPLY)
                            player.handleMpvEvent(event, generation, handle, {});
                    }),
            "the player takes the core");
        const auto check = [&](int times) {
            for (int tick = 0; tick < times; ++tick)
                player.checkMpvAnswers();
            return player.m_sessionActive;
        };
        const auto restore = qScopeGuard([] {
            WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
        });
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
        player.m_sessionActive = true;
        require(check(14), "a core may owe an answer for a while");
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationHidden);
        require(check(100), "nothing counts while nobody sees the app");
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
        require(check(14), "it begins anew once the app is back");
        // As after a computer that slept, or a process that was stopped.
        QThread::msleep(4500);
        require(check(14), "it begins anew after a sleep");
        const char *nothing[] = { "ignore", nullptr };
        mpv_command_async(handle, 0, nothing);
        reading.release(100000);
        SpoolTests::waitUntil([&] { return player.m_aliveMisses == 0; }, "whatever mpv does next begins it anew");
        player.m_sessionActive = false;
        player.teardownMpv();
    }

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    // First the last core takes its time, then the settings of the next do.
    static void runSlowStartContract(NativeAppWindow& window, const QString& film)
    {
        using SpoolTests::require;
        QTemporaryDir directory;
        const QByteArray config = QFile::encodeName(directory.filePath(QStringLiteral("mpv.conf")));
        require(::mkfifo(config.constData(), 0600) == 0, "the settings are on a disk that does not answer");
        std::promise<void> unloaded;
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
        player.m_retiringMpv = unloaded.get_future().share();
        player.m_retiringLimit = QDeadlineTimer(QDeadlineTimer::Forever);
        PlaybackSession session;
        session.itemId = QStringLiteral("slow-start");
        session.itemType = QStringLiteral("Audio");
        session.url = QUrl::fromLocalFile(film).toString();
        player.play(session);
        const auto check = [&](int times) {
            for (int tick = 0; tick < times; ++tick)
                player.checkMpvAnswers();
            return player.m_sessionActive;
        };
        player.m_aliveTimer.stop();
        player.m_aliveCheckedMs = QDateTime::currentMSecsSinceEpoch();
        player.m_aliveMisses = 2;
        SpoolTests::waitUntil(
            [&] {
                if (player.m_aliveMisses != 1) {
                    player.m_aliveMisses = 1;
                    player.checkMpvAnswers();
                }
                return player.m_aliveMisses == 1;
            },
            "preparing certificates gives the last core its own time");
        require(check(14), "the last core may take its time");
        unloaded.set_value();
        int settings = -1;
        SpoolTests::waitUntil(
            [&] { return settings >= 0 || (settings = ::open(config.constData(), O_WRONLY | O_NONBLOCK)) >= 0; },
            "the next core reads its settings");
        require(check(14), "each step of a start has its own time");
        require(!check(4), "one that never ends is still given up");
        ::close(settings);
        player.teardownMpv();
    }
#endif

#if defined(__GLIBC__) && !defined(SPOOL_WEBOS)
    static void runReplacementTrimContract(NativeAppWindow& window, const QString& film)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        static std::atomic_int trims;
        trims = 0;
        const auto previous = qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString& message) {
            if (message == QLatin1String("player: trimming after replacement"))
                ++trims;
        });
        const auto restore = qScopeGuard([previous] { qInstallMessageHandler(previous); });
        const auto tick = [&] {
            player.m_openingTimer.stop();
            QMetaObject::invokeMethod(&player.m_openingTimer, "timeout", Qt::DirectConnection);
        };
        PlaybackSession session;
        session.itemType = QStringLiteral("Audio");
        session.url = QUrl::fromLocalFile(film).toString();
        const auto play = [&](const QString& id) {
            session.itemId = id;
            player.play(session);
            require(!player.m_openingTimer.isActive(), "opening a file cancels the previous check");
            SpoolTests::waitUntil(
                [&] { return player.playbackStarted() && player.positionAdvancing(); }, "the replacement is playing");
        };
        play(QStringLiteral("first"));
        tick();
        require(trims == 0, "the first play has nothing to reclaim");
        play(QStringLiteral("second"));
        require(trims == 0 && player.m_openingTimer.isActive(), "a replacement waits beyond playback restart");
        player.m_buffering = true;
        tick();
        require(trims == 0 && player.m_openingTimer.isActive(), "a buffering player waits again");
        player.m_buffering = false;
        tick();
        tick();
        require(trims == 1, "steady playback requests exactly one trim");

        play(QStringLiteral("third"));
        player.stop();
        tick();
        require(trims == 1 && !player.m_openingTimer.isActive() && player.m_mpvTeardownTimer.isActive(),
            "an early stop leaves trimming to teardown");
        session.url = QUrl::fromLocalFile(film + QStringLiteral(".missing")).toString();
        player.play(session);
        SpoolTests::waitUntil([&] { return !player.sessionActive(); }, "the missing file fails to start");
        tick();
        require(trims == 1 && !player.m_openingTimer.isActive(), "a failed start never trims during playback");
        session.url = QUrl::fromLocalFile(film).toString();
        play(QStringLiteral("again"));
        play(QStringLiteral("last"));
        require(player.m_openingTimer.isActive(), "the last replacement has a check pending");
        player.prepareForShutdown();
        require(!player.m_openingTimer.isActive(), "quitting cancels the check");
        tick();
        require(trims == 1 && !player.m_openingTimer.isActive(), "quitting cancels a pending trim");
    }
#endif

    // The next channel while the player still prepares for the last one.
    static void runReleasedChannelContract(NativeAppWindow& window, const QString& film)
    {
        using SpoolTests::require;
        std::promise<void> unloaded;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_retiringMpv = unloaded.get_future().share();
        player.m_retiringLimit = QDeadlineTimer(QDeadlineTimer::Forever);
        PlaybackSession session;
        session.itemId = QStringLiteral("channel");
        session.itemType = QStringLiteral("Audio");
        session.url = QUrl::fromLocalFile(film).toString();
        session.live = true;
        player.play(session);
        require(player.m_mpvPreparation && !player.m_mpvLifecycle.handle(), "the channel waits for its core");
        player.releaseLiveStream();
        unloaded.set_value();
        SpoolTests::waitUntil([&] { return !player.m_mpvPreparation; }, "the core is ready");
        QCoreApplication::processEvents();
        require(!player.m_mpvLifecycle.handle(), "a channel that was let go does not start after all");
        player.stop();
        player.teardownMpv();
    }

    // A start that fails has mpv's last words read on the way.
    static void runLastWordsContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        auto *handle = mpv_create();
        require(handle && mpv_set_option_string(handle, "config", "no") >= 0 && mpv_initialize(handle) >= 0,
            "an idle core starts");
        player.setMpvLogLevel(QStringLiteral("info"));
        mpv_request_log_messages(handle, "info");
        const char *say[] = { "print-text", "GET with X-Sign-In: made-up-secret, and more", nullptr };
        require(mpv_command(handle, say) >= 0, "mpv logs what it sends");
        static std::atomic_bool logged, leaked;
        logged = leaked = false;
        const auto earlier = qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString& message) {
            if (message.contains(QLatin1String("and more")))
                logged = true;
            if (message.contains(QLatin1String("made-up-secret")))
                leaked = true;
        });
        mpv_event_end_file nothing {};
        nothing.reason = MPV_END_FILE_REASON_ERROR;
        nothing.error = MPV_ERROR_NOTHING_TO_PLAY;
        mpv_event end {};
        end.event_id = MPV_EVENT_END_FILE;
        end.data = &nothing;
        player.handleMpvEvent(&end, player.m_mpvEventGeneration, handle, "X-Sign-In: made-up-secret");
        QCoreApplication::processEvents();
        qInstallMessageHandler(earlier);
        MpvCore::own(handle);
        require(logged, "the last words are in the log");
        require(!leaked, "without what signs the viewer in");
    }

    // Back right after a jump: the restart has come, mpv's clock has not.
    // Its length can still be on the way, or never come.
    static void runLandingContract(NativeAppWindow& window, const QString& film, bool lengthKnown)
    {
        using SpoolTests::require;
        using SpoolTests::waitUntil;
        PlayerController player(&window, nullptr, nullptr, {});
        // The real output of a Mac without a sound device can leave the clock at the start. The film's
        // folder names a silent one: the audio output setting takes only what the platform lists.
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, QFileInfo(film).path() });
        PlaybackSession session;
        session.itemId = QStringLiteral("landing");
        session.itemType = QStringLiteral("Audio");
        session.url = QUrl::fromLocalFile(film).toString();
        player.play(session);
        waitUntil([&] { return player.fileLoaded(); }, "the film loads");
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
        require(mpvProperty(player, "ao") == "null", "the film plays without the real sound output");
#endif
        waitUntil([&] { return player.sampledPositionSeconds().value_or(0) > 0.3; }, "the film plays");
        qint64 saved = -1;
        bool left = false;
        QObject::connect(
            &player, &PlayerController::playbackStopped, &player, [&](const QString&, qint64 ticks) { saved = ticks; });
        player.seek(12);
        QObject::connect(&player, &PlayerController::playbackStateChanged, &player, [&] {
            const auto& clock = player.m_positionTracker;
            if (left || player.m_seeking || clock.seekInFlight() || clock.hasPlaybackPosition())
                return;
            left = true;
            player.m_mpvDurationKnown = lengthKnown;
            player.stop();
        });
        waitUntil([&] { return left; }, "the jump lands");
        require(saved >= 115'000'000 && saved <= 130'000'000, "leaving right after a jump saves where it landed");
        player.teardownMpv();
    }

    static void runResumeEofContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        QSemaphore positionReply;
        bool completedWithoutAdvance = false;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_sessionActive = true;
        player.m_fileLoaded = true;
        player.m_seekDispatchReady = true;
        player.m_session.runtimeTicks = 200'000'000;
        player.m_positionTracker.setDuration(20.0);
        player.m_positionTracker.update(19.75);
        player.setScrubbing(true);

        QObject::connect(&player, &PlayerController::playbackStopped, &player,
            [&](const QString&, qint64 ticks, bool watched, bool reachedEnd, quint64, bool autoAdvanceAllowed) {
                completedWithoutAdvance
                    = watched && reachedEnd && !autoAdvanceAllowed && ticks == player.m_session.runtimeTicks;
            });

        // An unpause refresh can reach libmpv after it has discarded the
        // playback clock. An idle core produces the same unavailable reply.
        auto *handle = mpv_create();
        require(handle && mpv_set_option_string(handle, "config", "no") >= 0 && mpv_initialize(handle) >= 0,
            "EOF replay fixture initializes an idle core");
        const quint64 generation = player.m_mpvEventGeneration;
        require(player.m_mpvLifecycle.adopt(MpvCore::own(handle),
                    [&player, &positionReply, generation, handle](mpv_event *event) {
                        player.handleMpvEvent(event, generation, handle, {});
                        if (event->event_id == MPV_EVENT_GET_PROPERTY_REPLY) {
                            require(event->error == MPV_ERROR_PROPERTY_UNAVAILABLE,
                                "the idle core has no playback position");
                            positionReply.release();
                        }
                    }),
            "EOF replay fixture adopts the idle core");
        player.requestMpvPositionRefresh("EOF replay");
        require(positionReply.tryAcquire(1, 10000), "the unavailable time-pos reply arrives before EOF is handled");
        QCoreApplication::sendPostedEvents(&player);

        mpv_event_end_file endFile {};
        endFile.reason = MPV_END_FILE_REASON_EOF;
        mpv_event eof { MPV_EVENT_END_FILE, 0, 0, &endFile };
        player.handleMpvEvent(&eof, generation, handle, {});
        require(completedWithoutAdvance, "an unavailable time-pos reply preserves a clean EOF during a scrub");
    }

    // A live stream's EOF is a dropped connection: it rejoins the channel
    // and is never a finished, watched item with a resume point. The same
    // EOF without a duration on demand stays the item finishing.
    static void runLiveEofContract(NativeAppWindow& window, int error, bool nearEnd = false)
    {
        using SpoolTests::require;
        for (const bool live : { true, false }) {
            PlayerController player(&window, nullptr, nullptr, {});
            player.m_sessionActive = true;
            player.m_fileLoaded = true;
            player.m_seekDispatchReady = true;
            player.m_session.itemId = QStringLiteral("channel-or-film");
            player.m_session.live = live;
            player.m_session.url = QStringLiteral("https://media.example/stream");
            if (nearEnd) {
                player.m_positionTracker.setDuration(96.0);
                player.m_positionTracker.update(90.0);
            }
            player.m_positionTracker.update(95.0);

            int checkpoints = 0;
            int interruptions = 0;
            qint64 interruptedTicks = -1;
            bool stopped = false;
            bool stoppedWatched = true;
            bool stoppedAtEnd = false;
            bool advance = false;
            QObject::connect(&player, &PlayerController::playbackCheckpoint, &player,
                [&](const QString&, qint64, qint64, bool) { ++checkpoints; });
            QObject::connect(&player, &PlayerController::playbackInterrupted, &player,
                [&](const QString&, qint64 ticks, bool, std::optional<bool>, bool) {
                    ++interruptions;
                    interruptedTicks = ticks;
                });
            QObject::connect(&player, &PlayerController::playbackStopped, &player,
                [&](const QString&, qint64, bool watched, bool reachedEnd, quint64, bool autoAdvanceAllowed) {
                    advance = autoAdvanceAllowed;
                    stopped = true;
                    stoppedWatched = watched;
                    stoppedAtEnd = reachedEnd;
                });

            auto *handle = mpv_create();
            require(handle && mpv_set_option_string(handle, "config", "no") >= 0 && mpv_initialize(handle) >= 0,
                "live EOF fixture initializes an idle core");
            const quint64 generation = player.m_mpvEventGeneration;
            require(player.m_mpvLifecycle.adopt(MpvCore::own(handle),
                        [&player, generation, handle](
                            mpv_event *event) { player.handleMpvEvent(event, generation, handle, {}); }),
                "live EOF fixture adopts the idle core");
            mpv_event_end_file endFile {};
            endFile.reason = error ? MPV_END_FILE_REASON_ERROR : MPV_END_FILE_REASON_EOF;
            endFile.error = error;
            mpv_event eof { MPV_EVENT_END_FILE, 0, 0, &endFile };
            player.handleMpvEvent(&eof, generation, handle, {});
            QCoreApplication::sendPostedEvents(&player);

            require(stopped, "an EOF ends the session");
            if (live) {
                require(interruptions == 1 && interruptedTicks == 0,
                    "a dropped live stream reconnects to the channel's live edge");
                require(checkpoints == 0 && !stoppedWatched && !stoppedAtEnd,
                    "a live stream leaves no resume point and is never watched");
            } else if (nearEnd) {
                require(interruptions == 0 && stoppedAtEnd && stoppedWatched && advance,
                    "a read failure in the final second marks the episode watched and allows the next one");
            } else if (error) {
                require(interruptions == 1 && interruptedTicks > 0 && !stoppedAtEnd && !stoppedWatched,
                    "a network read error after load resumes a film instead of marking it finished");
            } else {
                require(interruptions == 0 && stoppedAtEnd && stoppedWatched && checkpoints == 1,
                    "an on-demand EOF without a duration is still the item finishing");
            }
        }
    }

    // A link from the viewer ends the same way: its file's tail is not the film.
    static void runLocalTailContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        for (const bool nearEnd : { true, false }) {
            PlayerController player(&window, nullptr, nullptr, {});
            player.m_sessionActive = player.m_fileLoaded = player.m_seekDispatchReady = true;
            player.m_localPlaylist = true;
            player.m_localEntryId = 1;
            player.m_session.url = QStringLiteral("https://media.example/film.mkv");
            player.m_positionTracker.setDuration(nearEnd ? 96.0 : 5000.0);
            player.m_positionTracker.update(90.0);
            player.m_positionTracker.update(95.0);
            auto *handle = mpv_create();
            require(handle && mpv_set_option_string(handle, "config", "no") >= 0 && mpv_initialize(handle) >= 0
                    && player.m_mpvLifecycle.adopt(MpvCore::own(handle), [](mpv_event *) { }),
                "the link's core is idle");
            std::optional<bool> completed;
            QObject::connect(&player, &PlayerController::localEntryEnded, &player,
                [&](const QString&, qint64, bool whole) { completed = whole; });
            mpv_event_end_file end {};
            end.reason = MPV_END_FILE_REASON_ERROR;
            end.error = MPV_ERROR_NETWORK;
            mpv_event event { MPV_EVENT_END_FILE, 0, 0, &end };
            player.handleMpvEvent(&event, player.m_mpvEventGeneration, handle, {});
            QCoreApplication::sendPostedEvents(&player);
            if (nearEnd)
                require(completed == true && player.errorText().isEmpty(),
                    "a read failure in the final second of a link is its end");
            else
                require(
                    completed != true && !player.errorText().isEmpty(), "one in the middle is still a broken stream");
        }
    }

    // A play is resolved against a server before its file is known. Told
    // where media will come from, the prepared core must ask that server for
    // a connection at once, and must still be the core the play adopts.
    static void runPreconnectContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        QTcpServer origin;
        QByteArray request;
        require(origin.listen(QHostAddress::LocalHost), "the media origin fixture listens");
        QObject::connect(&origin, &QTcpServer::newConnection, &origin, [&] {
            QTcpSocket *socket = origin.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&request, socket] {
                request += socket->readAll();
                if (request.endsWith("\r\n\r\n"))
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
            });
        });
        MediaOriginSource source(QUrl(QStringLiteral("http://127.0.0.1:%1").arg(origin.serverPort())));
        PlayerController player(&window, &source, nullptr, {});
        player.m_idleStreamingMemoryTimer.stop();
        player.m_idleMpvPreparationEnabled = false;
        player.prepareMpvAsync(false, false);
        QElapsedTimer deadline;
        deadline.start();
        while (!player.m_idleMpvHandle && deadline.elapsed() < 10000)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        mpv_handle *prepared = player.m_idleMpvHandle;
        require(prepared, "the preconnect fixture prepares an idle core");

        // The fixture's core has no video surface, which is what an audio
        // play asks for: it is kept, and connects.
        const auto connected = [&] {
            deadline.restart();
            while (!request.endsWith("\r\n\r\n") && deadline.elapsed() < 10000)
                QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            return request.startsWith("HEAD / HTTP/1.1\r\n");
        };
        // A name that could lead home, and that nobody vouched for, is left to
        // the load, which refuses it there.
        HomeNetwork::setLookup([](const QString&, QObject *, auto found) {
            QHostInfo info;
            info.setAddresses({ QHostAddress("203.0.113.7"), QHostAddress("192.168.1.1") });
            found(info);
        });
        emit source.mediaOriginWanted(QUrl(QStringLiteral("https://both.invalid")), QStringLiteral("Audio"));
        require(HomeNetwork::locate(QUrl(QStringLiteral("https://both.invalid"))).isFinished()
                || SpoolTests::waitForCondition(
                    [] { return HomeNetwork::locate(QUrl(QStringLiteral("https://both.invalid"))).isFinished(); }),
            "the name has its answer");
        QCoreApplication::processEvents();
        constexpr quint64 marker = 1;
        mpv_get_property_async(prepared, marker, "mpv-version", MPV_FORMAT_STRING);
        deadline.restart();
        for (bool marked = false; !marked && deadline.elapsed() < 10000;) {
            const mpv_event *event = mpv_wait_event(prepared, 0.01);
            marked = event->event_id == MPV_EVENT_GET_PROPERTY_REPLY && event->reply_userdata == marker;
            require(marked || event->event_id != MPV_EVENT_GET_PROPERTY_REPLY,
                "no connection is opened ahead to a name that could lead home");
        }
        HomeNetwork::setLookup({});
        emit source.mediaOriginWanted(source.mediaOrigin(), QStringLiteral("Audio"));
        require(connected(), "the prepared core connects to the origin a play will use");
        require(player.m_idleMpvHandle == prepared, "the core that connected is the one the play adopts");
        // The player asks an adopted core for its audio devices ahead of the
        // load, and mpv starts its audio backends' device watchers to answer.
        // A waiting core has been asked once already.
        bool listed = false;
        deadline.restart();
        while (!listed && deadline.elapsed() < 10000) {
            const mpv_event *event = mpv_wait_event(prepared, 0.01);
            listed = event->event_id == MPV_EVENT_GET_PROPERTY_REPLY
                && qstrcmp(static_cast<const mpv_event_property *>(event->data)->name, "audio-device-list") == 0;
        }
        require(listed, "the waiting core lists its audio devices before a play adopts it");
        require(!player.m_unclaimedCoreTimer.isActive(),
            "a core that was waiting before the play was named is not given up with the play");

        // The core that waits since launch can outlast several pages.
        QTcpServer other;
        require(other.listen(QHostAddress::LocalHost), "another account's media server listens");
        emit source.mediaOriginWanted(
            QUrl(QStringLiteral("http://127.0.0.1:%1").arg(other.serverPort())), QStringLiteral("Audio"));
        SpoolTests::waitUntil(
            [&] { return other.hasPendingConnections(); }, "a film from another server connects there");
        request.clear();
        emit source.mediaOriginWanted(source.mediaOrigin(), QStringLiteral("Audio"));
        require(connected(), "going back to the first server connects there again");
        player.destroyIdleMpv("test");

        // Later plays find no core waiting: the one they need is built when
        // the origin is named, and connects as soon as it is up.
        request.clear();
        emit source.mediaOriginWanted(source.mediaOrigin(), QStringLiteral("Audio"));
        require(connected(), "a core built for the coming play connects to its origin");
        require(player.m_idleMpvHandle && !player.m_idleMpvNeedsVideoSurface,
            "the core built for an audio play waits for it, without a video surface");

        // A play would discard a waiting core of the wrong kind, and its
        // connection with it. The right one is built before the play asks.
        request.clear();
        emit source.mediaOriginWanted(source.mediaOrigin(), QStringLiteral("Movie"));
        require(connected(), "a core rebuilt for a play of another kind connects to its origin");
        require(player.m_idleMpvHandle && player.m_idleMpvNeedsVideoSurface,
            "a video play finds a core with a video surface waiting");
        player.destroyIdleMpv("test");

        // Only a web server can be connected to ahead, and nothing is built
        // for a play from anywhere else.
        request.clear();
        emit source.mediaOriginWanted(QUrl(QStringLiteral("file:///media")), QStringLiteral("Audio"));
        require(!player.m_mpvPreparation && !player.m_idleMpvHandle,
            "a play that will not fetch over HTTP builds no core ahead");

        // A play that arrives while its core is still being built loads the
        // moment the core is up. A connection opened then would only stand in
        // the load's way.
        bool loading = false;
        emit source.mediaOriginWanted(source.mediaOrigin(), QStringLiteral("Audio"));
        require(player.m_mpvPreparation && !player.m_idleMpvHandle, "the core for the coming play is being built");
        player.m_mpvPreparationContinuation = [&loading] { loading = true; };
        deadline.restart();
        while (!loading && deadline.elapsed() < 10000)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        require(loading, "the waiting play gets its core");
        deadline.restart();
        while (request.isEmpty() && deadline.elapsed() < 500)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        require(request.isEmpty(), "a play already waiting for its core is not connected ahead of");
        player.destroyIdleMpv("test");

        // The play may never start: its source can fail to resolve it, and
        // the viewer can leave. Between plays the player holds no core, so
        // the one built for that play is given up.
        emit source.mediaOriginWanted(source.mediaOrigin(), QStringLiteral("Audio"));
        require(connected() && player.m_idleMpvHandle, "a core is built for the play and waits");
        deadline.restart();
        while (player.m_idleMpvHandle && deadline.elapsed() < 20000)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        require(!player.m_idleMpvHandle && !player.m_mpvPreparation,
            "a core built for a play that never starts is given up");

        request.clear();
        emit source.mediaOriginWanted(source.mediaOrigin(), QStringLiteral("Audio"));
        require(connected() && player.m_idleMpvHandle, "a core waits with its connection");
        player.m_mediaConnectionFresh = {};
        emit source.mediaOriginWanted(source.mediaOrigin(), QStringLiteral("Audio"));
        require(!player.m_mediaConnectionFresh.hasExpired(),
            "a connection the server may have closed by now is made again");
        player.destroyIdleMpv("test");
    }

    // mpv announces a loaded file before it seeks to the requested start, and
    // its clock reads 0 until that seek runs. A stop in between must keep the
    // viewer's resume point and cannot count as watched.
    static void runUnconfirmedStartContract(NativeAppWindow& window, const QString& path)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_sessionActive = true;
        player.m_session.itemId = QStringLiteral("unconfirmed-start");
        player.m_session.runtimeTicks = 200'000'000;
        player.m_positionTracker.reset(18.25);
        player.m_positionTracker.setDuration(20.0);

        // A real core holding the file paused at 0 stands in for the core
        // between its file-loaded event and the start seek. The controller has
        // not seen the first playback restart yet, so that event stays back.
        auto *handle = mpv_create();
        require(handle && mpv_set_option_string(handle, "config", "no") >= 0
                && mpv_set_option_string(handle, "ao", "null") >= 0
                && mpv_set_option_string(handle, "pause", "yes") >= 0 && mpv_initialize(handle) >= 0,
            "unconfirmed start fixture initializes a paused core");
        const quint64 generation = player.m_mpvEventGeneration;
        require(player.m_mpvLifecycle.adopt(MpvCore::own(handle),
                    [&player, generation, handle](mpv_event *event) {
                        if (event->event_id != MPV_EVENT_FILE_LOADED && event->event_id != MPV_EVENT_PLAYBACK_RESTART)
                            player.handleMpvEvent(event, generation, handle, {});
                    }),
            "unconfirmed start fixture adopts the core");
        const QByteArray file = path.toUtf8();
        const char *load[] = { "loadfile", file.constData(), nullptr };
        require(mpv_command(handle, load) >= 0, "unconfirmed start fixture loads its file");
        QElapsedTimer loading;
        loading.start();
        double nativePosition = -1.0;
        while (!(mpv_get_property(handle, "time-pos", MPV_FORMAT_DOUBLE, &nativePosition) >= 0 && nativePosition == 0.0)
            && loading.elapsed() < 10000)
            QThread::msleep(5);
        require(nativePosition == 0.0, "the loaded core's clock reads 0 before any start seek");

        mpv_event loaded { MPV_EVENT_FILE_LOADED, 0, 0, nullptr };
        player.handleMpvEvent(&loaded, generation, handle, {});
        QCoreApplication::sendPostedEvents(&player);
        require(player.fileLoaded() && !player.m_progressTimer.isActive(),
            "opening the file cannot report a play before its first picture or sound");

        double zero = 0.0;
        mpv_event_property timePos { "time-pos", MPV_FORMAT_DOUBLE, &zero };
        mpv_event change { MPV_EVENT_PROPERTY_CHANGE, 0, 0, &timePos };
        player.handleMpvEvent(&change, generation, handle, {});
        QCoreApplication::sendPostedEvents(&player);
        require(player.positionSeconds() == 18.25 && !player.sampledPositionSeconds(),
            "mpv's clock before the start seek does not replace the requested start");

        int stops = 0;
        qint64 stoppedTicks = -1;
        bool watched = true;
        QObject::connect(&player, &PlayerController::playbackStopped, &player,
            [&](const QString&, qint64 ticks, bool isWatched, bool, quint64, bool) {
                ++stops;
                stoppedTicks = ticks;
                watched = isWatched;
            });
        player.stop();
        require(stops == 1 && stoppedTicks == 182'500'000 && !watched,
            "a stop before the start seek lands keeps the resume point and is not watched");
    }

    static size_t segmentCount(const PlayerController& player)
    {
        return player.m_session.segments.size();
    }

    static QByteArray mpvProperty(const PlayerController& player, const char *name)
    {
        auto *handle = player.m_mpvLifecycle.handle();
        // A direct read overtakes what the player has queued.
        if (handle)
            settle(handle);
        char *value = handle ? mpv_get_property_string(handle, name) : nullptr;
        const QByteArray result(value);
        mpv_free(value);
        return result;
    }

    static void runUserConfigPreparedTls(NativeAppWindow& window, const QString& configDirectory)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_idleStreamingMemoryTimer.stop();
        player.m_idleMpvPreparationEnabled = false;
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, configDirectory });
        player.prepareMpvAsync(false, false);
        QElapsedTimer deadline;
        deadline.start();
        while (!player.m_idleMpvHandle && deadline.elapsed() < 10000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(1);
        }
        require(player.m_idleMpvHandle, "a user-config core prepares");
        // Before any per-load write: a queued set that fails later must find
        // verification already on, whatever the user's mpv.conf asked for.
        char *verify = mpv_get_property_string(player.m_idleMpvHandle, "tls-verify");
        const QByteArray value(verify);
        mpv_free(verify);
        require(value == "yes", "a prepared core verifies certificates even when mpv.conf turns it off");
        player.destroyIdleMpv("test");
    }

    static int64_t forwardCacheBytes(const PlayerController& player)
    {
        int64_t bytes = 0;
        auto *handle = player.m_mpvLifecycle.handle();
        SpoolTests::require(handle && mpv_get_property(handle, "demuxer-max-bytes", MPV_FORMAT_INT64, &bytes) >= 0,
            "the active core reports its forward cache limit");
        return bytes;
    }

    static void runIdleMemoryContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        using WindowSystem = QWindowSystemInterface;
        // A fast probe can finish inside show(). Keep each sample pending
        // until we have checked that the transition started it.
        QSemaphore release;
        player.m_memoryProbe = [&] {
            release.acquire();
            return PlatformStreamingMemoryState {};
        };
        require(!player.m_idleStreamingMemoryTimer.isActive(), "a hidden window has no idle memory timer");
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
        require(!player.m_memorySamplePending, "activation alone cannot sample a hidden window");
        window.show();
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
        require(player.m_idleStreamingMemoryTimer.isActive() && player.m_memorySamplePending,
            "a visible active window samples immediately and starts the idle timer");
        release.release();
        SpoolTests::waitUntil([&] { return !player.m_memorySamplePending; }, "the first idle sample returns");
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationInactive);
        require(!player.m_idleStreamingMemoryTimer.isActive(), "the idle timer stops in the background");
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
        require(player.m_idleStreamingMemoryTimer.isActive() && player.m_memorySamplePending,
            "returning to the foreground takes a sample without waiting five seconds");
        window.hide();
        require(!player.m_idleStreamingMemoryTimer.isActive(), "hiding the window stops idle samples");
        release.release();
        SpoolTests::waitUntil([&] { return !player.m_memorySamplePending; }, "the foreground sample returns");
    }

    static void runCacheLogContract(NativeAppWindow& window, const QString& film)
    {
        using SpoolTests::require;
        constexpr qint64 mib = 1024LL * 1024;
        PlayerController player(&window, nullptr, nullptr, {});
        static std::atomic_int reports;
        reports = 0;
        const auto previous = qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString& message) {
            if (message.startsWith(QLatin1String("player: demuxer cache target")))
                ++reports;
        });
        player.applyDemuxerCacheTarget({ 100 * mib, 40 * mib }, false);
        player.applyDemuxerCacheTarget({ 101 * mib, 40 * mib }, false);
        player.applyDemuxerCacheTarget({ 124 * mib, 49 * mib }, false);
        require(reports == 1 && player.m_activeDemuxerTarget.forwardBytes == 124 * mib,
            "small changes update the cache without filling the log");
        player.applyDemuxerCacheTarget({ 125 * mib, 40 * mib }, false);
        require(reports == 2, "a quarter increase since the last report is logged");
        player.applyDemuxerCacheTarget({ 125 * mib, 30 * mib }, false);
        require(reports == 3, "a quarter decrease in the back cache is logged");
        player.m_memoryProbe = [] { return PlatformStreamingMemoryState {}; };
        player.updateStreamingMemoryGrant();
        const int before = reports;
        PlaybackSession session;
        session.url = QUrl::fromLocalFile(film).toString();
        session.itemId = QStringLiteral("cache-log");
        session.itemType = QStringLiteral("Audio");
        player.play(session);
        qInstallMessageHandler(previous);
        require(reports == before + 1, "playback logs its cache target once even when unchanged");
        player.stop();
    }

    static void runBufferedRangeContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_sessionActive = player.m_fileLoaded = player.m_paused = true;
        player.m_session.timelineOriginTicks = 1000000000;
        player.m_timeline.setSession(player.m_session);
        char start[] = "start", end[] = "end", ranges[] = "seekable-ranges";
        char *keys[] = { start, end };
        char *stateKeys[] = { ranges };
        mpv_node bounds[] = { { { .double_ = 5 }, MPV_FORMAT_DOUBLE }, { { .double_ = 45 }, MPV_FORMAT_DOUBLE },
            { { .double_ = 70 }, MPV_FORMAT_DOUBLE }, { { .double_ = 85 }, MPV_FORMAT_DOUBLE } };
        mpv_node_list first { 2, bounds, keys }, second { 2, bounds + 2, keys };
        mpv_node entries[]
            = { { { .list = &first }, MPV_FORMAT_NODE_MAP }, { { .list = &second }, MPV_FORMAT_NODE_MAP } };
        mpv_node_list list { 1, entries, nullptr };
        mpv_node array { { .list = &list }, MPV_FORMAT_NODE_ARRAY };
        mpv_node_list state { 1, &array, stateKeys };
        mpv_node node { { .list = &state }, MPV_FORMAT_NODE_MAP };
        mpv_event_property property { "demuxer-cache-state", MPV_FORMAT_NODE, &node };
        mpv_event event { MPV_EVENT_GET_PROPERTY_REPLY, 0, 0x6475000000000000ULL, &property };
        const auto sample = [&](double position) {
            player.m_positionTracker.reset(position);
            player.m_demuxerUsagePending = true;
            player.requestBufferedRange();
            player.handleMpvEvent(&event, player.m_mpvEventGeneration, nullptr, {});
            QCoreApplication::sendPostedEvents(&player, QEvent::MetaCall);
            return player.bufferedRange();
        };
        require(sample(115) == QPointF(105, 145), "both cache endpoints include the conversion offset");
        player.m_seeking = true;
        require(sample(137) == QPointF(105, 145), "an inside jump keeps both endpoints");
        require(sample(174) == QPointF(105, 145), "an outside jump retains the old island while it exists");
        list.num = 0;
        require(sample(174) == QPointF(105, 145), "a seek without a complete keyframe interval does not blink");
        list.num = 2;
        require(sample(174) == QPointF(170, 185), "the new island replaces the old one without bridging the gap");
        player.m_seeking = false;
        list.num = 1;
        require(sample(174).isNull(), "evicted packets are no longer advertised");
        player.m_timeline.clear();
        require(sample(15) == QPointF(5, 45), "direct playback uses stream time");
        player.stop();
        require(player.bufferedRange().isNull(), "no cache survives the item");
    }

    static void runCacheContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        constexpr qint64 mib = 1024LL * 1024;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_idleStreamingMemoryTimer.stop();
        player.m_idleMpvPreparationEnabled = false;
        player.m_forwardCacheSizeMiB = 32;
        player.m_memoryProbe = [] { return PlatformStreamingMemoryState {}; };
        const auto waitPrepared = [&] {
            QElapsedTimer deadline;
            deadline.start();
            while (!player.m_idleMpvHandle && deadline.elapsed() < 10000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
                QThread::msleep(1);
            }
            require(player.m_idleMpvHandle, "preparation hands off its owned idle core");
        };
        const auto readPair = [&](StreamingCacheTarget expected) {
            int64_t forward = 0, back = 0;
            auto *core = player.m_mpvLifecycle.handle();
            require(core, "the prepared core is adopted");
            settle(core);
            require(mpv_get_property(core, "demuxer-max-bytes", MPV_FORMAT_INT64, &forward) >= 0
                    && mpv_get_property(core, "demuxer-max-back-bytes", MPV_FORMAT_INT64, &back) >= 0
                    && forward == expected.forwardBytes && back == expected.backBytes,
                "actual adopted core limits match the latest pair before media load");
        };
        player.applyDemuxerCacheTarget({ 512 * mib, 128 * mib }, false);
        player.prepareMpvAsync(false, false);
        player.applyDemuxerCacheTarget({ 32 * mib, 16 * mib }, false);
        waitPrepared();
        require(player.ensureMpv(false, false), "a pressure change during preparation survives adoption");
        readPair({ 32 * mib, 16 * mib });
        player.teardownMpv();
        player.prepareMpvAsync(false, false);
        waitPrepared();
        auto *readyCore = player.m_idleMpvHandle;
        player.applyDemuxerCacheTarget({ 64 * mib, 32 * mib }, false);
        require(player.ensureMpv(false, false) && player.m_mpvLifecycle.handle() == readyCore,
            "a changed floor refreshes the same ready speculative core without reinitialization");
        readPair({ 64 * mib, 32 * mib });
        player.teardownMpv();
        player.prepareMpvAsync(false, false);
        player.destroyIdleMpv("test cancellation");
        QElapsedTimer cancellation;
        cancellation.start();
        while (cancellation.elapsed() < 100) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(1);
        }
        require(!player.m_idleMpvHandle && !player.m_mpvPreparation,
            "cancelled preparation cannot publish an abandoned idle core");
        auto *handle = mpv_create();
        require(handle && mpv_set_option_string(handle, "config", "no") >= 0
                && mpv_set_option_string(handle, "vo", "null") >= 0 && mpv_set_option_string(handle, "ao", "null") >= 0
                && mpv_initialize(handle) >= 0,
            "cache application fixture initializes an idle core");
        player.applyDemuxerCacheTarget({ 512 * mib, 128 * mib }, false);
        player.writeDemuxerCacheTarget(handle);
        player.applyDemuxerCacheTarget({ 32 * mib, 16 * mib }, false);
        player.writeDemuxerCacheTarget(handle);
        settle(handle);
        int64_t forward = 0, back = 0;
        require(mpv_get_property(handle, "demuxer-max-bytes", MPV_FORMAT_INT64, &forward) >= 0
                && mpv_get_property(handle, "demuxer-max-back-bytes", MPV_FORMAT_INT64, &back) >= 0
                && forward == 32 * mib && back == 16 * mib,
            "the adopted core reports the current pair without a later memory sample");
        for (int reply = 0; reply < 2; ++reply)
            player.completeDemuxerCacheWrite(player.m_demuxerCacheSerial, 0);
        require(player.m_mpvLifecycle.adopt(MpvCore::own(handle), [](mpv_event *) { }), "test adopts cache core");
        int writes = 0;
        bool rejectBack = true;
        player.m_cachePropertyWriter = [&](mpv_handle *, quint64, const char *name, qint64) {
            ++writes;
            return rejectBack && QByteArray(name) == "demuxer-max-back-bytes" ? MPV_ERROR_PROPERTY_ERROR : 0;
        };
        player.applyDemuxerCacheTarget({ 64 * mib, 32 * mib }, true);
        const quint64 failedSerial = player.m_demuxerCacheSerial;
        player.completeDemuxerCacheWrite(failedSerial, 0);
        require(!player.m_appliedDemuxerTarget && player.m_demuxerCacheReplies == 0,
            "one failed property leaves the entire pair dirty");
        rejectBack = false;
        player.applyDemuxerCacheTarget({ 64 * mib, 32 * mib }, true);
        require(
            writes == 4 && player.m_demuxerCacheReplies == 2, "an unchanged target retries after an enqueue failure");
        player.completeDemuxerCacheWrite(failedSerial, 0);
        require(player.m_demuxerCacheReplies == 2, "stale completions cannot acknowledge a replacement update");
        player.completeDemuxerCacheWrite(player.m_demuxerCacheSerial, 0);
        require(!player.m_appliedDemuxerTarget, "one completion cannot acknowledge both cache limits");
        player.completeDemuxerCacheWrite(player.m_demuxerCacheSerial, MPV_ERROR_PROPERTY_ERROR);
        require(!player.m_appliedDemuxerTarget, "a completion error stays dirty");
        player.applyDemuxerCacheTarget({ 64 * mib, 32 * mib }, true);
        player.completeDemuxerCacheWrite(player.m_demuxerCacheSerial, 0);
        player.completeDemuxerCacheWrite(player.m_demuxerCacheSerial, 0);
        require(player.m_appliedDemuxerTarget == player.m_activeDemuxerTarget,
            "only both successful completions acknowledge the current pair");
        player.m_cachePropertyWriter = {};
        player.teardownMpv();
        require(!player.m_streamingMemoryTimer.isActive() && !player.m_appliedDemuxerTarget,
            "teardown retires pressure polling and per-core applied state");
    }

    // Reading free memory walks /proc and the cgroup tree. The periodic sample
    // does that off the interface thread, which lets it land after a change
    // that had to read in place -- and that change is the newer reading.
    static void runMemorySampleContract(NativeAppWindow& window)
    {
        using SpoolTests::require;
        constexpr qint64 gib = 1024LL * 1024 * 1024;
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_idleStreamingMemoryTimer.stop();
        player.m_idleMpvPreparationEnabled = false;
        player.m_streamingOptions.manualMemory = false;
        const auto settle = [&] {
            QElapsedTimer deadline;
            deadline.start();
            while (player.m_memorySamplePending && deadline.elapsed() < SpoolTests::kHangGuardMs) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
                QThread::msleep(1);
            }
            require(!player.m_memorySamplePending, "a periodic memory sample comes back");
        };
        settle();
        const auto plenty = [] { return PlatformStreamingMemoryState { 20 * gib, true, 32 * gib }; };
        {
            // The sample before a film loads counts at once, also after a film
            // that gave the network nothing.
            PlayerController next(&window, nullptr, nullptr, {});
            next.m_idleStreamingMemoryTimer.stop();
            next.m_idleMpvPreparationEnabled = false;
            next.m_streamingOptions.enabled = true;
            next.m_streamingOptions.manualMemory = false;
            next.m_sessionThreadedStreaming = false;
            next.m_forwardCacheSizeMiB = 64;
            next.m_memoryProbe = plenty;
            next.updateStreamingMemoryGrant();
            require(next.m_jointExtraGrantBytes == 0, "a film without several connections needs no share");
            PlaybackSession session;
            session.itemId = QStringLiteral("film");
            session.itemType = QStringLiteral("Audio");
            session.url = QStringLiteral("http://127.0.0.1:9/film.wav");
            next.play(session);
            require(next.sessionActive() && next.m_jointExtraGrantBytes > 0,
                "the next film's network has its share before it loads");
            next.teardownMpv();
        }
        player.m_forwardCacheSizeMiB = 64;
        player.m_previousMemoryCandidate = std::numeric_limits<qint64>::max();
        player.m_memoryProbe = plenty;
        player.updateStreamingMemoryGrant();
        require(player.m_jointExtraGrantBytes > 0, "much free memory gives the network a share");
        player.m_memoryProbe = [] { return PlatformStreamingMemoryState {}; };
        player.updateStreamingMemoryGrant();
        require(player.m_extraMemoryAllowanceBytes == 0 && player.m_jointExtraGrantBytes == 0,
            "unknown free memory grants nothing extra");

        std::atomic<QThread *> probeThread { nullptr };
        QSemaphore release;
        player.m_memoryProbe = [&] {
            probeThread = QThread::currentThread();
            release.acquire();
            return PlatformStreamingMemoryState { 64 * gib, true };
        };
        release.release();
        player.sampleStreamingMemory();
        settle();
        require(probeThread.load() && probeThread.load() != QThread::currentThread(),
            "a periodic sample reads free memory off the interface thread");
        require(player.m_extraMemoryAllowanceBytes > 0, "a periodic sample still reaches the memory budget");
        require(player.m_jointExtraGrantBytes == 0, "one good reading after a shortage is not enough to grow");

        player.m_memoryProbe = [] { return PlatformStreamingMemoryState { 64 * gib, true }; };
        player.setMaxExtraStreamingMemoryMiB(32);
        player.setManualStreamingMemory(true);
        require(player.m_extraMemoryAllowanceBytes == 32 * 1024 * 1024, "manual memory caps the shared allowance");
        player.setMaxExtraStreamingMemoryMiB(0);
        player.updateStreamingMemoryGrant();
        require(player.m_extraMemoryAllowanceBytes == 0, "None turns off extra borrowing");
        player.setManualStreamingMemory(false);
        require(player.m_extraMemoryAllowanceBytes > 0, "automatic ignores the last manual amount");
        require(player.cacheAheadMiB() == qRound(player.m_activeDemuxerTarget.forwardBytes / 1048576.0)
                && player.cacheBehindMiB() == qRound(player.m_activeDemuxerTarget.backBytes / 1048576.0),
            "settings expose the automatic targets for this device");
        player.m_memoryProbe = [&] {
            release.acquire();
            return PlatformStreamingMemoryState { 64 * gib, true };
        };
        player.sampleStreamingMemory();
        player.m_memoryProbe = [] { return PlatformStreamingMemoryState {}; };
        player.updateStreamingMemoryGrant();
        require(player.m_extraMemoryAllowanceBytes == 0, "a change that reads in place takes effect at once");
        release.release();
        settle();
        require(player.m_extraMemoryAllowanceBytes == 0,
            "a sample that was already on its way cannot replace the newer reading");

        {
            PlayerController quitting(&window, nullptr, nullptr, {});
            quitting.m_idleStreamingMemoryTimer.stop();
            SpoolTests::waitUntil([&] { return !quitting.m_memorySamplePending; }, "startup probe finishes");
            auto gate = std::make_shared<QSemaphore>();
            quitting.m_memoryProbe = [gate] {
                gate->acquire();
                return PlatformStreamingMemoryState { 64 * gib, true };
            };
            quitting.sampleStreamingMemory();
            quitting.prepareForShutdown();
            quitting.sampleStreamingMemory();
            const bool pending = quitting.m_memorySamplePending;
            gate->release();
            require(!pending, "shutdown detaches a delayed sample and prevents new ones");
        }

        // The same free memory means less on a larger machine. What was free
        // when asked must not pass for its size.
        const auto allowanceOf = [&player](qint64 total) {
            player.m_memoryProbe = [total] { return PlatformStreamingMemoryState { 5 * gib / 2, true, total }; };
            player.updateStreamingMemoryGrant();
            return player.m_extraMemoryAllowanceBytes;
        };
        require(allowanceOf(4 * gib) == 2 * gib / 3 && allowanceOf(16 * gib) == gib / 6,
            "the reserve follows physical memory");
        player.releaseStreamingMemory();
        require(player.m_extraMemoryAllowanceBytes == 0 && player.m_activeDemuxerTarget.backBytes <= 32 * 1024 * 1024,
            "a low memory warning returns both packet queues to the floor at once");
        player.updateStreamingMemoryGrant();
        require(player.m_extraMemoryAllowanceBytes == 0, "the next sample does not take the memory straight back");

        // A small device's free memory moves by a few hundred KiB all the time.
        PlayerController device(&window, nullptr, nullptr, {});
        device.m_idleStreamingMemoryTimer.stop();
        device.m_idleMpvPreparationEnabled = false;
        device.m_streamingOptions.manualMemory = false;
        device.m_sessionThreadedStreaming = true;
        constexpr qint64 mib = 1024 * 1024;
        constexpr qint64 step = 4 * mib;
        qint64 granted = 0;
        int changes = 0;
        for (const qint64 wobble : { 0, 0, 0, -1500, 700, -2100, 300, -900, 1100, -1700, 0, -1300 }) {
            device.m_memoryProbe
                = [wobble] { return PlatformStreamingMemoryState { 320 * mib + wobble * 1024, true, gib }; };
            device.updateStreamingMemoryGrant();
            const qint64 grant = device.m_jointExtraGrantBytes;
            require(grant % step == 0 && grant <= device.m_extraMemoryAllowanceBytes,
                "the network gets whole steps, never more than the allowance");
            changes += std::exchange(granted, grant) != grant;
        }
        require(granted > 0 && changes == 1, "and is told once, not with every sample");

        device.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
        device.m_sessionActive = true;
        device.m_networkMetrics
            = { { QStringLiteral("active-streams"), 1 }, { QStringLiteral("primary-origin-match"), true },
                  { QStringLiteral("requested-range-grant-bytes"), 448 * mib } };
        device.m_sessionStreamingOptions.manualMemory = true;
        device.m_sessionStreamingOptions.maxExtraBytes = 404 * mib;
        device.m_memoryProbe = plenty;
        device.updateStreamingMemoryGrant();
        require(device.m_jointExtraGrantBytes == 404 * mib, "the first batch gets the available loan");
        device.m_demuxerUsageKnown = false;
        device.m_appliedDemuxerTarget = device.m_pendingDemuxerTarget = { 320 * mib, 160 * mib };
        device.m_demuxerCacheReplies = 2;
        device.m_sessionStreamingOptions.maxExtraBytes = 389 * mib;
        device.updateStreamingMemoryGrant();
        require(device.m_jointExtraGrantBytes == 388 * mib, "pending cache limits do not spend the loan at load");
        device.m_demuxerCacheReplies = 0;
        device.m_demuxerUsageKnown = true;
        device.m_sessionStreamingOptions.maxExtraBytes = 404 * mib;
        device.updateStreamingMemoryGrant();
        require(device.m_jointExtraGrantBytes == 404 * mib, "one reading restores the trimmed loan");

        device.m_forwardCacheSizeMiB = 32;
        device.m_committedDemuxerBytes = (48 + 380) * mib;
        device.m_networkMetrics[QStringLiteral("allocated-raw-bytes")] = 9 * mib;
        device.m_networkMetrics[QStringLiteral("baseline-raw-bytes")] = 4 * mib;
        device.m_networkMetrics[QStringLiteral("requested-range-grant-bytes")] = 0;
        device.m_seeking = true;
        device.m_sessionStreamingOptions.maxExtraBytes = 389 * mib;
        device.updateStreamingMemoryGrant();
        require(device.m_jointExtraGrantBytes == 388 * mib && device.m_committedMemoryExcessBytes == 0,
            "a skip during a dip keeps the previous request covered beside played packets");

        // filmpeak 76linet1, 756018.2 to 756044.6. Replay usable memory
        // and raw allocations in MiB, keeping the full cache until the skip
        // instead of feeding the old eviction back into the next reading.
        device.m_sessionStreamingOptions.manualMemory = false;
        device.m_seeking = false;
        device.m_seekDispatchReady = true;
        device.m_distantFilm = false;
        device.m_previousRangeRequest = 0;
        device.m_jointExtraGrantBytes = 0;
        device.m_extraMemoryAllowanceBytes = 466 * mib;
        device.m_pressureSample.start();
        device.m_appliedDemuxerTarget = StreamingCacheTarget { 336 * mib, 168 * mib };
        const auto poll = [&](int usable, int packets, int raw, int request) {
            // Each recorded poll is over 900 ms apart, with no paging.
            device.m_tvMemoryPolicy = {};
            device.m_memoryProbe
                = [usable] { return PlatformStreamingMemoryState { usable * mib, true, 2 * gib, usable * mib }; };
            device.m_networkMetrics[QStringLiteral("requested-range-grant-bytes")] = request * mib;
            device.m_networkMetrics[QStringLiteral("allocated-raw-bytes")] = raw * mib;
            device.m_committedDemuxerBytes = packets * mib;
            device.updateStreamingMemoryGrant();
            device.m_appliedDemuxerTarget = device.m_activeDemuxerTarget;
        };
        poll(350, 416, 65, 448);
        poll(351, 416, 65, 448);
        require(device.m_extraMemoryAllowanceBytes == 466 * mib && device.m_jointExtraGrantBytes == 448 * mib,
            "the opening ranges and packets fit the measured allowance");
        const auto full = [&](int usable, int raw, int request = 0) {
            poll(usable, 464, raw, request);
            const auto target = device.m_activeDemuxerTarget;
            require(target.forwardBytes + target.backBytes >= 464 * mib
                    && device.m_extraMemoryAllowanceBytes >= 466 * mib && device.m_committedMemoryExcessBytes == 0
                    && device.m_jointExtraGrantBytes >= 448 * mib,
                "a full film keeps its packets and the next batch even as requests drain");
        };
        full(365, 26);
        full(367, 26);
        full(363, 26);
        full(468, 26);
        full(465, 26);
        full(450, 26);
        full(429, 22);
        full(424, 2);
        full(418, 4);
        full(423, 8);
        full(432, 4);
        full(434, 2);
        full(436, 8);
        full(440, 7);
        full(453, 4);
        full(467, 6);
        full(467, 6, 8);
        device.m_seeking = true;
        poll(556, 124, 7, 448);
        require(device.m_jointExtraGrantBytes >= 200 * mib, "the first skip reading already covers the new prefix");
        device.m_jointExtraGrantBytes = device.m_previousMemoryCandidate = 8 * mib;
        poll(556, 124, 8, 448);
        require(device.m_jointExtraGrantBytes >= 200 * mib, "a skip restores a small grant without confirmation");
        poll(568, 128, 19, 448);
        device.m_seeking = false;
        poll(248, 128, 19, 0);
        require(device.m_extraMemoryAllowanceBytes == 93 * mib && device.m_jointExtraGrantBytes <= 93 * mib,
            "low usable memory counts the draining ranges and cuts the idle loan immediately");
        device.releaseStreamingMemory();
        require(device.m_jointExtraGrantBytes == 0 && device.m_extraMemoryAllowanceBytes == 0,
            "a TV warning revokes even the retained film reserve");
    }
};
}

using namespace Spool;

namespace {
using SpoolTests::require;

void waitUntil(
    const std::function<bool()>& condition, const char *message, const std::function<QByteArray()>& describe = {})
{
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed() < SpoolTests::kHangGuardMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
    if (!condition() && describe)
        std::cerr << "state: " << describe().constData() << '\n';
    require(condition(), message);
}

void waitForStoredState(const QTemporaryDir& directory, const MovieItem& expected)
{
    waitUntil(
        [&] {
            QFile file(directory.filePath(expected.id + QStringLiteral(".json")));
            if (!file.open(QIODevice::ReadOnly))
                return false;
            const auto state = QJsonDocument::fromJson(file.readAll()).object();
            return !state.isEmpty() && state.value(QStringLiteral("played")).toBool() == expected.played
                && state.value(QStringLiteral("resumeTicks")).toString().toLongLong() == expected.resumeTicks;
        },
        "debounced watched and resume state reaches disk before a concurrent reader opens");
}

void processFor(int milliseconds)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < milliseconds) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
}

using SpoolTests::audioSession;

void mediaSegmentsFollowSettledPlayback(const QString& directory, NativeAppWindow& window)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    PlaybackSession media = audioSession(directory, QStringLiteral("media-segments"), 30);
    constexpr qint64 ticksPerSecond = 10'000'000;
    media.segments = {
        { {}, QStringLiteral("Intro"), 0, 3 * ticksPerSecond },
        { {}, QStringLiteral("Recap"), 4 * ticksPerSecond, 5 * ticksPerSecond },
        { {}, QStringLiteral("Commercial"), 6 * ticksPerSecond, 7 * ticksPerSecond },
        { {}, QStringLiteral("Credits"), 9 * ticksPerSecond, 20 * ticksPerSecond },
    };
    QStringList prompts;
    QObject::connect(&player, &PlayerController::segmentsChanged, &player, [&] {
        if (!player.activeSegmentType().isEmpty())
            prompts.append(player.activeSegmentType());
    });
    int settledSamples = 0;
    QObject::connect(&player, &PlayerController::positionChanged, &player, [&] {
        if (!player.seeking())
            ++settledSamples;
    });
    const auto waitForSeek = [&](int previousSamples, double target, const char *message) {
        waitUntil(
            [&] {
                return settledSamples > previousSamples && !player.seeking()
                    && std::abs(player.positionSeconds() - target) < 0.1;
            },
            message);
    };

    player.play(media, true);
    waitUntil([&] { return player.activeSegmentType() == QStringLiteral("Intro"); }, "paused load offers the intro");
    int previousSamples = settledSamples;
    player.skipActiveSegment();
    waitForSeek(previousSamples, 3.0, "skip seeks to the intro end");

    previousSamples = settledSamples;
    player.seek(5.5);
    waitForSeek(previousSamples, 5.5, "forward seek settles past recap");
    previousSamples = settledSamples;
    player.seek(4.5);
    waitForSeek(previousSamples, 4.5, "rewind settles inside recap");
    player.seek(6.5);
    waitUntil(
        [&] { return player.activeSegmentType() == QStringLiteral("Commercial"); }, "forward seek offers commercial");
    require(!prompts.contains(QStringLiteral("Recap")), "rewinding into the recap never prompts");
    player.dismissActiveSegment();
    require(player.activeSegmentType().isEmpty(), "dismissal clears the active offer immediately");

    player.setAutoSkipSegments(false, true);
    player.seek(9.5);
    waitUntil([&] { return player.activeSegmentType() == QStringLiteral("Outro"); }, "paused auto-skip offers credits");
    bool autoSeekStarted = false;
    QObject::connect(&player, &PlayerController::playbackStateChanged, &player, [&] {
        if (player.seeking() && player.positionSeconds() >= 19.9)
            autoSeekStarted = true;
    });
    player.setPaused(false);
    waitUntil([&] { return autoSeekStarted && !player.seeking(); }, "unpause automatically seeks through credits");
    require(player.activeSegmentType().isEmpty(), "automatic skip consumes the active offer");

    // A restart that comes without markers keeps them. Another version of the
    // film has its own, or none.
    media.segments.clear();
    player.play(media, true, true);
    require(PlayerControllerTestAccess::segmentCount(player) == 4, "a restart keeps the markers");
    media.mediaSourceId = QStringLiteral("directors-cut");
    player.play(media, true, true);
    require(
        PlayerControllerTestAccess::segmentCount(player) == 0, "another version does not get the first one's markers");
    player.stop();
    player.teardownMpv();
}

// Only delivery timing is controlled; every report and state mutation still
// reaches the real local provider and its durable state file.
class DelayedPlaybackSource final : public PlaybackSource {
public:
    explicit DelayedPlaybackSource(PlaybackSource *source, bool start, bool progress, bool firstStopOnly = false)
        : m_source(source)
        , m_holdStart(start)
        , m_holdProgress(progress)
        , m_firstStopOnly(firstStopOnly)
    {
        startGate.start();
        progressGate.start();
        stopGate.start();
    }

    QByteArray mediaRequestHeaders() const override
    {
        return m_source->mediaRequestHeaders();
    }
    QUrl mediaOrigin() const override
    {
        return m_source->mediaOrigin();
    }
    bool signedIn() const override
    {
        return m_source->signedIn();
    }
    QCoro::Task<PlaybackSession> resolvePlayback(
        MovieItem item, bool force, bool advance, StreamChoice streams) override
    {
        co_return co_await m_source->resolvePlayback(std::move(item), force, advance, streams);
    }
    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString id, QString) override
    {
        co_return co_await m_source->fetchMediaSegments(std::move(id));
    }
    QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString id) override
    {
        co_return co_await m_source->fetchSeriesEpisodes(std::move(id));
    }
    QCoro::Task<PlaybackReply> reportPlaybackStart(
        PlaybackSession session, double rate, int volume, bool muted) override
    {
        startEntered = true;
        if (m_holdStart)
            co_await startGate.future();
        co_return co_await m_source->reportPlaybackStart(std::move(session), rate, volume, muted);
    }
    QCoro::Task<PlaybackReply> reportPlaybackProgress(
        PlaybackSession session, qint64 ticks, bool paused, double rate, int volume, bool muted) override
    {
        progressEntered = true;
        if (m_holdProgress)
            co_await progressGate.future();
        co_return co_await m_source->reportPlaybackProgress(std::move(session), ticks, paused, rate, volume, muted);
    }
    QCoro::Task<PlaybackReply> reportPlaybackStopped(
        PlaybackSession session, qint64 ticks, bool failed, double rate) override
    {
        ++stopsEntered;
        if (!m_firstStopOnly || stopsEntered == 1)
            co_await stopGate.future();
        co_return co_await m_source->reportPlaybackStopped(std::move(session), ticks, failed, rate);
    }

    QPromise<void> startGate;
    QPromise<void> progressGate;
    QPromise<void> stopGate;
    bool startEntered = false;
    bool progressEntered = false;
    int stopsEntered = 0;

private:
    PlaybackSource *m_source;
    bool m_holdStart;
    bool m_holdProgress;
    bool m_firstStopOnly;
};

class RecordingSource final : public PlaybackSource {
public:
    struct Report {
        double seconds;
        bool paused;
        QString reason;
        qint64 runtimeTicks;
    };
    std::vector<Report> progress;
    double startedAt = -1;
    double stopped = -1;
    // Each start and stop with its transition, and the answer to progress.
    QStringList transitions;
    PlaybackReply reply;

    QByteArray mediaRequestHeaders() const override
    {
        return {};
    }
    QUrl mediaOrigin() const override
    {
        return {};
    }
    bool signedIn() const override
    {
        return true;
    }
    QCoro::Task<PlaybackSession> resolvePlayback(MovieItem, bool, bool, StreamChoice) override
    {
        co_return {};
    }
    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString, QString) override
    {
        co_return {};
    }
    QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString) override
    {
        co_return {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackStart(PlaybackSession session, double, int, bool) override
    {
        startedAt = session.startTimeTicks / 10'000'000.0;
        transitions.append(QStringLiteral("start ") + session.report.transition);
        co_return {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackProgress(
        PlaybackSession session, qint64 ticks, bool paused, double, int, bool) override
    {
        progress.push_back({ ticks / 10'000'000.0, paused, session.report.reason, session.report.runtimeTicks });
        co_return reply;
    }
    QCoro::Task<PlaybackReply> reportPlaybackStopped(PlaybackSession session, qint64 ticks, bool, double) override
    {
        transitions.append(QStringLiteral("stop ") + session.report.transition);
        stopped = ticks / 10'000'000.0;
        co_return {};
    }
};

// The stop and start around a change of session say how the two belong together,
// and a source can end a play from its answer to a report.
void sessionsSayWhatFollows(const QString& directory, NativeAppWindow& window)
{
    RecordingSource source;
    PlayerController player(&window, &source, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    const PlaybackSession first = audioSession(directory, QStringLiteral("follows-1"), 60);
    PlaybackSession second = audioSession(directory, QStringLiteral("follows-2"), 1);
    const auto started = [&](qsizetype reports) {
        waitUntil([&] { return source.transitions.size() == reports && player.fileLoaded(); }, "the session starts");
        return source.transitions.last();
    };
    player.play(first);
    require(started(1) == QStringLiteral("start "), "an ordinary start has no transition");
    player.play(first, false, true);
    require(started(3) == QStringLiteral("start restart") && source.transitions[1] == QStringLiteral("stop restart"),
        "one play that resolved again is marked on both sides");
    second.autoAdvance = true;
    bool asked = false;
    player.setAdvancesAfterEnd([&](const QString& itemId, bool) {
        asked = itemId == second.itemId;
        return true;
    });
    player.play(second);
    require(started(5) == QStringLiteral("start ") && source.transitions[3] == QStringLiteral("stop advance"),
        "\"next\" marks the stop of the item it leaves");
    waitUntil([&] { return source.transitions.size() == 6; }, "the short item plays to its end");
    require(asked && source.transitions.last() == QStringLiteral("stop advance"),
        "an item that ends with another behind it says so");
    player.teardownMpv();

    player.play(first);
    started(7);
    QVariantMap shown;
    int stops = 0;
    QObject::connect(&player, &PlayerController::playbackEndedBySource, &player, [&](const QVariantMap& issue) {
        shown = issue;
        require(!player.sessionActive(), "the play has stopped by the time it is announced");
    });
    QObject::connect(&player, &PlayerController::playbackStopped, &player,
        [&](const QString&, qint64, bool watched, bool reachedEnd) {
            ++stops;
            require(!watched && !reachedEnd, "a play the source ended was not finished");
        });
    source.reply.ended = QVariantMap { { QStringLiteral("code"), QStringLiteral("over") } };
    player.setVolume(player.volume() == 50 ? 51 : 50);
    waitUntil([&] { return !shown.isEmpty(); }, "the source's reason arrives");
    require(source.progress.back().reason == QStringLiteral("volume") && stops == 1 && source.transitions.size() == 8
            && source.transitions.last() == QStringLiteral("stop "),
        "it stops once, and nothing follows");
    player.teardownMpv();
}

// Pause, unpause, seek and leaving the app each report at once. The periodic
// tick is put off for ten minutes before each step, so it cannot be the one
// that reports.
void progressReportsDoNotWaitForTheTick(const QString& directory, NativeAppWindow& window)
{
    RecordingSource source;
    PlayerController player(&window, &source, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    const PlaybackSession media = audioSession(directory, QStringLiteral("progress-reports"), 60);
    QList<double> checkpoints;
    QObject::connect(&player, &PlayerController::playbackCheckpoint, &player,
        [&](const QString&, qint64 ticks, qint64, bool) { checkpoints.append(ticks / 10'000'000.0); });
    QTimer& tick = PlayerControllerTestAccess::progressTimer(player);
    const auto begin = [&] {
        tick.start(600'000);
        source.progress.clear();
        checkpoints.clear();
    };
    const auto reported = [&] { return !source.progress.empty(); };

    player.play(media, true);
    waitUntil([&] { return player.fileLoaded() && tick.isActive() && reported(); }, "a paused start is reported");
    require(source.progress.front().paused && source.progress.front().reason == QStringLiteral("pause")
            && source.progress.front().runtimeTicks == media.runtimeTicks && tick.interval() == 10'000,
        "a paused start says it is paused and keeps the slower paused cadence");
    waitUntil([&] { return player.sampledPositionSeconds().has_value(); }, "the paused start settles");

    begin();
    player.setPaused(false);
    waitUntil(reported, "an unpause is reported at once");
    require(!source.progress.front().paused && source.progress.front().reason == QStringLiteral("unpause")
            && tick.interval() == 5'000 && checkpoints.isEmpty(),
        "an unpause says it is playing and returns to the playing cadence");
    waitUntil([&] { return player.positionSeconds() > 0.3; }, "playback advances");

    for (double target : { 10.0, 20.0 }) {
        begin();
        if (target == 20.0)
            player.seek(15.0);
        player.seek(target);
        require(SpoolTests::waitForEvent(reported, 1000), "a playing seek reports within a second");
        processFor(300);
        require(source.progress.size() == 1 && !source.progress.front().paused
                && source.progress.front().reason == QStringLiteral("seek")
                && std::abs(source.progress.front().seconds - target) < 1.0,
            "playing seeks report only the last landing, once, without the old position");
    }

    begin();
    bool ticked = false;
    auto connection = QObject::connect(&player, &PlayerController::playbackStateChanged, &player, [&] {
        if (player.paused() && !std::exchange(ticked, true))
            QMetaObject::invokeMethod(&tick, "timeout", Qt::DirectConnection);
    });
    player.setPaused(true);
    waitUntil(reported, "a pause is reported at once");
    QObject::disconnect(connection);
    require(ticked, "the periodic tick intervened before the pause readback");
    processFor(400);
    require(source.progress.size() == 1 && source.progress.front().paused
            && source.progress.front().reason == QStringLiteral("pause")
            && std::abs(source.progress.front().seconds - player.positionSeconds()) < 0.05,
        "one pause makes one report, at the place playback stopped");
    require(checkpoints == QList<double> { source.progress.front().seconds } && tick.interval() == 10'000,
        "a pause also saves its place on this device");
    player.reportForBackground();
    require(source.progress.size() == 1 && checkpoints.size() == 1, "leaving the app repeats no reported pause");

    begin();
    player.seek(30.0);
    waitUntil(reported, "a seek is reported once it lands");
    processFor(300);
    // mpv answers with the seek target until its audio clock runs again, then
    // with that minus the output delay. Either is where the seek landed.
    require(source.progress.size() == 1 && source.progress.front().paused
            && source.progress.front().reason == QStringLiteral("seek")
            && std::abs(source.progress.front().seconds - 30.0) < 0.5
            && std::abs(player.positionSeconds() - 30.0) < 0.5,
        "a paused seek makes one report, where it landed");

    player.setPaused(false);
    waitUntil([&] { return !player.paused() && player.positionSeconds() > 30.5; }, "playback advances after the seek");
    begin();
    player.setPaused(true);
    player.reportForBackground();
    require(!player.paused() && source.progress.size() == 1 && source.progress.front().paused
            && source.progress.front().reason == QStringLiteral("background") && checkpoints.size() == 1,
        "leaving the app reports its pause before mpv has confirmed it");
    waitUntil([&] { return player.paused(); }, "the pause lands");
    processFor(400);
    // A slow machine can play on for a while before the pause lands; only
    // then is there a new place to report.
    require(source.progress.size() == 1 || std::abs(source.progress[1].seconds - source.progress[0].seconds) >= 0.5,
        "the confirmed pause is not reported twice");
    begin();
    player.seek(40.0);
    PlayerControllerTestAccess::coalesceSeek(player);
    waitUntil([&] { return player.sampledPositionSeconds().value_or(0) > 39; }, "watchdog samples the landed seek");
    processFor(200);
    require(source.progress.size() == 1 && checkpoints.size() == 1 && checkpoints.front() > 39,
        "a coalesced paused seek reports and saves its confirmed position");
    const double landed = *player.sampledPositionSeconds();
    player.stop();
    require(std::abs(source.stopped - landed) < 0.1, "stop keeps a landed seek");
    player.teardownMpv();

    // Only a session on the server hears the ticks of a pause.
    PlaybackSession followed = media;
    followed.playSessionId = QStringLiteral("session");
    player.play(followed, true);
    waitUntil([&] { return player.sampledPositionSeconds().has_value(); }, "second start settles");
    begin();
    const double confirmed = *player.sampledPositionSeconds();
    player.seek(59);
    player.reportForBackground();
    QMetaObject::invokeMethod(&tick, "timeout", Qt::DirectConnection);
    player.setVolume(player.volume() == 50 ? 51 : 50);
    PlayerControllerTestAccess::changeStream(player);
    player.stop();
    require(source.progress.size() >= 3
            && std::all_of(source.progress.begin(), source.progress.end(),
                [&](const auto& report) { return std::abs(report.seconds - confirmed) < 0.1; }),
        "no report publishes a seek target before restart");
    require(std::abs(source.stopped - confirmed) < 0.1, "an immediate stop sends the last confirmed position");
    player.teardownMpv();
}

void watchedStopPolicy(const QString& directory, NativeAppWindow& window)
{
    QTemporaryDir stateDirectory;
    require(stateDirectory.isValid(), "durable watched fixture directory opens");
    const PlaybackSession media = audioSession(directory, QStringLiteral("watched-policy"), 20);
    const QVariantList inventory { QVariantMap { { QStringLiteral("path"), QUrl(media.url).toLocalFile() },
        { QStringLiteral("downloadId"), QStringLiteral("watched-policy") },
        { QStringLiteral("modified"), QFileInfo(QUrl(media.url).toLocalFile()).lastModified() },
        { QStringLiteral("metadata"),
            QVariantMap { { QStringLiteral("title"), media.title },
                { QStringLiteral("type"), QStringLiteral("AudioBook") },
                { QStringLiteral("runtimeTicks"), media.runtimeTicks } } } } };
    LocalProvider provider(QStringLiteral("watched-test"), {}, nullptr, inventory, stateDirectory.path());
    provider.scan();
    const auto items = QCoro::waitFor(provider.fetchLatestItems());
    require(items.size() == 1, "real local provider supplies the watched-policy item");
    const MovieItem item = items.front();
    const auto details = [&] { return QCoro::waitFor(provider.fetchItemDetails(item.id)); };
    ItemStateLedger ledger;
    UserItemStateController itemState(&provider, &ledger);
    PlayerController player(&window, provider.playback(), nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    bool watched = false;
    bool reachedEnd = false;
    bool autoAdvanceAllowed = false;
    qint64 stoppedTicks = 0;
    quint64 stoppedReportId = 0;
    int stops = 0;
    const auto stopped
        = [&](const QString& id, qint64 ticks, bool isWatched, bool ended, quint64 reportId, bool advance) {
              ++stops;
              watched = isWatched;
              reachedEnd = ended;
              autoAdvanceAllowed = advance;
              stoppedTicks = ticks;
              stoppedReportId = reportId;
              itemState.recordPlaybackStopped(item, id, ticks, isWatched, {}, reportId);
          };
    QObject::connect(&player, &PlayerController::playbackStopped, &itemState, stopped);
    QObject::connect(&player, &PlayerController::watchedPersistenceRequested, &itemState,
        &UserItemStateController::persistPlaybackWatched);
    const auto startAt = [&](PlayerController& target, double seconds) {
        PlaybackSession session = QCoro::waitFor(provider.playback()->resolvePlayback(item, false));
        session.startTimeTicks = qRound64(seconds * 10'000'000.0);
        target.play(session, true);
        // mpv reports the file loaded before it seeks to the start, so only a
        // native sample after that seek says where a stop will land.
        waitUntil([&] { return target.fileLoaded() && target.paused() && target.sampledPositionSeconds(); },
            "paused threshold fixture loads and settles at a native position");
        require(std::abs(*target.sampledPositionSeconds() - seconds) < 0.02,
            "paused fixture starts near its target; the stop receipt determines the actual threshold input");
    };

    struct Case {
        int percent;
        double seconds;
        std::optional<bool> watched;
    };
    for (const Case test : { Case { 90, 17.75, false }, Case { 90, 18.0, std::nullopt }, Case { 90, 18.25, true },
             Case { 95, 18.0, false }, Case { 50, 10.0, std::nullopt }, Case { 50, 10.25, true },
             Case { 100, 19.5, false } }) {
        itemState.setPlayed(item.id, false);
        player.setWatchedThresholdPercent(test.percent);
        startAt(player, test.seconds);
        const double observedDuration = player.durationSeconds();
        const bool wasSeeking = player.seeking();
        player.stop();
        const qint64 observedRuntimeTicks = qRound64(observedDuration * 10'000'000.0);
        const bool observedQualifies
            = observedRuntimeTicks > 0 && stoppedTicks * 100 >= observedRuntimeTicks * test.percent;
        const bool intendedSide = !test.watched.has_value() || observedQualifies == *test.watched;
        const bool classificationMatches = !player.sessionActive() && watched == observedQualifies && !reachedEnd;
        if (!intendedSide || !classificationMatches) {
            std::cerr << std::setprecision(17) << "watched-stop receipt: percent=" << test.percent
                      << " requestedSeconds=" << test.seconds << " stoppedTicks=" << stoppedTicks
                      << " observedDuration=" << observedDuration << " seekingBeforeStop=" << wasSeeking
                      << " reportId=" << stoppedReportId << " watched=" << watched << " reachedEnd=" << reachedEnd
                      << " observedQualifies=" << observedQualifies << '\n';
        }
        require(observedRuntimeTicks == media.runtimeTicks && intendedSide,
            "real native stop input must have the known WAV duration and lie on the intended threshold side");
        require(classificationMatches,
            "configured explicit stop follows its observed native position without a natural end or successor");
        waitUntil(
            [&] { return details().played == observedQualifies; }, "stop policy reaches the durable item-state sink");
        processFor(50);
        const MovieItem stored = details();
        require(stored.resumeTicks == (observedQualifies ? 0 : stoppedTicks),
            "watched clears resume only after the stopped report; unwatched near-end progress stays honest");
        waitForStoredState(stateDirectory, stored);
        LocalProvider restored(QStringLiteral("restored-watched-test"), {}, nullptr, inventory, stateDirectory.path());
        restored.scan();
        const MovieItem reloaded = QCoro::waitFor(restored.fetchItemDetails(item.id));
        require(reloaded.played == observedQualifies && reloaded.resumeTicks == stored.resumeTicks,
            "watched and resume state survive a fresh provider, not just an in-memory echo");
        player.teardownMpv();
    }

    itemState.setPlayed(item.id, false);
    player.setWatchedThresholdPercent(90);
    startAt(player, 18.25);
    player.stopWithReason(QStringLiteral("account-identity-changed"));
    require(!watched && !reachedEnd && !details().played, "internal interruption is not an explicit watched stop");
    player.teardownMpv();
    startAt(player, 0.0);
    player.seek(18.0);
    player.stop();
    require(!watched && !reachedEnd && !details().played && stoppedTicks < 10'000'000 && details().resumeTicks == 0,
        "an unconfirmed seek target cannot change the stopped position or mark playback watched");
    player.teardownMpv();
    PlaybackSession missing = QCoro::waitFor(provider.playback()->resolvePlayback(item, false));
    missing.url = QUrl::fromLocalFile(directory + QStringLiteral("/missing.wav")).toString();
    missing.startTimeTicks = 180'000'000;
    const int previousStops = stops;
    player.play(missing, true);
    waitUntil(
        [&] { return stops > previousStops && !player.sessionActive(); }, "failed media produces a stopped event");
    require(!watched && !reachedEnd && !details().played, "failed loading at a qualifying seed never marks watched");
    player.teardownMpv();

    startAt(player, 0.0);
    player.finishForUpNext();
    require(player.sessionActive(), "Up Next cannot complete a paused session");
    player.setPaused(false);
    waitUntil([&] { return player.positionAdvancing(); }, "Up Next fixture has a running playback clock");
    player.setScrubbing(true);
    player.finishForUpNext();
    require(player.sessionActive(), "Up Next cannot complete while the viewer scrubs");
    player.setScrubbing(false);
    player.finishForUpNext();
    require(!player.sessionActive() && watched && reachedEnd && autoAdvanceAllowed,
        "Up Next emits the same watched completion as the end of a playing episode");
    waitUntil([&] { return details().played; }, "Up Next completion persists watched through the normal sink");
    player.teardownMpv();
    itemState.setPlayed(item.id, false);

    // Wait for this session's own stop receipt: the completion flags still
    // hold the previous Up Next result until playbackStopped arrives, which
    // can trail the session going inactive on a slow simulator.
    const int scrubStops = stops;
    startAt(player, 19.75);
    player.setScrubbing(true);
    player.setPaused(false);
    waitUntil([&] { return stops > scrubStops && !player.sessionActive(); },
        "the underlying stream can finish during a scrub preview");
    if (!watched || !reachedEnd || autoAdvanceAllowed) {
        std::cerr << "spool-test-require: scrub EOF receipt: watched=" << watched << " reachedEnd=" << reachedEnd
                  << " autoAdvanceAllowed=" << autoAdvanceAllowed << " stoppedTicks=" << stoppedTicks
                  << " mpvEndReason=" << player.mpvEndReason() << " mpvEndError=" << player.mpvEndError() << '\n';
    }
    require(watched && reachedEnd && !autoAdvanceAllowed,
        "natural EOF still reports completion without advancing during a scrub");
    waitUntil([&] { return details().played; }, "scrubbed EOF still reaches the normal watched sink");
    player.teardownMpv();
    itemState.setPlayed(item.id, false);

    startAt(player, 19.0);
    auto copy = audioSession(directory, QStringLiteral("another-copy"), 20);
    copy.switchingSource = true;
    player.play(copy, true);
    require(!watched && !details().played, "switching copies in the credits continues the same viewing");
    player.stop();
    player.teardownMpv();

    startAt(player, 19.0);
    watched = false;
    player.play(audioSession(directory, QStringLiteral("following"), 20), true);
    require(watched && !reachedEnd && !autoAdvanceAllowed, "Next in the credits marks the old title without EOF");
    waitUntil([&] { return details().played; }, "the replaced title is watched at the source");
    player.stop();
    player.teardownMpv();
    itemState.setPlayed(item.id, false);

    // A successor can replace the reporter's current session while the old
    // progress is in flight. Its eventual stop must retain the old report ID.
    {
        DelayedPlaybackSource delayed(provider.playback(), true, true);
        PlayerController ordered(&window, &delayed, nullptr, {});
        ordered.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        QObject::connect(&ordered, &PlayerController::playbackStopped, &itemState, stopped);
        QObject::connect(&ordered, &PlayerController::watchedPersistenceRequested, &itemState,
            &UserItemStateController::persistPlaybackWatched);
        startAt(ordered, 18.25);
        ordered.setVolume(77);
        require(delayed.startEntered && !delayed.progressEntered, "progress waits for the outstanding start report");
        delayed.startGate.finish();
        waitUntil([&] { return delayed.progressEntered; }, "the real progress report enters its delivery barrier");
        watched = false;
        ordered.stop();
        // startAt waited for mpv to land on the start, so the local watched
        // signal is decided here; the stop report and durable played must wait.
        require(watched, "stopping past the threshold marks the item watched locally");
        require(!reachedEnd && delayed.stopsEntered == 0 && !details().played,
            "stop and durable played wait for outstanding progress");
        startAt(ordered, 0.0);
        delayed.progressGate.finish();
        waitUntil([&] { return delayed.stopsEntered == 1; }, "old-session stop survives a new reporting session");
        require(!details().played, "durable watched still waits for the final stopped report");
        delayed.stopGate.finish();
        waitUntil([&] { return details().played; }, "drained stop persists watched through the existing sink");
        require(details().resumeTicks == 0, "late stop cannot restore resume after the durable watched mutation");
        ordered.stopWithReason(QStringLiteral("account-identity-changed"));
        processFor(50);
        require(details().played, "a later resume-only report does not silently undo already-played state");
        ordered.teardownMpv();
    }
    itemState.setPlayed(item.id, false);
    {
        DelayedPlaybackSource delayed(provider.playback(), false, false);
        PlayerController cancelled(&window, &delayed, nullptr, {});
        cancelled.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        QObject::connect(&cancelled, &PlayerController::playbackStopped, &itemState, stopped);
        QObject::connect(&cancelled, &PlayerController::watchedPersistenceRequested, &itemState,
            &UserItemStateController::persistPlaybackWatched);
        startAt(cancelled, 18.25);
        cancelled.stop();
        require(
            watched && delayed.stopsEntered == 1 && !details().played, "watched mutation is pending on stop receipt");
        itemState.setPlayed(item.id, false);
        delayed.stopGate.finish();
        processFor(100);
        require(!details().played, "explicit Mark unwatched revokes a completion still waiting for its stopped report");
        cancelled.teardownMpv();
    }
    itemState.setPlayed(item.id, false);
    {
        // A's stopped report remains held; later reports are free to overtake
        // unless the production reporter serializes same-item drainage.
        DelayedPlaybackSource delayed(provider.playback(), false, false, true);
        PlayerController repeated(&window, &delayed, nullptr, {});
        repeated.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        QObject::connect(&repeated, &PlayerController::playbackStopped, &itemState, stopped);
        QObject::connect(&repeated, &PlayerController::watchedPersistenceRequested, &itemState,
            &UserItemStateController::persistPlaybackWatched);
        startAt(repeated, 18.25);
        repeated.stop();
        require(watched && delayed.stopsEntered == 1, "first repeated-item watched stop enters its held report");
        startAt(repeated, 18.5);
        repeated.stop();
        require(watched && !reachedEnd, "second repeated-item stop also qualifies without natural advancement");
        processFor(100);
        delayed.stopGate.finish();
        waitUntil([&] { return delayed.stopsEntered == 2 && details().played; },
            "both same-item stopped reports drain and persist the newest watched operation");
        processFor(100);
        require(details().resumeTicks == 0, "older same-item stopped report cannot resurrect cleared watched progress");
        waitForStoredState(stateDirectory, details());
        LocalProvider restored(QStringLiteral("restored-repeat-test"), {}, nullptr, inventory, stateDirectory.path());
        restored.scan();
        const MovieItem stored = QCoro::waitFor(restored.fetchItemDetails(item.id));
        require(stored.played && stored.resumeTicks == 0,
            "the final repeated-item watched and cleared resume state survive a fresh provider");
        repeated.teardownMpv();
    }
}

void transportLoadLifecycle(const QString& directory, NativeAppWindow& window)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    PlaybackSession rejected = audioSession(directory, QStringLiteral("rejected-policy"), 8);
    rejected.sourceBitrate = 1'000'000'000'001LL;
    int failures = 0;
    QObject::connect(&player, &PlayerController::playbackLoadFailed, &player, [&](const QString& itemId) {
        require(
            itemId == rejected.itemId && !player.sessionActive(), "the rejected session ends before retry is offered");
        ++failures;
    });
    player.play(rejected);
    waitUntil([&] { return !player.sessionActive() && !player.errorText().isEmpty(); },
        "a rejected transport configure ends the pending load");
    require(failures == 1, "a transport rejection notifies the app exactly once");
    require(!player.fileLoaded() && player.errorText().contains(QStringLiteral("streaming policy")),
        "failed policy installation cannot load a playable file");
    waitUntil([&] { return !PlayerControllerTestAccess::holdsCore(player); },
        "a load the transport rejects releases its core");

    const PlaybackSession replacement = audioSession(directory, QStringLiteral("replacement-policy"), 8);
    player.play(rejected);
    player.play(replacement);
    waitUntil([&] { return player.fileLoaded() && player.positionSeconds() > 0.1; },
        "a current successful configure releases the replacement load");
    require(player.title() == replacement.title && player.errorText().isEmpty(),
        "a superseded configure failure cannot reject a replacement playback");
    player.stop();

    player.play(replacement);
    player.stop();
    processFor(500);
    require(!player.sessionActive() && !player.fileLoaded(),
        "stopping a pending configure cannot be undone by its acknowledgement");
    player.teardownMpv();
}

// The clock ticks four times a second and the length of the item does not, so
// whatever is bound to the length hears when it changes and not on every tick.
void durationIsAnnouncedOnChangeOnly(const QString& directory, NativeAppWindow& window)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    const QMetaObject *meta = player.metaObject();
    require(meta->property(meta->indexOfProperty("durationSeconds")).notifySignal()
            == QMetaMethod::fromSignal(&PlayerController::durationChanged),
        "the length is bound to its own change signal");
    int announcements = 0, ticks = 0;
    double announced = -1.0;
    QObject::connect(&player, &PlayerController::durationChanged, &player, [&] {
        ++announcements;
        announced = player.durationSeconds();
    });
    QObject::connect(&player, &PlayerController::positionChanged, &player, [&] { ++ticks; });

    player.play(audioSession(directory, QStringLiteral("announced-length"), 8));
    waitUntil([&] { return player.fileLoaded() && player.positionSeconds() > 0.1; }, "the item starts playing");
    require(announced > 7.0 && announced == player.durationSeconds(), "the length is announced once it is known");
    const int known = announcements;
    const int before = ticks;
    waitUntil([&] { return ticks >= before + 4; }, "the clock keeps ticking");
    require(announcements == known, "a tick of the clock does not announce the length again");

    player.stop();
    processFor(100);
    require(announced == player.durationSeconds(), "the length is announced again when the session changes it");
    player.teardownMpv();
}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
void customCacheBudgetDuringPreparation(const QString& directory, NativeAppWindow& window)
{
    const QDir config(QDir(directory).filePath(QStringLiteral("cache-budget")));
    require(QDir().mkpath(config.absolutePath()), "cache probe directory opens");
    QFile mpvConfig(config.filePath(QStringLiteral("mpv.conf")));
    const QByteArray options = QByteArrayLiteral("ao=null\ndemuxer-max-bytes=96MiB\n");
    require(mpvConfig.open(QIODevice::WriteOnly) && mpvConfig.write(options) == options.size(),
        "cache probe config writes");
    mpvConfig.close();

    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, config.absolutePath() });
    player.play(audioSession(directory, QStringLiteral("cache-budget"), 8));
    // While preparation is pending, change the app-managed floor. The custom
    // configuration owns its limit and must not be overwritten on adoption.
    player.setForwardCacheSizeMiB(1024);
    waitUntil([&] { return player.fileLoaded(); }, "mpv loads the custom cache fixture");
    require(PlayerControllerTestAccess::forwardCacheBytes(player) == 96LL * 1024 * 1024,
        "playback preserves the custom cache limit when the app floor changes during preparation");
    player.teardownMpv();
}
#endif

#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
// A server that has only sent part of the film and then goes quiet.
struct StallingOrigin {
    QTcpServer server;
    QByteArray body;
    qint64 available = 0;
    struct Reply {
        QPointer<QTcpSocket> socket;
        qint64 next;
        qint64 end;
    };
    QList<Reply> replies;

    explicit StallingOrigin(const QString& path)
    {
        QFile file(path);
        require(file.open(QIODevice::ReadOnly), "stall fixture opens");
        body = file.readAll();
        require(server.listen(QHostAddress::LocalHost), "stalling origin listens");
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            QTcpSocket *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] { answer(socket); });
        });
    }
    void answer(QTcpSocket *socket)
    {
        const QByteArray request = socket->readAll();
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
        if (!request.startsWith("HEAD"))
            replies.append({ socket, first, end });
        send(available);
    }
    void lose()
    {
        server.close();
        // Also those that were taken in and whose request was not read yet.
        for (QTcpSocket *socket : server.findChildren<QTcpSocket *>())
            socket->abort();
    }
    void send(qint64 upTo)
    {
        available = upTo;
        for (Reply& reply : replies) {
            const qint64 end = qMin(reply.end, available);
            if (reply.socket && reply.next < end) {
                reply.socket->write(body.mid(reply.next, end - reply.next));
                reply.next = end;
            }
        }
    }
};

// A local HTTP server that can serve steadily, stall silently, break off once,
// or answer one request after the other and close with nothing sent.
struct FaultyOrigin {
    enum class Mode { Normal, Silent, BreakOnce, KeepBreaking };
    QTcpServer server;
    QByteArray body;
    qint64 available = 0;
    Mode mode = Mode::Normal;
    int breaks = 0;
    struct Reply {
        QPointer<QTcpSocket> socket;
        qint64 next;
        qint64 end;
    };
    QByteArray redirect;
    int redirects = 0;
    QByteArray socksName;
    QList<Reply> replies;

    explicit FaultyOrigin(const QString& path)
    {
        QFile file(path);
        require(file.open(QIODevice::ReadOnly), "faulty origin fixture opens");
        body = file.readAll();
        require(server.listen(QHostAddress::LocalHost), "faulty origin listens");
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            QTcpSocket *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] { answer(socket); });
        });
    }
    void answer(QTcpSocket *socket)
    {
        if (socket->peek(1) == "\x05") {
            const auto bytes = socket->peek(260);
            if (bytes.size() < 2)
                return;
            if (!socket->property("socks").toBool()) {
                if (bytes.size() < 2 + quint8(bytes[1]))
                    return;
                socket->read(2 + quint8(bytes[1]));
                socket->setProperty("socks", true);
                socket->write("\x05\x00", 2);
            } else {
                if (bytes.size() < 5 || bytes.size() < 7 + quint8(bytes[4]))
                    return;
                socksName = socket->read(7 + quint8(bytes[4])).mid(5, quint8(bytes[4]));
                socket->write("\x05\x00\x00\x01\x7f\x00\x00\x01\x00\x50", 10);
            }
            return;
        }
        const QByteArray request = socket->readAll();
        if (!redirect.isEmpty()) {
            ++redirects;
            socket->write("HTTP/1.1 302 Found\r\nLocation: " + redirect + "\r\nContent-Length: 0\r\n\r\n");
            return;
        }
        const qsizetype range = request.toLower().indexOf("range: bytes=");
        const QList<QByteArray> bounds
            = range < 0 ? QList<QByteArray> { "0", "" } : request.mid(range + 13).split('\r').first().split('-');
        const qint64 first = bounds.at(0).toLongLong();
        const qint64 end
            = bounds.at(1).isEmpty() ? body.size() : qMin<qint64>(body.size(), bounds.at(1).toLongLong() + 1);
        // The WAV never changes. A strong validator lets mpv deliver a
        // partial parallel range while the test holds back the rest of it.
        socket->write("HTTP/1.1 206 Partial Content\r\nAccept-Ranges: bytes\r\nETag: \"film\"\r\nContent-Type: "
                      "audio/wav\r\nContent-Range: bytes "
            + QByteArray::number(first) + '-' + QByteArray::number(end - 1) + '/' + QByteArray::number(body.size())
            + "\r\nContent-Length: " + QByteArray::number(end - first) + "\r\n\r\n");
        if (request.startsWith("HEAD"))
            return;
        // mpv gives a connection up after five tries, so the last ones are held.
        if (mode == Mode::KeepBreaking && breaks++ < 3) {
            socket->disconnectFromHost();
            return;
        }
        if (mode == Mode::BreakOnce && breaks++ == 0) {
            socket->write(body.mid(first, 1));
            socket->disconnectFromHost();
            return;
        }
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
        for (const Reply& reply : std::as_const(replies)) {
            if (reply.socket)
                reply.socket->disconnectFromHost();
        }
        replies.clear();
    }
    void lose()
    {
        server.close();
        // Also those that were taken in and whose request was not read yet.
        for (QTcpSocket *socket : server.findChildren<QTcpSocket *>())
            socket->abort();
        replies.clear();
    }
};

void systemProxyForFilm(const QString& directory, NativeAppWindow& window)
{
    class Routes final : public QNetworkProxyFactory {
    public:
        QList<QNetworkProxy> queryProxy(const QNetworkProxyQuery& query) override
        {
            if (query.url() != film)
                return { QNetworkProxy::NoProxy };
            if (changeNetwork.exchange(false))
                HomeNetwork::networkChanged();
            if (slow.exchange(false))
                resume.tryAcquire(1, 20000);
            ++queries;
            onMain = QThread::isMainThread();
            return { proxy };
        }
        QUrl film { QStringLiteral("http://film.invalid/movie.wav?part=2") };
        QNetworkProxy proxy;
        std::atomic_int queries = 0;
        std::atomic_bool changeNetwork = false;
        std::atomic_bool slow = false;
        QSemaphore resume;
        std::atomic_bool onMain = false;
    };
    const auto environment = QProcessEnvironment::systemEnvironment();
    const QList<QByteArray> names { "all_proxy", "ALL_PROXY", "http_proxy", "no_proxy", "NO_PROXY" };
    for (const auto& name : names)
        qunsetenv(name);
    const auto restore = qScopeGuard([&] {
        QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
        HomeNetwork::setApprovedServers({});
        HomeNetwork::setLookup({});
        for (const auto& name : names) {
            if (environment.contains(QString::fromLatin1(name)))
                qputenv(name, environment.value(QString::fromLatin1(name)).toUtf8());
        }
    });
    PlayerControllerTestAccess::networkSwitch(window);
    auto session = audioSession(directory, QStringLiteral("proxy"), 10);
    FaultyOrigin proxy(QUrl(session.url).toLocalFile());
    proxy.send(proxy.body.size());
    auto *routes = new Routes;
    routes->proxy = { QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), proxy.server.serverPort() };
    QNetworkProxyFactory::setApplicationProxyFactory(routes);
    session.url = routes->film.toString();
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    QString failure;
    QObject::connect(&player, &PlayerController::playbackLoadFailed, &player,
        [&](const QString&, qint64, const QString& message, bool, std::optional<bool>) { failure = message; });
    bool watchingAtStart = false;
    QObject::connect(&player, &PlayerController::sessionActiveChanged, &player, [&] {
        if (player.sessionActive())
            watchingAtStart = PlayerControllerTestAccess::watchingMemory(player);
    });
    const auto place = HomeNetwork::locate(routes->film);
    player.play(session);
    waitUntil(
        [&] { return player.positionSeconds() > 0 || !failure.isEmpty(); }, "the film opens or reports a failure");
    require(place.isFinished() && place.result() == HomeNetwork::Place::Elsewhere,
        "the home-network check shares the film's route");
    require(failure.isEmpty() && !proxy.replies.isEmpty(), "the film plays through the system proxy");
    require(routes->queries == 1 && !routes->onMain, "one off-thread lookup uses the complete film URL");
    require(watchingAtStart && PlayerControllerTestAccess::watchingMemory(player),
        "the memory watch is running from the first active session notification through playback");
    player.stop();
    routes->changeNetwork = true;
    HomeNetwork::networkChanged();
    player.play(session);
    waitUntil([&] { return player.positionSeconds() > 0 || !failure.isEmpty(); }, "the new network answers");
    require(failure.isEmpty() && routes->queries == 3, "a network change retries the route and plays");
    player.stop();
    {
        // The first hop uses the local proxy. Its redirect goes direct.
        FaultyOrigin home(QUrl(audioSession(directory, QStringLiteral("home"), 10).url).toLocalFile());
        home.send(home.body.size());
        qputenv("no_proxy", "127.0.0.1");
        proxy.redirect = "http://127.0.0.1:" + QByteArray::number(home.server.serverPort()) + "/movie.wav";
        for (const bool approved : { true, false }) {
            HomeNetwork::setApprovedServers(approved ? QList { routes->film } : QList<QUrl>());
            failure.clear();
            proxy.redirects = 0;
            player.play(session);
            waitUntil([&] { return !failure.isEmpty() || !home.replies.isEmpty(); }, "the redirected film settles");
            require(home.replies.isEmpty() && proxy.redirects == 1 && failure == QStringLiteral("origin_denied"),
                "a direct redirect home is refused once with the origin error, also from an approved server");
        }
        failure.clear();
        QString skipped;
        const auto skipConnection = QObject::connect(
            &player, &PlayerController::localEntrySkipped, &player, [&](const QString& reason) { skipped = reason; });
        const QUrl next(audioSession(directory, QStringLiteral("next"), 10).url);
        player.playLocalFiles({ routes->film, next });
        waitUntil([&] { return !failure.isEmpty() || (player.fileLoaded() && !skipped.isEmpty()); },
            "the local list advances after the refusal");
        require(skipped == QStringLiteral("origin_denied") && failure.isEmpty() && player.fileLoaded(),
            "one refused entry leaves the next file playing");
        player.stop();
        QObject::disconnect(skipConnection);
        proxy.redirect.clear();
        qunsetenv("no_proxy");
    }
    routes->proxy.setUser(QStringLiteral("private"));
    HomeNetwork::networkChanged();
    player.play(session);
    waitUntil([&] { return !failure.isEmpty(); }, "a proxy needing credentials explains why it cannot play");
    require(failure.contains(QStringLiteral("proxy")) && !failure.contains(QStringLiteral("private")),
        "an unsupported proxy stops the play without disclosing credentials");

    failure.clear();
    bool refused = false;
    QObject::connect(&player, &PlayerController::localFilesLoaded, &player,
        [&](const QList<QUrl>&, const QStringList& rejected, bool opening) {
            refused = !opening && !rejected.isEmpty();
        });
    player.playLocalFiles({ QUrl(audioSession(directory, QStringLiteral("playing"), 10).url) });
    waitUntil([&] { return player.fileLoaded(); }, "the local film plays");
    require(player.appendLocalFiles({ routes->film }), "the link joins the pending edits");
    waitUntil([&] { return refused || !player.sessionActive(); }, "the proxy refuses the link");
    require(refused && player.fileLoaded() && failure.isEmpty(), "the running film survives a refused link");
    player.stop();

    const auto plays = [&](const char *reason) {
        failure.clear();
        player.play(session);
        waitUntil([&] { return player.positionSeconds() > 0 || !failure.isEmpty(); }, reason);
        require(failure.isEmpty(), reason);
        if (session.url == routes->film.toString() && !HomeNetwork::needsCheck(routes->film))
            PlayerControllerTestAccess::checkRoute(player, routes->film, "no");
        player.stop();
    };
    routes->proxy = { QNetworkProxy::Socks5Proxy, QStringLiteral("127.0.0.1"), proxy.server.serverPort() };
    int lookups = 0;
    HomeNetwork::setLookup([&](const QString&, QObject *, auto) { ++lookups; });
    plays("an unauthenticated SOCKS proxy resolves the film name and plays it");
    require(lookups == 0, "only the SOCKS proxy resolves the film name");
    require(proxy.socksName == routes->film.host().toLatin1(), "curl sends the name to SOCKS");
    routes->proxy.setUser(QStringLiteral("private"));
    HomeNetwork::networkChanged();
    routes->slow = true;
    player.playLocalFiles({ QUrl(audioSession(directory, QStringLiteral("waiting"), 10).url) });
    waitUntil([&] { return player.fileLoaded(); }, "a local film opens before the stalled lookup");
    HomeNetwork::setApprovedServers({ routes->film });
    // The film then goes without a proxy, and curl looks its name up too.
    HomeNetwork::setLookup([](const QString&, QObject *, auto found) {
        QHostInfo info;
        info.setAddresses({ QHostAddress("203.0.113.7") });
        found(info);
    });
    PlayerControllerTestAccess::checkRoute(player, routes->film, "no");
    HomeNetwork::setLookup({});
    routes->resume.release();
    waitUntil([&] { return routes->queries == 6; }, "the late proxy answer has returned");
    require(player.fileLoaded() && failure.isEmpty(), "a late proxy refusal leaves the film playing");
    player.stop();
    const auto endpoint = QByteArrayLiteral("http://127.0.0.1:") + QByteArray::number(proxy.server.serverPort());
    qputenv("http_proxy", endpoint);
    plays("an explicit environment proxy takes precedence");
    qunsetenv("http_proxy");
    QTemporaryDir custom;
    QFile config(custom.filePath(QStringLiteral("mpv.conf")));
    require(config.open(QIODevice::WriteOnly) && config.write("ao=null\nhttp-proxy=" + endpoint + "\n") > 0,
        "write the explicit player proxy");
    config.close();
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, custom.path() });
    plays("an explicit mpv proxy takes precedence");
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    session.url = QStringLiteral("http://127.0.0.1:%1/direct.wav").arg(proxy.server.serverPort());
    plays("a bypassed local file plays directly");
    require(routes->queries == 6, "the new network was queried once and explicit proxies bypassed it");
}

// A tuner serves one request. What the viewer allows for films does not
// reach it, before or after a change of the setting.
void aLiveStreamIsAskedForOnce(const QString& directory, NativeAppWindow& window)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    player.setMaxStreamingThreads(8);
    player.setForceStreamingThreads(true);
    const auto requests = [&](const QString& id, bool live) {
        PlaybackSession session = audioSession(directory, id, 40, 6);
        FaultyOrigin origin(QUrl(session.url).toLocalFile());
        origin.send(origin.body.size() / 4);
        session.itemId = id;
        session.url = QStringLiteral("http://127.0.0.1:%1/film.wav").arg(origin.server.serverPort());
        session.live = live;
        player.play(session);
        int selected = 0;
        waitUntil(
            [&] {
                selected = PlayerControllerTestAccess::selectedRequests(player);
                return selected > 0 && player.positionSeconds() > 0;
            },
            "the stream plays and the transport tells how it asks");
        player.stop();
        return selected;
    };
    require(requests(QStringLiteral("channel"), true) == 1, "a live stream gets one request");
    player.setMaxStreamingThreads(6);
    require(requests(QStringLiteral("channel"), true) == 1, "also after the setting changed");
    require(requests(QStringLiteral("film"), false) == 6, "and the next film gets what the viewer chose");
}

void untrustedFilm(const QString& directory, NativeAppWindow& window)
{
    std::cout << "Qt TLS backend: " << QSslSocket::activeBackend().toStdString() << std::endl;
    QFile cert(SpoolTests::fixturePath("tests/fixtures/tls-test-cert.pem"));
    QFile key(SpoolTests::fixturePath("tests/fixtures/tls-test-key.pem"));
    require(cert.open(QIODevice::ReadOnly) && key.open(QIODevice::ReadOnly), "the TLS fixture opens");
    QSslServer server;
    auto config = QSslConfiguration::defaultConfiguration();
    config.setLocalCertificate(QSslCertificate(cert.readAll()));
    config.setPrivateKey(QSslKey(key.readAll(), QSsl::Rsa));
    server.setSslConfiguration(config);
    bool receivedRequest = false;
    QObject::connect(&server, &QTcpServer::pendingConnectionAvailable, &server, [&] {
        auto *socket = server.nextPendingConnection();
        QObject::connect(socket, &QTcpSocket::readyRead, &server, [&] { receivedRequest = true; });
        receivedRequest |= socket->bytesAvailable() > 0;
    });
    require(server.listen(QHostAddress::LocalHost), "the untrusted media server listens");
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    auto session = audioSession(directory, QStringLiteral("untrusted"), 10);
    session.url = QStringLiteral("https://127.0.0.1:%1/film.wav").arg(server.serverPort());
    player.play(session);
    waitUntil([&] { return !player.sessionActive(); }, "an untrusted film stops");
    require(player.errorText().contains(QStringLiteral("certificate")), "a failed certificate check is explained");
    require(!receivedRequest, "an untrusted server receives no HTTP request");
}

// Cases A, B, C and every "never" with real libmpv and a local HTTP server,
// driven by a deterministic test clock so loaded CI machines never race it.
void brokenStreamsEndWithAWordAndSlowOnesGoOn(const QString& directory, NativeAppWindow& window)
{
    constexpr qint64 second = 8000 * 2 * 6;
    const auto makeSession = [&](FaultyOrigin& origin, const QString& id, bool live = false) {
        PlaybackSession session = audioSession(directory, id, 40, 6);
        session.itemId = id;
        session.url = QStringLiteral("http://127.0.0.1:%1/film.wav").arg(origin.server.serverPort());
        session.runtimeTicks = live ? 0 : 400'000'000;
        session.sourceBitrate = second * 8;
        session.live = live;
        return session;
    };
    const QString wavPath = QUrl(audioSession(directory, QStringLiteral("broken-base"), 40, 6).url).toLocalFile();

    // Case A: breaks off at the same byte again and again -> fails at 60 s, not 40 s.
    {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        qint64 clockMs = 10'000;
        PlayerControllerTestAccess::setStallClock(player, [&] { return clockMs; });
        QString failedMessage;
        bool watched = false, reachedEnd = false;
        qint64 savedTicks = -1;
        QObject::connect(&player, &PlayerController::playbackStopped, &player,
            [&](const QString&, qint64 ticks, bool w, bool end, quint64, bool) {
                savedTicks = ticks;
                watched = w;
                reachedEnd = end;
            });
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player,
            [&](const QString&, qint64, const QString& msg, bool, std::optional<bool>) { failedMessage = msg; });
        player.play(makeSession(origin, QStringLiteral("case-a")));
        waitUntil([&] { return player.positionSeconds() > 0.4; }, "case A plays");
        origin.mode = FaultyOrigin::Mode::KeepBreaking;
        origin.dropAll();
        waitUntil(
            [&] {
                PlayerControllerTestAccess::pollNetwork(player);
                return player.buffering()
                    && player.networkMetrics().value(QStringLiteral("retry-attempts")).toLongLong() >= 2;
            },
            "case A runs dry after breaking off again and again");
        PlayerControllerTestAccess::tickBrokenStream(player);
        for (int s = 0; s < 40; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(failedMessage.isEmpty() && player.sessionActive(), "case A does not fire at 40 s");
        // Its core answers late, again and again. That does not stop the clock,
        // but while it owes an answer it is not the stream that is judged.
        for (int s = 0; s < 40; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::setAliveMisses(player, s < 19 ? s % 3 : 2);
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(failedMessage.isEmpty() && player.sessionActive(), "a core that owes an answer is not a broken stream");
        PlayerControllerTestAccess::setAliveMisses(player, 0);
        PlayerControllerTestAccess::tickBrokenStream(player);
        require(failedMessage == QLatin1String(PlaybackFailurePolicy::kBrokenStreamMessage) && !player.sessionActive(),
            "case A fails with the broken-stream word at 60 s");
        require(!watched && !reachedEnd && savedTicks > 0, "case A keeps place and does not mark watched");
        player.teardownMpv();
    }

    // Case B: vanished server on an HTTP play-url no longer ends silently as if over.
    {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        QString failedMessage;
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player,
            [&](const QString&, qint64, const QString& msg, bool, std::optional<bool>) { failedMessage = msg; });
        player.playLocalFiles({ QUrl(QStringLiteral("http://127.0.0.1:%1/film.wav").arg(origin.server.serverPort())) });
        waitUntil([&] { return player.positionSeconds() > 0.4; }, "case B play-url plays");
        const auto metric = [&](const char *name) {
            PlayerControllerTestAccess::pollNetwork(player);
            return player.networkMetrics().value(QLatin1String(name)).toLongLong();
        };
        waitUntil([&] { return metric("playback-epoch") > 0; },
            "the transport knows a link's play, so that it takes what comes later");
        origin.lose();
        waitUntil([&] { return !player.sessionActive(); }, "case B ends when server vanishes");
        require(failedMessage == QLatin1String(PlaybackFailurePolicy::kBrokenStreamMessage)
                && !player.errorText().isEmpty(),
            "case B reports a broken stream instead of a silent end");
        player.teardownMpv();
    }

    // A channel whose server is gone never opens. Nothing is wrong with its picture.
    {
        QTcpServer gone;
        require(gone.listen(QHostAddress::LocalHost), "a server of channels listens");
        const QString url = QStringLiteral("http://127.0.0.1:%1/channel.ts").arg(gone.serverPort());
        gone.close();
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        QString failedMessage;
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player,
            [&](const QString&, qint64, const QString& msg, bool, std::optional<bool>) { failedMessage = msg; });
        PlaybackSession channel;
        channel.itemId = QStringLiteral("channel");
        channel.itemType = QStringLiteral("Audio");
        channel.url = url;
        channel.live = true;
        player.play(channel);
        waitUntil([&] { return !failedMessage.isEmpty(); }, "a channel without a server fails");
        require(failedMessage == QLatin1String(PlaybackFailurePolicy::kBrokenStreamMessage),
            "and is told like a film whose stream stopped coming through");
        player.teardownMpv();
    }

    // Case C: server stays silent -> nothing at 40 s, fails at 60 s.
    {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        qint64 clockMs = 10'000;
        PlayerControllerTestAccess::setStallClock(player, [&] { return clockMs; });
        QString failedMessage;
        bool watched = false, reachedEnd = false;
        QObject::connect(&player, &PlayerController::playbackStopped, &player,
            [&](const QString&, qint64, bool w, bool end, quint64, bool) {
                watched = w;
                reachedEnd = end;
            });
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player,
            [&](const QString&, qint64, const QString& msg, bool, std::optional<bool>) { failedMessage = msg; });
        player.play(makeSession(origin, QStringLiteral("case-c")));
        waitUntil([&] { return player.positionSeconds() > 0.4; }, "case C plays");
        waitUntil(
            [&] {
                PlayerControllerTestAccess::pollNetwork(player);
                return player.buffering()
                    && player.networkMetrics().value(QStringLiteral("received-bytes")).toLongLong() > 0;
            },
            "case C buffers on silence");
        PlayerControllerTestAccess::tickBrokenStream(player);
        for (int s = 0; s < 40; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(failedMessage.isEmpty() && player.sessionActive(), "case C does not fire at 40 s");
        for (int s = 0; s < 20; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(failedMessage == QLatin1String(PlaybackFailurePolicy::kBrokenStreamMessage) && !watched && !reachedEnd,
            "case C fails at 60 s without marking watched");
        player.teardownMpv();
    }

    // Never: server back after 40 s recovers without a word; Buffering sign shows meanwhile.
    {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        qint64 clockMs = 10'000;
        PlayerControllerTestAccess::setStallClock(player, [&] { return clockMs; });
        bool failed = false;
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player, [&] { failed = true; });
        player.play(makeSession(origin, QStringLiteral("recover-40")));
        waitUntil([&] { return player.positionSeconds() > 0.4; }, "40 s recovery plays");
        waitUntil([&] { return player.bufferingShown(); }, "40 s recovery shows Buffering sign");
        const double stopped = player.positionSeconds();
        PlayerControllerTestAccess::tickBrokenStream(player);
        for (int s = 0; s < 40; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(!failed && player.sessionActive(), "40 s silent does not fail");
        origin.send(origin.body.size());
        waitUntil([&] { return !player.buffering() && player.positionSeconds() > stopped + 0.5; },
            "server back after 40 s goes on without a word");
        require(!failed, "no error after recovery");
        player.stop();
        player.teardownMpv();
    }

    // Never: slow but steady (0 breaks) and breaks once (1 break, then steady).
    for (const bool breakOnce : { false, true }) {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        qint64 clockMs = 10'000;
        PlayerControllerTestAccess::setStallClock(player, [&] { return clockMs; });
        bool failed = false;
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player, [&] { failed = true; });
        player.play(makeSession(origin, breakOnce ? QStringLiteral("break-once") : QStringLiteral("slow-steady")));
        waitUntil([&] { return player.positionSeconds() > 0.4; }, "slow/once plays");
        if (breakOnce) {
            origin.mode = FaultyOrigin::Mode::BreakOnce;
            origin.dropAll();
            waitUntil(
                [&] {
                    PlayerControllerTestAccess::pollNetwork(player);
                    return player.buffering() && origin.breaks >= 1
                        && player.networkMetrics().value(QStringLiteral("retry-attempts")).toLongLong() >= 1;
                },
                "single break occurs");
            origin.mode = FaultyOrigin::Mode::Normal;
        } else {
            waitUntil(
                [&] {
                    PlayerControllerTestAccess::pollNetwork(player);
                    return player.buffering();
                },
                "slow link buffers");
        }
        PlayerControllerTestAccess::tickBrokenStream(player);
        for (int step = 0; step < 8; ++step) {
            const double beforeEnd = player.bufferedUntil();
            const double beforePos = player.positionSeconds();
            origin.send(origin.available + static_cast<qint64>(0.8 * second));
            waitUntil(
                [&] {
                    return player.bufferedUntil() >= beforeEnd + 0.55 || player.positionSeconds() >= beforePos + 0.2;
                },
                "slow buffer grows or playback advances");
            for (int s = 0; s < 10; ++s) {
                clockMs += 1000;
                PlayerControllerTestAccess::tickBrokenStream(player);
            }
        }
        require(!failed && player.sessionActive(),
            breakOnce ? "a single break never triggers broken stream"
                      : "a slow steady link never triggers broken stream");
        player.stop();
        player.teardownMpv();
    }

    // Never: paused, sought by hand a moment ago, in the background, live channel, local file.
    {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        qint64 clockMs = 10'000;
        PlayerControllerTestAccess::setStallClock(player, [&] { return clockMs; });
        bool failed = false;
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player, [&] { failed = true; });
        player.play(makeSession(origin, QStringLiteral("never-guards")));
        waitUntil([&] { return player.positionSeconds() > 0.4; }, "guards plays");
        waitUntil([&] { return player.buffering(); }, "guards buffers");
        PlayerControllerTestAccess::tickBrokenStream(player);

        // Paused during break.
        player.setPaused(true);
        waitUntil([&] { return player.paused(); }, "paused during break");
        for (int s = 0; s < 120; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(!failed && player.sessionActive(), "never fires while paused");
        player.setPaused(false);
        waitUntil([&] { return !player.paused(); }, "unpaused");
        PlayerControllerTestAccess::tickBrokenStream(player);

        // Sought by hand a moment ago (after 55 s stalled, seek resets the clock).
        for (int s = 0; s < 55; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(!failed, "55 s does not fire");
        player.seek(20);
        waitUntil([&] { return PlayerControllerTestAccess::demuxedUntil(player) == 0; }, "the seek begins");
        for (int s = 0; s < 15; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(!failed && player.sessionActive(), "never fires right after a manual seek");

        // In the background.
        using WindowSystem = QWindowSystemInterface;
        const auto restoreState = qScopeGuard([] {
            WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
        });
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationHidden);
        for (int s = 0; s < 120; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(!failed && player.sessionActive(), "never fires in the background");
        WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
        player.stop();
        player.teardownMpv();

        // Live channel with its own reconnect.
        FaultyOrigin liveOrigin(wavPath);
        liveOrigin.send(3 * second);
        player.play(makeSession(liveOrigin, QStringLiteral("live-guard"), true));
        waitUntil([&] { return player.positionSeconds() > 0.4; }, "live plays");
        waitUntil([&] { return player.buffering(); }, "live buffers");
        PlayerControllerTestAccess::tickBrokenStream(player);
        for (int s = 0; s < 120; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(!failed && player.sessionActive(), "never fires for a live channel");
        player.stop();
        player.teardownMpv();

        // Local file on this device.
        PlaybackSession local = audioSession(directory, QStringLiteral("local-guard"), 10, 6);
        player.play(local);
        waitUntil([&] { return player.fileLoaded(); }, "local file loads");
        PlayerControllerTestAccess::tickBrokenStream(player);
        for (int s = 0; s < 120; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(!failed && player.sessionActive(), "never fires for files on this device");
        player.stop();
        player.teardownMpv();
    }

    // Round 2 faults (1, 3, 6, group seek):
    // 1. Optimized streaming OFF (FFmpeg HTTP) with a slow buffer fill must keep going.
    {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        player.setThreadedStreaming(false);
        qint64 clockMs = 10'000;
        PlayerControllerTestAccess::setStallClock(player, [&] { return clockMs; });
        bool failed = false;
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player, [&] { failed = true; });
        player.play(makeSession(origin, QStringLiteral("ffmpeg-slow")));
        waitUntil([&] { return player.positionSeconds() > 0.4; }, "ffmpeg slow plays");
        waitUntil([&] { return player.buffering(); }, "ffmpeg slow buffers");
        PlayerControllerTestAccess::tickBrokenStream(player);
        for (int step = 0; step < 8; ++step) {
            const double beforeEnd = player.bufferedUntil();
            const double beforePos = player.positionSeconds();
            origin.send(origin.available + static_cast<qint64>(0.8 * second));
            waitUntil(
                [&] {
                    return player.bufferedUntil() >= beforeEnd + 0.55 || player.positionSeconds() >= beforePos + 0.2;
                },
                "slow buffer grows or playback advances");
            for (int s = 0; s < 10; ++s) {
                clockMs += 1000;
                PlayerControllerTestAccess::tickBrokenStream(player);
            }
        }
        require(!failed && player.sessionActive(),
            "a slow stream with Optimized streaming off keeps going while its buffer grows");
        player.stop();
        player.teardownMpv();
    }

    // 3 & group seek: a >5 s sleep gap and a group seek (keepInStep) both reset the wait.
    {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        qint64 clockMs = 10'000;
        PlayerControllerTestAccess::setStallClock(player, [&] { return clockMs; });
        bool failed = false;
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player, [&] { failed = true; });
        player.play(makeSession(origin, QStringLiteral("sleep-and-group-seek")));
        waitUntil([&] { return player.positionSeconds() > 0.4; }, "sleep/group plays");
        waitUntil([&] { return player.buffering(); }, "sleep/group buffers");
        PlayerControllerTestAccess::tickBrokenStream(player);
        for (int s = 0; s < 55; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(!failed, "55 s does not fire");
        // Machine sleeps 120 s (> 5 s gap): resets wait instead of failing on wake.
        clockMs += 120'000;
        PlayerControllerTestAccess::tickBrokenStream(player);
        for (int s = 0; s < 55; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(!failed && player.sessionActive(), "waking from sleep does not fail a stalled stream");
        // Watch group seek via keepInStep also resets the wait.
        player.keepInStep(20);
        waitUntil([&] { return PlayerControllerTestAccess::demuxedUntil(player) == 0; }, "the group's seek begins");
        for (int s = 0; s < 15; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(!failed && player.sessionActive(), "a watch-group seek resets the wait");
        player.stop();
        player.teardownMpv();
    }

    // 6. cache-pause=no (as on webOS without Starfish): mpv never reports paused-for-cache,
    // yet a stream whose position stops moving with an empty buffer still fails at 60 s.
    {
        QTemporaryDir noPauseDir;
        require(noPauseDir.isValid(), "no-pause config dir");
        QFile conf(noPauseDir.filePath(QStringLiteral("mpv.conf")));
        require(conf.open(QIODevice::WriteOnly) && conf.write("ao=null\ncache-pause=no\n") > 0, "write cache-pause=no");
        conf.close();
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, noPauseDir.path() });
        qint64 clockMs = 10'000;
        PlayerControllerTestAccess::setStallClock(player, [&] { return clockMs; });
        QString failedMessage;
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player,
            [&](const QString&, qint64, const QString& msg, bool, std::optional<bool>) { failedMessage = msg; });
        player.play(makeSession(origin, QStringLiteral("no-cache-pause")));
        waitUntil([&] { return player.positionSeconds() > 0.4; }, "cache-pause=no plays");
        waitUntil(
            [&] { return PlayerControllerTestAccess::ranDry(player); }, "cache-pause=no runs dry and stands still");
        require(!player.buffering(), "cache-pause=no never sets m_buffering");
        PlayerControllerTestAccess::tickBrokenStream(player);
        for (int s = 0; s < 59; ++s) {
            clockMs += 1000;
            PlayerControllerTestAccess::tickBrokenStream(player);
        }
        require(failedMessage.isEmpty() && player.sessionActive(), "cache-pause=no still waits at 59 s");
        clockMs += 1000;
        PlayerControllerTestAccess::tickBrokenStream(player);
        require(failedMessage == QLatin1String(PlaybackFailurePolicy::kBrokenStreamMessage) && !player.sessionActive(),
            "cache-pause=no standstill still ends with a word at 60 s");
        player.teardownMpv();
    }
}

// Spool gives up on silence, not on slowness: an index that takes minutes to
// come in and an exact seek far from its keyframe go on for as long as data
// arrives, and end 60 s after the last of it.
void arrivingDataKeepsAStartAndASeekAlive(const QString& directory, NativeAppWindow& window)
{
    constexpr qint64 second = 8000 * 2 * 6;
    const QString wavPath = QUrl(audioSession(directory, QStringLiteral("alive-base"), 40, 6).url).toLocalFile();
    QTemporaryDir farKeyframes;
    require(farKeyframes.isValid(), "far keyframe config dir");
    QFile conf(farKeyframes.filePath(QStringLiteral("mpv.conf")));
    // Every exact seek decodes its way through the 20 s before the target.
    require(conf.open(QIODevice::WriteOnly) && conf.write("ao=null\nhr-seek-demuxer-offset=20\n") > 0,
        "write far keyframe config");
    conf.close();
    struct Watched {
        PlayerController player;
        qint64 clockMs = 10'000;
        QString failed;
        Watched(NativeAppWindow& window, const QString& config)
            : player(&window, nullptr, nullptr, {})
        {
            player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, config });
            PlayerControllerTestAccess::setStallClock(player, [this] { return clockMs; });
            QObject::connect(&player, &PlayerController::playbackLoadFailed, &player,
                [this](
                    const QString&, qint64, const QString& message, bool, std::optional<bool>) { failed = message; });
        }
        void pass(int seconds)
        {
            for (int s = 0; s < seconds && player.sessionActive(); ++s) {
                clockMs += 1000;
                PlayerControllerTestAccess::tickBrokenStream(player);
            }
        }
        bool goesOn() const
        {
            return failed.isEmpty() && player.sessionActive();
        }
        bool gaveUp() const
        {
            return failed == QLatin1String(PlaybackFailurePolicy::kBrokenStreamMessage) && !player.sessionActive();
        }
    };
    const auto session = [&](FaultyOrigin& origin, const QString& id) {
        PlaybackSession session = audioSession(directory, id, 40, 6);
        session.itemId = id;
        session.url = QStringLiteral("http://127.0.0.1:%1/film.wav").arg(origin.server.serverPort());
        session.runtimeTicks = 400'000'000;
        session.sourceBitrate = second * 8;
        return session;
    };

    const auto demuxedUntil = PlayerControllerTestAccess::demuxedUntil;

    // Before the file is open. FFmpeg says nothing about what it receives there,
    // and ends a silent start itself.
    for (const bool optimized : { true, false }) {
        FaultyOrigin origin(wavPath);
        Watched w(window, directory);
        w.player.setThreadedStreaming(optimized);
        w.player.play(session(origin, QStringLiteral("slow-index-%1").arg(optimized)));
        waitUntil([&] { return !origin.replies.isEmpty(); }, "the start of the film is asked for");
        for (int step = 1; step <= 12; ++step) {
            origin.send(step * 40);
            if (optimized)
                waitUntil(
                    [&] {
                        PlayerControllerTestAccess::pollNetwork(w.player);
                        return w.player.networkMetrics().value(QStringLiteral("copy-in-bytes")).toLongLong()
                            >= step * 40;
                    },
                    "a little more of the index arrives");
            w.pass(10);
            require(w.goesOn(), "a start goes on while its index still comes in");
        }
        require(!w.player.fileLoaded(), "two minutes on, the film is still opening");
        w.pass(49);
        require(w.goesOn(), "59 s of silence are no end");
        w.pass(2);
        require(optimized ? w.gaveUp() : w.goesOn(), "a start ends 60 s after the last data seen");
        w.player.stop();
        w.player.teardownMpv();
    }

    // An exact seek: the decoder takes every packet as it comes, so nothing
    // gathers in the cache and the position stays until the target is reached.
    for (const bool optimized : { true, false }) {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        Watched w(window, farKeyframes.path());
        w.player.setThreadedStreaming(optimized);
        // Exercise a range larger than one step of the origin.
        if (optimized) {
            w.player.setMaxStreamingThreads(2);
            w.player.setForceStreamingThreads(true);
        }
        w.player.play(session(origin, QStringLiteral("far-seek-%1").arg(optimized)));
        waitUntil([&] { return w.player.positionSeconds() > 0.4; }, "the film plays before the seek");
        w.player.seek(35);
        // Too little for a cache end, as in a seek that reads its way through
        // a file without an index. FFmpeg does not tell of it.
        for (int step = 1; optimized && step <= 12; ++step) {
            const auto received = [&] {
                PlayerControllerTestAccess::pollNetwork(w.player);
                return w.player.networkMetrics().value(QStringLiteral("copy-in-bytes")).toLongLong();
            };
            waitUntil([&] { return demuxedUntil(w.player) == 0; }, "nothing of the new place is there yet");
            const qint64 before = received();
            origin.send(15 * second + step * 40);
            waitUntil([&] { return received() > before; }, "a few bytes come in");
            w.pass(10);
            require(w.goesOn(), "a seek goes on while bytes come in");
        }
        for (int step = 1; step <= 12; ++step) {
            const double before = demuxedUntil(w.player);
            origin.send((15 + step) * second);
            waitUntil(
                [&] {
                    const double end = demuxedUntil(w.player);
                    return end > 14 && end > before;
                },
                "the stretch before the target comes in");
            w.pass(10);
            require(w.goesOn(), "an exact seek goes on while its data comes in");
        }
        require(w.player.seeking(), "two minutes on, the seek is still on its way");
        w.pass(49);
        require(w.goesOn(), "59 s of silence do not end a seek");
        w.pass(2);
        require(w.gaveUp(), "a seek ends 60 s after the last data");
        w.player.teardownMpv();
    }

    // Seeking back leaves the old, later end of the cache behind.
    {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        Watched w(window, farKeyframes.path());
        PlaybackSession late = session(origin, QStringLiteral("back-seek"));
        late.startTimeTicks = 360'000'000;
        origin.send(origin.body.size());
        w.player.play(late);
        // mpv tells the cache end four times a second. The film can be past 36 s
        // while the player still knows none, or one from the middle of the
        // reading that no step below would ever get beyond.
        waitUntil([&] { return w.player.positionSeconds() > 36.1 && demuxedUntil(w.player) > 36; },
            "a later part of the film plays and its cache end is known");
        origin.available = 0;
        w.player.seek(30);
        // Short of what is still cached from the start at 36 s.
        for (int step = 1; step <= 5; ++step) {
            const double before = demuxedUntil(w.player);
            origin.send((10 + step) * second);
            w.pass(1);
            waitUntil(
                [&] {
                    const double end = demuxedUntil(w.player);
                    return end > 9 && end < 30 && (before > 30 || end > before);
                },
                "the stretch before the earlier target comes in");
            w.pass(14);
            require(w.goesOn(), "a seek back goes on while its data comes in");
        }
        w.player.stop();
        w.player.teardownMpv();
    }

    // The player looks by itself, and performance logging has no say in it.
    {
        FaultyOrigin origin(wavPath);
        origin.send(3 * second);
        Watched w(window, directory);
        w.player.setThreadedStreaming(false);
        w.player.setLogStreamingPerformance(true);
        w.player.play(session(origin, QStringLiteral("logging-off")));
        waitUntil([&] { return w.player.buffering(); }, "the logged film runs dry");
        w.player.setLogStreamingPerformance(false);
        PlayerControllerTestAccess::setStallClock(w.player, [&w] { return w.clockMs += 1000; });
        PlayerControllerTestAccess::lookOften(w.player);
        waitUntil([&] { return w.gaveUp(); }, "a dead stream ends with the log switched off mid-film");
        w.player.teardownMpv();
    }
}

// The film runs out of data: it stops where it is, says so once the stop is
// long enough to notice, and goes on from there. The clock never runs on over
// a still picture, and so never jumps back.
void runningOutOfDataStopsPlayback(const QString& directory, NativeAppWindow& window)
{
    PlaybackSession session = audioSession(directory, QStringLiteral("stall"), 40, 6);
    StallingOrigin origin(QUrl(session.url).toLocalFile());
    constexpr qint64 second = 8000 * 2 * 6;
    session.url = QStringLiteral("http://127.0.0.1:%1/film.wav").arg(origin.server.serverPort());

    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    double shown = 0;
    double back = 0;
    // Until the player hears that the film ran dry its clock runs on, and on a
    // busy machine that news takes longer.
    double ahead = 0;
    bool dry = false;
    const auto look = [&] {
        const double now = player.positionSeconds();
        double& jump = player.buffering() && !dry ? ahead : back;
        jump = qMax(jump, shown - now);
        dry = player.buffering();
        shown = now;
    };
    const auto watch = [&](int milliseconds) {
        QElapsedTimer elapsed;
        for (elapsed.start(); elapsed.elapsed() < milliseconds; look())
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    };
    const auto until = [&](const std::function<bool()>& done, const char *what) {
        waitUntil(
            [&] {
                look();
                return done();
            },
            what);
    };

    const auto gather = [&] { return PlayerControllerTestAccess::mpvProperty(player, "cache-pause-wait").toDouble(); };

    // Others read the clock at the very moment a stall ends.
    QObject::connect(&player, &PlayerController::playbackStateChanged, &player, look);
    origin.send(3 * second);
    player.play(session);
    until([&] { return player.positionSeconds() > 0.5; }, "the film plays from what has arrived");
    require(!player.buffering(), "nothing is wrong yet");
    until([&] { return player.buffering(); }, "running out of data is noticed");
    require(!player.bufferingShown(), "a short stop is not worth a sign");
    const double stopped = player.positionSeconds();
    watch(1200);
    require(player.bufferingShown() && !player.paused(), "a longer one is");
    require(std::abs(player.positionSeconds() - stopped) < 0.05, "the clock stands still with the picture");
    require(gather() == 1.0, "a first stop is kept short");

    // Asking for a pause meanwhile holds the film even once there is data.
    player.setPaused(true);
    until([&] { return player.paused(); }, "pause is taken during the stall");
    require(!player.bufferingShown(), "a paused film is not waiting for anything");
    origin.send(7 * second);
    until([&] { return !player.buffering(); }, "enough has arrived");
    watch(300);
    require(player.paused() && std::abs(player.positionSeconds() - stopped) < 0.05, "it stays paused");
    player.setPaused(false);
    until([&] { return player.positionSeconds() > stopped + 0.5; }, "and goes on from the same place");

    until([&] { return player.buffering(); }, "it runs dry again");
    origin.send(8.5 * second);
    watch(700);
    require(player.buffering(), "a second or so would only run dry again");
    require(back < 0.2 && ahead < 0.5, "the clock never jumped back");

    // A seek out of the stall lands where there is no data either.
    player.seek(20);
    watch(4000);
    require(player.seeking() && player.bufferingShown(), "a seek that waits for data says so, however long it takes");
    require(player.positionSeconds() == 20, "with the clock at its target");
    shown = back = 0;
    origin.send(origin.body.size());
    until([&] { return player.positionSeconds() > 21; }, "it plays from its target once there is some");
    require(!player.seeking() && !player.buffering() && !player.bufferingShown(), "without the sign");
    require(back < 0.2, "the clock never jumped back after the seek");

    // A paused film with data at hand has got where it was going.
    player.setPaused(true);
    until([&] { return player.paused(); }, "it pauses");
    PlayerControllerTestAccess::leaveSeekOpen(player);
    until([&] { return !player.seeking(); }, "a paused seek is not waited for until the film resumes");
    player.stop();
    player.teardownMpv();
}

void starfishWaitsThroughATrickle(const QString& directory, NativeAppWindow& window)
{
    PlaybackSession session = audioSession(directory, QStringLiteral("starfish-trickle"), 20, 6);
    StallingOrigin origin(QUrl(session.url).toLocalFile());
    constexpr qint64 second = 8000 * 2 * 6;
    session.url = QStringLiteral("http://127.0.0.1:%1/film.wav").arg(origin.server.serverPort());
    PlayerController player(&window, nullptr, nullptr, {});
    QTemporaryDir settings;
    QFile conf(settings.filePath(QStringLiteral("mpv.conf")));
    require(settings.isValid() && conf.open(QIODevice::WriteOnly)
            && conf.write("ao=null\ncache-pause=no\ncache-pause-initial=yes\ncache-pause-wait=4\n") > 0,
        "start with the opposite cache settings");
    conf.close();
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, settings.path() });
    PlayerControllerTestAccess::emulateStarfishLoad(player);
    origin.send(3 * second);
    player.play(session);
    waitUntil([&] { return player.positionSeconds() > 0.5; }, "the film starts");
    require(PlayerControllerTestAccess::mpvProperty(player, "cache-pause") == "yes"
            && PlayerControllerTestAccess::mpvProperty(player, "cache-pause-initial") == "no"
            && PlayerControllerTestAccess::mpvProperty(player, "cache-pause-wait").toDouble() == 1,
        "the film opts into a short refill with no startup wait");
    PlayerControllerTestAccess::useStarfishWaitingSign(player);
    waitUntil([&] { return player.bufferingShown(); }, "a hard cutoff shows the waiting sign");
    const double held = player.positionSeconds();
    for (int n = 1; n <= 5; ++n) {
        origin.send(3 * second + n * second / 10);
        QElapsedTimer tick;
        tick.start();
        waitUntil([&] { return tick.elapsed() >= 150; }, "one demux poll");
        require(player.bufferingShown() && !player.paused(), "a trickle cannot clear the cache hold");
        require(std::abs(player.positionSeconds() - held) < 0.05, "the clock holds through the trickle");
    }
    origin.send(origin.body.size());
    waitUntil([&] { return !player.bufferingShown() && player.positionSeconds() >= held + 0.4; },
        "the clock and waiting sign resume together after refill");
    player.stop();
    player.teardownMpv();
}

// A jump begins anew: the first stop after it is kept short, whatever came before.
void aJumpForgetsStalls(const QString& directory, NativeAppWindow& window)
{
    PlaybackSession session = audioSession(directory, QStringLiteral("stall-jump"), 40, 6);
    StallingOrigin origin(QUrl(session.url).toLocalFile());
    constexpr qint64 second = 8000 * 2 * 6;
    session.url = QStringLiteral("http://127.0.0.1:%1/film.wav").arg(origin.server.serverPort());
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    const auto gather = [&] { return PlayerControllerTestAccess::mpvProperty(player, "cache-pause-wait").toDouble(); };
    origin.send(3 * second);
    player.play(session);
    waitUntil([&] { return player.buffering(); }, "the film runs dry");
    origin.send(8 * second);
    waitUntil([&] { return !player.buffering(); }, "it goes on");
    waitUntil([&] { return player.buffering(); }, "and runs dry again");
    waitUntil([&] { return gather() == 4.0; }, "stopping again gathers more");
    origin.send(23 * second);
    player.seek(20);
    waitUntil([&] { return !player.seeking() && player.positionSeconds() > 20.1; }, "the film plays after a jump");
    waitUntil([&] { return player.buffering(); }, "and runs dry there");
    waitUntil([&] { return gather() == 1.0; }, "the first stop after a jump is kept short again");
    player.stop();
    player.teardownMpv();
}

// What one entry of a playlist went through says nothing about the next: its
// first stop is kept short again.
void nextEntryForgetsStalls(const QString& directory, NativeAppWindow& window)
{
    const QString path = QUrl(audioSession(directory, QStringLiteral("stall-entry"), 12, 6).url).toLocalFile();
    StallingOrigin first(path);
    StallingOrigin second(path);
    constexpr qint64 secondBytes = 8000 * 2 * 6;
    const auto url = [](const StallingOrigin& origin) {
        return QUrl(QStringLiteral("http://127.0.0.1:%1/film.wav").arg(origin.server.serverPort()));
    };
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    const auto gather = [&] { return PlayerControllerTestAccess::mpvProperty(player, "cache-pause-wait").toDouble(); };
    first.send(3 * secondBytes);
    second.send(3 * secondBytes);
    player.playLocalFiles({ url(first), url(second) });
    waitUntil([&] { return player.buffering(); }, "the first entry runs dry");
    // Five more seconds. With only two the coming mpv does not go on after the stop.
    first.send(8 * secondBytes);
    waitUntil([&] { return !player.buffering(); }, "it goes on");
    waitUntil([&] { return player.buffering(); }, "and runs dry again");
    // mpv answers a question before it carries out what was queued earlier.
    waitUntil([&] { return gather() == 4.0; }, "stopping again gathers more");
    const QString entry = player.playbackItemId();
    first.send(first.body.size());
    waitUntil([&] { return player.playbackItemId() != entry && player.fileLoaded(); }, "the second entry starts");
    waitUntil([&] { return gather() == 1.0; }, "its first stop is kept short again");
    player.stop();
    player.teardownMpv();
}

// The connection is lost while a seek near the end still waits for its data.
// The file then ends at the target without a moment of it having played.
void unseenEndIsNotAFinishedFilm(const QString& directory, NativeAppWindow& window)
{
    enum class End { Lost, LostWhilePaused, Played };
    for (const End end : { End::Lost, End::LostWhilePaused, End::Played }) {
        const bool lost = end != End::Played;
        PlaybackSession session = audioSession(directory, QStringLiteral("unseen-end"), 40, 6);
        StallingOrigin origin(QUrl(session.url).toLocalFile());
        session.url = QStringLiteral("http://127.0.0.1:%1/film.wav").arg(origin.server.serverPort());
        session.itemId = QStringLiteral("film");
        session.runtimeTicks = 400'000'000;
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        bool ended = false;
        bool finished = false;
        qint64 saved = 0;
        qint64 again = -1;
        bool paused = false;
        QObject::connect(&player, &PlayerController::playbackStopped, &player,
            [&](const QString&, qint64 ticks, bool watched, bool reachedEnd, quint64, bool) {
                ended = true;
                finished = watched || reachedEnd;
                saved = ticks;
            });
        QObject::connect(&player, &PlayerController::playbackInterrupted, &player,
            [&](const QString&, qint64 ticks, bool, std::optional<bool>, bool held) {
                again = ticks;
                paused = held;
            });
        QObject::connect(&player, &PlayerController::playbackLoadFailed, &player,
            [&](const QString&, qint64 ticks, const QString&, bool, std::optional<bool>) { again = ticks; });
        origin.send(lost ? 8000 * 2 * 6 * 3 : origin.body.size());
        player.play(session);
        waitUntil([&] { return player.positionSeconds() > 0.5; }, "the film plays");
        if (!lost) {
            player.seek(40);
            waitUntil([&] { return ended; }, "a film whose end is there plays to it");
            require(finished && saved == session.runtimeTicks && again < 0, "and is finished");
            player.teardownMpv();
            continue;
        }
        player.seek(39);
        QElapsedTimer waiting;
        waiting.start();
        waitUntil([&] { return waiting.elapsed() > 1500; }, "nothing comes");
        require(player.seeking() && !ended, "the seek still waits");
        if (end == End::LostWhilePaused) {
            player.setPaused(true);
            waitUntil([&] { return player.paused(); }, "it is paused meanwhile");
        }
        origin.lose();
        if (end == End::LostWhilePaused) {
            require(!SpoolTests::waitForEvent([&] { return ended; }, 12000) && player.paused()
                    && player.errorText().isEmpty(),
                "a paused film waits for its server in peace");
            player.setPaused(false);
        }
        waitUntil([&] { return ended; }, "the lost connection ends the file");
        require(!finished, "a film is not finished when nothing played after the seek");
        require(saved < 100'000'000, "nor is its running time saved as the place reached");
        require(again == 390'000'000, "it is taken up again where the viewer wanted to be");
        require(!paused, "and plays on by itself");
        player.teardownMpv();
    }
}

// A clip too short to keep a margin at its end is over when mpv says so. A
// connection that breaks while a jump still waits says nothing of the kind.
void brokenJumpIsNotAWatchedClip(const QString& directory, NativeAppWindow& window)
{
    PlaybackSession session = audioSession(directory, QStringLiteral("broken-clip"), 4, 6);
    StallingOrigin origin(QUrl(session.url).toLocalFile());
    session.url = QStringLiteral("http://127.0.0.1:%1/clip.wav").arg(origin.server.serverPort());
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    bool ended = false;
    bool finished = false;
    qint64 again = -1;
    QObject::connect(&player, &PlayerController::playbackStopped, &player,
        [&](const QString&, qint64, bool watched, bool reachedEnd, quint64, bool) {
            ended = true;
            finished = watched || reachedEnd;
        });
    QObject::connect(&player, &PlayerController::playbackInterrupted, &player,
        [&](const QString&, qint64 ticks, bool, std::optional<bool>, bool) { again = ticks; });
    origin.send(8000 * 2 * 6 * 3); // less, and mpv waits for more before it begins
    player.play(session);
    waitUntil([&] { return player.positionSeconds() > 0.3; }, "the clip plays");
    player.seek(3.5);
    require(!SpoolTests::waitForEvent([&] { return ended; }, 1000) && player.seeking(), "the jump waits for data");
    origin.lose();
    waitUntil([&] { return ended; }, "the lost connection ends the clip");
    require(!finished && again == 35'000'000, "nothing played after the jump, so the clip is not watched");
    player.teardownMpv();
}

// Resumed near its end, taken back to its beginning and watched from there:
// the stream has shown that it works, so Spool opens it again by itself.
void playbackAfterAJumpBackwardsIsProgress(const QString& directory, NativeAppWindow& window)
{
    PlaybackSession session = audioSession(directory, QStringLiteral("jump-back"), 120, 6);
    StallingOrigin origin(QUrl(session.url).toLocalFile());
    session.url = QStringLiteral("http://127.0.0.1:%1/film.wav").arg(origin.server.serverPort());
    session.startTimeTicks = 600'000'000;
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    std::optional<bool> resumable;
    QObject::connect(&player, &PlayerController::playbackInterrupted, &player,
        [&](const QString&, qint64, bool again, std::optional<bool>, bool) { resumable = again; });
    origin.send(origin.body.size());
    player.play(session);
    waitUntil([&] { return player.fileLoaded() && player.positionSeconds() > 60.3; }, "the film goes on at a minute");
    origin.available = 8000 * 2 * 6 * 42;
    player.seek(5);
    waitUntil([&] { return !player.seeking() && player.positionSeconds() < 20; }, "it jumps back");
    player.setPlaybackSpeed(8);
    waitUntil([&] { return player.positionSeconds() > 38; }, "half a minute plays from there");
    origin.lose();
    waitUntil([&] { return resumable.has_value(); }, "the lost connection ends the stream");
    require(*resumable, "what played after the jump counts, though it lies before the start");
    player.teardownMpv();
}

// Seeks that follow each other quickly end in one restart, and a clip can be
// shorter than what a seek to the end leaves to play.
void playedEndsAreFinished(const QString& directory, NativeAppWindow& window)
{
    const auto finishes = [&](int seconds, const QList<double>& seeks, const char *message) {
        PlaybackSession session = audioSession(directory, QStringLiteral("played-end"), seconds, 6);
        session.itemId = QStringLiteral("film");
        session.runtimeTicks = qint64(seconds) * 10'000'000;
        PlayerController player(&window, nullptr, nullptr, {});
        player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
        bool ended = false;
        bool finished = false;
        QObject::connect(&player, &PlayerController::playbackStopped, &player,
            [&](const QString&, qint64, bool, bool reachedEnd, quint64, bool autoAdvance) {
                ended = true;
                finished = reachedEnd && autoAdvance;
            });
        player.play(session);
        waitUntil([&] { return player.positionSeconds() > 0.3; }, "the film plays");
        for (const double seconds : seeks)
            player.seek(seconds);
        require(seconds > 5 || player.positionSeconds() == seeks.last(), "a short clip can be sought to its end");
        waitUntil([&] { return ended; }, "it ends");
        require(finished, message);
        player.teardownMpv();
    };
    finishes(40, { 38.3, 38.5 }, "two seeks and a second of film are a finished film");
    finishes(40, { 5, 10, 20, 30, 38.5 }, "so are five");
    finishes(3, { 2.9 }, "a short clip sought to its end is finished");
}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
int partialAppend(int argc, char **argv)
{
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    QGuiApplication application(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    QTemporaryDir directory;
    QFile config(directory.filePath("mpv.conf"));
    require(config.open(QIODevice::WriteOnly) && config.write("ao=null\n") == 8, "the player is silent");
    config.close();
    NativeAppWindow window(QStringLiteral("partial-append"));
    window.resize(320, 180);
    MpvVideoItem video(window.contentItem());
    video.setSize(window.size());
    window.show();
    DatabaseManager database;
    require(database.initialize(directory.filePath("queue.sqlite")), "the queue database opens");
    ProviderRegistry registry(&database);
    SourceHub hub(&registry);
    PlayerController player(&window, hub.playback(), nullptr, {});
    AppController app(&database, &hub, nullptr, &player);
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
    QStringList errors;
    QObject::connect(&app, &AppController::toastMessage, [&](const QString& message, bool error) {
        if (error)
            errors.append(message);
    });
    const QUrl song(SpoolTests::audioSession(directory.path(), "song", 20).url);
    const QUrl missing = QUrl::fromLocalFile(directory.filePath("gone.m3u"));
    app.playLocalFiles({ song });
    waitUntil([&] { return player.fileLoaded(); }, "the queue plays");
    app.playLocalFiles({ song, missing }, true);
    waitUntil([&] { return !errors.isEmpty() && player.localPlaylistEntries().size() == 2; },
        "the good file stays and the refused list is reported");
    require(errors.size() == 1 && errors.first().contains("gone.m3u") && !errors.first().contains("song.wav"),
        "only the file that could not join is named");
    app.playLocalFiles({ missing, song }, true);
    waitUntil([&] { return errors.size() == 2 && player.localPlaylistEntries().size() == 3; },
        "a refusal never loses a later addition");
    app.playLocalFiles({ song }, true);
    waitUntil([&] { return player.localPlaylistEntries().size() == 4; }, "a good addition succeeds");
    require(errors.size() == 2, "success needs no notice");
    QFile list(directory.filePath("two.m3u"));
    require(list.open(QFile::WriteOnly) && list.write("song.wav\nsong.wav\n") == 18, "a list names two songs");
    list.close();
    app.playLocalFiles({ QUrl::fromLocalFile(list.fileName()), missing });
    app.playLocalFiles({ song }, true);
    waitUntil([&] { return player.fileLoaded() && player.localPlaylistEntries().size() == 3; },
        "files added during preparation follow the opened list");
    require(errors.size() == 3 && errors.last().contains("gone.m3u"), "a partial opening also names the refusal");

    // A held key asks for the next step before the last one is drawn. Drawing
    // each of them would leave a long list seconds behind the viewer.
    const auto ids = [&] {
        QStringList result;
        for (const auto& row : player.localPlaylistEntries())
            result.append(row.toMap().value("id").toString());
        return result;
    };
    const auto seen = ids();
    int drawn = 0;
    const auto counted = QObject::connect(&player, &PlayerController::localPlaylistChanged, [&] { ++drawn; });
    for (int step = 0; step < 30; ++step)
        require(player.moveLocalPlaylistRange(step % 2, 1, 1 - step % 2, step > 0), "a held key takes another step");
    require(player.moveLocalPlaylistRange(0, 1, 2, true), "the last step goes to the end");
    waitUntil([&] { return ids() == QStringList { seen[1], seen[2], seen[0] }; }, "the row ends where the key left it");
    QObject::disconnect(counted);
    require(drawn == 1, "steps that are already overtaken are not drawn");

    // Letting go of the picture runs events. A media key among them finds the
    // list still there and its core gone.
    QTimer mediaKey;
    int pressed = 0;
    QObject::connect(&mediaKey, &QTimer::timeout, [&] {
        pressed += player.localPlaylist();
        player.stepLocalPlaylist(1);
    });
    mediaKey.start(0);
    PlaybackSession film;
    film.itemId = QStringLiteral("film");
    film.url = QUrl::fromLocalFile(SpoolTests::fixturePath("tests/fixtures/two-subtitles.mkv")).toString();
    film.playMethod = QStringLiteral("DirectPlay");
    player.play(film);
    mediaKey.stop();
    require(pressed > 0, "the key arrives while the list gives way");
    waitUntil([&] { return player.fileLoaded() && player.playbackItemId() == film.itemId; }, "the film plays");
    player.stop();
    return EXIT_SUCCESS;
}
[[maybe_unused]] const bool partialRegistered = SpoolTests::registerTest("player-playlist-add", partialAppend);
#endif

void looseFileControls(const QString& directory, NativeAppWindow& window)
{
    DatabaseManager database;
    require(database.initialize(directory + "/controls.sqlite"), "controls database");
    ProviderRegistry registry(&database);
    SourceHub hub(&registry);
    PlayerController player(&window, hub.playback(), nullptr, {});
    AppController app(&database, &hub, nullptr, &player);
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    const QUrl file(audioSession(directory, "step", 60).url);
    app.settings()->setValue("remote/acceptCommands", true);
    app.playLocalFiles({ file, file });
    waitUntil([&] { return player.playbackStarted() && app.playQueue()->count() == 2; }, "two files open");
    const auto step = [&](const QString& command, int row) {
        const QString expected = app.playQueue()->itemAt(row).id;
        emit hub.accountEvent({}, "remote", { { "command", command } });
        waitUntil(
            [&] {
                return (player.playbackStarted() && player.playbackItemId() == expected)
                    || !app.playbackRetryMessage().isEmpty();
            },
            "the remote step settles");
        require(player.playbackItemId() == expected && player.localPlaylist(), "the remote steps through mpv entries");
    };
    app.setSleepTimerMinutes(-1);
    step("next", 1);
    require(app.sleepTimerMode() == "off", "a manual step leaves the timer with the old file");
    step("previous", 0);
    app.stopPlayback();

    const QUrl shortFile(audioSession(directory, "before-sleep", 2).url);
    app.playLocalFiles({ shortFile, file });
    waitUntil([&] { return player.playbackStarted() && app.playQueue()->count() == 2; }, "the first file plays");
    const QString first = player.playbackItemId();
    app.setSleepTimerMinutes(-1);
    require(app.sleepTimerMode() == "afterCurrent", "End of this item arms on the current file");
    waitUntil([&] { return !player.sessionActive() || player.playbackItemId() != first; }, "the first file ends");
    require(!player.sessionActive() && app.sleepTimerMode() == "off", "sleep stops before the second file");
}

void retryFailedLooseFile(const QString& directory, NativeAppWindow& window)
{
    DatabaseManager database;
    require(database.initialize(directory + "/retry.sqlite"), "retry database");
    ProviderRegistry registry(&database);
    SourceHub hub(&registry);
    PlayerController player(&window, hub.playback(), nullptr, {});
    AppController app(&database, &hub, nullptr, &player);
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    const auto retryAvailable = [&] { return !app.playbackRetryMessage().isEmpty(); };
    const QUrl first(SpoolTests::audioSession(directory, "first", 1).url);
    const QUrl missing = QUrl::fromLocalFile(QDir(directory).filePath("missing.wav"));
    const QUrl tail(SpoolTests::audioSession(directory, "tail", 3).url);
    int errors = 0;
    QObject::connect(&app, &AppController::toastMessage, [&](const QString&, bool error) {
        if (error)
            ++errors;
    });
    app.playExternalFiles({ first, missing, tail }, false, 0, true);
    waitUntil([&] { return !player.sessionActive() || (player.fileLoaded() && player.title() == "tail.wav"); },
        "the missing middle file is skipped");
    require(player.sessionActive() && !retryAvailable() && errors == 1,
        "a broken entry reports a plain error and the following track plays");
    app.stopPlayback();
    app.playExternalFiles({ first, missing }, false, 0, true);
    waitUntil([&] { return !player.sessionActive(); }, "a missing final entry ends playback");
    require(retryAvailable() && player.title() == "missing.wav", "the last failed entry is retryable");
    SpoolTests::audioSession(directory, "missing", 10);
    app.retryPlayback();
    require(app.playbackRetrying() && !retryAvailable(), "local retry consumes the action once");
    waitUntil([&] { return player.fileLoaded(); }, "the repaired file plays");
    const auto entries = player.localPlaylistEntries();
    require(!app.playbackRetrying() && player.title() == "missing.wav" && entries.size() == 1,
        "retry starts with the failed final file");
    app.stopPlayback();

    const QUrl unavailable = QUrl::fromLocalFile(QDir(directory).filePath("unavailable.wav"));
    app.playExternalFiles({ unavailable }, false, 70'000'000, true);
    waitUntil([&] { return !player.sessionActive() && retryAvailable(); }, "missing loose file fails");
    SpoolTests::audioSession(directory, "unavailable", 15);
    app.retryPlayback();
    waitUntil([&] { return player.sampledPositionSeconds().has_value(); }, "loose retry begins playing");
    require(player.sampledPositionSeconds().value_or(0) >= 6.9, "loose retry resumes at seven seconds");
    require(player.title() == "unavailable.wav" && player.positionSeconds() < 9, "the same file resumes");
    app.playExternalFiles({ tail }, true, 0, true);
    player.stepLocalPlaylist(1);
    waitUntil(
        [&] {
            return !player.sessionActive()
                || (player.title() == "tail.wav" && player.sampledPositionSeconds().has_value());
        },
        "the remaining file starts");
    require(player.sessionActive() && player.positionSeconds() < 2, "only the retried file takes the resume position");
    app.stopPlayback();
    player.teardownMpv();
}

void localPlaylistLifecycle(const QString& directory, NativeAppWindow& window)
{
    const PlaybackSession first = audioSession(directory, QStringLiteral("native-first"), 1);
    const PlaybackSession tail = audioSession(directory, QStringLiteral("native-tail"), 1);
    QFile playlist(directory + QStringLiteral("/native-redirect.data"));
    require(playlist.open(QIODevice::WriteOnly), "redirect playlist fixture opens");
    const QByteArray contents = QByteArrayLiteral("#EXTM3U\n") + QUrl(first.url).toLocalFile().toUtf8() + '\n';
    require(playlist.write(contents) == contents.size(), "redirect playlist fixture writes");
    playlist.close();
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    QStringList endedIds;
    QObject::connect(
        &player, &PlayerController::localEntryEnded, &player, [&](const QString& id, qint64 ticks, bool completed) {
            require(completed && ticks > 0 && player.sessionActive(),
                "native entry end is completed without tearing down the whole playlist session");
            endedIds.append(id);
        });
    int providerStops = 0;
    QObject::connect(&player, &PlayerController::playbackStopped, &player, [&] { ++providerStops; });
    PlayerControllerTestAccess::installBrokenFilter(player);
    bool bypassed = false;
    QObject::connect(&player, &PlayerController::audioFilterBypassedChanged, &player,
        [&] { bypassed |= player.audioFilterBypassed(); });
    player.playLocalFiles({ QUrl::fromLocalFile(playlist.fileName()), QUrl(tail.url) });
    waitUntil([&] { return endedIds.size() == 2 && !player.sessionActive(); },
        "mpv redirect expands and plays the following file before final idle teardown");
    require(bypassed, "the local playlist recovered from its broken startup filter");
    require(endedIds[0] != endedIds[1] && providerStops == 0,
        "native entries retain distinct mpv identities and do not trigger provider queue/autoplay");
    player.teardownMpv();

    // Leave Qt's event queue untouched across a normal track boundary.
    // Read mpv directly so processing the hook on the GUI thread cannot pass.
    PlayerController gapless(&window, nullptr, nullptr, {});
    gapless.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    PlayerControllerTestAccess::installBrokenFilter(gapless);
    const auto next = audioSession(directory, QStringLiteral("native-next"), 10);
    gapless.playLocalFiles({ QUrl(first.url), QUrl(next.url) });
    waitUntil([&] { return gapless.fileLoaded() && gapless.audioFilterBypassed(); },
        "the first local entry starts on its retry");
    require(PlayerControllerTestAccess::retriedCurrentEntry(gapless), "the automatic restart retains its retry guard");
    const QString firstItem = gapless.playbackItemId();
    const QString firstId = gapless.localPlaylistEntries().first().toMap().value(QStringLiteral("id")).toString();
    QElapsedTimer blocked;
    blocked.start();
    const auto tailPlaying = [&] {
        // Not the path: mpv rewrites it with backslashes on Windows.
        return PlayerControllerTestAccess::mpvProperty(gapless, "playlist-playing-pos") == "1"
            && !PlayerControllerTestAccess::mpvProperty(gapless, "time-pos").isEmpty();
    };
    while (!tailPlaying() && blocked.elapsed() < 3000)
        QThread::msleep(5);
    require(tailPlaying(), "mpv starts the next track while the main thread is blocked");
    waitUntil([&] { return gapless.fileLoaded() && gapless.playbackItemId() != firstItem; },
        "the controller observes the second track after the main thread resumes");
    gapless.selectLocalPlaylistEntry(firstId);
    waitUntil([&] { return gapless.fileLoaded() && gapless.playbackItemId() == firstItem; },
        "the viewer can select the first track again");
    require(!PlayerControllerTestAccess::retriedCurrentEntry(gapless), "a new selection gets its own retry");
    gapless.stop();
    gapless.teardownMpv();

    // Next, and at once the row it leads to is moved: in the order of the keys.
    PlayerController edited(&window, nullptr, nullptr, {});
    edited.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    QList<QUrl> queue;
    for (const auto *name : { "edited-a", "edited-b", "edited-c" })
        queue.append(QUrl(audioSession(directory, QString::fromLatin1(name), 10).url));
    edited.playLocalFiles(queue);
    waitUntil([&] { return edited.fileLoaded() && edited.localPlaylistEntries().size() == 3; }, "the queue plays");
    const auto titles = [&] {
        QStringList titles;
        for (const QVariant& entry : edited.localPlaylistEntries())
            titles.append(entry.toMap().value(QStringLiteral("title")).toString().chopped(4));
        return titles;
    };
    edited.stepLocalPlaylist(1);
    require(edited.moveLocalPlaylistRange(1, 1, 2), "a row moves");
    waitUntil([&] { return titles() == QStringList { "edited-a", "edited-c", "edited-b" }; },
        "the viewer sees the new order when mpv answers");
    waitUntil(
        [&] { return edited.fileLoaded() && edited.title() != QLatin1String("edited-a.wav"); }, "the next file starts");
    require(edited.title() == QLatin1String("edited-b.wav"), "a move right after Next does not change what Next meant");
    const QUrl gone = QUrl::fromLocalFile(directory + QStringLiteral("/gone.m3u"));
    QStringList refused;
    QObject::connect(
        &edited, &PlayerController::localFilesLoaded, [&](const QList<QUrl>& added, const QStringList& failed) {
            require(added.isEmpty(), "mpv did not add the missing list");
            refused = failed;
        });
    require(edited.appendLocalFiles({ gone }), "the missing list is submitted");
    waitUntil([&] { return !refused.isEmpty(); }, "the missing list is refused");
    require(refused == QStringList { gone.fileName() } && edited.localPlaylistEntries().size() == 3,
        "a list that cannot be read has not joined the queue");
    edited.stop();
    edited.teardownMpv();

    QFile empty(directory + QStringLiteral("/native-empty.m3u"));
    require(empty.open(QIODevice::WriteOnly), "empty native playlist fixture opens");
    require(empty.write("#EXTM3U\n") == 8, "empty native playlist fixture writes");
    empty.close();
    player.playLocalFiles({ QUrl::fromLocalFile(empty.fileName()) });
    waitUntil([&] { return !player.sessionActive() && !player.errorText().isEmpty(); },
        "a real zero-entry playlist is rejected with an error instead of remaining active and preparing");
    player.teardownMpv();

    // What the viewer reads, after the formatter that replaces raw player errors.
    PlayerController unplayable(&window, nullptr, nullptr, {});
    unplayable.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    const auto problemWith = [&](const QUrl& url) {
        unplayable.playLocalFiles({ url });
        waitUntil([&] { return !unplayable.sessionActive() && !unplayable.errorText().isEmpty(); },
            "an unplayable file ends");
        return UserErrorFormatter::format(unplayable.errorText(), UserErrorFormatter::Context::Playback);
    };
    QFile notes(directory + QStringLiteral("/notes.txt"));
    require(notes.open(QIODevice::WriteOnly) && notes.write("not a film\n") > 0, "text fixture writes");
    notes.close();
    require(problemWith(QUrl::fromLocalFile(notes.fileName())).contains(QStringLiteral("isn’t a video or audio file")),
        "a file of another kind says so");
    QTcpServer closed;
    require(closed.listen(QHostAddress::LocalHost), "a free port is found");
    const QUrl deadLink(QStringLiteral("http://127.0.0.1:%1/film.mkv").arg(closed.serverPort()));
    closed.close();
    require(problemWith(deadLink).contains(QStringLiteral("couldn’t open that link")),
        "a link that cannot be reached is blamed on the link");
    unplayable.teardownMpv();
}

// Opening a file in place of a library item is the end of that item's play:
// where the viewer was is saved for it, and outlives this run.
void libraryItemKeepsItsPlaceWhenAFileTakesOver(const QString& directory, NativeAppWindow& window)
{
    QTemporaryDir state;
    require(state.isValid(), "library switch fixture directory opens");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QFile::encodeName(state.filePath(QStringLiteral("credentials"))));
    const PlaybackSession media = audioSession(directory, QStringLiteral("library-switch"), 60);
    const PlaybackSession file = audioSession(directory, QStringLiteral("opened-file"), 60);
    const QVariantList inventory { QVariantMap { { QStringLiteral("path"), QUrl(media.url).toLocalFile() },
        { QStringLiteral("downloadId"), QStringLiteral("watched-policy") },
        { QStringLiteral("modified"), QFileInfo(QUrl(media.url).toLocalFile()).lastModified() },
        { QStringLiteral("metadata"),
            QVariantMap { { QStringLiteral("title"), media.title },
                { QStringLiteral("type"), QStringLiteral("AudioBook") },
                { QStringLiteral("runtimeTicks"), media.runtimeTicks } } } } };
    DatabaseManager database;
    require(database.initialize(state.filePath(QStringLiteral("cache.sqlite"))), "library switch database");
    ProviderRegistry registry(&database);
    SourceHub hub(&registry);
    const QString account = QStringLiteral("library-switch");
    std::unique_ptr<LocalProvider> library;
    const auto mount = [&] {
        hub.replaceSource(account, [&]() -> Provider * {
            library.reset();
            library = std::make_unique<LocalProvider>(account, QStringList {}, nullptr, inventory, state.path());
            library->scan();
            return library.get();
        });
    };
    mount();
    const auto items = QCoro::waitFor(library->fetchLatestItems());
    require(items.size() == 1, "the library holds the fixture");
    const QString rawId = items.front().id;
    const QString itemId = hub.scoped(account, rawId);
    const auto saved = [&] { return QCoro::waitFor(library->fetchItemDetails(rawId)); };
    PlayerController player(&window, hub.playback(), nullptr, {});
    AppController app(&database, &hub, nullptr, &player);
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    const auto at = [&](double seconds) {
        // Where mpv says it is: a seek's target shows before mpv has gone there.
        const auto sampled = player.sampledPositionSeconds();
        return player.fileLoaded() && !player.seeking() && sampled && std::abs(*sampled - seconds) < 1.0;
    };

    app.playLocalFiles({ QUrl(file.url) });
    waitUntil([&] { return player.localPlaylist() && player.playbackStarted(); }, "the opened file plays first");
    app.playItemId(itemId);
    waitUntil([&] { return player.playbackStarted() && player.playbackItemId() == itemId; }, "the library takes over");
    require(app.playQueue()->currentItem().id == itemId, "closing the file keeps the library queue");
    app.playQueue()->flushPersistence();
    require(QCoro::waitFor(database.loadSettingAsync("playback/localQueue")).contains(itemId),
        "the library queue is saved again");
    app.stopPlayback();

    app.playItemId(itemId);
    waitUntil([&] { return player.fileLoaded() && app.playingItemId() == itemId; }, "the library item plays");
    player.seek(20.0);
    waitUntil([&] { return at(20.0); }, "the library item reaches twenty seconds");
    // Past what the seek itself saved: only the switch can save this place.
    waitUntil([&] { return player.sampledPositionSeconds().value_or(0) > 23.0; }, "the library item plays on");
    const double left = *player.sampledPositionSeconds();
    app.playLocalFiles({ QUrl(file.url) }, false);
    waitUntil([&] { return player.localPlaylist() && player.fileLoaded(); }, "the opened file takes over");
    player.seek(45.0);
    waitUntil([&] { return at(45.0); }, "the opened file reaches a place of its own");
    app.stopPlayback();
    waitUntil([&] { return !player.sessionActive(); }, "the opened file stops");
    const auto kept = [&] { return std::abs(saved().resumeTicks / 10'000'000.0 - left) < 1.0; };
    waitUntil(kept, "the library item's place at the switch is saved, not the file's");
    waitForStoredState(state, saved());
    mount();
    require(kept(), "a library read from disk again still holds that place");
    app.playItemId(itemId);
    waitUntil([&] { return player.fileLoaded() && app.playingItemId() == itemId; }, "the library item plays again");
    waitUntil([&] { return at(left); }, "the library item goes on from its saved place");
    app.stopPlayback();
    waitUntil([&] { return !player.sessionActive(); }, "the library item stops");
    player.teardownMpv();
}

QByteArray wavBytes(const QString& directory, const QString& name, int seconds)
{
    QFile file(QUrl(audioSession(directory, name, seconds).url).toLocalFile());
    require(file.open(QIODevice::ReadOnly), "audio fixture reads back");
    return file.readAll();
}

// One list can hold music and films, whatever the files are called. What each
// entry holds decides whether it plays as music or as video.
void looseFilesPlayAsWhatTheyHold(const QString& directory, NativeAppWindow& window)
{
    const auto copy = [&](const QString& name, const QByteArray& bytes) {
        QFile file(directory + QLatin1Char('/') + name);
        require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "loose fixture writes");
        return QUrl::fromLocalFile(file.fileName());
    };
    const QByteArray song = wavBytes(directory, QStringLiteral("loose-song"), 3);
    // Six seconds of a black MPEG-4 picture without sound.
    const QByteArray film = QByteArray::fromBase64(
        "GkXfo6NChoEBQveBAULygQRC84EIQoKIbWF0cm9za2FCh4EEQoWBAhhTgGcBAAAAAAACnBFNm3TAv4RA+TUFTbuLU6uEFUmpZlOs"
        "gaFNu4tTq4QWVK5rU6yBzE27jFOrhBJUw2dTrIIBYk27jFOrhBxTu2tTrIICgOwBAAAAAAAAUwAAAAAAAAAAAAAAAAAAAAAAAAAA"
        "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAFUmpZqa/hMJmkqoq"
        "17GDD0JATYCETGF2ZldBhExhdmZEiYhAt3AAAAAAABZUrmtAkL+EVnoRt64BAAAAAAAAgdeBAXPFiAAAAAAAAAABnIEAIrWcg3Vu"
        "ZIiBAIaPVl9NUEVHNC9JU08vQVNQg4EBI+ODhB3NZQDgmLCBELqBEJqBAlWwjFW5gQFVt4EBVbiBAlXugQDsAQAAAAAAAAIAAGOi"
        "ngAAAbABAAABtYkTAAABAAAAASAAxI2IABUAhAIUYxJUw2fVv4RBBQygc3PMY8CLY8WIAAAAAAAAAAFnyJdFo4dFTkNPREVSRIeK"
        "TGF2YyBtcGVnNGfIoUWjiERVUkFUSU9ORIeTMDA6MDA6MDYuMDAwMDAwMDAwAB9DtnVAor+EXpvPu+eBAKOVgQAAgAAAAbMAEAcA"
        "AAG2FgUYI9t+o4uBAfQAAAABtl8CN6OLgQPoAAAAAbZrARuji4EF3AAAAAG2XwI3o4uBB9AAAAABtmsBG6OLgQnEAAAAAbZfAjej"
        "i4ELuAAAAAG2awEbo4uBDawAAAABtl8CN6OLgQ+gAAAAAbZrARuji4ERlAAAAAG2XwI3o4uBE4gAAAABtmsBGx9DtnWXv4RAb8Ct"
        "54IVfKOLgQAAAAAAAbZfAjccU7trl7+E0Vo0b7uPs4EAt4r3gQHxggG88IEJ");
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    using WindowSystem = QWindowSystemInterface;
    const auto restore = qScopeGuard(
        [] { WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive); });
    WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
    watchAndroidVideo(player);
    player.playLocalFiles({ copy(QStringLiteral("named-song.wav"), song), copy(QStringLiteral("a-film.mkv"), film),
        copy(QStringLiteral("song-without-a-suffix"), song) });
    require(player.mediaKind() == QLatin1String("audio"), "a file with an audio file's name opens as music");
    const auto plays = [&](int index, const char *kind, const char *message) {
        const QString id = player.localPlaylistEntries().value(index).toMap().value(QStringLiteral("id")).toString();
        player.selectLocalPlaylistEntry(id);
        waitUntil(
            [&] {
                return player.fileLoaded() && player.playbackItemId() == QStringLiteral("local-playlist:") + id
                    && player.mediaKind() == QLatin1String(kind);
            },
            message);
        require(player.localPlaylistEntries().value(index).toMap().value(QStringLiteral("audio")).toBool()
                == (QLatin1String(kind) == QLatin1String("audio")),
            message);
    };
    waitUntil([&] { return player.fileLoaded(); }, "the first loose file loads");
    WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationHidden);
    require(!player.pauseRequested(), "a song continues behind the lock screen");
    plays(1, "video", "a film after a song plays as video");
    require(player.pauseRequested(), "the film after the song waits behind the lock screen");
    WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationActive);
    player.setPaused(false);
    plays(2, "audio", "a song plays as music whatever it is called");
    player.stop();
    WindowSystem::handleApplicationStateChanged<WindowSystem::SynchronousDelivery>(Qt::ApplicationSuspended);
    player.playLocalFiles({ QUrl::fromLocalFile(directory + QStringLiteral("/a-film.mkv")) });
    require(player.pauseRequested(), "a new film also starts paused while hidden");
    waitUntil([&] { return player.fileLoaded() && player.paused(); }, "the film stays paused when loaded");
    player.stop();
    player.teardownMpv();
}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
// What another app lends plays from the one time it was opened, and lends
// nothing but itself: a list inside it opens none of the files it names.
void lentFilesPlayOnceAndAlone(const QString& directory, NativeAppWindow& window)
{
    SpoolTests::Lender lender;
    const QByteArray song = wavBytes(directory, QStringLiteral("lent-song"), 20);
    const QString secret = QUrl(audioSession(directory, QStringLiteral("not-lent"), 20).url).toLocalFile();
    const auto lend = [&](int id, const QString& name, const QByteArray& bytes, bool once) {
        const QString address = QStringLiteral("content://lender.invalid/document/%1").arg(id);
        QString path;
        if (!once) {
            path = directory + QStringLiteral("/lent-%1").arg(id);
            QFile file(path);
            require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "lent fixture writes");
        }
        lender.documents[address] = { name, bytes, path };
        return QUrl(address);
    };

    QTemporaryDir state;
    DatabaseManager database;
    require(database.initialize(state.filePath(QStringLiteral("cache.sqlite"))), "lent file database");
    ProviderRegistry registry(&database);
    QNetworkAccessManager network;
    ProviderStore store(&registry, &database, &network, QUrl(QStringLiteral("https://store.invalid/")));
    SourceHub hub(&registry);
    PlayerController player(&window, hub.playback(), nullptr, {});
    AppController app(&database, &hub, nullptr, &player);
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    player.setLentFiles([&store](const QUrl& url) { return store.takeLentFile(url); });
    const auto classify = [&](const QUrl& url) {
        QVariantList media;
        QString answered;
        const auto connection = QObject::connect(&store, &ProviderStore::filesClassified, &store,
            [&](const QString& request, const QVariantList&, const QVariantList& files, const QString&) {
                answered = request;
                media = files;
            });
        const QString request = store.classifyFiles({ url });
        waitUntil([&] { return answered == request; }, "a lent file is classified");
        QObject::disconnect(connection);
        require(media == QVariantList { url }, "a lent file is something to play");
    };
    const auto open = [&](const QUrl& url) {
        classify(url);
        app.playLocalFiles({ url });
        waitUntil([&] { return player.fileLoaded() || !player.sessionActive(); }, "a lent file starts or fails");
    };

    open(lend(1, QStringLiteral("Lent song.wav"), song, true));
    require(player.fileLoaded(), qPrintable(player.errorText()));
    waitUntil([&] { return player.sampledPositionSeconds().value_or(0) > 0.3; }, "a file that can be read once plays");
    require(player.title() == QStringLiteral("Lent song.wav") && player.mediaKind() == QLatin1String("audio"),
        "a lent file goes by its owner's name for it");
    require(lender.opened == 1 && lender.closed == 0, "a lent file is opened once and stays open while it plays");
    PlayerControllerTestAccess::failVideoOutput(player);
    app.retryPlayback();
    require(player.sessionActive() && player.fileLoaded() && lender.opened == 1 && lender.closed == 0,
        "retry after a render error must not give back a file that cannot be reopened");
    require(app.property("hasOneShotFiles").toBool() && !app.playbackRetrying(),
        "the overlay can explain why it cannot offer retry");
    player.stop();
    waitUntil([&] { return lender.closed == 1; }, "a lent file is given back once its core is gone");

    // A queue holds what it may still play, and nothing it no longer lists.
    open(lend(7, QStringLiteral("first.wav"), song, false));
    for (const int id : { 8, 9 }) {
        const QUrl next = lend(id, QStringLiteral("next-%1.wav").arg(id), song, false);
        classify(next);
        require(player.appendLocalFiles({ next }), "a lent file joins the queue");
    }
    const auto entry = [&](int index) {
        return player.localPlaylistEntries().value(index).toMap().value(QStringLiteral("id")).toString();
    };
    waitUntil([&] { return player.localPlaylistEntries().size() == 3; }, "the queue lists the files that joined it");
    require(lender.closed == 1, "the queue holds every file it lists");
    const QString first = player.playbackItemId();
    QString ended;
    const auto endConnection = QObject::connect(
        &player, &PlayerController::localEntryEnded, &player, [&](const QString& id, qint64 ticks, bool completed) {
            ended = QStringLiteral(", entry %1 ended at %2 s, completed %3").arg(id).arg(ticks / 1e7).arg(completed);
        });
    const auto describeQueue = [&] {
        const auto *closed = lender.lastClosed.load();
        return QStringLiteral("queue removal: last returned %1, playing %2, loaded %3, position %4 s, queue size %5%6")
            .arg(closed ? closed->name : QStringLiteral("none"), player.playbackItemId())
            .arg(player.fileLoaded())
            .arg(player.positionSeconds())
            .arg(player.localPlaylistEntries().size())
            .arg(ended)
            .toUtf8();
    };
    player.removeLocalPlaylistEntry(entry(2));
    waitUntil([&] { return player.localPlaylistEntries().size() == 2; }, "a file leaves the queue", describeQueue);
    waitUntil([&] { return lender.closed == 2; }, "a file taken off the queue is given back", describeQueue);
    require(lender.lastClosed.load()->name == QStringLiteral("next-9.wav") && player.sessionActive()
            && player.fileLoaded() && player.playbackItemId() == first,
        describeQueue().constData());
    QObject::disconnect(endConnection);
    const QString second = entry(1);
    player.removeLocalPlaylistEntry(entry(0));
    waitUntil(
        [&] {
            return lender.closed == 3 && player.fileLoaded()
                && player.playbackItemId() == QStringLiteral("local-playlist:") + second
                && player.sampledPositionSeconds().value_or(0) > 0.3;
        },
        "the playing file is given back once mpv has left it, and the next one plays");
    require(player.title() == QStringLiteral("next-8.wav") && lender.closed == 3, "what plays stays open");
    player.stop();
    waitUntil([&] { return lender.closed == lender.opened; }, "the rest of the queue is given back with the core");

    // The name, the first bytes and the format each lead to a list of their own.
    const QByteArray named = secret.toUtf8();
    const QUrl lists[] = {
        lend(2, QStringLiteral("list.m3u"), "#EXTM3U\n" + named + '\n', false),
        lend(3, QStringLiteral("clip"), "#EXTM3U\n" + named + '\n', false),
        lend(4, QStringLiteral("clip.mkv"), "# mpv EDL v0\n" + named + '\n', false),
        lend(5, QStringLiteral("clip.cue"), "FILE \"" + named + "\" WAVE\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n",
            false),
        lend(6, QStringLiteral("live.m3u8"),
            "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:20\n#EXTINF:20.0,\nfile://" + named
                + "\n#EXT-X-ENDLIST\n",
            false),
    };
    for (const QUrl& list : lists) {
        open(list);
        require(!player.fileLoaded() && !player.sessionActive(), "a lent list opens nothing it names");
        require(UserErrorFormatter::format(player.errorText(), UserErrorFormatter::Context::Playback)
                    .contains(QStringLiteral("isn’t a video or audio file")),
            "a lent list says it cannot play");
    }
    waitUntil([&] { return lender.closed == lender.opened; }, "every lent file is given back");
    require(lender.askedOnGuiThread == 0, "nobody waits for the lending app on the GUI thread");
    player.teardownMpv();
}
#endif

// A web server whose answers may change from one request to the next.
class LinkServer final {
public:
    std::function<QByteArray(const QByteArray& path)> answer;
    QByteArrayList requested;

    LinkServer()
    {
        require(m_server.listen(QHostAddress::LocalHost), "the link fixture listens");
        QObject::connect(&m_server, &QTcpServer::newConnection, &m_server, [this] {
            while (QTcpSocket *socket = m_server.nextPendingConnection()) {
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                    const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                    socket->setProperty("request", request);
                    if (!request.contains("\r\n\r\n"))
                        return;
                    const QByteArray path = request.split(' ').value(1);
                    requested.append(path);
                    const QByteArray body = answer(path);
                    socket->write((body.isEmpty() ? "HTTP/1.1 404 Not Found" : "HTTP/1.1 200 OK")
                        + QByteArray("\r\nConnection: close\r\nContent-Length: ") + QByteArray::number(body.size())
                        + "\r\n\r\n" + body);
                    socket->disconnectFromHost();
                });
            }
        });
    }
    QUrl url(const QString& path) const
    {
        return QUrl(QStringLiteral("http://127.0.0.1:%1/%2").arg(m_server.serverPort()).arg(path));
    }

private:
    QTcpServer m_server;
};

// A filtering DNS server can sink a single HLS part at 0.0.0.0. The
// proxy serves the other parts, and mpv can finish without the missing one.
void hlsHomeRefusals(const QString& directory, NativeAppWindow& window)
{
    LinkServer proxy;
    QByteArray segment = wavBytes(directory, QStringLiteral("filtered-part"), 1);
    segment.replace(40, 4, QByteArray("\xff\xff\xff\x7f", 4));
    PlayerController player(&window, nullptr, nullptr, {});
    bool last = false;
    proxy.answer = [&](const QByteArray& path) -> QByteArray {
        if (path.endsWith(".m3u8"))
            return "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
                   "#EXTINF:1.0,\nfirst.wav\n#EXTINF:1.0,\nhttp://0.0.0.0:1/blocked.wav\n"
                   "#EXTINF:1.0,\nlast.wav\n#EXT-X-ENDLIST\n";
        last |= path.endsWith("last.wav");
        return segment;
    };
    const auto proxyBefore = qgetenv("http_proxy");
    const auto bypassBefore = qgetenv("no_proxy");
    const auto restore = qScopeGuard([&] {
        proxyBefore.isNull() ? qunsetenv("http_proxy") : qputenv("http_proxy", proxyBefore);
        bypassBefore.isNull() ? qunsetenv("no_proxy") : qputenv("no_proxy", bypassBefore);
    });
    qputenv("http_proxy", proxy.url({}).toEncoded());
    qputenv("no_proxy", "0.0.0.0,127.0.0.1");
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    auto session = audioSession(directory, QStringLiteral("filtered"), 3);
    session.url = QStringLiteral("http://parts.invalid/film.m3u8");
    bool complete = false;
    QObject::connect(&player, &PlayerController::playbackStopped, &player,
        [&](const QString&, qint64, bool, bool reachedEnd) { complete = reachedEnd; });
    player.play(session);
    waitUntil([&] { return !player.sessionActive(); }, "the filtered list ends");
    require(last && complete && player.errorText().isEmpty(), "a denied part leaves the rest of the film playing");
    QString failure;
    LinkServer home;
    home.answer = [&](const QByteArray&) { return segment; };
    QObject::connect(&player, &PlayerController::playbackLoadFailed, &player,
        [&](const QString&, qint64, const QString& message, bool, std::optional<bool>) { failure = message; });
    for (bool key : { false, true }) {
        proxy.answer = [&, key](const QByteArray& path) -> QByteArray {
            if (!path.endsWith(".m3u8"))
                return segment;
            QByteArray list = "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n";
            if (key)
                list += "#EXT-X-KEY:METHOD=AES-128,URI=\"" + home.url("key").toEncoded() + "\"\n";
            list += "#EXTINF:1.0,\n";
            list += key ? QByteArray("first.wav") : home.url("first.wav").toEncoded();
            return list + "\n#EXT-X-ENDLIST\n";
        };
        failure.clear();
        player.play(session);
        waitUntil([&] { return !player.sessionActive(); }, "the refused HLS list ends");
        require(home.requested.isEmpty() && failure == QStringLiteral("origin_denied"),
            key ? "a refused HLS key explains the failure" : "refusing every HLS part explains the failure");
    }
    player.teardownMpv();
}

// A live HLS address is one stream: its playlist is read again as it moves on,
// never taken apart into the segments it named at first.
void liveLinkKeepsUpWithItsPlaylist(const QString& directory, NativeAppWindow& window)
{
    // The length in the header reaches past the segment, so the next one continues it.
    QByteArray segment = wavBytes(directory, QStringLiteral("hls-segment"), 1);
    segment.replace(40, 4, QByteArray("\xff\xff\xff\x7f", 4));
    LinkServer server;
    int refreshes = 0;
    server.answer = [&](const QByteArray& path) -> QByteArray {
        if (!path.startsWith("/live.m3u8"))
            return segment;
        QByteArray playlist = "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n#EXT-X-MEDIA-SEQUENCE:"
            + QByteArray::number(refreshes) + '\n';
        for (int index = refreshes; index < refreshes + 3; ++index)
            playlist += "#EXTINF:1.0,\nsegment-" + QByteArray::number(index) + ".wav\n";
        ++refreshes;
        return playlist;
    };
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    player.playLocalFiles({ server.url(QStringLiteral("live.m3u8")) });
    waitUntil([&] { return player.fileLoaded() || !player.errorText().isEmpty(); }, "a live link starts");
    require(player.fileLoaded(), qPrintable(player.errorText()));
    require(player.localPlaylistEntries().size() == 1, "a live link is one entry, not one per segment");
    waitUntil([&] { return server.requested.contains("/segment-6.wav") || !player.sessionActive(); },
        "a live link goes on to segments its first playlist did not name");
    require(player.sessionActive(), "a live link plays on");
    player.stop();
    player.teardownMpv();
}

// A link may carry its own credentials, in the query or in the path. What the
// viewer sees and what the log keeps hold neither.
void linkTitlesHoldNoCredentials(const QString& directory, NativeAppWindow& window)
{
    const QByteArray song = wavBytes(directory, QStringLiteral("linked-song"), 20);
    LinkServer server;
    server.answer = [&](const QByteArray&) { return song; };
    static std::mutex logMutex;
    static QStringList logged;
    static QtMessageHandler forward = nullptr;
    logged.clear();
    forward = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext& context, const QString& message) {
        {
            const std::lock_guard lock(logMutex);
            logged.append(message);
        }
        if (forward)
            forward(type, context, message);
    });
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    player.playLocalFiles({ server.url(QStringLiteral("private-a/Song%20one.wav?sig=private-b/private-c.wav")),
        server.url(QStringLiteral("private-d")) });
    waitUntil([&] { return player.fileLoaded() || !player.errorText().isEmpty(); }, "a signed link plays");
    require(player.fileLoaded(), qPrintable(player.errorText()));
    require(player.title() == QStringLiteral("Song one.wav"), "a link to a named file is called by that name alone");
    const QString signedEntry = player.localPlaylistEntries().value(1).toMap().value(QStringLiteral("id")).toString();
    require(
        player.localPlaylistEntries().value(1).toMap().value(QStringLiteral("title")) == QStringLiteral("127.0.0.1"),
        "a link that names no file is called by its host");
    player.selectLocalPlaylistEntry(signedEntry);
    waitUntil([&] { return player.fileLoaded() && player.title() == QStringLiteral("127.0.0.1"); },
        "the unnamed link plays under its host's name");
    player.stop();
    player.teardownMpv();
    // Nor does the opening line hold the credential of a link that names no file.
    player.playLocalFiles({ server.url(QStringLiteral("private-e?sig=private-f")) });
    waitUntil([&] { return player.fileLoaded() || !player.errorText().isEmpty(); }, "an unnamed link plays");
    player.stop();
    player.teardownMpv();
    const auto local = audioSession(directory, QStringLiteral("family-recording"), 20);
    player.playLocalFiles({ QUrl(local.url) });
    waitUntil([&] { return player.fileLoaded() || !player.errorText().isEmpty(); }, "the local song opens");
    require(player.fileLoaded(), qPrintable(player.errorText()));
    player.stop();
    player.teardownMpv();
    qInstallMessageHandler(forward);
    const std::lock_guard lock(logMutex);
    const auto openings = logged.filter(QStringLiteral("player: play requested"));
    require(!openings.isEmpty() && openings.last().contains(QStringLiteral("mediaKind="))
            && openings.last().contains(QStringLiteral("method="))
            && !Spool::sanitizedLogMessage(openings.last(), false).contains(QStringLiteral("family-recording")),
        "the opening log line keeps a local filename private");
    require(!logged.isEmpty() && logged.filter(QStringLiteral("private-")).isEmpty(),
        "the log holds no part of a link that may be a credential");
}
#endif
} // namespace

void Spool::PlayerControllerTestAccess::refusedPlaybackSpeed(NativeAppWindow& window)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
    auto *handle = mpv_create();
    require(handle && mpv_set_option_string(handle, "config", "no") >= 0
            && mpv_set_option_string(handle, "vo", "null") >= 0 && mpv_set_option_string(handle, "ao", "null") >= 0
            && mpv_initialize(handle) >= 0,
        "initialize a silent TV player");
    player.observeMpvProperties(handle);
    const quint64 generation = player.m_mpvEventGeneration;
    require(
        player.m_mpvLifecycle.adopt(MpvCore::own(handle),
            [&player, generation, handle](mpv_event *event) { player.handleMpvEvent(event, generation, handle, {}); }),
        "observe TV playback speed");
    player.m_sessionActive = true;
    player.setPlaybackSpeed(1.5);
    waitUntil([&] { return mpvProperty(player, "speed").toDouble() == 1.5; }, "mpv receives the requested speed");
    const auto serial = player.m_speedSerial;
    require(
        mpv_set_property_string(handle, "speed", "1.25") >= 0, "simulate Starfish restoring the last working speed");
    waitUntil([&] { return player.effectivePlaybackSpeed() == 1.25; }, "the TV shows the restored speed");
    require(player.m_speedSerial == serial, "reporting the restored speed sends no speed command");
    require(player.playbackSpeed() == 1.5, "a refusal leaves the preferred speed alone");
    player.teardownMpv();
    require(player.effectivePlaybackSpeed() == 1.5, "the next film starts at the preferred speed");
}

void Spool::PlayerControllerTestAccess::runAudioLayoutContract(NativeAppWindow& window, const QString& mediaPath)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.m_mpvOptionPlatform = MpvOptionProfile::Platform::Desktop;
    auto *handle = mpv_create();
    require(handle && mpv_set_option_string(handle, "config", "no") >= 0
            && mpv_set_option_string(handle, "vo", "null") >= 0 && mpv_set_option_string(handle, "ao", "null") >= 0
            && mpv_set_option_string(handle, "audio-channels", "stereo,mono") >= 0
            && mpv_set_option_string(handle, "ad-lavc-downmix", "no") >= 0
            && mpv_set_option_string(handle, "pause", "yes") >= 0 && mpv_initialize(handle) >= 0,
        "initialize a silent mpv output limited to stereo");
    player.observeMpvProperties(handle);
    const quint64 generation = player.m_mpvEventGeneration;
    require(
        player.m_mpvLifecycle.adopt(MpvCore::own(handle),
            [&player, generation, handle](mpv_event *event) { player.handleMpvEvent(event, generation, handle, {}); }),
        "connect real mpv output events to the player");
    player.m_sessionActive = true;
    auto profile = AudioFilters::defaults();
    profile.defaultStack.entries.first().enabled = true;
    player.setAudioFilterChain(AudioFilters::composeStack(profile));
    require(player.m_appliedAudioFilter.isEmpty(), "desktop waits for the AO's layout before installing a stack");
    const auto path = QFile::encodeName(mediaPath);
    const char *load[] { "loadfile", path.constData(), nullptr };
    require(mpv_command(handle, load) >= 0, "load surround PCM into mpv");
    const auto negotiatedLayout = [&] {
        char *value = mpv_get_property_string(handle, "audio-out-params/hr-channels");
        const auto layout = QByteArray(value);
        mpv_free(value);
        return layout;
    };
    waitUntil([&] { return negotiatedLayout() == "stereo"; }, "mpv negotiates stereo for the surround fixture");
    waitUntil([&] { return player.m_appliedAudioFilter.contains("aresample=ochl=stereo"); },
        "the negotiated stereo AO folds inside the active graph");
    require(mpv_set_property_string(handle, "audio-channels", "mono") >= 0, "narrow the output to mono live");
    waitUntil([&] { return player.m_appliedAudioFilter.contains("aresample=ochl=mono"); },
        "AO reconfiguration replaces the stereo mix with a mono mix during the same session");
    profile.defaultStack.entries.first().enabled = false;
    player.setAudioFilterChain(AudioFilters::composeStack(profile));
    waitUntil([&] { return player.m_appliedAudioFilter.isEmpty(); }, "disabling the stack removes the internal mix");
}

void Spool::PlayerControllerTestAccess::runMixerLayoutContract(NativeAppWindow& window, const QString& mediaPath)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.m_mpvOptionPlatform = MpvOptionProfile::Platform::Desktop;
    auto *handle = mpv_create();
    require(handle && mpv_set_option_string(handle, "config", "no") >= 0
            && mpv_set_option_string(handle, "vo", "null") >= 0 && mpv_set_option_string(handle, "ao", "null") >= 0
            && mpv_set_option_string(handle, "audio-channels", "auto") >= 0
            && mpv_set_option_string(handle, "loop-file", "inf") >= 0
            && mpv_set_option_string(handle, "pause", "yes") >= 0 && mpv_initialize(handle) >= 0,
        "initialize a silent output that accepts any layout");
    const auto generation = player.m_mpvEventGeneration;
    player.m_sessionActive = true;
    require(player.m_mpvLifecycle.adopt(MpvCore::own(handle),
                [&player, handle, generation](mpv_event *event) {
                    if (event->event_id == MPV_EVENT_COMMAND_REPLY)
                        player.handleMpvEvent(event, generation, handle, {});
                }),
        "adopt the silent mixer fixture");
    player.m_mpvAudioDriver = QStringLiteral("pipewire");
    player.m_audioFilterOutputLayout = QStringLiteral("5.1");
    player.setAudioFilterChain({ QStringLiteral("volume=0.5"), {} });
    waitUntil([&] { return player.m_appliedAudioFilter.contains("aresample=ochl=stereo"); },
        "an unknown mixer route folds to stereo");

    const auto path = QFile::encodeName(mediaPath);
    const char *load[] { "loadfile", path.constData(), nullptr };
    require(mpv_command(handle, load) >= 0, "load surround PCM into the mixer fixture");
    const auto layoutIs
        = [&](const QByteArray& layout) { return mpvProperty(player, "audio-out-params/hr-channels") == layout; };
    waitUntil([&] { return layoutIs("stereo"); }, "the unknown mixer receives stereo PCM");

    const auto speakers = QStringLiteral("pulse/speakers");
    const auto hdmi = QStringLiteral("pulse/hdmi");
    const QMap<QString, QString> routes { { speakers, QStringLiteral("stereo") }, { hdmi, QStringLiteral("5.1") } };
    player.setPlatformAudioRoute(hdmi, QStringLiteral("HDMI"), true, routes);
    waitUntil([&] { return player.m_appliedAudioFilter.contains("aresample=ochl=5.1"); },
        "a live route installs the surround graph");
    require(mpv_set_property_string(handle, "pause", "no") >= 0, "resume the silent fixture to drain output");
    waitUntil([&] { return layoutIs("5.1"); }, "a live stereo-to-surround route switch widens the active graph");
    player.m_mpvAudioDevice = QStringLiteral("pipewire/hdmi");
    player.setPlatformAudioRoute(speakers, QStringLiteral("Speakers"), true, routes);
    waitUntil([&] { return player.m_appliedAudioFilter.contains("aresample=ochl=5.1"); },
        "an explicit PipeWire target uses its own PulseAudio map after the default changes");

    auto updated = routes;
    updated[hdmi] = QStringLiteral("stereo");
    player.setPlatformAudioRoute(speakers, QStringLiteral("Speakers"), true, updated);
    waitUntil([&] { return layoutIs("stereo"); }, "the current sink can change layout without changing its name");
    require(player.desiredAudioFilter(true).isEmpty(), "passthrough keeps the mixer graph out of the chain");
}

void Spool::PlayerControllerTestAccess::runSavedLevels(NativeAppWindow& window)
{
    QTemporaryDir directory;
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("levels.sqlite"))), "volume database");
    const auto saved = [&] { return QCoro::waitFor(database.loadSettingAsync(QStringLiteral("playback/volume"))); };
    {
        PlayerController player(&window, nullptr, nullptr, {});
        SettingsController settings(&database, &player, nullptr);
        QCoro::waitFor(settings.loadLocalAsync());
        player.setMuted(true);
        for (int volume = 70; volume >= 37; --volume)
            player.setVolume(volume);
        require(saved().isEmpty(), "dragging leaves storage alone");
        player.setLevelsForNow(9, false);
        if (!platformCapabilities().hasDesktopPointer) {
            settings.flushLevels();
            require(saved().isEmpty()
                    && QCoro::waitFor(database.loadSettingAsync(QStringLiteral("playback/muted"))).isEmpty(),
                "devices without desktop volume controls leave volume and mute unsaved");
            return;
        }
        waitUntil([&] { return saved() == "37"; }, "the last chosen volume settles");
    }
    for (bool prepare : { false, true }) {
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_idleMpvPreparationEnabled = false;
        SettingsController settings(&database, &player, nullptr);
        QCoro::waitFor(settings.loadLocalAsync());
        require(player.volume() == 37 && player.muted(), "a restart restores both choices, excluding temporary levels");
        if (prepare) {
            player.prepareMpvAsync(false, false);
            waitUntil([&] { return player.m_idleMpvHandle; }, "the core prepares");
            auto *prepared = player.m_idleMpvHandle;
            require(player.ensureMpv(false, false) && prepared == player.m_mpvLifecycle.handle(),
                "the saved levels reach the adopted core");
        } else {
            QFile config(directory.filePath(QStringLiteral("mpv.conf")));
            require(config.open(QIODevice::WriteOnly) && config.write("ao=null\n") == 8, "silent playback");
            config.close();
            player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
            player.play(audioSession(directory.path(), QStringLiteral("levels"), 10));
            waitUntil([&] { return player.fileLoaded(); }, "a new session starts");
        }
        waitUntil(
            [&] { return mpvProperty(player, "volume").toDouble() == 37 && mpvProperty(player, "mute") == "yes"; },
            "both fresh and prepared cores restore volume and mute");
    }
    database.saveSetting(QStringLiteral("playback/audioPassthrough"), QStringLiteral("all"));
    PlayerController player(&window, nullptr, nullptr, {});
    SettingsController settings(&database, &player, nullptr);
    QCoro::waitFor(settings.loadLocalAsync());
    require(player.volume() == 100 && !player.muted(), "passthrough hides the controls so it skips saved levels");
}

void Spool::PlayerControllerTestAccess::runPreparedWebOSAudioContract(NativeAppWindow& window)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.m_idleStreamingMemoryTimer.stop();
    player.m_idleMpvPreparationEnabled = false;
    player.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
    player.setAudioFilterChain({ QStringLiteral("volume=0.5"), {} });
    player.prepareMpvAsync(false, true);
    waitUntil([&] { return player.m_idleMpvHandle; }, "the webOS stereo core prepares with an active stack");
    auto *prepared = player.m_idleMpvHandle;
    char *filter = mpv_get_property_string(prepared, "af");
    const QByteArray preparedGraph(filter);
    mpv_free(filter);
    require(preparedGraph.contains("volume=0.5") && preparedGraph.contains("aresample=ochl=stereo"),
        "the prepared core has the original stack and stereo fold");

    player.setAudioFilterChain({ QStringLiteral("volume=0.25"), {} });
    require(player.ensureMpv(false, true) && player.m_mpvLifecycle.handle() == prepared,
        "the same prepared webOS core is adopted after a stack change");
    const auto adoptedGraph = mpvProperty(player, "af");
    require(adoptedGraph.contains("volume=0.25") && adoptedGraph.contains("aresample=ochl=stereo")
            && !adoptedGraph.contains("volume=0.5"),
        "the adopted core replaces the stale graph with the current stack before loading media");
}

// A catalog trial belongs to what is playing: it ends with the file, when an
// output switch takes it past the budget, and when the player rejects it,
// and each time the user's own stack is what plays next.
void Spool::PlayerControllerTestAccess::runAudioFilterTrialContract(NativeAppWindow& window)
{
    QTemporaryDir directory;
    require(directory.isValid(), "trial fixture directory");
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("settings.sqlite"))), "trial settings database");
    QStandardPaths::setTestModeEnabled(true);
    qputenv("SPOOL_CACHE_HOME", QFile::encodeName(directory.path()));
    const QDir cache(QDir(Spool::startupCacheRoot({})).filePath(QStringLiteral("audio-chains")));
    require(QDir().mkpath(cache.path()), "catalog cache directory");

    const auto defaults = AudioFilters::defaults();
    const auto builtIn = [&defaults](const char *id) {
        return *std::find_if(defaults.filters.begin(), defaults.filters.end(),
            [id](const auto& filter) { return filter.id == QLatin1String(id); });
    };
    const char *maximumId = "c532e7a9-3872-4179-8522-e392efcf5eb5";
    auto loud = builtIn(maximumId);
    loud.name = QStringLiteral("Loud night");
    const AudioChainFile::ChainFile published { QStringLiteral("loud-night"), QStringLiteral("night"), loud };
    auto entry = QJsonDocument::fromJson(AudioChainFile::canonical(published)).object();
    entry.insert(QStringLiteral("sha256"),
        QString::fromLatin1(
            QCryptographicHash::hash(AudioChainFile::canonical(published), QCryptographicHash::Sha256).toHex()));
    QFile index(cache.filePath(QStringLiteral("index.json")));
    require(index.open(QIODevice::WriteOnly)
            && index.write(QJsonDocument(
                   QJsonObject { { QStringLiteral("format"), 1 }, { QStringLiteral("chains"), QJsonArray { entry } } })
                       .toJson())
                > 0,
        "write the cached catalog index");
    index.close();
    QFile meta(cache.filePath(QStringLiteral("index.meta")));
    require(meta.open(QIODevice::WriteOnly)
            && meta.write(QJsonDocument(QJsonObject { { QStringLiteral("fetchedAt"),
                                            static_cast<double>(QDateTime::currentMSecsSinceEpoch()) } })
                       .toJson())
                > 0,
        "record when the cached index was fetched");
    meta.close();

    PlayerController player(&window, nullptr, nullptr, {});
    // Both routes are known to the player; route A plays.
    player.setPlatformAudioRoute(QStringLiteral("route-b"), QStringLiteral("B"), false, {});
    player.setPlatformAudioRoute(QStringLiteral("route-a"), QStringLiteral("A"), false, {});
    SettingsController settings(&database, &player, nullptr);
    QCoro::waitFor(settings.loadLocalAsync());
    settings.browseAudioFilterCatalog();
    require(settings.audioFilterCatalog().size() == 1, "the catalog lists the loud chain");
    QStringList reasons;
    QObject::connect(&settings, &SettingsController::audioFilterTrialEnded,
        [&reasons](const QString& reason) { reasons.append(reason); });

    const auto own = player.m_audioFilterChain;
    const auto start = [&](const char *context) {
        require(settings.tryAudioFilterFromCatalog(QStringLiteral("loud-night")).isEmpty()
                && settings.audioFilterTrial() == QStringLiteral("loud-night") && !(player.m_audioFilterChain == own),
            context);
    };
    const auto ended = [&](const char *context) {
        require(settings.audioFilterTrial().isEmpty() && player.m_audioFilterChain == own && !reasons.isEmpty()
                && !reasons.last().isEmpty(),
            context);
    };

    start("a trial plays on route A");
    emit player.playbackStopped(QStringLiteral("item"), 0, false, false, 0, false);
    ended("stopping playback ends the trial and restores the user's stack");

    start("a trial plays again");
    emit player.localEntryEnded(QStringLiteral("1"), 0, false);
    ended("a file change ends the trial and restores the user's stack");

    start("a trial plays before the player rejects it");
    player.setRejectedAudioFilter(QByteArrayLiteral("spool-audio-test"));
    require(player.audioFilterBypassed(), "the player reports a rejected graph");
    QCoreApplication::processEvents();
    ended("a rejected graph ends the trial and restores the user's stack");
    require(!player.audioFilterBypassed(), "the user's stack is applied again after the rejection");

    // Route B already plays Night · Maximum: the loud copy fits on route A
    // but not on B, so switching ends the trial with the budget's reason.
    const QString routeB = AudioFilters::outputKey(QStringLiteral("route-b"));
    require(settings.setAudioFilterStack(routeB, true).isEmpty()
            && settings.setAudioFilterEnabled(QString::fromLatin1(maximumId), true, routeB).isEmpty(),
        "route B gets a stack with Night · Maximum");
    start("a trial plays on route A before the switch");
    QString error;
    const auto stored
        = AudioFilters::decodeProfile(settings.value(QString::fromLatin1(AudioFilters::ProfileKey)).toString(), error);
    require(stored.has_value(), "the stored profile decodes");
    player.setPlatformAudioRoute(QStringLiteral("route-b"), QStringLiteral("B"), false, {});
    require(settings.audioFilterTrial().isEmpty() && reasons.last().contains(QStringLiteral("30 dB"))
            && player.m_audioFilterChain == AudioFilters::composeStack(*stored, routeB),
        "switching to an output where the trial breaks the budget ends it and plays that output's own stack");
    qunsetenv("SPOOL_CACHE_HOME");
    QStandardPaths::setTestModeEnabled(false);
}

void Spool::PlayerControllerTestAccess::runFailedAudioFilterFallbackContract(
    NativeAppWindow& window, const QString& mediaPath)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.m_mpvOptionPlatform = MpvOptionProfile::Platform::WebOS;
    auto *handle = mpv_create();
    require(handle && mpv_set_option_string(handle, "config", "no") >= 0
            && mpv_set_option_string(handle, "vo", "null") >= 0 && mpv_set_option_string(handle, "ao", "null") >= 0
            && mpv_set_option_string(handle, "audio-channels", "stereo") >= 0
            && mpv_set_option_string(handle, "loop-file", "inf") >= 0 && mpv_initialize(handle) >= 0,
        "initialize a silent webOS-like mpv handle");
    mpv_request_log_messages(handle, "warn");
    player.observeMpvProperties(handle);
    const quint64 generation = player.m_mpvEventGeneration;
    require(
        player.m_mpvLifecycle.adopt(MpvCore::own(handle),
            [&player, generation, handle](mpv_event *event) { player.handleMpvEvent(event, generation, handle, {}); }),
        "adopt mpv handle for audio filter fallback test");
    player.m_sessionActive = true;

#ifdef TEST_SOURCE_DIR
    // Pre-install an unparseable filter graph before video+audio media loads,
    // matching prepared-core startup on webOS when a lavfi filter is missing.
    player.setAudioFilterChain({ QStringLiteral("no_such_webos_filter=1"), {} });
    waitUntil([&] { return !player.m_appliedAudioFilter.isEmpty(); },
        "idle af add succeeds before audio stream initialization");

    const QByteArray avPath = QFile::encodeName(QStringLiteral(TEST_SOURCE_DIR "/tests/media/fixtures/remux-h264.mp4"));
    const char *loadAv[] { "loadfile", avPath.constData(), nullptr };
    require(mpv_command(handle, loadAv) >= 0, "load video+audio fixture with broken pre-installed filter");
    waitUntil(
        [&] {
            return player.m_appliedAudioFilter.isEmpty() && player.audioFilterBypassed()
                && !mpvProperty(player, "af").contains("spool-audio")
                && mpvProperty(player, "audio-out-params/hr-channels") == "stereo";
        },
        "a failing pre-installed audio filter graph must be dropped and audio must recover",
        [&] {
            QByteArray state = "applied=" + player.m_appliedAudioFilter
                + " bypassed=" + (player.audioFilterBypassed() ? "yes" : "no");
            for (const char *name : { "af", "aid", "current-tracks/audio/id", "audio-params", "audio-out-params",
                     "current-ao", "core-idle", "playback-time" })
                state += QByteArray(" ") + name + '=' + mpvProperty(player, name);
            return state;
        });
#else
    const auto path = QFile::encodeName(mediaPath);
    const char *load[] { "loadfile", path.constData(), nullptr };
    require(mpv_command(handle, load) >= 0, "load audio fixture for live filter fallback test");
    waitUntil([&] { return mpvProperty(player, "audio-out-params/hr-channels") == "stereo"; },
        "audio negotiates stereo before live filter fallback check");
#endif

    // Verify live runtime rejection while playing also falls back to unfiltered audio.
    player.setAudioFilterChain({ QStringLiteral("volume=0.5"), {} });
    waitUntil(
        [&] {
            return player.m_appliedAudioFilter.contains("volume=0.5") && !player.audioFilterBypassed()
                && mpvProperty(player, "af").contains("volume=0.5");
        },
        "a valid filter graph applies during playback");
    player.setAudioFilterChain({ QStringLiteral("no_such_live_filter=1"), {} });
    waitUntil([&] { return player.audioFilterBypassed() && player.m_appliedAudioFilter.isEmpty(); },
        "mpv refuses a failing live filter graph");
    require(player.m_appliedAudioFilter.isEmpty() && !mpvProperty(player, "af").contains("spool-audio"),
        "a failing live filter graph drops the active filter instead of keeping stale or broken state");
    player.refreshAudioFilters();
    require(player.m_appliedAudioFilter.isEmpty() && player.audioFilterBypassed() && mpvProperty(player, "aid") != "no",
        "rejected filter graph is not re-applied and audio remains active");
    player.setAudioFilterChain({ QStringLiteral("volume=0.25"), {} });
    waitUntil(
        [&] {
            return player.m_appliedAudioFilter.contains("volume=0.25") && !player.audioFilterBypassed()
                && mpvProperty(player, "af").contains("volume=0.25");
        },
        "changing to a valid filter graph clears the rejection state");
    player.teardownMpv();

    // With no video keeping the file open, a broken graph ends the
    // track before FILE_LOADED. Exercise that path even on phones.
    struct FilterCase {
        const char *level;
        QString path;
    };
    const FilterCase cases[] {
        { "warn", mediaPath },
        { "no", mediaPath },
        { "fatal", mediaPath },
#ifdef TEST_SOURCE_DIR
        { "no", QStringLiteral(TEST_SOURCE_DIR "/tests/media/fixtures/remux-h264.mp4") },
        { "fatal", QStringLiteral(TEST_SOURCE_DIR "/tests/media/fixtures/remux-h264.mp4") },
#endif
    };
    static std::atomic<int> quietMpvLogs { 0 };
    static std::atomic<int> nonFatalMpvLogs { 0 };
    static QtMessageHandler forwardQuietLogs = nullptr;
    const auto countQuietMpvLogs = [](QtMsgType type, const QMessageLogContext& context, const QString& message) {
        if (message.startsWith(QLatin1String("mpv/"))) {
            ++quietMpvLogs;
            if (!message.contains(QLatin1String("[fatal]")))
                ++nonFatalMpvLogs;
        }
        if (forwardQuietLogs)
            forwardQuietLogs(type, context, message);
    };
    const char *printProbe[] { "print-text", "spool-silent-log-probe", nullptr };
    for (const auto& [level, fixture] : cases) {
        PlayerController quietPlayer(&window, nullptr, nullptr, {});
        const bool audioOnly = fixture == mediaPath;
        auto *quietHandle = mpv_create();
        require(quietHandle && mpv_set_option_string(quietHandle, "config", "no") >= 0
                && mpv_set_option_string(quietHandle, "vo", "null") >= 0
                && mpv_set_option_string(quietHandle, "ao", "null") >= 0
                && mpv_set_option_string(quietHandle, "audio-channels", "stereo") >= 0
                && mpv_set_option_string(quietHandle, "loop-file", "inf") >= 0 && mpv_initialize(quietHandle) >= 0,
            "initialize a quiet-log mpv handle for audio filter fallback test");
        quietPlayer.observeMpvProperties(quietHandle);
        const quint64 quietGeneration = quietPlayer.m_mpvEventGeneration;
        std::atomic<int> starts { 0 };
        require(quietPlayer.m_mpvLifecycle.adopt(MpvCore::own(quietHandle),
                    [&quietPlayer, quietGeneration, quietHandle, &starts](mpv_event *event) {
                        if (event->event_id == MPV_EVENT_START_FILE)
                            ++starts;
                        quietPlayer.handleMpvEvent(event, quietGeneration, quietHandle, {});
                    }),
            "adopt quiet-log mpv handle");
        quietPlayer.m_sessionActive = true;
        quietPlayer.setMpvLogLevel(QStringLiteral("info"));
        quietPlayer.setMpvLogLevel(QString::fromLatin1(level));
        processFor(50);

        quietMpvLogs = 0;
        nonFatalMpvLogs = 0;
        forwardQuietLogs = qInstallMessageHandler(countQuietMpvLogs);
        require(mpv_command(quietHandle, printProbe) >= 0, "mpv accepts a print probe at quiet log levels");
        installBrokenFilter(quietPlayer);
        if (audioOnly)
            require(mpv_set_property_string(quietHandle, "start", "1") >= 0, "resume the WAV one second in");
        waitUntil([&] { return !quietPlayer.m_appliedAudioFilter.isEmpty(); },
            "idle af add succeeds before audio stream initialization at quiet log levels");
        int stops = 0;
        QObject::connect(&quietPlayer, &PlayerController::playbackStopped, [&] { ++stops; });
        const QByteArray quietPath = QFile::encodeName(fixture);
        const char *loadQuiet[] { "loadfile", quietPath.constData(), nullptr };
        require(mpv_command(quietHandle, loadQuiet) >= 0, "load fixture with pre-installed broken audio filter");
        QElapsedTimer deadline;
        deadline.start();
        while (deadline.elapsed() < 3000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            if (quietPlayer.fileLoaded() && quietPlayer.audioFilterBypassed()
                && quietPlayer.m_appliedAudioFilter.isEmpty()
                && mpvProperty(quietPlayer, "audio-out-params/hr-channels") == "stereo"
                && (!audioOnly || !mpvProperty(quietPlayer, "playback-time").isEmpty()))
                break;
            QThread::msleep(10);
        }
        qInstallMessageHandler(forwardQuietLogs);
        require(starts == (audioOnly ? 2 : 1), "only the audio-only track restarts and only once");
        if (audioOnly)
            require(mpvProperty(quietPlayer, "playback-time").toDouble() >= 0.99, "retry keeps the resume point");
        require(stops == 0 && quietPlayer.m_sessionActive, "filter rejection must not stop the queued track");
        require(quietPlayer.m_appliedAudioFilter.isEmpty() && quietPlayer.audioFilterBypassed()
                && !mpvProperty(quietPlayer, "af").contains("spool-audio")
                && mpvProperty(quietPlayer, "audio-out-params/hr-channels") == "stereo",
            "pre-installed broken audio filter must recover at normal and quiet log levels");
        if (qstrcmp(level, "warn") != 0)
            require(nonFatalMpvLogs.load() == 0,
                "mpv log level 'no' or 'fatal' emits no info, warn or error mpv log lines");
        if (qstrcmp(level, "no") == 0)
            require(quietMpvLogs.load() == 0, "mpv log level 'no' emits zero mpv log lines");
        quietPlayer.teardownMpv();
    }
}

// Adoption re-applies tone mapping, both delays, speed and the subtitle
// options before anything loads, so a change made while no core is active
// keeps the one prepared. A user's mpv.conf is parsed after them and adoption
// leaves them to it, so with one the core is built again.
void Spool::PlayerControllerTestAccess::runRuntimeOptionsKeepPreparedCoreContract(
    NativeAppWindow& window, const QString& configDirectory)
{
    for (const bool userConfig : { false, true }) {
        PlayerController player(&window, nullptr, nullptr, {});
        player.m_idleStreamingMemoryTimer.stop();
        player.m_idleMpvPreparationEnabled = false;
        if (userConfig)
            player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, configDirectory });
        // Only the desktop profile reads a user mpv config.
        if (userConfig && !player.usesUserMpvConfig())
            continue;
        SubtitlePreferences subtitles = player.m_subtitlePreferences;
        subtitles.scalePercent += 10;
        const std::pair<const char *, std::function<void()>> changes[] {
            { "audio delay", [&] { player.setAudioDelayMs(120); } },
            { "file audio delay", [&] { player.setFileAudioDelayMs(40); } },
            { "subtitle delay", [&] { player.setSubtitleDelayMs(80); } },
            { "playback speed", [&] { player.setPlaybackSpeed(1.25); } },
            { "tone mapping", [&] { player.setToneMappingVisualizationEnabled(true); } },
            { "subtitle preferences", [&] { player.setSubtitlePreferences(subtitles); } },
        };
        for (const auto& [option, change] : changes) {
            if (!player.m_idleMpvHandle)
                player.prepareMpvAsync(false, false);
            waitUntil([&] { return player.m_idleMpvHandle != nullptr; }, "the fixture prepares an idle core");
            mpv_handle *prepared = player.m_idleMpvHandle;
            change();
            const bool kept = player.m_idleMpvHandle == prepared;
            if (kept == userConfig)
                std::cerr << "a " << option << " change "
                          << (userConfig ? "kept a core built with a user config" : "discarded the prepared core")
                          << '\n';
            require(kept != userConfig,
                userConfig ? "with a user mpv config a runtime option change builds the core again"
                           : "a runtime option reconciled at adoption keeps the prepared core");
        }
        player.destroyIdleMpv("test");
    }
}

void Spool::PlayerControllerTestAccess::runPlayerOptionsContract(NativeAppWindow& window, const QString& directory)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.m_idleMpvPreparationEnabled = false;
    QTemporaryDir sidecars;
    QFile config(sidecars.filePath(QStringLiteral("mpv.conf")));
    require(config.open(QIODevice::WriteOnly)
            && config.write("ao=null\nsub-pos=62\nsub-ass-override=force\nsub-image-position=none\n") > 0,
        "personal subtitle layout writes");
    config.close();
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, sidecars.path() });
    player.play(audioSession(directory, QStringLiteral("options"), 30), true);
    waitUntil([&] { return player.fileLoaded(); }, "the silent options fixture loads");
    require(!player.pictureModeAvailable() && player.playbackMethod() == QStringLiteral("Playing directly"),
        "direct audio has no picture controls");
    require(player.conversionExplanation().isEmpty(), "direct play adds nothing beside the quality");
    const auto check = [&](const QStringList& reasons, const QString& expected) {
        player.m_session.conversionReasons = reasons;
        require(player.conversionExplanation() == expected && player.playbackMethod() == expected,
            qPrintable("playback and quality both show " + expected));
    };
    player.m_session.playMethod = "DirectStream";
    check({}, "Repackaged");
    check({ "container" }, "Repackaged: unsupported file type");
    check({ "audioChannels" }, "Audio converted: too many audio channels");
    MediaStreamInfo dts;
    dts.type = "Audio";
    dts.codec = "dts";
    dts.index = 1;
    player.m_session.mediaStreams = { dts };
    check({ "audioCodec" }, "Audio converted: can’t play DTS audio");
    player.m_session.playMethod = "Transcode";
    check({}, "Converted");
    check({ "future", "other" }, "Converted");
    check({ "other", "audioCodec", "resolution" }, "Converted: can’t play DTS audio");
    auto& audio = player.m_session.mediaStreams;
    audio[0].codec = "ac3";
    check({ "audioCodec" }, "Converted: can’t play Dolby Digital audio");
    audio[0].codec = "eac3";
    check({ "audioCodec" }, "Converted: can’t play Dolby Digital Plus audio");
    audio[0].codec = "truehd";
    check({ "audioCodec" }, "Converted: can’t play Dolby TrueHD audio");
    audio[0].index = 2;
    audio.append(dts);
    check({ "audioCodec" }, "Converted: can’t play this audio");
    player.m_session.deliveredStreams.audio = 1;
    check({ "audioCodec" }, "Converted: can’t play DTS audio");
    player.m_session.deliveredStreams.audio.reset();
    audio.clear();
    check({ "bitrateLimit" }, "Converted: quality limit");
    check({ "resolution" }, "Converted: picture size limit");
    check({ "videoCodec" }, "Converted: can’t play this video");
    check({ "hdrFormat" }, "Converted: can’t play this HDR");
    check({ "subtitlesBurnedIn" }, "Converted: subtitles added to video");
    check({ "audioChannels" }, "Converted: too many audio channels");
    player.m_session.codecFallback = true;
    check({ "audioCodec" }, "Converted: original didn’t play");

    // Exercise libmpv's option parser without opening a video window or hardware plane.
    player.m_mediaKind = QStringLiteral("video");
    require(!player.pictureModeAvailable(), "a direct Surface cannot apply mpv geometry");
    player.m_starfishVideoOutput = true;
    require(player.pictureModeAvailable(), "Starfish exports mpv crop regions");
    player.m_videoWidth = 1920;
    player.m_videoHeight = 800;
    require(player.videoAspect() == 2.4, "the picture has the film's shape");
    player.m_videoRotation = 90;
    require(qAbs(player.videoAspect() - 1 / 2.4) < 1e-9, "a clip filmed upright stands upright");
    player.m_videoRotation = 0;
    player.setPictureMode(QStringLiteral("fill"));
    require(player.videoAspect() == 0, "a picture that fills has the shape of its place");
    waitUntil([&] { return mpvProperty(player, "panscan").toDouble() == 1; }, "fill crops in mpv");
    player.setPictureMode(QStringLiteral("stretch"));
    waitUntil([&] { return mpvProperty(player, "keepaspect") == "no"; }, "stretch ignores aspect");
    player.setPictureMode(QStringLiteral("2.35:1"));
    waitUntil([&] { return qAbs(mpvProperty(player, "video-aspect-override").toDouble() - 2.35) < 0.001; },
        "mpv accepted the cinema ratio");
    player.setPictureMode(QStringLiteral("fit"));
    waitUntil(
        [&] {
            return mpvProperty(player, "keepaspect") == "yes" && mpvProperty(player, "panscan").toDouble() == 0
                && mpvProperty(player, "video-aspect-override").toDouble() < 0;
        },
        "fit restores original geometry");
    player.m_videoWidth = player.m_videoHeight = 0;
    player.m_starfishVideoOutput = false;
    player.m_mediaKind = QStringLiteral("audio");

    auto restart = player.m_session;
    for (const auto& name : { QStringLiteral("first"), QStringLiteral("second") }) {
        QFile file(sidecars.filePath(name + QStringLiteral(".srt")));
        require(file.open(QIODevice::WriteOnly) && file.write("1\n00:00:00,000 --> 00:00:05,000\nHello\n\n") > 0,
            "subtitle fixture writes");
        file.close();
        MediaStreamInfo stream;
        stream.type = QStringLiteral("Subtitle");
        stream.index = 10 + restart.mediaStreams.size();
        stream.isExternal = true;
        stream.deliveryUrl = file.fileName();
        stream.title = name;
        restart.mediaStreams.prepend(stream);
        require(
            player.mpvCommand({ "sub-add", QFile::encodeName(file.fileName()), "auto", name.toUtf8() }), "add sidecar");
        waitUntil([&] { return player.subtitleTracks().size() == restart.mediaStreams.size() + 1; },
            "sidecars load in the requested order");
    }
    player.setSubtitleBottomClearance(window.height() / 2);
    player.selectSubtitle(1);
    player.setSubtitleDelayMs(-250);
    player.selectSecondarySubtitle(2);
    waitUntil(
        [&] {
            return mpvProperty(player, "secondary-sid") == "2"
                && mpvProperty(player, "secondary-sub-delay").toDouble() == -0.25;
        },
        "second track inherits sync");
    if (player.usesUserMpvConfig())
        waitUntil([&] { return mpvProperty(player, "sub-pos").toDouble() == 95; },
            "with a personal mpv.conf nothing lowers a lifted subtitle again, so none is lifted");
    // A track list mpv sent before the selection can arrive after it.
    player.m_tracks.applySecondarySubtitleSelection(0);
    player.setSubtitleDelayMs(500);
    waitUntil(
        [&] {
            return mpvProperty(player, "secondary-sub-delay").toDouble() == 0.5
                && mpvProperty(player, "sub-delay").toDouble() == 0.5;
        },
        "sync changes affect both tracks");
    player.m_tracks.applySecondarySubtitleSelection(2);
    player.selectSubtitle(2);
    waitUntil(
        [&] {
            return player.selectedSubtitleIndex() == 2 && player.secondarySubtitleIndex() == 0
                && mpvProperty(player, "secondary-sid") == "no" && mpvProperty(player, "sid") == "2";
        },
        "promoting the second track frees it before selecting it");

    // Phones and TVs never read a personal mpv.conf.
    const bool personalConfig = player.usesUserMpvConfig();
    if (personalConfig) {
        waitUntil(
            [&] {
                return mpvProperty(player, "sub-pos").toDouble() == 62
                    && mpvProperty(player, "sub-ass-override") == "force"
                    && mpvProperty(player, "sub-image-position") == "none";
            },
            "turning off the translation restores the personal layout");
        // On, off and on again before mpv has answered.
        for (const int index : { 1, 0, 1 })
            player.selectSecondarySubtitle(index);
        waitUntil([&] { return player.secondarySubtitleIndex() == 1 && mpvProperty(player, "sub-pos") != "62.000000"; },
            "the translation is on");
        QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
        player.selectSecondarySubtitle(0);
        waitUntil(
            [&] {
                return mpvProperty(player, "sub-pos").toDouble() == 62
                    && mpvProperty(player, "sub-ass-override") == "force"
                    && mpvProperty(player, "sub-image-position") == "none";
            },
            "changing one's mind quickly keeps the personal layout");
    }
    player.selectSecondarySubtitle(1);
    waitUntil([&] { return player.secondarySubtitleIndex() == 1 && mpvProperty(player, "secondary-sid") == "1"; },
        "translation selected");
    auto prefs = player.m_subtitlePreferences;
    prefs.mode = QStringLiteral("None");
    player.setSubtitlePreferences(prefs);
    waitUntil(
        [&] {
            return player.selectedSubtitleIndex() == 0 && mpvProperty(player, "sid") == "no"
                && mpvProperty(player, "secondary-sid") == "no";
        },
        "settings Off clears both subtitles");

    prefs.mode = QStringLiteral("Default");
    player.setSubtitlePreferences(prefs);
    player.selectSubtitle(2);
    player.selectSecondarySubtitle(1);
    waitUntil([&] { return mpvProperty(player, "secondary-sid") == "1" && player.secondarySubtitleIndex() == 1; },
        "translation reselected");
    // The restarts below fix the track order through that file.
    if (!personalConfig) {
        player.teardownMpv();
        return;
    }
    // sub-add runs on mpv worker threads. Load one track before FILE_LOADED
    // so that the other cannot race it and change the test's stream order.
    auto& primary = restart.mediaStreams.first();
    primary.isExternal = false;
    require(config.open(QIODevice::Append)
            && config.write("sub-files-append=\"" + primary.deliveryUrl.toUtf8() + "\"\n") > 0,
        "load the primary before adding the translation");
    config.close();
    restart.restore({ {}, primary.index });
    player.play(restart, true, true);
    waitUntil(
        [&] {
            return player.fileLoaded() && !player.m_initialTrackSelectionPending && mpvProperty(player, "sid") == "1"
                && mpvProperty(player, "secondary-sid") == "2" && player.secondarySubtitleIndex() == 2;
        },
        "same-title restart matches the translation by title after reordering");
    player.m_pictureMode = QStringLiteral("fill");
    player.losePicture();
    require(!player.sessionActive(), "the lost picture closes the old session");
    player.play(restart, true, true);
    waitUntil([&] { return player.fileLoaded() && !player.m_initialTrackSelectionPending; },
        "the recovered picture has its tracks");
    require(player.pictureMode() == "fill" && player.secondarySubtitleIndex() == 2
            && mpvProperty(player, "secondary-sid") == "2",
        "recovering the same film keeps its picture mode and translation");
    player.stop();
    player.play(restart, true);
    waitUntil(
        [&] { return player.fileLoaded() && !player.m_initialTrackSelectionPending; }, "the same film opens anew");
    require(player.pictureMode() == "fit" && player.secondarySubtitleIndex() == 0,
        "a new play of the same film starts with its default picture and no translation");
    player.selectSecondarySubtitle(2);
    waitUntil([&] { return mpvProperty(player, "secondary-sid") == "2"; }, "translation selected again");
    restart.itemId = QStringLiteral("alternate");
    restart.restore({});
    restart.switchingSource = true;
    restart.seriesTrackPreferences = player.selectedTrackPreferences();
    player.play(restart, true);
    waitUntil(
        [&] {
            return player.fileLoaded() && !player.m_initialTrackSelectionPending && mpvProperty(player, "sid") == "1"
                && mpvProperty(player, "secondary-sid") == "2" && player.secondarySubtitleIndex() == 2;
        },
        "switching sources carries both tracks without a series context");
    player.m_subtitlePreferences.mode = QStringLiteral("OnlyForced");
    player.selectSecondarySubtitle(0);
    waitUntil(
        [&] {
            return mpvProperty(player, "sub-forced-events-only") == "yes"
                && mpvProperty(player, "secondary-sid") == "no" && player.secondarySubtitleIndex() == 0;
        },
        "Only forced applies while one subtitle is on");
    player.selectSecondarySubtitle(2);
    waitUntil([&] { return mpvProperty(player, "sub-forced-events-only") == "no"; },
        "a chosen translation shows its ordinary lines under Only forced");
    player.m_subtitlePreferences.mode = QStringLiteral("Default");
    restart.mediaStreams.removeLast();
    restart.switchingSource = false;
    restart.restore({ {}, primary.index });
    player.play(restart, true, true);
    waitUntil(
        [&] {
            return player.fileLoaded() && !player.m_initialTrackSelectionPending && mpvProperty(player, "sid") == "1";
        },
        "restart without translation restores primary");
    require(mpvProperty(player, "secondary-sid") == "no", "missing translation stays off");
    player.stop();
    player.teardownMpv();
}

// Subtitles stand above the controls while those are up, and only then.
void Spool::PlayerControllerTestAccess::runSubtitleLiftContract(NativeAppWindow& window, const QString& directory)
{
    // An unshown mobile window has no initial size to take half of.
    window.resize(1280, 720);
    PlayerController player(&window, nullptr, nullptr, {});
    player.m_idleStreamingMemoryTimer.stop();
    player.m_idleMpvPreparationEnabled = false;
    const double resting = player.m_subtitlePreferences.verticalPosition;
    const auto standsAt = [&](double position, const char *what) {
        waitUntil([&] { return mpvProperty(player, "sub-pos").toDouble() == position; }, what);
    };
    const auto play = [&](const QString& name) {
        player.play(audioSession(directory, name, 8));
        waitUntil([&] { return player.fileLoaded() && player.m_session.itemId == name; }, "the film plays");
    };
    // The core is built before the controls come up, and must not need its whole profile again for them.
    player.prepareMpvAsync(false, false);
    waitUntil([&] { return player.m_idleMpvHandle != nullptr; }, "an idle core is ready");
    require(mpv_set_property_string(player.m_idleMpvHandle, "sub-bold", "yes") >= 0, "mark the prepared core");
    player.setSubtitleBottomClearance(window.height() / 2);
    play(QStringLiteral("lift-first"));
    standsAt(50, "a film that starts under the controls has its subtitles above them");
    require(mpvProperty(player, "sub-bold") == "yes", "the lift touches nothing but the position");

    ParsedPlaybackTracks image;
    image.imageSubtitle = true;
    // Judged at once: mpv's own track list may still be on its way.
    player.applyParsedTracks(image);
    require(player.m_appliedSubtitleViewport.lowestPosition == 100, "an image subtitle stays where the film has it");
    player.applyParsedTracks({});
    require(player.m_appliedSubtitleViewport.lowestPosition == 50, "a text subtitle is lifted again");
    // The old position is also 50. Wait for both queued writes (95, then 50)
    // before testing the next change back to 95.
    settle(player.m_mpvLifecycle.handle());
    standsAt(50, "and mpv has it above the controls");

    // A second subtitle changes the layout. When its track disappears by itself, all of that goes too.
    const auto layout = [&] {
        settle(player.m_mpvLifecycle.handle());
        QByteArrayList values;
        for (const char *name : { "sub-ass-override", "sub-image-position", "sub-pos", "sub-margin-x", "sub-font-size",
                 "sub-outline-size", "sub-shadow-offset", "sub-use-margins", "sub-ass-scale-with-window" })
            values.push_back(mpvProperty(player, name));
        return values;
    };
    player.setSubtitleBottomClearance(window.height() * 3 / 4);
    const QByteArrayList alone = layout();
    ParsedPlaybackTracks two;
    two.subtitleIds = { -1, 1, 2 };
    two.subtitleLabels = { QStringLiteral("Off"), QStringLiteral("One"), QStringLiteral("Two") };
    two.subtitleFiles.resize(3);
    two.subtitlePreferences.resize(3);
    two.selectedSubtitleIndex = 1;
    two.secondarySubtitleIndex = 2;
    player.applyParsedTracks(two);
    const QByteArrayList both = layout();
    require(both.first() == "strip" && both[4] != alone[4] && both[6] != alone[6], "two subtitles share the room");
    two.secondarySubtitleIndex = 0;
    player.applyParsedTracks(two);
    require(layout() == alone, "the first subtitle has its own layout back");
    player.setSubtitleBottomClearance(window.height() / 2);

    player.setSubtitleBottomClearance(0);
    standsAt(resting, "the subtitle comes down with the controls");
    player.setSubtitleBottomClearance(window.height() / 2);
    standsAt(50, "lifted before the next film");
    play(QStringLiteral("lift-second"));
    standsAt(50, "the next film starts under the same controls");
    // A sheet a quarter of the window high leaves that much less to clear.
    player.m_embeddedVideoOutput = true;
    player.setVideoInsets(0, 0, window.height() / 4);
    require(player.m_appliedSubtitleViewport
            == SubtitleViewport(
                window.width(), window.height() - window.height() / 4, window.height() / 2 - window.height() / 4),
        "subtitles are placed in what an open sheet leaves");
    player.setVideoInsets(0, window.width() / 2, 0);
    require(
        player.m_appliedSubtitleViewport == SubtitleViewport(window.width() / 2, window.height(), window.height() / 2),
        "and sized for what a panel leaves");
    player.m_videoWidth = 2400;
    player.m_videoHeight = 1000;
    require(player.subtitleViewport().bar > 0, "a wide film beside a panel has bars");
    player.setVideoInsets(window.height() / 4, 0, 0);
    require(player.subtitleViewport().bar > 0, "and so has one with the window's whole width");
    player.setVideoInsets(0, 0, 0);
    require(player.subtitleViewport().bar > 0, "or alone in the window");
    player.m_imageSubtitle = true;
    player.m_anyImageSubtitle = true;
    require(player.subtitleViewport().bar == 0, "but image subtitles are left to mpv");
    player.m_imageSubtitle = false;
    require(player.subtitleViewport().bar == 0 && player.subtitleViewport().lowestPosition < 100,
        "also a second one, while text is still lifted");
    player.m_anyImageSubtitle = false;
    player.setVideoInsets(window.height() / 4, 0, 0);
    player.setSubtitleSideClearance(window.width() / 4, QSize(window.width() / 10, window.height()));
    require(player.m_appliedSubtitleViewport.panel == 25 && player.m_appliedSubtitleViewport.back == QSize(10, 100),
        "what lies over the picture is counted from the picture's own corner");
    player.setSubtitleSideClearance(0, {});
    player.setVideoInsets(0, window.width() / 2, 0);
    player.m_videoWidth = player.m_videoHeight = 0;
    player.m_embeddedVideoOutput = false;
    require(player.subtitleViewport() == SubtitleViewport(window.width(), window.height(), window.height() / 2),
        "a direct output that takes over with a panel open has the whole window");
    player.setVideoInsets(0, 0, 0);
    standsAt(50, "and stand as before when it closes");
    player.setSubtitleBottomClearance(0);
    standsAt(resting, "and its subtitle comes down too");
    player.stop();
    player.teardownMpv();
}

// A quality or track change restarts the item, and the app restores the
// file's audio and subtitle delays straight after (AppController's
// startPlayback), while the restart still waits for its core. That core is the
// only one built, and the item plays on it with both delays.
void Spool::PlayerControllerTestAccess::runRestartDelaysContract(NativeAppWindow& window, const QString& directory)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.m_idleStreamingMemoryTimer.stop();
    player.m_idleMpvPreparationEnabled = false;
    const PlaybackSession session = audioSession(directory, QStringLiteral("restart-delays"), 8);
    player.play(session);
    waitUntil([&] { return player.fileLoaded(); }, "the item plays before its restart");
    player.setFileAudioDelayMs(250);
    player.setSubtitleDelayMs(-300);

    std::vector<decltype(player.m_mpvPreparation)> builds;
    const auto noteBuild = [&] {
        if (player.m_mpvPreparation && std::find(builds.begin(), builds.end(), player.m_mpvPreparation) == builds.end())
            builds.push_back(player.m_mpvPreparation);
    };
    player.play(session, false, true);
    noteBuild();
    player.setFileAudioDelayMs(250);
    noteBuild();
    player.setSubtitleDelayMs(-300);
    noteBuild();
    waitUntil([&] { return player.fileLoaded(); }, "the restarted item loads");
    if (builds.size() != 1)
        std::cerr << "the restart built " << builds.size() << " cores\n";
    require(builds.size() == 1, "restoring the file's delays keeps the core the restart waits for");
    const auto delayIs = [&](const char *name, double seconds) {
        return std::abs(mpvProperty(player, name).toDouble() - seconds) < 0.0005;
    };
    waitUntil([&] { return delayIs("audio-delay", 0.25) && delayIs("sub-delay", -0.3); },
        "the restarted item plays with both of the file's delays");
    builds.clear();
    player.stop();
    player.teardownMpv();
}

// A converted stream holds one of the source's audio tracks. Choosing another
// asks for a new stream once; the player goes on with the old one until then.
void Spool::PlayerControllerTestAccess::runConvertedTrackContract(NativeAppWindow& window, const QString& directory)
{
    PlayerController player(&window, nullptr, nullptr, {});
    player.m_idleStreamingMemoryTimer.stop();
    player.m_idleMpvPreparationEnabled = false;
    PlaybackSession session = audioSession(directory, QStringLiteral("converted-tracks"), 8);
    session.playMethod = QStringLiteral("Transcode");
    session.mediaStreams.clear();
    for (const char *language : { "eng", "fre" }) {
        MediaStreamInfo audio;
        audio.index = int(session.mediaStreams.size()) + 1;
        audio.type = QStringLiteral("Audio");
        audio.language = QLatin1String(language);
        session.mediaStreams.append(audio);
    }
    // Beside the stream come two subtitle files, of which the first is gone.
    // They are not in the film's folder, where mpv would find them by itself.
    require(QDir(directory).mkpath(QStringLiteral("elsewhere")), "subtitle folder");
    const QString italian = QDir(directory).filePath(QStringLiteral("elsewhere/italian.srt"));
    QFile file(italian);
    require(file.open(QIODevice::WriteOnly) && file.write("1\n00:00:00,000 --> 00:00:05,000\nCiao\n\n") > 0,
        "subtitle fixture writes");
    file.close();
    for (const QString& path : { QDir(directory).filePath(QStringLiteral("gone.srt")), italian }) {
        MediaStreamInfo subtitle;
        subtitle.index = int(session.mediaStreams.size()) + 1;
        subtitle.type = QStringLiteral("Subtitle");
        subtitle.title = path == italian ? QStringLiteral("Italian") : QStringLiteral("English");
        subtitle.isExternal = true;
        subtitle.deliveryUrl = path;
        session.mediaStreams.append(subtitle);
    }
    session.requestedStreams = session.deliveredStreams = { 1, -1 };
    session.restore(session.requestedStreams);
    std::vector<StreamChoice> wanted;
    QObject::connect(&player, &PlayerController::awaitedTracksChanged, &player, [&](TrackKind kind) {
        require(kind == TrackKind::Audio, "the choice is one of audio");
        wanted.push_back(player.awaitedTracks());
    });
    player.play(session);
    waitUntil(
        [&] {
            return player.fileLoaded() && player.audioTracks().size() == 2 && player.selectedAudioIndex() == 0
                && !player.m_initialTrackSelectionPending;
        },
        "both source tracks are listed, with the one asked for selected");
    player.selectAudio(0);
    require(wanted.empty(), "the playing track needs no new stream");
    waitUntil([&] { return player.subtitleTracks().size() == 2; }, "the subtitle file that is there loads");
    // mpv refuses a choice: what it plays is ticked again.
    player.m_tracks.applySubtitleSelection(1, ++player.m_trackSetSerial);
    mpv_event refusal { MPV_EVENT_COMMAND_REPLY, MPV_ERROR_COMMAND, 0x7473000000000000ULL | player.m_trackSetSerial,
        nullptr };
    player.handleMpvEvent(&refusal, player.m_mpvEventGeneration, player.m_mpvLifecycle.handle(), {});
    waitUntil([&] { return player.selectedSubtitleIndex() == 0; }, "a refused choice does not stay ticked");
    player.selectSubtitle(1);
    require(player.m_session.subtitleStreamIndex == 4 && wanted.empty(),
        "it is reported as itself, not as the one that is gone");
    player.selectSubtitle(0);
    player.selectAudio(1);
    player.selectAudio(1);
    require(wanted == std::vector { StreamChoice { 2, {} } } && player.selectedAudioIndex() == 0
            && player.wantedStreams() == StreamChoice { 2, -1 } && mpvProperty(player, "aid") == "1",
        "the other track is asked for once, and the old one plays on");

    player.setPaused(true);
    waitUntil([&] { return mpvProperty(player, "pause") == "yes"; }, "the viewer pauses while the server answers");
    session.requestedStreams = session.deliveredStreams = player.wantedStreams();
    session.restore(session.requestedStreams);
    player.play(session, false, true);
    waitUntil(
        [&] {
            return player.fileLoaded() && player.selectedAudioIndex() == 1 && !player.m_initialTrackSelectionPending
                && mpvProperty(player, "aid") == "1";
        },
        "the new stream's only track shows as the chosen one");
    require(player.paused() && mpvProperty(player, "pause") == "yes", "it stays paused");
    require(!player.awaitedTracks().any(), "nothing is waited for any more");
    player.selectAudio(1);
    require(wanted.size() == 1, "the same track is not asked for again");
    player.stop();
    player.teardownMpv();
}

// The audio driver decides how the filter graph folds its channels. The
// player hears each change of it once, so the filter refresh runs once, and
// it logs the driver when it changes.
void Spool::PlayerControllerTestAccess::runAudioOutputObservationContract(
    NativeAppWindow& window, const QString& mediaPath)
{
    static std::atomic<int> driverLogs { 0 };
    static QtMessageHandler forward = nullptr;
    driverLogs = 0;
    forward = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext& context, const QString& message) {
        if (message.startsWith(QLatin1String("player: output diagnostic current-ao")))
            ++driverLogs;
        if (forward)
            forward(type, context, message);
    });

    PlayerController player(&window, nullptr, nullptr, {});
    auto *handle = mpv_create();
    require(handle && mpv_set_option_string(handle, "config", "no") >= 0
            && mpv_set_option_string(handle, "vo", "null") >= 0 && mpv_set_option_string(handle, "ao", "null") >= 0
            && mpv_set_option_string(handle, "pause", "yes") >= 0 && mpv_initialize(handle) >= 0,
        "initialize a silent output for the driver fixture");
    player.observeMpvProperties(handle);
    std::mutex observersMutex;
    std::set<uint64_t> observers;
    const quint64 generation = player.m_mpvEventGeneration;
    require(player.m_mpvLifecycle.adopt(MpvCore::own(handle),
                [&](mpv_event *event) {
                    if (event->event_id == MPV_EVENT_PROPERTY_CHANGE
                        && qstrcmp(static_cast<mpv_event_property *>(event->data)->name, "current-ao") == 0) {
                        const std::lock_guard lock(observersMutex);
                        observers.insert(event->reply_userdata);
                    }
                    player.handleMpvEvent(event, generation, handle, {});
                }),
        "connect the driver fixture's events to the player");
    player.m_sessionActive = true;
    const auto path = QFile::encodeName(mediaPath);
    const char *load[] { "loadfile", path.constData(), nullptr };
    require(mpv_command(handle, load) >= 0, "load PCM into the driver fixture");
    waitUntil([&] { return player.m_mpvAudioDriver == QLatin1String("null"); }, "the player learns the audio driver");
    processFor(200);
    {
        const std::lock_guard lock(observersMutex);
        require(observers.size() == 1, "the player hears each change of the audio driver once");
    }
    require(driverLogs == 1, "the player logs the audio driver it opened");
    player.noteAudioOutput(QByteArray(player.m_mpvAudioDeviceOption), QString(player.m_mpvAudioDriver),
        QVariantMap(player.m_mpvAudioDevices));
    require(driverLogs == 1, "an audio refresh with the same driver does not log it again");
    player.teardownMpv();
    qInstallMessageHandler(forward);
}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
// A load can fail before mpv sees it: here the remembered certificate of the
// server cannot be written where playback reads it. The failed core is
// released as one whose file ended would be, so the next play can prepare and
// warm a core again, and a play started straight after keeps the core it
// builds.
void Spool::PlayerControllerTestAccess::runFailedTrustWriteContract(NativeAppWindow& window, const QString& directory)
{
    QTemporaryDir root;
    require(root.isValid(), "the trust fixture directory opens");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, root.filePath(QStringLiteral("settings")));
    const QByteArray cacheHome = qgetenv("SPOOL_CACHE_HOME");
    const QByteArray dataHome = qgetenv("XDG_DATA_HOME");
    qputenv("SPOOL_CACHE_HOME", QFile::encodeName(root.filePath(QStringLiteral("cache"))));
    qputenv("XDG_DATA_HOME", QFile::encodeName(root.filePath(QStringLiteral("data"))));
    // A file stands where the trust directory goes, so neither creating that
    // directory nor writing into it can succeed, whoever runs the test. No
    // certificate file exists yet, which is what makes the load write one.
    require(QDir().mkpath(root.filePath(QStringLiteral("cache"))), "the cache fixture opens");
    QFile blocker(root.filePath(QStringLiteral("cache/tls")));
    require(blocker.open(QIODevice::WriteOnly) && blocker.write("x") == 1, "a file blocks the trust directory");
    blocker.close();

    QFile pem(SpoolTests::fixturePath("tests/fixtures/tls-test-cert.pem"));
    require(pem.open(QIODevice::ReadOnly), "the certificate fixture opens");
    const QSslCertificate certificate(pem.readAll(), QSsl::Pem);
    const QUrl origin(QStringLiteral("https://127.0.0.1:9"));
    TlsTrustController trust;
    trust.rememberCertificate(origin, certificate);
    require(!trust.trustedCertificate(origin).isNull(), "the server's certificate is remembered");
    MediaOriginSource source(origin);
    PlayerController player(&window, &source, &trust, {});
    player.m_idleStreamingMemoryTimer.stop();
    player.m_idleMpvPreparationEnabled = false;
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    const PlaybackSession session = audioSession(directory, QStringLiteral("trust-write"), 8);
    const auto failsToLoad = [&] {
        player.play(session);
        waitUntil([&] { return !player.sessionActive(); }, "the load ends");
        require(player.errorText().contains(QStringLiteral("trusted server certificate")),
            "the load fails on the certificate it could not write");
    };

    failsToLoad();
    waitUntil([&] { return !holdsCore(player); }, "a load that fails before mpv opens it releases its core");

    failsToLoad();
    processFor(200);
    require(blocker.remove(), "the trust directory is unblocked");
    player.play(session);
    waitUntil([&] { return player.fileLoaded(); }, "a play started straight after the failure loads");
    mpv_handle *replacement = player.m_mpvLifecycle.handle();
    processFor(1200);
    require(player.sessionActive() && player.fileLoaded() && player.m_mpvLifecycle.handle() == replacement,
        "the failed load's teardown leaves the next play's core alone");
    player.stop();
    player.teardownMpv();
    for (const auto& [name, value] :
        { std::pair { "SPOOL_CACHE_HOME", cacheHome }, std::pair { "XDG_DATA_HOME", dataHome } }) {
        if (value.isEmpty())
            qunsetenv(name);
        else
            qputenv(name, value);
    }
}
#endif

#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
void offlineVideoPlayDoesNotBlockGuiThread(const QString& directory)
{
    NativeAppWindow delayedWindow(QStringLiteral("delayed-offline-window"));
    delayedWindow.resize(320, 180);
    MpvVideoItem delayedVideo(delayedWindow.contentItem());
    delayedVideo.setSize(QSizeF(delayedWindow.size()));
    QObject::connect(
        &delayedWindow, &QWindow::widthChanged, &delayedVideo, [&] { delayedVideo.setWidth(delayedWindow.width()); });
    QObject::connect(&delayedWindow, &QWindow::heightChanged, &delayedVideo,
        [&] { delayedVideo.setHeight(delayedWindow.height()); });

    TlsTrustController trust;
    PlayerController player(&delayedWindow, nullptr, &trust, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory });
    PlaybackSession offlineMovie = audioSession(directory, QStringLiteral("offline-movie"), 4);
    offlineMovie.itemType = QStringLiteral("Movie");

    // Only a queued GUI call can let the previous core finish retiring.
    // Waiting on the GUI thread would keep that call behind the preparation.
    std::promise<void> retired;
    PlayerControllerTestAccess::holdRetiringCore(player, retired);
    player.play(offlineMovie);
    QMetaObject::invokeMethod(
        &player,
        [&] {
            const auto *preparation = player.findChild<QFutureWatcherBase *>();
            require(
                preparation && !preparation->isFinished(), "the GUI handles events while mpv preparation is pending");
            retired.set_value();
        },
        Qt::QueuedConnection);

    // The GUI must adopt the core and return to us before we let the
    // renderer create the surface it is waiting for.
    waitUntil([&] { return !PlayerControllerTestAccess::core(player).expired(); }, "the GUI adopts the prepared core");
    require(player.sessionActive() && !player.fileLoaded(),
        "offline playback waits asynchronously until the video surface renders its first frame");

    delayedWindow.show();
    delayedWindow.requestUpdate();
    waitUntil([&] { return player.fileLoaded() && player.positionSeconds() > 0.1; },
        "offline playback loads once the video surface completes its asynchronous handoff");

    // Release runs a nested event loop. The old output can fail before the
    // renderer acknowledges the handoff, especially with no audio to continue.
    bool delivered = false;
    int failures = 0;
    int stops = 0;
    QObject::connect(&player, &PlayerController::playbackLoadFailed, &player, [&] { ++failures; });
    QObject::connect(&player, &PlayerController::playbackStopped, &player, [&] { ++stops; });
    PlayerControllerTestAccess::queueVideoEnd(player, delivered);
    player.play(offlineMovie, false, true);
    require(delivered && failures == 0, "losing the retiring video output cannot fail the new play");
    require(stops == 1, "a film that makes way for the next stops once");
    waitUntil([&] { return player.playbackReady(); }, "the replacement reaches playback");

    // The renderer of a hidden window keeps the core, and that core's end must
    // not reach the player either, not even once the window draws again.
    const auto kept = PlayerControllerTestAccess::core(player);
    delivered = false;
    PlayerControllerTestAccess::queueVideoEnd(player, delivered);
    delayedWindow.hide();
    player.teardownMpv();
    require(!kept.expired(), "the renderer of a hidden window keeps the core");
    processFor(100);
    require(delivered && player.sessionActive() && failures == 0, "a core its renderer keeps cannot end the session");
    delayedWindow.show();
    waitUntil([&] { return kept.expired(); }, "the renderer lets go of the core once the window draws");
    processFor(100);
    require(player.sessionActive() && failures == 0, "the end of that core stays unheard");
    player.play(offlineMovie, false, true);
    waitUntil([&] { return player.playbackReady(); }, "the next film plays in the window shown again");
    require(failures == 0, "the next film starts without a failure");

    // A play can arrive while the old surface is being given back. It gets a
    // core of its own, not the one that is going.
    const auto going = PlayerControllerTestAccess::core(player);
    bool played = false;
    QMetaObject::invokeMethod(
        &player,
        [&] {
            played = true;
            player.play(offlineMovie, false, true);
        },
        Qt::QueuedConnection);
    player.teardownMpv();
    require(played, "giving back the surface runs the play that waits");
    waitUntil([&] { return player.playbackReady(); }, "a play that arrives during a teardown starts");
    require(going.expired() && failures == 0, "the core that was going serves nobody");
    player.stop();
    player.teardownMpv();
}
#endif

#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
void writeFixture(const QString& path, const QByteArray& contents)
{
    QFile file(path);
    require(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(contents) == contents.size(),
        "player fixture file writes");
}

// The renderer takes longer than mpv's first, still empty track list.
void filmStartsWithItsSubtitle()
{
    NativeAppWindow window(QStringLiteral("subtitle-window"));
    window.resize(320, 180);
    MpvVideoItem video(window.contentItem());
    video.setSize(QSizeF(window.size()));
    window.show();
    QTemporaryDir films;
    const QString film = films.filePath(QStringLiteral("film.mkv"));
    require(QFile::copy(SpoolTests::fixturePath("tests/fixtures/local-thumbnail.mkv"), film), "the film is copied");
    writeFixture(films.filePath(QStringLiteral("film.srt")), "1\n00:00:00,000 --> 00:00:05,000\nHello\n\n");
    // Without a personal mpv.conf: with one, Spool leaves the choice to it.
    PlayerController player(&window, nullptr, nullptr, {});
    player.playLocalFiles({ QUrl::fromLocalFile(film) });
    waitUntil([&] { return player.fileLoaded() && player.subtitleTracks().size() == 2; }, "the film has a subtitle");
    waitUntil([&] { return player.selectedSubtitleIndex() == 1; }, "mpv selects the only subtitle by itself");
    player.stop();
    require(QFile::rename(films.filePath("film.srt"), films.filePath("English.srt"))
            && QFile::copy(film, films.filePath("film-trailer.mkv")),
        "put an untagged subtitle beside a trailer");
    player.playLocalFiles({ QUrl::fromLocalFile(film) });
    waitUntil([&] { return player.fileLoaded() && player.subtitleTracks().size() == 2; },
        "the local playlist finds the subtitle next to the only feature");
    player.stop();
}

// A film with English sound and two subtitles, German and English.
QByteArray filmWithSubtitles(const char *german, const char *english, bool languages)
{
    QFile file(SpoolTests::fixturePath("tests/fixtures/two-subtitles.mkv"));
    require(file.open(QIODevice::ReadOnly), "the film opens");
    QByteArray film = file.readAll();
    // Matroska's FlagDefault and FlagForced. The sound is English too, before both of them.
    const QByteArray defaultFlag("\x88\x81\x00", 3);
    const QByteArray forcedFlag("\x55\xaa\x81\x01", 4);
    const QByteArray language("\x22\xb5\x9c\x83", 4);
    qsizetype at = film.indexOf(language + "ger");
    for (const QByteArrayView mark : { german, english }) {
        const qsizetype isDefault = film.indexOf(defaultFlag, at);
        const qsizetype isForced = film.indexOf(forcedFlag, at);
        require(at > 0 && isDefault > at && isForced > at, "the film has the marks to change");
        film[isDefault + 2] = mark == "default";
        film[isForced + 3] = mark == "forced";
        if (!languages)
            film.replace(at + language.size(), 3, "und");
        at = film.indexOf(language, isForced);
    }
    return film;
}

// A converted film opens as HLS, but its separate tracks each have their own format.
void convertedFilmSubtitles(NativeAppWindow& window)
{
    QFile film(SpoolTests::fixturePath("tests/media/fixtures/subtitles.ts"));
    require(film.open(QIODevice::ReadOnly), "the HLS segment opens");
    const QByteArray segment = film.readAll();
    LinkServer server;
    server.answer = [&](const QByteArray& path) -> QByteArray {
        if (path == "/master.m3u8")
            return "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=64000\nfilm.m3u8\n";
        if (path == "/film.m3u8")
            return "#EXTM3U\n#EXT-X-TARGETDURATION:12\n#EXTINF:12,\nfilm.ts\n#EXT-X-ENDLIST\n";
        if (path == "/film.ts")
            return segment;
        if (path == "/one.srt")
            return "1\n00:00:00,000 --> 00:00:04,000\nStart\n\n2\n00:00:05,000 --> 00:00:09,000\nMiddle\n\n";
        if (path == "/two.vtt")
            return "WEBVTT\n\n00:00:05.000 --> 00:00:09.000\nTranslation\n\n";
        if (path == "/three.ass")
            return "[Script Info]\nScriptType: v4.00+\n[Events]\n"
                   "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
                   "Dialogue: 0,0:00:05.00,0:00:09.00,Default,,0,0,0,,Third\n";
        return {};
    };
    PlaybackSession session;
    session.itemType = QStringLiteral("Movie");
    session.itemId = session.title = QStringLiteral("converted-film");
    session.url = server.url(QStringLiteral("master.m3u8")).toString();
    session.playMethod = QStringLiteral("Transcode");
    session.runtimeTicks = 12 * 10000000;
    for (const char *name : { "one.srt", "two.vtt", "three.ass" }) {
        MediaStreamInfo subtitle;
        subtitle.type = QStringLiteral("Subtitle");
        subtitle.index = int(session.mediaStreams.size()) + 1;
        subtitle.title = QString::fromLatin1(name);
        subtitle.isExternal = true;
        subtitle.deliveryUrl = server.url(subtitle.title).toString();
        session.mediaStreams.append(subtitle);
    }
    session.restore({ {}, 1 });
    PlayerController player(&window, nullptr, nullptr, {});
    player.play(session, true);
    waitUntil([&] { return player.fileLoaded() && player.subtitleTracks().size() == 4; },
        "the HLS film lists Off, SRT, VTT and ASS");
    const auto line = [&] { return PlayerControllerTestAccess::mpvProperty(player, "sub-text"); };
    waitUntil([&] { return line() == "Start"; }, "the restored subtitle appears at the start", line);
    player.seek(6);
    waitUntil([&] { return line() == "Middle"; }, "the subtitle follows a jump into the film", line);
    const auto row = [&](const QString& name) {
        const auto labels = player.subtitleTracks();
        for (int index = 1; index < labels.size(); ++index)
            if (labels.at(index).contains(name))
                return index;
        return -1;
    };
    player.selectSecondarySubtitle(row(QStringLiteral("two.vtt")));
    waitUntil([&] { return PlayerControllerTestAccess::mpvProperty(player, "secondary-sub-text") == "Translation"; },
        "the VTT translation appears beside the first subtitle");
    player.selectSubtitle(row(QStringLiteral("three.ass")));
    waitUntil([&] { return line() == "Third"; }, "a later choice shows the ASS line", line);
    const QByteArray sound = QFile::encodeName(SpoolTests::fixturePath("tests/media/fixtures/audio.flac"));
    const char *add[] = { "audio-add", sound.constData(), "auto", nullptr };
    require(mpv_command_async(PlayerControllerTestAccess::core(player).lock()->handle(), 0, add) >= 0,
        "queue a separate sound file");
    waitUntil([&] { return player.audioTracks().size() == 1; }, "the added FLAC opens as sound");
    require(server.requested.count("/master.m3u8") == 1, "the master manifest opens just once");
    player.stop();
}

// Emby lists the last piece of a converted film at its full length, so the
// stream claims up to six seconds more than there are.
void convertedFilmEndsAtItsRunningTime(NativeAppWindow& window)
{
    QFile film(SpoolTests::fixturePath("tests/media/fixtures/subtitles.ts"));
    require(film.open(QIODevice::ReadOnly), "the HLS segment opens");
    const QByteArray segment = film.readAll();
    LinkServer server;
    server.answer = [&](const QByteArray& path) -> QByteArray {
        if (path == "/film.m3u8")
            return "#EXTM3U\n#EXT-X-TARGETDURATION:18\n#EXTINF:18,\nfilm.ts\n#EXT-X-ENDLIST\n";
        return path == "/film.ts" ? segment : QByteArray();
    };
    for (const int seconds : { 12, 18 }) {
        PlaybackSession session;
        session.itemType = QStringLiteral("Movie");
        session.itemId = session.title = QStringLiteral("rounded-film");
        session.url = server.url(QStringLiteral("film.m3u8")).toString();
        session.playMethod = QStringLiteral("Transcode");
        session.runtimeTicks = seconds * 10'000'000LL;
        PlayerController player(&window, nullptr, nullptr, {});
        bool ended = false;
        bool finished = false;
        bool again = false;
        QObject::connect(&player, &PlayerController::playbackStopped, &player,
            [&](const QString&, qint64, bool, bool reachedEnd, quint64, bool) {
                ended = true;
                finished = reachedEnd;
            });
        QObject::connect(&player, &PlayerController::playbackInterrupted, &player,
            [&](const QString&, qint64, bool, std::optional<bool>, bool) { again = true; });
        player.play(session);
        waitUntil([&] { return player.fileLoaded() && player.positionSeconds() > 0.2; }, "the film plays");
        player.seek(9);
        waitUntil([&] { return ended; }, "the stream runs out");
        if (seconds == 12)
            require(finished && !again, "a film that ran its whole time is finished");
        else
            require(!finished && again, "one that stops six seconds early is taken up again");
        player.teardownMpv();
    }
}

void fileMarksDecideAboutSubtitles()
{
    NativeAppWindow window(QStringLiteral("marked-subtitles-window"));
    window.resize(320, 180);
    MpvVideoItem video(window.contentItem());
    video.setSize(QSizeF(window.size()));
    window.show();
    PlayerController player(&window, nullptr, nullptr, {});
    constexpr int Off = 0, German = 1, English = 2, Beside = 3;
    const SeriesTrackPreference rememberedGerman { QStringLiteral("lang:de"), 1, false };
    const SeriesTrackPreference rememberedOff;
    const struct {
        const char *about;
        const char *mode, *preferred, *german, *english;
        int expected;
        const char *beside = nullptr;
        bool languages = true;
        std::optional<SeriesTrackPreference> remembered = {};
        bool hidden = false;
    } films[] = {
        { "a track marked default comes on", "Default", "", "", "default", English },
        { "a track marked forced comes on", "Default", "", "forced", "", German },
        { "a marked track without a language comes on", "Default", "", "", "forced", English, nullptr, false },
        { "unmarked tracks stay off", "Default", "", "", "", Off },
        { "unmarked tracks stay off in the preferred language", "Default", "eng", "", "", Off },
        { "unmarked tracks without a language stay off", "Default", "", "", "", Off, nullptr, false },
        { "a file beside the film comes on", "Default", "eng", "", "", Beside, "srt" },
        { "a file beside the film goes before a mark", "Default", "eng", "", "default", Beside, "srt" },
        { "a mark goes before the preferred language", "Default", "eng", "default", "", German },
        { "Smart is off when the sound is understood", "Smart", "eng", "", "default", Off },
        { "Smart needs no mark for the preferred language", "Smart", "ger", "", "", German },
        { "Smart shows a forced track when the sound is understood", "Smart", "eng", "", "forced", English },
        { "Smart prefers a full track when the sound is not understood", "Smart", "ger", "", "forced", German },
        { "Smart leaves a forced track in a third language off", "Smart", "eng", "forced", "", Off },
        { "Smart leaves a forced file in a third language off", "Smart", "eng", "", "", Off, "es.forced.srt" },
        { "Only forced leaves a default track off", "OnlyForced", "", "", "default", Off },
        { "Only forced shows a track in the language of the sound", "OnlyForced", "", "", "forced", English },
        { "Only forced shows that track in the preferred language too", "OnlyForced", "eng", "", "forced", English },
        { "Only forced prefers it to a full track in the preferred language", "OnlyForced", "ger", "", "forced",
            English },
        { "Only forced prefers it to a full file beside the film", "OnlyForced", "eng", "", "forced", English, "srt" },
        { "Only forced shows a forced file beside the film", "OnlyForced", "eng", "", "", Beside, "en.forced.srt" },
        { "Only forced shows a forced file without a language", "OnlyForced", "eng", "", "", Beside, "forced.srt" },
        { "Only forced goes by the preferred language first", "OnlyForced", "ger", "forced", "forced", German },
        { "Only forced goes by the sound without a preferred language", "OnlyForced", "", "forced", "forced", English },
        { "Only forced leaves a track in a third language off", "OnlyForced", "", "forced", "", Off },
        // Its pictures may be forced one by one. Text has nothing of the kind.
        { "Only forced shows nothing of a full track", "OnlyForced", "eng", "", "", English, nullptr, true, {}, true },
        { "Always needs no mark", "Always", "eng", "", "", English },
        { "Off ignores the marks", "None", "eng", "default", "default", Off },
        { "a remembered track wins", "Default", "eng", "", "default", German, nullptr, true, rememberedGerman },
        { "a remembered full track wins over Only forced", "OnlyForced", "eng", "", "forced", German, nullptr, true,
            rememberedGerman },
        { "remembered Off wins", "Default", "eng", "", "default", Off, nullptr, true, rememberedOff },
        { "the preferred language decides between marks", "Default", "eng", "default", "default", English },
    };
    const auto sid = [&] { return PlayerControllerTestAccess::mpvProperty(player, "sid"); };
    const auto shows = [&](int track) {
        return sid() == (track ? QByteArray::number(track) : QByteArrayLiteral("no"))
            && player.selectedSubtitleIndex() == track;
    };
    // The film is grey, its lines are white.
    const auto showsText = [&] {
        const QImage image = window.grabWindow();
        for (int y = image.height() / 2; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x)
                if (qGray(image.pixel(x, y)) > 170)
                    return true;
        return false;
    };
    SubtitlePreferences preferences;
    QTemporaryDir directory;
    for (const auto& film : films) {
        const QDir folder(directory.filePath(QString::fromLatin1(film.about)));
        require(folder.mkpath(QStringLiteral(".")), "the film has its own folder");
        const QString path = folder.filePath(QStringLiteral("film.mkv"));
        writeFixture(path, filmWithSubtitles(film.german, film.english, film.languages));
        if (film.beside)
            writeFixture(folder.filePath(QStringLiteral("film.") + QLatin1String(film.beside)),
                "1\n00:00:00,000 --> 00:00:05,000\nHi\n\n");
        preferences.mode = QString::fromLatin1(film.mode);
        preferences.language = QString::fromLatin1(film.preferred);
        player.setSubtitlePreferences(preferences);
        PlaybackSession session;
        session.itemId = session.title = QString::fromLatin1(film.about);
        session.itemType = QStringLiteral("Movie");
        session.url = QUrl::fromLocalFile(path).toString();
        session.playMethod = QStringLiteral("DirectPlay");
        // A source switch carries the track of the old copy over.
        session.switchingSource = film.remembered.has_value();
        session.seriesTrackPreferences.subtitle = film.remembered;
        player.play(session);
        waitUntil([&] { return player.fileLoaded() && player.subtitleTracks().size() == (film.beside ? 4 : 3); },
            "the film lists its subtitles");
        mpv_set_property_string(PlayerControllerTestAccess::core(player).lock()->handle(), "loop-file", "inf");
        // The player asks mpv for the tracks once the film is loaded. mpv answers in order.
        sid();
        processFor(50);
        const bool text = film.expected && !film.hidden;
        waitUntil([&] { return shows(film.expected) && showsText() == text; }, film.about, sid);
        if (film.hidden) {
            processFor(300);
            require(!showsText(), film.about);
        }
    }
    // That film goes on with another setting.
    preferences.language = QStringLiteral("ger");
    player.setSubtitlePreferences(preferences);
    waitUntil([&] { return shows(German) && showsText(); }, "a new preferred language takes effect at once", sid);
    player.stop();
}

// mpv plays the sound on over black when it cannot open its video output again.
// The picture of a film is not missed in the song that follows it, however late
// Spool hears of the change.
void songAfterAFilmNeedsNoPicture(const QString& directory)
{
    using Access = PlayerControllerTestAccess;
    NativeAppWindow window(QStringLiteral("playlist-window"));
    window.resize(320, 180);
    MpvVideoItem video(window.contentItem());
    video.setSize(QSizeF(window.size()));
    window.show();
    QTemporaryDir configuration;
    writeFixture(configuration.filePath(QStringLiteral("mpv.conf")), "ao=null\nhwdec=no\nloop-file=inf\n");
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, configuration.path() });
    player.playLocalFiles({ QUrl::fromLocalFile(SpoolTests::fixturePath("tests/fixtures/local-thumbnail.mkv")),
        QUrl(audioSession(directory, QStringLiteral("song-after-a-film"), 60).url) });
    waitUntil([&] { return Access::showsPicture(player); }, "the film shows its picture");

    // Another client of the core keeps it between the two files for a while.
    mpv_handle *other = mpv_create_client(Access::core(player).lock()->handle(), "between-files");
    require(mpv_hook_add(other, 0, "on_load", 0) >= 0, "the core waits between the files");
    player.selectLocalPlaylistEntry(
        player.localPlaylistEntries().value(1).toMap().value(QStringLiteral("id")).toString());
    uint64_t hook = 0;
    waitUntil(
        [&] {
            const mpv_event *event = mpv_wait_event(other, 0);
            if (event->event_id == MPV_EVENT_HOOK)
                hook = static_cast<mpv_event_hook *>(event->data)->id;
            return hook && !player.fileLoaded();
        },
        "the film has ended");
    Access::checkPicture(player);
    processFor(300);
    // No events here: the song plays before Spool hears that it is one.
    mpv_hook_continue(other, hook);
    double position = 0;
    for (int tries = 0; tries < 1000 && position < 0.2; ++tries) {
        QThread::msleep(10);
        mpv_get_property(other, "playback-time", MPV_FORMAT_DOUBLE, &position);
    }
    require(position >= 0.2 && player.mediaKind() == QLatin1String("video"), "Spool is late to hear of the song");
    Access::checkPicture(player);
    waitUntil([&] { return !player.sessionActive() || (player.fileLoaded() && player.positionSeconds() > 1); },
        "the song starts");
    require(player.sessionActive() && player.mediaKind() == QLatin1String("audio"), "a song after a film plays on");
    mpv_destroy(other);
    player.stop();
    player.teardownMpv();
}

void filmWithoutItsPictureStartsAnewOnce(const QString& directory)
{
    using Access = PlayerControllerTestAccess;
    NativeAppWindow window(QStringLiteral("picture-window"));
    window.resize(320, 180);
    MpvVideoItem video(window.contentItem());
    video.setSize(QSizeF(window.size()));
    window.show();

    QTemporaryDir configuration;
    PlaybackSession film = audioSession(directory, QStringLiteral("film"), 60);
    const QByteArray settings = "ao=null\nhwdec=no\naudio-files=" + QUrl(film.url).toLocalFile().toUtf8() + '\n';
    const QString settingsPath = configuration.filePath(QStringLiteral("mpv.conf"));
    writeFixture(settingsPath, settings);
    // Half a second of picture, a hundred and twenty times.
    const QString filmPath = configuration.filePath(QStringLiteral("film.edl"));
    writeFixture(filmPath,
        "# mpv EDL v0\n"
            + (SpoolTests::fixturePath("tests/fixtures/local-thumbnail.mkv").toUtf8() + ",0,0.5\n").repeated(120));
    film.url = QUrl::fromLocalFile(filmPath).toString();
    film.itemType = QStringLiteral("Movie");

    TlsTrustController trust;
    PlayerController player(&window, nullptr, &trust, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, configuration.path() });
    int restarts = 0;
    int failures = 0;
    bool restartPaused = false;
    QObject::connect(&player, &PlayerController::playbackInterrupted, &player,
        [&](const QString& itemId, qint64 ticks, bool resumable, std::optional<bool>, bool paused) {
            require(itemId == film.itemId && resumable, "a film without its picture can start anew");
            ++restarts;
            film.startTimeTicks = ticks;
            restartPaused = paused;
        });
    QObject::connect(&player, &PlayerController::pictureFailed, &player, [&] { ++failures; });
    const auto set = [&](const char *name, const QByteArray& value) {
        require(mpv_set_property_string(Access::core(player).lock()->handle(), name, value.constData()) >= 0,
            "mpv takes the property");
    };
    const auto comeBack = [&](const char *output) {
        set("vo-image-outdir", settingsPath.toUtf8()); // No directory, so "image" does not open.
        set("vo", output);
        Access::checkPicture(player);
    };
    const auto start = [&](bool paused) {
        player.play(film, paused);
        waitUntil([&] { return Access::showsPicture(player); }, "the film shows its picture");
    };

    // A viewer's own shortcut sends the picture through a filter. mpv then says
    // that no track is selected.
    start(false);
    set("lavfi-complex", "[vid1]bwdif[vo]");
    processFor(300);
    player.seek(10);
    waitUntil([&] { return player.positionSeconds() > 10.2; }, "the film goes on behind a filter");
    processFor(300);
    require(player.sessionActive() && restarts == 0, "a picture that goes through a filter is no loss");

    start(true);
    player.seek(20);
    waitUntil([&] { return qAbs(player.positionSeconds() - 20) < 0.5; }, "the film seeks");
    set("vo", "null");
    processFor(300);
    comeBack("libmpv");
    processFor(300);
    set("vid", "no");
    processFor(300);
    require(player.sessionActive() && restarts == 0,
        "a picture that comes back is no loss, nor one that the viewer switches off");
    set("vid", "auto");
    processFor(300);
    set("vo", "null");
    comeBack("image");
    waitUntil([&] { return restarts == 1; }, "a film whose picture does not come back starts anew");
    require(!player.sessionActive() && restartPaused && qAbs(film.startTimeTicks - 200'000'000) < 5'000'000,
        "it starts anew where it was and as it was");

    // Another app takes the decoder while this one is away.
    start(false);
    set("vo", "null");
    set("vd", "none,-");
    waitUntil(
        [&] {
            char *track = mpv_get_property_string(Access::core(player).lock()->handle(), "vid");
            const bool lost = qstrcmp(track, "no") == 0;
            mpv_free(track);
            return lost;
        },
        "mpv gives the video track up");
    processFor(300);
    require(player.sessionActive() && restarts == 1, "a film does not start anew while the app is away");
    comeBack("libmpv");
    waitUntil([&] { return restarts == 2; }, "a decoder lost while away is noticed after the return");
    require(!restartPaused, "a film that played goes on playing");

    // Away again before the film that was started anew has shown its picture.
    player.play(film);
    waitUntil([&] { return !Access::core(player).expired(); }, "the film has a core again");
    set("vo", "null");
    waitUntil([&] { return player.positionSeconds() > film.startTimeTicks / 1e7 + 0.5; }, "the film plays unseen");
    comeBack("image");
    waitUntil([&] { return failures == 1; }, "a film that is still without its picture fails");
    require(!player.sessionActive() && restarts == 2, "it does not start a third time");

    // Spool chooses the output, so here it is the decoder that never opens.
    writeFixture(settingsPath, settings + "vd=none,-\n");
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, configuration.path() });
    film.itemId = QStringLiteral("another-film");
    player.play(film);
    waitUntil([&] { return player.fileLoaded() && player.positionSeconds() > film.startTimeTicks / 1e7 + 1; },
        "a film that never had a picture plays its sound");
    require(failures == 1 && restarts == 2, "a film that never had a picture is not started anew");

    // Its surface is refused while it loads.
    const qint64 startTicks = film.startTimeTicks;
    player.play(film);
    require(!player.fileLoaded(), "the film still loads");
    Access::losePicture(player);
    require(restarts == 3 && film.startTimeTicks == startTicks, "it starts anew from where it was to start");
    player.play(film);
    waitUntil([&] { return failures == 2; }, "a film started anew without a picture fails");
    require(!player.sessionActive() && restarts == 3, "it does not start again");
}

void userConfigCannotOverrideAppVolumeOrVerification(const QString& directory, NativeAppWindow& window)
{
    // mpv.conf is parsed during initialization, after anything set on the
    // handle before it. The app's volume and mute, and certificate
    // verification, must still be what the core ends up with.
    const QString configDirectory = directory + QStringLiteral("/override-config");
    require(QDir().mkpath(configDirectory), "override config directory opens");
    writeFixture(configDirectory + QStringLiteral("/mpv.conf"), "ao=null\nvolume=70\nmute=yes\ntls-verify=no\n");
    PlayerControllerTestAccess::runUserConfigPreparedTls(window, configDirectory);

    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, configDirectory });
    player.setVolume(40);
    player.setMuted(false);
    player.play(audioSession(directory, QStringLiteral("override-volume"), 4));
    waitUntil([&] { return player.fileLoaded() && player.positionSeconds() > 0.1; }, "user-config playback starts");
    require(PlayerControllerTestAccess::mpvProperty(player, "volume").toDouble() == 40.0
            && PlayerControllerTestAccess::mpvProperty(player, "mute") == "no",
        "the app's volume and mute override the user's mpv.conf");
    require(player.volume() == 40 && !player.muted(), "the mpv.conf volume never reaches the app's volume control");
    require(PlayerControllerTestAccess::mpvProperty(player, "tls-verify") == "yes",
        "a user's mpv.conf cannot lower certificate verification for playback");
    player.stop();
    player.teardownMpv();
}

void offlinePlayRightAfterStopRetiresOldCoreOffGuiThread(const QString& directory, NativeAppWindow& window)
{
    // A user script holds each core's shutdown open for 1.5 s, standing in
    // for a network core that is slow to terminate, and logs the lifecycle.
    const QString configDirectory = directory + QStringLiteral("/slow-retire-config");
    const QString logPath = configDirectory + QStringLiteral("/lifecycle.log");
    require(QDir().mkpath(configDirectory + QStringLiteral("/scripts")), "slow-retire config directory opens");
    writeFixture(configDirectory + QStringLiteral("/mpv.conf"), "ao=null\n");
    writeFixture(configDirectory + QStringLiteral("/scripts/slow-retire.lua"), R"lua(
local log = mp.command_native({ "expand-path", "~~/lifecycle.log" })
local function note(line)
    -- Binary: text mode would write CRLF on Windows.
    local file = io.open(log, "ab")
    file:write(line .. "\n")
    file:close()
end
note("start")
mp.register_event("shutdown", function()
    local deadline = mp.get_time() + 1.5
    while mp.get_time() < deadline do end
    note("destroyed")
end)
)lua");
    const auto lifecycle = [&] {
        QFile file(logPath);
        return file.open(QIODevice::ReadOnly | QIODevice::Text)
            ? QString::fromUtf8(file.readAll()).split(u'\n', Qt::SkipEmptyParts)
            : QStringList();
    };
    // Qt's own logging may not reach the selector log (Windows), so a failure
    // here prints what the script actually wrote.
    const auto requireLifecycle = [&](bool condition, const char *message) {
        if (!condition) {
            std::cerr << "player-controller lifecycle log " << (QFileInfo::exists(logPath) ? "contents:" : "is missing")
                      << '\n';
            for (const QString& line : lifecycle())
                std::cerr << "  " << std::quoted(line.toStdString()) << '\n';
        }
        require(condition, message);
    };
    const auto settles = [](const std::function<bool()>& condition) {
        QElapsedTimer timer;
        timer.start();
        while (!condition() && timer.elapsed() < 10000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(1);
        }
        return condition();
    };

    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, configDirectory });
    player.play(audioSession(directory, QStringLiteral("online-stand-in"), 8));
    waitUntil([&] { return player.fileLoaded(); }, "the first user-config core loads its file");
    // Every desktop libmpv is built with Lua (tools/manifests/mpv-native.json)
    // and loads scripts from the custom config directory.
    requireLifecycle(settles([&] { return lifecycle() == QStringList { QStringLiteral("start") }; }),
        "the first core runs the config directory's Lua lifecycle script");

    // Within the deferred-teardown second, so the stopped core is still alive.
    player.stop();
    player.play(audioSession(directory, QStringLiteral("offline-right-after-stop"), 4));
    requireLifecycle(!lifecycle().contains(QStringLiteral("destroyed")),
        "play returns while the stopped core is still shutting down, not after it");
    waitUntil([&] { return player.fileLoaded() && player.positionSeconds() > 0.2; },
        "offline playback right after a stop loads and plays");
    requireLifecycle(lifecycle().mid(0, 3)
            == QStringList { QStringLiteral("start"), QStringLiteral("destroyed"), QStringLiteral("start") },
        "the next core starts only after the retired one is destroyed");
    player.stop();
    player.teardownMpv();
}
#endif

int playerListSpeed(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    QTemporaryDir directory;
    QFile config(directory.filePath("mpv.conf"));
    require(config.open(QIODevice::WriteOnly) && config.write("ao=null\n") == 8, "the player is silent");
    config.close();
    NativeAppWindow window(QStringLiteral("player-list-speed"));
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
    auto media = audioSession(directory.path(), QStringLiteral("speed-kind"), 60);
    const auto play = [&](const QString& kind, quint64 list) {
        media.itemType = kind;
        media.itemId += "x";
        media.listId = list;
        player.play(media, true);
        return player.playbackSpeed();
    };
    for (const auto kind : { "Movie", "AudioBook", "Audio" }) {
        require(play(QString::fromLatin1(kind), 1) == 1.0, "changing kind starts at normal speed");
        player.setPlaybackSpeed(1.5);
    }
    require(play("Audio", 2) == 1.0, "an album starts at normal speed");
    play("Audio", 2);
    player.setPlaybackSpeed(1.25);
    require(play("Audio", 2) == 1.25, "the third track keeps the speed chosen on the second");
    require(play("Audio", 3) == 1.0, "the next album starts at normal speed");
    media.runtimeTicks = 3 * 3600 * 10'000'000LL;
    require(play("Audio", 4) == 1.0, "a podcast starts at normal speed");
    player.setPlaybackSpeed(1.5);
    media.itemId.chop(1);
    require(play("Audio", 5) == 1.5, "a podcast opened again keeps its speed");
    require(play("Audio", 5) == 1.5, "and passes it on to the next one of its list");
    media.runtimeTicks = 0;
    require(play("Audio", 6) == 1.0, "another list starts at normal speed");
    player.setPlaybackSpeed(1.5);
    require(play("Movie", 3) == 1.0, "a film never takes the album speed");
    player.setPlaybackSpeed(1.5);
    require(play("Episode", 3) == 1.5, "the next film keeps the speed");
    media.live = true;
    require(play("TvChannel", 3) == 1.0, "a channel plays at normal speed");
    player.setPlaybackSpeed(1.5);
    require(player.playbackSpeed() == 1.0, "whatever asks for another");
    media.live = false;
    require(play("Movie", 3) == 1.0, "a film after a channel starts at normal speed");
    player.setPlaybackSpeed(1.5);
    require(player.playbackSpeed() == 1.5, "and takes a speed again");
    return EXIT_SUCCESS;
}

[[maybe_unused]] const bool speedRegistered = SpoolTests::registerTest("player-list-speed", playerListSpeed);

SPOOL_TEST_MAIN("player-controller")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    QSurfaceFormat format;
    format.setRenderableType(QSurfaceFormat::OpenGL);
    format.setVersion(3, 3);
    format.setAlphaBufferSize(0);
    QSurfaceFormat::setDefaultFormat(format);
#endif
    QGuiApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    QTemporaryDir directory;
    require(directory.isValid(), "player fixture directory opens");
    QFile config(directory.filePath(QStringLiteral("mpv.conf")));
    require(config.open(QIODevice::WriteOnly) && config.write("ao=null\n") == 8, "silent mpv configuration writes");
    config.close();

    NativeAppWindow window(QStringLiteral("player-controller-test"));
    PlayerControllerTestAccess::timelineClicks(window);
    PlayerControllerTestAccess::tvMemoryPolling(window);
    PlayerControllerTestAccess::firstDistantRequest(window);
    PlayerControllerTestAccess::starfishListWait(window);
    PlayerControllerTestAccess::starfishPlaylist(window);
    PlayerControllerTestAccess::folderScan(window, directory.filePath("film.mkv"));
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    PlayerControllerTestAccess::refusedPlaybackSpeed(window);
    hlsHomeRefusals(directory.path(), window);
    aLiveStreamIsAskedForOnce(directory.path(), window);
    untrustedFilm(directory.path(), window);
#endif
    PlayerControllerTestAccess::interruptedAudio(window);
    PlayerControllerTestAccess::lineSeenOnlyByAFileThatWaits(window);
    PlayerControllerTestAccess::androidVideoFocus(window);
    PlayerControllerTestAccess::runEndedConversionSeekContract(window);
    RecordingSource interrupted;
    PlayerControllerTestAccess::runInterruptedSeekContract(window, interrupted);
    require(interrupted.startedAt == 6.0 && !interrupted.progress.empty()
            && std::all_of(interrupted.progress.begin(), interrupted.progress.end(),
                [](const auto& report) { return report.seconds == 6.0; })
            && interrupted.stopped == 6.0,
        "retry, progress and stop tell the server the last played position");
    require(std::none_of(interrupted.progress.begin(), interrupted.progress.end(),
                [](const auto& report) { return report.reason == QStringLiteral("seek"); }),
        "a landing that never played sends no seek report");
    RecordingSource watchdog;
    PlayerControllerTestAccess::runSeekWatchdogContract(window, watchdog);
    require(watchdog.progress.size() == 2 && watchdog.progress[0].reason == QStringLiteral("pause")
            && watchdog.progress[0].paused && watchdog.progress[0].seconds == 6
            && watchdog.progress[1].reason == QStringLiteral("seek") && !watchdog.progress[1].paused
            && std::abs(watchdog.progress[1].seconds - 12.02) < 0.001,
        "a pause freezes the last played place and the first movement reports the watchdog seek once");
    PlayerControllerTestAccess::runParkedSeekContract(window);
    PlayerControllerTestAccess::runRefusedQuestionContract(window);
    PlayerControllerTestAccess::runAliveContract(window);
    PlayerControllerTestAccess::runLastWordsContract(window);
    const auto silence = QUrl(audioSession(directory.path(), QStringLiteral("starts"), 20).url).toLocalFile();
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    PlayerControllerTestAccess::runSlowStartContract(window, silence);
#endif
    PlayerControllerTestAccess::runReleasedChannelContract(window, silence);
#if defined(__GLIBC__) && !defined(SPOOL_WEBOS)
    PlayerControllerTestAccess::runReplacementTrimContract(window, silence);
#endif
    const auto landing = QUrl(audioSession(directory.path(), QStringLiteral("landing"), 20).url).toLocalFile();
    PlayerControllerTestAccess::runLandingContract(window, landing, true);
    PlayerControllerTestAccess::runLandingContract(window, landing, false);
    PlayerControllerTestAccess::runSavedLevels(window);
    PlayerControllerTestAccess::runAudioDeviceContract(window);
    PlayerControllerTestAccess::runAudioFilterTrialContract(window);
    const auto surround = audioSession(directory.path(), QStringLiteral("audio-layout"), 3, 6);
    PlayerControllerTestAccess::runAudioLayoutContract(window, QUrl(surround.url).toLocalFile());
    PlayerControllerTestAccess::runMixerLayoutContract(window, QUrl(surround.url).toLocalFile());
    PlayerControllerTestAccess::runAudioOutputObservationContract(window, QUrl(surround.url).toLocalFile());
    PlayerControllerTestAccess::runPreparedWebOSAudioContract(window);
    PlayerControllerTestAccess::runFailedAudioFilterFallbackContract(window, QUrl(surround.url).toLocalFile());
    PlayerControllerTestAccess::runResumeEofContract(window);
    PlayerControllerTestAccess::runLocalTailContract(window);
    PlayerControllerTestAccess::runLiveEofContract(window, 0);
    PlayerControllerTestAccess::runLiveEofContract(window, MPV_ERROR_NETWORK);
    PlayerControllerTestAccess::runLiveEofContract(window, MPV_ERROR_NETWORK, true);
    PlayerControllerTestAccess::runLiveEofContract(window, MPV_ERROR_LOADING_FAILED, true);
    PlayerControllerTestAccess::runLiveEofContract(window, MPV_ERROR_LOADING_FAILED);
    PlayerControllerTestAccess::runPreconnectContract(window);
    PlayerControllerTestAccess::runUnconfirmedStartContract(
        window, QUrl(audioSession(directory.path(), QStringLiteral("unconfirmed-start"), 20).url).toLocalFile());
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    PlayerControllerTestAccess::runIdleMemoryContract(window);
#endif
    PlayerControllerTestAccess::runCacheLogContract(window, silence);
    PlayerControllerTestAccess::runBufferedRangeContract(window);
    PlayerControllerTestAccess::runCacheContract(window);
    PlayerControllerTestAccess::runMemorySampleContract(window);
    PlayerControllerTestAccess::runRuntimeOptionsKeepPreparedCoreContract(window, directory.path());
    PlayerControllerTestAccess::runPlayerOptionsContract(window, directory.path());
    PlayerControllerTestAccess::runSubtitleLiftContract(window, directory.path());
    PlayerControllerTestAccess::runRestartDelaysContract(window, directory.path());
    PlayerControllerTestAccess::runConvertedTrackContract(window, directory.path());
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    offlineVideoPlayDoesNotBlockGuiThread(directory.path());
    window.resize(320, 180);
    MpvVideoItem video(window.contentItem());
    video.setSize(QSizeF(window.size()));
    QObject::connect(&window, &QWindow::widthChanged, &video, [&] { video.setWidth(window.width()); });
    QObject::connect(&window, &QWindow::heightChanged, &video, [&] { video.setHeight(window.height()); });
    std::atomic<int> swaps { 0 };
    QObject::connect(&window, &QQuickWindow::frameSwapped, &window, [&] { ++swaps; }, Qt::DirectConnection);
    window.show();
    waitUntil([&] { return swaps.load() > 0; }, "native player fixture presents its real first frame");
    convertedFilmSubtitles(window);
    convertedFilmEndsAtItsRunningTime(window);
    systemProxyForFilm(directory.path(), window);
    {
        PlayerController music(&window, nullptr, nullptr, {});
        music.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
        music.setAudioPassthrough(QStringLiteral("all"));
        const auto option = [&](const char *name) { return PlayerControllerTestAccess::mpvProperty(music, name); };
        PlaybackSession track;
        track.itemId = QStringLiteral("levelled-flac");
        track.itemType = QStringLiteral("Audio");
        track.url = QUrl::fromLocalFile(SpoolTests::fixturePath("tests/media/fixtures/audio.flac")).toString();
        track.loudness.trackGainDb = -9;
        music.play(track, true);
        waitUntil([&] { return music.fileLoaded() && music.paused(); }, "paused FLAC opens");
        require(option("audio-spdif").contains("ac3") && option("audio-codec-name") == "flac",
            "receiver passthrough is enabled while playing FLAC");
        require(option("volume-gain").toDouble() == -9 && option("replaygain") == "no",
            "passthrough for surround codecs leaves FLAC levelling enabled");
        music.stop();
        music.playLocalFiles({ QUrl(audioSession(directory.path(), QStringLiteral("levelled-local"), 10).url) });
        waitUntil([&] { return music.fileLoaded(); }, "loose music file opens");
        require(option("audio-spdif").contains("ac3") && option("replaygain") == "track",
            "loose audio still reads ReplayGain tags with passthrough configured");
        music.stop();
        music.teardownMpv();
    }
#endif
    PlayerController player(&window, nullptr, nullptr, {});
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
    const PlaybackSession first = audioSession(directory.path(), QStringLiteral("episode-1"), 1);
    const PlaybackSession second = audioSession(directory.path(), QStringLiteral("episode-2"), 8);
    int completions = 0;
    int manualStops = 0;
    QObject::connect(&player, &PlayerController::playbackStopped, &player,
        [&](const QString& itemId, qint64 ticks, bool watched, bool reachedEnd, quint64) {
            if (!reachedEnd) {
                ++manualStops;
                return;
            }
            ++completions;
            require(watched, "natural successful EOF marks watched");
            require(itemId == first.itemId && ticks == first.runtimeTicks, "EOF reports the ending episode");
            // Production callers may resolve a cached successor synchronously.
            player.play(second);
        });

    player.play(first);
    waitUntil([&] { return completions == 1 && player.fileLoaded(); }, "real EOF starts the successor");
    require(player.title() == second.title && !player.paused(), "successor starts unpaused");
    processFor(1600);
    require(player.sessionActive() && player.fileLoaded() && player.title() == second.title && !player.paused()
            && player.positionSeconds() > 1.0 && manualStops == 0,
        "ending-core events and deferred teardown cannot stop or pause the advancing successor");

    player.setPaused(true);
    waitUntil([&] { return player.paused(); }, "manual pause is acknowledged");
    const double heldPosition = player.positionSeconds();
    processFor(400);
    require(player.paused() && player.positionSeconds() < heldPosition + 0.2, "intentional pause stays held");
    player.setPaused(false);
    player.setPaused(true);
    waitUntil([&] { return player.paused() && player.pauseCommandState() == QStringLiteral("paused"); },
        "readback of an older resume cannot replace the latest pause request");
    player.stopWithReason(QStringLiteral("test-manual-stop"), true);
    require(!player.sessionActive() && completions == 1 && manualStops == 1, "manual stop never advances");

    player.play(second, true);
    waitUntil([&] { return player.fileLoaded(); }, "group-style paused startup loads");
    processFor(300);
    require(player.paused() && player.positionSeconds() < 0.2, "paused startup waits for explicit unpause");
    player.setPaused(false);
    waitUntil([&] { return !player.paused() && player.positionSeconds() > 0.2; }, "explicit unpause advances playback");
    player.setPaused(true);
    require(!player.paused(), "the current core has a pause request in flight before the restart");
    player.play(second, false, true);
    waitUntil([&] { return player.fileLoaded(); }, "same-item renderer restart loads its replacement");
    require(player.paused(), "same-item renderer restart carries a pause that the previous core had not acknowledged");
    player.stop();
    player.teardownMpv();
    mediaSegmentsFollowSettledPlayback(directory.path(), window);
    progressReportsDoNotWaitForTheTick(directory.path(), window);
    sessionsSayWhatFollows(directory.path(), window);
    watchedStopPolicy(directory.path(), window);
    transportLoadLifecycle(directory.path(), window);
    durationIsAnnouncedOnChangeOnly(directory.path(), window);
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    customCacheBudgetDuringPreparation(directory.path(), window);
#endif
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    looseFileControls(directory.path(), window);
    retryFailedLooseFile(directory.path(), window);
    localPlaylistLifecycle(directory.path(), window);
    runningOutOfDataStopsPlayback(directory.path(), window);
    starfishWaitsThroughATrickle(directory.path(), window);
    brokenStreamsEndWithAWordAndSlowOnesGoOn(directory.path(), window);
    arrivingDataKeepsAStartAndASeekAlive(directory.path(), window);
    aJumpForgetsStalls(directory.path(), window);
    nextEntryForgetsStalls(directory.path(), window);
    unseenEndIsNotAFinishedFilm(directory.path(), window);
    brokenJumpIsNotAWatchedClip(directory.path(), window);
    playbackAfterAJumpBackwardsIsProgress(directory.path(), window);
    playedEndsAreFinished(directory.path(), window);
    libraryItemKeepsItsPlaceWhenAFileTakesOver(directory.path(), window);
    looseFilesPlayAsWhatTheyHold(directory.path(), window);
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    lentFilesPlayOnceAndAlone(directory.path(), window);
#endif
    liveLinkKeepsUpWithItsPlaylist(directory.path(), window);
    linkTitlesHoldNoCredentials(directory.path(), window);
    userConfigCannotOverrideAppVolumeOrVerification(directory.path(), window);
    filmStartsWithItsSubtitle();
    fileMarksDecideAboutSubtitles();
    songAfterAFilmNeedsNoPicture(directory.path());
    filmWithoutItsPictureStartsAnewOnce(directory.path());
    offlinePlayRightAfterStopRetiresOldCoreOffGuiThread(directory.path(), window);
#endif
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    PlayerControllerTestAccess::runFailedTrustWriteContract(window, directory.path());
#endif
    return EXIT_SUCCESS;
}
