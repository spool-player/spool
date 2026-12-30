#include "platform/LocalPlaybackMediaSession.h"
#include "common/MediaKeys.h"

#include "app/ArtworkService.h"
#include "platform/PlatformApplicationServices.h"
#include "player/PlayQueueController.h"
#include "player/PlayerController.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QQuickImageResponse>
#include <QQuickTextureFactory>

#include <cmath>
#include <limits>
#include <utility>

namespace Spool {
namespace {

    qint64 milliseconds(double seconds)
    {
        if (!std::isfinite(seconds) || seconds <= 0)
            return 0;
        const double value = seconds * 1000.0;
        constexpr auto max = std::numeric_limits<qint64>::max();
        return value >= static_cast<double>(max) ? max : static_cast<qint64>(value);
    }

} // namespace

LocalPlaybackMediaSession::LocalPlaybackMediaSession(
    ApplicationHooks& hooks, std::unique_ptr<LocalMediaSessionBackend> backend)
    : m_hooks(hooks)
    , m_player(*hooks.player)
    , m_queue(*hooks.playQueue)
    , m_session(std::move(backend))
{
    if (hooks.artwork)
        connect(hooks.artwork, &ArtworkService::retryPicture, this, [this](const QString& url) {
            if (url == m_artworkUrl && !m_artworkResponse && m_artworkPng.isEmpty()) {
                m_artworkUrl.clear();
                updateArtwork(url);
            }
        });
    connect(&m_session, &PlatformLocalMediaSession::pauseRequested, this, [this](bool paused) {
        if (acceptMediaKey(paused ? Qt::Key_MediaPause : Qt::Key_MediaPlay))
            setPaused(paused);
    });
    connect(&m_session, &PlatformLocalMediaSession::stopRequested, this, [this] {
        if (acceptMediaKey(Qt::Key_MediaStop))
            m_hooks.stopPlayback();
    });
    connect(&m_session, &PlatformLocalMediaSession::nextRequested, this, [this] { m_hooks.playNext(); });
    connect(&m_session, &PlatformLocalMediaSession::previousRequested, this, [this] { m_hooks.playPrevious(); });
    connect(&m_session, &PlatformLocalMediaSession::seekRequested, this, [this](qint64 positionMs) {
        if (m_player.sessionActive() && m_player.seekable())
            m_player.seek(static_cast<double>(positionMs) / 1000.0);
    });
    connect(&m_session, &PlatformLocalMediaSession::rateRequested, this, [this](double rate) {
        if (m_player.sessionActive())
            m_player.setPlaybackSpeed(rate);
    });
    m_updateTimer.setSingleShot(true);
    connect(&m_updateTimer, &QTimer::timeout, this, &LocalPlaybackMediaSession::update);
    // Coalesce the player, queue, and transition signals. At EOF the player
    // clears first, then the app decides whether the queue is continuing.
    connect(&m_player, &PlayerController::sessionActiveChanged, this, &LocalPlaybackMediaSession::scheduleUpdate);
    connect(&m_player, &PlayerController::playbackStateChanged, this, &LocalPlaybackMediaSession::scheduleUpdate);
    connect(&m_player, &PlayerController::positionChanged, this, &LocalPlaybackMediaSession::scheduleUpdate);
    connect(
        &m_player, &PlayerController::effectivePlaybackSpeedChanged, this, &LocalPlaybackMediaSession::scheduleUpdate);
    connect(&m_player, &PlayerController::localPlaylistChanged, this, &LocalPlaybackMediaSession::scheduleUpdate);
    connect(&m_player, &PlayerController::stopRequested, this, &LocalPlaybackMediaSession::clear);
    connect(&m_queue, &PlayQueueController::queueChanged, this, &LocalPlaybackMediaSession::scheduleUpdate);
    connect(&hooks, &ApplicationHooks::playbackTransitionChanged, this, &LocalPlaybackMediaSession::scheduleUpdate);
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] {
        m_stopping = true;
        clear();
    });
    update();
}

LocalPlaybackMediaSession::~LocalPlaybackMediaSession()
{
    clear();
}

void LocalPlaybackMediaSession::scheduleUpdate()
{
    if (!m_stopping && !m_updateTimer.isActive())
        m_updateTimer.start(0);
}

