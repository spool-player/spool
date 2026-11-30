#include "ArtworkService.h"
#include "../common/HttpRequest.h"
#include "../common/TlsTrust.h"
#include "../platform/PlatformSettingsPolicy.h"
#include "ArtworkConcurrency.h"
#include "ArtworkImageProvider.h"
#include "LocalThumbnail.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QHttp1Configuration>
#include <QImageReader>
#include <QJSValue>
#include <QMutexLocker>
#include <QNetworkAccessManager>
#include <QNetworkDiskCache>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QQueue>
#include <QQuickTextureFactory>
#include <QRunnable>
#include <QScopeGuard>
#include <QSet>
#include <QUrlQuery>

#include <chrono>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <utility>

namespace Spool {

namespace {

    // Each completed response becomes a texture upload in the next sync pass;
    // batches of 50+ posters land together, so cap completions per 16 ms tick
    // to keep individual frames short while a batch trickles in.
    constexpr int kMaxDeliveriesPerTick = 6;
    constexpr qint64 kMaxArtworkBytes = 32 * 1024 * 1024;

    qint64 monotonicNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    QSize decodeSizeForRequest(const QSize& sourceSize, const QSize& requestedSize)
    {
        if (!sourceSize.isValid() || !requestedSize.isValid() || requestedSize.width() <= 0
            || requestedSize.height() <= 0)
            return {};
        return sourceSize.scaled(requestedSize, Qt::KeepAspectRatioByExpanding);
    }

#if defined(SPOOL_ARTWORK_ASPECT_DIAGNOSTICS)
    bool shouldLogAspectDiagnostic(const QSize& source, const QSize& requested, const QSize& decoded)
    {
        if (!source.isValid() || !requested.isValid() || !decoded.isValid() || source.width() <= 0
            || source.height() <= 0 || requested.width() <= 0 || requested.height() <= 0)
            return false;

        const double sourceAspect = static_cast<double>(source.width()) / source.height();
        const double requestedAspect = static_cast<double>(requested.width()) / requested.height();
        if (std::abs(sourceAspect - requestedAspect) <= 0.02)
            return false;

        if (requested.width() <= 4 || requested.height() <= 4)
            return true;

        const double horizontalOverscan = static_cast<double>(decoded.width()) / requested.width();
        const double verticalOverscan = static_cast<double>(decoded.height()) / requested.height();
        return std::max(horizontalOverscan, verticalOverscan) > 1.35;
    }
#endif

    QImage decodeArtwork(const QByteArray& bytes, const QSize& requestedSize, QString *error)
    {
        QBuffer buffer;
        buffer.setData(bytes);
        if (!buffer.open(QIODevice::ReadOnly)) {
            *error = QStringLiteral("Could not open artwork buffer");
            return {};
        }

        QImageReader reader(&buffer);
        reader.setAutoTransform(false);
        const QSize scaledSize = decodeSizeForRequest(reader.size(), requestedSize);
        if (scaledSize.isValid()) {
#if defined(SPOOL_ARTWORK_ASPECT_DIAGNOSTICS)
            if (shouldLogAspectDiagnostic(reader.size(), requestedSize, scaledSize)) {
                qWarning() << "artwork: aspect-preserving decode"
                           << "source=" << reader.size() << "requested=" << requestedSize << "decode=" << scaledSize;
            }
#endif
            reader.setScaledSize(scaledSize);
        }
        QImage image = reader.read();
        if (image.isNull())
            *error = reader.errorString();
        return image;
    }

    bool validArtworkUrl(const QUrl& url)
    {
        // Local folders publish generated thumbnails as spool-thumbnail file paths.
        return Http::validUrl(url)
            || (url.isValid() && url.authority().isEmpty()
                && (url.isLocalFile() || url.scheme() == QStringLiteral("qrc")
                    || url.scheme() == QStringLiteral("spool-thumbnail")));
    }

    QString cacheKeyForUrl(const QUrl& url)
    {
        return url.toString(QUrl::FullyEncoded);
    }

    QString originOf(const QUrl& url)
    {
        return url.toString(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment | QUrl::RemoveUserInfo);
    }

    // Qt opens at most six HTTP/1.1 connections to a host unless told
    // otherwise, which would quietly cap the adaptive limit. Connections are
    // opened only as requests need them, so a high ceiling costs nothing.
    void allowConnections(QNetworkRequest& request)
    {
        QHttp1Configuration http1;
        http1.setNumberOfConnectionsPerHost(ArtworkConcurrency::kMaximum);
        request.setHttp1Configuration(http1);
    }

} // namespace

class ArtworkFetchWorker final : public QObject {
public:
    ArtworkFetchWorker(
        QString cacheDirectory, qint64 networkCacheBytes, ArtworkService *service, TlsTrustController *tlsTrust)
        : m_cacheDirectory(std::move(cacheDirectory))
        , m_networkCacheBytes(networkCacheBytes)
        , m_service(service)
        , m_tlsTrust(tlsTrust)
    {
    }

    void fetchRender(int requestId, QUrl url, QString key, QByteArray headers)
    {
        ensureNetwork();
        if (!m_network || !validArtworkUrl(url)) {
            deliverRender(requestId, key, {}, QStringLiteral("Invalid artwork URL"), false);
            return;
        }
        m_renderQueue.enqueue({ requestId, std::move(url), monotonicNs(), std::move(key), std::move(headers) });
        drainRender();
    }

    void cancelRender(int requestId)
    {
        for (auto it = m_renderQueue.begin(); it != m_renderQueue.end();) {
            if (it->requestId == requestId)
                it = m_renderQueue.erase(it);
            else
                ++it;
        }

        QNetworkReply *reply = m_renderReplies.take(requestId);
        if (reply)
            reply->abort();
        drainPrefetch();
    }

