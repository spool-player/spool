#include "platform/ScreenSaverInhibitor.h"

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusPendingCallWatcher>
#include <QDBusReply>
#include <QDBusServiceWatcher>
#include <QDBusVariant>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QPointer>
#include <QWindow>
#include <qpa/qplatformwindow_p.h>

#include "protocol/idle-inhibit-unstable-v1-client-protocol.h"
#include <X11/extensions/scrnsaver.h>
#include <wayland-client.h>

namespace Spool {
namespace {

    zwp_idle_inhibitor_v1 *inhibitWayland(wl_display *display, wl_surface *surface)
    {
        // Keep registry discovery off Qt's event queue. No other application
        // callbacks should run in the middle of a playback state change.
        auto *queue = wl_display_create_queue(display);
        if (!queue)
            return nullptr;
        auto *wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
        if (!wrapper) {
            wl_event_queue_destroy(queue);
            return nullptr;
        }
        wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), queue);
        auto *registry = wl_display_get_registry(wrapper);
        wl_proxy_wrapper_destroy(wrapper);
        if (!registry) {
            wl_event_queue_destroy(queue);
            return nullptr;
        }
        static const wl_registry_listener listener {
            [](void *data, wl_registry *registry, uint32_t id, const char *name, uint32_t) {
                if (strcmp(name, zwp_idle_inhibit_manager_v1_interface.name) == 0)
                    *static_cast<zwp_idle_inhibit_manager_v1 **>(data) = static_cast<zwp_idle_inhibit_manager_v1 *>(
                        wl_registry_bind(registry, id, &zwp_idle_inhibit_manager_v1_interface, 1));
            },
            [](void *, wl_registry *, uint32_t) {}
        };
        zwp_idle_inhibit_manager_v1 *manager = nullptr;
        wl_registry_add_listener(registry, &listener, &manager);
        wl_display_roundtrip_queue(display, queue);
        wl_registry_destroy(registry);
        zwp_idle_inhibitor_v1 *inhibitor = nullptr;
        if (manager) {
            inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(manager, surface);
            if (inhibitor)
                wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(inhibitor), nullptr);
            zwp_idle_inhibit_manager_v1_destroy(manager);
        }
        wl_event_queue_destroy(queue);
        return inhibitor;
    }

    class LinuxScreenSaverBackend final : public ScreenSaverBackend {
    public:
        bool acquire() override
        {
            QDBusInterface screenSaver(QStringLiteral("org.freedesktop.ScreenSaver"), QStringLiteral("/ScreenSaver"),
                QStringLiteral("org.freedesktop.ScreenSaver"), QDBusConnection::sessionBus());
            const QDBusReply<quint32> reply = screenSaver.call(
                QStringLiteral("Inhibit"), QStringLiteral("Spool"), QStringLiteral("Media playback is active"));
            if (!reply.isValid()) {
                if (auto *wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>()) {
                    for (auto *window : QGuiApplication::topLevelWindows()) {
                        if (!window->isVisible() || window->type() != Qt::Window)
                            continue;
                        auto *native = window->nativeInterface<QNativeInterface::Private::QWaylandWindow>();
                        if (native && native->surface()) {
                            m_idle = inhibitWayland(wayland->display(), native->surface());
                            return m_idle != nullptr;
                        }
                    }
                }
                if (auto *x11 = qGuiApp->nativeInterface<QNativeInterface::QX11Application>()) {
                    int major = 0, minor = 0;
                    if (XScreenSaverQueryVersion(x11->display(), &major, &minor)
                        && (major > 1 || (major == 1 && minor >= 1))) {
                        m_display = x11->display();
                        XScreenSaverSuspend(m_display, True);
                        return true;
                    }
                }
                qWarning() << "screensaver: freedesktop inhibit failed" << reply.error().message();
                return false;
            }
            m_cookie = reply.value();
            return true;
        }

        bool release() override
        {
            if (m_idle) {
                zwp_idle_inhibitor_v1_destroy(m_idle);
                m_idle = nullptr;
            }
            if (m_display) {
                XScreenSaverSuspend(m_display, False);
                m_display = nullptr;
            }
            if (m_cookie == 0)
                return true;
            QDBusInterface screenSaver(QStringLiteral("org.freedesktop.ScreenSaver"), QStringLiteral("/ScreenSaver"),
                QStringLiteral("org.freedesktop.ScreenSaver"), QDBusConnection::sessionBus());
            screenSaver.call(QStringLiteral("UnInhibit"), m_cookie);
            m_cookie = 0;
            return true;
        }

    private:
        zwp_idle_inhibitor_v1 *m_idle = nullptr;
        Display *m_display = nullptr;
        quint32 m_cookie = 0;
    };

} // namespace

std::unique_ptr<ScreenSaverBackend> createPlatformScreenSaverBackend()
{
    return std::make_unique<LinuxScreenSaverBackend>();
}

