#include "provider/ScriptBridge.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "provider/MediaDomain.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QScopeGuard>
#include <QThread>

#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace Spool;

namespace {
using SpoolTests::require;

template <typename F> void rejects(F call, const char *code)
{
    try {
        call();
    } catch (const std::exception& error) {
        require(QByteArray(error.what()) == code, "native decoder returns expected stable error");
        return;
    }
    require(false, "native decoder must reject");
}

// Deliberately unfinished replies expose abort/deletion without sockets, DNS,
// timeouts, or dependence on the order of network event delivery.
class Reply final : public QNetworkReply {
public:
    Reply(const QNetworkRequest& request, int *aborted, QObject *parent)
        : QNetworkReply(parent)
        , m_aborted(aborted)
    {
        setRequest(request);
        setUrl(request.url());
        open(QIODevice::ReadOnly);
    }
    void headers(int status)
    {
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        setRawHeader("Date", "Fri, 01 Jan 2100 00:00:00 GMT");
        emit metaDataChanged();
    }
    void fail(NetworkError error)
    {
        if (error == NoError && !attribute(QNetworkRequest::HttpStatusCodeAttribute).isValid())
            setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
        setError(error, QStringLiteral("private transport detail"));
        setFinished(true);
        emit finished();
    }
    void abort() override
    {
        ++*m_aborted;
    }
    qint64 readData(char *, qint64) override
    {
        return -1;
    }

private:
    int *m_aborted;
};

class Network final : public QNetworkAccessManager {
public:
    int created = 0;
    int aborted = 0;
    QList<QNetworkRequest> requests;
    QList<QPointer<QNetworkReply>> replies;

protected:
    QNetworkReply *createRequest(Operation, const QNetworkRequest& request, QIODevice *) override
    {
        ++created;
        requests.append(request);
        auto *reply = new Reply(request, &aborted, this);
        replies.append(reply);
        return reply;
    }
};

struct Sink final : ScriptResultSink {
    int prepared = 0;
    int completed = 0;
    QStringList errors;
    QByteArray prepareError;
    QVariant value;
    void prepare(const QJSValue& result) override
    {
        ++prepared;
        if (!prepareError.isEmpty())
            throw std::runtime_error(prepareError.constData());
        value = ownScriptValue(result);
    }
    void complete() override
    {
        ++completed;
    }
    QString networkCause;
    void reject(const char *code, const char *cause, const ReplyNote&) override
    {
        networkCause = QString::fromLatin1(cause);
        errors.append(QString::fromLatin1(code));
    }
};

QStringList logs;
void capture(QtMsgType, const QMessageLogContext& context, const QString& message)
{
    if (QByteArray(context.category) == "spool.provider")
        logs.append(message);
}
}

