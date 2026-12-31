#include "app/ArtworkService.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/ArtworkScheduling.h"
#include "common/HomeNetwork.h"
#include "player/MpvCore.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QHostAddress>
#include <QHttp1Configuration>
#include <QImage>
#include <QMutex>
#include <QNetworkProxy>
#include <QPointer>
#include <QQuickImageResponse>
#include <QRandomGenerator>
#include <QSemaphore>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
#include <clocale>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <random>
#include <source_location>
#include <vector>

using namespace Spool;

namespace {

void require(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << "spool-test-require: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

ArtworkRenderRequest poster(int id, int origin)
{
    return { id, QUrl(QStringLiteral("https://origin%1.invalid/%2.png").arg(origin).arg(id)), id * 1000,
        QString::number(id), QByteArrayLiteral("X-Fixture: value") };
}

void renderCancellation()
{
    ArtworkRenderQueue queue;
    for (int id = 1; id <= 10000; ++id)
        queue.enqueue(poster(id, 0));
    queue.enqueue(poster(10001, 1));
    require(queue.cancel(1) && queue.cancel(5000) && queue.cancel(10000), "cancel head, middle and tail by ID");
    require(!queue.cancel(5000) && !queue.cancel(-1), "repeated and unknown cancellations are harmless");
    int inspected = 0;
    const auto next = queue.takeNext([&](const QString& origin) {
        ++inspected;
        return origin == QStringLiteral("https://origin1.invalid");
    });
    require(next && next->requestId == 10001 && inspected == 2,
        "inspect only two origin heads, bypassing thousands of blocked posters");
    require(next->key == QStringLiteral("10001") && next->queuedNs == 10001000
            && next->headers == QByteArrayLiteral("X-Fixture: value"),
        "scheduling preserves request payload and queue timing");
    require(!queue.cancel(next->requestId), "dispatched request is removed from the cancellation index");
    require(!queue.takeNext([](const QString&) { return false; }), "blocked queues stay queued");
    const auto oldest = queue.takeNext([](const QString&) { return true; });
    require(oldest && oldest->requestId == 2 && queue.size() == 9996, "cancellation preserves FIFO and size");
    queue.clear();
    require(queue.empty() && !queue.cancel(2), "clear drops queues and every cancellation handle");
    queue.enqueue(poster(2, 2));
    require(queue.cancel(2) && queue.empty(), "cleared IDs can be reused and the last origin removed");
}

void openingTitle()
{
    const auto any = [](const QString&) { return true; };
    ArtworkRenderQueue queue;
    queue.enqueue(poster(1, 0));
    auto shared = poster(2, 0);
    shared.itemIds = { QStringLiteral("episode-1"), QStringLiteral("episode-2") };
    queue.enqueue(shared);
    require(!queue.takeNext(any, QStringLiteral("episode-3")), "other pictures wait while a title opens");
    queue.addItems(2, { QStringLiteral("episode-3") });
    queue.addItems(3, { QStringLiteral("episode-3") });
    const auto next = queue.takeNext(any, QStringLiteral("episode-3"));
    require(next && next->requestId == 2, "a queued picture passes for a title that joined it");
    queue.enqueue(shared);
    require(queue.takeNext(any, QStringLiteral("episode-1")).has_value(), "a shared picture passes for each title");
}

void renderFairness()
{
    // Compare against the previous global FIFO scan while capacities change,
    // completions arrive out of order and queued/active requests get cancelled.
    ArtworkRenderQueue queue;
    std::vector<ArtworkRenderRequest> reference;
    std::vector<ArtworkRenderRequest> active;
    int limits[] = { 2, 3, 1, 4 };
    int inFlight[] = { 0, 0, 0, 0 };
    const auto originIndex = [](const ArtworkRenderRequest& request) { return request.url.host().mid(6, 1).toInt(); };
    std::mt19937 random(1357);
    int nextId = 1;
    for (int step = 0; step < 8000; ++step) {
        const unsigned operation = random() % 5;
        if (operation <= 1) {
            const auto request = poster(nextId++, random() % 4);
            queue.enqueue(request);
            reference.push_back(request);
        } else if (operation == 2) {
            const int id = 1 + random() % nextId;
            const auto pending = std::find_if(
                reference.begin(), reference.end(), [id](const auto& request) { return request.requestId == id; });
            require(queue.cancel(id) == (pending != reference.end()), "cancellation matches the reference FIFO");
            if (pending != reference.end())
                reference.erase(pending);
        } else if (operation == 3 && !active.empty()) {
            const size_t index = random() % active.size();
            --inFlight[originIndex(active[index])];
            active.erase(active.begin() + index);
        } else {
            limits[random() % 4] = 1 + random() % 4;
        }
        for (;;) {
            const auto expected = std::find_if(reference.begin(), reference.end(), [&](const auto& request) {
                const int origin = originIndex(request);
                return inFlight[origin] < limits[origin];
            });
            const auto actual = queue.takeNext([&](const QString& key) {
                const int origin = QUrl(key).host().mid(6, 1).toInt();
                return inFlight[origin] < limits[origin];
            });
            require(bool(actual) == (expected != reference.end()), "only origins with capacity dispatch");
            if (!actual)
                break;
            require(actual->requestId == expected->requestId,
                "global FIFO fairness is exact across blocked and unblocked origins");
            ++inFlight[originIndex(*actual)];
            active.push_back(*actual);
            reference.erase(expected);
        }
        require(queue.size() == static_cast<qsizetype>(reference.size()), "every pending request remains indexed");
    }
}

void prefetchWindow()
{
    ArtworkPrefetchQueue queue;
    const auto url = [](int id) { return QUrl(QStringLiteral("https://prefetch.invalid/%1").arg(id)); };
    queue.enqueue(url(0));
    const QUrl active = queue.takeNext();
    // A slow active fetch survives both cap eviction and repeated retargets.
    for (int id = 1; id <= 10000; ++id) {
        queue.enqueue(url(id));
        queue.enqueue(active);
        require(queue.seenCount() <= ArtworkPrefetchQueue::kCapacity, "continuous browsing has bounded memory");
    }
    require(queue.seenCount() == ArtworkPrefetchQueue::kCapacity, "window includes active and pending identities");
    require(queue.head() == url(9874), "oldest waiting prefetches are evicted in favor of the current window");
    queue.retarget();
    queue.enqueue(active);
    require(queue.empty() && queue.seenCount() == 1, "retarget discards waiting work and deduplicates active work");
    queue.enqueue(url(7));
    queue.enqueue(url(7));
    queue.enqueue(url(8));
    require(queue.takeNext() == url(7) && queue.takeNext() == url(8) && queue.empty(),
        "prefetches are deduplicated and dispatch FIFO");
    queue.retarget();
    require(queue.seenCount() == 3, "retarget retains all in-flight identities");
    queue.complete(active);
    queue.complete(url(7));
    queue.complete(url(8));
    require(queue.seenCount() == 0, "completion or abort releases every retained identity");
    queue.enqueue(active);
    require(!queue.empty(), "completed URLs can be prefetched again after memory eviction");
    queue.retarget();
    require(queue.empty() && queue.seenCount() == 0, "cancel with no active work clears the whole window");
}

void deliveryTicks()
{
    ArtworkDeliveryQueue queue;
    std::vector<int> delivered;
    const auto enqueue = [&](int id) { queue.enqueue([&, id] { delivered.push_back(id); }); };
    for (int id = 0; id < 20; ++id) {
        enqueue(id);
        queue.drain();
    }
    require(delivered.size() == 6 && queue.size() == 14, "separate arrivals share the six-delivery tick budget");
    queue.drain();
    require(delivered.size() == 6, "repeated drains cannot reset the budget");
    queue.beginTick();
    queue.drain();
    require(delivered.size() == 12 && queue.size() == 8, "each tick releases at most six more textures");
    queue.beginTick();
    queue.drain();
    queue.beginTick();
    queue.drain();
    require(delivered.size() == 20 && queue.empty(), "partial final tick drains the queue");
    for (int id = 0; id < 20; ++id)
        require(delivered[id] == id, "deliveries preserve FIFO order across ticks");
    // Callbacks may enqueue and drain synchronously (finished signals).
    queue.beginTick();
    int reentrant = 0;
    std::function<void()> callback = [&] {
        if (++reentrant < 9)
            queue.enqueue(callback);
        queue.drain();
    };
    queue.enqueue(callback);
    queue.drain();
    require(reentrant == 6 && queue.size() == 1, "reentrant completions cannot exceed the tick budget");
    queue.beginTick();
    queue.drain();
    require(reentrant == 9 && queue.empty(), "reentrant tail completes on the next tick");

    struct Owner final : QObject {
        ArtworkDeliveryQueue deliveries;
    };
    auto owner = std::make_unique<Owner>();
    owner->deliveries.enqueue([&] { owner.reset(); });
    owner->deliveries.enqueue([] { require(false, "destroying the owner prevents further delivery"); });
    owner->deliveries.drain(owner.get());
    require(!owner, "a delivery callback can destroy the queue owner");
}

void networkHints()
{
    constexpr qint64 day = 86400000;
    const auto point = [](qint64 age, int ttfb, int rate) {
        return QVariantMap { { "updated-at-ms", 2 * day - age }, { "ttfb-ms", ttfb },
            { "ordered-bytes-per-second", rate } };
    };
    const auto hint
        = [](QVariantList samples) { return artworkRoundTripHint({ { "transport-samples", samples } }, 2 * day); };
    require(
        hint({ point(day, 800, 10000000), point(0, 600, 1000000) }) < 0, "old or slow samples do not seed downloads");
    require(hint({ point(0, 800, 10000000), point(0, 400, 8000000) }) == 200,
        "a fast origin uses half the lowest recent first-byte time");
    require(hint({ point(0, 20, 10000000) }) < 0, "local sources keep their normal start");
}

void credentialPolicy()
{
    const QUrl url(QStringLiteral("https://media.invalid/poster.png?size=200"));
    const QUrl alice(QStringLiteral("spool-artwork://alice/poster"));
    const QUrl bob(QStringLiteral("spool-artwork://bob/poster"));
    const QByteArray headers("Authorization: Bearer fixture-a\nX-Fixture: one:two\ninvalid\n:ignored");
    const QString key = artworkCacheKey(alice, url, headers);
    require(key == artworkCacheKey(alice, url, headers), "identical resources have stable memory keys");
    require(key != artworkCacheKey(bob, url, headers) && key != artworkCacheKey(alice, url, "Authorization: other")
            && key != artworkCacheKey(alice, QUrl("https://media.invalid/other.png"), headers)
            && key != artworkCacheKey(alice, url, {}),
        "account, resolved URL and credential changes partition memory cache entries");
    require(!key.contains(QStringLiteral("fixture-a")), "credentials never appear verbatim in memory keys");
    require(artworkCacheKey(url, url, {}) == url.toString(QUrl::FullyEncoded), "public URLs retain cache identity");
    ArtworkByteCache cache(1024);
    cache.insert(key, "alice-image");
    require(cache.get(key) == "alice-image" && cache.get(artworkCacheKey(bob, url, headers)).isEmpty(),
        "same-URL protected bytes cannot cross account partitions");
    cache.clear();
    require(cache.get(key).isEmpty(), "memory release removes protected bytes");
    const auto publicRequest = artworkNetworkRequest(url);
    require(publicRequest.attribute(QNetworkRequest::CacheLoadControlAttribute).toInt() == QNetworkRequest::PreferCache
            && publicRequest.rawHeaderList().empty(),
        "public artwork may reuse URL-only disk cache without credential headers");
    const auto protectedRequest = artworkNetworkRequest(url, headers);
    require(protectedRequest.rawHeader("Authorization") == "Bearer fixture-a"
            && protectedRequest.rawHeader("X-Fixture") == "one:two" && protectedRequest.rawHeaderList().size() == 2,
        "protected requests preserve headers, colon-containing values and ignore malformed lines");
    require(
        protectedRequest.attribute(QNetworkRequest::CacheLoadControlAttribute).toInt() == QNetworkRequest::AlwaysNetwork
            && !protectedRequest.attribute(QNetworkRequest::CacheSaveControlAttribute).toBool(),
        "protected requests bypass both reading and writing the URL-only disk cache");
    require(protectedRequest.attribute(QNetworkRequest::RedirectPolicyAttribute).toInt()
                == QNetworkRequest::UserVerifiedRedirectPolicy
            && protectedRequest.attribute(QNetworkRequest::CookieLoadControlAttribute).toInt()
                == QNetworkRequest::Manual
            && protectedRequest.attribute(QNetworkRequest::CookieSaveControlAttribute).toInt()
                == QNetworkRequest::Manual
            && protectedRequest.attribute(QNetworkRequest::AuthenticationReuseAttribute).toInt()
                == QNetworkRequest::Manual,
        "protected requests require redirect approval and disable shared credentials");
    require(publicRequest.http1Configuration().numberOfConnectionsPerHost() == 32
            && protectedRequest.http1Configuration().numberOfConnectionsPerHost() == 32,
        "HTTP/1 connection ceiling permits adaptive concurrency");
    require(artworkOrigin(QUrl("https://user:password@media.invalid:8443/path?q=1#fragment"))
            == QStringLiteral("https://media.invalid:8443"),
        "origin scheduling ignores path, query, fragment and credentials but keeps port");
}

constexpr int kLatencyMs = 100;

// A slow image server: it answers each GET after a delay, or holds it until
// released, and counts the GETs per image. The start of a name asks for
// something else: "missing-*" images are 404s that still carry an image, as
// servers sending a placeholder do, and "strict-*" ones may not be shown from a
// cache unasked.
class ImageServer final : public QObject {
public:
    explicit ImageServer(bool cacheable = false)
        : m_cacheable(cacheable)
    {
        QImage image(32, 18, QImage::Format_RGB32);
        image.fill(Qt::green);
        QBuffer buffer(&m_png);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        require(m_server.listen(QHostAddress::LocalHost), "image server listens");
        connect(&m_server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *socket = m_server.nextPendingConnection()) {
                ++connections;
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [this, socket] { read(socket); });
            }
        });
    }
    QString url(const QString& name) const
    {
        return QStringLiteral("http://127.0.0.1:%1/%2.png").arg(m_server.serverPort()).arg(name);
    }
    int gets(const QString& name) const
    {
        return m_gets.value(name);
    }
    // Answers for every host through a SOCKS proxy, `ms` away to connect to.
    void standInForAll(int ms)
    {
        m_connectMs = ms;
        QNetworkProxy::setApplicationProxy(
            { QNetworkProxy::Socks5Proxy, QStringLiteral("127.0.0.1"), m_server.serverPort() });
    }
    // Qt repeats a GET whose connection closed underneath it.
    int held() const
    {
        return static_cast<int>(std::count_if(m_held.begin(), m_held.end(), [](const auto& get) { return get.first; }));
    }
    // Hangs up on everybody still waiting for a "silent-*" image.
    void hangUp()
    {
        for (const auto& socket : std::exchange(m_silent, {})) {
            if (socket)
                socket->abort();
        }
    }
    int total() const
    {
        int sum = 0;
        for (int count : m_gets)
            sum += count;
        return sum;
    }
    // Answers every held GET at once, flushed to the socket before returning.
    void release()
    {
        hold = false;
        for (const auto& [socket, name] : std::exchange(m_held, {})) {
            if (socket)
                respond(socket, name);
        }
    }
    void finishStalled()
    {
        require(m_stalled && !m_tail.isEmpty(), "the stalled reply remains open");
        m_stalled->write(m_tail);
        m_tail.clear();
    }
    bool stalled() const
    {
        return !m_tail.isEmpty();
    }
    void stop()
    {
        m_port = m_server.serverPort();
        m_server.close();
    }
    void restart()
    {
        require(m_server.listen(QHostAddress::LocalHost, m_port), "image server restarts");
    }
    bool cut = false;
    int connections = 0;
    int peak = 0;
    bool hold = false;
    // The most GETs it takes at once; it refuses more. Zero takes them all.
    int most = 0;
    // How the body travels, "chunked" or "deflate"; with its length if empty.
    QByteArray encoding;

    void padPictures(int bytes)
    {
        // Noise, which compression cannot shrink below the read buffer.
        QByteArray noise(bytes, Qt::Uninitialized);
        QRandomGenerator(1).generate(noise.begin(), noise.end());
        m_png.append(noise);
    }

