#include "common/HttpRequest.h"

#include "TestMain.h"
#include "TestWait.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

namespace {

void require(bool condition, const std::string& message)
{
    if (!condition)
        throw std::runtime_error(message);
}

// A reply that ended the way a transport or server left it.
class EndedReply final : public QNetworkReply {
public:
    EndedReply(QNetworkReply::NetworkError error, int status)
    {
        setError(error, {});
        if (status)
            setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        open(QIODevice::ReadOnly);
        setFinished(true);
    }
    void abort() override { }

protected:
    qint64 readData(char *, qint64) override
    {
        return -1;
    }
};

bool retried(QNetworkReply::NetworkError error, int status = 0, int attempt = 0)
{
    const EndedReply reply(error, status);
    return Spool::Http::retryDelay(&reply, attempt).has_value();
}

// HTTP/1.1 with keep-alive. A connection marked doomed is reset, as a
// closed socket would be, when its next request arrives: the client finds
// out only once it has sent the request.
class KeepAliveServer final : public QTcpServer {
public:
    int connections = 0;
    QList<QPointer<QTcpSocket>> open;
    // Answers are held until this many connections are open.
    int holdUntil = 0;

    KeepAliveServer()
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *socket = nextPendingConnection()) {
                ++connections;
                open.append(socket);
                connect(socket, &QTcpSocket::readyRead, socket, [this, socket] { read(socket); });
                if (socket->bytesAvailable())
                    read(socket);
            }
            releaseHeld();
        });
    }

    void release()
    {
        holdUntil = 0;
        releaseHeld();
    }

    bool holding() const
    {
        return !m_held.isEmpty();
    }

    void doomEveryConnection()
    {
        for (const auto& socket : std::as_const(open)) {
            if (socket)
                socket->setProperty("doomed", true);
        }
    }

private:
    QList<QPointer<QTcpSocket>> m_held;

    void read(QTcpSocket *socket)
    {
        if (socket->property("doomed").toBool()) {
            // Closing with the request unread resets the connection rather
            // than closing it in order.
            socket->abort();
            return;
        }
        QByteArray request = socket->property("request").toByteArray() + socket->readAll();
        const qsizetype end = request.indexOf("\r\n\r\n");
        if (end < 0) {
            socket->setProperty("request", request);
            return;
        }
        socket->setProperty("request", request.mid(end + 4));
        if (connections < holdUntil) {
            m_held.append(socket);
            return;
        }
        answer(socket);
    }

    void releaseHeld()
    {
        if (connections < holdUntil)
            return;
        for (const auto& socket : std::exchange(m_held, {})) {
            if (socket)
                answer(socket);
        }
    }

    static void answer(QTcpSocket *socket)
    {
        socket->write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok");
    }
};

struct Outcome {
    bool ok = false;
    int attempts = 0;
    QList<int> errors;
};

// Gets `url` the way the app's callers do: one attempt, then the retries
// Http::retryDelay allows.
Outcome get(QNetworkAccessManager& network, const QUrl& url)
{
    Outcome outcome;
    for (int attempt = 0;; ++attempt) {
        QNetworkRequest request(url);
        Spool::Http::configure(request, 5000);
        QNetworkReply *reply = network.get(request);
        require(SpoolTests::waitForEvent([reply] { return reply->isFinished(); }, 10000), "a request finishes");
        ++outcome.attempts;
        const auto delay = Spool::Http::retryDelay(reply, attempt);
        if (reply->error() == QNetworkReply::NoError && reply->readAll() == "ok") {
            outcome.ok = true;
            reply->deleteLater();
            return outcome;
        }
        outcome.errors.append(int(reply->error()));
        reply->deleteLater();
        if (!delay)
            return outcome;
        QElapsedTimer pause;
        pause.start();
        SpoolTests::waitForEvent([&] { return pause.elapsed() >= *delay; }, *delay + 1000);
    }
}

std::string describe(const Outcome& outcome)
{
    std::string text = std::to_string(outcome.attempts) + " attempts, errors";
    for (const int error : outcome.errors)
        text += ' ' + std::to_string(error);
    return text;
}

} // namespace

