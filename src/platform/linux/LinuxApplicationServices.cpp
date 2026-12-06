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
#include <pulse/pulseaudio.h>

#include <cmath>
#include <limits>
#include <optional>

namespace Spool {
namespace {
    qint64 microseconds(double seconds)
    {
        if (!std::isfinite(seconds) || seconds <= 0)
            return 0;
        const long double value = static_cast<long double>(seconds) * 1000000;
        return static_cast<qint64>(qMin(value, static_cast<long double>(std::numeric_limits<qint64>::max())));
    }
}

struct PlatformApplicationServices::PlatformData : QObject {
    explicit PlatformData(ApplicationHooks& applicationHooks)
        : hooks(applicationHooks)
        , player(*hooks.player)
        , queue(*hooks.playQueue)
    {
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
        connect(&queue, &PlayQueueController::queueChanged, this, &PlatformData::update, Qt::QueuedConnection);
        connect(
            &hooks, &ApplicationHooks::playbackTransitionChanged, this, &PlatformData::update, Qt::QueuedConnection);
        connect(qGuiApp, &QCoreApplication::aboutToQuit, this, &PlatformData::clear);
    }

    ~PlatformData() override
    {
        if (audioLoop) {
            pa_threaded_mainloop_stop(audioLoop);
            if (audioContext)
                pa_context_unref(audioContext);
            pa_threaded_mainloop_free(audioLoop);
        }
        clear();
    }

    void listenForAudioRoutes()
    {
        if (audioLoop)
            return;
        audioLoop = pa_threaded_mainloop_new();
        if (!audioLoop)
            return;
        audioContext = pa_context_new(pa_threaded_mainloop_get_api(audioLoop), "Spool");
        if (!audioContext)
            return;
        pa_context_set_state_callback(
            audioContext,
            [](pa_context *context, void *data) {
                auto *self = static_cast<PlatformData *>(data);
                if (pa_context_get_state(context) == PA_CONTEXT_READY) {
                    pa_context_set_subscribe_callback(
                        context,
                        [](pa_context *, pa_subscription_event_type_t, uint32_t, void *user) {
                            static_cast<PlatformData *>(user)->readDefaultAudioRoute();
                        },
                        self);
                    if (auto *subscription
                        = pa_context_subscribe(context, PA_SUBSCRIPTION_MASK_SERVER, nullptr, nullptr))
                        pa_operation_unref(subscription);
                    self->readDefaultAudioRoute();
                }
            },
            this);
        if (pa_context_connect(audioContext, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) >= 0)
            pa_threaded_mainloop_start(audioLoop);
    }

    void readDefaultAudioRoute()
    {
        if (auto *request = pa_context_get_server_info(
                audioContext,
                [](pa_context *context, const pa_server_info *server, void *data) {
                    if (!server || !server->default_sink_name)
                        return;
                    if (auto *lookup = pa_context_get_sink_info_by_name(
                            context, server->default_sink_name,
                            [](pa_context *, const pa_sink_info *sink, int end, void *owner) {
                                if (end || !sink || !sink->name)
                                    return;
                                auto *self = static_cast<PlatformData *>(owner);
                                const auto id = QStringLiteral("pulse/") + QString::fromUtf8(sink->name);
                                const auto description = QString::fromUtf8(sink->description);
                                QMetaObject::invokeMethod(
                                    self,
                                    [self, id, description] {
                                        self->player.setPlatformAudioRoute(id, description, true);
                                    },
                                    Qt::QueuedConnection);
                            },
                            data))
                        pa_operation_unref(lookup);
                },
                this))
            pa_operation_unref(request);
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
    pa_threaded_mainloop *audioLoop = nullptr;
    pa_context *audioContext = nullptr;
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
