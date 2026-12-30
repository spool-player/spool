#include "ScriptRuntime.h"
#include "common/HttpRequest.h"

#include "MediaDomain.h"

#include "LanProbe.h"
#include "ScriptBridge.h"
#include "WeakCollections.h"

#include <QAbstractEventDispatcher>
#include <QCoroFuture>
#include <QFuture>
#include <QNetworkAccessManager>
#include <QPromise>
#include <QSslConfiguration>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <optional>
#include <stdexcept>
#include <utility>

namespace Spool {
namespace {

    // A positive whole count of bytes or ticks: a safe-integer number (the
    // script boundary already bounds numbers to 2^53) or an unsigned decimal
    // string that fits qint64. Providers omit what they do not know.
    std::optional<qint64> positiveCount(const QVariant& value)
    {
        if (value.typeId() == QMetaType::Double) {
            const double number = value.toDouble();
            if (number >= 1 && number == std::floor(number))
                return static_cast<qint64>(number);
            return std::nullopt;
        }
        if (value.typeId() != QMetaType::QString)
            return std::nullopt;
        const QString text = value.toString();
        if (text.isEmpty() || text.size() > 19
            || std::any_of(text.cbegin(), text.cend(), [](QChar c) { return c < u'0' || c > u'9'; }))
            return std::nullopt;
        bool valid = false;
        const qint64 number = text.toLongLong(&valid);
        return valid && number >= 1 ? std::optional<qint64>(number) : std::nullopt;
    }

    // Bitrates and dimensions keep their meaning: a whole number, 0 unknown.
    std::optional<qint64> wholeNumber(const QVariant& value, double maximum)
    {
        if (value.typeId() != QMetaType::Double)
            return std::nullopt;
        const double number = value.toDouble();
        if (!(number >= 0 && number <= maximum) || number != std::floor(number))
            return std::nullopt;
        return static_cast<qint64>(number);
    }

    // Admit resolve's media facts before anything reads them leniently. A
    // picker answer carries no media yet; its follow-up resolve is checked.
    void admitResolvedMedia(QVariantMap& result)
    {
        if (result.contains(QStringLiteral("pick")))
            return;
        struct Field {
            const char *name;
            double maximum; // < 0: positive count
        };
        const auto admit = [&result](const char *key, std::initializer_list<Field> fields) {
            const QString name = QLatin1String(key);
            if (!result.contains(name))
                return;
            const QVariant raw = result.value(name);
            if (raw.typeId() != QMetaType::QVariantMap)
                throw std::runtime_error("invalid_result");
            QVariantMap map = raw.toMap();
            for (const Field& field : fields) {
                const QString fieldName = QLatin1String(field.name);
                if (!map.contains(fieldName))
                    continue;
                const auto value = field.maximum < 0 ? positiveCount(map.value(fieldName))
                                                     : wholeNumber(map.value(fieldName), field.maximum);
                if (!value)
                    throw std::runtime_error("invalid_result");
                map.insert(fieldName, *value);
            }
            result.insert(name, map);
        };
        admit("source",
            { { "bitrate", 1e12 }, { "width", 2147483647.0 }, { "height", 2147483647.0 }, { "sizeBytes", -1 },
                { "runtimeTicks", -1 } });
        admit("delivery", { { "bitrate", 1e12 }, { "sizeBytes", -1 }, { "runtimeTicks", -1 } });
    }
    template <typename T> void fail(const std::shared_ptr<QPromise<T>>& promise, const char *code)
    {
        promise->setException(std::make_exception_ptr(std::runtime_error(code)));
        promise->finish();
    }

    template <typename T> QCoro::Task<T> awaitResult(QFuture<T> future)
    {
        auto result = qCoro(future);
        co_return co_await result.takeResult();
    }

    // QVariant container conversion can produce Qt sequence wrappers rather
    // than JavaScript arrays, including inside an otherwise ordinary object.
    // Provider Value trees must have native JS containers all the way down.
    QJSValue scriptValue(
        QJSEngine *engine, const QVariant& value, int& nodes, qsizetype& bytes, int depth, int maximumArray)
    {
        if (++nodes > 50000 || depth > 20 || bytes > 4 * 1024 * 1024)
            throw std::runtime_error("argument_limit");
        const auto countText = [&bytes](const QString& text) {
            bytes += text.size() * sizeof(QChar);
            if (bytes > 4 * 1024 * 1024)
                throw std::runtime_error("argument_limit");
        };
        switch (value.metaType().id()) {
        case QMetaType::UnknownType:
            return QJSValue(QJSValue::UndefinedValue);
        case QMetaType::Nullptr:
            return QJSValue(QJSValue::NullValue);
        case QMetaType::QVariantMap: {
            QJSValue object = engine->newObject();
            // Populate own data properties without invoking inherited setters
            // (notably __proto__), then retain ordinary object compatibility.
            const QJSValue prototype = object.prototype();
            object.setPrototype(QJSValue(QJSValue::NullValue));
            const auto map = value.toMap();
            for (auto it = map.cbegin(); it != map.cend(); ++it) {
                countText(it.key());
                object.setProperty(it.key(), scriptValue(engine, it.value(), nodes, bytes, depth + 1, maximumArray));
            }
            object.setPrototype(prototype);
            return object;
        }
        case QMetaType::QVariantList: {
            const auto list = value.toList();
            if (list.size() > maximumArray)
                throw std::runtime_error("argument_limit");
            QJSValue array = engine->newArray(static_cast<uint>(list.size()));
            const QJSValue prototype = array.prototype();
            array.setPrototype(QJSValue(QJSValue::NullValue));
            for (qsizetype index = 0; index < list.size(); ++index)
                array.setProperty(static_cast<uint>(index),
                    scriptValue(engine, list.at(index), nodes, bytes, depth + 1, maximumArray));
            array.setPrototype(prototype);
            return array;
        }
        case QMetaType::QStringList: {
            const auto list = value.toStringList();
            if (list.size() > maximumArray)
                throw std::runtime_error("argument_limit");
            QJSValue array = engine->newArray(static_cast<uint>(list.size()));
            const QJSValue prototype = array.prototype();
            array.setPrototype(QJSValue(QJSValue::NullValue));
            for (qsizetype index = 0; index < list.size(); ++index)
                array.setProperty(static_cast<uint>(index),
                    scriptValue(engine, list.at(index), nodes, bytes, depth + 1, maximumArray));
            array.setPrototype(prototype);
            return array;
        }
        case QMetaType::QString:
            countText(value.toString());
            break;
        case QMetaType::Bool:
        case QMetaType::Int:
        case QMetaType::UInt:
        case QMetaType::LongLong:
        case QMetaType::ULongLong:
        case QMetaType::Double:
        case QMetaType::Float:
        case QMetaType::Long:
        case QMetaType::ULong:
        case QMetaType::Short:
        case QMetaType::UShort:
        case QMetaType::Char:
        case QMetaType::SChar:
        case QMetaType::UChar:
            break;
        default:
            throw std::runtime_error("invalid_arguments");
        }
        return engine->toScriptValue(value);
    }

