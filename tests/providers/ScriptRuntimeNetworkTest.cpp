#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "provider/LanProbe.h"
#include "provider/ScriptBridge.h"
#include "provider/ScriptRuntime.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QPointer>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <utility>

namespace {
using SpoolTests::require;

template <typename T> void rejects(QCoro::Task<T> task, const char *code)
{
    try {
        QCoro::waitFor(std::move(task));
    } catch (const std::exception& error) {
        require(QByteArray(error.what()) == code, "operation returns the expected stable error");
        return;
    }
    require(false, "operation should reject");
}

// What a source was told before it left still reaches its server.
void leavingSources()
{
    using namespace Spool;
    QTemporaryDir directory;
    QFile module(directory.filePath("leaving.mjs"));
    require(module.open(QIODevice::WriteOnly) && module.write(R"JS(
export function createSource(config, source) {
    const ask = (host, what) => host.http(config.origin + '/' + config.name + '/' + what).then(() => ({}));
    const poll = () => source.delay(10).then(() => ask(source, 'poll')).then(poll);
    return {
        begin() { poll(); return {}; },
        read(args, host) { return ask(host, 'read'); },
        report(args, host) { return ask(args.own ? source : host, args.event + '/' + args.itemId); },
        signOut(args, host) { return ask(host, 'signOut'); }
    };
}
)JS") > 0,
        "the source is written");
    module.close();
    QTcpServer server;
    require(server.listen(QHostAddress::LocalHost), "the server listens");
    QStringList asked;
    QSet<QString> holds;
    QHash<QString, QPointer<QTcpSocket>> held;
    const auto answer = [](QTcpSocket *socket) {
        socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\n{}");
        socket->disconnectFromHost();
    };
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        while (QTcpSocket *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                const QString what = QString::fromLatin1(socket->readAll().split(' ').value(1)).mid(1);
                asked.append(what);
                if (holds.contains(what))
                    held.insert(what, socket);
                else
                    answer(socket);
            });
        }
    });
    const auto release = [&](const QString& what) {
        require(held.value(what), "the request was not given up");
        answer(held.take(what));
    };
    const auto wait
        = [](const auto& predicate, const char *message) { require(SpoolTests::waitForEvent(predicate), message); };
    const QUrl origin(QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
    ScriptRuntime runtime(module.fileName(), {});
    const auto add
        = [&](const QString& name, const QString& token = {}, const std::shared_ptr<std::atomic_bool>& approval = {}) {
              QCoro::waitFor(
                  runtime.addSource(name, { { "origin", origin.toString() }, { "name", name }, { "token", token } },
                      { origin }, {}, false, approval));
          };
    const auto tell = [&](const QString& name, const QString& event, const QString& item, bool own = false) {
        return runtime.call(name, "report", { { "event", event }, { "itemId", item }, { "own", own } });
    };

    add("x");
    add("y");
    QCoro::waitFor(runtime.call("x", "begin"));
    wait([&] { return asked.contains("x/poll"); }, "the source looks for changes by itself");
    holds = { "x/progress/film", "x/stop/film", "x/read", "y/stop/film" };
    auto progress = tell("x", "progress", "film");
    auto stop = tell("x", "stop", "film");
    auto read = runtime.call("x", "read");
    auto other = tell("y", "stop", "film", true);
    wait([&] { return held.size() == 3; }, "the server is asked");
    runtime.removeSource("x", true);
    runtime.removeSource("y", true);
    rejects(std::move(read), "source_removed");
    rejects(runtime.call("x", "read"), "source_unavailable");
    SpoolTests::waitForEvent([] { return false; }, 100);
    const auto polls = asked.count("x/poll");
    SpoolTests::waitForEvent([] { return false; }, 200);
    require(asked.count("x/poll") == polls, "a source that leaves looks no further");
    require(!asked.contains("x/stop/film"), "a stop follows the report before it");
    release("y/stop/film");
    QCoro::waitFor(std::move(other));
    wait([&] { return asked.contains("y/signOut"); }, "each source leaves by itself");
    release("x/progress/film");
    QCoro::waitFor(std::move(progress));
    wait([&] { return held.contains("x/stop/film"); }, "then the stop goes");
    require(!asked.contains("x/signOut"), "and the sign-out waits for it");
    release("x/stop/film");
    QCoro::waitFor(std::move(stop));
    wait([&] { return asked.contains("x/signOut"); }, "the sign-out comes last");

    // A locked source starts nothing, but it still says where playback stopped.
    const auto approval = std::make_shared<std::atomic_bool>(true);
    add("locked", {}, approval);
    auto last = tell("locked", "stop", "film");
    approval->store(false);
    rejects(runtime.call("locked", "signOut"), "account_locked");
    rejects(runtime.callMediaPage("locked", "items", {}, PlaybackPlaceScope), "account_locked");
    runtime.removeSource("locked", true);
    QCoro::waitFor(std::move(last));
    wait([&] { return asked.contains("locked/signOut"); }, "the leaving source can sign out after the stop");

    // The server gave the same token to the sign-in that came after.
    add("old", "token");
    holds = { "old/stop/film" };
    last = tell("old", "stop", "film");
    wait([&] { return held.contains("old/stop/film"); }, "the stop is on its way");
    runtime.removeSource("old", true);
    add("new", "token");
    release("old/stop/film");
    QCoro::waitFor(std::move(last));
    QCoro::waitFor(runtime.call("new", "read"));
    runtime.removeSource("new", true);
    wait([&] { return asked.contains("new/signOut"); }, "the sign-in in use can end");
    require(!asked.contains("old/signOut"), "but the old one does not end it");
}