    void prefetch(QStringList urls, bool retarget)
    {
        ensureNetwork();
        if (retarget) {
            // Fetches already under way finish; only the waiting ones go.
            m_prefetchQueue.clear();
            m_prefetchSeen.clear();
            for (const QNetworkReply *reply : std::as_const(m_prefetchReplies))
                m_prefetchSeen.insert(cacheKeyForUrl(reply->request().url()));
        }
        for (const QString& urlString : urls) {
            const QUrl url(urlString);
            const QString key = cacheKeyForUrl(url);
            if (!validArtworkUrl(url) || key.isEmpty() || m_prefetchSeen.contains(key))
                continue;
            m_prefetchSeen.insert(key);
            m_prefetchQueue.enqueue(url);
        }
        drainPrefetch();
    }

    void cancelPrefetches()
    {
        m_prefetchQueue.clear();
        m_prefetchSeen.clear();
        const auto replies = m_prefetchReplies;
        for (QNetworkReply *reply : replies) {
            if (reply)
                reply->abort();
        }
    }

    // Zero adapts to each server; anything else is the user's fixed number.
    void setDownloadLimit(int fixed)
    {
        m_fixedLimit = fixed;
        for (Origin& origin : m_origins)
            origin.control.setFixed(fixed);
        publishStatus();
        drainRender();
    }

    QString downloadStatus() const
    {
        QStringList parts;
        for (auto it = m_origins.cbegin(); it != m_origins.cend(); ++it) {
            const ArtworkConcurrency& control = it->control;
            parts.push_back(QStringLiteral("%1 at once%2%3")
                    .arg(control.limit())
                    .arg(control.roundTripMs() >= 0
                            ? QStringLiteral(", about %1 ms away").arg(qRound(control.roundTripMs()))
                            : QString())
                    .arg(control.recentMs() >= 0 ? QStringLiteral(", %1 ms per image").arg(qRound(control.recentMs()))
                                                 : QString()));
        }
        return parts.join(QStringLiteral("; "));
    }

    void cancelAll()
    {
        m_renderQueue.clear();
        cancelPrefetches();
        const auto renderReplies = m_renderReplies;
        for (QNetworkReply *reply : renderReplies) {
            if (reply)
                reply->abort();
        }
    }

private:
    struct RenderRequest {
        int requestId = 0;
        QUrl url;
        qint64 queuedNs = 0;
        QString key;
        QByteArray headers;
    };

    struct Origin {
        ArtworkConcurrency control;
        int inFlight = 0;
        // Per open fetch, the most fetches open to this server at once
        // while it ran: what it shared the server with.
        QHash<int, int> peakOpen;
        // Early round trips: time to first byte of the first fetches.
        int seedSamples = 0;
        double fastestFirstByteMs = -1;
        int lastLoggedLimit = 0;
    };

    Origin& originFor(const QUrl& url)
    {
        const QString key = originOf(url);
        auto found = m_origins.find(key);
        if (found == m_origins.end()) {
            found = m_origins.insert(key, Origin {});
            found->control.setFixed(m_fixedLimit);
        }
        return *found;
    }

    // The ping comes from the first real fetches rather than a request of
    // its own, so the server sees nothing it was not asked for. Those first
    // fetches each open a connection, so their first byte arrives after the
    // TCP and TLS handshakes too -- two to three round trips in all.
    void noteFirstByte(Origin& origin, double firstByteMs)
    {
        if (origin.seedSamples >= 3 || firstByteMs < 0)
            return;
        ++origin.seedSamples;
        origin.fastestFirstByteMs
            = origin.fastestFirstByteMs < 0 ? firstByteMs : std::min(origin.fastestFirstByteMs, firstByteMs);
        const double roundTripMs = origin.fastestFirstByteMs / 2.5;
        origin.control.seed(roundTripMs);
        if (origin.seedSamples == 1)
            qInfo() << "artwork: server round trip about" << qRound(roundTripMs) << "ms, starting at"
                    << origin.control.limit() << "downloads at once";
        publishStatus();
    }

    void noteLimit(Origin& origin)
    {
        const int limit = origin.control.limit();
        if (std::abs(limit - origin.lastLoggedLimit) < 3)
            return;
        origin.lastLoggedLimit = limit;
        qInfo() << "artwork: downloads at once" << limit << "fastest" << qRound(origin.control.fastestMs())
                << "ms recent" << qRound(origin.control.recentMs()) << "ms server parallelism"
                << QString::number(origin.control.serverParallelism(), 'f', 1);
        publishStatus();
    }

    void publishStatus()
    {
        QPointer<ArtworkService> service = m_service;
        QMetaObject::invokeMethod(
            m_service,
            [service, status = downloadStatus()]() mutable {
                if (service)
                    service->setDownloadStatus(std::move(status));
            },
            Qt::QueuedConnection);
    }

    void ensureNetwork()
    {
        if (m_network)
            return;
        m_network = new QNetworkAccessManager(this);
        if (m_tlsTrust)
            m_tlsTrust->attachNetworkAccessManager(m_network, QStringLiteral("Artwork"));
        if (!m_cacheDirectory.isEmpty() && m_networkCacheBytes > 0) {
            QDir().mkpath(m_cacheDirectory);
            auto *diskCache = new QNetworkDiskCache(m_network);
            diskCache->setCacheDirectory(m_cacheDirectory);
            diskCache->setMaximumCacheSize(m_networkCacheBytes);
            m_network->setCache(diskCache);
        }
    }

