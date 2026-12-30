#include "HomeNetwork.h"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QFutureWatcher>
#include <QHash>
#include <QHostAddress>
#include <QMutex>
#include <QNetworkProxy>
#include <QPromise>
#include <QSet>
#include <QThreadPool>
#include <QTimer>
#include <QtEndian>

#include <algorithm>
#include <memory>

namespace Spool::HomeNetwork {
namespace {
    struct Answer {
        Place place = Place::Unknown;
        QDeadlineTimer until;
    };
    QMutex mutex;
    QHash<QString, Answer> answers;
    using Pending = std::shared_ptr<QPromise<Place>>;
    QHash<QString, Pending> pending;
    QSet<Pending> locating;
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
        // An IPv4 address inside an IPv6 one: 6to4, or mapped, compatible (so
        // are :: and ::1) and NAT64.
        if (address.protocol() == QAbstractSocket::IPv6Protocol) {
            const Q_IPV6ADDR bytes = address.toIPv6Address();
            const auto within = [&address](const char *prefix, int length) {
                return address.isInSubnet(QHostAddress(QLatin1String(prefix)), length);
            };
            if (within("2002::", 16))
                address.setAddress(qFromBigEndian<quint32>(bytes.c + 2));
            else if (within("::ffff:0:0", 96) || within("::", 96) || within("64:ff9b::", 96))
                address.setAddress(qFromBigEndian<quint32>(bytes.c + 12));
        }
        return address.isLoopback() || address.isPrivateUse() || address.isLinkLocal() || address.isSiteLocal()
            || address.isUniqueLocalUnicast() || address.isMulticast() || address.isBroadcast()
            || address.isInSubnet(QHostAddress(QStringLiteral("100.64.0.0")), 10)
            || address.isInSubnet(QHostAddress(QHostAddress::AnyIPv4), 8);
    }

    struct ProxyDecision {
        QNetworkProxy proxy;
        bool authenticated = false;
    };
    struct Route {
        std::shared_ptr<QPromise<ProxyDecision>> answer;
        Purpose purpose;
        QDeadlineTimer wait;
        QDeadlineTimer until;
    };
    QHash<QUrl, Route> routes;
    QFuture<ProxyDecision> stalled;
    quint64 network = 0;