void plexSessions()
{
    using namespace Spool;
    QTcpServer cloud, first, second, backup, alternate1, alternate2, alternate3, unapproved;
    for (QTcpServer *server : { &cloud, &first, &second, &backup, &alternate1, &alternate2, &alternate3, &unapproved })
        require(server->listen(QHostAddress::LocalHost), "Plex protocol fixture listens on loopback");
    const auto origin
        = [](const QTcpServer& server) { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); };
    const QString cloudOrigin = origin(cloud), firstOrigin = origin(first);
    const QString secondOrigin = origin(second), backupOrigin = origin(backup);
    const QString unapprovedOrigin = origin(unapproved);
    bool denyGuestSwitch = false, expireGuest = false, removeFirst = false, hangFirst = false;
    int linkPolls = 0, guestSwitches = 0, deniedOriginRequests = 0;
    bool fifthOnly = false;
    quint16 provenPort = 0;
    QSet<quint16> probedPorts;
    QObject::connect(&unapproved, &QTcpServer::newConnection, &unapproved, [&] {
        ++deniedOriginRequests;
        while (QTcpSocket *socket = unapproved.nextPendingConnection())
            socket->deleteLater();
    });
    std::function<void()> onHome, onProbe;
    const auto serve = [&](QTcpServer& server, const QString& identity) {
        QObject::connect(&server, &QTcpServer::newConnection, &server, [&, identity, owner = &server] {
            while (QTcpSocket *socket = owner->nextPendingConnection()) {
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket, identity] {
                    const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                    socket->setProperty("request", request);
                    const qsizetype headerEnd = request.indexOf("\r\n\r\n");
                    if (headerEnd < 0 || socket->property("answered").toBool())
                        return;
                    int bodySize = 0;
                    QByteArray token;
                    for (QByteArray line : request.left(headerEnd).split('\n')) {
                        line = line.trimmed();
                        if (line.toLower().startsWith("content-length:"))
                            bodySize = line.mid(15).trimmed().toInt();
                        if (line.toLower().startsWith("x-plex-token:"))
                            token = line.mid(13).trimmed();
                    }
                    if (request.size() < headerEnd + 4 + bodySize)
                        return;
                    socket->setProperty("answered", true);
                    const QByteArray path = request.split(' ').value(1).split('?').front();
                    const QByteArray form = request.mid(headerEnd + 4, bodySize);
                    QByteArray body;
                    int status = 200;
                    if (identity != "cloud") {
                        probedPorts.insert(socket->localPort());
                        require(path == "/" && token.endsWith(identity == "other" ? "-other" : "-pms"),
                            "PMS probes use only the selected resource credential");
                        if (onProbe)
                            onProbe();
                        if (hangFirst && socket->localPort() == first.serverPort())
                            return;
                        if (fifthOnly && probedPorts.size() == 5)
                            provenPort = socket->localPort();
                        const auto machine
                            = fifthOnly && socket->localPort() != provenPort ? QStringLiteral("unrelated") : identity;
                        body = QJsonDocument(
                            QJsonObject { { "MediaContainer", QJsonObject { { "machineIdentifier", machine } } } })
                                   .toJson(QJsonDocument::Compact);
                    } else if (path == "/api/v2/pins/7") {
                        ++linkPolls;
                        require(token.isEmpty(), "device link poll is not authenticated with a PMS/member token");
                        body = R"({"authToken":"fixture-owner"})";
                    } else if (path == "/api/home/users") {
                        require(token == "fixture-owner", "Home roster uses retained linked credentials");
                        if (onHome)
                            onHome();
                        body
                            = R"(<MediaContainer><User id="1" title="Owner" protected="1" admin="1"/><User id="2" title="Child" protected="1" restricted="1"/><User id="3" title="Guest" protected="0" restricted="1"/></MediaContainer>)";
                    } else if (path.startsWith("/api/home/users/") && path.endsWith("/switch")) {
                        require(token == "fixture-owner" && request.startsWith("POST ")
                                && !request.left(headerEnd).contains("pin="),
                            "Home switching uses owner credential and a transient form body");
                        const QByteArray member = path.split('/').value(4);
                        if (member == "3")
                            ++guestSwitches;
                        if ((member != "3" && form != "pin=1234") || (member == "3" && denyGuestSwitch))
                            status = 401;
                        else
                            body = "<user id=\"" + member + "\" authenticationToken=\"fixture-"
                                + (member == "2"        ? "member"
                                        : member == "3" ? "guest"
                                                        : "owner")
                                + "\"/>";
                    } else if (path == "/api/v2/user") {
                        require(token == "fixture-owner" || token == "fixture-member" || token == "fixture-guest",
                            "plex.tv identity never receives a resource token");
                        if (expireGuest && token == "fixture-guest")
                            status = 401;
                        else
                            body = QJsonDocument(
                                QJsonObject { { "id",
                                                  token == "fixture-owner"        ? 1
                                                      : token == "fixture-member" ? 2
                                                                                  : 3 },
                                    { "title", "Fixture viewer" }, { "restricted", token != "fixture-owner" } })
                                       .toJson();
                    } else if (path == "/api/v2/resources") {
                        require(token == "fixture-owner" || token == "fixture-member" || token == "fixture-guest",
                            "accessible resources are requested under the selected member");
                        QJsonArray resources;
                        if (!removeFirst || token == "fixture-owner")
                            resources.append(QJsonObject { { "provides", "server" }, { "clientIdentifier", "machine" },
                                { "name", "First" }, { "accessToken", QString::fromLatin1(token) + "-pms" },
                                { "connections",
                                    QJsonArray { QJsonObject { { "uri", firstOrigin }, { "local", true } },
                                        QJsonObject { { "uri", backupOrigin } },
                                        QJsonObject { { "uri", origin(alternate1) } },
                                        QJsonObject { { "uri", origin(alternate2) } },
                                        QJsonObject { { "uri", origin(alternate3) } },
                                        QJsonObject { { "uri", unapprovedOrigin } } } } });
                        resources.append(QJsonObject { { "provides", "server" }, { "clientIdentifier", "other" },
                            { "name", "Second" }, { "accessToken", QString::fromLatin1(token) + "-other" },
                            { "connections", QJsonArray { QJsonObject { { "uri", secondOrigin } } } } });
                        body = QJsonDocument(resources).toJson();
                    } else {
                        ++deniedOriginRequests;
                        require(false, "Plex fixture received an unexpected protocol route");
                    }
                    socket->write("HTTP/1.1 " + QByteArray::number(status) + (status == 200 ? " OK" : " Unauthorized")
                        + "\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n"
                        + body);
                    socket->disconnectFromHost();
                });
            }
        });
    };
    serve(cloud, "cloud");
    serve(first, "machine");
    serve(second, "other");
    serve(backup, "machine");
    serve(alternate1, "machine");
    serve(alternate2, "machine");
    serve(alternate3, "machine");
    ScriptRuntime::NetworkHooks hooks;
    hooks.network = [](QNetworkAccessManager *manager) { manager->setProxy(QNetworkProxy::NoProxy); };
    ScriptRuntime plex(SpoolTests::fixturePath("tests/providers/fixtures/plex-network.mjs"), {}, hooks);
    const QVariantMap offers { { "accountActivation", true }, { "originGrants", true }, { "httpMetadata", true } };
    const QList<QUrl> approved { QUrl(cloudOrigin), QUrl(firstOrigin), QUrl(secondOrigin), QUrl(backupOrigin),
        QUrl(origin(alternate1)), QUrl(origin(alternate2)), QUrl(origin(alternate3)) };
    QHash<QString, QVariantMap> credentials;
    QObject::connect(&plex, &ScriptRuntime::event, &plex,
        [&](const QString& source, const QString& type, const QVariantMap& payload) {
            if (type == "configuration")
                credentials[source].insert(payload);
        });
    const auto add = [&](const QString& id, QVariantMap config, bool draft = false) {
        config.insert("fixtureEndpoint", cloudOrigin);
        QCoro::waitFor(plex.addSource(id, config, approved, offers, draft));
    };
    const auto call = [&](const QString& id, const QString& method, QVariantMap args = {}) {
        return QCoro::waitFor(plex.call(id, method, args));
    };
    const auto activation = [](QString reason, QVariantMap answers = {}) {
        QVariantMap value { { "reason", reason }, { "lastUsed", true } };
        if (!answers.isEmpty())
            value.insert("answers", answers);
        return value;
    };
    QCoro::waitFor(plex.addSource("link", { { "fixtureEndpoint", cloudOrigin } }, { QUrl(cloudOrigin) }, offers, true));
    const auto linked = call("link", "pinPoll", { { "id", "7" } });
    require(
        linked.value("homeUsers").toList().size() == 3 && !linked.value("user").toMap().contains("linkedAccountToken"),
        "actual provider lists Home without publishing linked credentials to QML");
    rejects(plex.call("link", "homeSelect", { { "userId", "2" }, { "pin", "wrong" } }), "invalid_pin");
    const auto chosen = call("link", "homeSelect", { { "userId", "2" }, { "pin", "1234" } });
    require(chosen.value("servers").toList().size() == 2
            && !chosen.value("servers").toList().front().toMap().contains("token"),
        "actual member resource chooser exposes no resource credential");
    // With no approved address, older bundles report an unreachable server.
    // Newer ones distinguish an origin refusal from a failed network probe.
    try {
        call("link", "connect", { { "serverId", "machine" } });
        require(false, "connecting without an approved origin must fail");
    } catch (const std::exception& error) {
        const QByteArray code(error.what());
        require(code == "server_unreachable" || code == "origin_denied", "unapproved PMS cannot be reached");
    }
    require(probedPorts.isEmpty() && !credentials.contains("link"),
        "fresh Home sign-in starts cloud-only and cannot send member credentials to unapproved PMS origins");
    QCoro::waitFor(plex.grantOrigins("link",
        { QUrl(firstOrigin), QUrl(backupOrigin), QUrl(origin(alternate1)), QUrl(origin(alternate2)),
            QUrl(origin(alternate3)) }));
    // A successful early reply may legitimately end the race. Only the
    // fifth address proves the requested identity on this first connection.
    fifthOnly = true;
    const auto firstAccount = call("link", "connect", { { "serverId", "machine" } });
    fifthOnly = false;
    require(firstAccount.value("account") == "2@machine" && !firstAccount.contains("configuration")
            && credentials.value("link").value("token") == "fixture-member-pms",
        "native credential event, not UI completion, retains the member resource credential");
    require(probedPorts.size() == 5 && deniedOriginRequests == 0
            && credentials.value("link").value("server").toUrl().port() == provenPort,
        "bounded provider workers probe every approved candidate beyond the native four-request budget without "
        "expanding grants");
    const QVariantMap savedFirst = credentials.value("link");
    QCoro::waitFor(plex.grantOrigins("link", { QUrl(secondOrigin) }));
    call("link", "connect", { { "serverId", "other" } });
    const QVariantMap savedSecond = credentials.value("link");
    require(savedFirst.value("linkedAccountToken") == "fixture-owner"
            && savedFirst.value("activeAccountToken") == "fixture-member"
            && savedSecond.value("token") == "fixture-member-other",
        "two servers retain one linked/member chain but distinct server credentials");
    plex.removeSource("link");
    add("restart", savedSecond);
    require(call("restart", "activate", activation("startup")).value("pick").toMap().value("kind") == "homePin",
        "protected restored member stays private until its PIN");
    rejects(plex.call("restart", "activate", activation("startup", { { "pin", "wrong" } })), "invalid_pin");
    call("restart", "activate", activation("startup", { { "pin", "1234" } }));
    require(credentials.value("restart").value("token") == "fixture-member-other",
        "protected bad PIN remains retryable and restores only its selected server credential");
    add("another", { { "setupAccount", savedFirst }, { "setupContext", QVariantMap { { "purpose", "addProfile" } } } },
        true);
    require(call("another", "setupResume").value("homeUsers").toList().size() == 3,
        "another profile uses retained owner link through native HTTP");
    call("another", "homeSelect", { { "userId", "3" }, { "pin", "" } });
    call("another", "connect", { { "serverId", "machine" } });
    const QVariantMap guest = credentials.value("another");
    require(linkPolls == 1 && guest.value("token") == "fixture-guest-pms"
            && guest.value("linkedAccountToken") == "fixture-owner",
        "multiple watching profiles use one device link without an owner PMS fallback");
    add("guest", guest);
    const int switched = guestSwitches;
    call("guest", "activate", activation("startup"));
    require(guestSwitches == switched, "unprotected restart reuses retained member credential");
    expireGuest = true;
    denyGuestSwitch = true;
    add("expired", guest);
    rejects(plex.call("expired", "activate", activation("switch")), "http_401");
    require(!credentials.contains("expired") && !call("expired", "describe").contains("artwork"),
        "unprotected expired session requests reauthentication without PIN loop or credential overwrite");
    expireGuest = false;
    denyGuestSwitch = false;
    removeFirst = true;
    add("permission", guest);
    rejects(plex.call("permission", "activate", activation("switch")), "permission_denied");
    require(!call("permission", "describe").contains("artwork") && !credentials.contains("permission"),
        "loss of member access fails closed even while owner/server credentials are retained");
    removeFirst = false;
    QVariantMap recover = savedFirst;
    recover["server"] = firstOrigin;
    recover["connections"]
        = QVariantList { QVariantMap { { "uri", firstOrigin } }, QVariantMap { { "uri", backupOrigin } } };
    add("stable", recover);
    call("stable", "activate", activation("linked"));
    require(credentials.value("stable").value("server") == firstOrigin,
        "server selection preserves preferred approved identity despite parallel replies");
    hangFirst = true;
    add("recover", recover);
    QElapsedTimer timer;
    timer.start();
    call("recover", "activate", activation("linked"));
    require(timer.elapsed() < 7000 && credentials.value("recover").value("server") == backupOrigin,
        "approved backup proves the same PMS identity within the bounded probe deadline");
    add("cancel", recover);
    onProbe = [&] { plex.cancelScope("cancel", "selection"); };
    rejects(plex.call("cancel", "activate", activation("linked"), "selection"), "action_cancelled");
    onProbe = {};
    require(!credentials.contains("cancel") && deniedOriginRequests == 0,
        "cancelled activation and newly advertised unapproved origin never commit or expand access");
    hangFirst = false;
    add("cancelHome", savedFirst);
    onHome = [&] { plex.cancelScope("cancelHome", "home"); };
    rejects(plex.call("cancelHome", "activate", activation("switch"), "home"), "action_cancelled");
    onHome = {};
    require(!credentials.contains("cancelHome"), "cancelled Home roster cannot resume retained credentials");
}
} // namespace

