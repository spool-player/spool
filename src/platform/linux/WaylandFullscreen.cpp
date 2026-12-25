#include "platform/linux/WaylandFullscreen.h"

#include <QScreen>
#include <QWindow>

#include <qpa/qplatformwindow_p.h>

#include <wayland-client-core.h>

struct xdg_toplevel;

namespace Spool {

namespace {
    // Request numbers from the stable xdg-shell protocol.
    constexpr uint32_t kSetFullscreen = 11;
    constexpr uint32_t kUnsetFullscreen = 12;
} // namespace

void requestWaylandFullscreen(QWindow *window, bool fullscreen)
{
    const auto *native = window->nativeInterface<QNativeInterface::Private::QWaylandWindow>();
    auto *toplevel = native ? reinterpret_cast<wl_proxy *>(native->surfaceRole<xdg_toplevel>()) : nullptr;
    if (!toplevel)
        return;
    if (!fullscreen) {
        wl_proxy_marshal(toplevel, kUnsetFullscreen);
        return;
    }
    const auto *screen
        = window->screen() ? window->screen()->nativeInterface<QNativeInterface::QWaylandScreen>() : nullptr;
    wl_proxy_marshal(toplevel, kSetFullscreen, screen ? screen->output() : nullptr);
}

} // namespace Spool
