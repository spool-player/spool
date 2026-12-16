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

} // namespace

QString registrableDomain(const QUrl& url)
{
    if (url.scheme() != QStringLiteral("https"))
        return {};
    QString host = url.host(QUrl::FullyEncoded).toLower();
    if (host.endsWith(QLatin1Char('.')))
        host.chop(1);
    if (host.isEmpty() || QHostAddress(host).protocol() != QAbstractSocket::UnknownNetworkLayerProtocol
        || specialUse(host))
        return {};
    static const SuffixCheck check;
    // Without the list every name would pass as registrable.
    static const bool available = check.publicSuffix(QStringLiteral("com"));
    const QStringList labels = host.split(QLatin1Char('.'));
    if (!available || labels.size() < 2 || labels.contains(QString()) || check.publicSuffix(host))
        return {};
    // The longest public suffix wins; the registrable domain is one label more.
    for (qsizetype first = 1; first < labels.size(); ++first) {
        if (check.publicSuffix(labels.mid(first).join(QLatin1Char('.'))))
            return labels.mid(first - 1).join(QLatin1Char('.'));
    }
    return {};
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
    if (domain.isEmpty() || !url.userInfo().isEmpty()
        || (url.scheme() != QStringLiteral("https") && url.scheme() != QStringLiteral("wss")))
        return false;
    QString host = url.host(QUrl::FullyEncoded).toLower();
    if (host.endsWith(QLatin1Char('.')))
        host.chop(1);
    return host == domain || host.endsWith(QLatin1Char('.') + domain);
}

} // namespace Spool