    QNetworkRequest cachedRequest(const QUrl& url, const QByteArray& headers = {}) const
    {
        QNetworkRequest request(url);
        Http::configure(request, 15000, QNetworkRequest::UserVerifiedRedirectPolicy);
        allowConnections(request);
        if (headers.isEmpty()) {
            request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::PreferCache);
            return request;
        }
        // Qt's disk cache is keyed only by URL, not account/Authorization.
        // Protected previews use the credential-partitioned memory cache and
        // must never forward credentials to a redirected foreign origin.
        request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
        request.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
        for (const QByteArray& line : headers.split('\n')) {
            const auto colon = line.indexOf(':');
            if (colon > 0)
                request.setRawHeader(line.left(colon), line.mid(colon + 1).trimmed());
        }
        return request;
    }

    void trackNetworkReply(QNetworkReply *reply)
    {
        const QString scheme = reply->url().scheme();
        if (scheme != QLatin1String("http") && scheme != QLatin1String("https"))
            return;
        if (++m_networkReplies == 1)
            publishFetching(true);
        connect(reply, &QNetworkReply::finished, this, [this] {
            if (--m_networkReplies == 0)
                publishFetching(false);
        });
    }

    void publishFetching(bool active)
    {
        const QPointer<ArtworkService> service = m_service;
        QMetaObject::invokeMethod(
            m_service,
            [service, active] {
                if (service)
                    service->setFetching(active);
            },
            Qt::QueuedConnection);
    }

    QNetworkReply *get(const QUrl& url, const QByteArray& headers = {})
    {
        QNetworkReply *reply = m_network->get(cachedRequest(url, headers));
        trackNetworkReply(reply);
        Http::verifyRedirects(
            reply, headers.isEmpty() && !url.hasQuery() ? Http::Redirects::Public : Http::Redirects::SameOrigin);
        Http::abortAfter(reply, 30000);
        reply->setReadBufferSize(kMaxArtworkBytes + 1);
        connect(reply, &QNetworkReply::readyRead, reply, [reply] {
            if (reply->bytesAvailable() > kMaxArtworkBytes)
                reply->abort();
        });
        return reply;
    }

    void drainRender()
    {
        ensureNetwork();
        if (!m_network)
            return;
        // Oldest first, skipping requests whose server is at its limit so a
        // slow server never holds up another one's posters.
        for (qsizetype index = 0; index < m_renderQueue.size();) {
            Origin& origin = originFor(m_renderQueue.at(index).url);
            if (origin.inFlight >= origin.control.limit()) {
                ++index;
                continue;
            }
            const RenderRequest request = m_renderQueue.takeAt(index);
            const QString originKey = originOf(request.url);
            ++origin.inFlight;
            origin.peakOpen.insert(request.requestId, 0);
            for (int& peak : origin.peakOpen)
                peak = std::max(peak, origin.inFlight);
            const qint64 fetchStartedNs = monotonicNs();
            QNetworkReply *reply = get(request.url, request.headers);
            m_renderReplies.insert(request.requestId, reply);
            const QString key = request.key;
            auto firstByteNs = std::make_shared<qint64>(-1);
            connect(reply, &QNetworkReply::metaDataChanged, this, [firstByteNs, fetchStartedNs] {
                if (*firstByteNs < 0)
                    *firstByteNs = monotonicNs() - fetchStartedNs;
            });
            connect(reply, &QNetworkReply::finished, this,
                [this, reply, requestId = request.requestId, key, queuedNs = request.queuedNs, fetchStartedNs,
                    originKey, firstByteNs]() {
                    m_renderReplies.remove(requestId);
                    const bool diskCache = reply->attribute(QNetworkRequest::SourceIsFromCacheAttribute).toBool();
                    const qint64 finishedNs = monotonicNs();
                    if (const auto origin = m_origins.find(originKey); origin != m_origins.end()) {
                        const int sharedWith = origin->peakOpen.take(requestId);
                        origin->inFlight = std::max(0, origin->inFlight - 1);
                        // Cache hits and failures say nothing about the network.
                        if (!diskCache && reply->error() == QNetworkReply::NoError) {
                            if (origin->control.automatic())
                                noteFirstByte(*origin, static_cast<double>(*firstByteNs) / 1e6);
                            origin->control.record(static_cast<double>(finishedNs - fetchStartedNs) / 1e6, sharedWith);
                            noteLimit(*origin);
                        }
                    }
                    finishReply(reply,
                        [this, requestId, key, diskCache, queuedNs, fetchStartedNs, finishedNs](
                            QByteArray bytes, QString error) {
                            deliverRender(requestId, key, std::move(bytes), std::move(error), diskCache,
                                std::max<qint64>(0, fetchStartedNs - queuedNs),
                                std::max<qint64>(0, finishedNs - fetchStartedNs));
                        });
                    drainRender();
                    drainPrefetch();
                });
        }
    }

    void drainPrefetch()
    {
        ensureNetwork();
        if (!m_network || !m_renderQueue.isEmpty() || !m_renderReplies.isEmpty())
            return;
        // Speculative fetches get half of what the screen would, and only
        // while it is not waiting on anything.
        const int prefetchLimit = m_prefetchQueue.isEmpty()
            ? 0
            : std::max(2, m_origins.value(originOf(m_prefetchQueue.head())).control.limit() / 2);
        while (m_prefetchReplies.size() < prefetchLimit && !m_prefetchQueue.isEmpty()) {
            const QUrl url = m_prefetchQueue.dequeue();
            const QString key = cacheKeyForUrl(url);
            QNetworkReply *reply = get(url);
            m_prefetchReplies.insert(reply);
            connect(reply, &QNetworkReply::finished, this, [this, reply, key]() {
                m_prefetchReplies.remove(reply);
                m_prefetchSeen.remove(key);
                finishReply(reply, [this, key](QByteArray bytes, QString error) {
                    if (error.isEmpty() && !bytes.isEmpty())
                        deliverPrefetch(key, std::move(bytes));
                });
                drainPrefetch();
            });
        }
    }