private:
    void read(QTcpSocket *socket)
    {
        QByteArray request = socket->property("request").toByteArray() + socket->readAll();
        if (m_connectMs && !socket->property("connected").toBool()) {
            if (request.startsWith(QByteArray("\x05\x01\x00\x03", 4))) {
                socket->setProperty("connected", true);
                QTimer::singleShot(m_connectMs, socket,
                    [socket] { socket->write(QByteArray("\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00", 10)); });
            } else
                socket->write(QByteArray("\x05\x00", 2));
            return;
        }
        for (qsizetype end = request.indexOf("\r\n\r\n"); end >= 0; end = request.indexOf("\r\n\r\n")) {
            QString name = QString::fromLatin1(request.left(end).split(' ').value(1)).mid(1);
            name.chop(4);
            request.remove(0, end + 4);
            ++m_gets[name];
            if (cut) {
                socket->abort();
                return;
            }
            if (name.startsWith(QLatin1String("silent")))
                m_silent.push_back(socket);
            else if (most && m_open >= most)
                socket->write("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n");
            else if (hold) {
                m_held.push_back({ socket, name });
                peak = std::max(peak, held());
            } else {
                ++m_open;
                QTimer::singleShot(kLatencyMs, this, [this, socket = QPointer(socket), name] {
                    --m_open;
                    if (socket)
                        respond(socket, name);
                });
            }
        }
        socket->setProperty("request", request);
    }
    void respond(QTcpSocket *socket, const QString& name)
    {
        const QByteArray status = name.startsWith(QLatin1String("missing")) ? QByteArrayLiteral("404 Not Found")
                                                                            : QByteArrayLiteral("200 OK");
        QByteArray body = m_png;
        QByteArray framing;
        if (name.startsWith(QLatin1String("moved"))) {
            socket->write(
                "HTTP/1.1 302 Found\r\nLocation: /large-" + name.toLatin1() + ".png\r\nContent-Length: 0\r\n\r\n");
            return;
        }
        if (name.startsWith(QLatin1String("empty"))) {
            socket->write("HTTP/1.1 204 No Content\r\n\r\n");
            return;
        }
        if (name.startsWith(QLatin1String("cut"))) {
            socket->write("HTTP/1.1 200 OK\r\nContent-Length: 900000\r\n\r\n" + QByteArray(400000, 'x'));
            socket->disconnectFromHost();
            return;
        }
        if (name.startsWith(QLatin1String("large")))
            body += QByteArray(300 * 1024, '\0');
        if (encoding == "chunked") {
            framing = "Transfer-Encoding: chunked\r\n";
            body.clear();
            for (qsizetype at = 0; at < m_png.size(); at += 16 * 1024) {
                const QByteArray chunk = m_png.mid(at, 16 * 1024);
                body += QByteArray::number(chunk.size(), 16) + "\r\n" + chunk + "\r\n";
            }
            body += "0\r\n\r\n";
        } else if (encoding == "deflate") {
            body = qCompress(m_png).mid(4); // Without Qt's own length in front.
            framing = "Content-Encoding: deflate\r\n";
        }
        if (encoding != "chunked")
            framing += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
        const QByteArray response = "HTTP/1.1 " + status + "\r\nContent-Type: image/png\r\n" + framing
            + (!m_cacheable                                    ? "Cache-Control: no-store\r\n"
                    : name.startsWith(QLatin1String("strict")) ? "Cache-Control: max-age=31536000, Must-Revalidate\r\n"
                                                               : "Cache-Control: public, max-age=31536000\r\n")
            + "\r\n" + body;
        if (name == QLatin1String("stalled")) {
            m_stalled = socket;
            m_tail = response.right(128 * 1024);
            socket->write(response.first(response.size() - m_tail.size()));
        } else
            socket->write(response);
        socket->flush();
    }

    quint16 m_port = 0;
    int m_connectMs = 0;
    int m_open = 0;
    std::vector<QPointer<QTcpSocket>> m_silent;
    QPointer<QTcpSocket> m_stalled;
    QByteArray m_tail;
    QTcpServer m_server;
    QByteArray m_png;
    bool m_cacheable;
    QHash<QString, int> m_gets;
    std::vector<std::pair<QPointer<QTcpSocket>, QString>> m_held;
};

