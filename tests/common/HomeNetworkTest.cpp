#include "common/HomeNetwork.h"

#include "TestMain.h"
#include "TestWait.h"
#include "common/HttpRequest.h"

#include <QCoreApplication>
#include <QHash>
#include <QHostAddress>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QTimer>

#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

using namespace Spool;
using HomeNetwork::Place;

namespace {

void require(bool condition, const std::string& message)
{
    if (!condition)
        throw std::runtime_error(message);
}

// The name service of these tests: names without an entry cannot be found.
QHash<QString, QStringList> names;
QStringList asked;

void answerNames()
{
    HomeNetwork::setLookup([](const QString& name, QObject *context, std::function<void(const QHostInfo&)> found) {
        asked.append(name);
        QHostInfo info;
        QList<QHostAddress> addresses;
        for (const QString& address : names.value(name))
            addresses.append(QHostAddress(address));
        info.setAddresses(addresses);
        if (addresses.isEmpty())
            info.setError(QHostInfo::HostNotFound);
        QTimer::singleShot(0, context, [found, info] { found(info); });
    });
}

Place place(const QString& url)
{
    const auto result = HomeNetwork::locate(QUrl(url));
    SpoolTests::waitUntil([&] { return result.isFinished(); }, "a name is placed");
    return result.result();
}

bool mayFetch(const QString& url, const QString& from = {})
{
    std::optional<bool> result;
    HomeNetwork::mayFetch(QUrl(url), qApp, [&](bool may) { result = may; }, QUrl(from));
    SpoolTests::waitUntil([&] { return result.has_value(); }, "an address is judged");
    return *result;
}

// A reply that stands before a redirect, as Qt leaves it until it is allowed.
class RedirectReply final : public QNetworkReply {
public:
    explicit RedirectReply(const QUrl& url)
    {
        setRequest(QNetworkRequest(url));
        setUrl(url);
    }
    void abort() override
    {
        setFinished(true);
        emit finished();
    }

private:
    qint64 readData(char *, qint64) override
    {
        return -1;
    }
};

bool follows(const QString& from, const QString& to)
{
    RedirectReply reply { QUrl(from) };
    bool allowed = false;
    QObject::connect(&reply, &QNetworkReply::redirectAllowed, &reply, [&] { allowed = true; });
    Http::verifyRedirects(&reply, Http::Redirects::Public);
    emit reply.redirected(QUrl(to));
    SpoolTests::waitUntil([&] { return allowed || reply.isFinished(); }, "a redirect is judged");
    require(allowed != reply.isFinished(), "a redirect is either followed or ended");
    return allowed;
}

} // namespace

