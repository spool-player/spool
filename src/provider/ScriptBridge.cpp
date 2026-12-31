#include "ScriptBridge.h"

#include "LanProbe.h"
#include "MediaDomain.h"
#include "ProviderLogging.h"
#include "SpeedTest.h"
#include "common/HttpRequest.h"
#include "media/MediaTypes.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QHttpHeaders>
#include <QJSValueIterator>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSslConfiguration>
#include <QUdpSocket>
#include <QWebSocket>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

#ifdef Q_OS_WIN
#include <windows.h>
#elif defined(Q_OS_DARWIN)
#include <mach/mach.h>
#include <pthread.h>
#else
#include <pthread.h>
#include <time.h>
#endif
namespace Spool {

Q_LOGGING_CATEGORY(providerMessages, "spool.provider", QtInfoMsg)
Q_LOGGING_CATEGORY(providerTrace, "spool.provider.trace", QtWarningMsg)
Q_LOGGING_CATEGORY(scriptBudget, "spool.provider.budget", QtWarningMsg)

bool providerLogEnabled(ProviderLogLevel level)
{
    switch (level) {
    case ProviderLogLevel::Trace:
        return providerTrace().isDebugEnabled();
    case ProviderLogLevel::Debug:
        return providerMessages().isDebugEnabled();
    case ProviderLogLevel::Info:
        return providerMessages().isInfoEnabled();
    case ProviderLogLevel::Warn:
        return providerMessages().isWarningEnabled();
    case ProviderLogLevel::Error:
        return providerMessages().isCriticalEnabled();
    }
    return false;
}

void writeProviderLog(ProviderLogLevel level, const QString& message)
{
    if (!providerLogEnabled(level))
        return;
    // This boundary also protects native provider diagnostics. Never honor
    // --unredacted-urls here, and never allow a provider to inject log lines.
    QString safe = sanitizedLogMessage(message, false).left(4096);
    for (QChar& character : safe) {
        if (character.unicode() < 0x20 || character == QChar(0x7f) || character == QChar(0x2028)
            || character == QChar(0x2029))
            character = QLatin1Char(' ');
    }
    switch (level) {
    case ProviderLogLevel::Trace:
        qCDebug(providerTrace).noquote() << "trace:" << safe;
        break;
    case ProviderLogLevel::Debug:
        qCDebug(providerMessages).noquote() << safe;
        break;
    case ProviderLogLevel::Info:
        qCInfo(providerMessages).noquote() << safe;
        break;
    case ProviderLogLevel::Warn:
        qCWarning(providerMessages).noquote() << safe;
        break;
    case ProviderLogLevel::Error:
        qCCritical(providerMessages).noquote() << safe;
        break;
    }
}
namespace {
    constexpr qsizetype kMaxResponseBytes = 8 * 1024 * 1024;
    constexpr qsizetype kMaxRequestBytes = 1024 * 1024;
    constexpr int kMaxConcurrentRequests = 4;
    constexpr qsizetype kMaxQueuedRequests = 64;
    constexpr int kMaxTimers = 16;
    constexpr int kMaxSockets = 4;
    constexpr int kMaxDiscoveryReplies = 64;

    std::optional<ProviderLogLevel> logLevel(const QString& level)
    {
        if (level == QLatin1String("trace"))
            return ProviderLogLevel::Trace;
        if (level == QLatin1String("debug"))
            return ProviderLogLevel::Debug;
        if (level == QLatin1String("info"))
            return ProviderLogLevel::Info;
        if (level == QLatin1String("warn"))
            return ProviderLogLevel::Warn;
        if (level == QLatin1String("error"))
            return ProviderLogLevel::Error;
        return {};
    }

    bool privateField(const QString& key)
    {
        const QString normalized = key.toLower().remove(QLatin1Char('_')).remove(QLatin1Char('-'));
        return normalized.contains(QLatin1String("name")) || normalized.contains(QLatin1String("title"))
            || normalized.contains(QLatin1String("url")) || normalized.contains(QLatin1String("address"))
            || normalized.contains(QLatin1String("path")) || normalized.contains(QLatin1String("header"))
            || normalized.contains(QLatin1String("body")) || normalized.contains(QLatin1String("response"))
            || normalized.contains(QLatin1String("hash")) || normalized.endsWith(QLatin1String("id"));
    }

    void collectLogSecrets(const QVariant& value, QStringList& secrets, bool sensitive = false)
    {
        if (value.metaType().id() == QMetaType::QVariantMap) {
            const auto map = value.toMap();
            for (auto it = map.cbegin(); it != map.cend(); ++it)
                collectLogSecrets(it.value(), secrets, sensitive || isDiagnosticCredentialKey(it.key()));
        } else if (value.metaType().id() == QMetaType::QVariantList) {
            for (const auto& child : value.toList())
                collectLogSecrets(child, secrets, sensitive);
        } else if (sensitive && value.metaType().id() == QMetaType::QString && !value.toString().isEmpty()) {
            const QString secret = value.toString();
            secrets.append(secret);
            const QString encoded = QString::fromLatin1(QUrl::toPercentEncoding(secret));
            if (encoded != secret)
                secrets.append(encoded);
        }
    }

    constexpr quint64 kCpuUnavailable = std::numeric_limits<quint64>::max();
    constexpr quint64 kScriptCpuBudgetNs = 500'000'000;
    // An operation's QTimer deadline fires on the worker's event loop, so a
    // script that keeps the worker this long has already missed every
    // deadline it could settle by, whether it spent CPU or sat blocked.
    constexpr std::chrono::milliseconds kOperationDeadline(15000);

