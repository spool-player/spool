#include "common/HomeNetwork.h"

#include "TestMain.h"
#include "TestWait.h"
#include "common/HttpRequest.h"
#include "stream/curl_home.h"

#include <QCoreApplication>
#include <QHash>
#include <QHostAddress>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QtEndian>

#include <initializer_list>
#include <iostream>
#include <memory>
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

void compareHomeRanges()
{
    const auto check = [](const QHostAddress& address, bool ipv6, const unsigned char *bytes) {
        QUrl url;
        url.setHost(address.toString());
        if (HomeNetwork::localHost(url) != mp_curl_home_address(ipv6, bytes))
            throw std::runtime_error("Spool and mpv disagree on " + address.toString().toStdString());
    };
    // Every two-byte prefix, including IPv4 inside IPv6, plus the two
    // endpoints that depend on the remaining bytes.
    const auto compare = [&](quint32 ip) {
        unsigned char bytes[4];
        qToBigEndian(ip, bytes);
        check(QHostAddress(ip), false, bytes);
        Q_IPV6ADDR v6 {};
        qToBigEndian(ip, v6.c);
        check(QHostAddress(v6), true, v6.c);
        for (const auto *prefix : { "::", "::ffff:0:0", "64:ff9b::", "2002::" }) {
            auto nested = QHostAddress(QLatin1String(prefix)).toIPv6Address();
            qToBigEndian(ip, nested.c + (nested.c[0] == 0x20 ? 2 : 12));
            check(QHostAddress(nested), true, nested.c);
        }
    };
    for (quint32 prefix = 0; prefix < 65536; ++prefix)
        compare((prefix << 16) | 1);
    compare(0);
    compare(0xffffffff);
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

void playbackHomeDecisions()
{
    const QUrl own("https://192-168-1-20.ab.plex.direct:32400");
    const QUrl other("https://192-168-1-21.ab.plex.direct:32400");
    const QUrl mixed("https://both.evil.test");
    const QUrl publicName("https://films.test");
    const QUrl nas("http://nas.home.test");
    const auto decision = [](const QUrl& url, bool proxied = false) {
        std::optional<Place> result;
        HomeNetwork::playbackHome(url, proxied, qApp, [&](Place place) { result = place; });
        SpoolTests::waitUntil([&] { return result.has_value(); }, "the film gets a home network decision");
        return *result;
    };
    const auto allowed = [&](const QUrl& url, bool proxied = false) { return decision(url, proxied) == Place::Home; };
    qunsetenv("https_proxy");
    qunsetenv("HTTPS_PROXY");
    HomeNetwork::setApprovedServers({ own, publicName, nas, QUrl("https://203.0.113.7") });
    asked.clear();
    require(allowed(own) && allowed(own) && asked == QStringList { own.host() } && !allowed(other),
        "a failed lookup and its cached retry respect only the exact approved name");
    require(!allowed(publicName) && !allowed(publicName, true) && !allowed(QUrl("https://203.0.113.7"), true),
        "a known public address stays public even for an approved server");
    require(decision(mixed) == Place::Unknown && place(mixed.toString()) == Place::Home,
        "one private answer protects pictures but cannot grant an unapproved film access");
    require(allowed(QUrl("https://router.evil.test")) && allowed(QUrl("https://media.local"), true)
            && allowed(QUrl("http://[fd00::1]"), true),
        "home names and literals play");

    // Curl follows no_proxy beside every kind of proxy. Only what it takes
    // past the proxy is looked up here, and may go home.
    asked.clear();
    names.insert("box.lan", { "192.168.1.9" });
    const QUrl box("http://box.lan");
    require(decision(nas, true) == Place::Elsewhere && decision(own, true) == Place::Elsewhere && asked.isEmpty(),
        "behind a proxy not even an approved server takes a film home, and nothing is looked up");
    qputenv("http_proxy", "http://127.0.0.1:9");
    require(decision(nas) == Place::Elsewhere && decision(box) == Place::Elsewhere && asked.isEmpty(),
        "a proxy from the environment is no different");
    for (const char *exceptions : { "other.test, .HOME.test,lan", "home.test. lan.", "*" }) {
        qputenv("no_proxy", exceptions);
        require(allowed(nas) && allowed(box), std::string("a home server the proxy is not for plays: ") + exceptions);
        require(decision(publicName) == Place::Elsewhere, "a public one stays outside");
    }
    for (const char *exceptions : { "", "s.home.test", "*.home.test,an", "192.168.0.0/16" }) {
        qputenv("no_proxy", exceptions);
        require(decision(nas) == Place::Elsewhere && decision(box) == Place::Elsewhere,
            std::string("curl takes these to the proxy: ") + exceptions);
    }
    qunsetenv("no_proxy");
    qputenv("NO_PROXY", "nas.home.test");
    require(allowed(nas, true) && decision(box, true) == Place::Elsewhere, "the other spelling counts too");
    qunsetenv("NO_PROXY");
    qunsetenv("http_proxy");

    // A VPN comes and goes without a word from the system.
    const auto moves = [&](const QUrl& url, const QString& address) { names.insert(url.host(), { address }); };
    moves(publicName, "100.64.0.7");
    require(allowed(publicName), "the viewer's own server is found at home at once");
    moves(publicName, "203.0.113.7");
    require(decision(publicName) == Place::Elsewhere, "and outside again");
    require(allowed(box), "a server at home");
    moves(box, "203.0.113.9");
    require(decision(box) == Place::Elsewhere, "no longer is once its name leads outside");
    moves(box, "192.168.1.9");
    require(decision(box) == Place::Elsewhere, "a stranger seen outside does not lead home a moment later");
    names.remove(publicName.host());
    require(decision(publicName) == Place::Elsewhere, "no answer does not undo the last one");
    names.insert(publicName.host(), { "203.0.113.7", "2001:db8::7" });
    HomeNetwork::setApprovedServers({ mixed, own });
    require(allowed(mixed), "an approved server can have both kinds of address in the same cached reply");
    HomeNetwork::setLookup([](const QString&, QObject *, auto) { });
    std::optional<bool> changed;
    HomeNetwork::playbackHome(own, false, qApp, [&](Place place) { changed = place == Place::Home; });
    HomeNetwork::networkChanged();
    SpoolTests::waitUntil([&] { return changed.has_value(); }, "a network change releases the lookup");
    require(*changed, "network changes preserve approval");

    // Compare event order, not elapsed time. Only approved playback
    // should have started by the time the slow name service answers.
    const auto replied = std::make_shared<bool>(false);
    HomeNetwork::setLookup([host = own.host(), replied](const QString& name, QObject *context, auto found) {
        if (name == host) {
            QTimer::singleShot(2500, Qt::PreciseTimer, context, [replied, found] {
                QHostInfo answer;
                answer.setAddresses({ QHostAddress("203.0.113.7") });
                found(answer);
                *replied = true;
            });
        }
    });
    std::optional<bool> unknown;
    HomeNetwork::playbackHome(other, false, qApp, [&](Place place) { unknown = place == Place::Home; });
    bool startedFirst = false;
    HomeNetwork::playbackHome(own, false, qApp, [&](Place place) { startedFirst = place == Place::Home && !*replied; });
    SpoolTests::waitUntil([&] { return *replied; }, "the slow name service answers");
    require(startedFirst && !unknown, "approved playback leaves the longer DNS wait early");
    require(!allowed(own), "once known, a public address stands in when the next answer is late");
    SpoolTests::waitUntil([&] { return unknown.has_value(); }, "the unapproved name times out");
    require(!*unknown, "an unapproved silent name stays restricted");
    HomeNetwork::setApprovedServers({});
    answerNames();
}

} // namespace