SPOOL_TEST_MAIN("home-network")
try {
    QCoreApplication app(argc, argv);
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    qunsetenv("all_proxy");
    qunsetenv("ALL_PROXY");
    answerNames();
    names = { { "router.evil.test", { "192.168.1.1" } }, { "self.evil.test", { "127.0.0.1" } },
        { "both.evil.test", { "203.0.113.7", "fd00::1" } }, { "mapped.evil.test", { "::ffff:10.0.0.7" } },
        { "tailnet.evil.test", { "100.101.102.103" } }, { "films.test", { "203.0.113.7", "2001:db8::7" } },
        { "nas.home.test", { "192.168.1.20" } } };

    for (const char *host : { "router", "self", "both", "mapped", "tailnet" })
        require(place(QStringLiteral("http://%1.evil.test/x").arg(host)) == Place::Home,
            std::string("a name that leads home is found out: ") + host);
    require(place("http://films.test/x") == Place::Elsewhere, "a public name leads elsewhere");
    require(place("http://gone.test/x") == Place::Unknown, "a name nobody knows leads nowhere known");

    asked.clear();
    const QUrl local(QStringLiteral("http://Media.LOCAL.:8096/"));
    require(HomeNetwork::localHost(local) && place(local.toString()) == Place::Home,
        "a local name is independent of case, the final dot and the port");
    const QUrl mapped(QStringLiteral("http://[::ffff:10.0.0.7]/"));
    require(HomeNetwork::localHost(mapped) && place(mapped.toString()) == Place::Home,
        "a mapped address has the same place by name and in writing");
    require(place("http://192.168.1.1/x") == Place::Home && place("http://nas.local/x") == Place::Home
            && place("http://[64:ff9b::a00:7]/x") == Place::Home && place("http://203.0.113.7/x") == Place::Elsewhere
            && asked.isEmpty(),
        "an address as written needs no lookup");

    require(!mayFetch("http://router.evil.test/reboot") && !mayFetch("http://192.168.1.1/reboot"),
        "nobody else's picture address reaches a device at home, by name or by number");
    require(mayFetch("http://films.test/a.png"), "a public picture is fetched");
    require(!mayFetch("http://gone.test/a.png"), "a name that cannot be found is not asked for twice");

    asked.clear();
    answerNames();
    for (int picture = 0; picture < 12; ++picture)
        require(mayFetch(QStringLiteral("http://films.test/%1.png").arg(picture)), "a page of pictures is fetched");
    require(asked == QStringList { "films.test" }, "one lookup does for a page of pictures");

    asked.clear();
    require(mayFetch("https://router.evil.test/a.png") && asked.isEmpty(),
        "over HTTPS the certificate judges the name, without a lookup");
    HomeNetwork::setApprovedServers(
        { QUrl("http://nas.home.test:8096"), QUrl("https://192-168-1-20.ab.plex.direct:32400"),
            QUrl("http://viewer.dyndns.test."), QUrl("http://192.168.1.30:8096") });
    names.insert("viewer.dyndns.test", { "192.168.1.20" });
    names.insert("192-168-1-20.ab.plex.direct", { "192.168.1.20" });
    require(mayFetch("http://nas.home.test:8096/a.png") && mayFetch("http://viewer.dyndns.test/a.png")
            && mayFetch("http://192-168-1-20.ab.plex.direct:32400/a.png") && mayFetch("http://192.168.1.30:8096/a.png")
            && asked.isEmpty(),
        "the viewer's own servers are used by any name, without a lookup of their own");

    require(follows("http://films.test/a", "http://films.test/b"), "a redirect between public addresses is followed");
    require(!follows("http://films.test/a", "http://router.evil.test/reboot")
            && !follows("http://films.test/a", "http://192.168.1.1/reboot")
            && !follows("http://films.test/a", "http://localhost/reboot"),
        "a redirect does not lead from the internet to a device at home");
    require(follows("http://nas.home.test:8096/a", "http://192.168.1.20:9000/a"),
        "a server at home may send on to another device at home");
    require(follows("http://films.test/a", "http://nas.home.test:8096/a"), "and anyone to the viewer's own server");

    asked.clear();
    answerNames();
    for (int i = 0; i < 12; ++i)
        require(!mayFetch("http://missing.test/poster"), "a failed lookup sends no request");
    require(asked.size() == 1, "one failure covers the whole row");

    // The old network can still answer after the new one is in use.
    std::function<void(const QHostInfo&)> late;
    HomeNetwork::setLookup([&](const QString&, QObject *, auto found) { late = std::move(found); });
    const auto previous = HomeNetwork::locate(QUrl("http://films.test"));
    const auto oldAnswer = late;
    HomeNetwork::networkChanged();
    require(previous.isFinished() && previous.result() == Place::Unknown,
        "the network change releases callers waiting on the old network");
    const auto current = HomeNetwork::locate(QUrl("http://films.test"));
    QHostInfo reply;
    reply.setAddresses({ QHostAddress::LocalHost });
    oldAnswer(reply);
    require(!current.isFinished(), "a fresh lookup is needed on this network");
    reply.setAddresses({ QHostAddress(QStringLiteral("203.0.113.7")) });
    late(reply);
    require(current.isFinished() && current.result() == Place::Elsewhere, "only the new network answers");

    int started = 0;
    int finished = 0;
    HomeNetwork::setLookup([&](const QString&, QObject *, auto) { ++started; });
    for (int i = 0; i < 12; ++i)
        HomeNetwork::mayFetch(QUrl("http://silent.test/poster"), &app, [&](bool may) {
            if (!may)
                ++finished;
        });
    SpoolTests::waitUntil([&] { return finished == 12; }, "a silent name service releases every tile");
    require(started == 1 && !mayFetch("http://silent.test/retry") && started == 1,
        "the row shares a lookup and its timeout");
    answerNames();
    asked.clear();

    QNetworkProxy::setApplicationProxy({ QNetworkProxy::Socks5Proxy, QStringLiteral("127.0.0.1"), 9 });
    require(mayFetch("http://films.test/a.png") && mayFetch("http://router.evil.test/a.png")
            && place("http://films.test/a") == Place::Elsewhere && asked.isEmpty(),
        "no name is looked up beside a proxy");
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    qputenv("ALL_PROXY", "socks5h://127.0.0.1:9");
    require(mayFetch("http://unasked.test/a.png") && asked.isEmpty(), "nor beside one only the player heeds");
    qunsetenv("ALL_PROXY");

    std::cout << "home-network: names, proxies, own servers and redirects passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "spool-test-require: " << error.what() << '\n';
    return 1;
}