    template <typename Callback> void finishReply(QNetworkReply *reply, Callback callback)
    {
        if (!reply) {
            callback({}, QStringLiteral("Network reply disappeared"));
            return;
        }

        const int status = Http::status(reply);
        const bool ok = reply->error() == QNetworkReply::NoError && (status == 0 || (status >= 200 && status < 300));
        QByteArray bytes = ok && reply->isReadable() ? reply->readAll() : QByteArray();
        const QString error = ok ? QString() : Http::failure(reply);
        reply->deleteLater();
        if (ok && bytes.isEmpty())
            callback({}, QStringLiteral("Artwork response was empty"));
        else
            callback(std::move(bytes), error);
    }

    void deliverRender(int requestId, QString key, QByteArray bytes, QString error, bool diskCache, qint64 queueNs = 0,
        qint64 fetchNs = 0)
    {
        QPointer<ArtworkService> service = m_service;
        QMetaObject::invokeMethod(
            m_service,
            [service, requestId, key = std::move(key), bytes = std::move(bytes), error = std::move(error), diskCache,
                queueNs, fetchNs]() mutable {
                if (service)
                    service->handleRenderFetched(
                        requestId, std::move(key), std::move(bytes), std::move(error), diskCache, queueNs, fetchNs);
            },
            Qt::QueuedConnection);
    }

    void deliverPrefetch(QString key, QByteArray bytes)
    {
        QPointer<ArtworkService> service = m_service;
        QMetaObject::invokeMethod(
            m_service,
            [service, key = std::move(key), bytes = std::move(bytes)]() mutable {
                if (service)
                    service->handlePrefetched(std::move(key), std::move(bytes));
            },
            Qt::QueuedConnection);
    }

    QString m_cacheDirectory;
    qint64 m_networkCacheBytes = 0;
    QPointer<ArtworkService> m_service;
    TlsTrustController *m_tlsTrust = nullptr;
    QNetworkAccessManager *m_network = nullptr;
    QQueue<RenderRequest> m_renderQueue;
    QHash<int, QNetworkReply *> m_renderReplies;
    QQueue<QUrl> m_prefetchQueue;
    QSet<QString> m_prefetchSeen;
    QSet<QNetworkReply *> m_prefetchReplies;
    QHash<QString, Origin> m_origins;
    int m_fixedLimit = 0;
    int m_networkReplies = 0;
};

class ArtworkImageResponse final : public QQuickImageResponse {
public:
    ArtworkImageResponse(ArtworkService *service, QUrl url, QSize requestedSize)
        : m_service(service)
        , m_requestedSize(std::move(requestedSize))
    {
        const QPointer<ArtworkImageResponse> self(this);
        QObject *context = service ? static_cast<QObject *>(service) : QCoreApplication::instance();
        if (context && thread() != context->thread())
            moveToThread(context->thread());
        if (service) {
            connect(
                service, &QObject::destroyed, this,
                [this] { finish({}, QStringLiteral("Artwork request unavailable")); }, Qt::QueuedConnection);
        }
        // Source/account resolution and request bookkeeping belong to the GUI
        // thread. Deferring also lets Qt connect finished() before any error.
        QMetaObject::invokeMethod(
            this,
            [self, url = std::move(url)]() mutable {
                if (!self)
                    return;
                if (!self->m_service || self->cancelled()) {
                    self->finish({}, QStringLiteral("Artwork request unavailable"));
                    return;
                }
                const int id = self->m_service->requestImage(std::move(url), self->m_requestedSize, self);
                if (self)
                    self->m_requestId = id;
            },
            Qt::QueuedConnection);
    }

    ~ArtworkImageResponse() override
    {
        m_cancelled->store(true);
    }

    QQuickTextureFactory *textureFactory() const override
    {
        return m_image.isNull() ? nullptr : QQuickTextureFactory::textureFactoryForImage(m_image);
    }

    QString errorString() const override
    {
        return m_error;
    }

    void cancel() override
    {
        m_cancelled->store(true);
        const QPointer<ArtworkImageResponse> self(this);
        QMetaObject::invokeMethod(
            this,
            [self] {
                if (!self)
                    return;
                if (self->m_service && self->m_requestId > 0)
                    self->m_service->cancelRequest(self->m_requestId);
                self->finish({}, QStringLiteral("Cancelled"));
            },
            Qt::QueuedConnection);
    }

    bool cancelled() const
    {
        return m_cancelled->load();
    }

    std::shared_ptr<const std::atomic_bool> cancellation() const
    {
        return m_cancelled;
    }

    QSize requestedSize() const
    {
        return m_requestedSize;
    }

    void finish(QImage image, QString error)
    {
        if (m_finished.exchange(true))
            return;
        if (cancelled() && error.isEmpty())
            error = QStringLiteral("Cancelled");
        m_image = std::move(image);
        m_error = std::move(error);
        emit finished();
    }

private:
    QPointer<ArtworkService> m_service;
    QSize m_requestedSize;
    int m_requestId = 0;
    QImage m_image;
    QString m_error;
    std::shared_ptr<std::atomic_bool> m_cancelled = std::make_shared<std::atomic_bool>(false);
    std::atomic_bool m_finished = false;
};

ArtworkByteCache::ArtworkByteCache(int maximumBytes)
{
    m_cache.setMaxCost(std::max(1, maximumBytes));
}

QByteArray ArtworkByteCache::get(const QString& key)
{
    QMutexLocker locker(&m_mutex);
    const QByteArray *bytes = m_cache.object(key);
    return bytes ? *bytes : QByteArray();
}

void ArtworkByteCache::insert(const QString& key, QByteArray bytes)
{
    if (bytes.isEmpty())
        return;
    auto *stored = new QByteArray(std::move(bytes));
    const int cost = stored->size();
    QMutexLocker locker(&m_mutex);
    m_cache.insert(key, stored, cost);
}

void ArtworkByteCache::clear()
{
    QMutexLocker locker(&m_mutex);
    m_cache.clear();
}