PowerSupply powerSupply()
{
    const QDir supplies(QStringLiteral("/sys/class/power_supply"));
    if (!supplies.isReadable())
        return PowerSupply::Unknown;
    bool battery = false;
    for (const auto& name : supplies.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QDir device(supplies.filePath(name));
        const auto read = [&](const QString& field) {
            QFile file(device.filePath(field));
            return file.open(QIODevice::ReadOnly) ? file.readLine().trimmed() : QByteArray {};
        };
        if (read(QStringLiteral("scope")) == "Device")
            continue;
        const auto type = read(QStringLiteral("type"));
        if (type.isEmpty())
            return PowerSupply::Unknown;
        if (type == "Battery" || type == "UPS") {
            if (read(QStringLiteral("present")) != "0")
                battery = true;
        } else if (read(QStringLiteral("online")) == "1") {
            return PowerSupply::Mains;
        }
    }
    return battery ? PowerSupply::Unknown : PowerSupply::NoBattery;
}

namespace {
    template <typename Done> void call(QDBusMessage request, Done done)
    {
        request.setAutoStartService(false);
        auto *watcher = new QDBusPendingCallWatcher(
            QDBusConnection::sessionBus().asyncCall(request), QCoreApplication::instance());
        QObject::connect(watcher, &QDBusPendingCallWatcher::finished, watcher, [watcher, done] {
            watcher->deleteLater();
            const auto reply = watcher->reply();
            if (reply.type() == QDBusMessage::ReplyMessage && reply.arguments().size() == 1)
                done(reply.arguments().first());
        });
    }

    QDBusMessage ownerOf(const QString& service)
    {
        auto request = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("/org/freedesktop/DBus"), QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("GetNameOwner"));
        request << service;
        return request;
    }

    class SleepLease final : public QDBusServiceWatcher {
    public:
        void watch(bool gnome)
        {
            const auto service = gnome ? QStringLiteral("org.gnome.SessionManager")
                                       : QStringLiteral("org.freedesktop.PowerManagement.Inhibit");
            setConnection(QDBusConnection::sessionBus());
            setWatchMode(WatchForOwnerChange);
            addWatchedService(service);
            const QPointer<SleepLease> lease(this);
            const auto acquire = [lease, service, gnome](const QString& owner) {
                if (!lease)
                    return;
                // An owner change retires both a cookie and any outstanding request.
                QObject::disconnect(lease->release);
                const auto revision = ++lease->generation;
                if (owner.isEmpty())
                    return;
                const auto path = gnome ? QStringLiteral("/org/gnome/SessionManager")
                                        : QStringLiteral("/org/freedesktop/PowerManagement/Inhibit");
                auto request = QDBusMessage::createMethodCall(owner, path, service, QStringLiteral("Inhibit"));
                request << QStringLiteral("Spool");
                if (gnome)
                    request << 0u;
                request << QCoreApplication::translate("Downloads", "Downloading media");
                if (gnome)
                    request << 4u; // Suspend only. Idle is a separate flag.
                call(request, [=](const QVariant& cookie) {
                    if (lease && lease->generation != revision)
                        return;
                    // Address the unique owner even if the name changes before
                    // the bus delivers its notification.
                    auto message = QDBusMessage::createMethodCall(
                        owner, path, service, gnome ? QStringLiteral("Uninhibit") : QStringLiteral("UnInhibit"));
                    message << cookie;
                    const auto send = [message] { QDBusConnection::sessionBus().send(message); };
                    if (lease)
                        lease->release = QObject::connect(lease, &QObject::destroyed, send);
                    else
                        send(); // The transfer ended before its cookie arrived.
                });
            };
            connect(this, &QDBusServiceWatcher::serviceOwnerChanged, this,
                [acquire](const QString&, const QString&, const QString& owner) { acquire(owner); });
            call(ownerOf(service), [lease, acquire](const QVariant& owner) {
                if (lease && !lease->generation)
                    acquire(owner.toString());
            });
        }

        void checkShell()
        {
            // Older session managers also block the viewer's own Suspend.
            const QPointer<SleepLease> lease(this);
            const auto shell = QStringLiteral("org.gnome.Shell");
            call(ownerOf(shell), [lease, shell](const QVariant& value) {
                static QString checked;
                static bool supported = false;
                const auto owner = value.toString();
                if (!lease || owner.isEmpty())
                    return;
                if (checked == owner) {
                    if (supported)
                        lease->watch(true);
                    return;
                }
                auto get = QDBusMessage::createMethodCall(owner, QStringLiteral("/org/gnome/Shell"),
                    QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
                get << shell << QStringLiteral("ShellVersion");
                call(get, [lease, owner](const QVariant& version) {
                    checked = owner;
                    supported = version.value<QDBusVariant>().variant().toString().section('.', 0, 0).toInt() >= 50;
                    if (supported && lease)
                        lease->watch(true);
                });
            });
        }

    private:
        quint64 generation = 0;
        QMetaObject::Connection release;
    };
}

std::unique_ptr<QObject> preventDownloadSleep()
{
    auto lease = std::make_unique<SleepLease>();
    const auto desktops = qgetenv("XDG_CURRENT_DESKTOP").toUpper().split(':');
    if (desktops.contains("GNOME"))
        lease->checkShell();
    else if (!desktops.contains("XFCE")) // Xfce also disables screen blanking.
        lease->watch(false);
    return lease;
}

} // namespace Spool
