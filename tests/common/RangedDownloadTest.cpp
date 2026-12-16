#include "common/RangedDownload.h"
#include "common/HttpRequest.h"

#include "TestMain.h"
#include "TestWait.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QRandomGenerator>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

using Spool::RangedDownload;

namespace {

void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

// The server is on loopback, so a lane that receives nothing for this long has
// stalled. RangedDownload's watchdog then retries it from its first missing
// byte, as it would on a real network, instead of the product default of 30 s.
constexpr int kFixtureStallMs = 10000;
// Only bounds a hang. It outlasts a lane's every retry after a fixture stall,
// so a download that can settle reports its own outcome instead of this.
constexpr int kHangGuardMs = 60000;

template <typename Predicate> void waitUntil(Predicate condition, const char *message)
{
    require(SpoolTests::waitForEvent(condition, kHangGuardMs), message);
}

// HTTP/1.1, one response per connection. Honours "bytes=a-b" and "bytes=a-"
// unless told to ignore ranges, and records what it was asked for.
class FileServer final : public QTcpServer {
public:
    explicit FileServer(QByteArray body)
        : m_body(std::move(body))
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *socket = nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, socket, [this, socket] { respond(socket); });
                connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
                    m_pending.remove(socket);
                    ++closed;
                    socket->deleteLater();
                });
                if (socket->bytesAvailable() > 0)
                    respond(socket);
            }
        });
        require(listen(QHostAddress::LocalHost), "server could not listen");
    }

    bool honourRanges = true;
    // At most this many bytes per range answer, as some CDNs and object stores send.
    qint64 capRange = -1;
    int stallAfter = -1;
    bool stalledClosed = false;
    bool drip = false;
    int firstStatus = 0;
    int closed = 0;
    QByteArray redirect;
    bool redirectChain = false;
    QList<QByteArray> requests;
    QList<QByteArray> ranges;

    QUrl url() const
    {
        return QUrl(QStringLiteral("http://127.0.0.1:%1/file").arg(serverPort()));
    }

    QByteArray describe() const
    {
        QByteArrayList asked;
        for (const QByteArray& range : ranges)
            asked.append(range.isEmpty() ? QByteArrayLiteral("whole") : range);
        return "requests=" + QByteArray::number(requests.size()) + " closed=" + QByteArray::number(closed) + " ranges=["
            + asked.join(", ") + ']';
    }

private:
    void respond(QTcpSocket *socket)
    {
        QByteArray& request = m_pending[socket];
        request += socket->readAll();
        if (!request.contains("\r\n\r\n"))
            return;
        QByteArray range;
        for (const QByteArray& line : request.split('\n')) {
            if (line.toLower().startsWith("range:"))
                range = line.mid(6).trimmed();
        }
        QByteArray location = redirect;
        if (redirectChain) {
            constexpr QByteArrayView prefix = "/redirect/";
            const QByteArray path = request.split(' ').value(1);
            const int hop = path.startsWith(prefix) ? path.sliced(prefix.size()).toInt() : 0;
            location = prefix.toByteArray() + QByteArray::number(hop + 1);
        }
        requests.append(request);
        m_pending.remove(socket);
        ranges.append(range);
        if (!location.isEmpty()) {
            socket->write(
                "HTTP/1.1 302 Found\r\nLocation: " + location + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            socket->disconnectFromHost();
            return;
        }
        if (requests.size() == 1 && firstStatus) {
            socket->write("HTTP/1.1 " + QByteArray::number(firstStatus)
                + " Unavailable\r\nContent-Length: 3\r\nConnection: close\r\n\r\nbad");
            socket->disconnectFromHost();
            return;
        }
        QByteArray head;
        QByteArray body = m_body;
        if (honourRanges && range.startsWith("bytes=")) {
            const QList<QByteArray> bounds = range.mid(6).split('-');
            const qint64 first = bounds.at(0).toLongLong();
            qint64 last = bounds.at(1).isEmpty() ? m_body.size() - 1 : bounds.at(1).toLongLong();
            if (capRange >= 0)
                last = std::min(last, first + capRange - 1);
            body = m_body.mid(first, last - first + 1);
            head = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + QByteArray::number(first) + '-'
                + QByteArray::number(last) + '/' + QByteArray::number(m_body.size()) + "\r\n";
        } else {
            head = "HTTP/1.1 200 OK\r\n";
        }
        head += "Content-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n";
        if (drip) {
            socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
            socket->write(head + body.left(1));
            auto *timer = new QTimer(socket);
            connect(timer, &QTimer::timeout, socket, [socket] { socket->write("x"); });
            timer->start(10);
            return;
        }
        if (requests.size() == 1 && stallAfter >= 0) {
            connect(socket, &QTcpSocket::disconnected, this, [this] { stalledClosed = true; });
            socket->write(head + body.left(stallAfter));
            return;
        }
        socket->write(head + body);
        socket->disconnectFromHost();
    }

    QByteArray m_body;
    QHash<QTcpSocket *, QByteArray> m_pending;
};