SPOOL_TEST_MAIN("script-runtime-network")
{
    QCoreApplication app(argc, argv);
    using namespace Spool;
    const auto up = QNetworkInterface::IsUp | QNetworkInterface::IsRunning;
    const auto targets = lanProbeTargets({ { "docker0", up, QHostAddress("172.17.0.1"), 16 },
        { "tun0", up | QNetworkInterface::IsPointToPoint, QHostAddress("10.1.1.2"), 24 },
        { "eth0", up, QHostAddress("192.168.2.51"), 24 }, { "wlan0", up, QHostAddress("169.254.3.4"), 16 },
        { "public", up, QHostAddress("8.8.8.8"), 24 }, { "ipv6", up, QHostAddress("fd00::1"), 64 } });
    require(targets.size() == 509 && targets.front() == QHostAddress::LocalHost,
        "two preferred private networks each have at most 254 targets plus local host");
    require(targets.contains(QHostAddress("192.168.2.51")) && targets.contains(QHostAddress("169.254.3.4")),
        "own addresses remain discoverable");
    for (const auto& address : targets)
        require(address == QHostAddress::LocalHost || address.toString().startsWith("192.168.2.")
                || address.toString().startsWith("169.254.3."),
            "physical LAN ranks before tunnels and containers");
    require(lanProbeTargets({}).isEmpty(), "no interfaces means no localhost probe");
    require(
        lanProbeTargets({ { "public", up, QHostAddress("8.8.8.8"), 24 }, { "ipv6", up, QHostAddress("fd00::1"), 64 } })
            .isEmpty(),
        "public and IPv6 addresses never become targets");
    require(lanProbeTargets({ { "small", up, QHostAddress("192.168.1.5"), 30 } })
            == QList<QHostAddress> { QHostAddress::LocalHost, QHostAddress("192.168.1.5"),
                QHostAddress("192.168.1.6") },
        "small subnet probing does not escape its configured prefix");

    QTcpServer server;
    require(server.listen(QHostAddress::LocalHost), "loopback server starts");
    const QString origin = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    int requests = 0;
    int gatewayReads = 0;
    int staleReads = 0;
    constexpr qsizetype probeConcurrency = 4;
    QList<QTcpSocket *> dripSockets;
    QList<QTimer *> dripTimers;
    std::function<void()> onDripBatch;
    QObject::connect(&server, &QTcpServer::newConnection, &app, [&] {
        while (auto *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::disconnected, socket, [socket] {
                if (!socket->property("drip").toBool())
                    socket->deleteLater();
            });
            const auto readRequest = [&, socket] {
                QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                socket->setProperty("request", request);
                if (!request.contains("\r\n\r\n") || socket->property("answered").toBool())
                    return;
                socket->setProperty("answered", true);
                ++requests;
                require(!request.contains("Cookie:") && !request.contains("Authorization:"),
                    "probe never sends credentials or cached cookies");
                if (request.startsWith("GET /warm ")) {
                    socket->setProperty("request", QByteArray());
                    socket->setProperty("answered", false);
                    socket->setProperty("warm", true);
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
                    return;
                }
                if (request.startsWith("GET /idle ")) {
                    ++staleReads;
                    if (socket->property("warm").toBool()) {
                        socket->abort();
                        return;
                    }
                }
                if (request.startsWith("GET /lost ")) {
                    socket->abort();
                    return;
                }
                const bool drip = request.startsWith("GET /drip ");
                if (drip || request.startsWith("GET /hold ")) {
                    socket->setProperty("drip", true);
                    dripSockets.append(socket);
                    require(dripSockets.size() <= probeConcurrency, "incomplete replies occupy at most four slots");
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: 10000\r\n\r\nx");
                    if (drip) {
                        auto *timer = new QTimer(socket);
                        dripTimers.append(timer);
                        QObject::connect(timer, &QTimer::timeout, socket, [socket] { socket->write("x"); });
                        QObject::connect(socket, &QTcpSocket::disconnected, timer, &QTimer::stop);
                        timer->start(40);
                    }
                    if (dripSockets.size() == probeConcurrency) {
                        require(std::all_of(dripSockets.cbegin(), dripSockets.cend(),
                                    [](const QTcpSocket *peer) {
                                        return peer->state() == QAbstractSocket::ConnectedState;
                                    }),
                            "four incomplete replies are in flight concurrently");
                        if (onDripBatch)
                            onDripBatch();
                    }
                    return;
                }
                QByteArray body = "public-info";
                QByteArray extra
                    = "ETag: fixture-etag\r\nX-Plex-Client-Identifier: companion\r\nSet-Cookie: secret=1\r\n";
                QByteArray status = "200 OK";
                if (request.startsWith("GET /gateway ") || (request.startsWith("GET /once ") && ++gatewayReads == 1))
                    status = "504 Gateway Timeout";
                if (request.startsWith("GET /oversized "))
                    body = QByteArray(4097, 'x');
                if (request.startsWith("GET /redirect ")) {
                    status = "302 Found";
                    extra += "Location: /must-not-follow\r\n";
                }
                if (request.startsWith("GET /dated "))
                    extra += "Date: Fri, 01 Jan 2100 00:00:00 GMT\r\n";
                if (request.startsWith("GET /cached "))
                    extra += "Date: Fri, 01 Jan 2010 00:00:00 GMT\r\nAge: 60\r\n";
                if (request.startsWith("GET /headers-large ")) {
                    extra.clear();
                    for (int i = 0; i < 16; ++i)
                        extra += "X-Field-" + QByteArray::number(i) + ": " + QByteArray(4200, 'x') + "\r\n";
                }
                socket->write("HTTP/1.1 " + status + "\r\n" + extra
                    + "Connection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            };
            QObject::connect(socket, &QTcpSocket::readyRead, socket, readRequest);
            if (socket->bytesAvailable())
                readRequest();
        }
    });

    int snapshots = 0;
    ScriptRuntime::NetworkHooks hooks;
    hooks.lanTargets = [&snapshots] {
        ++snapshots;
        return QList<QHostAddress>(40, QHostAddress(QHostAddress::LocalHost));
    };
    ScriptRuntime runtime(SpoolTests::fixturePath("tests/providers/fixtures/network.mjs"), {}, hooks);
    const QVariantMap capabilities { { "httpMetadata", true }, { "originGrants", true }, { "lanProbe", true },
        { "discovery", true } };
    QCoro::waitFor(runtime.addSource("draft", {}, { QUrl(origin) }, capabilities, true));
    QCoro::waitFor(runtime.addSource("other", {}, {}, capabilities, true));
    QCoro::waitFor(runtime.addSource("account", {}, {}, capabilities));
    QCoro::waitFor(runtime.addSource("baseline", {}, { QUrl(origin) }));
    rejects(runtime.call("baseline", "discover", { { "port", 7359 }, { "timeout", 100 } }), "unsupported_capability");
#if defined(SPOOL_APPLE_MOBILE)
    rejects(runtime.call("draft", "discover",
                { { "port", 7359 }, { "message", "spool-discovery-contract-test" }, { "timeout", 100 } }),
        "discovery_unavailable");
#else
    const auto udp = QCoro::waitFor(runtime.call(
        "draft", "discover", { { "port", 7359 }, { "message", "spool-discovery-contract-test" }, { "timeout", 100 } }));
    require(
        udp.value("array").toBool(), "UDP discovery publishes an ordinary JavaScript array usable by provider code");
#endif
    const auto http = [&](QString source, QString path, QVariantMap options = {}) {
        return runtime.call(source, "http", { { "url", origin + path }, { "options", options } });
    };
    const QVariantMap metadata { { "responseHeaders",
        QVariantList { "ETag", "X-PLEX-Client-Identifier", "missing" } } };
    require(!QCoro::waitFor(http("draft", "/")).contains("headers"), "ordinary responses have no extra headers map");
    require(!runtime.serverClockOffset("draft"), "a server that does not say its time counts as right");
    QCoro::waitFor(http("draft", "/dated"));
    QCoro::waitFor(http("draft", "/cached"));
    const qint64 ahead = QDateTime::fromString("2100-01-01T00:00:00Z", Qt::ISODate).toMSecsSinceEpoch()
        - QDateTime::currentMSecsSinceEpoch();
    require(std::abs(runtime.serverClockOffset("draft") - ahead) < 60'000 && !runtime.serverClockOffset("other")
            && !runtime.serverClockOffset("missing"),
        "each server's own clock is known, and a cache's older answer does not count");
    const auto headers = QCoro::waitFor(http("draft", "/", metadata)).value("headers").toMap();
    require(headers == QVariantMap { { "etag", "fixture-etag" }, { "x-plex-client-identifier", "companion" } },
        "only requested present headers are returned with lowercase names");
    for (const QString& operation : QStringList {
             "played", "report", "progress", "downloadRelease", "remoteCommand", "collectionMove", "sourceHttp" }) {
        const auto write = [&](const QString& path) {
            QVariantMap options;
            if (operation == "sourceHttp" || operation == "collectionMove")
                options.insert("retry", false);
            return runtime.call("draft", operation, { { "url", origin + path }, { "options", options } });
        };
        const int before = requests;
        require(QCoro::waitFor(write("/gateway")).value("status").toInt() == 504 && requests == before + 1,
            "a quick 504 never replays a write made with GET");
        rejects(write("/lost"), "network_error");
        require(requests == before + 2, "even Qt cannot repeat a GET write after losing the answer");
    }
    const auto container = QCoro::waitFor(runtime.call("draft", "collectionMove", { { "url", origin + "/once" } }));
    require(container.value("status").toInt() == 200 && gatewayReads == 2,
        "a collection permission read can recover before the edit");
    for (const bool single : { false, true }) {
        const auto read = [&](const QString& path) {
            return runtime.call("draft", single ? "items" : "resolve", { { "url", origin + path } },
                single ? QString(SingleTryScope) : QString());
        };
        gatewayReads = 0;
        const auto status = QCoro::waitFor(read("/once")).value("status").toInt();
        QCoro::waitFor(read("/warm"));
        staleReads = 0;
        const int idleStatus = QCoro::waitFor(read("/idle")).value("status").toInt();
        require(status == (single ? 504 : 200) && gatewayReads == (single ? 1 : 2),
            "only ordinary reads retry a quick 504");
        require(idleStatus == 200 && staleReads == 2,
            "reads recover a closed keep-alive connection even in single-try scope");
    }
    const int beforeInvalid = requests;
    rejects(http("baseline", "/", metadata), "unsupported_capability");
    rejects(http("draft", "/", { { "responseHeaders", QVariantList { "Set-Cookie" } } }), "header_denied");
    rejects(http("draft", "/", { { "responseHeaders", QVariantList { "Set-Cookie2" } } }), "header_denied");
    rejects(http("draft", "/", { { "responseHeaders", QVariantList { "bad\r\nname" } } }), "header_denied");
    rejects(http("draft", "/", { { "responseHeaders", QVariantList { "etag\n" } } }), "header_denied");
    rejects(http("draft", "/", { { "responseHeaders", QVariantList(17, "etag") } }), "header_denied");
    require(requests == beforeInvalid, "invalid header options reject before network work");
    QVariantList largeHeaders;
    for (int i = 0; i < 16; ++i)
        largeHeaders.append(QStringLiteral("x-field-%1").arg(i));
    rejects(http("draft", "/headers-large", { { "responseHeaders", largeHeaders } }), "response_limit");

    rejects(http("account", "/"), "request_denied");
    rejects(runtime.grantOrigins("account", { QUrl(origin + "/path") }), "origin_denied");
    rejects(runtime.grantOrigins("account", { QUrl("http://user@127.0.0.1") }), "origin_denied");
    rejects(runtime.grantOrigins("account", { QUrl("*") }), "origin_denied");
    rejects(runtime.grantOrigins("account", { QUrl("ws://127.0.0.1") }), "origin_denied");
    rejects(runtime.grantOrigins("baseline", { QUrl(origin) }), "unsupported_capability");
    QCoro::waitFor(runtime.grantOrigins("account", { QUrl(origin) }));
    require(QCoro::waitFor(http("account", "/")).value("status").toInt() == 200,
        "approved origin reaches current operation host");
    require(QCoro::waitFor(runtime.call("account", "sourceHttp", { { "url", origin } })).value("status").toInt() == 200,
        "approved origin reaches the already-created source host");
    require(QCoro::waitFor(runtime.call("account", "state")).value("calls").toInt() == 2,
        "grant does not recreate source-private state");
    rejects(http("other", "/"), "request_denied");

    QCoro::waitFor(runtime.addSource("staged", {}, {}, capabilities));
    auto approval = std::make_shared<std::atomic_bool>(false);
    QCoro::waitFor(runtime.grantOrigins("staged", { QUrl(origin) }, approval));
    rejects(http("staged", "/"), "request_denied");
    approval.reset();
    rejects(http("staged", "/"), "request_denied");
    approval = std::make_shared<std::atomic_bool>(false);
    QCoro::waitFor(runtime.grantOrigins("staged", { QUrl(origin) }, approval));
    rejects(http("staged", "/"), "request_denied");
    approval->store(true);
    require(QCoro::waitFor(http("staged", "/")).value("status").toInt() == 200,
        "staged origin becomes usable only after the main-thread authorization barrier");
    approval.reset();
    require(QCoro::waitFor(http("staged", "/")).value("status").toInt() == 200,
        "committed origin remains approved after the consent transaction ends");

    QVariantMap probe { { "port", server.serverPort() }, { "path", "/" }, { "limit", 32 } };
    rejects(runtime.call("draft", "probe", probe), "discovery_denied");
    rejects(runtime.allowLanDiscovery("account"), "unsupported_capability");
    rejects(runtime.allowLanDiscovery("baseline"), "unsupported_capability");
    QCoro::waitFor(runtime.allowLanDiscovery("draft"));
    QCoro::waitFor(runtime.allowLanDiscovery("other"));
    require(QCoro::waitFor(runtime.call("draft", "state")).value("sourceProbe").toString() == "undefined",
        "long-lived source host cannot invoke local HTTP discovery");
    const int beforePage = requests;
    const auto page = QCoro::waitFor(runtime.call("draft", "probe", probe));
    require(page.value("responses").toList().size() == 32 && requests - beforePage == 32 && snapshots == 1,
        "a discovery page probes at most 32 snapshot targets");
    const QString cursor = page.value("cursor").toString();
    require(!cursor.isEmpty() && !page.value("exhausted").toBool(), "remaining targets have an opaque continuation");
    probe["cursor"] = cursor;
    rejects(runtime.call("other", "probe", probe), "invalid_cursor");
    auto second = QCoro::waitFor(runtime.call("draft", "probe", probe));
    require(second.value("responses").toList().size() == 8 && second.value("exhausted").toBool()
            && second.value("cursor").isNull() && snapshots == 1,
        "continuation consumes the same snapshot exactly once");
    rejects(runtime.call("draft", "probe", probe), "invalid_cursor");
    probe.remove("cursor");
    probe["limit"] = 1;
    probe["path"] = "/oversized";
    require(QCoro::waitFor(runtime.call("draft", "probe", probe)).value("responses").toList().isEmpty(),
        "oversized public responses are discarded, not truncated into valid JSON");
    probe["path"] = "/redirect";
    const int beforeRedirect = requests;
    require(QCoro::waitFor(runtime.call("draft", "probe", probe))
                    .value("responses")
                    .toList()
                    .front()
                    .toMap()
                    .value("status")
                    .toInt()
                == 302
            && requests == beforeRedirect + 1,
        "probe reports redirects without following them");
    for (const QString& invalid :
        { QStringLiteral("//example.com/"), QStringLiteral("/?key=secret"), QStringLiteral("/#fragment") }) {
        probe["path"] = invalid;
        rejects(runtime.call("draft", "probe", probe), "discovery_denied");
    }
    probe["path"] = "/drip";
    probe["limit"] = 32;
    QElapsedTimer elapsed;
    elapsed.start();
    const auto drip = QCoro::waitFor(runtime.call("draft", "probe", probe));
    require(elapsed.elapsed() < 5000 && drip.value("responses").toList().isEmpty() && !drip.value("exhausted").toBool(),
        "wall deadline aborts incomplete drip feeds and retains unstarted targets for continuation");
    const auto requireDrained = [&](const char *message) {
        require(dripSockets.size() == probeConcurrency, "each cleanup case reaches a full batch of incomplete replies");
        // Deadline needs active traffic; the close check does not. Stop writes so
        // observing EOF cannot race the fixture writing into an already closed peer.
        for (auto *timer : std::exchange(dripTimers, {}))
            timer->stop();
        const auto disconnected = [&] {
            return std::all_of(dripSockets.cbegin(), dripSockets.cend(),
                [](const QTcpSocket *socket) { return socket->state() == QAbstractSocket::UnconnectedState; });
        };
        if (!disconnected()) {
            QEventLoop loop;
            const auto quitIfDrained = [&] {
                if (disconnected())
                    loop.quit();
            };
            for (auto *socket : std::as_const(dripSockets))
                QObject::connect(socket, &QTcpSocket::disconnected, &loop, quitIfDrained);
            QTimer check;
            QObject::connect(&check, &QTimer::timeout, &loop, [&] {
                // Probe readiness directly as well as dispatching socket notifications.
                // A missed notification can leave Qt's state stale after the peer closes.
                for (auto *socket : std::as_const(dripSockets)) {
                    if (socket->state() == QAbstractSocket::ConnectedState)
                        socket->waitForDisconnected(0);
                }
                quitIfDrained();
            });
            check.start(20);
            QTimer::singleShot(std::chrono::seconds(5), Qt::PreciseTimer, &loop, &QEventLoop::quit);
            loop.exec();
        }
        for (auto *socket : std::as_const(dripSockets)) {
            bool closedByPeer = socket->error() == QAbstractSocket::RemoteHostClosedError;
#ifdef Q_OS_WIN
            // Qt reports a reset observed during a drip write as NetworkError on Windows.
            closedByPeer = closedByPeer || socket->error() == QAbstractSocket::NetworkError;
#endif
            require(socket->state() == QAbstractSocket::UnconnectedState && closedByPeer, message);
            socket->deleteLater();
        }
        dripSockets.clear();
    };
    requireDrained("LAN probe deadline closes every incomplete reply");
    const QString stale = drip.value("cursor").toString();
    runtime.cancelLanDiscovery("draft");
    rejects(runtime.call("draft", "probe", probe), "discovery_denied");
    QCoro::waitFor(runtime.allowLanDiscovery("draft"));
    probe["cursor"] = stale;
    rejects(runtime.call("draft", "probe", probe), "invalid_cursor");
    probe.remove("cursor");
    // Cancellation only needs incomplete replies, not ongoing writes.
    probe["path"] = "/hold";
    onDripBatch = [&] { runtime.cancelScope("draft", "lan"); };
    rejects(runtime.call("draft", "cancelBatch", probe, "lan"), "action_cancelled");
    requireDrained("scope cancellation closes every incomplete LAN reply");
    QStringList settled;
    QDeadlineTimer deadline(2000);
    do {
        settled = QCoro::waitFor(runtime.call("draft", "state")).value("settled").toStringList();
    } while (settled.size() < 5 && !deadline.hasExpired());
#if defined(SPOOL_APPLE_MOBILE)
    require(settled.removeOne("discovery_unavailable"), "UDP discovery is unavailable on Apple mobile");
    settled.append("action_cancelled");
#endif
    require(settled.count("action_cancelled") == 3 && settled.count("shared") == 1 && settled.count("retired") == 1,
        "scope rejection reaches discovery, probe and delay, keeps source work and refuses new work");
    onDripBatch = [&] { runtime.cancelLanDiscovery("draft"); };
    rejects(runtime.call("draft", "probe", probe), "action_cancelled");
    requireDrained("discovery cancellation closes every incomplete LAN reply");
    onDripBatch = [&] { runtime.removeSource("other"); };
    rejects(runtime.call("other", "probe", probe), "source_removed");
    requireDrained("source removal closes every incomplete LAN reply");
    onDripBatch = {};
    // A worker round-trip observes completed cancellation; no real interface enumeration occurred.
    QCoro::waitFor(runtime.call("draft", "state"));
    runtime.cancelLanDiscovery("draft");
    rejects(runtime.call("draft", "probe", probe), "discovery_denied");
    ScriptRuntime::NetworkHooks emptyHooks;
    emptyHooks.lanTargets = [] { return QList<QHostAddress>(); };
    ScriptRuntime empty(SpoolTests::fixturePath("tests/providers/fixtures/network.mjs"), {}, emptyHooks);
    QCoro::waitFor(empty.addSource("draft", {}, {}, capabilities, true));
    QCoro::waitFor(empty.allowLanDiscovery("draft"));
    const auto noInterfaces = QCoro::waitFor(empty.call("draft", "probe", probe));
    require(noInterfaces.value("exhausted").toBool() && noInterfaces.value("responses").toList().isEmpty(),
        "an empty target snapshot finishes without issuing a request");
    plexSessions();
    leavingSources();
    return 0;
}