    QJSValue scriptValue(QJSEngine *engine, const QVariantMap& value, int maximumArray = 10000)
    {
        int nodes = 0;
        qsizetype bytes = 0;
        return scriptValue(engine, value, nodes, bytes, 0, maximumArray);
    }

    template <typename T, typename Decoder> class TypedSink final : public ScriptResultSink {
    public:
        TypedSink(std::shared_ptr<QPromise<T>> promise, Decoder decoder)
            : m_promise(std::move(promise))
            , m_decoder(std::move(decoder))
        {
        }
        void prepare(const QJSValue& value) override
        {
            m_result.emplace(m_decoder(value));
        }
        void complete() override
        {
            m_promise->addResult(std::move(*m_result));
            m_promise->finish();
        }
        void reject(const char *code, const char *networkCause, const ReplyNote& note) override
        {
            if (!networkCause && note.retryAfterMs <= 0 && !note.webPage)
                return fail(m_promise, code);
            m_promise->setException(networkCause
                    ? std::make_exception_ptr(LoginNetworkError(networkCause))
                    : std::make_exception_ptr(ProviderFailure(code, note.retryAfterMs, note.webPage)));
            m_promise->finish();
        }

    private:
        std::shared_ptr<QPromise<T>> m_promise;
        Decoder m_decoder;
        std::optional<T> m_result;
    };

    // Promise syntax is the baseline: no Node/browser globals are provided and
    // none are required. Source-level services outlive any one operation.
    constexpr auto kGlue = R"JS((function() {
        function promised(start) {
            return new Promise(function(resolve, reject) { start(resolve, reject); });
        }
        function sourceHost(bridge, device, capabilities) {
            return Object.freeze({
                device: device,
                capabilities: capabilities,
                isLogEnabled: function(level) { return bridge.isLogEnabled(level); },
                log: function(level, message, fields) {
                    if (bridge.isLogEnabled(level))
                        bridge.log(level, typeof message === 'function' ? message() : message, fields);
                },
                http: function(url, options) {
                    return promised(function(ok, no) { bridge.http(String(url), options || {}, ok, no); });
                },
                delay: function(ms) {
                    return promised(function(ok, no) { bridge.delay(ms | 0, ok, no); });
                },
                emit: function(type, payload) { bridge.emitEvent(String(type), payload); },
                socket: function(url, options) {
                    const socket = {onopen: null, onmessage: null, onclose: null};
                    const id = bridge.socket(String(url), (options && options.headers) || {},
                        function() { if (socket.onopen) socket.onopen(); },
                        function(text) { if (socket.onmessage) socket.onmessage(text); },
                        function(code) { if (socket.onclose) socket.onclose(code); });
                    if (!id)
                        throw new Error('socket_denied');
                    socket.send = function(text) { bridge.socketSend(id, String(text)); };
                    socket.close = function() { bridge.socketClose(id); };
                    return socket;
                }
            });
        }
        return {
            create: function(module, configuration, bridge, device, capabilities) {
                return module.createSource(configuration, sourceHost(bridge, device, capabilities));
            },
            call: function(source, method, args, operation, bridge, device, capabilities) {
                // A retained host can outlive its QObject. Let a caller handle the
                // rejection, but stop a poll that retries on every rejection.
                let ended;
                let lateCalls = 0;
                operation.ended.connect(function(reason) { ended = reason; });
                function request(start) {
                    if (!ended) return promised(start);
                    if (++lateCalls <= 4) return Promise.reject(ended);
                    return new Promise(function() {});
                }
                const host = Object.freeze({
                    device: device,
                    capabilities: capabilities,
                    isLogEnabled: function(level) { return bridge.isLogEnabled(level); },
                    log: function(level, message, fields) {
                        if (bridge.isLogEnabled(level))
                            bridge.log(level, typeof message === 'function' ? message() : message, fields);
                    },
                    http: function(url, options) {
                        return request(function(ok, no) { operation.http(String(url), options || {}, ok, no); });
                    },
                    speedTest: function(options) {
                        return request(function(ok, no) {
                            if (!options || typeof options.url !== 'string')
                                return no(new Error('request_denied'));
                            operation.speedTest(options, ok, no);
                        });
                    },
                    delay: function(ms) {
                        return request(function(ok, no) {
                            if (!Number.isInteger(ms) || ms < 0 || ms > 10000)
                                return no(new Error('timer_limit'));
                            operation.delay(ms, ok, no);
                        });
                    },
                    discover: function(options) {
                        options = options || {};
                        return request(function(ok, no) {
                            operation.discover(options.port | 0, String(options.message || ''),
                                options.timeout === undefined ? 1500 : options.timeout | 0, ok, no);
                        });
                    },
                    probeLocalHttp: function(options) {
                        return request(function(ok, no) { operation.probeLocalHttp(options || {}, ok, no); });
                    },
                    emit: function(type, payload) { bridge.emitEvent(String(type), payload); }
                });
                try {
                    Promise.resolve(source[method](args, host)).then(
                        function(value) { if (!ended) operation.resolve(value); },
                        function(error) { if (!ended) operation.reject(error); });
                } catch (error) { operation.reject(error); }
            }
        };
    })())JS";
} // namespace

