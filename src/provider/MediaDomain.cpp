#include "MediaDomain.h"

#include <QHostAddress>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QStringList>

#include <algorithm>

namespace Spool {

namespace {

    // Qt keeps the Public Suffix List behind QNetworkCookieJar, which refuses
    // a cookie set on a public suffix by any host beneath it.
    // An IDN host under a TLD Qt shows decoded never matches the ACE cookie
    // domain, so it reads as a suffix and gets an exact grant: safe.
    class SuffixCheck : public QNetworkCookieJar {
    public:
        bool publicSuffix(const QString& domain) const
        {
            QNetworkCookie cookie;
            cookie.setDomain(QLatin1Char('.') + domain);
            return !validateCookie(cookie, QUrl(QStringLiteral("https://host.") + domain));
        }
    };

    bool specialUse(const QString& host)
    {
        static const QStringList names { QStringLiteral("test"), QStringLiteral("example"), QStringLiteral("invalid"),
            QStringLiteral("localhost"), QStringLiteral("local"), QStringLiteral("onion"), QStringLiteral("alt"),
            QStringLiteral("arpa"), QStringLiteral("internal") };
        static const QStringList documentation { QStringLiteral("example.com"), QStringLiteral("example.net"),
            QStringLiteral("example.org") };
        const QString tld = host.section(QLatin1Char('.'), -1);
        if (names.contains(tld))
            return true;
        return std::any_of(documentation.cbegin(), documentation.cend(), [&host](const QString& reserved) {
            return host == reserved || host.endsWith(QLatin1Char('.') + reserved);
        });
    }

    // Names whose servers are other people's or any address at all, by
    // wildcard DNS (10-0-0-7.nip.io) or per-user certificates (Plex): one
    // grant must never cover them all, so each server is granted exactly.
    bool sharedNamespace(const QString& host)
    {
        static const QStringList names { QStringLiteral("plex.direct"), QStringLiteral("nip.io"),
            QStringLiteral("sslip.io"), QStringLiteral("xip.io"), QStringLiteral("traefik.me"),
            QStringLiteral("localtest.me"), QStringLiteral("lvh.me") };
        return std::any_of(names.cbegin(), names.cend(),
            [&host](const QString& name) { return host == name || host.endsWith(QLatin1Char('.') + name); });
    }

    QString normalHost(const QUrl& url)
    {
        QString host = url.host(QUrl::FullyEncoded).toLower();
        if (host.endsWith(QLatin1Char('.')))
            host.chop(1);
        return host;
    }

    QString registrableHost(const QString& host)
    {
        if (host.isEmpty() || QHostAddress(host).protocol() != QAbstractSocket::UnknownNetworkLayerProtocol
            || specialUse(host) || sharedNamespace(host))
            return {};
        static const SuffixCheck check;
        // Without the list Qt takes any dotless name for a suffix, and co.uk not.
        static const bool available = check.publicSuffix(QStringLiteral("co.uk"));
        const QStringList labels = host.split(QLatin1Char('.'));
        if (!available || labels.size() < 2 || labels.contains(QString()) || check.publicSuffix(host))
            return {};
        // The longest public suffix wins; the registrable domain is one label
        // more. Under an exception rule (`!city.kawasaki.jp` beside
        // `*.kawasaki.jp`) the parent is no public suffix itself, but its
        // wildcard, seen through a probe label, makes the excepted name the
        // registrable one.
        for (qsizetype first = 1; first < labels.size(); ++first) {
            const QString suffix = labels.mid(first).join(QLatin1Char('.'));
            if (check.publicSuffix(suffix) || check.publicSuffix(QStringLiteral("spool-psl-probe.") + suffix))
                return labels.mid(first - 1).join(QLatin1Char('.'));
        }
        return {};
    }

} // namespace

QString registrableDomain(const QUrl& url)
{
    if (url.scheme() != QStringLiteral("https"))
        return {};
    return registrableHost(normalHost(url));
}

QString grantedDomain(const QUrl& entry)
{
    const QString domain = entry.host(QUrl::FullyEncoded);
    if (entry.scheme() != QStringLiteral("https") || entry.path() != QStringLiteral("/*") || entry.port() != -1
        || entry.hasQuery() || entry.hasFragment() || !entry.userInfo().isEmpty() || !domain.contains(QLatin1Char('.')))
        return {};
    return domain;
}

QUrl domainGrant(const QString& domain)
{
    return QUrl(QStringLiteral("https://") + domain + QStringLiteral("/*"), QUrl::StrictMode);
}

bool domainCovers(const QString& domain, const QUrl& url)
{
    if (domain.isEmpty() || !url.userInfo().isEmpty() || url.port(443) != 443
        || (url.scheme() != QStringLiteral("https") && url.scheme() != QStringLiteral("wss")))
        return false;
    // A host whose own registrable domain differs belongs to someone else even
    // when its name ends in `domain`: a name registered under a wildcard rule,
    // or a subdomain a later list made a public suffix.
    return registrableHost(normalHost(url)) == domain;
}

} // namespace Spool