void pump(int ms)
{
    SpoolTests::waitForEvent([] { return false; }, ms);
}

struct Responses {
    std::vector<QQuickImageResponse *> list;
    std::shared_ptr<int> finished = std::make_shared<int>(0);
    QQuickImageResponse *operator[](size_t index) const
    {
        return list[index];
    }
};

Responses request(ArtworkService& service, const QStringList& urls)
{
    Responses responses;
    for (const QString& url : urls) {
        QQuickImageResponse *response = service.requestImageResponse(url, QSize(32, 18));
        response->setObjectName(QUrl(url).fileName());
        QObject::connect(response, &QQuickImageResponse::finished, response, [response, finished = responses.finished] {
            response->setObjectName(QString());
            ++*finished;
        });
        responses.list.push_back(response);
    }
    return responses;
}

// Waits for every response, then returns their errors and frees them.
QStringList finish(const Responses& responses, std::source_location where = std::source_location::current())
{
    if (!SpoolTests::waitForEvent([&] { return *responses.finished == static_cast<int>(responses.list.size()); })) {
        QStringList pending;
        for (const auto *response : responses.list) {
            if (!response->objectName().isEmpty())
                pending.append(response->objectName());
        }
        std::cerr << "spool-test-require: unfinished artwork at " << where.function_name() << " line " << where.line()
                  << ": " << pending.join(", ").toStdString() << '\n';
        std::exit(EXIT_FAILURE);
    }
    QStringList errors;
    for (QQuickImageResponse *response : responses.list) {
        errors.push_back(response->errorString());
        delete response;
    }
    return errors;
}