class ScriptWorker final : public QObject {
public:
    using EventSink = std::function<void(const QString&, quint64, const QString&, const QVariantMap&)>;

    ScriptWorker(QString entryPoint, QString providerId, QVariantMap device, ScriptRuntime::NetworkHooks hooks,
        EventSink events, std::function<void()> interrupted)
        : m_entryPoint(std::move(entryPoint))
        , m_providerId(std::move(providerId))
        , m_device(std::move(device))
        , m_hooks(std::move(hooks))
        , m_events(std::move(events))
        , m_interrupted(std::move(interrupted))
    {
    }

    void add(const QString& id, const QVariantMap& configuration, const QList<QUrl>& origins,
        const QVariantMap& capabilities, bool loginDraft, std::shared_ptr<std::atomic_bool> activationApproval,
        std::shared_ptr<ScriptAccess::Connection> connection, quint64 generation,
        const std::shared_ptr<QPromise<QVariantMap>>& promise)
    {
        if (!m_engine) {
            // Runs from a queued call: an exception here would escape the
            // worker's event loop and terminate the app. Thread creation for
            // the watchdog is the realistic failure; nothing half-built stays.
            try {
                initialize();
            } catch (...) {
                release();
                return fail(promise, "module_unavailable");
            }
        }
        if (m_engine->isInterrupted() || m_module.isError()
            || !m_module.property(QStringLiteral("createSource")).isCallable())
            return fail(promise, "module_unavailable");
        if (id.isEmpty() || m_sources.contains(id) || m_sources.size() >= 32)
            return fail(promise, "source_conflict_or_limit");
        QJSValue jsConfiguration;
        try {
            jsConfiguration = scriptValue(m_engine.get(), configuration);
        } catch (const std::exception& error) {
            return fail(promise, error.what());
        }
        ScriptAccess access { m_engine.get(), m_network.get(), origins, m_hooks.socket };
        access.watchdog = m_watchdog.get();
        access.capabilities = capabilities;
        access.loginDraft = loginDraft;
        access.activationApproval = std::move(activationApproval);
        access.connection = std::move(connection);
        if (loginDraft && capabilities.value(QStringLiteral("lanProbe")).toBool()) {
            access.lanSession = std::make_shared<LanProbeSession>();
            access.lanSession->targets = m_hooks.lanTargets;
        }
        auto *host = new ScriptSourceHost(
            access,
            [events = m_events, id, generation](
                const QString& type, const QVariantMap& payload) { events(id, generation, type, payload); },
            m_providerId, id, configuration, this);
        QJSEngine::setObjectOwnership(host, QJSEngine::CppOwnership);
        const QJSValue bridge = m_engine->newQObject(host);
        m_watchdog->arm(m_providerId + QStringLiteral(":createSource"));
        const QJSValue jsCapabilities = m_engine->toScriptValue(capabilities);
        m_engine->globalObject()
            .property(QStringLiteral("Object"))
            .property(QStringLiteral("freeze"))
            .call({ jsCapabilities });
        const QJSValue object = m_glue.property(QStringLiteral("create"))
                                    .call({ m_module, jsConfiguration, bridge, m_jsDevice, jsCapabilities });
        if (object.isError() || !object.isObject() || m_engine->isInterrupted()) {
            delete host;
            checkInterrupted();
            return fail(promise, "source_initialization_failed");
        }
        m_sources.insert(id, { object, bridge, jsCapabilities, host, {}, generation });
        const QString pastPlays = QStringLiteral("pastPlays");
        promise->addResult(QVariantMap { { QStringLiteral("sourceId"), id },
            { pastPlays, object.hasOwnProperty(pastPlays) && object.property(pastPlays).isCallable() } });
        promise->finish();
    }

