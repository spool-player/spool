#include "platform/PlatformApplicationServices.h"

#include "AndroidLocalMediaSession.h"

#include "app/OpenRequests.h"
#include "platform/AudioRouteLookup.h"
#include "player/PlayerController.h"

#include <QDebug>
#include <QGuiApplication>
#include <QJniArray>
#include <QJniObject>
#include <QTimer>

namespace Spool {

namespace {

    // Runs on the GUI thread; what arrives before start() waits in Java.
    std::function<void()> openRequested;

    QList<QUrl> takeOpenRequests()
    {
        const auto requests = QJniObject::callStaticMethod<jobjectArray>(
            "com/sachk/spool/SpoolActivity", "takeOpenRequests", "()[Ljava/lang/String;");
        const QJniArray<QString> data(requests);
        const QString package = QJniObject(QNativeInterface::QAndroidApplication::context())
                                    .callObjectMethod<jstring>("getPackageName")
                                    .toString();
        QList<QUrl> urls;
        for (qsizetype index = 0; requests.isValid() && index + 3 < data.size(); index += 4) {
            const bool shared = data.at(index) == QLatin1String("android.intent.action.SEND");
            urls.append(openableAddress(
                { shared, data.at(index + 1), data.at(index + 2), !data.at(index + 3).isEmpty() }, package));
            // The shell reports an empty address and leaves what is playing alone.
            if (urls.constLast().isEmpty())
                qInfo() << "app: refused to open what another app sent";
        }
        return urls;
    }

} // namespace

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

    static QStringList lookupAudioRoute()
    {
        const QJniObject context = QNativeInterface::QAndroidApplication::context();
        const auto route = QJniObject::callStaticMethod<jobjectArray>("com/sachk/spool/SpoolActivity",
            "mediaAudioRoute", "(Landroid/content/Context;)[Ljava/lang/String;", context.object<jobject>());
        const QJniArray<QString> data(route);
        if (!route.isValid() || data.size() != 3)
            return {};
        return { data.at(0), data.at(1), data.at(2) };
    }

    AudioRouteLookup audioRoute { lookupAudioRoute, [this](const QStringList& data) {
                                     if (!data.isEmpty()) {
                                         const auto name = data.at(1);
                                         const auto id = QStringLiteral("android/") + data.at(0) + u'/' + name;
                                         player->setPlatformAudioRoute(id, name, false, { { id, data.at(2) } });
                                     } else {
                                         player->setPlatformAudioRoute({}, {});
                                     }
                                 } };
};

PlatformApplicationServices::PlatformApplicationServices(
    QGuiApplication&, NativeAppWindow&, ApplicationHooks& hooks, RouterController&)
    : m_platform(std::make_unique<PlatformData>(hooks))
{
}

PlatformApplicationServices::~PlatformApplicationServices()
{
    openRequested = {};
}

void PlatformApplicationServices::start()
{
    PlatformData *platform = m_platform.get();
    openRequested = [platform] { platform->hooks->openUrls(takeOpenRequests()); };
    openRequested();
    platform->audioRouteTimer.setInterval(500);
    QObject::connect(
        &platform->audioRouteTimer, &QTimer::timeout, platform->player, [platform] { platform->audioRoute.request(); });
    QObject::connect(platform->player, &PlayerController::sessionActiveChanged, &platform->audioRouteTimer, [platform] {
        platform->audioRoute.request();
        if (platform->player->sessionActive())
            platform->audioRouteTimer.start();
        else
            platform->audioRouteTimer.stop();
    });
    platform->audioRoute.request();
    QObject::connect(qGuiApp, &QGuiApplication::applicationStateChanged, &platform->audioRouteTimer,
        [platform](Qt::ApplicationState state) {
            if (!platform->player)
                return;
            if (state == Qt::ApplicationActive) {
                platform->audioRoute.request();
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

extern "C" JNIEXPORT void JNICALL Java_com_sachk_spool_SpoolActivity_nativeOpenRequested(JNIEnv *, jclass)
{
    if (qGuiApp)
        QMetaObject::invokeMethod(
            qGuiApp,
            [] {
                if (Spool::openRequested)
                    Spool::openRequested();
            },
            Qt::QueuedConnection);
}