ArtworkService::ArtworkService(QString cacheDirectory, qint64 networkCacheBytes, int byteCacheBytes, int decodeThreads,
    TlsTrustController *tlsTrust, QObject *parent)
    : QObject(parent)
    , m_cacheDirectory(std::move(cacheDirectory))
    , m_networkCacheBytes(networkCacheBytes)
    , m_byteCache(std::make_shared<ArtworkByteCache>(byteCacheBytes))
{
    m_decodePool.setMaxThreadCount(std::max(1, decodeThreads));
    m_decodePool.setExpiryTimeout(30000);
    m_thumbnailPool.setMaxThreadCount(1);
    m_thumbnailPool.setExpiryTimeout(1000);
    m_timingBatchTimer.setSingleShot(true);
    m_timingBatchTimer.setInterval(120);
    connect(&m_timingBatchTimer, &QTimer::timeout, this, &ArtworkService::flushTimingBatch);

    m_deliveryTimer.setInterval(16);
    m_deliveryTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_deliveryTimer, &QTimer::timeout, this, [this] {
        const QPointer<ArtworkService> guard(this);
        m_deliveredThisTick = 0;
        drainDeliveries();
        if (guard && m_pendingDeliveries.empty())
            m_deliveryTimer.stop();
    });

    m_worker = new ArtworkFetchWorker(m_cacheDirectory, m_networkCacheBytes, this, tlsTrust);
    m_worker->moveToThread(&m_workerThread);
    connect(&m_workerThread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_workerThread.start();
}

ArtworkService::~ArtworkService()
{
    invokeWorker([](ArtworkFetchWorker *worker) { worker->cancelAll(); });
    m_workerThread.quit();
    m_workerThread.wait();
    m_decodePool.waitForDone();
    m_thumbnailPool.waitForDone();
}

QString ArtworkService::url(const QVariant& value, const QString& kind, int width) const
{
    if (value.metaType() == QMetaType::fromType<QJSValue>())
        return url(value.value<QJSValue>().toVariant(), kind, width);
    if (value.canConvert<MovieItem>())
        return movieUrl(value.value<MovieItem>(), kind, width);
    if (value.metaType().id() == QMetaType::QVariantMap) {
        const QVariantMap map = value.toMap();
        MovieItem item;
        item.id = map.value(QStringLiteral("movieId")).toString();
        item.posterTag = map.value(QStringLiteral("posterTag")).toString();
        item.albumId = map.value(QStringLiteral("albumId")).toString();
        item.albumPrimaryImageTag = map.value(QStringLiteral("albumPrimaryImageTag")).toString();
        item.seriesId = map.value(QStringLiteral("seriesId")).toString();
        item.seriesPrimaryImageTag = map.value(QStringLiteral("seriesPrimaryImageTag")).toString();
        item.thumbTag = map.value(QStringLiteral("thumbTag")).toString();
        item.thumbItemId = map.value(QStringLiteral("thumbItemId")).toString();
        item.backdropTag = map.value(QStringLiteral("backdropTag")).toString();
        item.backdropItemId = map.value(QStringLiteral("backdropItemId")).toString();
        item.logoTag = map.value(QStringLiteral("logoTag")).toString();
        item.bannerTag = map.value(QStringLiteral("bannerTag")).toString();
        return movieUrl(item, kind, width);
    }
    if (value.canConvert<LibraryItem>()) {
        const LibraryItem item = value.value<LibraryItem>();
        return buildUrl(item.id, item.imageTag, QStringLiteral("Primary"), width > 0 ? width : 280, 0);
    }
    if (value.canConvert<PersonItem>()) {
        const PersonItem item = value.value<PersonItem>();
        return buildUrl(item.id, item.imageTag, QStringLiteral("Primary"), width > 0 ? width : 360, 5);
    }
    return {};
}

QString ArtworkService::itemUrl(const MovieItem& item, bool landscape, int width) const
{
    return movieUrl(item, landscape ? QStringLiteral("landscape") : QStringLiteral("poster"), width);
}

void ArtworkService::setSource(const ArtworkSource *source)
{
    m_source = source;
}

void ArtworkService::setUiWidth(int width)
{
    if (width > 0)
        m_uiWidth = width;
}

QString ArtworkService::artworkFormat() const
{
    return m_artworkFormat.isEmpty() ? QString::fromLatin1(platformDefaultArtworkFormat()) : m_artworkFormat;
}

int ArtworkService::qualityForOffset(int offset) const
{
    const int base = artworkFormat() == QLatin1String("jpeg") ? m_jpegQuality : m_webpQuality;
    return std::clamp(base + offset, 1, 100);
}

void ArtworkService::setArtworkEncoding(const QString& format, int webpQuality, int jpegQuality)
{
    const QString normalized = (format == QLatin1String("webp") || format == QLatin1String("jpeg"))
        ? format
        : QString::fromLatin1(platformDefaultArtworkFormat());
    m_artworkFormat = normalized;
    m_webpQuality = std::clamp(webpQuality, 1, 100);
    m_jpegQuality = std::clamp(jpegQuality, 1, 100);
}