    void grantOrigins(const QString& id, quint64 generation, const QList<QUrl>& origins,
        const std::shared_ptr<std::atomic_bool>& approval, const std::shared_ptr<QPromise<bool>>& promise)
    {
        const auto source = m_sources.find(id);
        if (source == m_sources.end() || source->generation != generation)
            return fail(promise, "source_unavailable");
        auto *access = source->host->access();
        if (!access->loginDraft && !access->capabilities.value(QStringLiteral("originGrants")).toBool())
            return fail(promise, "unsupported_capability");
        QList<QUrl> normalized;
        for (QUrl origin : origins) {
            // A media-host grant for a registrable domain and its servers.
            if (!grantedDomain(origin).isEmpty()) {
                if (!access->origins.contains(origin) && !normalized.contains(origin))
                    normalized.append(origin);
                continue;
            }
            if (!origin.isValid() || origin.host().isEmpty() || origin.host().contains(QLatin1Char('*'))
                || origin.authority().contains(QLatin1Char('@')) || origin.hasQuery() || origin.hasFragment()
                || (origin.path() != QString() && origin.path() != QStringLiteral("/"))
                || (origin.scheme() != QStringLiteral("http") && origin.scheme() != QStringLiteral("https"))
                || origin.port(80) < 1)
                return fail(promise, "origin_denied");
            origin.setPath({});
            if (origin.port() == (origin.scheme() == QStringLiteral("https") ? 443 : 80))
                origin.setPort(-1);
            if (!access->origins.contains(origin) && !normalized.contains(origin))
                normalized.append(origin);
        }
        for (auto it = access->stagedOrigins.begin(); it != access->stagedOrigins.end();) {
            if (it->approval->load()) {
                for (const auto& origin : std::as_const(it->origins)) {
                    if (!access->origins.contains(origin))
                        access->origins.append(origin);
                }
                it = access->stagedOrigins.erase(it);
            } else if (it->approval.use_count() == 1) {
                it = access->stagedOrigins.erase(it);
            } else {
                ++it;
            }
        }
        if (approval)
            access->stagedOrigins.append({ std::move(normalized), approval });
        else
            access->origins.append(normalized);
        promise->addResult(true);
        promise->finish();
    }

    void allowLanDiscovery(const QString& id, quint64 generation, const std::shared_ptr<QPromise<bool>>& promise)
    {
        const auto source = m_sources.find(id);
        if (source == m_sources.end() || source->generation != generation)
            return fail(promise, "source_unavailable");
        auto *access = source->host->access();
        if (!access->loginDraft || !access->capabilities.value(QStringLiteral("lanProbe")).toBool())
            return fail(promise, "unsupported_capability");
        access->lanConsent = true;
        promise->addResult(true);
        promise->finish();
    }

    void cancelLanDiscovery(const QString& id, quint64 generation)
    {
        const auto source = m_sources.find(id);
        if (source == m_sources.end() || source->generation != generation)
            return;
        auto *access = source->host->access();
        access->lanConsent = false;
        auto& session = access->lanSession;
        if (!session)
            return;
        if (session->active)
            session->active->cancel();
        session->cursor.clear();
        session->snapshot.clear();
    }

    // A burst, such as Home asking for every row at once, waits its turn
    // rather than failing: past the running limits an operation queues, and
    // each freed slot goes to the next waiting scope in turn, so a search is
    // not stuck behind a dozen row requests, nor one account behind another.
    void call(const QString& id, const QString& method, const QVariantMap& args, const QString& scope,
        const std::shared_ptr<ScriptResultSink>& sink, std::shared_ptr<void> inFlightGuard)
    {
        const auto source = m_sources.find(id);
        if (!m_engine || m_engine->isInterrupted() || source == m_sources.end())
            return sink->reject("source_unavailable");
        if (method == kReport && scope == LastStopScope && source->reserved > 0) {
            --source->reserved;
            start(id, *source, { method, args, scope, sink, std::move(inFlightGuard) });
            proceed(id);
            return;
        }
        if (source->leaving)
            return sink->reject("source_unavailable");
        if (source->waitingCount >= kWaitingOperations)
            return sink->reject("operation_limit");
        auto& queue = source->waiting[scope];
        if (queue.empty())
            source->waitingScopes.append(scope);
        queue.push_back({ method, args, scope, sink, std::move(inFlightGuard) });
        ++source->waitingCount;
        if (!m_waitingSources.contains(id))
            m_waitingSources.append(id);
        startWaiting();
    }

    void cancelScope(const QString& id, const QString& scope)
    {
        const auto source = m_sources.find(id);
        if (scope.isEmpty() || source == m_sources.end())
            return;
        for (ScriptOperation *operation : std::as_const(source->operations)) {
            if (operation->scope() == scope)
                operation->cancel("action_cancelled");
        }
        const auto queue = source->waiting.find(scope);
        if (queue == source->waiting.end())
            return;
        const std::deque<Waiting> cancelled = std::move(queue.value());
        source->waiting.erase(queue);
        source->waitingScopes.removeOne(scope);
        source->waitingCount -= qsizetype(cancelled.size());
        if (source->waitingCount == 0)
            m_waitingSources.removeOne(id);
        for (const Waiting& waiting : cancelled)
            waiting.sink->reject("action_cancelled");
    }

    void reserveStop(const QString& id)
    {
        if (auto source = m_sources.find(id); source != m_sources.end() && !source->leaving)
            ++source->reserved;
    }

    // Its server still gets the reports handed over before, then the sign-out.
    // Each has a bounded time, and nothing else of the source goes on.
    void remove(const QString& id, bool signOut)
    {
        const auto source = m_sources.find(id);
        if (source == m_sources.end() || source->leaving)
            return;
        source->leaving = true;
        source->signOut = signOut;
        source->host->quiet();
        for (auto& queue : source->waiting) {
            std::erase_if(queue, [&](const Waiting& operation) {
                if (operation.method != kReport && !placeRead(operation))
                    return false;
                source->held.push_back(operation);
                return true;
            });
        }
        rejectWaiting(*source, "source_removed");
        m_waitingSources.removeOne(id);
        for (ScriptOperation *operation : std::as_const(source->operations)) {
            if (!source->reports.contains(operation))
                operation->cancel("source_removed");
        }
        source->limit = new QTimer(source->host);
        source->limit->setSingleShot(true);
        // Leave time for the close even if the server never answers the read.
        if (source->reserved)
            QTimer::singleShot(kLeavingMs - 500, source->host, [this, id] { cancelScope(id, PlaybackPlaceScope); });
        connect(source->limit, &QTimer::timeout, this, [this, id] {
            auto& leaving = m_sources[id];
            leaving.reserved = 0;
            cancelAll(leaving);
            proceed(id);
        });
        source->limit->start(kLeavingMs);
        proceed(id);
    }

