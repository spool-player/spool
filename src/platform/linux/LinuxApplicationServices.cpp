#include "platform/PlatformApplicationServices.h"

#include "LinuxMprisMediaSession.h"
#include "app/ArtworkService.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayQueueController.h"
#include "player/PlayerController.h"

#include <QFile>
#include <QGuiApplication>
#include <QPointer>
#include <QQuickImageResponse>
#include <QQuickTextureFactory>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTimer>
#include <pulse/pulseaudio.h>

#include <cmath>
#include <limits>
#include <optional>
#include <utility>

namespace Spool {
namespace {
    qint64 microseconds(double seconds)
    {
        if (!std::isfinite(seconds) || seconds <= 0)
            return 0;
        const long double value = static_cast<long double>(seconds) * 1000000;
        return static_cast<qint64>(qMin(value, static_cast<long double>(std::numeric_limits<qint64>::max())));
    }

    QString sinkLayout(const pa_channel_map& map)
    {
        if (!pa_channel_map_valid(&map))
            return {};
        if (map.channels == 1 && map.map[0] == PA_CHANNEL_POSITION_MONO)
            return QStringLiteral("mono");

        // List positions in FFmpeg's native mask order, independent of the
        // order in which PulseAudio or pipewire-pulse reports the speakers.
        static constexpr std::pair<pa_channel_position_t, QLatin1StringView> positions[] {
            { PA_CHANNEL_POSITION_FRONT_LEFT, QLatin1StringView("fl") },
            { PA_CHANNEL_POSITION_FRONT_RIGHT, QLatin1StringView("fr") },
            { PA_CHANNEL_POSITION_FRONT_CENTER, QLatin1StringView("fc") },
            { PA_CHANNEL_POSITION_LFE, QLatin1StringView("lfe") },
            { PA_CHANNEL_POSITION_REAR_LEFT, QLatin1StringView("bl") },
            { PA_CHANNEL_POSITION_REAR_RIGHT, QLatin1StringView("br") },
            { PA_CHANNEL_POSITION_FRONT_LEFT_OF_CENTER, QLatin1StringView("flc") },
            { PA_CHANNEL_POSITION_FRONT_RIGHT_OF_CENTER, QLatin1StringView("frc") },
            { PA_CHANNEL_POSITION_REAR_CENTER, QLatin1StringView("bc") },
            { PA_CHANNEL_POSITION_SIDE_LEFT, QLatin1StringView("sl") },
            { PA_CHANNEL_POSITION_SIDE_RIGHT, QLatin1StringView("sr") },
            { PA_CHANNEL_POSITION_TOP_CENTER, QLatin1StringView("tc") },
            { PA_CHANNEL_POSITION_TOP_FRONT_LEFT, QLatin1StringView("tfl") },
            { PA_CHANNEL_POSITION_TOP_FRONT_CENTER, QLatin1StringView("tfc") },
            { PA_CHANNEL_POSITION_TOP_FRONT_RIGHT, QLatin1StringView("tfr") },
            { PA_CHANNEL_POSITION_TOP_REAR_LEFT, QLatin1StringView("tbl") },
            { PA_CHANNEL_POSITION_TOP_REAR_CENTER, QLatin1StringView("tbc") },
            { PA_CHANNEL_POSITION_TOP_REAR_RIGHT, QLatin1StringView("tbr") },
        };
        QStringList speakers;
        for (const auto& [position, name] : positions) {
            if (pa_channel_map_has_position(&map, position))
                speakers.append(QString(name));
        }
        return speakers.size() == map.channels ? speakers.join(u'-') : QString();
    }
}

struct PlatformApplicationServices::PlatformData : QObject {
    explicit PlatformData(ApplicationHooks& applicationHooks)
        : hooks(applicationHooks)
        , player(*hooks.player)
        , queue(*hooks.playQueue)
    {
        if (hooks.artwork)
            connect(hooks.artwork, &ArtworkService::retryPicture, this, [this](const QString& url) {
                if (url == artworkUrl && !artworkResponse && artworkFile.isEmpty()) {
                    artworkUrl.clear();
                    updateArtwork(url);
                }
            });
        audioRetry.setSingleShot(true);
        connect(&audioRetry, &QTimer::timeout, this, &PlatformData::listenForAudioRoutes);
        connect(&session, &LinuxMprisMediaSession::playRequested, this, [this] { setPaused(false); });
        connect(&session, &LinuxMprisMediaSession::pauseRequested, this, [this] { setPaused(true); });
        connect(&session, &LinuxMprisMediaSession::playPauseRequested, this,
            [this] { setPaused(player.sessionActive() ? !player.paused() : !transitionPaused.value_or(false)); });
        connect(&session, &LinuxMprisMediaSession::stopRequested, this, [this] {
            hooks.stopPlayback();
            clear();
        });
        connect(&session, &LinuxMprisMediaSession::nextRequested, this, [this] { hooks.playNext(); });
        connect(&session, &LinuxMprisMediaSession::previousRequested, this, [this] { hooks.playPrevious(); });
        connect(&session, &LinuxMprisMediaSession::seekRequested, this,
            [this](qint64 positionUs) { player.seek(static_cast<double>(positionUs) / 1000000.0); });
        connect(&session, &LinuxMprisMediaSession::rateRequested, &player, &PlayerController::setPlaybackSpeed);
        connect(&session, &LinuxMprisMediaSession::volumeRequested, this, [this](double volume) {
            player.setVolume(qRound(volume * 100));
            player.setMuted(false);
        });
        connect(&session, &LinuxMprisMediaSession::shuffleRequested, &queue, &PlayQueueController::setShuffled);
        connect(&session, &LinuxMprisMediaSession::loopStatusRequested, this, [this](const QString& status) {
            queue.setRepeatMode(status == QLatin1String("Track") ? QStringLiteral("RepeatOne")
                    : status == QLatin1String("Playlist")        ? QStringLiteral("RepeatAll")
                                                                 : QStringLiteral("RepeatNone"));
        });
        // Observe the settled successor negotiation, like Android's session.
        connect(&player, &PlayerController::sessionActiveChanged, this, &PlatformData::update, Qt::QueuedConnection);
        connect(&player, &PlayerController::playbackStateChanged, this, &PlatformData::update, Qt::QueuedConnection);
        connect(&player, &PlayerController::positionChanged, this, &PlatformData::update, Qt::QueuedConnection);
        connect(&player, &PlayerController::effectivePlaybackSpeedChanged, this, &PlatformData::update,
            Qt::QueuedConnection);
        connect(&player, &PlayerController::volumeChanged, this, &PlatformData::update, Qt::QueuedConnection);
        connect(&player, &PlayerController::localPlaylistChanged, this, &PlatformData::update, Qt::QueuedConnection);
        connect(&queue, &PlayQueueController::stepsChanged, this, &PlatformData::update, Qt::QueuedConnection);
        connect(
            &hooks, &ApplicationHooks::playbackTransitionChanged, this, &PlatformData::update, Qt::QueuedConnection);
        connect(qGuiApp, &QCoreApplication::aboutToQuit, this, &PlatformData::clear);
    }