QString ArtworkService::movieUrl(const MovieItem& item, const QString& kind, int width) const
{
    QString itemId = item.id;
    QString tag = item.posterTag;
    QString imageType = QStringLiteral("Primary");
    int maxWidth = width > 0 ? width : 280;
    int qualityOffset = 0;
    int fillWidth = 0;
    int fillHeight = 0;

    if (tag.isEmpty() && !item.albumPrimaryImageTag.isEmpty() && !item.albumId.isEmpty()
        && kind != QStringLiteral("logo") && kind != QStringLiteral("banner")) {
        // A track rarely carries its own cover; the album holds it.
        itemId = item.albumId;
        tag = item.albumPrimaryImageTag;
    }

    if (kind == QStringLiteral("seriesPoster")) {
        if (!item.seriesId.isEmpty() && !item.seriesPrimaryImageTag.isEmpty()) {
            itemId = item.seriesId;
            tag = item.seriesPrimaryImageTag;
        }
        maxWidth = width > 0 ? width : 360;
        qualityOffset = 5;
    } else if (kind == QStringLiteral("square")) {
        maxWidth = width > 0 ? width : 320;
        qualityOffset = 5;
    } else if (kind == QStringLiteral("landscape")) {
        if (!item.thumbTag.isEmpty()) {
            tag = item.thumbTag;
            itemId = item.thumbItemId.isEmpty() ? item.id : item.thumbItemId;
            imageType = QStringLiteral("Thumb");
        } else if (!item.backdropTag.isEmpty()) {
            tag = item.backdropTag;
            itemId = item.backdropItemId.isEmpty() ? item.id : item.backdropItemId;
            imageType = QStringLiteral("Backdrop");
        } else if (tag.isEmpty() && !item.seriesId.isEmpty()) {
            itemId = item.seriesId;
            tag = item.seriesPrimaryImageTag;
        }
        maxWidth = width > 0 ? width : (m_uiWidth >= 3000 ? 640 : 400);
        qualityOffset = m_uiWidth >= 3000 ? -5 : -7;
        if (imageType != QStringLiteral("Primary")) {
            fillWidth = maxWidth;
            fillHeight = maxWidth * 9 / 16;
        }
    } else if (kind == QStringLiteral("backdrop")) {
        if (!item.backdropTag.isEmpty()) {
            tag = item.backdropTag;
            itemId = item.backdropItemId.isEmpty() ? item.id : item.backdropItemId;
            imageType = QStringLiteral("Backdrop");
        } else if (!item.thumbTag.isEmpty()) {
            tag = item.thumbTag;
            itemId = item.thumbItemId.isEmpty() ? item.id : item.thumbItemId;
            imageType = QStringLiteral("Thumb");
        }
        maxWidth = width > 0 ? width : 1920;
        qualityOffset = 7;
    } else if (kind == QStringLiteral("logo")) {
        // Logos need their transparency, so they are PNG whatever the user
        // picked. PNG is lossless, which makes the quality parameter inert --
        // pinning it keeps every client on one URL for the same logo.
        tag = item.logoTag;
        imageType = QStringLiteral("Logo");
        maxWidth = width > 0 ? width : 720;
        return buildLosslessUrl(itemId, tag, imageType, maxWidth);
    } else if (kind == QStringLiteral("banner")) {
        tag = item.bannerTag;
        imageType = QStringLiteral("Banner");
        maxWidth = width > 0 ? width : 1000;
        qualityOffset = 11;
    } else if (kind == QStringLiteral("thumb")) {
        tag = item.thumbTag;
        itemId = item.thumbItemId.isEmpty() ? item.id : item.thumbItemId;
        imageType = QStringLiteral("Thumb");
        maxWidth = width > 0 ? width : 720;
        qualityOffset = 7;
    }
    return buildUrl(itemId, tag, imageType, maxWidth, qualityOffset, fillWidth, fillHeight);
}

QString ArtworkService::buildLosslessUrl(
    const QString& itemId, const QString& tag, const QString& imageType, int maxWidth) const
{
    if (!m_source)
        return {};
    ArtworkSource::ImageRequest request;
    request.itemId = itemId;
    request.tag = tag;
    request.imageType = imageType;
    request.maxWidth = maxWidth;
    request.format = QStringLiteral("png");
    request.quality = 90;
    return m_source->imageUrl(request);
}

QString ArtworkService::buildUrl(const QString& itemId, const QString& tag, const QString& imageType, int maxWidth,
    int qualityOffset, int fillWidth, int fillHeight) const
{
    if (!m_source)
        return {};
    ArtworkSource::ImageRequest request;
    request.itemId = itemId;
    request.tag = tag;
    request.imageType = imageType;
    request.maxWidth = maxWidth;
    request.fillWidth = fillWidth;
    request.fillHeight = fillHeight;
    request.format = artworkFormat();
    request.quality = qualityForOffset(qualityOffset);
    return m_source->imageUrl(request);
}

QQuickImageResponse *ArtworkService::requestImageResponse(const QString& id, const QSize& requestedSize)
{
    const QString urlString = QUrl::fromPercentEncoding(id.toUtf8());
    return new ArtworkImageResponse(this, QUrl(urlString), requestedSize);
}

void ArtworkService::prefetch(const QStringList& urls, bool retarget)
{
    QStringList uncached;
    uncached.reserve(urls.size());
    for (const QString& url : urls) {
        // Generated thumbnails and authenticated playback previews load on
        // demand, without speculative decoding or unscoped HTTP requests.
        const QString scheme = QUrl(url).scheme();
        if (scheme == QLatin1String("spool-thumbnail") || scheme == QLatin1String("spool-artwork"))
            continue;
        const QString key = cacheKeyForUrl(QUrl(url));
        if (key.isEmpty() || !m_byteCache || !m_byteCache->get(key).isEmpty())
            continue;
        uncached.push_back(url);
    }
    if (uncached.isEmpty() && !retarget)
        return;
    invokeWorker([urls = std::move(uncached), retarget](
                     ArtworkFetchWorker *worker) mutable { worker->prefetch(std::move(urls), retarget); });
}

ArtworkService::DecodeTotals ArtworkService::decodeTotals() const
{
    QMutexLocker locker(&m_decodeTotalsMutex);
    return m_decodeTotals;
}

int ArtworkService::outstandingRequests() const
{
    return static_cast<int>(m_responses.size()) + static_cast<int>(m_pendingDeliveries.size());
}