QByteArray noise(qsizetype size)
{
    QByteArray bytes(size, Qt::Uninitialized);
    QRandomGenerator generator(1234);
    for (char& byte : bytes)
        byte = static_cast<char>(generator.bounded(256));
    return bytes;
}

struct Outcome {
    QString error;
    QByteArray file;
    QNetworkReply::NetworkError networkError;
};

Outcome fetch(FileServer& server, const QString& path, int lanes, qint64 expected, int stallMs = kFixtureStallMs,
    QByteArray credential = {})
{
    auto networkError = QNetworkReply::NoError;
    QNetworkAccessManager network;
    network.setProxy(QNetworkProxy::NoProxy);
    QObject::connect(&network, &QNetworkAccessManager::finished, &network,
        [&](QNetworkReply *reply) { networkError = reply->error(); });
    QNetworkRequest request(server.url());
    request.setTransferTimeout(stallMs);
    if (!credential.isEmpty())
        request.setRawHeader("X-Provider-Token", credential);
    RangedDownload download(&network, request, path);
    download.setLanes(lanes);
    download.setMinimumLaneBytes(64 * 1024);
    if (expected >= 0)
        download.setExpectedBytes(expected);
    std::optional<QString> result;
    QObject::connect(&download, &RangedDownload::finished, [&](const QString& error) { result = error; });
    QElapsedTimer clock;
    qint64 progressedMs = -1;
    QObject::connect(&download, &RangedDownload::progress, [&] { progressedMs = clock.elapsed(); });
    clock.start();
    download.start();
    const bool settled = SpoolTests::waitForEvent([&] { return result.has_value(); }, kHangGuardMs);
    const auto state = [&] {
        return std::to_string(clock.elapsed()) + " ms: " + std::to_string(download.receivedBytes()) + " of "
            + std::to_string(download.totalBytes()) + " bytes, last progress at " + std::to_string(progressedMs)
            + " ms, " + server.describe().toStdString();
    };
    if (!settled) {
        std::cerr << "download never finished after " << state() << '\n';
        require(false, "download never finished");
    }
    // Loopback transfers take milliseconds; one this slow recovered from a stall.
    if (clock.elapsed() >= kFixtureStallMs)
        std::cerr << "slow download recovered after " << state() << '\n';
    if (!result->isEmpty())
        return { *result, {}, networkError };
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "downloaded file could not be read");
    return { *result, file.readAll(), networkError };
}

// Drives the same UserVerifiedRedirectPolicy callback as a real HTTPS reply,
// without relying on platform TLS backends or a certificate's validity dates.
class RedirectReply final : public QNetworkReply {
public:
    explicit RedirectReply(const QUrl& url)
    {
        setRequest(QNetworkRequest(url));
        setUrl(url);
    }
    void redirect(const QUrl& to)
    {
        setUrl(to); // Qt updates reply->url() before emitting redirected().
        emit redirected(to);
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

} // namespace

SPOOL_TEST_MAIN("ranged-download")
try {
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "temporary directory");
    const QByteArray body = noise(3 * 1024 * 1024 + 17);
    const QString path = directory.filePath(QStringLiteral("download.bin"));