SPOOL_TEST_MAIN("http-retry")
try {
    QCoreApplication app(argc, argv);
    using E = QNetworkReply::NetworkError;

    // A reply that died in transport, with no status, is tried again unless
    // its error is one another attempt cannot change.
    for (const E error :
        { E::UnknownNetworkError, E::RemoteHostClosedError, E::TimeoutError, E::TemporaryNetworkFailureError,
            E::ConnectionRefusedError, E::NetworkSessionFailedError, E::UnknownServerError, E::ProtocolFailure })
        require(retried(error), "transport error " + std::to_string(int(error)) + " is retried");
    for (const E error : { E::OperationCanceledError, E::SslHandshakeFailedError, E::HostNotFoundError,
             E::ProxyConnectionRefusedError, E::ProxyConnectionClosedError, E::ProxyNotFoundError, E::ProxyTimeoutError,
             E::ProxyAuthenticationRequiredError, E::UnknownProxyError, E::BackgroundRequestNotAllowedError,
             E::InsecureRedirectError, E::TooManyRedirectsError, E::ProtocolUnknownError, E::NoError })
        require(!retried(error), "transport error " + std::to_string(int(error)) + " is not retried");
    // A reply with a status keeps the status rule.
    for (const int status : { 408, 429, 502, 503, 504 })
        require(retried(E::UnknownServerError, status), "status " + std::to_string(status) + " is retried");
    for (const int status : { 400, 401, 403, 404, 410, 500, 501 })
        require(!retried(E::UnknownContentError, status), "status " + std::to_string(status) + " is not retried");
    require(!retried(E::UnknownNetworkError, 0, 2), "two retries are the most");

    // A keep-alive connection that died underneath the client: the request
    // ends on a new connection, never the dead one. Qt resends a request on a
    // reused connection the peer reset; where the failure reaches us instead
    // (a socket the system destroyed), Http::retryDelay above retries it.
    KeepAliveServer server;
    require(server.listen(QHostAddress::LocalHost), "the server listens");
    const QUrl base(QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort()));
    {
        QNetworkAccessManager network;
        auto& caches = Spool::Http::ConnectionCaches::instance();
        caches.watch(&network);
        require(get(network, base).ok, "the first connection is idle");
        emit caches.reset();
        require(get(network, base).ok && server.connections == 2, "the next request uses a new connection");
        server.holdUntil = 100;
        auto *reply = network.get(QNetworkRequest(base));
        require(SpoolTests::waitForEvent([&] { return server.holding(); }, 10000), "a request is in progress");
        emit caches.reset();
        server.release();
        require(SpoolTests::waitForEvent([&] { return reply->isFinished(); }, 10000)
                && reply->error() == QNetworkReply::NoError && reply->readAll() == "ok",
            "clearing idle connections leaves a running transfer alone");
        const int used = server.connections;
        require(get(network, base).ok && server.connections > used, "the deferred reset runs after the transfer");
        server.connections = 0;
    }
    {
        QNetworkAccessManager network;
        require(get(network, base.resolved(QUrl(QStringLiteral("one")))).ok && server.connections == 1,
            "the first request opens a connection");
        server.doomEveryConnection();
        const Outcome outcome = get(network, base.resolved(QUrl(QStringLiteral("two"))));
        std::cout << "one dead connection: " << describe(outcome) << '\n';
        require(outcome.ok && server.connections == 2, "the next request succeeds on a new connection");
    }
    // With several dead connections in the pool, a retry may meet another
    // of them; the retries still reach a live one.
    {
        QNetworkAccessManager network;
        server.connections = 0;
        server.holdUntil = 2;
        QNetworkRequest first(base.resolved(QUrl(QStringLiteral("a"))));
        QNetworkRequest second(base.resolved(QUrl(QStringLiteral("b"))));
        QNetworkReply *a = network.get(first);
        QNetworkReply *b = network.get(second);
        require(SpoolTests::waitForEvent([&] { return a->isFinished() && b->isFinished(); }, 10000)
                && a->error() == QNetworkReply::NoError && b->error() == QNetworkReply::NoError
                && server.connections == 2,
            "two requests at once open two connections");
        a->deleteLater();
        b->deleteLater();
        server.holdUntil = 0;
        server.doomEveryConnection();
        const Outcome outcome = get(network, base.resolved(QUrl(QStringLiteral("c"))));
        std::cout << "two dead connections: " << describe(outcome) << '\n';
        require(outcome.ok, "the request succeeds once the dead connections are spent");
    }
    return 0;
} catch (const std::runtime_error& error) {
    std::cerr << "spool-test-require: http-retry: " << error.what() << '\n';
    return 1;
}