// Returns once the worker has been idle for a while: nothing open, no GET arriving.
void settle(ArtworkService& service, const ImageServer& server)
{
    for (int seen = -1; seen != server.total();) {
        seen = server.total();
        require(SpoolTests::waitForEvent([&] { return !service.fetching(); }), "artwork fetching settles");
        pump(3 * kLatencyMs);
    }
}

// Hold responses instead of racing a clock. HTTP/1.1 has to open a socket
// per simultaneous GET, then reuse the same set for a second screen.
void parallelPictures()
{
    ImageServer server;
    ImageServer probe;
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    service.setDownloadLimit(12);
    for (int page = 0; page < 2; ++page) {
        server.hold = true;
        QStringList urls;
        for (int i = 0; i < 24; ++i)
            urls << server.url(QString::number(page * 24 + i));
        const auto responses = request(service, urls);
        for (int batch = 0; batch < 2; ++batch) {
            SpoolTests::waitUntil([&] { return server.held() == 12; }, "twelve simultaneous picture requests");
            // On loopback a complete reply can reach Qt before it returns from writing the GET.
            // Qt can then try to read it twice and close the idle socket. A GET to another origin
            // proves the same HTTP thread has finished writing all twelve.
            probe.hold = true;
            const auto check = request(service, { probe.url(QString::number(page * 2 + batch)) });
            SpoolTests::waitUntil([&] { return probe.held() == 1; }, "the HTTP thread has sent the batch");
            server.release();
            server.hold = true;
            probe.release();
            require(finish(check).first().isEmpty(), "the probe arrives");
        }
        require(finish(responses).count(QString()) == urls.size(), "both batches of pictures arrive");
        require(server.peak == 12 && server.connections == 12, "fixed downloads use and reuse twelve connections");
    }
}

void stalledPicture()
{
    ImageServer server;
    server.padPictures(400 * 1024);
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    service.setDownloadLimit(4);
    const auto slow = request(service, { server.url("stalled") });
    SpoolTests::waitUntil([&] { return server.stalled(); }, "the first picture has sent over 128 KiB");
    const auto others = request(service, { server.url("a"), server.url("b"), server.url("c") });
    require(SpoolTests::waitForEvent([&] { return *others.finished == 3 || *slow.finished; }, 10000) && !*slow.finished,
        "one stalled large picture cannot block three others within budget");
    require(finish(others).count(QString()) == 3, "all three large pictures decode");
    server.finishStalled();
    require(finish(slow).first().isEmpty(), "the first large picture can still finish");
}

void largePictures()
{
    ImageServer server;
    server.padPictures(512 * 1024);
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    service.setDownloadLimit(32);
    QStringList urls;
    for (int i = 0; i < 36; ++i)
        urls << server.url(QString::number(i));
    require(finish(request(service, urls)).count(QString()) == urls.size(),
        "oversized posters share the byte budget and unblock queued work");
}

// Qt tells of less than a full read buffer for these, however much waits.
void encodedPictures(const QByteArray& encoding)
{
    ImageServer server;
    server.encoding = encoding;
    server.padPictures(512 * 1024);
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    const auto pictures = request(service, { server.url("a"), server.url("b") });
    require(finish(pictures).count(QString()) == 2, "large pictures arrive without a declared length or compressed");
}

// Two servers behind one budget: whatever the first leaves open, the second
// still gets its turn.
void hangingServer()
{
    ImageServer server;
    server.standInForAll(1);
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    service.setDownloadLimit(32);
    QStringList silent;
    for (int i = 0; i < 40; ++i)
        silent << QStringLiteral("http://asleep.invalid/silent-%1.png").arg(i);
    const auto waiting = request(service, silent);
    SpoolTests::waitUntil([&] { return server.total() == 32; }, "a server that does not answer holds 32 downloads");
    const auto others = request(
        service, { "http://awake.invalid/a.png", "http://awake.invalid/b.png", "http://awake.invalid/c.png" });
    require(SpoolTests::waitForEvent([&] { return *others.finished == 3; }, 10000),
        "a server that hangs does not hold up another server's pictures");
    require(finish(others).count(QString()) == 3, "they arrive");
    service.cancelRequests();
    finish(waiting);
}

