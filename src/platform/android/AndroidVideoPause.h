#pragma once

#include "player/PlayerController.h"

#include <QGuiApplication>

namespace Spool {

// Qt owns play intent. Android can deliver an old callback after a pause,
// a change of track or a hand-off, so each request gets a fresh token.
class AndroidVideoFocus {
public:
    enum Change { Loss = 7, Gain, TransientLoss }; // LocalMediaPlaybackService.nativeControl

    AndroidVideoFocus(PlayerController& player, std::function<void(qint64)> publish)
        : m_player(player)
        , m_publish(std::move(publish))
    {
    }

    void update(bool visible)
    {
        const bool audible = visible && m_player.sessionActive() && m_player.mediaKind() == QStringLiteral("video")
            && m_player.selectedAudioIndex() >= 0 && !m_player.muted() && m_player.volume() > 0;
        const bool interrupted = m_waiting && m_player.pausedForInterruption();
        const bool wanted = audible && (!m_player.pauseRequested() || interrupted);
        if (wanted == (m_token != 0) && m_waiting == interrupted)
            return;
        // Explicit Play during an interruption must ask for focus again.
        m_waiting = false;
        m_player.takeInterruptionResume(false, false);
        m_token = wanted ? ++m_serial : 0;
        m_publish(m_token);
    }

    void changed(qint64 token, Change change, bool visible)
    {
        update(visible);
        if (!m_token || token != m_token)
            return;
        if (change == Gain) {
            m_waiting = false;
            if (m_player.takeInterruptionResume(true, visible))
                m_player.setPaused(false);
        } else if (change == Loss) {
            // Includes unplugging headphones while a call is in progress.
            m_player.setPaused(true);
        } else if (!m_waiting) {
            m_player.pauseForInterruption();
            m_waiting = true;
        }
        update(visible);
    }

private:
    PlayerController& m_player;
    std::function<void(qint64)> m_publish;
    qint64 m_serial = 0;
    qint64 m_token = 0;
    bool m_waiting = false;
};

// Music has a background service and can keep playing with the screen off.
inline void watchAndroidVideo(PlayerController& player)
{
    const auto pause = [&player] {
        if (QGuiApplication::applicationState() <= Qt::ApplicationHidden && player.sessionActive()
            && !player.pauseRequested() && player.mediaKind() == QStringLiteral("video"))
            player.setPaused(true);
    };
    QObject::connect(qGuiApp, &QGuiApplication::applicationStateChanged, &player, pause);
    // A new session or the tracks of the next loose file can reveal a film
    // without the activity ever coming back to the front.
    QObject::connect(&player, &PlayerController::playbackStateChanged, &player, pause);
    pause();
}

} // namespace Spool
