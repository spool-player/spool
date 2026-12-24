#pragma once

#include <QObject>
#include <functional>

namespace Spool {

// Calls changed, on the GUI thread, with whether this device is on mobile data:
// now, and each time the network it uses changes. One watcher at a time.
void watchNetworkInUse(QObject *context, std::function<void(bool onMobileData)> changed);

} // namespace Spool
