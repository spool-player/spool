#pragma once

#include <QNetworkInformation>
#include <QObject>
#include <functional>

namespace Spool {

// Whether the network in use may cost the viewer money, as far as Qt can say.
// One Qt has no name for, as behind a VPN, may be mobile data: a phone counts it
// as such, everything else goes by its price.
constexpr bool mayCostData(QNetworkInformation::TransportMedium medium, bool metered, bool phone)
{
    using Medium = QNetworkInformation::TransportMedium;
    return medium == Medium::Cellular || (medium == Medium::Unknown && (metered || phone));
}

// Calls changed, on the GUI thread, with whether the network this device uses is
// metered: now, and each time that changes. One watcher at a time.
void watchNetworkInUse(QObject *context, std::function<void(bool metered)> changed);

} // namespace Spool
