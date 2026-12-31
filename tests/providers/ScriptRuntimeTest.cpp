#include "provider/ScriptRuntime.h"
#include "TestAwait.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "provider/ProviderCapabilityContract.h"
#include "provider/ProviderPackage.h"
#include "provider/ScriptBridge.h"
#include "provider/SpeedTest.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSet>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslServer>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QUrlQuery>
#include <QWebSocket>
#include <QWebSocketServer>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <time.h>
#endif

namespace {
using SpoolTests::require;

void rejects(QCoro::Task<QVariantMap> task, const char *message)
{
    bool failed = false;
    try {
        QCoro::waitFor(std::move(task));
    } catch (const std::exception& error) {
        failed = true;
        require(!QByteArray(error.what()).contains("private-token"), "errors must not disclose provider secrets");
    }
    require(failed, message);
}

QByteArray failure(QCoro::Task<QVariantMap> task)
{
    try {
        QCoro::waitFor(std::move(task));
    } catch (const std::exception& error) {
        return error.what();
    }
    return {};
}

void checkRetiredOperation()
{
    struct Sink final : Spool::ScriptResultSink {
        void prepare(const QJSValue&) override
        {
            require(false, "retired operation tried to prepare a result");
        }
        void complete() override
        {
            require(false, "retired operation tried to complete");
        }
        void reject(const char *code, const char *, const Spool::ReplyNote&) override
        {
            rejections.append(QString::fromLatin1(code));
        }
        QStringList rejections;
    };

    QJSEngine engine;
    auto sink = std::make_shared<Sink>();
    Spool::ScriptAccess access { &engine, nullptr, {}, {} };
    access.activationApproval = std::make_shared<std::atomic_bool>(true);
    Spool::ScriptOperation operation(&access, sink, {}, nullptr);
    QJSEngine::setObjectOwnership(&operation, QJSEngine::CppOwnership);
    engine.globalObject().setProperty("operation", engine.newQObject(&operation));
    operation.cancel("source_removed");
    // Keep access allocated to catch ordering deterministically: consulting
    // the retired source would reject both requests with account_locked.
    access.activationApproval->store(false);
    const auto callbacks = engine.evaluate(QStringLiteral(R"JS(
        let callbacks = 0;
        const called = () => ++callbacks;
        operation.http('https://fixture.invalid', {}, called, called);
        operation.speedTest({}, called, called);
        operation.reject({toString: called});
        callbacks;
    )JS"));
    require(callbacks.isNumber() && callbacks.toInt() == 0,
        "retired operations ignore stale JS calls before deferred deletion");
    require(sink->rejections == QStringList { "source_removed" }, "retired operation settles only once");
}

// E12: provider JS calls resolve(), so a failure converting its result must
// settle the operation; anything unwinding into the engine terminates.
void checkResolveFailuresSettle()
{
    enum class Fault { InterruptedConversion, ForeignException };
    for (const Fault fault : { Fault::InterruptedConversion, Fault::ForeignException }) {
        struct Sink final : Spool::ScriptResultSink {
            void prepare(const QJSValue&) override
            {
                if (fault == Fault::ForeignException)
                    throw 42;
                // The watchdog fires while the result is converted.
                engine->setInterrupted(true);
                throw std::runtime_error("invalid_result");
            }
            void complete() override
            {
                require(false, "a failed conversion never completes");
            }
            void reject(const char *code, const char *, const Spool::ReplyNote&) override
            {
                rejections.append(QString::fromLatin1(code));
            }
            QJSEngine *engine = nullptr;
            Fault fault = Fault::InterruptedConversion;
            QStringList rejections;
        };
        auto sink = std::make_shared<Sink>();
        sink->fault = fault;
        {
            QJSEngine engine;
            sink->engine = &engine;
            Spool::ScriptAccess access { &engine, nullptr, {}, {} };
            Spool::ScriptOperation operation(&access, sink, {}, nullptr);
            QJSEngine::setObjectOwnership(&operation, QJSEngine::CppOwnership);
            engine.globalObject().setProperty("operation", engine.newQObject(&operation));
            engine.evaluate(QStringLiteral("operation.resolve({ bitrate: 1 })"));
        } // Destroyed before require() can exit: settling queued its deleteLater().
        require(sink->rejections
                == QStringList { fault == Fault::ForeignException ? "invalid_result" : "script_interrupted" },
            "a failed result conversion rejects once, naming an interrupt as such");
    }
}

qint64 threadCpuNanoseconds()
{
#ifdef Q_OS_WIN
    FILETIME created {}, exited {}, kernel {}, user {};
    GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user);
    const auto ticks = [](const FILETIME& value) { return (qint64(value.dwHighDateTime) << 32) | value.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) * 100; // FILETIME counts 100 ns ticks.
#else
    timespec now {};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return qint64(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
#endif
}

// A provider's first socket or HTTPS request would build Qt's process-wide TLS
// state on the worker and bill it to that script: on a slow CPU enough to turn
// the module off (master 635b9781, macOS x86). A module builds it before its
// watchdog runs, so it is ready once the module answers. Run before anything
// else in the process touches TLS.
void checkTlsReadyBeforeScripts()
{
    Spool::ScriptRuntime runtime(SpoolTests::fixturePath("tests/providers/fixtures/capabilities.mjs"), QVariantMap {});
    QCoro::waitFor(runtime.addSource("tls", {}, {}));
    // Building the state costs this thread both time and CPU; a lookup costs
    // microseconds of each. Either clock alone can read high for a lookup: the
    // wall clock counts other threads that run meanwhile, as on a 2-core
    // Android TV emulator, and Windows bills CPU in whole scheduler ticks. A
    // host stalling that emulator's vCPU inflates both: its lookups reached
    // 2.9 ms, while building the state takes 13 ms even on a fast Linux desktop.
    QElapsedTimer wall;
    const qint64 cpuStart = threadCpuNanoseconds();
    wall.start();
    const QSslConfiguration configuration = QSslConfiguration::defaultConfiguration();
    const qint64 spent = std::min(wall.nsecsElapsed(), threadCpuNanoseconds() - cpuStart);
    require(!configuration.isNull() && spent < 10'000'000,
        "a provider module builds TLS state before its watchdog can bill a script for it");
}

// E12 root cause: a worker that is blocked or descheduled past the budget, as
// on a loaded runner, has run no script. Held for the whole operation
// deadline, though, it is released all the same. Runaway CPU is covered below.
// The watchdog guards the thread that builds it, so this runs on its own
// thread beside the other checks rather than adding its wait to them.
struct IdleWorker {
    bool interruptedWithinBudget = true;
    qint64 interruptedAfterMs = -1;
};

IdleWorker holdIdleWorker()
{
    IdleWorker result;
    QJSEngine engine;
    Spool::ScriptWatchdog watchdog(&engine);
    QElapsedTimer held;
    held.start();
    watchdog.arm(QStringLiteral("idle"));
    QThread::msleep(800);
    result.interruptedWithinBudget = engine.isInterrupted();
    while (!engine.isInterrupted() && held.elapsed() < 30000)
        QThread::msleep(20);
    if (engine.isInterrupted())
        result.interruptedAfterMs = held.elapsed();
    return result;
}
}

SPOOL_TEST_MAIN("script-runtime")
{
    using SpoolTests::awaitCall;
    QCoreApplication app(argc, argv);
    checkTlsReadyBeforeScripts();
    {
        Spool::ScriptRuntime runtime(SpoolTests::fixturePath("tests/providers/fixtures/network.mjs"), {});
        QCoro::waitFor(runtime.addSource("poller", {}, {}));
        auto poll = runtime.call("poller", "poll", {}, "loop");
        const auto count = [&] { return QCoro::waitFor(runtime.call("poller", "pollCount")).value("polls").toInt(); };
        require(count() == 1, "the poll is waiting on a timer");
        runtime.cancelScope("poller", "loop");
        require(failure(std::move(poll)) == "action_cancelled", "the polling operation is cancelled");
        // Each round trip gives a rejected promise another turn, including
        // after the operation's deferred deletion.
        int calls = 0;
        for (int turn = 0; turn < 16; ++turn)
            calls = count();
        require(calls >= 2 && calls <= 6, "retry on rejection cannot spin on a retired operation");
    }
    checkRetiredOperation();
    checkResolveFailuresSettle();
    IdleWorker idle;
    std::thread idleWorker([&idle] { idle = holdIdleWorker(); });
    using Spool::ScriptRuntime;
    {
        ScriptRuntime runtime(SpoolTests::fixturePath("tests/providers/fixtures/capabilities.mjs"), QVariantMap {});
        const QVariantMap declared { { "speedTest", true } };
        QCoro::waitFor(runtime.addSource("enabled", {}, {}, declared));
        QCoro::waitFor(runtime.addSource("baseline", {}, {}));
        for (int attempt = 0; attempt < 2; ++attempt) {
            const auto enabled = QCoro::waitFor(runtime.call("enabled", "inspect"));
            require(enabled.value("capabilities").toMap() == declared && enabled.value("blocked").toInt() == 8,
                "providers cannot overwrite, extend, remove or replace package declarations");
            require(enabled.value("shared").toBool() && enabled.value("frozen").toBool(),
                "source and successive operation hosts share one frozen capability map");
            const auto baseline = QCoro::waitFor(runtime.call("baseline", "inspect"));
            require(baseline.value("capabilities").toMap().isEmpty() && baseline.value("frozen").toBool(),
                "a source without declarations cannot inherit another source's capabilities");
        }

        // A provider learns which optional features this host has from the map.
        const auto manifest = Spool::ProviderManifest::parse(R"({"format": 3, "id": "fixture.test", "name": "Test",
            "version": "1.0.0", "entry": "logic/provider.mjs", "capabilities": ["search"],
            "optionalCapabilities": ["liveTv", "fromANewerHost"]})");
        require(manifest.has_value(), "a manifest with optional capabilities parses");
        QCoro::waitFor(runtime.addSource("optional", {}, {},
            Spool::ProviderCapabilityContract::declarations(
                manifest->capabilities + manifest->knownOptionalCapabilities())));
        require(QCoro::waitFor(runtime.call("optional", "inspect")).value("capabilities").toMap()
                == QVariantMap { { "search", true }, { "liveTv", true } },
            "host.capabilities lists a known optional name and omits an unknown one");

        QList<QVariantMap> events;
        QObject::connect(&runtime, &ScriptRuntime::event, &app,
            [&](const QString&, const QString&, const QVariantMap& payload) { events.append(payload); });
        // Queue replacement before the main loop can deliver the old factory's
        // event. Even a reused account id must not acquire old generation offers.
        auto removed = runtime.addSource("reused", { { "event", declared } }, {}, declared);
        runtime.removeSource("reused");
        const QVariantMap newOffer { { "suggestions", true } };
        auto replacement = runtime.addSource("reused", { { "event", newOffer } }, {}, newOffer);
        QCoro::waitFor(std::move(removed));
        QCoro::waitFor(std::move(replacement));
        QCoro::waitFor(runtime.call("reused", "inspect"));
        // Drain queued main-thread events already posted by the worker thread
        // before inspect completed; QCoro::waitFor returns as soon as its
        // future finishes without flushing other queued meta-calls.
        QCoreApplication::processEvents();
        require(events == QList<QVariantMap> { QVariantMap { { "capabilities", newOffer } } },
            "queued capability events from a removed generation cannot change a replacement account");
    }
    {
        // Resolve's media facts are admitted at the script boundary: whole
        // numbers or unsigned decimal strings, normalized, never coerced.
        ScriptRuntime runtime(SpoolTests::fixturePath("tests/providers/fixtures/resolve-metadata.mjs"), QVariantMap {});
        QCoro::waitFor(runtime.addSource("media", {}, {}));
        const auto resolve = [&runtime](const QVariantMap& result) {
            return runtime.call("media", "resolve", { { "result", result } });
        };
        const QVariantMap admitted = QCoro::waitFor(resolve({ { "url", "http://127.0.0.1/a.mkv" },
            { "source",
                QVariantMap { { "bitrate", 80000000 }, { "width", 3840 }, { "height", 2160 },
                    { "sizeBytes", "68719476736" }, { "runtimeTicks", 72000000000.0 } } },
            { "delivery", QVariantMap { { "bitrate", 0 }, { "sizeBytes", 5000000000.0 } } } }));
        const QVariantMap source = admitted.value("source").toMap();
        const QVariantMap delivery = admitted.value("delivery").toMap();
        require(source.value("sizeBytes").typeId() == QMetaType::LongLong
                && source.value("sizeBytes").toLongLong() == 68719476736LL
                && source.value("runtimeTicks").toLongLong() == 72000000000LL
                && source.value("bitrate").toLongLong() == 80000000 && delivery.value("bitrate").toLongLong() == 0
                && delivery.value("sizeBytes").toLongLong() == 5000000000LL,
            "resolve normalizes sizes, durations and bitrates losslessly beyond 32 bits");
        for (const QVariant& bad : QVariantList { true, 1.5, 0, -5, "-5", "12a", "", "99999999999999999999",
                 QVariant::fromValue(nullptr), QVariantList { 1 } }) {
            rejects(resolve({ { "url", "u" }, { "source", QVariantMap { { "sizeBytes", bad } } } }),
                "a size must be a positive whole number or unsigned decimal string");
            rejects(resolve({ { "url", "u" }, { "delivery", QVariantMap { { "runtimeTicks", bad } } } }),
                "a delivered duration must be a positive whole number or unsigned decimal string");
        }
        rejects(resolve({ { "url", "u" }, { "delivery", QVariantMap { { "bitrate", 2e12 } } } }),
            "a delivered bitrate above 1 Tbit/s is rejected");
        rejects(resolve({ { "url", "u" }, { "source", QVariantMap { { "width", 1.5 } } } }),
            "dimensions stay whole numbers");
        rejects(resolve({ { "url", "u" }, { "delivery", "fast" } }), "delivery must be an object");
        rejects(resolve({ { "url", "u" }, { "source", QVariantList {} } }), "source must be an object");
        const QVariantMap picked
            = QCoro::waitFor(resolve({ { "pick", QVariantMap { { "quality", "4k" } } }, { "source", "not yet" } }));
        require(picked.contains("pick"), "a picker answer is admitted until its follow-up resolve");
        // Providers build JS objects with undefined optional facts. Admit these
        // as omissions without losing known facts or accepting explicit null.
        const QVariantMap literal = QCoro::waitFor(runtime.call("media", "resolve", { { "literal", true } }));
        const QVariantMap literalSource = literal.value("source").toMap();
        require(literalSource.value("bitrate").typeId() == QMetaType::LongLong
                && literalSource.value("bitrate").toLongLong() == 1500000
                && literalSource.value("width").toInt() == 3840 && literalSource.value("height").toInt() == 2160,
            "known media facts survive undefined siblings");
        require(!literalSource.contains("sizeBytes") && !literalSource.contains("runtimeTicks"),
            "explicit undefined media facts are admitted as omissions, not invalid_result");
        require(!literal.contains("delivery"), "an undefined sibling is admitted as an omission");
        rejects(runtime.call("media", "resolve", { { "nullish", true } }),
            "null is not undefined: an explicit null size stays rejected");
    }
    {
        // Qt's collector leaves dead entries in weak collections, so a source
        // that got hold of one would later take the whole app down.
        ScriptRuntime runtime(SpoolTests::fixturePath("tests/providers/fixtures/weak-collections.mjs"), QVariantMap {});
        for (const char *name : { "WeakSet", "WeakMap", "WeakRef", "FinalizationRegistry" }) {
            for (const char *route : { "name", "evaluate", "global", "construct" })
                require(failure(runtime.addSource("weak", { { "name", name }, { "route", route } }, {}))
                        == "source_initialization_failed",
                    "a source that builds a weak collection fails at its start");
        }
        QCoro::waitFor(runtime.addSource("healthy", {}, {}));
        const QVariantMap reached = QCoro::waitFor(runtime.call("healthy", "reachable"));
        require(reached.value("strong").toBool() && reached.value("weak").toList().isEmpty(),
            "no built-in leads to a weak collection, and the module still serves its other accounts");
        ScriptRuntime importing(SpoolTests::fixturePath("tests/providers/fixtures/weak-import.mjs"), QVariantMap {});
        require(failure(importing.addSource("weak", {}, {})) == "module_unavailable",
            "a module that builds one while loading is unavailable");
    }
    {
        // Qt's collector frees what a suspended generator still holds, so a
        // source that resumed one would later take the whole app down.
        ScriptRuntime runtime(SpoolTests::fixturePath("tests/providers/fixtures/generators.mjs"), QVariantMap {});
        for (const char *route : { "next", "loop", "spread", "method", "construct" })
            require(
                failure(runtime.addSource("generator", { { "route", route } }, {})) == "source_initialization_failed",
                "a source that resumes a generator fails at its start");
        QCoro::waitFor(runtime.addSource("healthy", {}, {}));
        require(QCoro::waitFor(runtime.call("healthy", "iterate")).value("values").toList() == QVariantList { 1, 2, 4 },
            "the engine's own iterators still work");
    }
    QTcpServer server;
    require(server.listen(QHostAddress::LocalHost), "fixture server listens");
    const QString origin = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    // The same server over https. Its handshake takes half a second, as on
    // a slow device or with a long chain of certificates.
    struct SlowHandshake : QSslServer {
        void incomingConnection(qintptr socket) override
        {
            ++opened;
            QTimer::singleShot(500, this, [this, socket] { QSslServer::incomingConnection(socket); });
        }
        int opened = 0;
    } secure;
    const auto pem = [](const char *name) {
        QFile file(SpoolTests::fixturePath(name));
        require(file.open(QIODevice::ReadOnly), "the fixture certificate is readable");
        return file.readAll();
    };
    auto tls = QSslConfiguration::defaultConfiguration();
    tls.setLocalCertificate(QSslCertificate(pem("tests/fixtures/tls-test-cert.pem")));
    tls.setPrivateKey(QSslKey(pem("tests/fixtures/tls-test-key.pem"), QSsl::Rsa));
    secure.setSslConfiguration(tls);
    require(secure.listen(QHostAddress::LocalHost), "fixture server listens for https");
    const QString secureOrigin = QStringLiteral("https://127.0.0.1:%1").arg(secure.serverPort());
    QList<QByteArray> received;
    int retryGets = 0;
    int retryPosts = 0;
    int droppedPosts = 0;
    int closedSlow = 0;
    int thinkGets = 0;
    std::function<void()> cancelSlow;
    bool stuck = false;
    QList<int> speedSizes;
    constexpr int responseDelayMs = 125;
    QTimer speedReply;
    speedReply.setSingleShot(true);
    speedReply.setTimerType(Qt::PreciseTimer);
    qint64 servedBytes = 0;
    QSet<QString> speedNonces;
    QList<QTcpSocket *> failingRound;
    int speedActive = 0;
    int speedMaximum = 0;
    QSet<int> rangesWithData;
    bool withheldBody = false;
    int burstActive = 0;
    int burstPeak = 0;
    int burstServed = 0;
    int heldRequests = 0;
    const auto accept = [&](QTcpServer& from) {
        while (QTcpSocket *socket = from.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            QObject::connect(socket, &QTcpSocket::disconnected, &app, [socket, &speedActive] {
                if (socket->property("speedActive").toBool())
                    --speedActive;
            });
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                socket->setProperty("request", request);
                if (!request.contains("\r\n\r\n") || socket->property("answered").toBool())
                    return;
                if (request.startsWith("POST /closed-after-body ") && !request.endsWith("applied"))
                    return;
                socket->setProperty("answered", true);
                const bool firstOnConnection = !socket->property("asked").toBool();
                socket->setProperty("asked", true);
                received.append(request);
                const QUrl target(QString::fromLatin1(request.split(' ').value(1)));
                if (target.path() == QStringLiteral("/closed-after-headers")
                    || target.path() == QStringLiteral("/closed-after-body")) {
                    ++droppedPosts;
                    socket->disconnectFromHost();
                    return;
                }
                if (target.path() == QStringLiteral("/burst")) {
                    burstPeak = std::max(burstPeak, ++burstActive);
                    ++burstServed;
                    QTimer::singleShot(30, socket, [socket, &burstActive] {
                        --burstActive;
                        socket->write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                        socket->disconnectFromHost();
                    });
                    return;
                }
                if (target.path() == QStringLiteral("/held")) {
                    ++heldRequests;
                    return;
                }
                if (target.path() == QStringLiteral("/kept-open")) {
                    // Answered a little later, so that four asked together each open a
                    // connection, and every one stays open for the next request.
                    QTimer::singleShot(100, socket, [socket] {
                        socket->setProperty("request", QByteArray());
                        socket->setProperty("answered", false);
                        socket->write("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
                    });
                    return;
                }
                if (target.path().startsWith(QStringLiteral("/range"))) {
                    QByteArray range;
                    for (const QByteArray& header : request.split('\n')) {
                        if (header.toLower().startsWith("range: bytes="))
                            range = header.mid(13).trimmed();
                    }
                    const QList<QByteArray> bounds = range.split('-');
                    require(bounds.size() == 2, "media probe supplies a single byte range");
                    // A file of 4 MiB, or of 32 MiB on the paced line: a range that
                    // reaches past its end is answered up to the end, as servers do.
                    const int start = bounds[0].toInt();
                    const int size = target.path().startsWith("/range-link") ? 32 * 1024 * 1024 : 4 * 1024 * 1024;
                    const int end = int(std::min<qint64>(bounds[1].toLongLong(), size - 1));
                    require(start >= 0 && end >= start && bounds[1].toLongLong() - start < 256 * 1024 * 1024,
                        "a speed test asks for a bounded range inside the file");
                    require(request.contains("Authorization: a-token"), "media ranges use account authentication");
                    // What a request waits for its answer is all the test knows of the
                    // path's length: 50 ms is a short one, 200 ms a long one. Over https
                    // the first request on a connection waits 250 ms more, as one does
                    // that is held back until the handshake's end is acknowledged.
                    const bool distant = target.path().endsWith("distant");
                    const int answerMs
                        = (target.path().endsWith("far") || distant || target.path().endsWith("slow") ? 200 : 50)
                        + (firstOnConnection && qobject_cast<QSslSocket *>(socket) ? 250 : 0);
                    if (start == end && target.path().startsWith("/range-link")) {
                        // One byte, asked for to open the connection, which stays open.
                        QTimer::singleShot(answerMs, socket, [socket, start, size] {
                            socket->setProperty("request", QByteArray());
                            socket->setProperty("answered", false);
                            socket->write("HTTP/1.1 206 Partial Content\r\nContent-Range: bytes "
                                + QByteArray::number(start) + '-' + QByteArray::number(start) + '/'
                                + QByteArray::number(size) + "\r\nContent-Length: 1\r\n\r\nm");
                        });
                        return;
                    }
                    socket->setProperty("speedActive", true);
                    speedMaximum = std::max(speedMaximum, ++speedActive);
                    if (target.path() == QStringLiteral("/range-oversized")) {
                        // Ten bytes promised and eleven sent: too many at any speed.
                        socket->write("HTTP/1.1 206 Partial Content\r\nContent-Range: bytes "
                            + QByteArray::number(start) + '-' + QByteArray::number(start + 9) + '/'
                            + QByteArray::number(start + 10) + "\r\nConnection: close\r\n\r\n" + QByteArray(11, 'm'));
                        socket->disconnectFromHost();
                        return;
                    }
                    const int bytes = end - start + 1;
                    range = QByteArray::number(start) + '-' + QByteArray::number(end);
                    QByteArray responseRange = "bytes " + range + "/" + QByteArray::number(size);
                    if (target.path() == QStringLiteral("/range-wrong"))
                        responseRange = "bytes 1-" + QByteArray::number(bytes) + "/8388608";
                    if (target.path() == QStringLiteral("/range-short-total"))
                        responseRange = "bytes " + range + '/' + QByteArray::number(end);
                    const QByteArray status
                        = target.path() == QStringLiteral("/range-ignored") ? "200 OK" : "206 Partial Content";
                    QByteArray headers = "HTTP/1.1 " + status + "\r\nContent-Range: " + responseRange
                        + "\r\nContent-Length: " + QByteArray::number(bytes) + "\r\n";
                    if (target.path() == QStringLiteral("/range-h3"))
                        headers += "Alt-Svc: h3=\":443\"; ma=86400\r\n";
                    if (target.path().startsWith(QStringLiteral("/range-link"))) {
                        // One shared link with a 200 ms round trip and an optional per-connection cap.
                        // A sender that is still getting faster when the test runs out of time.
                        const bool rising = target.path().endsWith("rising");
                        const bool broken = target.path().endsWith("broken");
                        // One connection gets a little and then nothing, or is cut off.
                        if ((target.path().endsWith("stuck") || rising || broken) && !std::exchange(stuck, true)) {
                            socket->write(headers + "\r\n" + QByteArray(rising ? 0 : 100'000, 'm'));
                            if (broken)
                                QTimer::singleShot(1500, socket, [socket] { socket->disconnectFromHost(); });
                            return;
                        }
                        // A server that serves one client over four connections and no more.
                        const bool four = target.path().endsWith("four");
                        if (four && speedActive > 4) {
                            socket->write("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n"
                                          "Connection: close\r\n\r\n");
                            socket->disconnectFromHost();
                            return;
                        }
                        // The sixth request gets headers but no body. Five still fill the line.
                        const bool silent = target.path().endsWith("silent");
                        if (silent && speedActive == 6) {
                            withheldBody = true;
                            socket->write(headers + "Connection: close\r\n\r\n");
                            return;
                        }
                        const bool shared = silent || target.path().endsWith("shared");
                        // Or a line of 16 Mbit/s whose answers take 200 ms.
                        const int link = target.path().endsWith("slow") ? 2 : shared ? 8 : distant ? 16 : 80;
                        // A long path with room on it: the first four connections each
                        // hold what they were left with after an early loss, 17 Mbit/s,
                        // and one that joins has hardly begun after many seconds.
                        const bool longPath = target.path().endsWith("far");
                        const int lane = longPath                                          ? (speedActive > 4 ? 1 : 17)
                            : four || shared || distant || target.path().endsWith("jumpy") ? link
                                                                                           : std::min(link, 10);
                        const bool jumpy = target.path().endsWith("jumpy");
                        QTimer::singleShot(answerMs, socket,
                            [socket, headers, bytes, link, lane, rising, jumpy, longPath, silent, start,
                                &rangesWithData, &speedActive] {
                                socket->write(headers + "Connection: close\r\n\r\n");
                                auto *tick = new QTimer(socket);
                                tick->setTimerType(Qt::PreciseTimer);
                                QElapsedTimer sent;
                                sent.start();
                                QObject::connect(tick, &QTimer::timeout, socket,
                                    [socket, tick, link, lane, rising, jumpy, longPath, silent, start, &rangesWithData,
                                        &speedActive, sent, previousMs = 0LL, left = bytes]() mutable {
                                        // By the time that passed: a late tick on a busy machine is no slower link.
                                        // Keep fractional milliseconds across ticks.
                                        const auto now = sent.elapsed();
                                        const int time = 125 * int(now - previousMs);
                                        previousMs = now;
                                        // From 1 Mbit/s it doubles every four seconds. Or it jumps
                                        // between all and a quarter, as a line that loses packets does.
                                        const double part = rising    ? std::min(1.0, std::exp2(now / 4000.0) / link)
                                            : jumpy && now / 1500 % 2 ? 0.25
                                                                      : 1.0;
                                        const int senders = silent ? std::min(speedActive, 5) : speedActive;
                                        const int share = int(part
                                            * (longPath ? lane * time
                                                        : std::min(lane * time, link * time / std::max(1, senders))));
                                        const int chunk = std::min(left, share);
                                        if (socket->write(QByteArray(chunk, 'm')) > 0)
                                            rangesWithData.insert(start);
                                        left -= chunk;
                                        if (!left) {
                                            tick->stop();
                                            socket->disconnectFromHost();
                                        }
                                    });
                                tick->start(20);
                            });
                        return;
                    }
                    socket->write(headers + "Connection: close\r\n\r\n");
                    socket->write(QByteArray(bytes, 'm'));
                    socket->disconnectFromHost();
                    return;
                }
                if (target.path().startsWith(QStringLiteral("/speed"))) {
                    const QUrlQuery query(target);
                    const int bytes = query.queryItemValue(QStringLiteral("bytes")).toInt();
                    require(bytes > 0 && bytes <= 32 * 1024 * 1024, "benchmark requests bounded samples");
                    speedSizes.append(bytes);
                    const QString nonce = query.queryItemValue(QStringLiteral("nonce"));
                    const auto requireNonce = [&](bool condition, const char *message) {
                        if (condition)
                            return;
                        const QString path = target.path();
                        const int fixtureCase = path == QStringLiteral("/speed") ? 1
                            : path == QStringLiteral("/speed-error")             ? 2
                            : path == QStringLiteral("/speed-redirect")          ? 3
                            : path == QStringLiteral("/speed-truncated")         ? 4
                            : path == QStringLiteral("/speed-peer-error")        ? 6
                            : path == QStringLiteral("/speed-slow")              ? 7
                                                                                 : 0;
                        char failure[192];
                        std::snprintf(failure, sizeof failure,
                            "%s fixtureNumericCase=%d sampleBytes=%d requestOrdinal=%lld", message, fixtureCase, bytes,
                            static_cast<long long>(speedSizes.size()));
                        require(false, failure);
                    };
                    requireNonce(!nonce.isEmpty(), "benchmark cache-busting nonce is empty");
                    // Qt may resend an idempotent GET whose reply this fixture cut
                    // short; that is the same request again, not a reused nonce.
                    const bool mayAutoRetry = target.path() == QStringLiteral("/speed-truncated");
                    requireNonce(
                        mayAutoRetry || !speedNonces.contains(nonce), "benchmark cache-busting nonce is duplicated");
                    speedNonces.insert(nonce);
                    require(!request.contains("Cookie:"), "benchmark does not load shared cookies");
                    require(request.contains("Accept-Encoding: identity"), "benchmark requests uncompressed bytes");
                    socket->setProperty("speedActive", true);
                    speedMaximum = std::max(speedMaximum, ++speedActive);
                    if (target.path() == QStringLiteral("/speed-slow")) {
                        cancelSlow();
                        return;
                    }
                    if (target.path() == QStringLiteral("/speed-stall"))
                        return; // Leave the request open with no headers or body.
                    if (target.path() == QStringLiteral("/speed-peer-error")) {
                        failingRound.append(socket);
                        if (failingRound.size() == 2) {
                            failingRound.front()->write("HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n");
                            failingRound.front()->disconnectFromHost();
                        }
                        return;
                    }
                    if (target.path() == QStringLiteral("/speed-error")) {
                        socket->write("HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n");
                        socket->disconnectFromHost();
                        return;
                    }
                    if (target.path() == QStringLiteral("/speed-redirect")) {
                        socket->write("HTTP/1.1 302 Found\r\nLocation: /private\r\nContent-Length: 0\r\n\r\n");
                        socket->disconnectFromHost();
                        return;
                    }
                    if (target.path() == QStringLiteral("/speed-truncated")) {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(bytes)
                            + "\r\nConnection: close\r\n\r\nshort");
                        socket->disconnectFromHost();
                        return;
                    }
                    // Generated endpoints may return a pooled size-class buffer
                    // instead of trimming the rented allocation to the request.
                    int responseBytes = 1;
                    while (responseBytes < bytes)
                        responseBytes *= 2;
                    // Release the lanes in one burst. Staggered replies can give the probe
                    // a sustained transfer slope instead of the wall-time rate tested below.
                    QObject::connect(
                        &speedReply, &QTimer::timeout, socket,
                        [socket, responseBytes, &servedBytes] {
                            servedBytes += responseBytes;
                            socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(responseBytes)
                                + "\r\nSet-Cookie: speed=private\r\nConnection: close\r\n\r\n");
                            socket->write(QByteArray(responseBytes, 'x'));
                            socket->disconnectFromHost();
                        },
                        Qt::SingleShotConnection);
                    speedReply.start(responseDelayMs);
                    return;
                }
                if (request.startsWith("GET /slow ")) {
                    QObject::connect(socket, &QTcpSocket::disconnected, &app, [&] { ++closedSlow; });
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: 128\r\n\r\npartial");
                    cancelSlow();
                    return;
                }
                if (request.startsWith("GET /think ")) {
                    ++thinkGets;
                    QTimer::singleShot(5500, socket, [socket] {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
                        socket->disconnectFromHost();
                    });
                    return;
                }
                if (request.startsWith("GET /error ")) {
                    socket->write("HTTP/1.1 401 Unauthorized\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
                    socket->disconnectFromHost();
                    return;
                }
                if (target.path() == QStringLiteral("/bad") || target.path() == QStringLiteral("/invalid")) {
                    const QByteArray status
                        = target.path() == QStringLiteral("/bad") ? "400 Bad Request" : "422 Invalid";
                    socket->write("HTTP/1.1 " + status + "\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
                    socket->disconnectFromHost();
                    return;
                }
                if (target.path() == QStringLiteral("/retry")) {
                    const bool post = request.startsWith("POST ");
                    if (post)
                        ++retryPosts;
                    if (post || ++retryGets == 1) {
                        socket->write("HTTP/1.1 503 Unavailable\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
                        socket->disconnectFromHost();
                        return;
                    }
                }
                if (request.startsWith("GET /truncated ")) {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\n\r\n{}");
                    socket->disconnectFromHost();
                    return;
                }
                if (request.startsWith("GET /redirect ")) {
                    socket->write("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:1/private\r\nContent-Length: "
                                  "0\r\nConnection: close\r\n\r\n");
                    socket->disconnectFromHost();
                    return;
                }
                if (request.startsWith("GET /oversized ")) {
                    const QByteArray large(9 * 1024 * 1024, 'x');
                    socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(large.size())
                        + "\r\nConnection: close\r\n\r\n");
                    socket->write(large);
                    socket->disconnectFromHost();
                    return;
                }
                const QByteArray body = R"({"items":[{"id":"same-id","name":"Example"}],"cursor":"next"})";
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nSet-Cookie: "
                              "session=private\r\nConnection: close\r\nContent-Length: "
                    + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        }
    };
    QObject::connect(&server, &QTcpServer::newConnection, &app, [&] { accept(server); });
    QObject::connect(&secure, &QTcpServer::pendingConnectionAvailable, &app, [&] { accept(secure); });
    const QString entry = SpoolTests::fixturePath("tests/providers/fixtures/provider.mjs");
    // Nobody signed the fixture's certificate.
    ScriptRuntime::NetworkHooks hooks;
    hooks.network = [](QNetworkAccessManager *network) {
        QObject::connect(network, &QNetworkAccessManager::sslErrors, network,
            [](QNetworkReply *reply, const QList<QSslError>&) { reply->ignoreSslErrors(); });
    };
    auto runtime = std::make_unique<ScriptRuntime>(entry, QVariantMap {}, hooks);
    const auto add = [&](const QString& id) {
        return runtime->addSource(id, { { "origin", origin }, { "label", id }, { "token", id + "-token" } },
            { QUrl(origin), QUrl(secureOrigin) }, { { "speedTest", true } });
    };
    QCoro::waitFor(add("a"));
    QCoro::waitFor(add("b"));
    auto a = runtime->call("a", "page");
    auto b = runtime->call("b", "page");
    const auto pageA = QCoro::waitFor(std::move(a));
    const auto pageB = QCoro::waitFor(std::move(b));
    require(pageA.value("items").toList().front().toMap().value("title") == "a: Example", "source A owns its mapping");
    require(pageB.value("items").toList().front().toMap().value("title") == "b: Example", "source B owns its mapping");
    require(pageA.value("cursor") == "next", "opaque continuation survives conversion");
    require(pageA.value("calls").toInt() == 1 && pageB.value("calls").toInt() == 1,
        "source factories have independent state");
    require(received.size() == 2, "both concurrent sources request independently");
    require(received[0].contains("a-token") != received[1].contains("a-token"), "tokens do not cross source requests");
    QCoro::waitFor(runtime->call("b", "page"));
    require(!received.back().contains("Cookie:"), "shared transport does not inherit another source's cookies");
    require(QCoro::waitFor(runtime->call("a", "raw", { { "path", "error" } })).value("status").toInt() == 401,
        "HTTP errors remain provider-interpretable responses");
    require(QCoro::waitFor(runtime->call("a", "raw", { { "path", "bad" } })).value("status").toInt() == 400
            && QCoro::waitFor(runtime->call("a", "raw", { { "path", "invalid" } })).value("status").toInt() == 422,
        "a request the server refused is an answer, not an unreachable server");
    require(QCoro::waitFor(runtime->call("a", "raw", { { "path", "redirect" } })).value("status").toInt() == 302,
        "redirects are not followed with source credentials");
    require(QCoro::waitFor(runtime->call("a", "raw", { { "path", "think" } })).value("status").toInt() == 200
            && thinkGets == 1,
        "a slow server's first response byte is bounded by the call deadline, not the body stall watchdog");
    require(QCoro::waitFor(runtime->call("a", "raw", { { "path", "retry" } })).value("status").toInt() == 200
            && retryGets == 2,
        "an HTTP 503 GET recovers with a bounded retry");
    require(
        QCoro::waitFor(runtime->call("a", "raw", { { "path", "retry" }, { "method", "POST" } })).value("status").toInt()
                == 503
            && retryPosts == 1,
        "an HTTP 503 mutation returns the response without replaying the request");
    rejects(runtime->call("a", "raw", { { "path", "closed-after-headers" }, { "method", "POST" } }),
        "connection close after an empty mutation rejects");
    rejects(runtime->call("a", "raw", { { "path", "closed-after-body" }, { "method", "POST" }, { "body", "applied" } }),
        "connection close after an uploaded mutation rejects");
    require(droppedPosts == 2, "Qt reconnects never resend a mutation after an ambiguous connection close");
    rejects(runtime->call("a", "raw", { { "path", "oversized" } }), "decompressed responses are bounded");
    rejects(runtime->call("a", "raw", { { "path", "truncated" } }), "truncated successful responses reject");
    require(QCoro::waitFor(runtime->call("a", "delay", { { "milliseconds", 10 } })).value("completed").toBool(),
        "native worker timers resume source Promise continuations");
    rejects(runtime->call("a", "delay", { { "milliseconds", -1 } }), "negative delay rejected");
    rejects(runtime->call("a", "delay", { { "milliseconds", 10001 } }), "timer duration is bounded");
    rejects(runtime->call("a", "delay", { { "milliseconds", 1.5 } }), "fractional timer values are not truncated");
    rejects(
        runtime->call("a", "delay", { { "milliseconds", 4294967296.0 } }), "timer values cannot wrap native integers");
    rejects(runtime->call("a", "denied", { { "url", "http://127.0.0.1:1/private" } }), "unauthorised origin rejected");
    // Requests past the four in flight wait their turn instead of failing.
    const auto burst = QCoro::waitFor(runtime->call("a", "burst", { { "count", 8 }, { "path", "burst" } }));
    require(burst.value("statuses").toList() == QVariantList(8, 200) && burstServed == 8 && burstPeak <= 4,
        "an operation's fifth to eighth requests queue behind the four in flight and all complete");
    QCoro::waitFor(runtime->call("a", "burst", { { "count", 8 }, { "path", "held" }, { "abandon", true } }));
    require(QCoro::waitFor(runtime->call("a", "burst", { { "count", 69 }, { "path", "held" } })).value("error")
            == "request_limit",
        "a bounded queue refuses with its own code once full");
    require(heldRequests <= 8, "queued requests never start after their operation settles");
    rejects(runtime->call("a", "throws"), "synchronous exceptions settle operations");
    rejects(runtime->call("a", "cycle"), "cyclic results fail bounded conversion");
    rejects(runtime->call("a", "largeInteger"), "unsafe integer results rejected");
    const QVariantList reportRows { QVariantMap {
                                        { "itemId", "same" }, { "entryId", "first" }, { "mediaType", "audio" } },
        QVariantMap { { "itemId", "same" }, { "entryId", "second" }, { "mediaType", "audio" } } };
    const QVariantMap reportArguments { { "queue", QVariantMap { { "revision", "1" }, { "items", reportRows } } },
        { "positionTicks", QStringLiteral("9007199254740993") }, { "afterEntryId", QVariant::fromValue(nullptr) } };
    QCoro::waitFor(runtime->call("a", "report", reportArguments));
    const QVariantMap recordedReport
        = QCoro::waitFor(runtime->call("a", "reportStats")).value("reports").toList().first().toMap();
    require(recordedReport.value("queue").toMap().value("items").toList() == reportRows
            && recordedReport.value("positionTicks").toString() == "9007199254740993"
            && recordedReport.contains("afterEntryId") && recordedReport.value("afterEntryId").isNull()
            && !recordedReport.contains("queueIndex"),
        "nested report arrays preserve duplicate occurrences, tick strings, explicit null and omitted fields");
    QVariantMap deepArguments { { "value", true } };
    for (int depth = 0; depth < 21; ++depth)
        deepArguments = { { "nested", deepArguments } };
    rejects(runtime->call("a", "bump", deepArguments), "over-depth arguments reject before invoking provider code");
    rejects(runtime->call("a", "bump", { { "rows", QVariantList(10001, 1) } }),
        "overlong native argument arrays reject before invoking provider code");
    require(QCoro::waitFor(runtime->call("a", "state")).value("calls").toInt() == 1,
        "rejected argument trees cannot mutate source state");
    rejects(runtime->call("a", "missing"), "missing feature reports unsupported operation");
    const auto code = [&](const char *method) {
        try {
            QCoro::waitFor(runtime->call("a", method));
        } catch (const std::exception& error) {
            return QByteArray(error.what());
        }
        return QByteArray();
    };
    require(code("expired") == "http_401", "a snake_case error code crosses to native code as is");
    require(code("throws") == "provider_error", "any other error text is replaced");

    const auto speedCode = [&](QVariantMap arguments) {
        try {
            QCoro::waitFor(runtime->call("a", "speedTest", std::move(arguments)));
        } catch (const std::exception& error) {
            return QByteArray(error.what());
        }
        return QByteArray();
    };
    const auto waitForSpeedAbort = [&] {
        SpoolTests::waitForEvent([&] { return speedActive == 0; }, 2000);
        require(speedActive == 0, "settled benchmark leaves no live peer requests");
    };
    require(!QCoro::waitFor(runtime->call("a", "speedHosts")).value("sourceCanMeasure").toBool(),
        "persistent source host cannot start operation-scoped benchmarks");
    int speedGuiTurns = 0;
    QTimer speedResponsiveness;
    QObject::connect(&speedResponsiveness, &QTimer::timeout, &app, [&] { ++speedGuiTurns; });
    speedResponsiveness.start(10);
    const auto measurement = awaitCall("generated speed test", runtime->call("a", "speedTest"));
    speedResponsiveness.stop();
    waitForSpeedAbort();
    // This machine answers faster than any film needs, so the test stops
    // early and cannot say where the line's limit is.
    require(measurement.value("at-least-bitrate").toLongLong() >= 200'000'000
            && measurement.value("about-bitrate").toLongLong() == 0 && measurement.value("bitrate").toLongLong() == 0,
        "a test that ends before the rate settled says at least, and holds no film back");
    require(measurement.value("http-version").toInt() == 11 && measurement.value("connections").toInt() == 4
            && measurement.value("first-byte-seconds").toDouble() >= (responseDelayMs - 25) / 1000.0,
        "the result says how it was measured");
    require(measurement.value("received-bytes").toLongLong() > 0
            && measurement.value("received-bytes").toLongLong() <= servedBytes
            && servedBytes <= 2LL * 256 * 1024 * 1024,
        "a test fetches no more than its budget, and counts what it fetched");
    require(speedMaximum >= 4 && speedGuiTurns >= 5, "four connections download together without blocking GUI events");
    int sentRanges = 0;
    const auto simulate = [&](const QString& path, const QString& from = {}) {
        speedMaximum = 0;
        rangesWithData.clear();
        withheldBody = false;
        stuck = false;
        const auto result = awaitCall("paced speed test",
            runtime->call("a", "speedTest",
                { { "url", (from.isEmpty() ? origin : from) + "/range-link" + path }, { "range", true } }));
        sentRanges = int(rangesWithData.size());
        waitForSpeedAbort();
        std::fprintf(stderr,
            "Paced link %s peak=%d rangesWithData=%d connections=%d about=%.2f at least=%.2f Mbit/s in %.1f s\n",
            qPrintable(path), speedMaximum, sentRanges, result.value("connections").toInt(),
            result.value("about-bitrate").toDouble() / 1e6, result.value("at-least-bitrate").toDouble() / 1e6,
            result.value("elapsed-seconds").toDouble());
        require(result.value("bitrate").toLongLong() == result.value("about-bitrate").toLongLong() * 3 / 4,
            "a film is held to three quarters of a settled rate");
        return result;
    };
    const auto about = [](const QVariantMap& result) { return result.value("about-bitrate").toDouble() / 1e6; };
    const auto atLeast = [](const QVariantMap& result) { return result.value("at-least-bitrate").toDouble() / 1e6; };
    // The answers come 50 ms after the requests, and the rate is counted
    // from the first byte: waiting for the server is no part of the line.
    const QVariantMap shared = simulate("shared");
    require(
        about(shared) > 6.5 && about(shared) < 10, "a line of 8 Mbit/s is found whatever the wait for the first byte");
    // A request from the generated test may still reach the server as this
    // one starts. Count distinct ranges that sent data, not overlapping sockets.
    require(sentRanges == 6 && shared.value("connections").toInt() == 6,
        "a settled rate counts once it stayed the same with two more connections");
    const QVariantMap silent = simulate("silent");
    require(withheldBody && sentRanges == 5 && about(silent) == 0 && atLeast(silent) > 6.5,
        "one extra connection delivering bytes cannot confirm the limit");
    // Over https each connection takes half a second to open, and its first
    // request waits 300 ms for an answer. The path is no longer for either:
    // a request over a connection that is open is answered after 50 ms.
    const QVariantMap encrypted = simulate("shared", secureOrigin);
    require(about(encrypted) > 6.5 && about(encrypted) < 10,
        "a line at its limit is found over https: opening a connection is no part of the path");
    // Four connections that are open already answer after 200 ms, which is
    // all the path is known by. Two more with room bring a tenth of
    // 16 Mbit/s in the time only on a path of 147 ms or less.
    {
        QNetworkAccessManager network;
        hooks.network(&network);
        const int openedBefore = secure.opened;
        // HTTP/1.1 only, as the test's own requests: Qt keeps such connections
        // apart from those that may speak HTTP/2.
        int answered = 0;
        for (int request = 0; request < 4; ++request) {
            QNetworkRequest opening(QUrl(secureOrigin + "/kept-open"));
            opening.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
            QNetworkReply *reply = network.get(opening);
            QObject::connect(reply, &QNetworkReply::finished, &app, [&answered, reply] {
                ++answered;
                reply->deleteLater();
            });
        }
        SpoolTests::waitForEvent([&] { return answered == 4; }, 5000);
        require(
            answered == 4 && secure.opened == openedBefore + 4, "four requests asked together open four connections");
        Spool::ScriptAccess access;
        access.network = &network;
        access.origins = { QUrl(secureOrigin) };
        QVariantMap distant;
        bool done = false;
        Spool::SpeedTest test(
            &access,
            [&](const QString& error, QVariantMap result) {
                require(error.isEmpty(), "a test over connections that were open measures as any other");
                distant = std::move(result);
                done = true;
            },
            &app);
        test.start({ { "url", secureOrigin + "/range-linkdistant" }, { "range", true },
            { "headers", QVariantMap { { "Authorization", "a-token" } } } });
        SpoolTests::waitForEvent([&] { return done; }, Spool::SpeedTest::kLongestMs + 5000);
        require(done && secure.opened == openedBefore + 6 && distant.value("connections").toInt() == 6,
            "the test's first four requests go over the connections that were open");
        std::fprintf(stderr, "Paced link distant about=%.2f at least=%.2f Mbit/s\n", about(distant), atLeast(distant));
        require(about(distant) == 0 && atLeast(distant) > 12,
            "a long path is no short one because the connections were open already");
        waitForSpeedAbort();
    }
    const QVariantMap jumpy = simulate("jumpy");
    require(about(jumpy) == 0 && atLeast(jumpy) > 40,
        "a rate that jumps about is no line at its limit, even when its mean stays the same");
    const QVariantMap limited = simulate("limited");
    require(about(limited) == 0 && atLeast(limited) > 30,
        "a server that limits each connection is no line at its limit: more connections bring more");
    // The four hold 68 Mbit/s between them and the two bring 2 more: within
    // a tenth of what it was. With answers that take 200 ms the path may be
    // one on which two connections with room bring a tenth of 8 Mbit/s in
    // the time, and not of 68.
    const QVariantMap longPath = simulate("far");
    require(about(longPath) == 0 && atLeast(longPath) > 55 && longPath.value("connections").toInt() == 6,
        "a rate that lies flat on a long path proves no limit: two more connections had no time to bring more");
    const QVariantMap slow = simulate("slow");
    require(about(slow) > 1.6 && about(slow) < 2.5, "a slow line is measured as slow");
    require(atLeast(simulate("stuck")) > 15, "one connection that stops does not stop the test");
    const QVariantMap broken = simulate("broken");
    require(about(broken) == 0 && atLeast(broken) > 15,
        "a connection cut off while the others deliver ends the test with what arrived, not with an error");
    const QVariantMap four = simulate("four");
    require(about(four) == 0 && atLeast(four) > 65,
        "a server that refuses a fifth connection leaves the rate unconfirmed, and the test still says what arrived");
    // What the television's test did on 30 Dec: it ran out of time while the
    // sender was still starting, and gave what it had seen as the line's speed.
    // One of the connections stands still all the while, as one of four does
    // on a long line: that is no failure either.
    stuck = false;
    const auto rising = awaitCall("speed test on a sender still starting",
        runtime->call("a", "speedTest", { { "url", origin + "/range-linkrising" }, { "range", true } }));
    waitForSpeedAbort();
    require(rising.value("about-bitrate").toLongLong() == 0 && rising.value("bitrate").toLongLong() == 0
            && rising.value("at-least-bitrate").toLongLong() > 5'000'000,
        "a rate that still rises when the test ends is no limit: it says at least");

    const auto ranged = awaitCall("ranged speed test on a short file",
        runtime->call("a", "speedTest", { { "url", origin + "/range" }, { "range", true } }));
    waitForSpeedAbort();
    require(received.back().contains("Authorization: a-token"), "the test passes the source's sign-in headers");
    require(ranged.value("at-least-bitrate").toLongLong() >= 1000000,
        "a file shorter than the test is fetched again until the test can say something");
    const auto overlapping = awaitCall("overlapping speed tests", runtime->call("a", "overlappingSpeedTests"));
    require(overlapping.value("error") == "request_denied" && overlapping.value("atLeast").toLongLong() >= 1000000,
        "a second test beside the first is refused");
    waitForSpeedAbort();
    require(speedCode({ { "url", origin + "/range-ignored" }, { "range", true } }) == "http_200",
        "a server ignoring Range cannot benchmark a full media download");
    require(speedCode({ { "url", origin + "/range-wrong" }, { "range", true } }) == "invalid_sample",
        "a same-size response from the wrong offset is not a valid sample");
    require(speedCode({ { "url", origin + "/range-short-total" }, { "range", true } }) == "invalid_sample",
        "Content-Range total must include every requested byte");
    const qsizetype beforeDenied = received.size();
    require(speedCode({ { "url", "http://127.0.0.1:1/private?bytes={bytes}&nonce={nonce}" } }) == "request_denied",
        "benchmark denies ungranted origins");
    require(speedCode({ { "url", "file:///tmp/sample?bytes={bytes}&nonce={nonce}" } }) == "request_denied",
        "benchmark permits only HTTP(S)");
    require(speedCode({ { "url", origin + "/speed?nonce={nonce}" } }) == "request_denied",
        "benchmark requires a requested-byte placeholder");
    require(speedCode({ { "url", origin + "/speed?bytes={bytes}" } }) == "request_denied",
        "benchmark requires cache-busting nonces");
    require(speedCode({ { "headers", QVariantMap { { "Host", "other.invalid" } } } }) == "header_denied",
        "benchmark cannot override the validated authority");
    require(speedCode({ { "headers", QVariantMap { { "X-Test", "bad\r\nInjected: yes" } } } }) == "header_denied",
        "benchmark rejects header injection");
    require(speedCode({ { "headers", QVariantMap { { "Range", "bytes=0-" } } } }) == "header_denied",
        "providers cannot replace bounded probe ranges with an unbounded download");
    // The last requests of the refused range tests above may still arrive.
    require(std::none_of(received.cbegin() + beforeDenied, received.cend(),
                [](const QByteArray& request) { return request.startsWith("GET /speed"); }),
        "invalid benchmarks send no network requests");
    require(speedCode({ { "path", "speed-error" } }) == "http_401", "benchmark preserves authentication failures");
    require(speedCode({ { "path", "speed-redirect" } }) == "http_302", "benchmark never follows a redirect");
    require(!speedCode({ { "path", "speed-truncated" } }).isEmpty(), "incomplete samples cannot yield a bitrate");
    require(speedCode({ { "url", origin + "/range-oversized" }, { "range", true } }) == "response_limit",
        "benchmark bounds streamed bytes");
    require(speedCode({ { "path", "speed-peer-error" } }) == "http_401", "one refused connection fails the test");
    waitForSpeedAbort();
    require(speedCode({ { "path", "speed-stall" } }) == "network_error",
        "a benchmark that receives no bytes rejects with a network error");
    waitForSpeedAbort();
    cancelSlow = [&] { runtime->cancelScope("a", "speed-cancel"); };
    rejects(runtime->call("a", "speedTest", { { "path", "speed-slow" } }, "speed-cancel"),
        "scope cancellation settles an active benchmark");
    waitForSpeedAbort();
    require(QCoro::waitFor(runtime->call("a", "state")).value("calls").toInt() == 1,
        "benchmark cancellation leaves the source usable");
    cancelSlow = [&] { runtime->removeSource("a"); };
    rejects(
        runtime->call("a", "speedTest", { { "path", "speed-slow" } }), "source removal cancels benchmark transport");
    waitForSpeedAbort();
    QCoro::waitFor(add("a"));

    QStringList events;
    QObject::connect(runtime.get(), &ScriptRuntime::event, &app,
        [&events](const QString& source, const QString& type, const QVariantMap& payload) {
            events.append(source + '/' + type + '/' + payload.value("itemId").toString());
        });
    QCoro::waitFor(runtime->call("b", "announce", { { "itemId", "x" } }));
    SpoolTests::waitForEvent([&] { return !events.isEmpty(); }, 2000);
    require(events == QStringList { "b/changed/x" }, "host.emit from a source arrives tagged with that source");
    cancelSlow = [&] { runtime->cancelScope("a", "http-cancel"); };
    rejects(runtime->call("a", "raw", { { "path", "slow" } }, "http-cancel"),
        "cancelling a scope settles an in-flight provider HTTP call");
    SpoolTests::waitForEvent([&] { return closedSlow; }, 2000);
    require(closedSlow == 1, "cancelling provider HTTP closes the in-flight connection");
    auto pendingTimer = runtime->call("a", "delay", { { "milliseconds", 10000 } });
    cancelSlow = [&] { runtime->removeSource("a"); };
    auto pending = runtime->call("a", "raw", { { "path", "slow" } });
    rejects(std::move(pending), "source removal cancels pending operations");
    rejects(std::move(pendingTimer), "source removal also cancels timer continuations");
    require(QCoro::waitFor(runtime->call("b", "state")).value("calls").toInt() == 2,
        "removal leaves other source operational");
    QCoro::waitFor(add("a"));
    require(QCoro::waitFor(runtime->call("a", "state")).value("calls").toInt() == 0,
        "replacement gets a fresh source generation");
    rejects(runtime->call("b", "never"), "operation deadline settles a Promise that never resolves");
    require(QCoro::waitFor(runtime->call("b", "state")).value("calls").toInt() == 2,
        "timing out one operation does not disable the source");
    auto shutdownPending = runtime->call("b", "never");
    runtime.reset();
    rejects(std::move(shutdownPending), "shutdown settles retained operations");

    {
        // Home asks for every row at once: past eight running operations an
        // account's calls wait rather than fail, each freed slot goes to the
        // next waiting scope in turn, and a waiting call is cancelled with its
        // scope or its source.
        ScriptRuntime burst(entry, QVariantMap {});
        for (const char *id : { "a", "b", "c" })
            QCoro::waitFor(burst.addSource(id, {}, {}));
        const auto started
            = [&] { return QCoro::waitFor(burst.call("b", "startedHeld")).value("started").toStringList(); };
        // Lets the oldest held operation finish and returns what then started.
        const auto releaseOne = [&] {
            const qsizetype before = started().size();
            QCoro::waitFor(burst.call("b", "releaseHeld"));
            QStringList now;
            SpoolTests::waitForCondition(
                [&] {
                    now = started();
                    return now.size() != before;
                },
                5000);
            return now;
        };
        std::vector<QCoro::Task<QVariantMap>> calls;
        for (int index = 1; index <= 10; ++index)
            calls.push_back(burst.call("a", "hold", { { "label", QStringLiteral("home%1").arg(index) } }, "home"));
        calls.push_back(burst.call("a", "hold", { { "label", "search" } }, "search"));
        auto cancelled = burst.call("a", "hold", { { "label", "cancelled" } }, "cancelled");
        require(started().size() == 8, "an account runs eight operations and the rest wait");
        burst.cancelScope("a", "cancelled");
        rejects(std::move(cancelled), "cancelling a scope drops its waiting operations");
        require(releaseOne().last() == "home9", "a freed slot starts the oldest waiting scope's next call");
        require(releaseOne().last() == "search", "the next slot goes to the next scope, not the same scope again");
        while (started().size() < 11)
            releaseOne();
        for (int index = 0; index < 11; ++index)
            QCoro::waitFor(burst.call("b", "releaseHeld"));
        QStringList finished;
        for (auto& call : calls)
            finished.append(QCoro::waitFor(std::move(call)).value("label").toString());
        require(finished.size() == 11 && finished.contains("search") && !started().contains("cancelled"),
            "every waiting call runs once a slot frees, and a cancelled one never runs");

        // The wait is bounded: past 64 waiting calls an account's next call fails.
        std::vector<QCoro::Task<QVariantMap>> flood;
        for (int index = 0; index < 8 + 64; ++index)
            flood.push_back(burst.call("c", "hold", { { "label", "flood" } }));
        started();
        rejects(burst.call("c", "hold", { { "label", "overflow" } }), "an account's waiting calls are bounded");
        burst.removeSource("c");
        for (auto& call : flood)
            rejects(std::move(call), "removing a source settles its running and waiting calls");
    }

    {
        // The worker can be busy for a while, so a burst posted meanwhile sits
        // in the cross-thread mailbox unread. Home posts one call per library
        // at once: past 64 unread, the mailbox used to fail calls the worker
        // would have queued, so a large library left its rows empty.
        ScriptRuntime stalled(entry, QVariantMap {});
        for (const char *id : { "a", "b" })
            QCoro::waitFor(stalled.addSource(id, {}, {}));
        auto busy = stalled.call("b", "busy", { { "milliseconds", 200 } });
        std::vector<QCoro::Task<QVariantMap>> burst;
        for (int index = 0; index < 8 + 64; ++index)
            burst.push_back(stalled.call("a", "hold", { { "label", "row" } }));
        QCoro::waitFor(std::move(busy));
        QElapsedTimer wait;
        wait.start();
        int released = 0;
        while (released < 8 + 64 && wait.elapsed() < 10000) {
            if (QCoro::waitFor(stalled.call("b", "releaseHeld")).value("released").toBool())
                ++released;
        }
        for (auto& call : burst)
            QCoro::waitFor(std::move(call));
        require(released == 8 + 64, "a burst posted while the worker is busy waits rather than fails");
    }

    for (const QString method : { QStringLiteral("spin"), QStringLiteral("asyncSpin"), QStringLiteral("timerSpin") }) {
        ScriptRuntime runaway(entry, QVariantMap {});
        QCoro::waitFor(runaway.addSource("a", {}, {}));
        QElapsedTimer elapsed;
        elapsed.start();
        int guiTurns = 0;
        QTimer responsiveness;
        QObject::connect(&responsiveness, &QTimer::timeout, &app, [&] { ++guiTurns; });
        responsiveness.start(10);
        rejects(runaway.call("a", method), "runaway JS is interrupted including Promise continuations");
        // The budget is worker CPU time, so a loaded runner stretches it in
        // wall time; 10 s still lies well inside the 15 s operation deadline.
        require(elapsed.elapsed() < 10000 && guiTurns >= 5, "watchdog bounds runaway work without blocking GUI events");
        rejects(runaway.call("a", "state"), "interrupted module is disabled rather than silently reused");
    }
    {
        // Socket messages reach script from a socket notifier, which the
        // worker's dispatcher runs after it has stopped the watchdog to sleep.
        QWebSocketServer server(QStringLiteral("spin"), QWebSocketServer::NonSecureMode);
        require(server.listen(QHostAddress::LocalHost), "listen for the socket fixture");
        ScriptRuntime runaway(entry, QVariantMap {});
        QCoro::waitFor(runaway.addSource("a", {}, { QUrl(QStringLiteral("*")) }));
        const auto opened = awaitCall("socketSpin setup",
            runaway.call(
                "a", "socketSpin", { { "url", QStringLiteral("ws://127.0.0.1:%1").arg(server.serverPort()) } }));
        require(opened.value("opened").toBool(), "socket setup completes");
        SpoolTests::waitUntil([&] { return runaway.listening("a"); }, "a connected socket needs no periodic reading");

        // The handshake can finish before the setup Promise settles. Hold the
        // message until setup returns so the watchdog only interrupts the callback.
        QEventLoop loop;
        bool interrupted = false;
        QObject::connect(&runaway, &ScriptRuntime::interrupted, &loop, [&] {
            interrupted = true;
            loop.quit();
        });
        const auto sendSpin = [&server] {
            if (QWebSocket *peer = server.nextPendingConnection()) {
                peer->setParent(&server);
                require(peer->sendTextMessage(QStringLiteral("spin")) > 0, "send the runaway socket message");
            }
        };
        QObject::connect(&server, &QWebSocketServer::newConnection, &loop, sendSpin);
        sendSpin();
        QTimer::singleShot(10000, &loop, &QEventLoop::quit);
        loop.exec();
        require(interrupted, "runaway JS in a socket callback is interrupted");
        rejects(runaway.call("a", "state"), "a module interrupted in a socket callback is disabled");
    }
    idleWorker.join();
    require(!idle.interruptedWithinBudget, "time the worker does not run does not spend the script budget");
    require(idle.interruptedAfterMs >= 14900,
        "a worker held without spending CPU is interrupted at the operation deadline, never before");
    return 0;
}
