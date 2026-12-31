#include "NetworkInUse.h"

#include <QDebug>
#include <QNetworkInterface>
#include <QTimer>

#include <algorithm>
#include <memory>
#include <utility>

#ifdef Q_OS_ANDROID
#include <QGuiApplication>
#include <QJniObject>
#include <QPointer>
#include <QtCore/qnativeinterface.h>
#endif

namespace Spool {

bool hasAddress()
{
    return std::ranges::any_of(QNetworkInterface::allInterfaces(), [](const QNetworkInterface& link) {
        const auto flags = link.flags();
        return flags.testFlags(QNetworkInterface::IsUp | QNetworkInterface::IsRunning)
            && !flags.testFlag(QNetworkInterface::IsLoopBack)
            && std::ranges::any_of(link.addressEntries(), [](const QNetworkAddressEntry& entry) {
                   // Every link gives itself an IPv6 address like this, connected or not.
                   return entry.ip().protocol() == QAbstractSocket::IPv4Protocol || !entry.ip().isLinkLocal();
               });
    });
}

NetworkChanged confirmLoss(QObject *context, NetworkChanged changed, std::function<bool()> addressed)
{
    struct Told {
        bool metered = false;
        bool connected = true;
    };
    const auto told = std::make_shared<Told>();
    auto *again = new QTimer(context);
    again->setInterval(5000);
    QObject::connect(again, &QTimer::timeout, context, [told, changed, addressed] {
        if (const bool connected = addressed(); std::exchange(told->connected, connected) != connected)
            changed(told->metered, connected);
    });
    return [told, again, changed, addressed](bool metered, bool connected) {
        if (connected) {
            again->stop();
        } else {
            connected = addressed();
            again->start();
        }
        *told = { metered, connected };
        changed(metered, connected);
    };
}

#ifdef Q_OS_ANDROID
namespace {
    // Both belong to the GUI thread.
    QPointer<QObject> watcher;
    NetworkChanged networkChanged;
}

void watchNetworkInUse(QObject *context, NetworkChanged changed)
{
    // What the network costs comes from the system's own watcher below. Qt
    // says what kind it is, so that a speed from mobile data is not taken
    // for the Wi-Fi's.
    QNetworkInformation::loadDefaultBackend();
    watcher = context;
    networkChanged = confirmLoss(context, std::move(changed));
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
    // Qt says what kind of network it is, the path watcher what it costs.
    QNetworkInformation::loadDefaultBackend();
    watchApplePath(context, confirmLoss(context, std::move(changed)));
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
    const auto update = [network, changed = confirmLoss(context, std::move(changed))] {
        changed(mayCostData(network->transportMedium(), network->isMetered(), phone),
            linkAvailable(network->reachability()));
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
