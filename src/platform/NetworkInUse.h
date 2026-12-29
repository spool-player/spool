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

// NetworkManager calls a connection it is still making Unknown.
constexpr bool linkAvailable(QNetworkInformation::Reachability reachability)
{
    using Reachability = QNetworkInformation::Reachability;
    return reachability != Reachability::Disconnected && reachability != Reachability::Unknown;
}

// Cost follows the default route. A local-only link also reaches home servers.
using NetworkChanged = std::function<void(bool metered, bool connected)>;

// Whether a link other than loopback is up and has an address of its own.
bool hasAddress();
// A system can say "disconnected" about a network it does not manage: a bridge,
// a VPN, a hotspot. Only no address at all settles it, and that is looked at
// again for as long as the system says so.
NetworkChanged confirmLoss(QObject *context, NetworkChanged changed, std::function<bool()> addressed = hasAddress);

void watchNetworkInUse(QObject *context, NetworkChanged changed);

} // namespace Spool