void interruptedPicture(bool cut)
{
    ImageServer server;
    const QString url = server.url(QStringLiteral("poster"));
    if (cut)
        server.cut = true;
    else
        server.stop();
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    int attempts = 0;
    QObject::connect(&service, &ArtworkService::fetchingChanged, &service, [&](bool active) {
        if (!active && ++attempts == 1) {
            if (cut)
                server.cut = false;
            else
                server.restart();
        }
    });
    require(
        finish(request(service, { url, url })).count(QString()) == 2, "both tiles recover when the server comes back");
    require(attempts == 2, "the tiles share one extra attempt");
}

void recoveryNotice()
{
    ImageServer server;
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    QStringList retries;
    QObject::connect(
        &service, &ArtworkService::retryPicture, &service, [&](const QString& url) { retries.append(url); });
    const auto missing = server.url(QStringLiteral("missing-permanent"));
    const auto empty = server.url(QStringLiteral("empty-permanent"));
    require(!finish(request(service, { missing, empty })).contains(QString()), "permanent failures settle");
    service.setOffline(true);
    const auto url = server.url(QStringLiteral("returning"));
    require(!finish(request(service, { url })).first().isEmpty(), "a live picture misses the offline cache");
    service.setOffline(false);
    require(SpoolTests::waitForEvent([&] { return !retries.isEmpty(); }), "a failed picture hears of recovery");
    require(retries == QStringList { url }, "only the connection failure is offered again");
    // Its server is back only now, and says so within the pause.
    retries.clear();
    service.retryFailed();
    require(SpoolTests::waitForEvent([&] { return !retries.isEmpty(); }) && retries == QStringList { url },
        "a recovery during the pause offers the picture once the pause ends");
    require(finish(request(service, { url })).first().isEmpty(), "the original picture can now load");
}

void unreachableServer()
{
    ImageServer server;
    QStringList urls;
    for (int i = 0; i < 60; ++i)
        urls << server.url(QString::number(i));
    // Windows retries a closed port for seconds per connection. Drop
    // each GET instead. interruptedPicture(false) covers a closed port.
    server.cut = true;
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    service.setDownloadLimit(1);
    int attempts = 0;
    QObject::connect(&service, &ArtworkService::fetchingChanged, &service, [&](bool active) {
        if (active)
            ++attempts;
    });
    require(finish(request(service, urls)).count(QString()) == 0, "the server stays down");
    require(attempts == urls.size() + 1, "a dead server gets only one more connection for the whole page");

    server.cut = false;
    const int before = server.total();
    service.setOffline(true);
    require(!finish(request(service, { urls.first() })).first().isEmpty() && server.total() == before,
        "offline artwork only looks in the cache");
    service.setOffline(false);
    require(finish(request(service, { urls.first() })).first().isEmpty() && server.total() == before + 1,
        "a fresh request can reach the server again");
}

// A distant server that takes ten downloads at once is asked for 32 at first.
void refusingServer()
{
    ImageServer server;
    server.standInForAll(300);
    server.most = 10;
    ArtworkService service(QString(), 0, 24 * 1024 * 1024, 1, nullptr);
    QStringList urls;
    for (int i = 0; i < 48; ++i)
        urls << QStringLiteral("http://strict.invalid/%1.png").arg(i);
    require(finish(request(service, urls)).count(QString()) == urls.size(),
        "pictures refused for being too many at once are asked for again");
}

// A scroll retires a row while the system is still routing its first picture.
void scrollPastProxy()
{
    ImageServer server;
    server.standInForAll(1);
    class Proxy final : public QNetworkProxyFactory {
    public:
        QNetworkProxy route = QNetworkProxy::applicationProxy();
        QSemaphore started, resume;
        std::atomic_int passed = 0;

        QList<QNetworkProxy> queryProxy(const QNetworkProxyQuery& query) override
        {
            if (query.url().path().startsWith(QStringLiteral("/old")) && ++passed == 1) {
                started.release();
                resume.tryAcquire(1, SpoolTests::kHangGuardMs);
            }
            return { route };
        }
    };
    auto *proxy = new Proxy;
    QNetworkProxyFactory::setApplicationProxyFactory(proxy);
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    const auto old = request(service, { "http://scroll.invalid/old1.png", "http://scroll.invalid/old2.png" });
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    require(proxy->started.tryAcquire(1, SpoolTests::kHangGuardMs), "the first poster asks for a proxy");
    service.cancelRequests();
    service.setDownloadLimit(2);
    SpoolTests::waitUntil([&] { return !service.downloadStatus().isEmpty(); }, "the worker processed the scroll");
    proxy->resume.release();
    finish(old);
    require(finish(request(service, { "http://scroll.invalid/new1.png", "http://scroll.invalid/new2.png" }))
                .count(QString())
            == 2,
        "the next row loads");
    require(proxy->passed == 1, "cancelled posters leave no more proxy questions ahead of the next row");
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
}

// Far away, what a scroll leaves behind finishes: the next screen finds the
// connections open, and a look back finds the pictures.
void scrollKeepsConnections()
{
    ImageServer server;
    server.standInForAll(2000);
    ArtworkService service(QString(), 0, 24 * 1024 * 1024, 1, nullptr);
    const auto screen = [](int page) {
        QStringList urls;
        for (int i = 0; i < 16; ++i)
            urls << QStringLiteral("http://distant.invalid/%1-%2.png").arg(page).arg(i);
        return urls;
    };
    finish(request(service, { "http://distant.invalid/first.png" }));
    // The first connection measured the distance, and what was sent within twice
    // that is kept. The others open at once, which leaves a busy machine the time.
    server.standInForAll(1);
    server.hold = true;
    const auto passed = request(service, screen(1));
    SpoolTests::waitUntil([&] { return server.held() == 16; }, "a screen is on its way");
    // The server has each request before the service hears that it was sent, and
    // until then a scroll drops it.
    pump(5 * kLatencyMs);
    for (QQuickImageResponse *response : passed.list)
        response->cancel();
    finish(passed);
    server.release();
    require(finish(request(service, screen(2))).count(QString()) == 16 && server.connections == 16,
        "the next screen uses the connections of the one scrolled past");
    require(finish(request(service, screen(1))).count(QString()) == 16 && server.total() == 33,
        "a look back needs no new downloads");
}

// The smallest budget has room for 32 posters. With a byte of it never given
// back there would be room for fewer ever after, with a picture given back
// twice for more.
void requireWholeBudget(ArtworkService& service, ImageServer& server, const QStringList& urls)
{
    service.setDownloadLimit(32);
    server.hold = true;
    const auto responses = request(service, urls);
    require(SpoolTests::waitForEvent([&] { return server.held() >= 32; }, 10000),
        "the whole budget is free again once everything has settled");
    pump(kLatencyMs);
    require(server.held() == 32, "no more than the budget is free");
    server.release();
    require(finish(responses).count(QString()) == urls.size(), "pictures still arrive");
}