void ArtworkService::setDownloadLimit(int fixed)
{
    invokeWorker([fixed](ArtworkFetchWorker *worker) { worker->setDownloadLimit(fixed); });
}

void ArtworkService::setDownloadStatus(QString status)
{
    if (status == m_downloadStatus)
        return;
    m_downloadStatus = std::move(status);
    emit downloadStatusChanged();
}

void ArtworkService::cancelPrefetches()
{
    invokeWorker([](ArtworkFetchWorker *worker) { worker->cancelPrefetches(); });
}

void ArtworkService::cancelRequests()
{
    for (const auto& response : std::as_const(m_responses)) {
        if (response)
            response->cancel();
    }
    invokeWorker([](ArtworkFetchWorker *worker) { worker->cancelAll(); });
}

void ArtworkService::releaseMemory(bool aggressive)
{
    cancelPrefetches();
    if (m_byteCache)
        m_byteCache->clear();
    if (aggressive)
        m_decodePool.clear();
}

int ArtworkService::requestImage(QUrl url, QSize requestedSize, ArtworkImageResponse *response)
{
    Q_ASSERT(thread() == QThread::currentThread());
    QString key = cacheKeyForUrl(url);
    QByteArray headers;
    if (url.scheme() == QLatin1String("spool-artwork")) {
        const auto resource = m_source ? m_source->resolveImage(url) : ArtworkSource::ImageResource {};
        url = resource.url;
        headers = resource.headers;
        key += QLatin1Char(':') + cacheKeyForUrl(url);
        if (!headers.isEmpty())
            key += QLatin1Char(':')
                + QString::fromLatin1(QCryptographicHash::hash(headers, QCryptographicHash::Sha256).toHex());
    }
    if (!validArtworkUrl(url)) {
        if (response)
            response->finish({}, QStringLiteral("Invalid artwork URL"));
        return 0;
    }

    const QByteArray cached = m_byteCache ? m_byteCache->get(key) : QByteArray();
    if (!cached.isEmpty()) {
        Timing timing;
        timing.memoryCache = true;
        timing.requestedSize = requestedSize;
        timing.totalNs = monotonicNs();
        startDecode(response, cached, timing);
        return 0;
    }

    const int requestId = m_nextRequestId++;
    m_responses.insert(requestId, response);
    connect(response, &QObject::destroyed, this, [this, requestId] {
        if (m_responses.contains(requestId))
            cancelRequest(requestId);
    });
    m_requestStarts.insert(requestId, monotonicNs());
    if (url.scheme() == QLatin1String("spool-thumbnail")) {
        const auto cancelled = response->cancellation();
        const qint64 queued = monotonicNs();
        m_thumbnailPool.start(QRunnable::create([this, cancelled, requestId, key, url, queued] {
            if (cancelled->load())
                return;
            const qint64 started = monotonicNs();
            QString error;
            QByteArray bytes = localThumbnail(url, m_cacheDirectory, error);
            const qint64 fetched = monotonicNs() - started;
            QMetaObject::invokeMethod(
                this,
                [this, requestId, key, bytes = std::move(bytes), error = std::move(error), queued, started,
                    fetched]() mutable {
                    handleRenderFetched(
                        requestId, key, std::move(bytes), std::move(error), true, started - queued, fetched);
                },
                Qt::QueuedConnection);
        }));
        return requestId;
    }
    invokeWorker(
        [requestId, url = std::move(url), key, headers = std::move(headers)](ArtworkFetchWorker *worker) mutable {
            worker->fetchRender(requestId, std::move(url), key, std::move(headers));
        });
    return requestId;
}

void ArtworkService::cancelRequest(int requestId)
{
    if (requestId <= 0)
        return;
    m_responses.remove(requestId);
    Timing timing;
    timing.cancelled = true;
    const qint64 startedNs = m_requestStarts.take(requestId);
    timing.totalNs = startedNs > 0 ? monotonicNs() - startedNs : 0;
    finishTiming(timing);
    invokeWorker([requestId](ArtworkFetchWorker *worker) { worker->cancelRender(requestId); });
}

void ArtworkService::handleRenderFetched(
    int requestId, QString key, QByteArray bytes, QString error, bool diskCache, qint64 queueNs, qint64 fetchNs)
{
    const qint64 startedNs = m_requestStarts.take(requestId);
    const QPointer<ArtworkImageResponse> response = m_responses.take(requestId);
    if (!response || response->cancelled())
        return;
    Timing timing;
    timing.diskCache = diskCache;
    timing.network = !diskCache;
    timing.queueNs = queueNs;
    timing.fetchNs = fetchNs;
    timing.requestedSize = response->requestedSize();
    timing.totalNs = startedNs > 0 ? startedNs : monotonicNs();
    if (!error.isEmpty() || bytes.isEmpty()) {
        timing.totalNs = monotonicNs() - timing.totalNs;
        finishTiming(timing);
        response->finish({}, std::move(error));
        return;
    }
    if (m_byteCache)
        m_byteCache->insert(key, bytes);
    startDecode(response, std::move(bytes), timing);
}

void ArtworkService::handlePrefetched(QString key, QByteArray bytes)
{
    if (m_byteCache)
        m_byteCache->insert(key, std::move(bytes));
}

