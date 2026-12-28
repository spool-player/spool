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
    return metered || medium == Medium::Cellular || (phone && medium == Medium::Unknown);
}

constexpr bool linkAvailable(QNetworkInformation::Reachability reachability)
{
    return reachability != QNetworkInformation::Reachability::Disconnected;
}

// Cost follows the default route. A local-only link also reaches home servers.
using NetworkChanged = std::function<void(bool metered, bool connected)>;
void watchNetworkInUse(QObject *context, NetworkChanged changed);

} // namespace Spool