void LocalPlaybackMediaSession::update()
{
    const bool active = m_player.sessionActive();
    const MovieItem item = m_queue.currentItem();
    const bool continuing = m_session.active() && m_hooks.playbackTransition() && !item.id.isEmpty();
    if (!active && !continuing) {
        clear();
        return;
    }
    if (active && m_transitionPaused) {
        const bool paused = *m_transitionPaused;
        m_transitionPaused.reset();
        m_player.setPaused(paused);
    }

    LocalMediaSessionState state;
    state.trackId = active ? m_player.playbackItemId() : item.id;
    state.metadata.kind
        = (active ? m_player.mediaKind() == QLatin1String("audio") : item.itemType == QLatin1String("Audio"))
        ? LocalMediaKind::Audio
        : LocalMediaKind::Video;
    state.metadata.title = active ? m_player.title() : item.title;
    const bool itemMatches = !state.trackId.isEmpty() && state.trackId == item.id;
    if (itemMatches) {
        state.metadata.artist = item.albumArtist;
        state.metadata.album = item.album;
        if (state.metadata.kind == LocalMediaKind::Video)
            state.metadata.album = item.seriesName;
    }
    updateArtwork(itemMatches && m_hooks.artwork ? m_hooks.artwork->itemUrl(item, false, 512) : QString());
    state.metadata.artworkPng = m_artworkPng;

    const bool seeking = active && m_player.seeking();
    const bool paused = active ? m_player.paused() : m_transitionPaused.value_or(m_wasPaused);
    const bool changing = !active || !m_player.fileLoaded() || m_player.buffering() || seeking;
    state.status = paused ? LocalMediaStatus::Paused
        : changing        ? LocalMediaStatus::Changing
                          : LocalMediaStatus::Playing;
    state.durationMs = active ? milliseconds(m_player.durationSeconds()) : 0;
    state.positionMs = active ? milliseconds(m_player.estimatedPositionSeconds()) : 0;
    state.rate = m_player.effectivePlaybackSpeed();
    state.canSeek = active && m_player.fileLoaded() && m_player.seekable();
    state.canChangeRate = active;
    state.canGoNext = m_queue.canGoNext();
    state.canGoPrevious = m_queue.canGoPrevious();
    if (m_player.localPlaylist()) {
        state.canGoNext = false;
        state.canGoPrevious = false;
        const auto entries = m_player.localPlaylistEntries();
        for (qsizetype index = 0; index < entries.size(); ++index) {
            if (entries.at(index).toMap().value(QStringLiteral("current")).toBool()) {
                state.canGoNext = index + 1 < entries.size();
                state.canGoPrevious = index > 0;
                break;
            }
        }
    }
    const bool seekChanged = seeking != m_wasSeeking;
    m_wasSeeking = seeking;
    m_wasPaused = paused;
    m_session.update(std::move(state), seekChanged);
}

void LocalPlaybackMediaSession::setPaused(bool paused)
{
    if (m_player.sessionActive())
        m_player.setPaused(paused);
    else if (m_hooks.playbackTransition())
        m_transitionPaused = paused;
    scheduleUpdate();
}

void LocalPlaybackMediaSession::clear()
{
    m_updateTimer.stop();
    m_session.clear();
    m_wasSeeking = false;
    m_wasPaused = false;
    m_transitionPaused.reset();
    updateArtwork({});
}

void LocalPlaybackMediaSession::updateArtwork(const QString& url)
{
    if (url == m_artworkUrl)
        return;
    m_artworkUrl = url;
    m_artworkPng.clear();
    if (m_artworkResponse) {
        m_artworkResponse->cancel();
        m_artworkResponse->deleteLater();
        m_artworkResponse = nullptr;
    }
    if (url.isEmpty())
        return;
    auto *response
        = m_hooks.artwork->requestImageResponse(QString::fromLatin1(QUrl::toPercentEncoding(url)), QSize(512, 512));
    m_artworkResponse = response;
    connect(response, &QQuickImageResponse::finished, this, [this, response = QPointer(response)] {
        if (!response || m_artworkResponse != response || !m_session.active())
            return;
        response->deleteLater();
        m_artworkResponse = nullptr;
        const std::unique_ptr<QQuickTextureFactory> texture(response->textureFactory());
        if (!texture || !response->errorString().isEmpty())
            return;
        QByteArray encoded;
        QBuffer buffer(&encoded);
        buffer.open(QIODevice::WriteOnly);
        if (texture->image().save(&buffer, "PNG")) {
            m_artworkPng = std::move(encoded);
            scheduleUpdate();
        }
    });
}

} // namespace Spool