    template <typename T, typename Callback> void whenReady(const QFuture<T>& future, QObject *context, Callback found)
    {
        if (future.isFinished())
            return found(future.result());
        // A poster worker can leave before the route is ready. Create
        // the watcher on its owner's thread so the reply still arrives.
        QMetaObject::invokeMethod(context, [future, context, found = std::move(found)]() mutable {
            auto *watcher = new QFutureWatcher<T>(context);
            QObject::connect(watcher, &QFutureWatcherBase::finished, context, [watcher, found = std::move(found)] {
                watcher->deleteLater();
                found(watcher->result());
            });
            watcher->setFuture(future);
        });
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

static bool environmentProxy(const QUrl& url)
{
    // Leave curl in charge of explicit environment settings, including no_proxy.
    const bool https = url.scheme() == QLatin1String("https");
    return !qEnvironmentVariableIsEmpty("all_proxy") || !qEnvironmentVariableIsEmpty("ALL_PROXY")
        || (https ? !qEnvironmentVariableIsEmpty("https_proxy") || !qEnvironmentVariableIsEmpty("HTTPS_PROXY")
                  : !qEnvironmentVariableIsEmpty("http_proxy"));
}

static Route proxyFor(const QUrl& url, Purpose purpose)
{
    // Qt serializes these calls behind a global lock. Keep the general
    // pool free and let a film pass posters that have not started yet.
    struct ProxyPool : QThreadPool {
        ProxyPool()
        {
            setMaxThreadCount(1);
        }
    };
    static ProxyPool pool;
    QMutexLocker locker(&mutex);
    auto route = routes.find(url);
    if (route == routes.end() || route->until.hasExpired()) {
        if (routes.size() >= 256)
            routes.clear();
        auto answer = std::make_shared<QPromise<ProxyDecision>>();
        answer->start();
        route = routes.insert(
            url, { answer, purpose, QDeadlineTimer(proxyWaitMs, Qt::PreciseTimer), QDeadlineTimer(60000) });
    } else if (purpose != Purpose::Playback || route->purpose == Purpose::Playback
        || route->answer->future().isFinished()) {
        return *route;
    }
    route->purpose = purpose;
    pool.start(
        [url, revision = network, answer = route->answer] {
            // Promoting a queued lookup posts it a second time. The single
            // worker answers just once, whichever copy runs first.
            if (answer->future().isFinished())
                return;
            QMutexLocker lock(&mutex);
            const bool current = revision == network;
            lock.unlock();
            ProxyDecision decision;
            if (current) {
                const auto proxies = QNetworkProxyFactory::proxyForQuery(QNetworkProxyQuery(url));
                const auto proxy = proxies.value(0, QNetworkProxy::NoProxy);
                // Qt can still use a named proxy for pictures. Never cache credentials.
                decision.authenticated = !proxy.user().isEmpty() || !proxy.password().isEmpty();
                decision.proxy = decision.authenticated ? QNetworkProxy(proxy.type()) : proxy;
            }
            answer->addResult(decision);
            answer->finish();
        },
        purpose == Purpose::Playback ? 1 : 0);
    return *route;
}

void playbackProxy(const QUrl& url, QObject *context, std::function<void(QNetworkProxy)> found)
{
    // Qt always bypasses these hosts, but only after taking its global
    // proxy lock. Other private addresses can still have explicit PAC rules.
    const auto host = url.host();
    if (environmentProxy(url) || host == QLatin1String("localhost") || host.startsWith(QLatin1String("localhost."))
        || QHostAddress(host).isLoopback())
        return found(QNetworkProxy::NoProxy);
    QMutexLocker locker(&mutex);
    const auto revision = network;
    locker.unlock();
    whenReady(proxyFor(url, Purpose::Playback).answer->future(), context,
        [url, context, revision, found = std::move(found)](const ProxyDecision& decision) {
            QMutexLocker lock(&mutex);
            const bool changed = revision != network;
            lock.unlock();
            if (changed)
                return playbackProxy(url, context, found);
            found(decision.authenticated ? QNetworkProxy(QNetworkProxy::DefaultProxy) : decision.proxy);
        });
}

static QFuture<Place> resolve(const QUrl& url, const QNetworkProxy& proxy, bool signIn)
{
    if (proxy.type() == QNetworkProxy::DefaultProxy)
        return QtFuture::makeReadyValueFuture(Place::Unknown);
    if (proxy.type() != QNetworkProxy::NoProxy)
        return QtFuture::makeReadyValueFuture(Place::Elsewhere);
    // A mixed DNS answer is local for protecting the LAN, public for sending credentials.
    const QString host = (signIn ? QStringLiteral("signin:") : QString()) + plainHost(url);
    Lookup lookup;
    Pending request;
    {
        QMutexLocker locker(&mutex);
        const auto known = answers.constFind(host);
        if (known != answers.cend() && !known->until.hasExpired())
            return QtFuture::makeReadyValueFuture(known->place);
        if (auto active = pending.value(host))
            return active->future();
        lookup = replacedLookup;
        request = std::make_shared<QPromise<Place>>();
        request->start();
        pending.insert(host, request);
    }
    const auto settle = [host, request](Place place) {
        {
            QMutexLocker locker(&mutex);
            if (pending.value(host) != request)
                return;
            pending.remove(host);
            if (answers.size() >= 256)
                answers.clear();
            answers.insert(host, { place, QDeadlineTimer(place == Place::Unknown ? 5000 : 60000) });
        }
        request->addResult(place);
        request->finish();
    };
    const auto judge = [settle, signIn](const QHostInfo& info) {
        const auto addresses = info.addresses();
        if (addresses.isEmpty())
            return settle(Place::Unknown);
        const bool home
            = signIn ? std::ranges::all_of(addresses, localAddress) : std::ranges::any_of(addresses, localAddress);
        settle(home ? Place::Home : Place::Elsewhere);
    };
    // The first tile may disappear before another tile gets the answer.
    QTimer::singleShot(5000, Qt::PreciseTimer, qApp, [settle] { settle(Place::Unknown); });
    if (lookup)
        lookup(url.host(), qApp, judge);
    else
        QHostInfo::lookupHost(url.host(), qApp, judge);
    return request->future();
}

QFuture<Place> locate(const QUrl& url, Purpose purpose)
{
    const bool signIn = purpose == Purpose::SignIn;
    const QString host = plainHost(url);
    if (localHost(url) && !(signIn && host.endsWith(QStringLiteral(".local"))))
        return QtFuture::makeReadyValueFuture(Place::Home);
    if (signIn && host.contains(QLatin1Char('.')) && !host.endsWith(QStringLiteral(".lan"))
        && !host.endsWith(QStringLiteral(".home")) && !host.endsWith(QStringLiteral(".internal"))
        && !host.endsWith(QStringLiteral(".local")))
        return QtFuture::makeReadyValueFuture(Place::Elsewhere);
    if (QHostAddress().setAddress(host))
        return QtFuture::makeReadyValueFuture(Place::Elsewhere);
    auto request = std::make_shared<QPromise<Place>>();
    request->start();
    {
        QMutexLocker locker(&mutex);
        // The one proxy worker is still stuck. Don't charge the same
        // timeout to each poster in turn. Existing routes can still work.
        if (purpose == Purpose::Artwork && stalled.isRunning() && routes.value(url).until.hasExpired())
            return QtFuture::makeReadyValueFuture(Place::Unknown);
        locating.insert(request);
    }
    const auto settle = [request](Place place) {
        {
            QMutexLocker locker(&mutex);
            if (!locating.remove(request))
                return;
        }
        request->addResult(place);
        request->finish();
    };
    const auto route = proxyFor(url, signIn ? Purpose::Other : purpose);
    const auto proxy = route.answer->future();
    // Share the deadline too. A poster checks again when its wait ends.
    // Once Qt answers, DNS has its own independent limit.
    if (!proxy.isFinished()) {
        const auto remaining = route.wait.remainingTime();
        if (!remaining) {
            settle(Place::Unknown);
            return request->future();
        }
        QTimer::singleShot(remaining, Qt::PreciseTimer, qApp, [url, answer = route.answer, settle] {
            if (answer->future().isFinished())
                return;
            // A Windows timer can beat the deadline by a tick. End the
            // shared wait before waking a poster that will check again.
            {
                QMutexLocker locker(&mutex);
                auto active = routes.find(url);
                if (active != routes.end() && active->answer == answer) {
                    active->wait = QDeadlineTimer();
                    stalled = answer->future();
                }
            }
            settle(Place::Unknown);
        });
    }
    whenReady(proxy, qApp, [request, url, settle, signIn](const ProxyDecision& decision) {
        {
            QMutexLocker locker(&mutex);
            if (!locating.contains(request))
                return;
        }
        whenReady(resolve(url, decision.proxy, signIn), qApp, settle);
    });
    return request->future();
}

void networkChanged()
{
    QSet<Pending> previous;
    {
        QMutexLocker locker(&mutex);
        answers.clear();
        ++network;
        stalled = {};
        routes.clear();
        previous.swap(locating);
        for (const auto& request : std::as_const(pending))
            previous.insert(request);
        pending.clear();
    }
    for (const auto& request : std::as_const(previous)) {
        request->addResult(Place::Unknown);
        request->finish();
    }
}

void setApprovedServers(const QList<QUrl>& servers)
{
    QSet<QString> hosts;
    for (const QUrl& server : servers)
        hosts.insert(plainHost(server));
    QMutexLocker locker(&mutex);
    approvedHosts = std::move(hosts);
}

bool needsCheck(const QUrl& url)
{
    if (url.scheme() != QStringLiteral("http"))
        return false;
    QMutexLocker locker(&mutex);
    return !approvedHosts.contains(plainHost(url));
}

void mayFetch(const QUrl& url, QObject *context, std::function<void(bool)> decide, const QUrl& from)
{
    if (!needsCheck(url))
        return decide(true);
    whenReady(locate(url), context, [context, decide = std::move(decide), from](Place place) {
        if (place != Place::Home || from.isEmpty())
            return decide(place == Place::Elsewhere);
        whenReady(locate(from), context, [decide](Place origin) { decide(origin == Place::Home); });
    });
}

void setLookup(Lookup lookup)
{
    networkChanged();
    QMutexLocker locker(&mutex);
    replacedLookup = std::move(lookup);
}

} // namespace Spool::HomeNetwork