SPOOL_TEST_MAIN("home-network")
try {
    QCoreApplication app(argc, argv);
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    qunsetenv("http_proxy");
    qunsetenv("all_proxy");
    qunsetenv("ALL_PROXY");
    answerNames();
    names = { { "router.evil.test", { "192.168.1.1" } }, { "self.evil.test", { "127.0.0.1" } },
        { "both.evil.test", { "203.0.113.7", "fd00::1" } }, { "mapped.evil.test", { "::ffff:10.0.0.7" } },
        { "tailnet.evil.test", { "100.101.102.103" } }, { "films.test", { "203.0.113.7", "2001:db8::7" } },
        { "nas.home.test", { "192.168.1.20" } } };

    compareHomeRanges();
    qputenv("http_proxy", "http://127.0.0.1:9");
    qputenv("no_proxy", "nas.home.test");
    require(place("http://nas.home.test/a.png") == Place::Home && !mayFetch("http://nas.home.test/a.png"),
        "a home name bypassed by Qt stays protected even with http_proxy");
    qunsetenv("http_proxy");
    qunsetenv("no_proxy");

    for (const char *host : { "router", "self", "both", "mapped", "tailnet" })
        require(place(QStringLiteral("http://%1.evil.test/x").arg(host)) == Place::Home,
            std::string("a name that leads home is found out: ") + host);
    require(place("http://films.test/x") == Place::Elsewhere, "a public name leads elsewhere");
    require(place("http://gone.test/x") == Place::Unknown, "a name nobody knows leads nowhere known");

    playbackHomeDecisions();

    // A VPN moves a name, and no system tells of it. Pictures live with an
    // answer of a minute ago, a film and a password do not.
    const auto placed = [](const QString& url, HomeNetwork::Purpose purpose) {
        const auto result = HomeNetwork::locate(QUrl(url), purpose);
        SpoolTests::waitUntil([&] { return result.isFinished(); }, "a name is placed for a purpose");
        return result.result();
    };
    names["moving.test"] = names["nas"] = QStringList { "192.168.1.20" };
    require(placed("http://moving.test/film", HomeNetwork::Purpose::Playback) == Place::Home
            && placed("http://nas", HomeNetwork::Purpose::SignIn) == Place::Home,
        "both names stand at home first");
    names["moving.test"] = names["nas"] = QStringList { "203.0.113.20" };
    require(placed("http://moving.test/film", HomeNetwork::Purpose::Playback) == Place::Elsewhere,
        "a film does not go by an old answer that its host is at home");
    require(placed("http://nas", HomeNetwork::Purpose::SignIn) == Place::Elsewhere,
        "nor is a password sent without a question on the word of one");
    names["nas"] = QStringList { "192.168.1.20" };
    require(placed("http://nas", HomeNetwork::Purpose::SignIn) == Place::Home,
        "a server that is home again needs no question");

    // Every spelling QUrl takes, as written and as a name service may answer.
    struct Spelling {
        const char *host;
        bool home;
    };
    for (const auto& [host, home] :
        std::initializer_list<Spelling> { { "192.168.1.1", true }, { "192.168.257", true }, { "127.1", true },
            { "10.7", true }, // short
            { "2130706433", true }, { "3232235777", true }, // decimal
            { "0177.0.0.1", true }, { "0300.0250.1.1", true }, { "000000000000177.1", true }, // octal
            { "0x7f.1", true }, { "0XC0A80101", true }, { "0xc0.0xA8.0x1.0x1", true }, // hexadecimal
            { "127.0.0.1.", true }, { "127.1.", true }, { "0x7f000001.", true }, // trailing dot
            { "LOCALHOST", true }, { "Media.LOCAL.", true }, { "a.LocalHost.", true }, // upper case
            { "\uff11\uff12\uff17.0.0.1", true }, { "192\u3002168\uff0e1.1", true }, // full width
            { "\uff4cocalhost", true }, { "%31%32%37.0.0.1", true }, { "127%2e1", true }, { "%6cocalhost", true },
            { "0", true }, { "0.0.0.0", true }, { "0.0.0.1", true }, { "[::]", true }, { "[::1]", true }, // zero
            { "[::ffff:10.0.0.7]", true }, { "[::FFFF:C0A8:101]", true }, { "[0:0:0:0:0:ffff:7f00:1]", true }, // mapped
            { "[::ffff:0.0.0.0]", true }, { "[::127.0.0.1]", true }, { "[::c0a8:101]", true }, // compatible
            { "[64:ff9b::a00:7]", true }, { "[64:ff9b::192.168.1.1]", true }, // NAT64
            { "[64:ff9b:1::192.168.1.1]", true }, { "[64:ff9b:1:7::a00:7]", true }, // a network's own NAT64
            { "[::ffff:0:192.168.1.1]", true }, // translated
            { "[2002:c0a8:101::]", true }, { "[2002:7f00:1::1]", true }, // 6to4
            { "[fe80::1%25eth0]", true }, { "[fe80::1%251]", true }, { "[fd00::1%25lan]", true }, { "[ff02::1]", true },
            { "203.0.113.7", false }, { "3405803783", false }, { "0xcb.0.0x71.7", false }, { "0313.0.0161.7.", false },
            { "[2001:db8::7]", false }, { "[::ffff:203.0.113.7]", false }, { "[::203.0.113.7]", false },
            { "[64:ff9b::203.0.113.7]", false }, { "[64:ff9b:1::203.0.113.7]", false },
            { "[::ffff:0:203.0.113.7]", false }, { "[2002:cb00:7107::1]", false }, { "[2001:db8::7f00:1]", false } }) {
        const QString written = QStringLiteral("http://%1:8096/a.png").arg(QString::fromUtf8(host));
        const QUrl url(written);
        asked.clear();
        require(url.isValid() && HomeNetwork::localHost(url) == home
                && place(written) == (home ? Place::Home : Place::Elsewhere) && mayFetch(written) != home
                && follows("http://203.0.113.7/a", written) != home && asked.isEmpty(),
            std::string("judged as written, without a lookup: ") + host);
        if (QHostAddress address; address.setAddress(url.host())) {
            names.insert("spelled.test", { address.toString() });
            answerNames(); // Forgets the previous one.
            require(mayFetch("http://spelled.test/a.png") != home, std::string("judged as looked up: ") + host);
        }
    }
    for (const char *host : { "", ".", "[]", "127.0.0.1..", "[::1", "%00", "127.0.0.1%00.films.test" })
        require(!mayFetch(QStringLiteral("http://%1/a.png").arg(host)), std::string("no host at all: ") + host);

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
            && !follows("http://films.test/a", "http://localhost/reboot")
            && !follows("http://films.test/a", "http://gone.test/a"),
        "a redirect does not lead from the internet to a device at home, or to a name that cannot be found");
    require(follows("http://nas.home.test:8096/a", "http://192.168.1.20:9000/a"),
        "a server at home may send on to another device at home");
    require(follows("http://films.test/a", "http://nas.home.test:8096/a"), "and anyone to the viewer's own server");

    asked.clear();
    answerNames();
    for (int i = 0; i < 12; ++i)
        require(!mayFetch("http://missing.test/poster"), "a failed lookup sends no request");
    require(asked.size() == 1, "one failure covers the whole row");

    class SlowProxy final : public QNetworkProxyFactory {
    public:
        QSemaphore started, resume;
        QStringList paths;
        QSet<QThread *> workers;
        QList<QNetworkProxy> queryProxy(const QNetworkProxyQuery& query) override
        {
            paths.append(query.url().path());
            workers.insert(QThread::currentThread());
            started.release();
            resume.tryAcquire(1, SpoolTests::kHangGuardMs);
            return { QNetworkProxy::NoProxy };
        }
    };
    auto *slow = new SlowProxy;
    QNetworkProxyFactory::setApplicationProxyFactory(slow);
    const QUrl uncached("http://films.test/uncached");
    const auto routing = HomeNetwork::locate(uncached);
    const auto second = HomeNetwork::locate(uncached);
    require(slow->started.tryAcquire(1, SpoolTests::kHangGuardMs), "the proxy lookup started");
    for (const char *host : { "127.0.0.1", "[::1]", "localhost" }) {
        bool direct = false;
        QObject context;
        HomeNetwork::playbackProxy(QUrl(QStringLiteral("http://%1/movie").arg(host)), &context,
            [&](const QNetworkProxy& route) { direct = route.type() == QNetworkProxy::NoProxy; });
        require(direct, "loopback playback never queues behind a blocked proxy lookup");
    }
    HomeNetwork::networkChanged();
    const bool released = routing.isFinished() && second.isFinished();
    slow->resume.release();
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    require(released && routing.result() == Place::Unknown && second.result() == Place::Unknown,
        "a network change immediately releases callers still waiting for a route");

    slow = new SlowProxy;
    QNetworkProxyFactory::setApplicationProxyFactory(slow);
    const auto stalled = HomeNetwork::locate(uncached);
    require(slow->started.tryAcquire(1, SpoolTests::kHangGuardMs), "the system proxy stalls");
    const bool bounded = SpoolTests::waitForCondition([&] { return stalled.isFinished(); }, 6000);
    const auto retry = HomeNetwork::locate(uncached);
    const auto next = HomeNetwork::locate(QUrl("http://films.test/next"), HomeNetwork::Purpose::Artwork);
    const bool skipped = next.isFinished() && next.result() == Place::Unknown;
    slow->resume.release();
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    require(skipped, "a hung proxy does not cost another timeout for each poster in the row");
    require(bounded && stalled.result() == Place::Unknown && retry.isFinished() && retry.result() == Place::Unknown,
        "a stalled proxy releases the guard as Unknown, even for a poster resuming its fetch");

    HomeNetwork::networkChanged();
    slow = new SlowProxy;
    QNetworkProxyFactory::setApplicationProxyFactory(slow);
    // A picture can be requested on a worker that goes away before Qt
    // returns its answer. The application must still deliver the result.
    QFuture<Place> first;
    auto *caller = QThread::create([&] { first = HomeNetwork::locate(QUrl("http://films.test/first")); });
    caller->start();
    require(caller->wait(SpoolTests::kHangGuardMs), "the poster caller exits before the route is ready");
    delete caller;
    require(slow->started.tryAcquire(1, SpoolTests::kHangGuardMs), "the first poster is routing");
    const auto poster = HomeNetwork::locate(QUrl("http://films.test/poster"));
    const QUrl film("http://films.test/film");
    const auto shared = HomeNetwork::locate(film);
    bool routed = false;
    HomeNetwork::playbackProxy(film, &app, [&](const QNetworkProxy&) { routed = true; });
    slow->resume.release(3);
    SpoolTests::waitUntil([&] { return first.isFinished() && poster.isFinished() && shared.isFinished() && routed; },
        "the film and both pictures get their routes");
    require(slow->workers.size() == 1 && !QThreadPool::globalInstance()->contains(*slow->workers.begin()),
        "only one dedicated worker queries the proxy factory");
    require(slow->paths == QStringList { "/first", "/film", "/poster" },
        "even a shared film route moves ahead of waiting posters");
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);

    // The old network can still answer after the new one is in use.
    std::function<void(const QHostInfo&)> late;
    HomeNetwork::setLookup([&](const QString&, QObject *, auto found) { late = std::move(found); });
    const auto previous = HomeNetwork::locate(QUrl("http://films.test"));
    SpoolTests::waitUntil([&] { return bool(late); }, "the old network starts its lookup");
    const auto oldAnswer = std::exchange(late, {});
    HomeNetwork::networkChanged();
    SpoolTests::waitUntil([&] { return previous.isFinished(); }, "the old network releases its callers");
    require(previous.isFinished() && previous.result() == Place::Unknown,
        "the network change releases callers waiting on the old network");
    const auto current = HomeNetwork::locate(QUrl("http://films.test"));
    SpoolTests::waitUntil([&] { return bool(late); }, "the new network starts its lookup");
    QHostInfo reply;
    reply.setAddresses({ QHostAddress::LocalHost });
    oldAnswer(reply);
    require(!current.isFinished() && !HomeNetwork::locate(QUrl("http://films.test")).isFinished(),
        "an answer from the old network neither settles nor answers for this one");
    reply.setAddresses({ QHostAddress(QStringLiteral("203.0.113.7")) });
    late(reply);
    SpoolTests::waitUntil([&] { return current.isFinished(); }, "the current network answers");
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
    for (const char *address : { "192.168.1.20", "100.101.102.103", "[fd00::20]" }) {
        const auto url = QStringLiteral("http://%1:8096").arg(QLatin1String(address));
        QNetworkProxy::setApplicationProxy({ QNetworkProxy::Socks5Proxy, QStringLiteral("127.0.0.1"), 9 });
        HomeNetwork::networkChanged();
        require(placed(url, HomeNetwork::Purpose::SignIn) == Place::Elsewhere,
            std::string("a password for an address at home is not sent through a proxy unasked: ") + address);
        QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
        HomeNetwork::networkChanged();
        require(placed(url, HomeNetwork::Purpose::SignIn) == Place::Home && asked.isEmpty(),
            std::string("without a proxy nothing is asked: ") + address);
    }
    QNetworkProxy::setApplicationProxy({ QNetworkProxy::HttpProxy, "127.0.0.1", 9, "viewer" });
    require(placed("http://127.0.0.1:8096", HomeNetwork::Purpose::SignIn) == Place::Home,
        "this device is never reached through a proxy");
    require(mayFetch("http://films.test/other.png") && asked.isEmpty(),
        "Qt can fetch a picture through a proxy with a user name");
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    qputenv("ALL_PROXY", "socks5h://127.0.0.1:9");
    require(!mayFetch("http://nas-proxy.test/a.png") && !asked.isEmpty(),
        "a player-only proxy cannot bypass the check for a direct Qt request");
    qunsetenv("ALL_PROXY");

    std::cout << "home-network: names, proxies, own servers and redirects passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "spool-test-require: " << error.what() << '\n';
    return 1;
}