    ~PlatformData() override
    {
        closeAudioRoutes();
        clear();
    }

    void closeAudioRoutes()
    {
        if (audioLoop) {
            pa_threaded_mainloop_stop(audioLoop);
            if (audioContext)
                pa_context_unref(audioContext);
            pa_threaded_mainloop_free(audioLoop);
            audioLoop = nullptr;
            audioContext = nullptr;
        }
    }

    void retryAudioRoutes()
    {
        // A failed connect can also deliver a state callback. Always tear
        // down here on the GUI thread, never from inside PulseAudio.
        if (audioRetry.isActive())
            return;
        closeAudioRoutes();
        finishAudioRoutes(false);
        audioRetry.start(audioDelay);
        audioDelay = qMin(30000, audioDelay * 2);
    }

    void listenForAudioRoutes()
    {
        if (audioLoop)
            return;
        audioLoop = pa_threaded_mainloop_new();
        if (!audioLoop)
            return retryAudioRoutes();
        audioContext = pa_context_new(pa_threaded_mainloop_get_api(audioLoop), "Spool");
        if (!audioContext)
            return retryAudioRoutes();
        pa_context_set_state_callback(
            audioContext,
            [](pa_context *context, void *data) {
                auto *self = static_cast<PlatformData *>(data);
                if (pa_context_get_state(context) == PA_CONTEXT_READY) {
                    QMetaObject::invokeMethod(self, [self] { self->audioDelay = 1000; }, Qt::QueuedConnection);
                    pa_context_set_subscribe_callback(
                        context,
                        [](pa_context *, pa_subscription_event_type_t, uint32_t, void *user) {
                            static_cast<PlatformData *>(user)->readAudioRoutes();
                        },
                        self);
                    if (auto *subscription = pa_context_subscribe(context,
                            static_cast<pa_subscription_mask_t>(
                                PA_SUBSCRIPTION_MASK_SERVER | PA_SUBSCRIPTION_MASK_SINK),
                            nullptr, nullptr))
                        pa_operation_unref(subscription);
                    self->readAudioRoutes();
                } else if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(context))) {
                    QMetaObject::invokeMethod(self, &PlatformData::retryAudioRoutes, Qt::QueuedConnection);
                }
            },
            this);
        if (pa_context_connect(audioContext, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0
            || pa_threaded_mainloop_start(audioLoop) < 0)
            retryAudioRoutes();
    }