    void shutdown()
    {
        for (const QString& id : m_sources.keys())
            drop(id);
        // Bridges hold JS callbacks: destroy them before the engine.
        qDeleteAll(findChildren<ScriptOperation *>(QString(), Qt::FindDirectChildrenOnly));
        release();
    }

private:
    static constexpr qsizetype kSourceOperations = 8;
    static constexpr int kRuntimeOperations = 32;
    static constexpr qsizetype kWaitingOperations = 64;
    static constexpr int kLeavingMs = 3000;
    static constexpr QLatin1StringView kReport { "report" };

    struct NoAnswer final : ScriptResultSink {
        void prepare(const QJSValue&) override { }
        void complete() override { }
        void reject(const char *, const char *, const ReplyNote&) override { }
    };

    struct Waiting {
        QString method;
        QVariantMap args;
        QString scope;
        std::shared_ptr<ScriptResultSink> sink;
        std::shared_ptr<void> inFlightGuard;
    };

    static bool placeRead(const Waiting& operation)
    {
        return operation.method == QStringLiteral("items") && operation.scope == PlaybackPlaceScope;
    }

    struct Source {
        QJSValue object;
        QJSValue bridge;
        QJSValue capabilities;
        ScriptSourceHost *host = nullptr;
        QSet<ScriptOperation *> operations;
        quint64 generation = 0;
        // Operations waiting for a slot, by scope; scopes take turns.
        QHash<QString, std::deque<Waiting>> waiting;
        QStringList waitingScopes;
        qsizetype waitingCount = 0;
        // Running reports by item, and stops that follow one of them.
        QHash<ScriptOperation *, QString> reports;
        std::deque<Waiting> held;
        int reserved = 0;
        bool leaving = false;
        bool signOut = false;
        QTimer *limit = nullptr;
    };

    static void cancelAll(Source& source)
    {
        for (const Waiting& stop : std::exchange(source.held, {}))
            stop.sink->reject("source_removed");
        for (ScriptOperation *operation : std::as_const(source.operations))
            operation->cancel("source_removed");
    }

    void drop(const QString& id)
    {
        Source source = m_sources.take(id);
        cancelAll(source);
        rejectWaiting(source, "source_removed");
        m_waitingSources.removeOne(id);
        delete source.host;
    }

    // A server can give the same token out again. Ending it would end the new sign-in.
    bool signedInAgain(const Source& source) const
    {
        const QStringList& secrets = source.host->access()->logSecrets;
        return !secrets.isEmpty() && std::ranges::any_of(m_sources, [&](const Source& other) {
            const QStringList& kept = other.host->access()->logSecrets;
            return !other.leaving
                && std::ranges::all_of(secrets, [&](const QString& secret) { return kept.contains(secret); });
        });
    }

    // After a report has ended, or as the source leaves.
    void proceed(const QString& id)
    {
        const auto source = m_sources.find(id);
        if (source == m_sources.end())
            return;
        if (m_engine->isInterrupted())
            return drop(id);
        for (Waiting& report : std::exchange(source->held, {}))
            start(id, *source, std::move(report));
        if (!source->leaving || source->reserved || !source->reports.isEmpty())
            return;
        if (std::exchange(source->signOut, false) && !signedInAgain(*source)) {
            source->limit->start();
            start(id, *source, { QStringLiteral("signOut"), {}, {}, std::make_shared<NoAnswer>(), {} });
        }
        if (source->reports.isEmpty())
            drop(id);
    }

    // Starts waiting operations while there are slots, one per source and
    // scope in turn.
    void startWaiting()
    {
        while (m_activeOperations < kRuntimeOperations && m_engine && !m_engine->isInterrupted()) {
            const auto ready
                = std::find_if(m_waitingSources.cbegin(), m_waitingSources.cend(), [this](const QString& id) {
                      const auto source = m_sources.constFind(id);
                      return source != m_sources.cend() && source->operations.size() < kSourceOperations;
                  });
            if (ready == m_waitingSources.cend())
                return;
            const QString id = *ready;
            m_waitingSources.erase(ready);
            const auto source = m_sources.find(id);
            if (source == m_sources.end())
                continue;
            const QString scope = source->waitingScopes.takeFirst();
            auto& queue = source->waiting[scope];
            Waiting next = std::move(queue.front());
            queue.pop_front();
            --source->waitingCount;
            if (queue.empty())
                source->waiting.remove(scope);
            else
                source->waitingScopes.append(scope);
            if (source->waitingCount > 0)
                m_waitingSources.append(id);
            start(id, *source, std::move(next));
        }
    }

    void scheduleWaiting()
    {
        if (m_waitingSources.isEmpty() || m_startScheduled)
            return;
        m_startScheduled = true;
        QMetaObject::invokeMethod(
            this,
            [this] {
                m_startScheduled = false;
                startWaiting();
            },
            Qt::QueuedConnection);
    }

