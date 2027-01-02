#include "HomeNetwork.h"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QFutureWatcher>
#include <QHash>
#include <QHostAddress>
#include <QMutex>
#include <QNetworkProxy>
#include <QPromise>
#include <QRegularExpression>
#include <QSet>
#include <QThreadPool>
#include <QTimer>
#include <QtEndian>

#include <algorithm>
#include <memory>

namespace Spool::HomeNetwork {
namespace {
    enum class Addresses { Unknown, Public, Home, Mixed };
    struct Answer {
        Addresses addresses;
        QDeadlineTimer until;
    };
    QMutex mutex;
    QHash<QString, Answer> answers;
    using Pending = std::shared_ptr<QPromise<Addresses>>;
    QHash<QString, Pending> pending;
    QSet<std::shared_ptr<QPromise<Place>>> locating;
    QSet<QString> approvedHosts;
    Siblings approvedSiblings;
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
        // are :: and ::1), translated and NAT64, also a network's own.
        if (address.protocol() == QAbstractSocket::IPv6Protocol) {
            const Q_IPV6ADDR bytes = address.toIPv6Address();
            const auto within = [&address](const char *prefix, int length) {
                return address.isInSubnet(QHostAddress(QLatin1String(prefix)), length);
            };
            if (within("2002::", 16))
                address.setAddress(qFromBigEndian<quint32>(bytes.c + 2));
            else if (within("::ffff:0:0", 96) || within("::", 96) || within("::ffff:0:0:0", 96)
                || within("64:ff9b::", 96) || within("64:ff9b:1::", 48))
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

// As curl reads it, also beside a proxy from mpv.conf or the system: names
// match themselves and what is below them. An address never comes here.
static bool proxyBypassed(const QString& host)
{
    QString exceptions = qEnvironmentVariable("no_proxy");
    if (exceptions.isEmpty())
        exceptions = qEnvironmentVariable("NO_PROXY");
    if (exceptions == QLatin1String("*"))
        return true;
    static const QRegularExpression separators(QStringLiteral("[, \\t]+"));
    return std::ranges::any_of(exceptions.toLower().split(separators, Qt::SkipEmptyParts), [&host](QString name) {
        if (name.endsWith(QLatin1Char('.')))
            name.chop(1);
        if (name.startsWith(QLatin1Char('.')))
            name.remove(0, 1);
        return !name.isEmpty() && (host == name || host.endsWith(QLatin1Char('.') + name));
    });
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

static QFuture<Addresses> resolve(const QUrl& url, Purpose purpose)
{
    const QString host = plainHost(url);
    Lookup lookup;
    Pending request;
    {
        QMutexLocker locker(&mutex);
        const auto known = answers.constFind(host);
        // A VPN can move a name between home and the internet, and no system
        // tells of each one. A film asks again before it may go home and for
        // the viewer's own server. Anyone else once seen outside stays there.
        // A password is never sent on the word of an earlier answer.
        const auto reusable = [&](Addresses addresses) {
            if (purpose == Purpose::SignIn)
                return false;
            return purpose != Purpose::Playback || addresses == Addresses::Unknown
                || (addresses == Addresses::Public && !approvedHosts.contains(host));
        };
        if (known != answers.cend() && !known->until.hasExpired() && reusable(known->addresses))
            return QtFuture::makeReadyValueFuture(known->addresses);
        if (auto active = pending.value(host))
            return active->future();
        lookup = replacedLookup;
        request = std::make_shared<QPromise<Addresses>>();
        request->start();
        pending.insert(host, request);
    }
    const auto settle = [host, request](Addresses place) {
        {
            QMutexLocker locker(&mutex);
            if (pending.value(host) != request)
                return;
            pending.remove(host);
            // No answer now does not take back the last one, nor renew it.
            const auto known = answers.constFind(host);
            if (place == Addresses::Unknown && known != answers.cend() && !known->until.hasExpired()) {
                place = known->addresses;
            } else {
                if (answers.size() >= 256)
                    answers.clear();
                answers.insert(host, { place, QDeadlineTimer(place == Addresses::Unknown ? 5000 : 60000) });
            }
        }
        request->addResult(place);
        request->finish();
    };
    const auto judge = [settle](const QHostInfo& info) {
        const auto addresses = info.addresses();
        if (addresses.isEmpty())
            return settle(Addresses::Unknown);
        const auto home = std::ranges::count_if(addresses, localAddress);
        if (!home)
            return settle(Addresses::Public);
        settle(home == addresses.size() ? Addresses::Home : Addresses::Mixed);
    };
    // The first tile may disappear before another tile gets the answer.
    QTimer::singleShot(5000, Qt::PreciseTimer, qApp, [settle] { settle(Addresses::Unknown); });
    if (lookup)
        lookup(url.host(), qApp, judge);
    else
        QHostInfo::lookupHost(url.host(), qApp, judge);
    return request->future();
}

static void anyAtHome(QList<QFuture<Place>> places, QObject *context, std::function<void(bool)> found)
{
    if (places.isEmpty())
        return found(false);
    const auto place = places.takeFirst();
    whenReady(place, context, [places = std::move(places), context, found = std::move(found)](Place where) {
        if (where == Place::Home)
            return found(true);
        anyAtHome(places, context, found);
    });
}

void playbackHome(const QUrl& url, bool proxied, QObject *context, std::function<void(Place)> found)
{
    if (localHost(url))
        return found(Place::Home);
    const QString host = plainHost(url);
    if (QHostAddress().setAddress(host) || ((proxied || environmentProxy(url)) && !proxyBypassed(host)))
        return found(Place::Elsewhere);
    const auto approved = [host] {
        QMutexLocker locker(&mutex);
        return approvedHosts.contains(host);
    };
    QMutexLocker locker(&mutex);
    const auto siblings = approvedHosts.contains(host) ? Siblings() : approvedSiblings;
    const auto known = answers.constFind(host);
    const auto last = known != answers.cend() && !known->until.hasExpired() ? known->addresses : Addresses::Unknown;
    locker.unlock();
    QList<QFuture<Place>> own;
    if (siblings) {
        for (const QUrl& server : siblings(url))
            own.append(locate(server, Purpose::Playback));
    }
    const auto decide = [approved, own, context, found = std::move(found)](Addresses addresses) {
        // Only a server approved by name may have both kinds of address
        // or still play when its address could not be determined.
        if (addresses == Addresses::Home || (addresses != Addresses::Public && approved()))
            return found(Place::Home);
        if (addresses == Addresses::Public)
            return found(Place::Elsewhere);
        anyAtHome(own, context, [found](bool home) { found(home ? Place::Home : Place::Unknown); });
    };
    const auto answer = resolve(url, Purpose::Playback);
    if (answer.isFinished() || !approved())
        return whenReady(answer, context, decide);

    // Give approved playback a shorter wait without ending the shared
    // lookup. Its answer can still serve pictures and subsequent loads.
    auto *deadline = new QTimer(context);
    deadline->setSingleShot(true);
    QObject::connect(deadline, &QTimer::timeout, context, [deadline, answer, last, decide] {
        deadline->deleteLater();
        decide(answer.isFinished() ? answer.result() : last);
    });
    deadline->start(1000);
    whenReady(answer, deadline, [deadline, decide](Addresses addresses) {
        if (!deadline->isActive())
            return;
        deadline->stop();
        deadline->deleteLater();
        decide(addresses);
    });
}

QFuture<Place> locate(const QUrl& url, Purpose purpose)
{
    const bool signIn = purpose == Purpose::SignIn;
    const QString host = plainHost(url);
    const bool literal = QHostAddress().setAddress(host);
    // A proxy outside could stand between the viewer and an address at home,
    // and would read the password.
    if (localHost(url)
        && !(signIn && (host.endsWith(QStringLiteral(".local")) || (literal && !QHostAddress(host).isLoopback()))))
        return QtFuture::makeReadyValueFuture(Place::Home);
    if (signIn && !literal && host.contains(QLatin1Char('.')) && !host.endsWith(QStringLiteral(".lan"))
        && !host.endsWith(QStringLiteral(".home")) && !host.endsWith(QStringLiteral(".internal"))
        && !host.endsWith(QStringLiteral(".local")))
        return QtFuture::makeReadyValueFuture(Place::Elsewhere);
    if (literal && !localHost(url))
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
    whenReady(proxy, qApp, [request, url, settle, purpose, signIn, literal](const ProxyDecision& decision) {
        {
            QMutexLocker locker(&mutex);
            if (!locating.contains(request))
                return;
        }
        if (decision.proxy.type() == QNetworkProxy::DefaultProxy)
            return settle(Place::Unknown);
        if (decision.proxy.type() != QNetworkProxy::NoProxy)
            return settle(Place::Elsewhere);
        if (literal)
            return settle(Place::Home);
        // A mixed answer is local for protecting the LAN, public for sending credentials.
        whenReady(resolve(url, purpose), qApp, [settle, signIn](Addresses addresses) {
            if (addresses == Addresses::Unknown)
                return settle(Place::Unknown);
            const bool home = addresses == Addresses::Home || (!signIn && addresses == Addresses::Mixed);
            settle(home ? Place::Home : Place::Elsewhere);
        });
    });
    return request->future();
}

void networkChanged()
{
    decltype(locating) previous;
    decltype(pending) lookups;
    {
        QMutexLocker locker(&mutex);
        answers.clear();
        ++network;
        stalled = {};
        routes.clear();
        previous.swap(locating);
        lookups.swap(pending);
    }
    for (const auto& request : std::as_const(lookups)) {
        request->addResult(Addresses::Unknown);
        request->finish();
    }
    for (const auto& request : std::as_const(previous)) {
        request->addResult(Place::Unknown);
        request->finish();
    }
}

void setApprovedServers(const QList<QUrl>& servers, Siblings siblings)
{
    QSet<QString> hosts;
    for (const QUrl& server : servers)
        hosts.insert(plainHost(server));
    QMutexLocker locker(&mutex);
    approvedHosts = std::move(hosts);
    approvedSiblings = std::move(siblings);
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