// A local file still ends after its tile is gone. The room it held must reach
// the pictures that wait by then.
void cancelledFiles()
{
    QTemporaryDir directory;
    QStringList files;
    for (int i = 0; i < 40; ++i) {
        QFile file(directory.filePath(QStringLiteral("%1.png").arg(i)));
        require(file.open(QIODevice::WriteOnly) && file.write("x") == 1, "a local picture");
        files << QUrl::fromLocalFile(file.fileName()).toString();
    }
    ImageServer server;
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    service.setDownloadLimit(32);
    QStringList urls;
    for (int i = 0; i < 40; ++i)
        urls << server.url(QStringLiteral("after-%1").arg(i));
    // A long list keeps the network thread busy until all of this is asked for,
    // so that the files end after the last request.
    service.prefetch(QStringList(20000, server.url(QStringLiteral("ahead"))));
    const auto gone = request(service, files);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
    service.cancelRequests();
    requireWholeBudget(service, server, urls);
    finish(gone);
}

// What viewers, servers and the system do to pictures, at random.
void budgetComesBack(quint32 seed)
{
    QRandomGenerator random(seed);
    QTemporaryDir directory;
    ImageServer server(true);
    server.standInForAll(100);
    QFile picture(directory.filePath(QStringLiteral("local.png")));
    require(picture.open(QIODevice::WriteOnly) && picture.write(QByteArray(200 * 1024, 'x')) > 0, "a local picture");
    picture.close();
    auto service = std::make_unique<ArtworkService>(
        directory.filePath(QStringLiteral("cache")), 8 * 1024 * 1024, 4 * 1024 * 1024, 1, nullptr);
    const QStringList moods { "", "", "", "large-", "large-", "missing-", "moved-", "empty-", "cut-", "silent-" };
    const auto someUrl = [&] {
        if (random.bounded(20) == 0)
            return QUrl::fromLocalFile(picture.fileName()).toString();
        return QStringLiteral("http://%1.invalid/%2%3.png")
            .arg(random.bounded(2) ? "one" : "two", moods[random.bounded(moods.size())])
            .arg(random.bounded(60));
    };
    std::vector<QPointer<QQuickImageResponse>> shown;
    for (int step = 0; step < 500; ++step) {
        const int action = random.bounded(100);
        if (action < 50) {
            for (QQuickImageResponse *response : request(*service, { someUrl(), someUrl(), someUrl() }).list)
                shown.push_back(response);
            if (random.bounded(4) == 0) // The same picture in two tiles.
                shown.push_back(request(*service, { someUrl() }).list.front());
        } else if (action < 75 && !shown.empty()) {
            // A row leaves the screen after a busy frame, so replies wait for
            // tiles that go. Some tiles go without a word.
            QThread::msleep(random.bounded(20));
            const size_t row = std::min<size_t>(shown.size(), 1 + random.bounded(12));
            for (size_t i = 0; i < row; ++i) {
                if (shown[i] && random.bounded(8))
                    shown[i]->cancel();
                if (shown[i])
                    shown[i]->deleteLater();
            }
            shown.erase(shown.begin(), shown.begin() + row);
        } else if (action < 82)
            service->prefetch({ someUrl(), someUrl(), someUrl(), someUrl() }, random.bounded(2));
        else if (action < 85)
            service->cancelPrefetches();
        else if (action < 88)
            service->releaseMemory(random.bounded(2));
        else if (action < 90)
            service->clearCache();
        else if (action < 91)
            service->cancelRequests();
        else if (action < 93)
            service->setMetered(random.bounded(2));
        else if (action < 95)
            service->setDownloadLimit(random.bounded(2) * 32);
        else if (action < 96)
            server.hangUp();
        else if (action < 98)
            server.most = random.bounded(2) * 6;
        else
            server.encoding = QList<QByteArray> { "", "chunked", "deflate" }[random.bounded(3)];
        pump(random.bounded(12));
    }
    for (const auto& response : shown) {
        if (response) {
            response->cancel();
            response->deleteLater();
        }
    }
    service->cancelPrefetches();
    SpoolTests::waitUntil(
        [&] {
            server.hangUp();
            return !service->fetching() && service->outstandingRequests() == 0;
        },
        "everything asked for settles");

    server.encoding.clear();
    server.most = 0;
    service->clearCache();
    // From servers not asked before: Qt never uses a connection again whose
    // request was cancelled while Qt connected anew to repeat it.
    QStringList urls;
    for (int i = 0; i < 24; ++i)
        urls << QStringLiteral("http://three.invalid/after-%1.png").arg(i)
             << QStringLiteral("http://four.invalid/after-%1.png").arg(i);
    requireWholeBudget(*service, server, urls);

    // Quitting in the middle of it.
    const auto last = request(*service, { someUrl(), someUrl(), someUrl(), someUrl(), someUrl(), someUrl() });
    pump(random.bounded(150));
    service.reset();
    finish(last);
}

void playbackBudget()
{
    ImageServer server(false);
    server.padPictures(1024 * 1024);
    ArtworkService service({}, 0, 16 * 1024 * 1024, 1, nullptr);
    auto render = [&](int index) {
        const auto url = server.url(QStringLiteral("poster-%1").arg(index));
        require(finish(request(service, { url })).first().isEmpty(), "poster renders");
    };
    for (int i = 0; i < 9; ++i)
        render(i);
    service.setVideoExpanded(true);
    render(0);
    require(server.total() == 9, "a roomy device keeps the browsing budget");
    service.setVideoExpanded(false);
    service.setLowMemory(true);
    service.setVideoExpanded(true);
    render(8);
    require(server.total() == 9, "the newest poster stays warm");
    render(1);
    require(server.total() == 10, "expanded video evicts the oldest poster");
    service.setVideoExpanded(false);
    render(0);
    for (int i = 1; i < 10; ++i)
        render(i);
    const int requests = server.total();
    render(0);
    require(server.total() == requests, "leaving video restores the browsing budget");
}

void clearPictures()
{
    QTemporaryDir directory;
    require(directory.isValid(), "picture cache has an isolated directory");
    ImageServer server(true);
    ArtworkService service(directory.path(), 8 * 1024 * 1024, 4 * 1024 * 1024, 1, nullptr);
    const auto url = server.url("remembered");
    const auto cached = [&] {
        QDirIterator files(directory.path(), QDir::Files, QDirIterator::Subdirectories);
        return files.hasNext();
    };
    require(finish(request(service, { url })).first().isEmpty() && cached(), "the picture reaches disk");
    service.clearCache();
    SpoolTests::waitUntil([&] { return !cached(); }, "the last viewer's picture is gone");
    require(finish(request(service, { url })).first().isEmpty() && server.total() == 2,
        "the next viewer must fetch the picture again");
}