    static void rejectWaiting(Source& source, const char *code)
    {
        const QHash<QString, std::deque<Waiting>> waiting = std::exchange(source.waiting, {});
        source.waitingScopes.clear();
        source.waitingCount = 0;
        for (const std::deque<Waiting>& queue : waiting) {
            for (const Waiting& operation : queue)
                operation.sink->reject(code);
        }
    }

    void start(const QString& id, Source& source, Waiting operation)
    {
        const QString& method = operation.method;
        const auto& sink = operation.sink;
        const bool finishing = (source.leaving && method == QStringLiteral("signOut")) || placeRead(operation);
        const auto approval = source.host->access()->activationApproval;
        if (approval && !approval->load() && method != QStringLiteral("describe")
            && method != QStringLiteral("activate") && method != kReport && !finishing)
            return sink->reject("account_locked");
        if (method.startsWith(QLatin1Char('_')) || !source.object.hasOwnProperty(method)
            || !source.object.property(method).isCallable())
            return sink->reject("unsupported_operation");
        const QString item = operation.args.value(QStringLiteral("itemId")).toString();
        if (method == kReport && operation.args.value(QStringLiteral("event")) == QStringLiteral("stop")
            && std::ranges::find(source.reports, item) != source.reports.end())
            return source.held.push_back(std::move(operation));
        QJSValue jsArguments;
        try {
            jsArguments
                = scriptValue(m_engine.get(), operation.args, method == QStringLiteral("dataWrite") ? 32768 : 10000);
        } catch (const std::exception& error) {
            return sink->reject(error.what());
        }
        auto *running = new ScriptOperation(source.host->access(), sink, operation.scope, this, method, finishing);
        source.operations.insert(running);
        if (method == kReport || source.leaving || placeRead(operation))
            source.reports.insert(running, item);
        ++m_activeOperations;
        connect(running, &QObject::destroyed, this,
            [this, id, running, inFlightGuard = std::move(operation.inFlightGuard)] {
                --m_activeOperations;
                if (const auto found = m_sources.find(id); found != m_sources.end()) {
                    found->operations.remove(running);
                    if (found->reports.remove(running))
                        QMetaObject::invokeMethod(this, [this, id] { proceed(id); }, Qt::QueuedConnection);
                }
                scheduleWaiting();
            });
        QJSEngine::setObjectOwnership(running, QJSEngine::CppOwnership);
        m_watchdog->arm(m_providerId + QLatin1Char(':') + method);
        m_glue.property(QStringLiteral("call"))
            .call({ source.object, QJSValue(method), jsArguments, m_engine->newQObject(running), source.bridge,
                m_jsDevice, source.capabilities });
        checkInterrupted();
    }

    void release()
    {
        m_glue = {};
        m_module = {};
        m_jsDevice = {};
        m_watchdog.reset();
        m_network.reset();
        m_engine.reset();
    }

    void initialize()
    {
        // A provider's first socket or HTTPS request builds Qt's process-wide
        // TLS state on this thread: the backend and, on macOS, Windows and
        // Android, every system root certificate. On a slow CPU that alone
        // can outlast a script's budget and turn the module off, so build it
        // before the watchdog exists to bill it.
        QSslConfiguration::defaultConfiguration();
        m_engine = std::make_unique<QJSEngine>();
        removeWeakCollections(m_engine.get());
        disableGenerators(m_engine.get());
        m_watchdog = std::make_unique<ScriptWatchdog>(m_engine.get());
        m_network = std::make_unique<QNetworkAccessManager>();
        Http::ConnectionCaches::instance().watch(m_network.get());
        if (m_hooks.network)
            m_hooks.network(m_network.get());
        // Queued calls, network replies and Promise continuations are posted
        // events, which run between waking and announcing sleep. The Unix
        // dispatcher runs timers and socket notifiers after that announcement:
        // a timer only settles a Promise, and socket callbacks arm themselves.
        auto *dispatcher = QAbstractEventDispatcher::instance();
        connect(dispatcher, &QAbstractEventDispatcher::awake, this,
            [this, label = m_providerId + QStringLiteral(":event")] {
                if (m_watchdog)
                    m_watchdog->arm(label);
            });
        connect(dispatcher, &QAbstractEventDispatcher::aboutToBlock, this, [this] {
            if (m_watchdog) {
                m_watchdog->disarm();
                checkInterrupted();
            }
        });
        m_watchdog->arm(m_providerId + QStringLiteral(":import"));
        const QUrl entry(m_entryPoint);
        // importModule takes a file name: qrc:/x is :/x and file URLs are paths.
        const QString file = entry.scheme() == QStringLiteral("qrc") ? QLatin1Char(':') + entry.path()
            : entry.isLocalFile()                                    ? entry.toLocalFile()
                                                                     : m_entryPoint;
        m_module = m_engine->importModule(file);
        m_glue = m_engine->evaluate(QString::fromLatin1(kGlue));
        m_jsDevice = m_engine->toScriptValue(m_device);
        m_engine->globalObject()
            .property(QStringLiteral("Object"))
            .property(QStringLiteral("freeze"))
            .call({ m_jsDevice });
    }

    void checkInterrupted()
    {
        if (!m_engine || !m_engine->isInterrupted() || m_reportedInterrupt)
            return;
        m_reportedInterrupt = true;
        for (auto& source : m_sources) {
            for (ScriptOperation *operation : std::as_const(source.operations))
                operation->cancel("script_interrupted");
            rejectWaiting(source, "script_interrupted");
        }
        m_waitingSources.clear();
        m_interrupted();
    }