SPOOL_TEST_MAIN("script-bridge")
{
    QCoreApplication app(argc, argv);
    QJSEngine engine;
    Network network;
    ScriptAccess access;
    access.engine = &engine;
    access.network = &network;
    access.origins = { QUrl("https://allowed.invalid") };
    const auto js = [&](const QString& expression) {
        QJSValue result = engine.evaluate(expression);
        require(!result.isError(), "valid JavaScript fixture");
        return result;
    };
    js("var resolved = [], rejected = []; var ok = value => resolved.push(value); var fail = error => "
       "rejected.push(error);");
    const QJSValue ok = engine.globalObject().property("ok");
    const QJSValue fail = engine.globalObject().property("fail");
    const auto lastError = [&] { return js("rejected[rejected.length - 1]").toString(); };
    const auto resetCallbacks = [&] { js("resolved = []; rejected = [];"); };
    const auto flushDeletes = [] { QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); };

    // Ordinary RPC and JSON storage share ownership traversal but deliberately
    // differ in safe-number/array limits. Exercise budgets with tiny fixtures.
    const auto owned = ownScriptValue(js("({missing:undefined, value:null, list:[true, 'text', 7]})")).toMap();
    require(!owned.contains("missing") && owned.contains("value") && owned.value("value").isNull()
            && owned.value("list").toList().size() == 3,
        "ownership preserves null and omits undefined properties");
    for (const QString& expression : QStringList { "NaN", "Infinity", "-Infinity", "9007199254740992" })
        rejects([&] { ownScriptValue(js(expression)); }, "unsafe_number");
    for (const QString& expression : QStringList { "(() => {})", "({fn: () => {}})" })
        rejects([&] { ownScriptValue(js(expression)); }, "invalid_result");
    rejects([&] { ownScriptValue(js("[1,2]"), 2); }, "result_limit");
    rejects([&] { ownScriptValue(js("'abcd'"), 100, 7); }, "result_limit");
    rejects([&] { ownScriptValue(js("({longKey:undefined})"), 100, 4); }, "result_limit");
    rejects([&] { ownScriptValue(js("(() => { let x={}; x.self=x; return x; })()")); }, "result_limit");
    rejects([&] { ownScriptValue(js("new Array(10001)")); }, "result_limit");
    for (const QString& expression : QStringList { "new Date(0)", "/pattern/", "new Error('fixture')" })
        rejects([&] { ownScriptValue(engine.evaluate(expression), 100, 1024, true); }, "invalid_result");
    require(ownScriptValue(js("1e100"), 100, 1024, true).toDouble() == 1e100,
        "JSON storage retains finite numbers outside the ordinary RPC safe range");
    rejects([&] { ownScriptValue(js("NaN"), 100, 1024, true); }, "unsafe_number");
    rejects([&] { ownScriptValue(js("new Array(32769)"), 50000, 1024, true); }, "result_limit");
    QObject native;
    rejects([&] { ownScriptValue(engine.newQObject(&native)); }, "invalid_result");

    require(
        access.allows(QUrl("wss://allowed.invalid/channel")) && access.allows(QUrl("https://allowed.invalid:443/x")),
        "HTTP and websocket grants share secure origin identity and default ports");
    for (const QString& url : QStringList { "http://allowed.invalid", "https://allowed.invalid:444", "file:///tmp/x",
             "https://user:fixture@allowed.invalid", "https://other.invalid", "https:///" })
        require(!access.allows(QUrl(url)),
            "origin checks reject credentials, different transport/host/port and local schemes");
    auto approval = std::make_shared<std::atomic_bool>(false);
    access.stagedOrigins.append({ { QUrl("https://staged.invalid") }, approval });
    require(!access.allows(QUrl("https://staged.invalid")), "staged origin is denied before approval");
    approval->store(true);
    require(access.allows(QUrl("https://staged.invalid/x")), "approval unlocks the staged origin");

    // A media-host grant covers a registrable domain and its servers, over
    // HTTPS and WSS on any port, and nothing that only resembles it.
    access.origins.append(domainGrant(QStringLiteral("example-media.net")));
    for (const QString& url : QStringList { "https://example-media.net/x", "https://edge7.cdn.example-media.net:443/x",
             "wss://live.example-media.net/feed", "https://EDGE.Example-Media.net./x" })
        require(access.allows(QUrl(url)), "a domain grant covers the domain and every server under it");
    for (const QString& url : QStringList { "http://edge.example-media.net/x", "https://example-media.net.evil.test/x",
             "https://notexample-media.net/x", "https://user:secret@edge.example-media.net/x",
             "https://edge7.cdn.example-media.net:8443/x", "wss://live.example-media.net:8080/feed" })
        require(
            !access.allows(QUrl(url)), "a domain grant covers neither plain HTTP, another port nor look-alike hosts");
    const auto domainOf = [](const char *url) { return registrableDomain(QUrl(QString::fromLatin1(url))); };
    require(domainOf("https://edge7.cdn.example-media.net/film.mp4") == "example-media.net"
            && domainOf("https://a.b.example.co.uk/x") == "example.co.uk"
            && domainOf("https://addon.vercel.app/x") == "addon.vercel.app",
        "a registrable domain is the longest public suffix plus one label");
    // `*.kawasaki.jp` makes every child a public suffix except `!city.kawasaki.jp`.
    require(domainOf("https://city.kawasaki.jp/x") == "city.kawasaki.jp"
            && domainOf("https://a.city.kawasaki.jp/x") == "city.kawasaki.jp"
            && domainOf("https://shop.ward.kawasaki.jp/x") == "shop.ward.kawasaki.jp",
        "an exception rule makes its own name the registrable domain, not its parent");
    require(!domainCovers(QStringLiteral("kawasaki.jp"), QUrl("https://shop.ward.kawasaki.jp/x"))
            && !domainCovers(QStringLiteral("kawasaki.jp"), QUrl("https://city.kawasaki.jp/x"))
            && !domainCovers(QStringLiteral("co.uk"), QUrl("https://bank.co.uk/x"))
            && !domainCovers(QStringLiteral("vercel.app"), QUrl("https://addon.vercel.app/x"))
            && domainCovers(QStringLiteral("city.kawasaki.jp"), QUrl("https://a.city.kawasaki.jp/x")),
        "a domain grant never reaches a name registered separately beneath it");
    for (const char *url : { "https://vercel.app/x", "https://co.uk/x", "http://edge.example-media.net/x",
             "https://192.0.2.7/x", "https://[2001:db8::7]/x", "https://media.example.invalid/x", "https://nas.local/x",
             "https://cdn.example.com/x", "https://host.test/x", "https://router.internal/x",
             "https://192-168-1-20.0123abcd.plex.direct/x", "https://10-0-0-7.nip.io/x", "https://nip.io/x",
             "https://1-2-3-4.sslip.io/x", "https://a.xip.io/x", "https://a.traefik.me/x", "https://a.localtest.me/x",
             "https://a.lvh.me/x" })
        require(domainOf(url).isEmpty(),
            "a public suffix, plain HTTP, an address, a special-use name or a shared namespace only ever gets an exact "
            "grant");

    ScriptRequests requests(&access, nullptr);
    const auto denied = [&](const QString& url, const QVariantMap& options, const char *code) {
        resetCallbacks();
        const int before = network.created;
        requests.http(url, options, ok, fail);
        require(lastError() == QLatin1String(code) && js("resolved.length").toInt() == 0 && network.created == before,
            "invalid HTTP arguments reject before creating a request");
    };
    denied("wss://allowed.invalid", {}, "request_denied");
    denied("https://other.invalid", {}, "request_denied");
    denied("https://allowed.invalid", { { "method", "TRACE" } }, "method_denied");
    denied("https://allowed.invalid", { { "method", "get" } }, "method_denied");
    denied("https://allowed.invalid", { { "body", QString(1024 * 1024 + 1, QLatin1Char('x')) } }, "request_limit");
    for (const QVariantMap& headers :
        QList<QVariantMap> { { { "Host", "other.invalid" } }, { { "CONTENT-LENGTH", "1" } },
            { { "X-Field\r\nInjected", "x" } }, { { "Authorization", "fixture\nInjected: x" } } })
        denied("https://allowed.invalid", { { "headers", headers } }, "header_denied");
    denied("https://allowed.invalid", { { "responseHeaders", QVariantList { "etag" } } }, "unsupported_capability");
    access.capabilities.insert("httpMetadata", true);
    for (const QVariant& invalid : QVariantList { "etag", true, QVariantList { 7 }, QVariantList { "Set-Cookie" },
             QVariantList { "Set-Cookie2" }, QVariantList { "etag\n" }, QVariantList(17, "etag") })
        denied("https://allowed.invalid", { { "responseHeaders", invalid } }, "header_denied");
    resetCallbacks();
    for (int index = 0; index < 4; ++index)
        requests.http("https://allowed.invalid/file",
            { { "headers", QVariantMap { { "Authorization", "fixture-only" } } } }, ok, fail);
    require(network.created == 4 && js("rejected.length").toInt() == 0, "four bounded requests are admitted");
    const QNetworkRequest sent = network.requests.front();
    require(sent.rawHeader("Authorization") == "fixture-only"
            && sent.attribute(QNetworkRequest::CookieLoadControlAttribute).toInt() == QNetworkRequest::Manual
            && sent.attribute(QNetworkRequest::CookieSaveControlAttribute).toInt() == QNetworkRequest::Manual
            && sent.attribute(QNetworkRequest::RedirectPolicyAttribute).toInt()
                == QNetworkRequest::ManualRedirectPolicy,
        "explicit credentials stay on the request with automatic cookies and redirects disabled");
    requests.http("https://allowed.invalid/queued", {}, ok, fail);
    require(network.created == 4 && js("rejected.length").toInt() == 0 && js("resolved.length").toInt() == 0,
        "a fifth request waits for a slot instead of failing");
    requests.release();
    require(
        network.aborted == 4 && network.created == 4, "release aborts every live reply and drops queued ones unsent");
    requests.release();
    require(network.aborted == 4, "repeated release cannot abort a reply twice");
    flushDeletes();
    for (const auto& reply : network.replies)
        require(!reply, "cancelled replies are deleted");
    require(js("resolved.length").toInt() == 0, "cancelled replies never call resolve");

    resetCallbacks();
    requests.delay(-1, ok, fail);
    require(lastError() == "timer_limit", "negative timer interval denied");
    requests.delay(60001, ok, fail);
    require(lastError() == "timer_limit", "oversized timer interval denied");
    for (int index = 0; index < 16; ++index)
        requests.delay(60000, ok, fail);
    require(requests.findChildren<QTimer *>().size() == 16, "timer budget admits exactly sixteen pending timers");
    requests.delay(0, ok, fail);
    require(lastError() == "timer_limit", "timer budget prevents additional allocation");
    requests.release();
    require(requests.findChildren<QTimer *>().isEmpty(), "release deletes pending timers immediately");
    resetCallbacks();
    requests.delay(60000, ok, fail);
    auto *timer = requests.findChild<QTimer *>();
    require(timer && QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection),
        "timer completion injected deterministically");
    require(js("resolved.length").toInt() == 1, "timer resolves exactly once");
    flushDeletes();
    require(requests.findChildren<QTimer *>().isEmpty(), "completed timer is removed and deleted");
    requests.delay(0, ok, fail);
    requests.release();
    QCoreApplication::processEvents();
    require(js("resolved.length").toInt() == 1, "released ready timer cannot deliver a stale callback");
    requests.speedTest({}, ok, fail);
    require(lastError() == "unsupported_capability", "speed-test gate rejects before allocating work");
    requests.discover(0, {}, 0, ok, fail);
    require(lastError() == "unsupported_capability", "discovery gate precedes argument handling");
    access.capabilities.insert("discovery", true);
    requests.discover(0, {}, 100, ok, fail);
    require(lastError() == "discovery_denied", "invalid discovery port rejects without network access");
    requests.probeLocalHttp({}, ok, fail);
    require(lastError() == "unsupported_capability", "LAN probe requires a declared capability");
    access.capabilities.insert("lanProbe", true);
    requests.probeLocalHttp({}, ok, fail);
    require(lastError() == "discovery_denied", "LAN probe also requires a login draft, consent and session");

    // The providers deliberately collapse unknown transport details into network_error.
    // Login can still explain a failed request without exposing private reply text to script.
    for (const auto& [error, expected] :
        QList<QPair<QNetworkReply::NetworkError, QString>> { { QNetworkReply::SslHandshakeFailedError, "tls_error" },
            { QNetworkReply::HostNotFoundError, "host_not_found" },
            { QNetworkReply::TimeoutError, "operation_timeout" } }) {
        access.loginDraft = true;
        auto login = std::make_shared<Sink>();
        auto *attempt = new ScriptOperation(&access, login, "login", nullptr);
        attempt->http("https://allowed.invalid", { { "method", "POST" } }, ok, fail);
        static_cast<Reply *>(network.replies.last().data())->fail(error);
        require(lastError() == "network_error", "script still receives the stable transport code");
        attempt->reject(engine.newErrorObject(QJSValue::GenericError, "network_error"));
        require(login->errors == QStringList { "network_error" }, "login pages receive the stable transport code");
        require(login->networkCause == expected, "login preserves the transport failure family separately");
        flushDeletes();
        access.loginDraft = false;
    }

    // Settling is terminal. Late resolve/reject/cancel calls cannot replace a
    // result, resurrect a timer, or send another native request.
    auto sink = std::make_shared<Sink>();
    auto *operation = new ScriptOperation(&access, sink, "scope", nullptr);
    require(operation->scope() == "scope", "operation retains its cancellation scope");
    operation->delay(100, ok, fail);
    operation->http("https://allowed.invalid", {}, ok, fail);
    operation->cancel("action_cancelled");
    operation->resolve(js("({ok:true})"));
    operation->reject(QJSValue("late_failure"));
    operation->cancel("another_failure");
    const int beforeLate = network.created;
    operation->http("https://allowed.invalid", {}, ok, fail);
    require(sink->errors == QStringList { "action_cancelled" } && sink->prepared == 0 && sink->completed == 0
            && network.created == beforeLate && network.aborted == 5 && operation->findChildren<QTimer *>().isEmpty(),
        "cancellation settles once and releases HTTP/timer work before deferred deletion");
    QPointer<ScriptOperation> guard(operation);
    flushDeletes();
    require(!guard, "settled operation is deleted");
    sink = std::make_shared<Sink>();
    operation = new ScriptOperation(&access, sink, {}, nullptr);
    QJSEngine::setObjectOwnership(operation, QJSEngine::CppOwnership);
    engine.globalObject().setProperty("operation", engine.newQObject(operation));
    js("operation.resolve({ok:true}); operation.reject('late_failure');");
    require(sink->prepared == 1 && sink->completed == 1 && sink->errors.isEmpty(), "successful result settles once");
    flushDeletes();
    for (const QString& expression : QStringList { "null", "[]", "7" }) {
        sink = std::make_shared<Sink>();
        operation = new ScriptOperation(&access, sink, {}, nullptr);
        operation->resolve(js(expression));
        require(sink->errors == QStringList { "invalid_result" } && sink->prepared == 0,
            "invalid top-level result never reaches decoder");
        flushDeletes();
    }
    for (const QByteArray& decoderError : { QByteArray("invalid_pagination"), QByteArray("private fixture payload") }) {
        sink = std::make_shared<Sink>();
        sink->prepareError = decoderError;
        operation = new ScriptOperation(&access, sink, {}, nullptr);
        operation->resolve(js("({})"));
        require(sink->errors
                    == QStringList { decoderError == "invalid_pagination" ? "invalid_pagination" : "invalid_result" }
                && sink->completed == 0,
            "decoder exceptions expose only approved stable codes");
        flushDeletes();
    }
    for (const QString& message :
        QStringList { "fixture_failure", "private token: fixture-only", QString(49, QLatin1Char('a')) }) {
        sink = std::make_shared<Sink>();
        operation = new ScriptOperation(&access, sink, {}, nullptr);
        operation->reject(engine.newErrorObject(QJSValue::GenericError, message));
        require(sink->errors == QStringList { message == "fixture_failure" ? "fixture_failure" : "provider_error" },
            "JS rejection messages cross only as bounded stable codes");
        flushDeletes();
    }
    sink = std::make_shared<Sink>();
    operation = new ScriptOperation(&access, sink, {}, nullptr);
    operation->delay(0, ok, fail);
    operation->http("https://allowed.invalid", {}, ok, fail);
    const int callbacksBeforeDestruction = js("resolved.length").toInt();
    delete operation;
    QCoreApplication::processEvents();
    require(sink->errors == QStringList { "runtime_shutdown" } && network.aborted == 6
            && js("resolved.length").toInt() == callbacksBeforeDestruction,
        "unsettled destruction rejects once and aborts requests and ready timers without stale callbacks");

    for (const auto end : { "success", "failure", "response_limit" }) {
        resetCallbacks();
        auto *pending = new ScriptOperation(&access, std::make_shared<Sink>(), {}, nullptr);
        pending->delay(9000, ok, fail);
        pending->http("https://allowed.invalid", {}, ok, fail);
        if (QByteArrayView(end) == "success")
            pending->resolve(js("({})"));
        else if (QByteArrayView(end) == "failure")
            pending->reject(QJSValue("failed"));
        else
            pending->cancel(end);
        require(js("rejected.length === 2 && rejected.every(e => e === 'action_cancelled')").toBool(),
            "ending an operation also settles the losers of a race");
        flushDeletes();
    }

    for (const char *code : { "action_cancelled", "operation_timeout" }) {
        resetCallbacks();
        auto *pending = new ScriptOperation(&access, std::make_shared<Sink>(), {}, nullptr);
        pending->delay(1000, ok, fail);
        for (int i = 0; i < 6; ++i)
            pending->http("https://allowed.invalid", {}, ok, fail);
        static_cast<Reply *>(network.replies.last().data())->fail(QNetworkReply::RemoteHostClosedError);
        pending->cancel(code);
        pending->cancel(code);
        require(js("rejected.length").toInt() == 7
                && js("rejected.every(e => e === '" + QString::fromLatin1(code) + "')").toBool(),
            "cancel rejects the delay, queued, active and retrying HTTP exactly once");
        flushDeletes();
        resetCallbacks();
        access.capabilities.insert("speedTest", true);
        pending = new ScriptOperation(&access, std::make_shared<Sink>(), {}, nullptr);
        pending->speedTest({ { "url", "https://allowed.invalid/{bytes}/{nonce}" } }, ok, fail);
        pending->cancel(code);
        require(js("rejected.length").toInt() == 1 && lastError() == QLatin1String(code),
            "cancel also rejects an unfinished speed test");
        flushDeletes();
    }

    resetCallbacks();
    requests.http("https://allowed.invalid", {}, ok, fail);
    auto *first = static_cast<Reply *>(network.replies.last().data());
    first->headers(504);
    first->fail(QNetworkReply::ServiceUnavailableError);
    QThread::msleep(10);
    auto *retry = requests.findChild<QTimer *>();
    require(retry && QMetaObject::invokeMethod(retry, "timeout", Qt::DirectConnection), "retry after a 504");
    auto *last = static_cast<Reply *>(network.replies.last().data());
    const auto before = QDateTime::currentMSecsSinceEpoch();
    last->headers(200);
    const auto after = QDateTime::currentMSecsSinceEpoch();
    QThread::msleep(10);
    last->fail(QNetworkReply::NoError);
    const double at = js("resolved[0].receivedAt").toNumber();
    require(last != first && at >= before && at <= after, "receivedAt dates the final headers before body completion");
    requests.http("https://allowed.invalid", {}, ok, fail);
    static_cast<Reply *>(network.replies.last().data())->fail(QNetworkReply::NoError);
    require(js("resolved.length").toInt() == 2 && js("!('receivedAt' in resolved[1])").toBool(),
        "missing metadata omits the sample");

    const auto previousHandler = qInstallMessageHandler(capture);
    const auto restoreHandler = qScopeGuard([&] {
        qInstallMessageHandler(previousHandler);
        QLoggingCategory::setFilterRules({});
    });
    QLoggingCategory::setFilterRules("spool.provider=true");
    QList<QPair<QString, QVariantMap>> events;
    access.activationApproval = std::make_shared<std::atomic_bool>(false);
    ScriptSourceHost host(
        access, [&](const QString& type, const QVariantMap& payload) { events.append({ type, payload }); },
        "invalid provider\nname", "private-account",
        { { "nested", QVariantMap { { "refresh_token", "fixture-secret" } } } }, nullptr);
    const int beforeLocked = network.created;
    host.http("https://allowed.invalid", {}, ok, fail);
    require(lastError() == "account_locked" && network.created == beforeLocked,
        "prepared source cannot send authenticated HTTP");
    require(host.socket("wss://allowed.invalid", {}, ok, ok, ok) == 0, "prepared source cannot open a socket");
    access.activationApproval->store(true);
    require(host.socket("https://allowed.invalid", {}, ok, ok, ok) == 0
            && host.socket("wss://other.invalid", {}, ok, ok, ok) == 0
            && host.socket("wss://allowed.invalid", { { "Authorization", "fixture\r\ninjected" } }, ok, ok, ok) == 0,
        "socket scheme, origin and credential line validation happens before connecting");
    host.emitEvent({}, js("({ok:true})"));
    host.emitEvent(QString(65, QLatin1Char('x')), js("({ok:true})"));
    host.emitEvent("changed", QJSValue(QJSValue::UndefinedValue));
    require(events.size() == 1 && events.front().second.isEmpty(),
        "event names are bounded and absent payload becomes empty object");
    host.emitEvent("changed", js("({invalid:()=>{}})"));
    require(events.size() == 1, "invalid ordinary event payload is dropped");
    host.emitEvent("capabilitiesChanged", js("({invalid:()=>{}})"));
    require(events.size() == 2 && events.back().first == "capabilitiesChanged" && events.back().second.isEmpty(),
        "malformed capability event revokes availability rather than preserving stale offers");
    js("var reads=0; var fields={}; Object.defineProperty(fields, 'token', {enumerable:true, get(){reads++; return "
       "'fixture-secret';}});");
    host.log("info", QJSValue("fixture-secret\nline"), js("fields"));
    require(js("reads").toInt() == 0 && logs.size() == 1 && logs.front().contains("provider=unknown account=")
            && !logs.front().contains("fixture-secret") && !logs.front().contains("private-account")
            && !logs.front().contains('\n') && logs.front().contains("<redacted:credential>"),
        "logging sanitizes identity/credentials/lines and never invokes sensitive field getters");
    host.log("invalid", QJSValue("message"), js("fields"));
    host.log("info", js("({toString(){throw 'must not coerce';}})"), js("fields"));
    require(logs.size() == 1 && js("reads").toInt() == 0 && !host.isLogEnabled("invalid"),
        "invalid levels and non-string messages cannot evaluate arbitrary JS coercion");
    return 0;
}