    // The calling thread's CPU clock, readable from the watchdog thread.
    std::function<quint64()> currentThreadCpuClock()
    {
#ifdef Q_OS_WIN
        HANDLE handle = OpenThread(THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
        if (!handle)
            return {};
        std::shared_ptr<void> thread(handle, CloseHandle);
        return [thread] {
            FILETIME created {}, exited {}, kernel {}, user {};
            if (!GetThreadTimes(thread.get(), &created, &exited, &kernel, &user))
                return kCpuUnavailable;
            const auto ticks
                = [](const FILETIME& value) { return (quint64(value.dwHighDateTime) << 32) | value.dwLowDateTime; };
            return (ticks(kernel) + ticks(user)) * 100; // FILETIME counts 100 ns ticks.
        };
#elif defined(Q_OS_DARWIN)
        const mach_port_t thread = pthread_mach_thread_np(pthread_self());
        if (thread == MACH_PORT_NULL)
            return {};
        return [thread] {
            thread_basic_info_data_t info {};
            mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
            if (thread_info(thread, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS)
                return kCpuUnavailable;
            return (quint64(info.user_time.seconds) + quint64(info.system_time.seconds)) * 1'000'000'000
                + (quint64(info.user_time.microseconds) + quint64(info.system_time.microseconds)) * 1'000;
        };
#else
        clockid_t clock {};
        if (pthread_getcpuclockid(pthread_self(), &clock) != 0)
            return {};
        return [clock] {
            timespec now {};
            if (clock_gettime(clock, &now) != 0)
                return kCpuUnavailable;
            return quint64(now.tv_sec) * 1'000'000'000 + quint64(now.tv_nsec);
        };
#endif
    }

    // Qt hands a QVariantList to script as a sequence wrapper, not an Array,
    // and a provider that passes it back unchanged returns an object keyed
    // "0", "1"... Results promised as arrays are built as plain values.
    QJSValue plainScriptValue(QJSEngine *engine, const QVariant& value)
    {
        if (value.metaType().id() == QMetaType::QVariantList) {
            const QVariantList list = value.toList();
            QJSValue array = engine->newArray(static_cast<uint>(list.size()));
            for (qsizetype index = 0; index < list.size(); ++index)
                array.setProperty(static_cast<quint32>(index), plainScriptValue(engine, list.at(index)));
            return array;
        }
        if (value.metaType().id() == QMetaType::QVariantMap) {
            const QVariantMap map = value.toMap();
            QJSValue object = engine->newObject();
            for (auto it = map.cbegin(); it != map.cend(); ++it)
                object.setProperty(it.key(), plainScriptValue(engine, it.value()));
            return object;
        }
        return engine->toScriptValue(value);
    }

    void rejectWith(QJSEngine *engine, QJSValue& reject, const char *code)
    {
        reject.call({ engine->toScriptValue(QString::fromLatin1(code)) });
    }

    int defaultPort(const QUrl& url)
    {
        const QString scheme = url.scheme();
        return url.port(scheme == QStringLiteral("https") || scheme == QStringLiteral("wss") ? 443 : 80);
    }

    bool secure(const QString& scheme)
    {
        return scheme == QStringLiteral("https") || scheme == QStringLiteral("wss");
    }
} // namespace

ScriptWatchdog::ScriptWatchdog(QJSEngine *engine)
    : m_engine(engine)
    , m_workerCpuTime(currentThreadCpuClock())
    , m_thread([this] { run(); })
{
}

ScriptWatchdog::~ScriptWatchdog()
{
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
        m_engine->setInterrupted(true);
    }
    m_changed.notify_one();
    m_thread.join();
}

// Spans of 1 ms or more, for finding which work spends a module's budget:
// QT_LOGGING_RULES=spool.provider.budget.debug=true.
void ScriptWatchdog::logSpan(quint64 cpuNow)
{
    if (!m_armed || !scriptBudget().isDebugEnabled())
        return;
    const quint64 spent = cpuNow != kCpuUnavailable && cpuNow > m_cpuStarted ? cpuNow - m_cpuStarted : 0;
    if (spent >= 1'000'000)
        qCDebug(scriptBudget).noquote() << "span" << m_label << "cpu_us=" << spent / 1000 << "wall_ms="
                                        << std::chrono::duration_cast<std::chrono::milliseconds>(
                                               std::chrono::steady_clock::now() - m_armedAt)
                                               .count();
}

void ScriptWatchdog::arm(QString label)
{
    std::lock_guard lock(m_mutex);
    start(std::move(label));
}

void ScriptWatchdog::enter(QString label)
{
    std::lock_guard lock(m_mutex);
    if (!m_armed)
        start(std::move(label));
}

void ScriptWatchdog::start(QString label)
{
    const quint64 cpuNow = m_workerCpuTime ? m_workerCpuTime() : kCpuUnavailable;
    logSpan(cpuNow);
    m_label = std::move(label);
    m_cpuStarted = cpuNow;
    m_armed = m_cpuStarted != kCpuUnavailable;
    if (!m_armed)
        m_engine->setInterrupted(true);
    m_armedAt = std::chrono::steady_clock::now();
    m_deadline = m_armedAt + std::chrono::nanoseconds(kScriptCpuBudgetNs);
    m_changed.notify_one();
}

void ScriptWatchdog::disarm()
{
    std::lock_guard lock(m_mutex);
    if (m_armed && scriptBudget().isDebugEnabled())
        logSpan(m_workerCpuTime());
    m_armed = false;
    m_changed.notify_one();
}

void ScriptWatchdog::run()
{
    std::unique_lock lock(m_mutex);
    while (!m_stopping) {
        m_changed.wait(lock, [this] { return m_stopping || m_armed; });
        if (m_stopping)
            break;
        const auto deadline = m_deadline;
        if (m_changed.wait_until(
                lock, deadline, [this, deadline] { return m_stopping || !m_armed || m_deadline != deadline; }))
            continue;
        const quint64 cpuNow = m_workerCpuTime();
        const quint64 spent = cpuNow > m_cpuStarted ? cpuNow - m_cpuStarted : 0;
        const auto now = std::chrono::steady_clock::now();
        const auto ceiling = m_armedAt + kOperationDeadline;
        if (cpuNow != kCpuUnavailable && spent < kScriptCpuBudgetNs && now < ceiling) {
            // One thread cannot spend CPU faster than wall time, so the unspent
            // budget is also the earliest the script could exhaust it.
            const std::chrono::nanoseconds unspent(kScriptCpuBudgetNs - spent);
            m_deadline = std::min<std::chrono::steady_clock::time_point>(
                ceiling, now + std::max<std::chrono::nanoseconds>(unspent, std::chrono::milliseconds(10)));
            continue;
        }
        qCWarning(scriptBudget).noquote()
            << "interrupted" << m_label << "cpu_us=" << (cpuNow == kCpuUnavailable ? -1 : qint64(spent / 1000))
            << "wall_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(now - m_armedAt).count();
        m_engine->setInterrupted(true);
        m_armed = false;
    }
}

namespace {
    QVariant own(const QJSValue& value, int& nodes, qsizetype& bytes, int maximumNodes, qsizetype maximumBytes,
        int depth, bool jsonData)
    {
        if (++nodes > maximumNodes || depth > 20 || bytes > maximumBytes)
            throw std::runtime_error("result_limit");
        if (value.isNull())
            return QVariant::fromValue(nullptr);
        if (value.isUndefined())
            return {};
        if (value.isBool())
            return value.toBool();
        if (value.isNumber()) {
            const double number = value.toNumber();
            if (!std::isfinite(number) || (!jsonData && std::abs(number) > 9007199254740991.0))
                throw std::runtime_error("unsafe_number");
            return number;
        }
        if (value.isString()) {
            const QString text = value.toString();
            if ((bytes += text.size() * sizeof(QChar)) > maximumBytes)
                throw std::runtime_error("result_limit");
            return text;
        }
        if (value.isCallable() || value.isQObject() || !value.isObject()
            || (jsonData && (value.isDate() || value.isRegExp() || value.isError())))
            throw std::runtime_error("invalid_result");
        if (value.isArray()) {
            const quint32 length = value.property(QStringLiteral("length")).toUInt();
            if (length > (jsonData ? 32768u : 10000u))
                throw std::runtime_error("result_limit");
            QVariantList list;
            list.reserve(length);
            for (quint32 i = 0; i < length; ++i)
                list.append(own(value.property(i), nodes, bytes, maximumNodes, maximumBytes, depth + 1, jsonData));
            return list;
        }
        QVariantMap map;
        QJSValueIterator iterator(value);
        while (iterator.hasNext()) {
            iterator.next();
            bytes += iterator.name().size() * sizeof(QChar);
            // Omit undefined object properties, but still charge their traversal
            // against the node/byte limits. Null remains a present value.
            QVariant property = own(iterator.value(), nodes, bytes, maximumNodes, maximumBytes, depth + 1, jsonData);
            if (property.isValid())
                map.insert(iterator.name(), std::move(property));
        }
        return map;
    }
} // namespace

QVariant ownScriptValue(const QJSValue& value, int maximumNodes, qsizetype maximumBytes, bool jsonData)
{
    int nodes = 0;
    qsizetype bytes = 0;
    return own(value, nodes, bytes, maximumNodes, maximumBytes, 0, jsonData);
}

bool ScriptAccess::allows(const QUrl& url) const
{
    if (!url.isValid() || !url.userInfo().isEmpty() || url.host().isEmpty())
        return false;
    const QString scheme = url.scheme();
    if (scheme != QStringLiteral("https") && scheme != QStringLiteral("http") && scheme != QStringLiteral("wss")
        && scheme != QStringLiteral("ws"))
        return false;
    const auto matches = [this, &url](const QUrl& origin) {
        if (const QString domain = grantedDomain(origin); !domain.isEmpty())
            return domainCovers(domain, url);
        if (origin.toString() == QStringLiteral("*"))
            return !loginDraft || secure(url.scheme());
        return secure(origin.scheme()) == secure(url.scheme()) && origin.host() == url.host()
            && defaultPort(origin) == defaultPort(url);
    };
    if (std::any_of(origins.cbegin(), origins.cend(), matches))
        return true;
    return std::any_of(stagedOrigins.cbegin(), stagedOrigins.cend(), [&matches](const OriginGrant& grant) {
        return grant.approval->load() && std::any_of(grant.origins.cbegin(), grant.origins.cend(), matches);
    });
}

ScriptRequests::ScriptRequests(ScriptAccess *access, QObject *parent, Replay replay)
    : QObject(parent)
    , m_access(access)
    , m_replay(replay)
{
}

ScriptRequests::~ScriptRequests()
{
    release();
}

struct ScriptRequests::HttpCall {
    QNetworkRequest request;
    QByteArray method;
    QByteArray body;
    QList<QByteArray> responseHeaders;
    QJSValue resolve;
    QJSValue reject;
    QDeadlineTimer deadline { 10000 };
    int attempts = 0;
    bool replayable = false;
    qint64 headersAtMs = 0;
};

namespace {
    // Qt can reconnect an HTTP/1 connection that closes before its response.
    // Give mutations a non-rewindable upload device even for an empty body.
    class OneShotUpload final : public QIODevice {
    public:
        explicit OneShotUpload(QByteArray body)
            : m_body(std::move(body))
        {
            open(QIODevice::ReadOnly);
        }

