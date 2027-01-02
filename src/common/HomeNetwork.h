#pragma once

#include <QFuture>
#include <QHostInfo>
#include <QList>
#include <QNetworkProxy>
#include <QUrl>

#include <functional>

namespace Spool::HomeNetwork {

// A host only the local network can reach, by its literal name: loopback,
// private, link-local, unique-local and carrier-grade NAT (Tailscale)
// addresses, also inside IPv6 ones (mapped, compatible, translated, NAT64,
// 6to4), 0.x.x.x, `localhost` and mDNS `.local` names. A DNS name that leads to
// one is for locate() to find.
bool localHost(const QUrl& url);

// Unknown includes a timeout in either the proxy or DNS lookup.
enum class Place { Elsewhere, Home, Unknown };

// Concurrent callers share a lookup. A proxy resolves its own names.
// The connection still resolves again, so the answer can change in between.
// Sign-in exempts only home names that resolve exclusively to local addresses.
enum class Purpose { Other, Artwork, Playback, SignIn };
QFuture<Place> locate(const QUrl& url, Purpose purpose = Purpose::Other);
// PAC rules can depend on the whole URL. The player and the home-network
// check share the answer, including while the system is still finding it.
// One Windows automatic detection attempt (~2.5 s per interface), plus
// a little time for the script before trying the film directly.
inline constexpr int proxyWaitMs = 3000;
void playbackProxy(const QUrl& url, QObject *context, std::function<void(QNetworkProxy)> found);
// Whether a film, and whatever it redirects to, may reach the home network:
// only at Home. Unknown is a name nobody vouches for that has both kinds of
// address, or none that could be found; not even a connection is opened ahead.
// What goes through a proxy is Elsewhere: curl leaves the proxy's own route
// alone, and without one a redirect has no business at home. A host that
// no_proxy excepts goes direct, so it is looked up like any other.
void playbackHome(const QUrl& url, bool proxied, QObject *context, std::function<void(Place)> found);
void networkChanged();

// The servers the viewer's accounts were allowed one by one, from any thread.
// `siblings` names those among them that share an approved domain with a host
// of that domain. It may lead home as one of them does, never on its own word.
using Siblings = std::function<QList<QUrl>(const QUrl& url)>;
void setApprovedServers(const QList<QUrl>& servers, Siblings siblings = {});
bool needsCheck(const QUrl& url);

// Whether a picture may be asked for at an address someone else named, or a
// redirect `from` elsewhere be followed there. Not into the home network by
// plain HTTP, unless the viewer approved that host or `from` is there itself.
// HTTPS needs no lookup: a device that cannot prove the name gets no request.
void mayFetch(const QUrl& url, QObject *context, std::function<void(bool)> decide, const QUrl& from = {});

// Replaces the system's name service, in tests, and forgets its answers.
using Lookup = std::function<void(const QString& name, QObject *context, std::function<void(const QHostInfo&)> found)>;
void setLookup(Lookup lookup);

} // namespace Spool::HomeNetwork
