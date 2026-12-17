#pragma once

#include <QString>
#include <QUrl>

namespace Spool {

// A media-host grant covers a registrable domain and its servers: the entry
// `https://real-debrid.com/*` lets an account reach real-debrid.com and every
// subdomain over HTTPS (and WSS) on port 443; another port needs its own
// exact grant. Exact-origin matchers never take it for a host: an origin
// entry has no path.

// The registrable domain (public suffix plus one label, by the Public Suffix
// List) that a grant for `url` may cover, or empty when only its exact origin
// may be granted: not HTTPS, an IP literal, a special-use name (.test,
// .invalid, .onion, example.com...), a wildcard-DNS or per-user namespace
// (nip.io, plex.direct...), a host that is itself a public suffix, or a Qt
// build without the list.
QString registrableDomain(const QUrl& url);

// The domain a grant entry covers, or empty for an exact-origin entry.
QString grantedDomain(const QUrl& entry);

// A grant entry for `domain`.
QUrl domainGrant(const QString& domain);

// Whether `url` is HTTPS or WSS on `domain` or a subdomain whose registrable
// domain is still `domain`.
bool domainCovers(const QString& domain, const QUrl& url);

} // namespace Spool
