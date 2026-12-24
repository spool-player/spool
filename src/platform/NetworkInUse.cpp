#include "NetworkInUse.h"

#ifdef Q_OS_ANDROID
#include <QCoreApplication>
#include <QJniObject>
#include <QPointer>
#include <QtCore/qnativeinterface.h>
#else
#include <QNetworkInformation>
#endif

namespace Spool {

#ifdef Q_OS_ANDROID
namespace {
    // Both belong to the GUI thread.
    QPointer<QObject> watcher;
    std::function<void(bool)> networkChanged;
}

void watchNetworkInUse(QObject *context, std::function<void(bool onMobileData)> changed)
{
    watcher = context;
    networkChanged = std::move(changed);
    const QJniObject activity = QNativeInterface::QAndroidApplication::context();
    networkChanged(QJniObject::callStaticMethod<jboolean>(
        "com/sachk/spool/NetworkInUse", "watch", "(Landroid/content/Context;)Z", activity.object<jobject>()));
}
#else
void watchNetworkInUse(QObject *context, std::function<void(bool onMobileData)> changed)
{
    if (!QNetworkInformation::loadDefaultBackend())
        return;
    const auto *network = QNetworkInformation::instance();
    const auto update = [network, changed = std::move(changed)] {
        using Medium = QNetworkInformation::TransportMedium;
        const auto medium = network->transportMedium();
        // Behind a VPN only the price of the connection is known.
        changed(medium == Medium::Cellular || (medium == Medium::Unknown && network->isMetered()));
    };
    QObject::connect(network, &QNetworkInformation::transportMediumChanged, context, update);
    QObject::connect(network, &QNetworkInformation::isMeteredChanged, context, update);
    QObject::connect(network, &QNetworkInformation::reachabilityChanged, context, update);
    update();
}
#endif

} // namespace Spool

#ifdef Q_OS_ANDROID
extern "C" JNIEXPORT void JNICALL Java_com_sachk_spool_NetworkInUse_nativeChanged(
    JNIEnv *, jclass, jboolean onMobileData)
{
    if (auto *app = QCoreApplication::instance())
        QMetaObject::invokeMethod(
            app,
            [onMobileData] {
                if (Spool::watcher)
                    Spool::networkChanged(onMobileData);
            },
            Qt::QueuedConnection);
}
#endif
