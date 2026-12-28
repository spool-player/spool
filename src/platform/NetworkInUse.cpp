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
    NetworkChanged networkChanged;
}

void watchNetworkInUse(QObject *context, NetworkChanged changed)
{
    watcher = context;
    networkChanged = std::move(changed);
    const auto watch = [] {
        const QJniObject activity = QNativeInterface::QAndroidApplication::context();
        QJniObject::callStaticMethod<void>(
            "com/sachk/spool/NetworkInUse", "watch", "(Landroid/content/Context;)V", activity.object<jobject>());
    };
    QObject::connect(qGuiApp, &QGuiApplication::applicationStateChanged, context, [watch](Qt::ApplicationState state) {
        if (state == Qt::ApplicationActive)
            watch();
    });
    watch();
}
#elif defined(Q_OS_DARWIN)
void watchApplePath(QObject *context, NetworkChanged changed);

void watchNetworkInUse(QObject *context, NetworkChanged changed)
{
    watchApplePath(context, std::move(changed));
}
#elif defined(SPOOL_WEBOS)
void watchNetworkInUse(QObject *, NetworkChanged changed)
{
    changed(false, true);
}
#else
void watchNetworkInUse(QObject *context, NetworkChanged changed)
{
    constexpr bool phone = false;
    if (!QNetworkInformation::loadDefaultBackend()) {
        qWarning() << "downloads: cannot follow the network";
        changed(false, true);
        return;
    }
    const auto *network = QNetworkInformation::instance();
    // Qt's GLib backend also maps local-only connectivity to Disconnected.
    const bool known = network->supports(QNetworkInformation::Feature::Reachability)
        && (network->backendName() == QStringLiteral("networkmanager")
            || network->backendName() == QStringLiteral("networklistmanager"));
    const auto update = [network, known, changed = std::move(changed)] {
        changed(mayCostData(network->transportMedium(), network->isMetered(), phone),
            !known || linkAvailable(network->reachability()));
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
    JNIEnv *, jclass, jboolean metered, jboolean connected)
{
    if (auto *app = QCoreApplication::instance())
        QMetaObject::invokeMethod(
            app,
            [metered, connected] {
                if (Spool::watcher)
                    Spool::networkChanged(metered, connected);
            },
            Qt::AutoConnection);
}
#endif