    // A known size is split up front; lanes that finish take over the rest.
    {
        FileServer server(body);
        const Outcome outcome = fetch(server, path, 3, body.size());
        require(outcome.error.isEmpty(), "ranged download of a known size failed");
        require(outcome.file == body, "ranged download of a known size reassembled the wrong bytes");
        require(server.ranges.size() >= 3, "a known size was not fetched over several ranges");
        require(!server.ranges.contains(QByteArray()), "a ranged download sent a request without a range");
    }
    // An unknown size is learned from the first answer, then split.
    {
        FileServer server(body);
        const Outcome outcome = fetch(server, path, 2, -1);
        require(outcome.error.isEmpty(), "ranged download of an unknown size failed");
        require(outcome.file == body, "ranged download of an unknown size reassembled the wrong bytes");
        require(server.ranges.first() == "bytes=0-", "an unknown size did not start with an open range");
        require(server.ranges.size() >= 2, "an unknown size was never split once known");
    }
    // A server that ignores ranges is fetched whole, once.
    {
        FileServer server(body);
        server.honourRanges = false;
        const Outcome outcome = fetch(server, path, 3, body.size());
        require(outcome.error.isEmpty(), "a server without ranges failed the download");
        require(outcome.file == body, "a server without ranges produced the wrong bytes");
        // Concurrent initial lanes can deliver their already-written Range
        // request to the loopback server after restartWhole() opens the plain
        // fallback socket; assert the fallback ran once without a Range header.
        require(
            server.ranges.count(QByteArray()) == 1, "the fallback did not fetch the file whole once without a range");
    }
    // A server that answers less of a range than asked is asked again for the rest.
    {
        FileServer server(body);
        server.capRange = 512 * 1024;
        const Outcome outcome = fetch(server, path, 3, body.size());
        require(outcome.error.isEmpty(), "a server capping its ranges failed the download");
        require(outcome.file == body, "a server capping its ranges produced the wrong bytes");
    }
    // One whose range answers carry nothing is not asked again without end.
    {
        FileServer server(body);
        server.capRange = 0;
        const Outcome outcome = fetch(server, path, 2, body.size());
        require(!outcome.error.isEmpty(), "range answers without bytes were accepted");
    }
    // A file that is not the size it was promised to be is refused.
    {
        FileServer server(body);
        const Outcome outcome = fetch(server, path, 2, body.size() - 1);
        require(!outcome.error.isEmpty(), "a file of the wrong size was accepted");
    }
    {
        const QByteArray tiny = body.left(32);
        FileServer server(tiny);
        QNetworkAccessManager network;
        network.setProxy(QNetworkProxy::NoProxy);
        RangedDownload download(&network, QNetworkRequest(server.url()), path);
        download.setExpectedBytes(tiny.size());
        download.setMinimumLaneBytes(std::numeric_limits<qint64>::max());
        bool restarted = false;
        QObject::connect(&download, &RangedDownload::progress, &download, [&] {
            if (download.receivedBytes() == tiny.size() && !std::exchange(restarted, true)) {
                download.abort();
                download.start();
            }
        });
        std::optional<QString> result;
        QObject::connect(
            &download, &RangedDownload::finished, &download, [&](const QString& error) { result = error; });
        download.start();
        waitUntil([&] { return result.has_value(); }, "restarted transfer never finished");
        require(result && result->isEmpty() && restarted && server.ranges.size() == 2,
            "a progress listener can restart the transfer before completion");
    }
    {
        FileServer server("abcdefgh");
        server.stallAfter = 3;
        auto network = std::make_unique<QNetworkAccessManager>();
        network->setProxy(QNetworkProxy::NoProxy);
        RangedDownload download(network.get(), QNetworkRequest(server.url()), path);
        std::optional<QString> result;
        QObject::connect(
            &download, &RangedDownload::finished, &download, [&](const QString& error) { result = error; });
        download.start();
        waitUntil([&] { return download.receivedBytes() == 3; }, "the network manager has an active range reply");
        network.reset();
        waitUntil([&] { return result.has_value(); }, "destroying the network manager did not finish the request");
        require(!result->isEmpty(), "destroying the network manager fails the in-flight range request");
        waitUntil([&] { return server.stalledClosed; }, "destroying the network manager closes the stalled socket");
    }
    {
        FileServer server("abcdefgh");
        server.stallAfter = 3;
        const Outcome outcome = fetch(server, path, 1, 8, 1000);
        require(outcome.error.isEmpty() && outcome.file == "abcdefgh", "a stalled lane should finish after retry");
        require(server.ranges == QList<QByteArray> { "bytes=0-7", "bytes=3-7" },
            "a stalled lane resumes at the first missing byte");
        waitUntil([&] { return server.stalledClosed && server.closed == 2; },
            "the stall watchdog closed the original socket and the retry also closed");
    }
    {
        FileServer server("abcdefgh");
        server.firstStatus = 503;
        QElapsedTimer timer;
        timer.start();
        const Outcome outcome = fetch(server, path, 1, 8);
        require(outcome.error.isEmpty() && outcome.file == "abcdefgh" && server.requests.size() == 2,
            "a transient response is replayed once in this fixture");
        require(timer.elapsed() >= 200, "retries back off");
    }
    {
        FileServer server("abcd");
        server.firstStatus = 403;
        const Outcome outcome = fetch(server, path, 1, 4, kFixtureStallMs, "fixture-secret");
        require(outcome.error == QStringLiteral("HTTP 403") && server.requests.size() == 1,
            "permanent failure settles once with a status and no server text");
    }
    {
        FileServer target("abcd");
        FileServer origin("abcd");
        origin.redirect = target.url().toEncoded();
        const Outcome outcome = fetch(origin, path, 1, 4, kFixtureStallMs, "fixture-secret");
        require(!outcome.error.isEmpty() && !outcome.error.contains("fixture-secret") && target.requests.isEmpty(),
            "a foreign origin receives no request carrying provider credentials");
    }
    {
        using namespace Spool::Http;
        FileServer target("abcd");
        FileServer origin("abcd");
        origin.redirect = target.url().toEncoded();
        QNetworkAccessManager network;
        network.setProxy(QNetworkProxy::NoProxy);
        QNetworkRequest request(origin.url());
        configure(request, 1000);
        request.setRawHeader("Authorization", "Bearer fixture-secret");
        request.setRawHeader("Cookie", "fixture=secret");
        request.setRawHeader("X-Account-Key", "fixture-secret");
        request.setRawHeader("Accept", "application/octet-stream");
        auto *reply = network.get(request);
        waitUntil([&] { return reply->isFinished(); }, "manual redirect did not settle");
        require(status(reply) == 302 && target.requests.isEmpty() && origin.requests.size() == 1,
            "the original request never automatically uses the untrusted origin");
        require(origin.requests.first().toLower().contains("x-account-key: fixture-secret"),
            "the original origin sees its scoped credentials");
        const QByteArray location = reply->rawHeader("Location");
        reply->deleteLater();
        require(!redirectedGet(request, location, Redirects::SameOrigin), "protected transfers reject new origins");
        const auto next = redirectedGet(request, location, Redirects::Public);
        require(next.has_value(), "the public redirect should have a clean follow-up request");
        reply = network.get(*next);
        waitUntil([&] { return reply->isFinished(); }, "public redirect target did not settle");
        require(status(reply) == 200 && target.requests.size() == 1, "the foreign origin served the public response");
        const auto wire = target.requests.first().toLower();
        require(wire.contains("accept: application/octet-stream") && !wire.contains("authorization:")
                && !wire.contains("cookie:") && !wire.contains("x-account-key:"),
            "cross-origin replay strips all private headers and keeps public metadata");
        reply->deleteLater();
        const auto relative = redirectedGet(request, "/other", Redirects::SameOrigin);
        require(relative && relative->hasRawHeader("Authorization"), "same-origin redirects keep credentials");
        const auto signedHop = redirectedGet(request, "/signed?proof=fixture", Redirects::Public);
        require(signedHop && !redirectedGet(*signedHop, location, Redirects::Public),
            "a query-bearing hop cannot leave its origin later in the chain");
        request.setUrl(QUrl(QStringLiteral("https://example.test/original")));
        require(!redirectedGet(request, location, Redirects::Public), "manual redirects cannot downgrade HTTPS");
    }
    {
        FileServer origin("abcd");
        origin.redirectChain = true;
        const Outcome outcome = fetch(origin, path, 1, 4);
        require(!outcome.error.isEmpty() && outcome.networkError == QNetworkReply::TooManyRedirectsError,
            "the same-origin redirect chain fails specifically at the redirect limit");
        // Qt can resend a GET on another connection without following a new redirect.
        QSet<QByteArray> paths;
        for (const QByteArray& request : origin.requests)
            paths.insert(request.split(' ').value(1));
        require(paths
                == QSet<QByteArray> { "/file", "/redirect/1", "/redirect/2", "/redirect/3", "/redirect/4",
                    "/redirect/5" },
            "the original request follows exactly five same-origin redirect hops");
    }
    {
        RedirectReply reply(QUrl(QStringLiteral("https://example.test/original")));
        Spool::Http::verifyRedirects(&reply, Spool::Http::Redirects::Public);
        bool allowed = false;
        QObject::connect(&reply, &QNetworkReply::redirectAllowed, &reply, [&] { allowed = true; });
        reply.redirect(QUrl(QStringLiteral("http://example.test/insecure")));
        require(reply.isFinished() && !allowed, "a public HTTPS request cannot downgrade to HTTP");
    }
    {
        FileServer server("abcd");
        server.stallAfter = 1;
        QNetworkAccessManager network;
        network.setProxy(QNetworkProxy::NoProxy);
        QNetworkRequest request(server.url());
        Spool::Http::configure(request, 1000);
        auto *reply = network.get(request);
        waitUntil([&] { return reply->bytesAvailable() == 1; }, "the idle response began before its transfer timeout");
        waitUntil([&] { return reply->isFinished(); }, "the native transfer timer did not abort an idle reply");
        require(reply->error() != QNetworkReply::NoError, "an incomplete response fails at the transfer timeout");
        waitUntil([&] { return server.closed == 1; }, "the native timeout closed its connection");
        reply->deleteLater();
    }
    {
        FileServer server(QByteArray(4096, 'x'));
        server.drip = true;
        QNetworkAccessManager network;
        network.setProxy(QNetworkProxy::NoProxy);
        QNetworkRequest request(server.url());
        Spool::Http::configure(request, 10000);
        auto *reply = network.get(request);
        int reads = 0;
        QObject::connect(reply, &QIODevice::readyRead, reply, [&] {
            ++reads;
            reply->readAll();
        });
        Spool::Http::watchDownloadStall(reply, 3000);
        waitUntil([&] { return reads > 0; }, "the drip feed began before arming the wall deadline");
        const int readsBeforeDeadline = reads;
        Spool::Http::abortAfter(reply, 1000);
        waitUntil([&] { return reply->isFinished(); }, "a drip feed must stop at the wall deadline");
        require(reads > readsBeforeDeadline
                && Spool::Http::failure(reply) == QStringLiteral("The network request timed out."),
            "data progress does not reset the wall deadline, and the timeout has a safe message");
        waitUntil([&] { return server.closed == 1; }, "wall timeout closed the drip feed socket");
        reply->deleteLater();
    }
    {
        FileServer server("abcd");
        server.stallAfter = 1;
        QNetworkAccessManager network;
        network.setProxy(QNetworkProxy::NoProxy);
        RangedDownload download(&network, QNetworkRequest(server.url()), path);
        int completions = 0;
        QObject::connect(&download, &RangedDownload::finished, &download, [&] { ++completions; });
        download.start();
        waitUntil([&] { return download.receivedBytes() == 1; }, "the cancellation fixture got no partial body");
        download.abort();
        waitUntil([&] { return server.closed == 1; }, "cancelling a live range closes its socket");
        waitUntil([&] { return network.findChildren<QNetworkReply *>().isEmpty(); },
            "cancelling a live range releases its reply");
        require(completions == 0 && server.requests.size() == 1, "cancellation neither completes nor retries");
    }
    return 0;
} catch (const std::runtime_error& error) {
    std::cerr << "spool-test-require: " << error.what() << '\n';
    return 1;
}
