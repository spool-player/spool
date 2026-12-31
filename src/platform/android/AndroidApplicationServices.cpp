#include "platform/PlatformApplicationServices.h"

#include "AndroidLocalMediaSession.h"
#include "AndroidVideoPause.h"

#include "app/DownloadManager.h"
#include "app/OpenRequests.h"
#include "app/RouterController.h"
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
    QPointer<DownloadManager> downloads;

    void updateDownloads()
    {
        const QJniObject activity = QNativeInterface::QAndroidApplication::context();
        if (!downloads || !activity.isValid())
            return;
        int waiting = 0;
        const auto transfer = downloads->activeTransfer(&waiting);
        const auto title = QJniObject::fromString(transfer ? transfer->title : QString());
        QJniObject::callStaticMethod<void>("com/sachk/spool/DownloadService", "update",
            "(Landroid/content/Context;Ljava/lang/String;JJIZ)V", activity.object<jobject>(),
            transfer ? title.object<jstring>() : nullptr, jlong(transfer ? transfer->received : 0),
            jlong(transfer ? transfer->total : 0), jint(transfer ? transfer->waiting : waiting),
            jboolean(qGuiApp->applicationState() == Qt::ApplicationActive));
    }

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
            if (data.at(index) == QLatin1String("com.sachk.spool.DOWNLOADS")) {
                downloads->open();
                continue;
            }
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
    QGuiApplication&, NativeAppWindow&, ApplicationHooks& hooks, RouterController& router)
    : m_platform(std::make_unique<PlatformData>(hooks))
{
    // Before the shell asks which page is first.
    if (QJniObject::callStaticMethod<jboolean>("com/sachk/spool/SpoolActivity", "broughtBack", "()Z"))
        router.beginSession(true);
}

PlatformApplicationServices::~PlatformApplicationServices()
{
    openRequested = {};
    downloads.clear();
}

void PlatformApplicationServices::start()
{
    PlatformData *platform = m_platform.get();
    downloads = platform->hooks->downloads;
    // Read the queue after a completion has had a chance to start the next transfer.
    QObject::connect(downloads, &DownloadManager::changed, platform->hooks, updateDownloads, Qt::QueuedConnection);
    QObject::connect(qGuiApp, &QGuiApplication::applicationStateChanged, platform->hooks, updateDownloads);
    updateDownloads();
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
    watchAndroidVideo(*platform->player);
    QObject::connect(qGuiApp, &QGuiApplication::applicationStateChanged, &platform->audioRouteTimer,
        [platform](Qt::ApplicationState state) {
            if (!platform->player)
                return;
            if (state == Qt::ApplicationActive) {
                platform->audioRoute.request();
                platform->player->resyncForForeground();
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

extern "C" JNIEXPORT void JNICALL Java_com_sachk_spool_DownloadService_pauseAll(JNIEnv *, jclass)
{
    if (qGuiApp)
        QMetaObject::invokeMethod(
            qGuiApp,
            [] {
                if (Spool::downloads)
                    Spool::downloads->pauseAll();
            },
            Qt::QueuedConnection);
}