    void readAudioRoutes()
    {
        if (audioRouteQueryPending) {
            audioRouteQueryAgain = true;
            return;
        }
        audioRouteQueryPending = true;
        if (auto *request = pa_context_get_server_info(
                audioContext,
                [](pa_context *context, const pa_server_info *server, void *data) {
                    auto *self = static_cast<PlatformData *>(data);
                    if (!server) {
                        self->finishAudioRoutes(false);
                        return;
                    }
                    if (server->default_sink_name)
                        self->defaultAudioRoute
                            = QStringLiteral("pulse/") + QString::fromUtf8(server->default_sink_name);
                    if (auto *lookup = pa_context_get_sink_info_list(
                            context,
                            [](pa_context *, const pa_sink_info *sink, int end, void *owner) {
                                auto *self = static_cast<PlatformData *>(owner);
                                if (end) {
                                    self->finishAudioRoutes(end > 0);
                                    return;
                                }
                                if (!sink || !sink->name)
                                    return;
                                const auto id = QStringLiteral("pulse/") + QString::fromUtf8(sink->name);
                                self->audioRouteLayouts.insert(id, sinkLayout(sink->channel_map));
                                if (id == self->defaultAudioRoute)
                                    self->defaultAudioDescription = QString::fromUtf8(sink->description);
                            },
                            self))
                        pa_operation_unref(lookup);
                    else
                        self->finishAudioRoutes(false);
                },
                this))
            pa_operation_unref(request);
        else
            finishAudioRoutes(false);
    }

    void finishAudioRoutes(bool success)
    {
        auto id = std::exchange(defaultAudioRoute, {});
        auto description = std::exchange(defaultAudioDescription, {});
        auto layouts = std::exchange(audioRouteLayouts, {});
        audioRouteQueryPending = false;
        if (std::exchange(audioRouteQueryAgain, false) && audioContext
            && pa_context_get_state(audioContext) == PA_CONTEXT_READY) {
            readAudioRoutes();
            if (success)
                return; // A route changed during enumeration. Publish the new snapshot instead.
        }

        if (!success) {
            id.clear();
            description.clear();
            layouts.clear();
        }
        QMetaObject::invokeMethod(
            this,
            [this, id = std::move(id), description = std::move(description), layouts = std::move(layouts)]() mutable {
                player.setPlatformAudioRoute(std::move(id), std::move(description), true, std::move(layouts));
            },
            Qt::QueuedConnection);
    }

    void setPaused(bool paused)
    {
        if (player.sessionActive())
            player.setPaused(paused);
        else
            transitionPaused = paused;
        update();
    }

    void update()
    {
        // A missing session bus is normal for headless processes. Do not even
        // fetch artwork for a session nobody can see.
        if (!session.registered())
            return;
        const bool active = player.sessionActive();
        const bool continuing = state.active && hooks.playbackTransition && hooks.playbackTransition();
        if (!active && !continuing) {
            clear();
            return;
        }
        if (active && transitionPaused.has_value()) {
            const bool paused = *transitionPaused;
            transitionPaused.reset();
            player.setPaused(paused);
        }
        const MovieItem item = queue.currentItem();
        MprisMediaSessionState next;
        next.active = true;
        next.trackId = item.id;
        next.title = active ? player.title() : item.title;
        next.artist = item.albumArtist;
        next.album = item.album;
        next.durationUs = active ? microseconds(player.durationSeconds()) : 0;
        next.positionUs = active ? microseconds(player.estimatedPositionSeconds()) : 0;
        next.paused = active ? player.paused() : transitionPaused.value_or(state.paused);
        next.advancing = active && player.fileLoaded() && !player.paused() && !player.buffering() && !player.seeking();
        next.rate = player.effectivePlaybackSpeed();
        next.volume = player.muted() ? 0.0 : player.volume() / 100.0;
        next.shuffle = queue.shuffled();
        next.loopStatus = queue.repeatMode() == QLatin1String("RepeatOne") ? QStringLiteral("Track")
            : queue.repeatMode() == QLatin1String("RepeatAll")             ? QStringLiteral("Playlist")
                                                                           : QStringLiteral("None");
        next.canSeek = active && player.seekable();
        next.canGoNext = queue.canGoNext();
        next.canGoPrevious = queue.canGoPrevious();
        if (player.localPlaylist()) {
            const QVariantList entries = player.localPlaylistEntries();
            for (qsizetype i = 0; i < entries.size(); ++i) {
                const QVariantMap entry = entries.at(i).toMap();
                if (!entry.value(QStringLiteral("current")).toBool())
                    continue;
                next.trackId = QStringLiteral("local:") + entry.value(QStringLiteral("id")).toString()
                    + QLatin1Char(':') + entry.value(QStringLiteral("filename")).toString();
                next.canGoNext = i + 1 < entries.size();
                next.canGoPrevious = i > 0;
                break;
            }
        }
        // Position is read on demand. Signal only explicit seeks and actual
        // discontinuities, never normal clock ticks (including buffering).
        const bool sameTrack = state.active && state.trackId == next.trackId;
        const bool discontinuity = sameTrack && !player.seeking()
            && (wasSeeking || std::abs(static_cast<long double>(next.positionUs) - session.position()) > 1500000);
        wasSeeking = player.seeking();
        const QString artwork
            = hooks.artwork && !player.localPlaylist() ? hooks.artwork->itemUrl(item, false, 512) : QString();
        updateArtwork(artwork);
        next.artworkUrl = artworkFile.isEmpty() ? QString() : QUrl::fromLocalFile(artworkFile).toString();
        state = next;
        session.update(state, discontinuity);
    }

