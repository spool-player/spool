#pragma once

#include <QHostInfo>
#include <QList>
#include <QUrl>

#include <functional>

namespace Spool::HomeNetwork {

// A host only the local network can reach, by its literal name: loopback,
// private, link-local, unique-local and carrier-grade NAT (Tailscale)
// addresses, also inside IPv4-mapped and NAT64 addresses, `localhost` and
// mDNS `.local` names. A DNS name that leads to one is for locate() to find.
bool localHost(const QUrl& url);

// Unknown: the name could not be looked up.
enum class Place { Elsewhere, Home, Unknown };

// Where the host leads. Looked up at most once a minute, so that a page of
// pictures costs one lookup: Qt keeps no answers, and each connection makes its
// own after this one. A name whose answer changes in between is not caught, as
// Qt does not tell which address a reply came from. A name that a proxy will
// look up is never asked for here; it counts as Elsewhere.
// Answers at once when nothing has to be looked up, else on context's thread.
void locate(const QUrl& url, QObject *context, std::function<void(Place)> found);

// The servers the viewer's accounts were allowed one by one, from any thread.
void setApprovedServers(const QList<QUrl>& servers);

// Whether a picture may be asked for at an address someone else named, or a
// redirect `from` elsewhere be followed there. Not into the home network by
// plain HTTP, unless the viewer approved that host or `from` is there itself.
// HTTPS needs no lookup: a device that cannot prove the name gets no request.
void mayFetch(const QUrl& url, QObject *context, std::function<void(bool)> decide, const QUrl& from = {});

// Replaces the system's name service, in tests, and forgets its answers.
using Lookup = std::function<void(const QString& name, QObject *context, std::function<void(const QHostInfo&)> found)>;
void setLookup(Lookup lookup);

} // namespace Spool::HomeNetwork
