#pragma once

// Worker-thread internals of ScriptRuntime: the objects provider JS calls
// back into. Nothing here is used outside ScriptRuntime.cpp and its tests.

#include <QHash>
#include <QJSEngine>
#include <QJSValue>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

class QNetworkAccessManager;
class QNetworkReply;
class QWebSocket;

namespace Spool {

struct LanProbeSession;

// Interrupts JS once the worker thread has spent 500 ms of its own CPU time
// without returning to the event loop. Wall-clock time would also count
// native IO and a starved or descheduled worker, interrupting an innocent
// module on a loaded machine. A worker that spends little CPU but still holds
// the event loop for the 15 s operation deadline, blocked rather than busy, is
// interrupted too: nothing it could settle is still waiting for it. Construct
// it on the worker thread it guards; if that thread's CPU clock is unavailable
// it fails closed and arm() interrupts. Qt permits setInterrupted() from
// another thread.
class ScriptWatchdog {
public:
    explicit ScriptWatchdog(QJSEngine *engine);
    ~ScriptWatchdog();
    // Starts a fresh budget for top-level work; label names it in logs.
    void arm(QString label);
    // Starts one only if none is running: for native callbacks that call
    // into script and may themselves run inside script, which must not be
    // able to renew its own budget.
    void enter(QString label);
    void disarm();

private:
    void run();
    void start(QString label);
    void logSpan(quint64 cpuNow);
    QJSEngine *m_engine;
    // Nanoseconds of the constructing thread's CPU time, readable from any
    // thread; empty, or max() for one reading, when the OS cannot say.
    std::function<quint64()> m_workerCpuTime;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    bool m_stopping = false;
    bool m_armed = false;
    std::chrono::steady_clock::time_point m_armedAt;
    std::chrono::steady_clock::time_point m_deadline;
    quint64 m_cpuStarted = 0;
    QString m_label;
    std::thread m_thread;
};

// Converts a JS value to an owned native value in one bounded walk. JSON data
// allows all finite JSON numbers and document-sized arrays; ordinary results
// retain the stricter safe-number and row-count limits.
QVariant ownScriptValue(
    const QJSValue& value, int maximumNodes = 50000, qsizetype maximumBytes = 4 * 1024 * 1024, bool jsonData = false);

// What the host saw of the last answer to an operation. A provider's code says
// neither how long its server asked to wait nor that a web page answered in its place.
struct ReplyNote {
    qint64 retryAfterMs = 0;
    bool webPage = false;
};

// Result delivery for one operation, type-erased per operation (not per row).
struct ScriptResultSink {
    virtual ~ScriptResultSink() = default;
    virtual void prepare(const QJSValue& value) = 0;
    virtual void complete() = 0;
    virtual void reject(const char *code, const char *networkCause = nullptr, const ReplyNote& note = {}) = 0;
};

// What every source may reach and how. Shared by a source's host and its
// operations; both check against the same origin list.
struct ScriptAccess {
    struct OriginGrant {
        QList<QUrl> origins;
        std::shared_ptr<std::atomic_bool> approval;
    };
    QJSEngine *engine = nullptr;
    QNetworkAccessManager *network = nullptr;
    QList<QUrl> origins;
    std::function<void(QWebSocket *, QUrl)> socketHook;
    QVariantMap capabilities;
    bool loginDraft = false;
    bool lanConsent = false;
    std::shared_ptr<LanProbeSession> lanSession;
    QList<OriginGrant> stagedOrigins;
    // Prepared activation sources cannot launch background authenticated work.
    std::shared_ptr<std::atomic_bool> activationApproval;
    // What the app can ask about the connection without waking the script thread.
    struct Connection {
        std::atomic<qint64> clockOffset = 0;
        std::atomic_bool listening = false;
    };
    std::shared_ptr<Connection> connection;
    QStringList logSecrets;
    ScriptWatchdog *watchdog = nullptr;
    bool allows(const QUrl& url) const;
};

class SpeedTest;

// Skip delayed retries while keeping normal connection recovery for reads.
inline constexpr QLatin1StringView SingleTryScope("single-try");

// Native requests a JS caller owns: HTTP, timers and LAN discovery, all
// cancelled together when the owner releases them.
class ScriptRequests final : public QObject {
    Q_OBJECT
public:
    enum class Replay { Reads, SingleTry, Never };
    ScriptRequests(ScriptAccess *access, QObject *parent, Replay replay = Replay::Reads);
    ~ScriptRequests() override;
    void http(const QString& address, const QVariantMap& options, QJSValue resolve, QJSValue reject);
    void speedTest(const QVariantMap& options, QJSValue resolve, QJSValue reject);
    void delay(int milliseconds, QJSValue resolve, QJSValue reject);
    void discover(int port, const QString& message, int timeoutMs, QJSValue resolve, QJSValue reject);
    void dropTimers();
    void release(const char *code = nullptr);
    const char *networkCause() const
    {
        return m_networkCause;
    }
    const ReplyNote& lastReply() const
    {
        return m_lastReply;
    }
    void probeLocalHttp(const QVariantMap& options, QJSValue resolve, QJSValue reject);

signals:
    // A response exceeded the size limit; the owner fails as a whole.
    void overflowed();

private:
    struct HttpCall;
    void sendHttp(const std::shared_ptr<HttpCall>& call);
    void startQueuedHttp();
    ScriptAccess *m_access;
    const Replay m_replay;
    const char *m_networkCause = nullptr;
    ReplyNote m_lastReply;
    QHash<QNetworkReply *, QJSValue> m_replies;
    QHash<QTimer *, QJSValue> m_httpRetries;
    // Requests past the concurrency cap wait here, in order, and are dropped
    // with everything else on release.
    std::deque<std::shared_ptr<HttpCall>> m_queuedHttp;
    QHash<QObject *, QJSValue> m_pending;
    SpeedTest *m_speedTest = nullptr;
};

// One provider operation: settles exactly once, within 15 seconds.
class ScriptOperation final : public QObject {
    Q_OBJECT
public:
    ScriptOperation(ScriptAccess *access, std::shared_ptr<ScriptResultSink> sink, QString scope, QObject *parent,
        const QString& method = {}, bool finishing = false);
    ~ScriptOperation() override;
    const QString& scope() const
    {
        return m_scope;
    }
    void cancel(const char *code);
    Q_INVOKABLE void resolve(const QJSValue& result);
    Q_INVOKABLE void reject(const QJSValue& error);
    Q_INVOKABLE void http(const QString& url, const QVariantMap& options, QJSValue resolve, QJSValue reject);
    Q_INVOKABLE void speedTest(const QVariantMap& options, QJSValue resolve, QJSValue reject);
    Q_INVOKABLE void delay(int milliseconds, QJSValue resolve, QJSValue reject);
    Q_INVOKABLE void discover(int port, const QString& message, int timeoutMs, QJSValue resolve, QJSValue reject);
    Q_INVOKABLE void probeLocalHttp(const QVariantMap& options, QJSValue resolve, QJSValue reject);

signals:
    void ended(const QString& reason);

private:
    void release(const char *reason = "action_cancelled");
    ScriptAccess *m_access;
    std::shared_ptr<ScriptResultSink> m_sink;
    QString m_scope;
    ScriptRequests m_requests;
    QTimer m_deadline;
    bool m_settled = false;
    bool m_runsLocked = false;
};

// Services that live as long as a source: websockets, events and timers.
// This is how a provider keeps a server connection open for live updates,
// group playback and remote commands.
class ScriptSourceHost final : public QObject {
    Q_OBJECT
public:
    using EventSink = std::function<void(const QString& type, const QVariantMap& payload)>;
    ScriptSourceHost(ScriptAccess access, EventSink events, QString providerId, QString sourceId,
        const QVariantMap& configuration, QObject *parent);
    ~ScriptSourceHost() override;
    // Its account has left. Only requests go on: a last report may need them.
    void quiet();
    ScriptAccess *access()
    {
        return &m_access;
    }
    Q_INVOKABLE void emitEvent(const QString& type, const QJSValue& payload);
    Q_INVOKABLE bool isLogEnabled(const QString& level) const;
    Q_INVOKABLE void log(const QString& level, const QJSValue& message, const QJSValue& fields);
    Q_INVOKABLE void http(const QString& url, const QVariantMap& options, QJSValue resolve, QJSValue reject);
    Q_INVOKABLE void delay(int milliseconds, QJSValue resolve, QJSValue reject);
    Q_INVOKABLE int socket(
        const QString& url, const QVariantMap& headers, QJSValue onOpen, QJSValue onMessage, QJSValue onClose);
    Q_INVOKABLE void socketSend(int id, const QString& text);
    Q_INVOKABLE void socketClose(int id);

private:
    ScriptAccess m_access;
    QString m_logContext;
    QString m_socketLabel;
    EventSink m_events;
    ScriptRequests m_requests;
    QHash<int, QPointer<QWebSocket>> m_sockets;
    int m_nextSocket = 1;
    bool m_quiet = false;
};

} // namespace Spool