// A page load: the controller prefetches the first screen, and its delegates
// ask for the same posters while those prefetches are on their way.
void pageLoadFetchesOnce(bool diskCache)
{
    QTemporaryDir directory;
    ImageServer server(diskCache);
    ArtworkService service(directory.path(), diskCache ? 8 * 1024 * 1024 : 0, 4 * 1024 * 1024, 1, nullptr);
    QStringList page;
    for (int index = 0; index < 10; ++index)
        page << server.url(QStringLiteral("page-%1").arg(index));
    service.prefetch(page);
    require(SpoolTests::waitForEvent([&] { return server.total() > 0; }), "the first screen is prefetched");
    const QStringList errors = finish(request(service, page));
    require(errors.count(QString()) == page.size(), "every poster on the page renders");
    settle(service, server);
    std::cout << "artwork-service: page load with the disk cache " << (diskCache ? "on" : "off") << ": "
              << server.total() << " GETs for 10 posters\n";
    require(server.total() == page.size(), "a page load fetches each poster once, though prefetch and render ask");
}

// On the TV ImageCard sets `cache: false`, so Qt's pixmap cache does not
// merge two delegates showing one poster: both requests reach the service.
void twinsShareOneFetch()
{
    ImageServer server;
    server.hold = true;
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    const QString url = server.url(QStringLiteral("twin"));
    const auto responses = request(service, { url, url, url });
    require(SpoolTests::waitForEvent([&] { return server.total() > 0 && service.outstandingRequests() == 3; }),
        "the poster is requested");
    pump(kLatencyMs);
    responses[0]->cancel();
    pump(kLatencyMs);
    server.release();
    const QStringList errors = finish(responses);
    require(errors[1].isEmpty() && errors[2].isEmpty(), "cancelling one waiter keeps the response the others share");
    require(server.gets(QStringLiteral("twin")) == 1, "one poster shown three times at once is fetched once");
}

// Tiles sharing a fetch that fails all hear of the failure, from one GET.
void twinsShareOneFailure()
{
    ImageServer server;
    server.hold = true;
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    const QString url = server.url(QStringLiteral("missing-twin"));
    const auto responses = request(service, { url, url, url });
    require(SpoolTests::waitForEvent([&] { return server.total() > 0 && service.outstandingRequests() == 3; }),
        "the missing poster is requested");
    server.release();
    const QStringList errors = finish(responses);
    require(errors.count(QString()) == 0, "every tile waiting on a failed fetch hears of the failure");
    require(server.gets(QStringLiteral("missing-twin")) == 1, "a missing poster shown three times is fetched once");
}

// A tile that joins a prefetch and then goes away gives its download slot
// back: with one download at a time, the next tile does not wait for a
// prefetch nobody is looking at.
void cancelledJoinReleasesItsSlot()
{
    ImageServer server;
    server.hold = true;
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    service.setDownloadLimit(1);
    const QString prefetched = server.url(QStringLiteral("prefetched"));
    service.prefetch({ prefetched });
    require(SpoolTests::waitForEvent([&] { return server.total() == 1; }), "the poster is prefetched");
    const auto joined = request(service, { prefetched });
    require(SpoolTests::waitForEvent([&] { return service.outstandingRequests() == 1; }), "a tile joins the prefetch");
    joined[0]->cancel();
    finish(joined);
    const auto next = request(service, { server.url(QStringLiteral("next")) });
    require(SpoolTests::waitForEvent([&] { return server.gets(QStringLiteral("next")) == 1; }, 10000),
        "a cancelled tile's slot goes to the next tile, not to the prefetch it had joined");
    server.release();
    require(finish(next)[0].isEmpty(), "the next tile renders");
}

// A tile that becomes visible while its poster is being prefetched waits for
// that prefetch, and keeps it when the other prefetches are cancelled.
void renderJoinsPrefetch()
{
    ImageServer server;
    server.hold = true;
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    const QString url = server.url(QStringLiteral("visible"));
    service.prefetch({ url });
    require(SpoolTests::waitForEvent([&] { return server.total() == 1; }), "the poster is prefetched");
    const auto responses = request(service, { url });
    require(SpoolTests::waitForEvent([&] { return service.outstandingRequests() == 1; }), "the tile asks for it");
    service.cancelPrefetches();
    pump(kLatencyMs);
    server.release();
    const QStringList errors = finish(responses);
    require(errors[0].isEmpty(), "cancelling prefetches keeps the one a visible tile waits for");
    require(server.gets(QStringLiteral("visible")) == 1, "the tile uses its prefetch rather than fetching again");
}

