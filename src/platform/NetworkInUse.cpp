#include "NetworkInUse.h"

#include <QDebug>

#ifdef Q_OS_ANDROID
#include <QGuiApplication>
#include <QJniObject>
#include <QPointer>
#include <QtCore/qnativeinterface.h>
#endif

namespace Spool {

#ifdef Q_OS_ANDROID
namespace {
    // Both belong to the GUI thread.
    QPointer<QObject> watcher;
    std::function<void(bool)> networkChanged;
}

void watchNetworkInUse(QObject *context, std::function<void(bool metered)> changed)
{
    watcher = context;
    networkChanged = std::move(changed);
    const auto watch = [] {
        const QJniObject activity = QNativeInterface::QAndroidApplication::context();
        networkChanged(QJniObject::callStaticMethod<jboolean>(
            "com/sachk/spool/NetworkInUse", "watch", "(Landroid/content/Context;)Z", activity.object<jobject>()));
    };
    QObject::connect(qGuiApp, &QGuiApplication::applicationStateChanged, context, [watch](Qt::ApplicationState state) {
        if (state == Qt::ApplicationActive)
            watch();
    });
    watch();
}
#elif defined(Q_OS_DARWIN)
void watchApplePath(QObject *context, std::function<void(bool)> changed);

void watchNetworkInUse(QObject *context, std::function<void(bool metered)> changed)
{
    // The monitor's first answer is asynchronous. Hold restored transfers
    // until we know that the current network is affordable.
    watchApplePath(context, changed);
    changed(true);
}
#else
void watchNetworkInUse(QObject *context, std::function<void(bool metered)> changed)
{
    constexpr bool phone = false;
    if (!QNetworkInformation::loadDefaultBackend()) {
        qWarning() << "downloads: cannot follow the network";
        changed(mayCostData(QNetworkInformation::TransportMedium::Unknown, false, phone));
        return;
    }
    const auto *network = QNetworkInformation::instance();
    const auto update = [network, changed = std::move(changed)] {
        changed(mayCostData(network->transportMedium(), network->isMetered(), phone));
    };
    QObject::connect(network, &QNetworkInformation::transportMediumChanged, context, update);
    QObject::connect(network, &QNetworkInformation::isMeteredChanged, context, update);
    QObject::connect(network, &QNetworkInformation::reachabilityChanged, context, update);
    update();
}
#endif

} // namespace Spool

#ifdef Q_OS_ANDROID
extern "C" JNIEXPORT void JNICALL Java_com_sachk_spool_NetworkInUse_nativeChanged(JNIEnv *, jclass, jboolean metered)
{
    if (auto *app = QCoreApplication::instance())
        QMetaObject::invokeMethod(
            app,
            [metered] {
                if (Spool::watcher)
                    Spool::networkChanged(metered);
            },
            Qt::QueuedConnection);
}
#endif
