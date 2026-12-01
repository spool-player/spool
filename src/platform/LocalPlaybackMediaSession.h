#pragma once

#include "platform/PlatformLocalMediaSession.h"

#include <QPointer>
#include <QTimer>

#include <optional>

class QQuickImageResponse;

namespace Spool {

class ApplicationHooks;
class PlayerController;
class PlayQueueController;

class LocalPlaybackMediaSession final : public QObject {
public:
    LocalPlaybackMediaSession(ApplicationHooks& hooks, std::unique_ptr<LocalMediaSessionBackend> backend);
    ~LocalPlaybackMediaSession() override;

private:
    void update();
    void scheduleUpdate();
    void clear();
    void setPaused(bool paused);
    void updateArtwork(const QString& url);

    ApplicationHooks& m_hooks;
    PlayerController& m_player;
    PlayQueueController& m_queue;
    PlatformLocalMediaSession m_session;
    QTimer m_updateTimer;
    bool m_stopping = false;
    bool m_wasSeeking = false;
    bool m_wasPaused = false;
    std::optional<bool> m_transitionPaused;
    QString m_artworkUrl;
    QByteArray m_artworkPng;
    QPointer<QQuickImageResponse> m_artworkResponse;
};

} // namespace Spool