void ArtworkService::startDecode(ArtworkImageResponse *response, QByteArray bytes, Timing timing)
{
    if (!response) {
        return;
    }
    const QPointer<ArtworkImageResponse> self(response);
    const auto cancelled = response->cancellation();
    const qint64 queuedNs = monotonicNs();
    // Clearing the pool skips the work function. The response still has to
    // settle so Qt can release it and request the image again.
    auto discard = qScopeGuard([this, self] {
        QMetaObject::invokeMethod(
            this,
            [self] {
                if (self)
                    self->finish({}, QStringLiteral("Artwork decoding cancelled"));
            },
            Qt::QueuedConnection);
    });
    m_decodePool.start(QRunnable::create(
        [this, self, cancelled, bytes = std::move(bytes), timing, queuedNs, discard = std::move(discard)]() mutable {
            discard.dismiss();
            if (cancelled->load())
                return;
            const qint64 decodeStartedNs = monotonicNs();
            QString error;
            QImage image = decodeArtwork(bytes, timing.requestedSize, &error);
            const qint64 decodeFinishedNs = monotonicNs();
            if (cancelled->load())
                return;
            timing.decodeQueueNs = std::max<qint64>(0, decodeStartedNs - queuedNs);
            timing.decodeNs = std::max<qint64>(0, decodeFinishedNs - decodeStartedNs);
            {
                QMutexLocker locker(&m_decodeTotalsMutex);
                m_decodeTotals.decodeNs += timing.decodeNs;
                m_decodeTotals.pixels += static_cast<qint64>(image.width()) * image.height();
                m_decodeTotals.images += 1;
            }
            timing.resultSize = image.size();
            QMetaObject::invokeMethod(
                this,
                [this, self, image = std::move(image), error = std::move(error), timing]() mutable {
                    enqueueDelivery([this, self, image = std::move(image), error = std::move(error), timing]() mutable {
                        if (!self)
                            return;
                        Timing completed = timing;
                        completed.totalNs = monotonicNs() - completed.totalNs;
                        finishTiming(completed);
                        self->finish(std::move(image), std::move(error));
                    });
                },
                Qt::QueuedConnection);
        }));
}

void ArtworkService::enqueueDelivery(std::function<void()> deliver)
{
    m_pendingDeliveries.push_back(std::move(deliver));
    if (!m_deliveryTimer.isActive()) {
        m_deliveredThisTick = 0;
        m_deliveryTimer.start();
    }
    drainDeliveries();
}

void ArtworkService::drainDeliveries()
{
    const QPointer<ArtworkService> guard(this);
    while (guard && !m_pendingDeliveries.empty() && m_deliveredThisTick < kMaxDeliveriesPerTick) {
        auto deliver = std::move(m_pendingDeliveries.front());
        m_pendingDeliveries.pop_front();
        ++m_deliveredThisTick;
        deliver();
    }
}

void ArtworkService::finishTiming(Timing timing)
{
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this, [this, timing = std::move(timing)]() mutable { finishTiming(std::move(timing)); },
            Qt::QueuedConnection);
        return;
    }

    m_timingBatch.push_back(std::move(timing));
    m_timingBatchTimer.start();
}

void ArtworkService::flushTimingBatch()
{
    if (m_timingBatch.isEmpty())
        return;
    auto percentile = [](QList<qint64> values, double fraction) {
        if (values.isEmpty())
            return qint64(0);
        std::sort(values.begin(), values.end());
        return values.at(std::min(values.size() - 1, static_cast<qsizetype>(std::floor(values.size() * fraction))));
    };
    QList<qint64> queues;
    QList<qint64> fetches;
    QList<qint64> decodes;
    qint64 deliveredLastNs = 0;
    int memory = 0;
    int disk = 0;
    int network = 0;
    int cancelled = 0;
    QSize requestedSize;
    QSize resultSize;
    for (const Timing& timing : std::as_const(m_timingBatch)) {
        memory += timing.memoryCache;
        disk += timing.diskCache;
        network += timing.network;
        cancelled += timing.cancelled;
        queues.push_back(timing.queueNs + timing.decodeQueueNs);
        if (timing.fetchNs > 0)
            fetches.push_back(timing.fetchNs);
        if (timing.decodeNs > 0)
            decodes.push_back(timing.decodeNs);
        deliveredLastNs = std::max(deliveredLastNs, timing.totalNs);
        if (!requestedSize.isValid() && timing.requestedSize.isValid())
            requestedSize = timing.requestedSize;
        if (!resultSize.isValid() && timing.resultSize.isValid())
            resultSize = timing.resultSize;
    }
    const auto ms = [](qint64 ns) { return QString::number(static_cast<double>(ns) / 1000000.0, 'f', 2); };
    qInfo().noquote() << QStringLiteral(
        "artwork batch: n=%1 mem=%2 disk=%3 net=%4 queue_p50=%5 fetch_p50=%6 fetch_p95=%7 "
        "decode_p50=%8 decode_p95=%9 deliver_last_ms=%10 requested=%11x%12 result=%13x%14 cancelled=%15")
                             .arg(m_timingBatch.size())
                             .arg(memory)
                             .arg(disk)
                             .arg(network)
                             .arg(ms(percentile(queues, 0.50)), ms(percentile(fetches, 0.50)),
                                 ms(percentile(fetches, 0.95)), ms(percentile(decodes, 0.50)),
                                 ms(percentile(decodes, 0.95)), ms(deliveredLastNs))
                             .arg(requestedSize.width())
                             .arg(requestedSize.height())
                             .arg(resultSize.width())
                             .arg(resultSize.height())
                             .arg(cancelled);
    m_timingBatch.clear();
}

void ArtworkService::invokeWorker(std::function<void(ArtworkFetchWorker *)> call)
{
    if (!m_worker)
        return;
    QPointer<ArtworkFetchWorker> worker = m_worker;
    QMetaObject::invokeMethod(
        m_worker,
        [worker, call = std::move(call)]() mutable {
            if (worker)
                call(worker);
        },
        Qt::QueuedConnection);
}

ArtworkImageProvider::ArtworkImageProvider(ArtworkService *service)
    : m_service(service)
{
}

QQuickImageResponse *ArtworkImageProvider::requestImageResponse(const QString& id, const QSize& requestedSize)
{
    return m_service ? m_service->requestImageResponse(id, requestedSize)
                     : new ArtworkImageResponse(nullptr, {}, requestedSize);
}

} // namespace Spool