    QString m_entryPoint;
    QString m_providerId;
    QVariantMap m_device;
    ScriptRuntime::NetworkHooks m_hooks;
    EventSink m_events;
    std::function<void()> m_interrupted;
    std::unique_ptr<QJSEngine> m_engine;
    std::unique_ptr<ScriptWatchdog> m_watchdog;
    std::unique_ptr<QNetworkAccessManager> m_network;
    QJSValue m_module;
    QJSValue m_glue;
    QJSValue m_jsDevice;
    QHash<QString, Source> m_sources;
    int m_activeOperations = 0;
    QStringList m_waitingSources; // accounts with waiting operations, in turn
    bool m_startScheduled = false;
    bool m_reportedInterrupt = false;
};

struct ScriptRuntime::Private {
    static constexpr int kMailboxCalls = 1024;
    QThread thread;
    ScriptWorker *worker = nullptr;
    std::atomic<int> queued = 0;
    std::shared_ptr<std::atomic<int>> inFlight = std::make_shared<std::atomic<int>>(0);
    QHash<QString, quint64> sourceGenerations;
    QHash<QString, std::shared_ptr<std::atomic_bool>> approvals;
    QHash<QString, std::shared_ptr<ScriptAccess::Connection>> connections;
    quint64 nextGeneration = 0;

    template <typename T, typename Decoder>
    QCoro::Task<T> submit(QString sourceId, QString method, QVariantMap arguments, QString scope, Decoder decoder)
    {
        auto promise = std::make_shared<QPromise<T>>();
        promise->start();
        auto future = promise->future();
        // Check before posting. A busy worker can receive this read only
        // after the account has left and its approval has been revoked.
        if (scope == PlaybackPlaceScope) {
            const auto approval = approvals.value(sourceId);
            if (method != QStringLiteral("items")
                || !std::is_same_v<T, ProviderMediaPage> || (approval && !approval->load())) {
                fail(promise, "account_locked");
                return awaitResult(std::move(future));
            }
        }
        // Calls posted while the worker is busy wait here unread. This bound
        // is only against a runaway flood: the worker's own limits (eight
        // running and 64 waiting per account) decide what a burst may queue,
        // so a Home load that asks for every library at once must fit.
        if (queued.fetch_add(1) >= kMailboxCalls) {
            --queued;
            fail(promise, "queue_limit");
            return awaitResult(std::move(future));
        }
        inFlight->fetch_add(1, std::memory_order_relaxed);
        std::shared_ptr<void> inFlightGuard(
            inFlight.get(), [counter = inFlight](void *) { counter->fetch_sub(1, std::memory_order_relaxed); });
        auto sink = std::make_shared<TypedSink<T, Decoder>>(promise, std::move(decoder));
        QMetaObject::invokeMethod(
            worker,
            [this, sourceId = std::move(sourceId), method = std::move(method), arguments = std::move(arguments),
                scope = std::move(scope), sink, inFlightGuard = std::move(inFlightGuard)]() mutable {
                --queued;
                worker->call(sourceId, method, arguments, scope, sink, std::move(inFlightGuard));
            },
            Qt::QueuedConnection);
        return awaitResult(std::move(future));
    }
};

ScriptRuntime::ScriptRuntime(
    QString entryPoint, QVariantMap device, NetworkHooks hooks, QObject *parent, QString providerId)
    : QObject(parent)
    , d(std::make_unique<Private>())
{
    d->worker = new ScriptWorker(
        std::move(entryPoint), std::move(providerId), std::move(device), std::move(hooks),
        [this](const QString& sourceId, quint64 generation, const QString& type, const QVariantMap& payload) {
            QMetaObject::invokeMethod(
                this,
                [this, sourceId, generation, type, payload] {
                    if (d->sourceGenerations.value(sourceId) == generation)
                        emit event(sourceId, type, payload);
                },
                Qt::QueuedConnection);
        },
        [this] { QMetaObject::invokeMethod(this, [this] { emit interrupted(); }, Qt::QueuedConnection); });
    d->worker->moveToThread(&d->thread);
    connect(&d->thread, &QThread::finished, d->worker, &QObject::deleteLater);
    d->thread.setObjectName(QStringLiteral("provider-js"));
    d->thread.start();
}

ScriptRuntime::~ScriptRuntime()
{
    QMetaObject::invokeMethod(d->worker, [worker = d->worker] { worker->shutdown(); }, Qt::BlockingQueuedConnection);
    d->thread.quit();
    d->thread.wait();
}

QCoro::Task<QVariantMap> ScriptRuntime::addSource(QString sourceId, QVariantMap configuration, QList<QUrl> origins,
    QVariantMap capabilities, bool loginDraft, std::shared_ptr<std::atomic_bool> activationApproval)
{
    auto promise = std::make_shared<QPromise<QVariantMap>>();
    promise->start();
    auto future = promise->future();
    auto source = d->sourceGenerations.find(sourceId);
    if (source == d->sourceGenerations.end())
        source = d->sourceGenerations.insert(sourceId, ++d->nextGeneration);
    const quint64 generation = source.value();
    const auto connection = std::make_shared<ScriptAccess::Connection>();
    d->connections.insert(sourceId, connection);
    d->approvals.insert(sourceId, activationApproval);
    QMetaObject::invokeMethod(
        d->worker,
        [worker = d->worker, sourceId = std::move(sourceId), configuration = std::move(configuration),
            origins = std::move(origins), capabilities = std::move(capabilities), loginDraft,
            activationApproval = std::move(activationApproval), connection, generation, promise] {
            worker->add(sourceId, configuration, origins, capabilities, loginDraft, activationApproval, connection,
                generation, promise);
        },
        Qt::QueuedConnection);
    return awaitResult(std::move(future));
}

