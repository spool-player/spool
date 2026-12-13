#include "platform/PlatformApplicationServices.h"

#include "AndroidLocalMediaSession.h"

#include "player/PlayerController.h"

#include <QGuiApplication>
#include <QJniArray>
#include <QJniObject>
#include <QTimer>

namespace Spool {

struct PlatformApplicationServices::PlatformData {
    explicit PlatformData(ApplicationHooks& applicationHooks)
        : hooks(&applicationHooks)
        , player(applicationHooks.player)
        , mediaSession(applicationHooks)
    {
    }

    ApplicationHooks *hooks = nullptr;
    PlayerController *player = nullptr;
    AndroidLocalMediaSession mediaSession;
    QTimer audioRouteTimer;

    void refreshAudioRoute()
    {
        const QJniObject context = QNativeInterface::QAndroidApplication::context();
        const auto route = QJniObject::callStaticMethod<jobjectArray>("com/sachk/spool/SpoolActivity",
            "mediaAudioRoute", "(Landroid/content/Context;)[Ljava/lang/String;", context.object<jobject>());
        const QJniArray<QString> data(route);
        if (route.isValid() && data.size() == 3) {
            const auto name = data.at(1);
            const auto id = QStringLiteral("android/") + data.at(0) + u'/' + name;
            player->setPlatformAudioRoute(id, name, false, { { id, data.at(2) } });
        } else {
            player->setPlatformAudioRoute({}, {});
        }
    }
};

PlatformApplicationServices::PlatformApplicationServices(
    QGuiApplication&, NativeAppWindow&, ApplicationHooks& hooks, RouterController&)
    : m_platform(std::make_unique<PlatformData>(hooks))
{
}

PlatformApplicationServices::~PlatformApplicationServices() = default;

void PlatformApplicationServices::start()
{
    PlatformData *platform = m_platform.get();
    platform->audioRouteTimer.setInterval(500);
    QObject::connect(
        &platform->audioRouteTimer, &QTimer::timeout, platform->player, [platform] { platform->refreshAudioRoute(); });
    QObject::connect(platform->player, &PlayerController::sessionActiveChanged, &platform->audioRouteTimer, [platform] {
        platform->refreshAudioRoute();
        if (platform->player->sessionActive())
            platform->audioRouteTimer.start();
        else
            platform->audioRouteTimer.stop();
    });
    platform->refreshAudioRoute();
    QObject::connect(
        qGuiApp, &QGuiApplication::applicationStateChanged, qGuiApp, [platform](Qt::ApplicationState state) {
            if (!platform->player)
                return;
            if (state == Qt::ApplicationActive) {
                platform->refreshAudioRoute();
                platform->player->resyncForForeground();
            } else if (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden) {
                // Audio is protected by LocalMediaPlaybackService and must survive a
                // hidden Activity. Future Android picture-in-picture overlay miniplayer
                // support belongs here for video, without changing music's service owner.
                if (platform->player->sessionActive() && !platform->player->paused()
                    && platform->player->mediaKind() != QStringLiteral("audio"))
                    platform->player->setPaused(true);
            }
        });

    QObject::connect(
        platform->hooks, &ApplicationHooks::diagnosticsReportSaved, qGuiApp, [platform](const QString& reportPath) {
            const QJniObject context = QNativeInterface::QAndroidApplication::context();
            const QJniObject path = QJniObject::fromString(reportPath);
            const jboolean opened = QJniObject::callStaticMethod<jboolean>("com/sachk/spool/AndroidUpdateBridge",
                "shareDiagnostics", "(Landroid/content/Context;Ljava/lang/String;)Z", context.object<jobject>(),
                path.object<jstring>());
            if (!opened)
                emit platform->hooks->toastRequested(QStringLiteral("Could not open Android’s share menu."));
        });
}

} // namespace Spool
