#include "HomeNetwork.h"

#include <QDeadlineTimer>
#include <QHash>
#include <QHostAddress>
#include <QMutex>
#include <QNetworkProxy>
#include <QSet>

#include <algorithm>

namespace Spool::HomeNetwork {
namespace {
    struct Answer {
        Place place = Place::Unknown;
        QDeadlineTimer until;
    };
    QMutex mutex;
    QHash<QString, Answer> answers;
    QSet<QString> approvedHosts;
    Lookup replacedLookup;

    QString plainHost(const QUrl& url)
    {
        QString host = url.host().toLower();
        if (host.endsWith(QLatin1Char('.')))
            host.chop(1);
        return host;
    }

    bool localAddress(QHostAddress address)
    {
        bool mapped = false;
        if (const quint32 ipv4 = address.toIPv4Address(&mapped); mapped)
            address.setAddress(ipv4);
        else if (address.isInSubnet(QHostAddress(QStringLiteral("64:ff9b::")), 96)) {
            const Q_IPV6ADDR bytes = address.toIPv6Address();
            address.setAddress(
                quint32(bytes[12]) << 24 | quint32(bytes[13]) << 16 | quint32(bytes[14]) << 8 | bytes[15]);
        }
        return address.isLoopback() || address.isPrivateUse() || address.isLinkLocal() || address.isSiteLocal()
            || address.isUniqueLocalUnicast() || address.isMulticast() || address.isBroadcast()
            || address.isInSubnet(QHostAddress(QStringLiteral("100.64.0.0")), 10) || address == QHostAddress::AnyIPv4
            || address == QHostAddress::AnyIPv6;
    }

    bool proxied(const QUrl& url)
    {
        // The player's curl heeds these where Qt may not.
        if (!qEnvironmentVariableIsEmpty("all_proxy") || !qEnvironmentVariableIsEmpty("ALL_PROXY"))
            return true;
        const auto proxies = QNetworkProxyFactory::proxyForQuery(QNetworkProxyQuery(url));
        return !proxies.isEmpty() && proxies.first().type() != QNetworkProxy::NoProxy;
    }
} // namespace

bool localHost(const QUrl& url)
{
    const QString host = plainHost(url);
    if (host == QStringLiteral("localhost") || host.endsWith(QStringLiteral(".localhost"))
        || host.endsWith(QStringLiteral(".local")))
        return true;
    QHostAddress address;
    return address.setAddress(host) && localAddress(address);
}

void locate(const QUrl& url, QObject *context, std::function<void(Place)> found)
{
    if (localHost(url))
        return found(Place::Home);
    if (QHostAddress().setAddress(plainHost(url)) || proxied(url))
        return found(Place::Elsewhere);
    const QString host = plainHost(url);
    const auto judge = [host, found](const QHostInfo& info) {
        const auto addresses = info.addresses();
        if (addresses.isEmpty())
            return found(Place::Unknown);
        // Whichever of them the connection takes.
        const Place place = std::ranges::any_of(addresses, localAddress) ? Place::Home : Place::Elsewhere;
        {
            QMutexLocker locker(&mutex);
            if (answers.size() >= 256)
                answers.clear();
            answers.insert(host, { place, QDeadlineTimer(60000) });
        }
        found(place);
    };
    Lookup lookup;
    Answer known;
    {
        QMutexLocker locker(&mutex);
        lookup = replacedLookup;
        known = answers.value(host);
    }
    if (known.place != Place::Unknown && !known.until.hasExpired())
        return found(known.place);
    if (lookup)
        lookup(url.host(), context, judge);
    else
        QHostInfo::lookupHost(url.host(), context, judge);
}

void setApprovedServers(const QList<QUrl>& servers)
{
    QSet<QString> hosts;
    for (const QUrl& server : servers)
        hosts.insert(plainHost(server));
    QMutexLocker locker(&mutex);
    approvedHosts = std::move(hosts);
}

void mayFetch(const QUrl& url, QObject *context, std::function<void(bool)> decide, const QUrl& from)
{
    const auto approved = [&url] {
        QMutexLocker locker(&mutex);
        return approvedHosts.contains(plainHost(url));
    };
    if (url.scheme() != QStringLiteral("http") || approved())
        return decide(true);
    locate(url, context, [context, decide = std::move(decide), from](Place place) {
        if (place != Place::Home || from.isEmpty())
            return decide(place == Place::Elsewhere);
        locate(from, context, [decide](Place origin) { decide(origin == Place::Home); });
    });
}

void setLookup(Lookup lookup)
{
    QMutexLocker locker(&mutex);
    replacedLookup = std::move(lookup);
    answers.clear();
}

} // namespace Spool::HomeNetwork
