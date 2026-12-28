#include "../NetworkInUse.h"
#include <QPointer>
#include <functional>

#import <Network/Network.h>

namespace Spool {
void watchApplePath(QObject *context, NetworkChanged changed)
{
    // Both the receiver and the monitor live on the application thread.
    // A last update may already be queued when the receiver goes away.
    const QPointer<QObject> receiver(context);
    nw_path_monitor_t monitor = nw_path_monitor_create();
    nw_path_monitor_set_queue(monitor, dispatch_get_main_queue());
    nw_path_monitor_set_update_handler(monitor, ^(nw_path_t path) {
        // A path without a default route can still reach the local network.
        __block bool physical = false;
        nw_path_enumerate_interfaces(path, ^bool(nw_interface_t interface) {
            const auto type = nw_interface_get_type(interface);
            physical = type == nw_interface_type_wifi || type == nw_interface_type_wired
                || type == nw_interface_type_cellular;
            return !physical;
        });
        if (receiver)
            changed(nw_path_is_expensive(path), physical || nw_path_get_status(path) != nw_path_status_unsatisfied);
    });
    QObject::connect(context, &QObject::destroyed, [monitor] { nw_path_monitor_cancel(monitor); });
    nw_path_monitor_start(monitor);
}
} // namespace Spool
