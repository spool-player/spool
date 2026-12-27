#pragma once

#include "player/PlayerController.h"

#include <QGuiApplication>

namespace Spool {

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