QCoro::Task<void> ScriptRuntime::grantOrigins(
    QString sourceId, QList<QUrl> origins, std::shared_ptr<std::atomic_bool> approval)
{
    auto promise = std::make_shared<QPromise<bool>>();
    promise->start();
    auto future = promise->future();
    const quint64 generation = d->sourceGenerations.value(sourceId);
    QMetaObject::invokeMethod(
        d->worker,
        [worker = d->worker, sourceId = std::move(sourceId), origins = std::move(origins),
            approval = std::move(approval), generation,
            promise] { worker->grantOrigins(sourceId, generation, origins, approval, promise); },
        Qt::QueuedConnection);
    co_await awaitResult(std::move(future));
}

QCoro::Task<void> ScriptRuntime::allowLanDiscovery(QString sourceId)
{
    auto promise = std::make_shared<QPromise<bool>>();
    promise->start();
    auto future = promise->future();
    const quint64 generation = d->sourceGenerations.value(sourceId);
    QMetaObject::invokeMethod(
        d->worker,
        [worker = d->worker, sourceId = std::move(sourceId), generation, promise] {
            worker->allowLanDiscovery(sourceId, generation, promise);
        },
        Qt::QueuedConnection);
    co_await awaitResult(std::move(future));
}

void ScriptRuntime::cancelLanDiscovery(QString sourceId)
{
    const quint64 generation = d->sourceGenerations.value(sourceId);
    QMetaObject::invokeMethod(
        d->worker,
        [worker = d->worker, sourceId = std::move(sourceId), generation] {
            worker->cancelLanDiscovery(sourceId, generation);
        },
        Qt::QueuedConnection);
}

QCoro::Task<QVariantMap> ScriptRuntime::call(QString sourceId, QString method, QVariantMap arguments, QString scope)
{
    const bool data = method == QStringLiteral("dataRead");
    const bool resolve = method == QStringLiteral("resolve");
    const bool strict = data || method == QStringLiteral("dataInfo") || method == QStringLiteral("dataWrite")
        || method == QStringLiteral("dataDelete") || method == QStringLiteral("preferencesRead")
        || method == QStringLiteral("preferencesWrite");
    return d->submit<QVariantMap>(std::move(sourceId), std::move(method), std::move(arguments), std::move(scope),
        [data, strict, resolve](const QJSValue& value) {
            if (strict
                && (!value.isObject() || value.isArray() || value.isNull() || value.isDate() || value.isRegExp()
                    || value.isError()))
                throw std::runtime_error("invalid_extension_result");
            QVariantMap result = ownScriptValue(value, 50000, 4 * 1024 * 1024, data).toMap();
            if (resolve)
                admitResolvedMedia(result);
            return result;
        });
}

QCoro::Task<ProviderMediaPage> ScriptRuntime::callMediaPage(
    QString sourceId, QString method, QVariantMap arguments, QString scope, int maximumItems)
{
    // Zero or less is a caller bug; the decoder rejects it.
    maximumItems = std::min(maximumItems, 1000);
    return d->submit<ProviderMediaPage>(std::move(sourceId), std::move(method), std::move(arguments), std::move(scope),
        [maximumItems](const QJSValue& value) { return Detail::readProviderMediaPage(value, maximumItems); });
}

QCoro::Task<MovieItem> ScriptRuntime::callItem(QString sourceId, QString method, QVariantMap arguments, QString scope)
{
    return d->submit<MovieItem>(std::move(sourceId), std::move(method), std::move(arguments), std::move(scope),
        [](const QJSValue& value) { return Detail::readProviderItem(value.property(QStringLiteral("item"))); });
}

QCoro::Task<std::vector<LiveProgramme>> ScriptRuntime::callGuide(
    QString sourceId, QString method, QVariantMap arguments, QString scope)
{
    return d->submit<std::vector<LiveProgramme>>(std::move(sourceId), std::move(method), std::move(arguments),
        std::move(scope), [](const QJSValue& value) { return Detail::readProviderGuide(value); });
}

void ScriptRuntime::cancelScope(const QString& sourceId, const QString& scope)
{
    QMetaObject::invokeMethod(
        d->worker, [worker = d->worker, sourceId, scope] { worker->cancelScope(sourceId, scope); },
        Qt::QueuedConnection);
}

void ScriptRuntime::reserveStop(const QString& sourceId)
{
    QMetaObject::invokeMethod(
        d->worker, [worker = d->worker, sourceId] { worker->reserveStop(sourceId); }, Qt::QueuedConnection);
}

void ScriptRuntime::removeSource(const QString& sourceId, bool signOut)
{
    d->sourceGenerations.remove(sourceId);
    d->connections.remove(sourceId);
    d->approvals.remove(sourceId);
    QMetaObject::invokeMethod(
        d->worker, [worker = d->worker, sourceId, signOut] { worker->remove(sourceId, signOut); },
        Qt::QueuedConnection);
}

int ScriptRuntime::inFlightOperations() const
{
    return d->inFlight->load(std::memory_order_relaxed);
}

qint64 ScriptRuntime::serverClockOffset(const QString& sourceId) const
{
    const auto connection = d->connections.value(sourceId);
    return connection ? connection->clockOffset.load() : 0;
}

bool ScriptRuntime::listening(const QString& sourceId) const
{
    const auto connection = d->connections.value(sourceId);
    return connection && connection->listening;
}

} // namespace Spool