        bool isSequential() const override
        {
            return true;
        }
        // Qt discards a size-zero device for GET and DELETE, removing
        // the reset veto. Report a sequential stream of unknown size. The
        // request itself carries the exact Content-Length, including zero.
        qint64 size() const override
        {
            return -1;
        }
        bool reset() override
        {
            return false;
        }
        qint64 bytesAvailable() const override
        {
            return m_body.size() - m_offset + QIODevice::bytesAvailable();
        }

    private:
        qint64 readData(char *data, qint64 maxBytes) override
        {
            const auto count = std::min<qint64>(maxBytes, m_body.size() - m_offset);
            if (count == 0)
                return -1;
            std::memcpy(data, m_body.constData() + m_offset, size_t(count));
            m_offset += count;
            return count;
        }
        qint64 writeData(const char *, qint64) override
        {
            return -1;
        }

        QByteArray m_body;
        qint64 m_offset = 0;
    };
}

void ScriptRequests::release(const char *code)
{
    // A destructor may already be tearing down the engine.
    if (code) {
        const QJSValue reason(QString::fromLatin1(code));
        for (auto& reject : m_replies)
            reject.call({ reason });
        for (auto& reject : m_httpRetries)
            reject.call({ reason });
        for (auto& reject : m_pending)
            reject.call({ reason });
        for (const auto& call : m_queuedHttp)
            call->reject.call({ reason });
    }
    m_speedTest = nullptr;
    for (QNetworkReply *reply : m_replies.keys()) {
        disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
    m_replies.clear();
    qDeleteAll(m_httpRetries.keys());
    m_httpRetries.clear();
    m_queuedHttp.clear();
    qDeleteAll(m_pending.keys());
    m_pending.clear();
}

void ScriptRequests::http(const QString& address, const QVariantMap& options, QJSValue resolve, QJSValue reject)
{
    QJSEngine *engine = m_access->engine;
    const QUrl url(address);
    if (!Http::validUrl(url) || !m_access->allows(url) || m_speedTest)
        return rejectWith(engine, reject, "request_denied");
    if (qsizetype(m_queuedHttp.size()) >= kMaxQueuedRequests)
        return rejectWith(engine, reject, "request_limit");
    const QByteArray method = options.value(QStringLiteral("method"), QStringLiteral("GET")).toString().toLatin1();
    if (method != "GET" && method != "POST" && method != "DELETE" && method != "PUT" && method != "PATCH"
        && method != "HEAD")
        return rejectWith(engine, reject, "method_denied");
    const QByteArray body = options.value(QStringLiteral("body")).toString().toUtf8();
    if (body.size() > kMaxRequestBytes)
        return rejectWith(engine, reject, "request_limit");
    QList<QByteArray> requestedHeaders;
    if (options.contains(QStringLiteral("responseHeaders"))) {
        if (!m_access->capabilities.value(QStringLiteral("httpMetadata")).toBool())
            return rejectWith(engine, reject, "unsupported_capability");
        const QVariant value = options.value(QStringLiteral("responseHeaders"));
        if (value.metaType().id() != QMetaType::QVariantList && value.metaType().id() != QMetaType::QStringList)
            return rejectWith(engine, reject, "header_denied");
        const QVariantList names = value.toList();
        if (names.size() > 16)
            return rejectWith(engine, reject, "header_denied");
        static const QRegularExpression token(QStringLiteral("\\A[!#$%&'*+.^_`|~0-9A-Za-z-]{1,256}\\z"));
        for (const QVariant& name : names) {
            if (name.metaType().id() != QMetaType::QString || !token.match(name.toString()).hasMatch())
                return rejectWith(engine, reject, "header_denied");
            const QByteArray normalized = name.toString().toLatin1().toLower();
            if (normalized == "set-cookie" || normalized == "set-cookie2")
                return rejectWith(engine, reject, "header_denied");
            if (!requestedHeaders.contains(normalized))
                requestedHeaders.append(normalized);
        }
    }
    QNetworkRequest request(url);
    Http::configure(request, 11000);
    const QVariantMap headers = options.value(QStringLiteral("headers")).toMap();
    for (auto it = headers.cbegin(); it != headers.cend(); ++it) {
        const QByteArray name = it.key().toLatin1().toLower();
        const QByteArray value = it.value().toString().toUtf8();
        if (!Http::validHeader(name, value) || name == "host" || name == "content-length"
            || name == "transfer-encoding")
            return rejectWith(engine, reject, "header_denied");
        request.setRawHeader(name, value);
    }
    const bool replayable = m_replay != Replay::Never && options.value(QStringLiteral("retry"), true).toBool()
        && body.isEmpty() && (method == "GET" || method == "HEAD");
    // Past the cap a request waits its turn rather than failing; its own
    // deadline starts when it is sent.
    m_queuedHttp.push_back(std::make_shared<HttpCall>(HttpCall { std::move(request), method, body,
        std::move(requestedHeaders), std::move(resolve), std::move(reject), QDeadlineTimer(10000), 0, replayable }));
    startQueuedHttp();
}

void ScriptRequests::startQueuedHttp()
{
    while (!m_queuedHttp.empty() && m_replies.size() + m_httpRetries.size() < kMaxConcurrentRequests) {
        const std::shared_ptr<HttpCall> call = std::move(m_queuedHttp.front());
        m_queuedHttp.pop_front();
        call->deadline = QDeadlineTimer(10000);
        sendHttp(call);
    }
}

void ScriptRequests::sendHttp(const std::shared_ptr<HttpCall>& call)
{
    const int remaining = int(call->deadline.remainingTime());
    if (remaining <= 0) {
        m_networkCause = "operation_timeout";
        return rejectWith(m_access->engine, call->reject, "network_error");
    }
    if (!m_access->allows(call->request.url()))
        return rejectWith(m_access->engine, call->reject, "request_denied");
    QNetworkReply *reply;
    if (call->replayable) {
        reply = m_access->network->sendCustomRequest(call->request, call->method);
    } else {
        QNetworkRequest request = call->request;
        request.setAttribute(QNetworkRequest::DoNotBufferUploadDataAttribute, true);
        request.setHeader(QNetworkRequest::ContentLengthHeader, call->body.size());
        auto *upload = new OneShotUpload(call->body);
        reply = m_access->network->sendCustomRequest(request, call->method, upload);
        upload->setParent(reply);
    }
    reply->setReadBufferSize(256 * 1024);
    Http::abortAfter(reply, remaining);
    // Pair Date with the arrival of this attempt's headers. The body may
    // take seconds, and a failed attempt must not set the server clock.
    call->headersAtMs = 0;
    connect(reply, &QNetworkReply::metaDataChanged, reply,
        [call] { call->headersAtMs = QDateTime::currentMSecsSinceEpoch(); });
    // Server think time before the headers is bounded by the call deadline
    // alone; only a body that stalls after them is worth a quick replay.
    if (call->replayable && remaining > 5000)
        connect(
            reply, &QNetworkReply::metaDataChanged, reply, [reply] { Http::watchDownloadStall(reply, 5000); },
            Qt::SingleShotConnection);
    m_replies.insert(reply, call->reject);
    auto buffer = std::make_shared<QByteArray>();
    const auto take = [reply, buffer]() {
        if (reply->isOpen() && buffer->size() <= kMaxResponseBytes)
            buffer->append(
                reply->read(std::min<qint64>(kMaxResponseBytes - buffer->size() + 1, reply->bytesAvailable())));
        return buffer->size() <= kMaxResponseBytes;
    };
    connect(reply, &QIODevice::readyRead, this, [reply, take] {
        if (!take())
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, take, buffer, call] {
        m_replies.remove(reply);
        reply->deleteLater();
        // The freed slot goes to the oldest waiting request once this one has
        // settled or scheduled its retry, ahead of any the callback adds.
        const auto next = qScopeGuard([guard = QPointer(this)] {
            if (guard)
                guard->startQueuedHttp();
        });
        QJSEngine *engine = m_access->engine;
        if (!take()) {
            emit overflowed();
            return rejectWith(engine, call->reject, "response_limit");
        }
        const auto delay
            = call->replayable && m_replay == Replay::Reads ? Http::retryDelay(reply, call->attempts) : std::nullopt;
        if (delay && call->deadline.remainingTime() > *delay) {
            ++call->attempts;
            auto *timer = new QTimer(this);
            m_httpRetries.insert(timer, call->reject);
            timer->setSingleShot(true);
            connect(timer, &QTimer::timeout, this, [this, timer, call] {
                m_httpRetries.remove(timer);
                timer->deleteLater();
                sendHttp(call);
                startQueuedHttp();
            });
            timer->start(*delay);
            return;
        }
        const int status = Http::status(reply);
        if (status == 0 || (reply->error() != QNetworkReply::NoError && !Http::httpErrorResponse(reply))) {
            // Keep the cause local to this operation. Provider scripts deliberately
            // allowlist transport codes, so changing the JS rejection loses it.
            if (Http::timedOut(reply))
                m_networkCause = "operation_timeout";
            else if (reply->error() == QNetworkReply::SslHandshakeFailedError
                && !reply->sslConfiguration().peerCertificate().isNull())
                m_networkCause = "tls_error";
            else if (reply->error() == QNetworkReply::HostNotFoundError)
                m_networkCause = "host_not_found";
            else
                m_networkCause = nullptr;
            return rejectWith(engine, call->reject, "network_error");
        }
        const QByteArray start = buffer->left(256).trimmed().toLower();
        m_lastReply = { Http::retryAfter(reply).value_or(0),
            reply->header(QNetworkRequest::ContentTypeHeader)
                    .toString()
                    .startsWith(QLatin1String("text/html"), Qt::CaseInsensitive)
                || start.startsWith("<!doctype html") || start.startsWith("<html") };
        // A cache on the way repeats the date of an older answer.
        QJSValue response = engine->newObject();
        response.setProperty(QStringLiteral("status"), status);
        if (call->headersAtMs > 0 && call->headersAtMs <= 9'007'199'254'740'991LL) {
            response.setProperty(QStringLiteral("receivedAt"), static_cast<double>(call->headersAtMs));
            if (m_access->connection && reply->hasRawHeader("date") && !reply->hasRawHeader("age")) {
                if (const auto date = reply->headers().dateTimeValue("date"))
                    m_access->connection->clockOffset = date->toMSecsSinceEpoch() - call->headersAtMs;
            }
        }
        response.setProperty(QStringLiteral("body"), QString::fromUtf8(*buffer));
        QByteArray location = reply->rawHeader("Location");
        if (!location.isEmpty() && status >= 300 && status < 400) {
            const QUrl from = call->request.url();
            const QUrl reference = QUrl::fromEncoded(location, QUrl::StrictMode);
            if (!reference.isValid() || !Http::validRedirect(from, from.resolved(reference)))
                location.clear();
        }
        if (!location.isEmpty())
            response.setProperty(QStringLiteral("location"), QString::fromUtf8(location));
        if (!call->responseHeaders.isEmpty()) {
            QJSValue headers = engine->newObject();
            qsizetype bytes = 0;
            for (const QByteArray& name : call->responseHeaders) {
                if (!reply->hasRawHeader(name))
                    continue;
                const QByteArray value = name == "location" ? location : reply->rawHeader(name);
                if (name == "location" && value.isEmpty())
                    continue;
                bytes += name.size() + value.size();
                if (bytes > 64 * 1024)
                    return rejectWith(engine, call->reject, "response_limit");
                headers.setProperty(QString::fromLatin1(name), QString::fromLatin1(value));
            }
            response.setProperty(QStringLiteral("headers"), headers);
        }
        call->resolve.call({ response });
    });
}

void ScriptRequests::speedTest(const QVariantMap& options, QJSValue resolve, QJSValue reject)
{
    if (!m_access->capabilities.value(QStringLiteral("speedTest")).toBool())
        return rejectWith(m_access->engine, reject, "unsupported_capability");
    if (m_speedTest || !m_replies.isEmpty() || !m_httpRetries.isEmpty() || !m_queuedHttp.empty()
        || m_pending.size() >= kMaxTimers)
        return rejectWith(m_access->engine, reject, "request_denied");
    auto *test = new SpeedTest(
        m_access,
        [this, resolve, reject](QString error, QVariantMap result) mutable {
            SpeedTest *test = std::exchange(m_speedTest, nullptr);
            m_pending.remove(test);
            test->deleteLater();
            QJSEngine *engine = m_access->engine;
            if (!error.isEmpty()) {
                reject.call({ engine->toScriptValue(error) });
                return;
            }
            resolve.call({ plainScriptValue(engine, result) });
        },
        this);
    m_speedTest = test;
    m_pending.insert(test, reject);
    test->start(options);
}

void ScriptRequests::delay(int milliseconds, QJSValue resolve, QJSValue reject)
{
    if (milliseconds < 0 || milliseconds > 60000 || m_pending.size() >= kMaxTimers)
        return rejectWith(m_access->engine, reject, "timer_limit");
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    m_pending.insert(timer, reject);
    connect(timer, &QTimer::timeout, this, [this, timer, resolve]() mutable {
        m_pending.remove(timer);
        timer->deleteLater();
        resolve.call();
    });
    timer->start(milliseconds);
}

void ScriptRequests::dropTimers()
{
    qDeleteAll(m_pending.keys());
    m_pending.clear();
}

void ScriptRequests::discover(int port, const QString& message, int timeoutMs, QJSValue resolve, QJSValue reject)
{
    if (!m_access->capabilities.value(QStringLiteral("discovery")).toBool())
        return rejectWith(m_access->engine, reject, "unsupported_capability");
    if (port < 1 || port > 65535 || message.size() > 1024 || timeoutMs < 100 || timeoutMs > 5000
        || m_pending.size() >= kMaxTimers)
        return rejectWith(m_access->engine, reject, "discovery_denied");
#if defined(SPOOL_APPLE_MOBILE)
    // UDP broadcast requires Apple's restricted multicast entitlement, which
    // this App Store bundle does not request. Providers can still probe HTTP
    // or accept a manually entered server address after user consent.
    return rejectWith(m_access->engine, reject, "discovery_unavailable");
#endif
    auto *socket = new QUdpSocket(this);
    if (!socket->bind(QHostAddress::AnyIPv4, 0)) {
        socket->deleteLater();
        return rejectWith(m_access->engine, reject, "discovery_unavailable");
    }
    m_pending.insert(socket, reject);
    // Every interface's own broadcast address, since the limited broadcast
    // does not leave the default route on some platforms.
    QSet<QHostAddress> targets { QHostAddress::Broadcast };
    for (const QNetworkInterface& interface : QNetworkInterface::allInterfaces()) {
        if (!(interface.flags() & QNetworkInterface::IsUp) || (interface.flags() & QNetworkInterface::IsLoopBack))
            continue;
        for (const QNetworkAddressEntry& entry : interface.addressEntries()) {
            if (!entry.broadcast().isNull())
                targets.insert(entry.broadcast());
        }
    }
    const QByteArray payload = message.toUtf8();
    for (const QHostAddress& target : std::as_const(targets))
        socket->writeDatagram(payload, target, static_cast<quint16>(port));
    auto replies = std::make_shared<QVariantList>();
    connect(socket, &QUdpSocket::readyRead, socket, [socket, replies] {
        while (socket->hasPendingDatagrams()) {
            const QNetworkDatagram datagram = socket->receiveDatagram(8192);
            if (replies->size() < kMaxDiscoveryReplies) {
                replies->append(QVariantMap { { QStringLiteral("address"), datagram.senderAddress().toString() },
                    { QStringLiteral("text"), QString::fromUtf8(datagram.data()) } });
            }
        }
    });
    QTimer::singleShot(timeoutMs, socket, [this, socket, replies, resolve]() mutable {
        m_pending.remove(socket);
        socket->deleteLater();
        QJSValue rows = m_access->engine->newArray(replies->size());
        for (qsizetype index = 0; index < replies->size(); ++index)
            rows.setProperty(index, m_access->engine->toScriptValue(replies->at(index).toMap()));
        resolve.call({ rows });
    });
}

void ScriptRequests::probeLocalHttp(const QVariantMap& options, QJSValue resolve, QJSValue reject)
{
    if (!m_access->capabilities.value(QStringLiteral("lanProbe")).toBool())
        return rejectWith(m_access->engine, reject, "unsupported_capability");
    if (!m_access->loginDraft || !m_access->lanConsent || !m_access->lanSession)
        return rejectWith(m_access->engine, reject, "discovery_denied");
    if (m_pending.size() >= kMaxTimers)
        return rejectWith(m_access->engine, reject, "discovery_busy");
    auto *probe = new LanProbe(
        m_access->lanSession,
        [this, resolve, reject](LanProbe *probe, QString error, QVariantMap result) mutable {
            m_pending.remove(probe);
            QJSEngine *engine = m_access->engine;
            if (!error.isEmpty()) {
                reject.call({ engine->toScriptValue(error) });
                return;
            }
            // Qt's QVariantList property wrapper is not a plain JS Array.
            // Publish the promised wire shape even when providers forward it unchanged.
            const QVariantList rows = result.value(QStringLiteral("responses")).toList();
            QJSValue responses = engine->newArray(rows.size());
            for (qsizetype index = 0; index < rows.size(); ++index)
                responses.setProperty(index, engine->toScriptValue(rows.at(index).toMap()));
            QJSValue page = engine->newObject();
            page.setProperty(QStringLiteral("responses"), responses);
            page.setProperty(QStringLiteral("exhausted"), result.value(QStringLiteral("exhausted")).toBool());
            const QVariant cursor = result.value(QStringLiteral("cursor"));
            page.setProperty(QStringLiteral("cursor"),
                cursor.isNull() ? QJSValue(QJSValue::NullValue) : QJSValue(cursor.toString()));
            resolve.call({ page });
        },
        this);
    m_pending.insert(probe, reject);
    // Completion can be synchronous (invalid input or an empty snapshot).
    probe->start(options);
}

namespace {
    // A provider can implement a write with GET. The operation owns its
    // retry policy even then, as do the reporter and outbox above it.
    ScriptRequests::Replay replayPolicy(const QString& method, const QString& scope)
    {
        static const QSet<QString> writes { "played", "progress", "report", "downloadRelease", "remoteCommand" };
        if (writes.contains(method))
            return ScriptRequests::Replay::Never;
        return scope == SingleTryScope ? ScriptRequests::Replay::SingleTry : ScriptRequests::Replay::Reads;
    }
}

ScriptOperation::ScriptOperation(ScriptAccess *access, std::shared_ptr<ScriptResultSink> sink, QString scope,
    QObject *parent, const QString& method, bool finishing)
    : QObject(parent)
    , m_access(access)
    , m_sink(std::move(sink))
    , m_scope(std::move(scope))
    , m_requests(access, this, replayPolicy(method, m_scope))
    , m_runsLocked(finishing || method == QStringLiteral("activate") || method == QStringLiteral("report"))
{
    m_deadline.setSingleShot(true);
    connect(&m_deadline, &QTimer::timeout, this, [this] { cancel("operation_timeout"); });
    connect(&m_requests, &ScriptRequests::overflowed, this, [this] { cancel("response_limit"); });
    m_deadline.start(kOperationDeadline);
}

ScriptOperation::~ScriptOperation()
{
    if (!m_settled)
        m_sink->reject("runtime_shutdown");
}

void ScriptOperation::cancel(const char *code)
{
    if (m_settled)
        return;
    m_settled = true;
    m_sink->reject(code);
    if (QByteArrayView(code) == "source_removed" || QByteArrayView(code) == "script_interrupted")
        release(nullptr);
    else
        release(QByteArrayView(code) == "operation_timeout" ? code : "action_cancelled");
}

void ScriptOperation::resolve(const QJSValue& result)
{
    if (m_settled)
        return;
    // JS calls this, so nothing may unwind out of it: an exception crossing the
    // engine's native frames terminates the process. Every failure settles.
    const char *failure = nullptr;
    try {
        if (!result.isObject() || result.isArray() || result.isError())
            failure = "invalid_result";
        else
            m_sink->prepare(result);
    } catch (const std::exception& error) {
        // Only this native decoder contract is exposed; arbitrary exception
        // messages can contain provider data.
        failure = QByteArrayView(error.what()) == QByteArrayView("invalid_pagination") ? "invalid_pagination"
                                                                                       : "invalid_result";
    } catch (...) {
        failure = "invalid_result";
    }
    // The watchdog may have fired while the result was converted. That is the
    // runtime's verdict, not a malformed provider result.
    if (m_access->engine->isInterrupted())
        return cancel("script_interrupted");
    if (failure)
        return cancel(failure);
    m_settled = true;
    m_sink->complete();
    release();
}

void ScriptOperation::reject(const QJSValue& error)
{
    if (m_settled)
        return;
    // Provider exceptions can carry tokens and response bodies. Only a short
    // code the provider chose on purpose (an Error whose message looks like
    // one) crosses to native code; anything else becomes provider_error.
    const QString message = error.isError() ? error.property(QStringLiteral("message")).toString() : error.toString();
    static const QRegularExpression code(QStringLiteral("\\A[a-z][a-z0-9_]{0,47}\\z"));
    const bool hasSecret = std::any_of(m_access->logSecrets.cbegin(), m_access->logSecrets.cend(),
        [&message](const QString& secret) { return message.contains(secret); });
    const QByteArray stable
        = code.match(message).hasMatch() && !hasSecret ? message.toLatin1() : QByteArrayLiteral("provider_error");
    if (m_settled)
        return;
    m_settled = true;
    m_sink->reject(stable.constData(),
        m_access->loginDraft && stable == "network_error" ? m_requests.networkCause() : nullptr,
        m_requests.lastReply());
    release();
}

void ScriptOperation::http(const QString& url, const QVariantMap& options, QJSValue resolve, QJSValue reject)
{
    // A retained JS host can call us before DeferredDelete, after source
    // removal has already destroyed the ScriptAccess we borrow.
    if (m_settled)
        return;
    if (m_access->activationApproval && !m_access->activationApproval->load() && !m_runsLocked) {
        reject.call({ QStringLiteral("account_locked") });
        return;
    }
    m_requests.http(url, options, std::move(resolve), std::move(reject));
}

void ScriptOperation::speedTest(const QVariantMap& options, QJSValue resolve, QJSValue reject)
{
    if (m_settled)
        return;
    if (m_access->activationApproval && !m_access->activationApproval->load() && !m_runsLocked) {
        reject.call({ QStringLiteral("account_locked") });
        return;
    }
    // The test ends by itself, later than other operations may.
    m_deadline.start(std::max(m_deadline.remainingTime(), SpeedTest::kLongestMs + 2000));
    m_requests.speedTest(options, std::move(resolve), std::move(reject));
}

void ScriptOperation::delay(int milliseconds, QJSValue resolve, QJSValue reject)
{
    if (!m_settled)
        m_requests.delay(std::min(milliseconds, 10000), std::move(resolve), std::move(reject));
}

void ScriptOperation::discover(int port, const QString& message, int timeoutMs, QJSValue resolve, QJSValue reject)
{
    if (!m_settled)
        m_requests.discover(port, message, timeoutMs, std::move(resolve), std::move(reject));
}

void ScriptOperation::probeLocalHttp(const QVariantMap& options, QJSValue resolve, QJSValue reject)
{
    if (!m_settled)
        m_requests.probeLocalHttp(options, std::move(resolve), std::move(reject));
}

void ScriptOperation::release(const char *reason)
{
    m_deadline.stop();
    if (reason)
        emit ended(QString::fromLatin1(reason));
    m_requests.release(reason);
    deleteLater();
}

ScriptSourceHost::ScriptSourceHost(ScriptAccess access, EventSink events, QString providerId, QString sourceId,
    const QVariantMap& configuration, QObject *parent)
    : QObject(parent)
    , m_access(std::move(access))
    , m_events(std::move(events))
    , m_requests(&m_access, this)
{
    static const QRegularExpression identifier(QStringLiteral("^[a-z][a-z0-9.-]{0,95}$"));
    if (!identifier.match(providerId).hasMatch())
        providerId = QStringLiteral("unknown");
    const QByteArray account = QCryptographicHash::hash(sourceId.toUtf8(), QCryptographicHash::Sha256).toHex().left(12);
    m_logContext = QStringLiteral("provider=%1 account=%2").arg(providerId, QString::fromLatin1(account));
    m_socketLabel = providerId + QStringLiteral(":socket");
    collectLogSecrets(configuration, m_access.logSecrets);
    // Replace longer credentials first when one token is another's prefix.
    std::sort(m_access.logSecrets.begin(), m_access.logSecrets.end(),
        [](const QString& left, const QString& right) { return left.size() > right.size(); });
}

ScriptSourceHost::~ScriptSourceHost()
{
    quiet();
}

void ScriptSourceHost::quiet()
{
    m_quiet = true;
    m_requests.dropTimers();
    for (const auto& socket : std::as_const(m_sockets)) {
        if (socket) {
            disconnect(socket, nullptr, this, nullptr);
            socket->abort();
            delete socket;
        }
    }
    m_sockets.clear();
}

bool ScriptSourceHost::isLogEnabled(const QString& level) const
{
    const auto parsed = logLevel(level);
    return parsed && providerLogEnabled(*parsed);
}

void ScriptSourceHost::log(const QString& level, const QJSValue& message, const QJSValue& fields)
{
    const auto parsed = logLevel(level);
    // QJSValue arguments are not converted/serialized before this guard.
    if (!parsed || !providerLogEnabled(*parsed) || !message.isString())
        return;
    const auto redact = [this](QString text) {
        text = sanitizedLogMessage(std::move(text), false);
        for (const auto& secret : m_access.logSecrets)
            text.replace(secret, QStringLiteral("<redacted:credential>"));
        return text;
    };
    const QString text = message.toString();
    QString safe = text.size() <= 2048 ? redact(text) : QStringLiteral("<dropped:message-limit>");
    QJsonObject metadata;
    if (fields.isObject() && !fields.isArray() && !fields.isCallable()) {
        QJSValueIterator iterator(fields);
        int count = 0;
        qsizetype bytes = 0;
        static const QRegularExpression keyPattern(QStringLiteral("^[a-zA-Z][a-zA-Z0-9_]{0,47}$"));
        while (iterator.hasNext() && count++ < 16) {
            iterator.next();
            const QString key = iterator.name();
            if (!keyPattern.match(key).hasMatch())
                continue;
            QJsonValue value;
            // Of the credential names only `code` can carry an error code; other getters never run.
            const auto errorCode = [&] {
                if (key.compare(QLatin1String("code"), Qt::CaseInsensitive) != 0)
                    return false;
                const QJSValue child = iterator.value();
                return child.isString() && isDiagnosticErrorCode(key, child.toString());
            };
            if (isDiagnosticCredentialKey(key) && !errorCode())
                value = QStringLiteral("<redacted:credential>");
            else if (privateField(key))
                value = QStringLiteral("<redacted:personal>");
            else {
                const QJSValue child = iterator.value();
                if (child.isString()) {
                    const QString string = child.toString();
                    value = string.size() <= 256 ? redact(string) : QStringLiteral("<dropped:field-limit>");
                } else if (child.isBool())
                    value = child.toBool();
                else if (child.isNull())
                    value = QJsonValue(QJsonValue::Null);
                else if (child.isNumber() && std::isfinite(child.toNumber()))
                    value = child.toNumber();
                else
                    continue;
            }
            bytes += key.size() + (value.isString() ? value.toString().size() : 24);
            if (bytes > 1536)
                break;
            metadata.insert(key, value);
        }
    }
    if (!metadata.isEmpty())
        safe += QLatin1Char(' ') + QString::fromUtf8(QJsonDocument(metadata).toJson(QJsonDocument::Compact));
    writeProviderLog(*parsed, m_logContext + QLatin1Char(' ') + safe);
}

void ScriptSourceHost::emitEvent(const QString& type, const QJSValue& payload)
{
    if (type.isEmpty() || type.size() > 64)
        return;
    try {
        m_events(type, payload.isUndefined() ? QVariantMap {} : ownScriptValue(payload, 5000, 256 * 1024).toMap());
    } catch (const std::exception&) {
        // Capability availability must fail closed even when decoding the event fails.
        if (type == QStringLiteral("capabilitiesChanged"))
            m_events(type, {});
        qWarning("provider: dropped an oversized or invalid event");
    }
}

void ScriptSourceHost::http(const QString& url, const QVariantMap& options, QJSValue resolve, QJSValue reject)
{
    if (m_access.activationApproval && !m_access.activationApproval->load()) {
        reject.call({ QStringLiteral("account_locked") });
        return;
    }
    m_requests.http(url, options, std::move(resolve), std::move(reject));
}

void ScriptSourceHost::delay(int milliseconds, QJSValue resolve, QJSValue reject)
{
    if (!m_quiet)
        m_requests.delay(milliseconds, std::move(resolve), std::move(reject));
}

int ScriptSourceHost::socket(
    const QString& address, const QVariantMap& headers, QJSValue onOpen, QJSValue onMessage, QJSValue onClose)
{
    if (m_quiet || (m_access.activationApproval && !m_access.activationApproval->load()))
        return 0;
    const QUrl url(address);
    for (auto it = m_sockets.begin(); it != m_sockets.end();)
        it = it.value().isNull() ? m_sockets.erase(it) : std::next(it);
    if (!url.scheme().startsWith(QStringLiteral("ws")) || !m_access.allows(url) || m_sockets.size() >= kMaxSockets)
        return 0;
    QNetworkRequest request(url);
    for (auto it = headers.cbegin(); it != headers.cend(); ++it) {
        const QByteArray name = it.key().toLatin1().toLower();
        const QByteArray value = it.value().toString().toUtf8();
        if (!Http::validHeader(name, value) || name == "host")
            return 0;
        request.setRawHeader(name, value);
    }
    auto *socket = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
    socket->setMaxAllowedIncomingMessageSize(4 * 1024 * 1024);
    if (m_access.socketHook)
        m_access.socketHook(socket, url);
    const int id = m_nextSocket++;
    m_sockets.insert(id, socket);
    // The Unix event dispatcher runs socket notifiers and timers after it
    // has announced it will block, so the watchdog is not running when these
    // signals call into script: start it here.
    const auto enter = [watchdog = m_access.watchdog, label = m_socketLabel] {
        if (watchdog)
            watchdog->enter(label);
    };
    const auto finish = [this, id, socket, enter, onClose = std::move(onClose)](QWebSocketProtocol::CloseCode code) {
        if (!m_sockets.remove(id))
            return;
        if (m_access.connection)
            m_access.connection->listening = std::ranges::any_of(m_sockets,
                [](const auto& other) { return other && other->state() == QAbstractSocket::ConnectedState; });
        disconnect(socket, nullptr, this, nullptr);
        socket->abort();
        socket->deleteLater();
        enter();
        onClose.call({ static_cast<int>(code) });
    };
    auto *watchdog = new QTimer(socket);
    watchdog->setSingleShot(true);
    connect(watchdog, &QTimer::timeout, this, [finish] { finish(QWebSocketProtocol::CloseCodeAbnormalDisconnection); });
    auto *heartbeat = new QTimer(socket);
    heartbeat->setInterval(15000);
    connect(heartbeat, &QTimer::timeout, socket, [socket, watchdog] {
        if (socket->state() == QAbstractSocket::ConnectedState && !watchdog->isActive()) {
            watchdog->start(15000);
            socket->ping(QByteArrayLiteral("Spool"));
        }
    });
    connect(socket, &QWebSocket::pong, watchdog, [watchdog](quint64, const QByteArray& payload) {
        if (payload == "Spool")
            watchdog->stop();
    });
    connect(socket, &QWebSocket::connected, this, [this, heartbeat, watchdog, enter, onOpen = std::move(onOpen)] {
        if (m_access.connection)
            m_access.connection->listening = true;
        watchdog->stop();
        heartbeat->start();
        enter();
        onOpen.call();
    });
    connect(socket, &QWebSocket::textMessageReceived, this, [this, enter, onMessage](const QString& text) mutable {
        enter();
        onMessage.call({ m_access.engine->toScriptValue(text) });
    });
    connect(socket, &QWebSocket::disconnected, this, [socket, finish] { finish(socket->closeCode()); });
    connect(socket, &QWebSocket::errorOccurred, this, [this, socket, finish](QAbstractSocket::SocketError) {
        QTimer::singleShot(0, this, [socket = QPointer<QWebSocket>(socket), finish] {
            if (socket && socket->state() == QAbstractSocket::UnconnectedState)
                finish(QWebSocketProtocol::CloseCodeAbnormalDisconnection);
        });
    });
    watchdog->start(10000);
    socket->open(request);
    return id;
}

void ScriptSourceHost::socketSend(int id, const QString& text)
{
    if (QWebSocket *socket = m_sockets.value(id); socket && socket->state() == QAbstractSocket::ConnectedState
        && text.size() <= 1024 * 1024 && socket->bytesToWrite() <= 1024 * 1024)
        socket->sendTextMessage(text);
}

void ScriptSourceHost::socketClose(int id)
{
    if (QWebSocket *socket = m_sockets.value(id)) {
        socket->close();
        QTimer::singleShot(2000, socket, [socket] { socket->abort(); });
    }
}

} // namespace Spool
