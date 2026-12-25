#include "platform/linux/WaylandFullscreen.h"

#include <QGuiApplication>
#include <QPointer>
#include <QScreen>
#include <QWindow>

#include <qpa/qplatformwindow_p.h>
#include <qpa/qwindowsysteminterface.h>

#include <wayland-client.h>

struct xdg_toplevel;

namespace Spool {

namespace {
    // Request numbers from the stable xdg-shell protocol.
    constexpr uint32_t kSetFullscreen = 11;
    constexpr uint32_t kUnsetFullscreen = 12;

    struct OpenRequest {
        QPointer<QWindow> window;
        std::function<void()> answered;
        int roundTrips = 2;
    };

    void waitForAnswer(OpenRequest *request)
    {
        static const wl_callback_listener listener { [](void *data, wl_callback *callback, uint32_t) {
            wl_callback_destroy(callback);
            auto *request = static_cast<OpenRequest *>(data);
            // Compositors may send the new state just after the batch that
            // held the request, so it is surely here with the second reply.
            if (--request->roundTrips > 0) {
                waitForAnswer(request);
                return;
            }
            // Qt has queued that state, but not applied it yet.
            if (request->window)
                QMetaObject::invokeMethod(
                    request->window,
                    [answered = std::move(request->answered)] {
                        QWindowSystemInterface::flushWindowSystemEvents(QEventLoop::ExcludeUserInputEvents);
                        answered();
                    },
                    Qt::QueuedConnection);
            delete request;
        } };
        auto *display = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>()->display();
        wl_callback_add_listener(wl_display_sync(display), &listener, request);
    }
} // namespace

bool requestWaylandFullscreen(QWindow *window, bool fullscreen, std::function<void()> answered)
{
    const auto *native = window->nativeInterface<QNativeInterface::Private::QWaylandWindow>();
    auto *toplevel = native ? reinterpret_cast<wl_proxy *>(native->surfaceRole<xdg_toplevel>()) : nullptr;
    if (!toplevel)
        return false;
    if (fullscreen) {
        const auto *screen
            = window->screen() ? window->screen()->nativeInterface<QNativeInterface::QWaylandScreen>() : nullptr;
        wl_proxy_marshal(toplevel, kSetFullscreen, screen ? screen->output() : nullptr);
    } else {
        wl_proxy_marshal(toplevel, kUnsetFullscreen);
    }
    waitForAnswer(new OpenRequest { window, std::move(answered) });
    return true;
}

} // namespace Spool