    void updateArtwork(const QString& url)
    {
        if (url == artworkUrl)
            return;
        artworkUrl = url;
        if (artworkResponse) {
            artworkResponse->cancel();
            artworkResponse->deleteLater();
            artworkResponse = nullptr;
        }
        if (!artworkFile.isEmpty()) {
            QFile::remove(artworkFile);
            artworkFile.clear();
        }
        if (url.isEmpty() || !artworkDirectory.isValid())
            return;
        auto *response
            = hooks.artwork->requestImageResponse(QString::fromLatin1(QUrl::toPercentEncoding(url)), QSize(512, 512));
        artworkResponse = response;
        connect(response, &QQuickImageResponse::finished, this, [this, response] {
            response->deleteLater();
            if (artworkResponse != response || !state.active)
                return;
            artworkResponse = nullptr;
            const std::unique_ptr<QQuickTextureFactory> texture(response->textureFactory());
            if (!texture || !response->errorString().isEmpty())
                return;
            const QString path = artworkDirectory.filePath(QStringLiteral("cover%1.png").arg(++artworkSerial));
            QSaveFile file(path);
            if (!file.open(QIODevice::WriteOnly) || !texture->image().save(&file, "PNG") || !file.commit())
                return;
            artworkFile = path;
            state.positionUs = session.position();
            state.artworkUrl = QUrl::fromLocalFile(path).toString();
            session.update(state);
        });
    }

    void clear()
    {
        state = {};
        transitionPaused.reset();
        wasSeeking = false;
        session.clear();
        updateArtwork({});
    }

    ApplicationHooks& hooks;
    PlayerController& player;
    PlayQueueController& queue;
    LinuxMprisMediaSession session;
    QTimer audioRetry;
    int audioDelay = 1000;
    pa_threaded_mainloop *audioLoop = nullptr;
    pa_context *audioContext = nullptr;
    bool audioRouteQueryPending = false;
    bool audioRouteQueryAgain = false;
    QString defaultAudioRoute;
    QString defaultAudioDescription;
    QMap<QString, QString> audioRouteLayouts;
    MprisMediaSessionState state;
    std::optional<bool> transitionPaused;
    bool wasSeeking = false;
    QTemporaryDir artworkDirectory;
    QString artworkUrl;
    QString artworkFile;
    quint64 artworkSerial = 0;
    QPointer<QQuickImageResponse> artworkResponse;
};

PlatformApplicationServices::PlatformApplicationServices(
    QGuiApplication& application, NativeAppWindow& window, ApplicationHooks& hooks, RouterController&)
    : m_platform(std::make_unique<PlatformData>(hooks))
{
    QObject::connect(
        &m_platform->session, &LinuxMprisMediaSession::raiseRequested, &window, &NativeAppWindow::bringToFront);
    QObject::connect(&m_platform->session, &LinuxMprisMediaSession::quitRequested, &application,
        &QCoreApplication::quit, Qt::QueuedConnection);
}

PlatformApplicationServices::~PlatformApplicationServices() = default;

void PlatformApplicationServices::start()
{
    m_platform->listenForAudioRoutes();
    m_platform->update();
}

} // namespace Spool