// The tile is cancelled before the worker hears of it, while the response is
// arriving: what arrived is kept for when the tile returns, if it is an image.
int getsAfterLateCancel(const QString& name)
{
    ImageServer server;
    server.hold = true;
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    const QString url = server.url(name);
    const auto responses = request(service, { url });
    require(
        SpoolTests::waitForEvent([&] { return server.total() == 1 && service.fetching(); }), "the poster is requested");
    responses[0]->cancel();
    server.release();
    // Only the service's own events run meanwhile, so the cancellation stays
    // queued at the tile until the worker says that it has the response.
    for (QDeadlineTimer guard(SpoolTests::kHangGuardMs); service.fetching(); QThread::msleep(1)) {
        require(!guard.hasExpired(), "the worker receives the response");
        QCoreApplication::sendPostedEvents(&service, QEvent::MetaCall);
    }
    finish(responses);
    finish(request(service, { url }));
    QStringList urls;
    for (int i = 0; i < 40; ++i)
        urls << server.url(QStringLiteral("after-%1").arg(i));
    requireWholeBudget(service, server, urls);
    return server.gets(name);
}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
// The film leads to a pipe that nothing comes out of, as from a folder that does
// not answer.
void quitsWhileAThumbnailHangs()
{
    std::setlocale(LC_NUMERIC, "C");
    QTemporaryDir directory;
    const QByteArray pipe = QFile::encodeName(directory.filePath(QStringLiteral("pipe")));
    QFile film(directory.filePath(QStringLiteral("film.mkv")));
    require(::mkfifo(pipe.constData(), 0600) == 0 && film.open(QIODevice::WriteOnly)
            && film.write("# mpv EDL v0\n" + pipe + '\n') > 0,
        "a film is in a folder that does not answer");
    film.close();
    auto service = std::make_unique<ArtworkService>(
        directory.filePath(QStringLiteral("cache")), 1024 * 1024, 1024 * 1024, 1, nullptr);
    QUrl url = QUrl::fromLocalFile(film.fileName());
    url.setScheme(QStringLiteral("spool-thumbnail"));
    const auto responses = request(*service, { url.toString() });
    int silent = -1;
    SpoolTests::waitUntil([&] { return (silent = ::open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; },
        "the thumbnail opens the film");
    QElapsedTimer clock;
    clock.start();
    service.reset();
    require(clock.elapsed() < 1000, "a thumbnail that hangs does not hold up the end of the app");
    ::close(silent);
    require(MpvCore::threads().waitForDone(SpoolTests::kHangGuardMs), "it ends once the folder answers");
}
#endif

// Pictures at an address somebody else named never reach a device at home.
void strangersPictures()
{
    ImageServer router;
    QHash<QString, int> lookups;
    QList<std::function<void()>> held;
    bool hold = false;
    QMutex mutex;
    HomeNetwork::setLookup([&](const QString& name, QObject *context, std::function<void(const QHostInfo&)> found) {
        QHostInfo info;
        info.setAddresses({ QHostAddress(QStringLiteral("192.168.1.1")) });
        const auto answer = [context, found, info] {
            QMetaObject::invokeMethod(context, [found, info] { found(info); }, Qt::QueuedConnection);
        };
        QMutexLocker locker(&mutex);
        ++lookups[name];
        if (hold)
            held.append(answer);
        else
            answer();
    });
    HomeNetwork::setApprovedServers({});
    ArtworkService service(QString(), 0, 4 * 1024 * 1024, 1, nullptr);
    service.setDownloadLimit(2);
    QStringList reboots { router.url("reboot"), "http://poster.evil.test/a.png" };
    for (const char *host : { "127.1", "2130706433", "0177.0.0.1", "0x7F.1", "0", "127.0.0.1.", "LOCALHOST",
             "[::ffff:127.0.0.1]", "\uff11\uff12\uff17.1" })
        reboots.append(router.url("reboot").replace("127.0.0.1", QString::fromUtf8(host)));
    const auto errors = finish(request(service, reboots));
    require(!errors.contains(QString()) && router.total() == 0 && router.connections == 0
            && lookups.value("poster.evil.test") == 1 && lookups.size() == 1,
        "a device at home gets no request for a picture, by number or by name");

    // Reopen the disk cache with no network. A stored picture needs no name service.
    QTemporaryDir directory;
    require(directory.isValid(), "picture cache has an isolated directory");
    const QString cached = "http://pictures.test/cached.png";
    const QString strict = "http://pictures.test/strict.png";
    ImageServer server(true);
    server.standInForAll(1);
    {
        ArtworkService writer(directory.path(), 8 * 1024 * 1024, 4 * 1024 * 1024, 1, nullptr);
        require(finish(request(writer, { cached, strict })).count(QString()) == 2, "two posters reach disk");
    }
    {
        ArtworkService reader(directory.path(), 8 * 1024 * 1024, 4 * 1024 * 1024, 1, nullptr);
        require(finish(request(reader, { strict })).first().isEmpty(),
            "a stored picture that the server wants checked again does not stay empty");
    }
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    {
        ArtworkService reader(directory.path(), 8 * 1024 * 1024, 4 * 1024 * 1024, 1, nullptr);
        require(finish(request(reader, { cached })).first().isEmpty() && !lookups.contains("pictures.test"),
            "a stored picture never needs a name lookup");
    }
    // Two stalled tiles do not occupy either slot needed to read from disk.
    hold = true;
    ArtworkService reopened(directory.path(), 8 * 1024 * 1024, 4 * 1024 * 1024, 1, nullptr);
    reopened.setDownloadLimit(2);
    const auto waiting = request(reopened, { "http://pictures.test/a", "http://pictures.test/b" });
    require(finish(request(reopened, { cached })).first().isEmpty() && *waiting.finished == 0,
        "a disk hit passes two tiles waiting for DNS");
    // The proxy answers on a thread of its own, so the disk can be faster than
    // the tiles' first question.
    const auto asked = [&] {
        QMutexLocker locker(&mutex);
        return lookups.value("pictures.test");
    };
    SpoolTests::waitUntil([&] { return asked() > 0; }, "the two tiles look up their server");
    pump(50); // A second question would follow at once.
    require(asked() == 1, "the two tiles share an answer");
    reopened.cancelRequests();
    finish(waiting);
    for (const auto& answer : std::exchange(held, {}))
        answer();

    // Cancelling both tiles leaves their shared answer useful for the next one.
    const auto gone = request(service, { "http://slow.evil.test/b.png", "http://slow.evil.test/c.png" });
    SpoolTests::waitUntil(
        [&] {
            QMutexLocker locker(&mutex);
            return held.size() == 1;
        },
        "the two tiles share one lookup");
    service.cancelRequests();
    finish(gone);
    hold = false;
    for (const auto& answer : std::exchange(held, {}))
        answer();
    require(!finish(request(service, { "http://slow.evil.test/d.png" })).first().isEmpty(),
        "the next picture from there still gets its turn");

    HomeNetwork::setApprovedServers({ QUrl(router.url("a")) });
    const int before = lookups.size();
    require(finish(request(service, { router.url("a"), router.url("b") })).count(QString()) == 2
            && lookups.size() == before,
        "the viewer's own server shows its pictures without a lookup");
    HomeNetwork::setLookup({});
}

} // namespace

SPOOL_TEST_MAIN("artwork-service")
{
    QCoreApplication app(argc, argv);
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    scrollPastProxy();
    strangersPictures(); // Leaves this device's servers approved.
    interruptedPicture(true);
    recoveryNotice();
    unreachableServer();
    interruptedPicture(false);
    playbackBudget();
    renderCancellation();
    openingTitle();
    renderFairness();
    prefetchWindow();
    deliveryTicks();
    networkHints();
    credentialPolicy();
    parallelPictures();
    stalledPicture();
    largePictures();
    encodedPictures("chunked");
    encodedPictures("deflate");
    hangingServer();
    refusingServer();
    scrollKeepsConnections();
    cancelledFiles();
    budgetComesBack(1);
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    clearPictures();
    pageLoadFetchesOnce(false);
    pageLoadFetchesOnce(true);
    twinsShareOneFetch();
    renderJoinsPrefetch();
    twinsShareOneFailure();
    cancelledJoinReleasesItsSlot();
    require(getsAfterLateCancel(QStringLiteral("late")) == 1, "bytes fetched for a cancelled tile are kept");
    require(getsAfterLateCancel(QStringLiteral("missing-late")) == 2, "a failed fetch leaves nothing cached");
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    quitsWhileAThumbnailHangs();
#endif
    std::cout << "artwork-service: cancellation, FIFO fairness, bounded prefetch, delivery ticks, credential policy "
                 "and one fetch per poster passed\n";
    return 0;
}
