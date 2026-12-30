#include "ArtworkService.h"
#include "../common/AsyncTask.h"
#include "../common/HomeNetwork.h"
#include "../common/HttpRequest.h"
#include "../common/StorageSpace.h"
#include "../common/TlsTrust.h"
#include "../platform/PlatformSettingsPolicy.h"
#include "../player/MpvCore.h"
#include "ArtworkConcurrency.h"
#include "ArtworkImageProvider.h"
#include "LocalThumbnail.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFutureWatcher>
#include <QImageReader>
#include <QJSValue>
#include <QMutexLocker>
#include <QNetworkAccessManager>
#include <QNetworkDiskCache>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QQuickTextureFactory>
#include <QRunnable>
#include <QScopeGuard>
#include <QUrlQuery>

#include <chrono>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <tuple>
#include <utility>

namespace Spool {

namespace {

    constexpr qint64 kPosterBytes = 128 * 1024;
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

    bool validApprovedLocalArtworkUrl(const QUrl& url)
    {
        return url.isValid() && url.userInfo().isEmpty() && url.port() == -1 && url.fragment().isEmpty()
            && (url.isLocalFile() || url.scheme() == QLatin1String("spool-thumbnail"));
    }

    QString cacheKeyForUrl(const QUrl& url)
    {
        return url.toString(QUrl::FullyEncoded);
    }

} // namespace

class ArtworkFetchWorker final : public QObject {
public:
    ArtworkFetchWorker(QString cacheDirectory, qint64 networkCacheBytes, std::shared_ptr<ArtworkByteCache> byteCache,
        ArtworkService *service, TlsTrustController *tlsTrust, int byteCacheBytes)
        : m_cacheDirectory(std::move(cacheDirectory))
        , m_networkCacheBytes(networkCacheBytes)
        , m_byteCache(std::move(byteCache))
        , m_service(service)
        , m_tlsTrust(tlsTrust)
        , m_budget(std::clamp<qint64>(byteCacheBytes / 4, 4 * 1024 * 1024, 24 * 1024 * 1024))
    {
        m_openingTimer->setSingleShot(true);
        m_openingTimer->setInterval(15000);
        connect(m_openingTimer, &QTimer::timeout, this, [this] { setOpeningItem({}); });
    }

    void setOpeningItem(const QString& itemId)
    {
        if (m_opening == itemId)
            return;
        m_opening = itemId;
        if (itemId.isEmpty())
            m_openingTimer->stop();
        else
            m_openingTimer->start();
        drainRender();
        drainPrefetch();
    }

    // A render whose image is already on its way, for another tile or as a
    // prefetch, waits for that response rather than asking a second time.
    void fetchRender(int requestId, QUrl url, QString key, QByteArray headers, bool approvedLocal,
        QSet<QString> itemIds, bool preview)
    {
        ensureNetwork();
        const bool valid = approvedLocal ? validApprovedLocalArtworkUrl(url) : validArtworkUrl(url);
        if (!m_network || !valid) {
            deliverRender(requestId, {}, QStringLiteral("Invalid artwork URL"), false);
            return;
        }
        // Arrived since the GUI thread looked.
        if (QByteArray cached = m_byteCache->get(key); !cached.isEmpty()) {
            deliverRender(requestId, std::move(cached), {}, true);
            return;
        }
        const qint64 queuedNs = monotonicNs();
        auto fetch = m_fetches.find(key);
        if (fetch == m_fetches.end()) {
            fetch = m_fetches.insert(key, Fetch {});
            fetch->queueId = requestId;
            fetch->itemIds = std::move(itemIds);
            fetch->preview = preview;
            m_renderQueue.enqueue(
                { requestId, std::move(url), queuedNs, key, std::move(headers), fetch->itemIds, preview });
        } else if (!fetch->reply) {
            fetch->itemIds.unite(itemIds);
            m_renderQueue.addItems(fetch->queueId, itemIds);
        } else if (!fetch->token) {
            // A prefetch the screen now waits for takes a download slot.
            holdSlot(*fetch);
        }
        fetch->waiters.push_back({ requestId, queuedNs });
        m_waiting.insert(requestId, key);
        drainRender();
    }

    void cancelRender(int requestId)
    {
        const auto fetch = m_fetches.find(m_waiting.take(requestId));
        if (fetch != m_fetches.end()) {
            fetch->waiters.removeIf([requestId](const Waiter& waiter) { return waiter.requestId == requestId; });
            // Other tiles still wait for it, or it is a prefetch, which the
            // byte cache wants either way but no longer holds a render slot.
            if (fetch->waiters.isEmpty() && !fetch->prefetch) {
                if (!keepOnScroll(*fetch))
                    abandon(fetch);
            } else if (fetch->waiters.isEmpty())
                releaseSlot(*fetch);
        }
        drainRender();
        drainPrefetch();
    }

    // `headers`: those of each kept address that needs some, by its fragment.
    void prefetch(QStringList urls, QHash<QString, QByteArray> headers, bool retarget)
    {
        ensureNetwork();
        if (retarget)
            m_prefetchQueue.retarget();
        m_prefetchHeaders.insert(headers);
        for (const QString& urlString : urls) {
            const QUrl url(urlString);
            if (validArtworkUrl(url))
                m_prefetchQueue.enqueue(url);
        }
        drainPrefetch();
    }

    // Also stop downloads retained across a scroll. A visible tile that
    // joined a prefetch still needs its reply.
    void cancelPrefetches()
    {
        m_prefetchQueue.retarget();
        QStringList idle;
        for (auto fetch = m_fetches.cbegin(); fetch != m_fetches.cend(); ++fetch) {
            if (fetch->waiters.isEmpty())
                idle.push_back(fetch.key());
        }
        for (const QString& key : std::as_const(idle))
            abandon(m_fetches.find(key));
        drainRender();
    }

    void setMetered(bool metered)
    {
        m_metered = metered;
        if (metered)
            cancelPrefetches();
    }

    void seedOrigin(const QString& key, double estimateMs)
    {
        auto& origin = originFor(key);
        if (!m_metered && !origin.measured && origin.control.automatic())
            origin.control.seed(estimateMs);
    }

    void delivered(int requestId)
    {
        if (const qint64 bytes = m_decoding.take(requestId)) {
            m_reserved -= bytes;
            drainRender();
            drainPrefetch();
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

    void clearCache()
    {
        m_byteCache->clear();
        if (m_network && m_network->cache())
            m_network->cache()->clear();
        else if (!m_cacheDirectory.isEmpty())
            QDir(m_cacheDirectory).removeRecursively(); // No requests this session yet.
    }

    void cancelAll()
    {
        m_renderQueue.clear();
        m_prefetchQueue.retarget();
        m_waiting.clear();
        const QStringList keys = m_fetches.keys();
        for (const QString& key : keys) {
            const auto fetch = m_fetches.find(key);
            fetch->waiters.clear();
            abandon(fetch);
        }
    }

private:
    friend class ArtworkService;
    struct Waiter {
        int requestId = 0;
        qint64 queuedNs = 0;
    };
    // One image on its way, or queued to be, and every render waiting for it.
    struct Fetch {
        QUrl url;
        QByteArray headers;
        QNetworkReply *reply = nullptr;
        QList<Waiter> waiters;
        // The render queue entry, while queued.
        int queueId = 0;
        // Its entry in the origin's peakOpen, while it holds a download slot.
        int token = 0;
        int refusals = 0;
        qint64 startedNs = 0;
        qint64 sentNs = 0;
        qint64 headersNs = 0;
        bool prefetch = false;
        QSet<QString> itemIds;
        bool preview = false;
    };

    struct Origin {
        ArtworkConcurrency control;
        int inFlight = 0;
        bool checking = false;
        QList<std::pair<QString, qint64>> waitingForCheck;
        // Per open fetch, the most fetches open to this server at once
        // while it ran: what it shared the server with.
        QHash<int, int> peakOpen;
        bool measured = false;
        bool connectionRetried = false;
        qint64 answeredNs = 0;
        QTimer *resume = nullptr;
        int lastLoggedLimit = 0;
    };

    Origin& originFor(const QString& key)
    {
        auto found = m_origins.find(key);
        if (found == m_origins.end()) {
            found = m_origins.insert(key, Origin {});
            found->control.setFixed(m_fixedLimit);
        }
        return *found;
    }

    // The first request leaves after TCP and (for HTTPS) TLS setup.
    // Start opening the remaining connections while that image is in flight.
    void sent(const QString& key, QNetworkReply *reply)
    {
        auto fetch = m_fetches.find(key);
        if (fetch == m_fetches.end() || fetch->reply != reply)
            return;
        fetch->sentNs = monotonicNs();
        auto& origin = originFor(artworkOrigin(fetch->url));
        auto& control = origin.control;
        if (origin.measured || !control.automatic())
            return;
        origin.measured = true;
        const double trips = fetch->url.scheme() == QLatin1String("https") ? 2.0 : 1.0;
        const double setupMs = (fetch->sentNs - fetch->startedNs) / (trips * 1e6);
        control.seed(m_metered ? std::min(20.0, setupMs) : setupMs);
        publishStatus();
        drainRender();
    }

    // Let a small request already on the wire finish in its slot. A short
    // pause after a cancellation burst keeps intermediate screens out of
    // the server queue and leaves the connections warm for the next screen.
    bool keepOnScroll(const Fetch& fetch)
    {
        if (!fetch.reply)
            return false;
        Origin& origin = originFor(artworkOrigin(fetch.url));
        auto& control = origin.control;
        if (!control.automatic() || control.roundTripMs() < 80 || m_metered)
            return false;
        pause(origin, 125);
        if (!fetch.sentNs)
            return false;
        const double elapsed = (monotonicNs() - fetch.sentNs) / 1e6;
        const bool overdue = elapsed > 2 * control.roundTripMs();
        return !overdue && fetch.reply->header(QNetworkRequest::ContentLengthHeader).toLongLong() <= kPosterBytes;
    }

    // Starts nothing more at this server for a moment. A held key can retire
    // rows as fast as a pause expires, so one that runs is never postponed.
    void pause(Origin& origin, int milliseconds)
    {
        if (!origin.resume) {
            origin.resume = new QTimer(this);
            origin.resume->setSingleShot(true);
            connect(origin.resume, &QTimer::timeout, this, [this] {
                drainRender();
                drainPrefetch();
            });
        }
        if (!origin.resume->isActive())
            origin.resume->start(milliseconds);
    }

    // The server takes fewer at once than it was asked for, or others left no
    // room for this one on a thin line. Ask again if the screen still waits.
    bool askAgain(const QString& key, Fetch& fetch, QNetworkReply *reply, int sharedWith)
    {
        Origin& origin = originFor(artworkOrigin(fetch.url));
        const int status = Http::status(reply);
        if (!sharedWith || m_offline)
            return false;
        const auto error = reply->error();
        const bool disconnected = !status
            && (error == QNetworkReply::ConnectionRefusedError || error == QNetworkReply::RemoteHostClosedError
                || error == QNetworkReply::HostNotFoundError || error == QNetworkReply::TemporaryNetworkFailureError);
        if (disconnected) {
            // One extra connection for the whole server until it answers again.
            // Only this picture waits, leaving the queue free for playback.
            if (origin.connectionRetried || fetch.refusals || fetch.waiters.isEmpty())
                return false;
            origin.connectionRetried = true;
            fetch.reply = nullptr;
            fetch.prefetch = false;
            fetch.sentNs = fetch.headersNs = 0;
            ++fetch.refusals;
            QTimer::singleShot(250, this, [this, key, started = fetch.startedNs] { resume(key, started); });
            m_fetches.insert(key, std::move(fetch));
            return true;
        }
        const bool refused = status == 429 || status == 503;
        const bool crowdedOut = Http::timedOut(reply) && origin.answeredNs > fetch.startedNs;
        if (!refused && !crowdedOut)
            return false;
        if (refused) {
            origin.control.refused(sharedWith);
            noteLimit(origin);
        }
        const auto delay = Http::retryDelay(reply, fetch.refusals);
        if (!delay || fetch.waiters.isEmpty())
            return false;
        pause(origin, *delay);
        Fetch again;
        again.itemIds = fetch.itemIds;
        again.preview = fetch.preview;
        again.queueId = fetch.waiters.front().requestId;
        again.waiters = std::move(fetch.waiters);
        again.refusals = fetch.refusals + 1;
        m_renderQueue.enqueue(
            { again.queueId, fetch.url, monotonicNs(), key, fetch.headers, again.itemIds, again.preview });
        m_fetches.insert(key, std::move(again));
        return true;
    }

    void noteLimit(Origin& origin)
    {
        const int limit = origin.control.limit();
        if (origin.control.fastestMs() < 0 || std::abs(limit - origin.lastLoggedLimit) < 3)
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
        Http::ConnectionCaches::instance().watch(m_network);
        if (m_tlsTrust)
            m_tlsTrust->attachNetworkAccessManager(m_network, QStringLiteral("Artwork"));
        if (!m_cacheDirectory.isEmpty() && m_networkCacheBytes > 0) {
            QDir().mkpath(m_cacheDirectory);
            m_diskCache = new StorageSpace::GuardedDiskCache(m_network);
            m_diskCache->setCacheDirectory(m_cacheDirectory);
            m_diskCache->setMaximumCacheSize(m_networkCacheBytes);
            m_network->setCache(m_diskCache);
        }
    }

    // The manager of the pictures fetched with one account's headers.
    QNetworkAccessManager *networkFor(const QString& partition)
    {
        if (QNetworkAccessManager *known = m_partitions.value(partition))
            return known;
        // A source whose token changes leaves its old partitions behind.
        if (m_partitions.size() >= kMaxPartitions) {
            const auto idle
                = std::find_if(m_partitions.begin(), m_partitions.end(), [](QNetworkAccessManager *network) {
                      return !network->findChild<QNetworkReply *>(Qt::FindDirectChildrenOnly);
                  });
            if (idle != m_partitions.end()) {
                (*idle)->deleteLater();
                m_partitions.erase(idle);
            }
        }
        auto *network = new QNetworkAccessManager(this);
        Http::ConnectionCaches::instance().watch(network);
        if (m_tlsTrust)
            m_tlsTrust->attachNetworkAccessManager(network, QStringLiteral("Artwork"));
        if (m_diskCache)
            network->setCache(new StorageSpace::DiskCachePartition(m_diskCache, partition));
        m_partitions.insert(partition, network);
        return network;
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

    // Not `online`: only from the disk cache, without a word to the network.
    QNetworkReply *get(const QUrl& url, const QByteArray& headers, bool online)
    {
        QNetworkAccessManager *network = artworkKept(url) ? networkFor(url.fragment()) : m_network;
        QNetworkRequest request = artworkNetworkRequest(url, headers);
        if (!online)
            request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysCache);
        QNetworkReply *reply = network->get(request);
        trackNetworkReply(reply);
        Http::verifyRedirects(
            reply, headers.isEmpty() && !url.hasQuery() ? Http::Redirects::Public : Http::Redirects::SameOrigin);
        // Nothing for 15 s ends it sooner. Many that share a thin line are slow
        // together, and would fail together.
        Http::abortAfter(reply, 120000);
        // Reserve room for a poster. A larger picture counts for all that has
        // arrived, and no other starts until there is room again.
        m_held.insert(reply, kPosterBytes);
        m_reserved += kPosterBytes;
        reply->setReadBufferSize(kMaxArtworkBytes + 1);
        connect(reply, &QNetworkReply::readyRead, this, [this, reply] {
            const auto held = m_held.find(reply);
            if (held == m_held.end())
                return;
            const qint64 arrived = reply->bytesAvailable();
            if (arrived > kMaxArtworkBytes) {
                reply->abort();
                return;
            }
            m_reserved += std::max<qint64>(0, arrived - *held);
            *held = std::max(*held, arrived);
        });
        return reply;
    }

    // A disk hit needs no permission to make a connection. Use the same
    // partition as get(), and never read a private, uncached preview by URL.
    bool stored(const QUrl& url, const QByteArray& headers)
    {
        if (!m_diskCache || (!headers.isEmpty() && !artworkKept(url)))
            return false;
        auto *cache = artworkKept(url) ? networkFor(url.fragment())->cache() : m_network->cache();
        const auto metadata = cache->metaData(url.adjusted(QUrl::RemoveFragment));
        // Qt does not take these from the disk alone, however fresh.
        const QByteArray control
            = metadata.headers().combinedValue(QHttpHeaders::WellKnownHeader::CacheControl).toLower();
        if (control.contains("must-revalidate") || control.contains("no-cache"))
            return false;
        return metadata.isValid()
            && metadata.attributes().value(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
    }

    // Rejoin the queue after DNS so a whole row becoming ready together
    // still respects the server limit. No download slot is held meanwhile.
    void resume(const QString& key, qint64 started)
    {
        const auto fetch = m_fetches.find(key);
        if (fetch == m_fetches.end() || fetch->startedNs != started)
            return;
        if (fetch->prefetch)
            m_prefetchQueue.complete(fetch->url);
        if (fetch->waiters.isEmpty()) {
            m_prefetchQueue.enqueue(fetch->url);
            m_fetches.erase(fetch);
        } else {
            fetch->prefetch = false;
            fetch->queueId = fetch->waiters.front().requestId;
            m_renderQueue.enqueue({ fetch->queueId, fetch->url, fetch->waiters.front().queuedNs, key, fetch->headers,
                fetch->itemIds, fetch->preview });
        }
        drainRender();
        drainPrefetch();
    }

    void start(QHash<QString, Fetch>::iterator fetch, const QUrl& url, const QByteArray& headers, bool prefetch)
    {
        const QString key = fetch.key();
        fetch->url = url;
        fetch->headers = headers;
        fetch->prefetch = prefetch;
        fetch->startedNs = monotonicNs();
        bool online = !HomeNetwork::needsCheck(url);
        if (m_offline && !url.isLocalFile() && url.scheme() != QLatin1String("qrc"))
            online = false;
        else if (!online && !stored(url, headers)) {
            // The system answers one proxy question at a time. Keep the rest
            // here so a scroll can cancel them before their deadlines start.
            // A script can route two paths on this server differently.
            const QString server = artworkOrigin(url);
            Origin& origin = originFor(server);
            if (origin.checking) {
                origin.waitingForCheck.emplaceBack(key, fetch->startedNs);
                return;
            }
            const auto future = HomeNetwork::locate(url, HomeNetwork::Purpose::Artwork);
            if (!future.isFinished()) {
                origin.checking = true;
                auto *watcher = new QFutureWatcher<HomeNetwork::Place>(this);
                connect(watcher, &QFutureWatcherBase::finished, this,
                    [this, watcher, server, key, started = fetch->startedNs] {
                        watcher->deleteLater();
                        originFor(server).checking = false;
                        resume(key, started);
                        // A cancelled tile or a cache hit leaves the turn free.
                        while (!originFor(server).checking && !originFor(server).waitingForCheck.isEmpty()) {
                            const auto [next, since] = originFor(server).waitingForCheck.takeFirst();
                            resume(next, since);
                        }
                    });
                watcher->setFuture(future);
                return;
            }
            online = future.result() == HomeNetwork::Place::Elsewhere;
        }
        if (!prefetch)
            holdSlot(*fetch);
        QNetworkReply *reply = get(fetch->url, fetch->headers, online);
        fetch->reply = reply;
        connect(reply, &QNetworkReply::requestSent, this, [this, key, reply] { sent(key, reply); });
        connect(reply, &QNetworkReply::metaDataChanged, this, [this, key, reply] {
            auto active = m_fetches.find(key);
            if (active != m_fetches.end() && active->reply == reply)
                active->headersNs = originFor(artworkOrigin(active->url)).answeredNs = monotonicNs();
        });
        connect(reply, &QNetworkReply::finished, this, [this, key, reply] { finishFetch(key, reply); });
    }

    // The adaptive limit counts renders, and prefetches a render joined.
    void holdSlot(Fetch& fetch)
    {
        Origin& origin = originFor(artworkOrigin(fetch.url));
        fetch.token = ++m_lastToken;
        ++origin.inFlight;
        origin.peakOpen.insert(fetch.token, 0);
        for (int& peak : origin.peakOpen)
            peak = std::max(peak, origin.inFlight);
    }

    // Returns the most fetches open to the server while this one held a slot.
    int releaseSlot(Fetch& fetch)
    {
        if (!fetch.token)
            return 0;
        Origin& origin = originFor(artworkOrigin(fetch.url));
        const int sharedWith = origin.peakOpen.take(fetch.token);
        origin.inFlight = std::max(0, origin.inFlight - 1);
        fetch.token = 0;
        return sharedWith;
    }

    // Stops a fetch nobody waits for any more; its reply finishes unheard, a
    // local file's only later. Its room is free now, before the caller drains.
    void abandon(QHash<QString, Fetch>::iterator fetch)
    {
        QNetworkReply *reply = fetch->reply;
        releaseSlot(*fetch);
        if (fetch->prefetch)
            m_prefetchQueue.complete(fetch->url);
        else if (!reply)
            m_renderQueue.cancel(fetch->queueId);
        m_fetches.erase(fetch);
        m_reserved -= m_held.take(reply);
        if (reply)
            reply->abort();
    }

    void finishFetch(const QString& key, QNetworkReply *reply)
    {
        m_reserved -= m_held.take(reply);
        const auto found = m_fetches.find(key);
        if (found == m_fetches.end() || found->reply != reply) {
            reply->deleteLater();
            return;
        }
        Fetch fetch = std::move(*found);
        m_fetches.erase(found);
        const bool diskCache = reply->attribute(QNetworkRequest::SourceIsFromCacheAttribute).toBool();
        const qint64 finishedNs = monotonicNs();
        // A prefetch a render joined ran for a while uncounted.
        const bool sampled = fetch.token && !fetch.prefetch && !fetch.waiters.isEmpty();
        const int sharedWith = releaseSlot(fetch);
        if (!diskCache && Http::status(reply))
            originFor(artworkOrigin(fetch.url)).connectionRetried = false;
        // Cache hits and failures say nothing about the network.
        if (sampled && !diskCache && reply->error() == QNetworkReply::NoError) {
            Origin& origin = originFor(artworkOrigin(fetch.url));
            const double setup = fetch.sentNs ? (fetch.sentNs - fetch.startedNs) / 1e6 : 0;
            const double firstByte = (fetch.headersNs - fetch.startedNs) / 1e6;
            origin.control.record((finishedNs - fetch.startedNs) / 1e6, sharedWith, setup, firstByte);
            noteLimit(origin);
        }
        if (fetch.prefetch)
            m_prefetchQueue.complete(fetch.url);
        if (askAgain(key, fetch, reply, sharedWith)) {
            reply->deleteLater();
            drainRender();
            return;
        }
        for (const Waiter& waiter : std::as_const(fetch.waiters))
            m_waiting.remove(waiter.requestId);
        const bool transient
            = (fetch.url.scheme() == QLatin1String("http") || fetch.url.scheme() == QLatin1String("https"))
            && (Http::retryDelay(reply, 0).has_value()
                || (!Http::status(reply) && reply->error() == QNetworkReply::HostNotFoundError));
        finishReply(reply, [&](QByteArray bytes, QString error) {
            // Cached here, before anything can ask for it again, and whether
            // or not the tiles that asked are still there.
            if (error.isEmpty() && !bytes.isEmpty())
                m_byteCache->insert(key, bytes);
            for (const Waiter& waiter : std::as_const(fetch.waiters)) {
                const qint64 since = std::max(fetch.startedNs, waiter.queuedNs);
                deliverRender(waiter.requestId, bytes, error, diskCache,
                    std::max<qint64>(0, fetch.startedNs - waiter.queuedNs), std::max<qint64>(0, finishedNs - since),
                    transient);
            }
        });
        drainRender();
        drainPrefetch();
    }

    void drainRender()
    {
        ensureNetwork();
        if (!m_network)
            return;
        while (auto next = m_renderQueue.takeNext(
                   [this](const QString& key) {
                       Origin& origin = originFor(key);
                       // One server that hangs may hold the whole budget, but not up the others.
                       if (m_reserved + kPosterBytes > m_budget && origin.inFlight >= ArtworkConcurrency::kMinimum)
                           return false;
                       return (!origin.resume || !origin.resume->isActive())
                           && origin.inFlight < origin.control.limit();
                   },
                   m_opening)) {
            const auto fetch = m_fetches.find(next->key);
            if (fetch != m_fetches.end() && !fetch->reply)
                start(fetch, next->url, next->headers, false);
        }
    }

    void drainPrefetch()
    {
        ensureNetwork();
        if (!m_network || !m_opening.isEmpty() || !m_renderQueue.empty() || m_prefetchQueue.empty())
            return;
        // Speculative fetches get half of what the screen would, and only
        // while it is not waiting on anything.
        int open = 0;
        for (const Fetch& fetch : std::as_const(m_fetches)) {
            if (!fetch.reply)
                continue;
            if (!fetch.waiters.isEmpty())
                return;
            ++open;
        }
        const Origin& origin = originFor(artworkOrigin(m_prefetchQueue.head()));
        if (origin.resume && origin.resume->isActive())
            return;
        int limit = std::max(2, origin.control.limit() / 2);
        if (m_metered && origin.control.automatic())
            limit = std::min(limit, 4);
        while (open < limit && !m_prefetchQueue.empty() && m_reserved + kPosterBytes <= m_budget) {
            const QUrl url = m_prefetchQueue.takeNext();
            const QString key = cacheKeyForUrl(url);
            // Already on its way, or already here.
            if (m_fetches.contains(key) || m_byteCache->contains(key)) {
                m_prefetchQueue.complete(url);
                continue;
            }
            start(m_fetches.insert(key, Fetch {}), url, m_prefetchHeaders.value(url.fragment()), true);
            ++open;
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

    void deliverRender(int requestId, QByteArray bytes, QString error, bool diskCache, qint64 queueNs = 0,
        qint64 fetchNs = 0, bool transient = false)
    {
        if (!bytes.isEmpty()) {
            m_reserved += bytes.size();
            m_decoding.insert(requestId, bytes.size());
        }
        QPointer<ArtworkService> service = m_service;
        QMetaObject::invokeMethod(
            m_service,
            [service, requestId, bytes = std::move(bytes), error = std::move(error), diskCache, queueNs, fetchNs,
                transient]() mutable {
                if (service)
                    service->handleRenderFetched(
                        requestId, std::move(bytes), std::move(error), diskCache, queueNs, fetchNs, transient);
            },
            Qt::QueuedConnection);
    }

    QString m_cacheDirectory;
    qint64 m_networkCacheBytes = 0;
    std::shared_ptr<ArtworkByteCache> m_byteCache;
    QPointer<ArtworkService> m_service;
    TlsTrustController *m_tlsTrust = nullptr;
    QNetworkAccessManager *m_network = nullptr;
    StorageSpace::GuardedDiskCache *m_diskCache = nullptr;
    static constexpr qsizetype kMaxPartitions = 16;
    QHash<QString, QNetworkAccessManager *> m_partitions;
    ArtworkRenderQueue m_renderQueue;
    QString m_opening;
    QTimer *m_openingTimer = new QTimer(this);
    ArtworkPrefetchQueue m_prefetchQueue;
    // The headers of each kept partition, one per account.
    QHash<QString, QByteArray> m_prefetchHeaders;
    // By cache key: everything queued to render or on its way.
    QHash<QString, Fetch> m_fetches;
    // By request: the fetch it waits for.
    QHash<int, QString> m_waiting;
    QHash<QString, Origin> m_origins;
    const qint64 m_budget;
    qint64 m_reserved = 0;
    QHash<QNetworkReply *, qint64> m_held;
    QHash<int, qint64> m_decoding;
    bool m_offline = false;
    bool m_metered = false;
    int m_fixedLimit = 0;
    int m_networkReplies = 0;
    int m_lastToken = 0;
};

class ArtworkImageResponse final : public QQuickImageResponse {
public:
    ArtworkImageResponse(ArtworkService *service, QUrl url, QSize requestedSize)
        : m_service(service)
        , m_requestedSize(std::move(requestedSize))
        , identity(url)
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
    friend class ArtworkService;
    QPointer<ArtworkService> m_service;
    QSize m_requestedSize;
    const QUrl identity;
    int m_requestId = 0;
    QImage m_image;
    QString m_error;
    std::shared_ptr<std::atomic_bool> m_cancelled = std::make_shared<std::atomic_bool>(false);
    std::atomic_bool m_finished = false;
};

ArtworkByteCache::ArtworkByteCache(int maximumBytes)
{
    setMaximumBytes(maximumBytes);
}

void ArtworkByteCache::setMaximumBytes(int bytes)
{
    QMutexLocker locker(&m_mutex);
    m_cache.setMaxCost(std::max(1, bytes));
}

QByteArray ArtworkByteCache::get(const QString& key)
{
    QMutexLocker locker(&m_mutex);
    const QByteArray *bytes = m_cache.object(key);
    return bytes ? *bytes : QByteArray();
}

bool ArtworkByteCache::contains(const QString& key)
{
    QMutexLocker locker(&m_mutex);
    return m_cache.contains(key);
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

ArtworkService::ArtworkService(QString cacheRoot, qint64 networkCacheBytes, int byteCacheBytes, int decodeThreads,
    TlsTrustController *tlsTrust, QObject *parent)
    : QObject(parent)
    , m_thumbnailDirectory(
          cacheRoot.isEmpty() ? QString() : QDir(cacheRoot).filePath(QStringLiteral("local-thumbnails")))
    , m_byteCacheBytes(byteCacheBytes)
    , m_byteCache(std::make_shared<ArtworkByteCache>(byteCacheBytes))
{
    m_decodePool.setMaxThreadCount(std::max(1, decodeThreads));
    m_decodePool.setExpiryTimeout(30000);
    m_thumbnailPool->setMaxThreadCount(1);
    m_thumbnailPool->setExpiryTimeout(1000);
    // Offer a retry only to views still showing a failed picture. Fresh
    // requests (including a new viewport) take the first slots.
    m_retryTimer.setInterval(60);
    connect(&m_retryTimer, &QTimer::timeout, this, [this] {
        for (auto left = m_retryQueue.size(); left > 0 && m_responses.size() < 3; --left) {
            const auto url = m_retryQueue.takeFirst();
            auto *failure = m_failed.object(url);
            if (!failure)
                continue;
            if (failure->next > monotonicNs()) {
                m_retryQueue.append(url);
                continue;
            }
            failure->next = monotonicNs() + failure->pause * 1000000LL;
            failure->pause = std::min(60000, failure->pause * 2);
            if (m_retryQueue.isEmpty())
                m_retryTimer.stop();
            emit retryPicture(url.toString());
            return;
        }
        if (m_retryQueue.isEmpty())
            m_retryTimer.stop();
    });
    m_timingBatchTimer.setSingleShot(true);
    m_timingBatchTimer.setInterval(120);
    connect(&m_timingBatchTimer, &QTimer::timeout, this, &ArtworkService::flushTimingBatch);

    m_deliveryTimer.setInterval(16);
    m_deliveryTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_deliveryTimer, &QTimer::timeout, this, [this] {
        const QPointer<ArtworkService> guard(this);
        m_pendingDeliveries.beginTick();
        drainDeliveries();
        if (guard && m_pendingDeliveries.empty())
            m_deliveryTimer.stop();
    });

    // QNetworkDiskCache sizes and expires only its own entries, so local
    // thumbnails keep a directory of their own beside it.
    m_worker
        = new ArtworkFetchWorker(cacheRoot.isEmpty() ? QString() : QDir(cacheRoot).filePath(QStringLiteral("pictures")),
            networkCacheBytes, m_byteCache, this, tlsTrust, byteCacheBytes);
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
    // A folder that no longer answers must not hold up the app's end. mpv's
    // threads wait for it as long as for a core.
    m_closing->store(true);
    MpvCore::threads().start([pool = m_thumbnailPool.release()] { delete pool; });
}

QString ArtworkService::url(const QVariant& value, const QString& kind, int width) const
{
    if (value.metaType() == QMetaType::fromType<QJSValue>())
        return url(value.value<QJSValue>().toVariant(), kind, width);
    if (value.canConvert<MovieItem>())
        return movieUrl(value.value<MovieItem>(), kind, width);
    if (value.metaType().id() == QMetaType::QVariantMap) {
        const QVariantMap map = value.toMap();
        if (map.contains(QStringLiteral("movieId"))) {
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
        const QString id = map.value(QStringLiteral("id")).toString();
        if (!id.isEmpty()) {
            const QString tag = map.contains(QStringLiteral("imageTag"))
                ? map.value(QStringLiteral("imageTag")).toString()
                : map.value(QStringLiteral("posterTag")).toString();
            return buildUrl(id, tag, QStringLiteral("Primary"), width > 0 ? width : 360, 5);
        }
        return {};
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
    const QString url = buildUrl(itemId, tag, imageType, maxWidth, qualityOffset, fillWidth, fillHeight);
    if (!url.isEmpty()) {
        const QUrl picture(url);
        if (auto *items = m_pictureItems.object(picture))
            items->insert(item.id);
        else
            m_pictureItems.insert(picture, new QSet<QString> { item.id });
    }
    return url;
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
    QHash<QString, QByteArray> headers;
    for (const QString& url : urls) {
        // Generated thumbnails and authenticated playback previews load on
        // demand, without speculative decoding or unscoped HTTP requests.
        const QUrl identity(url);
        const QString scheme = identity.scheme();
        if (scheme == QLatin1String("spool-thumbnail") || scheme == QLatin1String("file"))
            continue;
        const Target target = targetFor(identity);
        if (scheme == QLatin1String("spool-artwork")) {
            if (!artworkKept(target.url))
                continue;
            headers.insert(target.url.fragment(), target.headers);
        }
        if (target.key.isEmpty() || !m_byteCache || !m_byteCache->get(target.key).isEmpty())
            continue;
        seedOrigin(target.url);
        uncached.push_back(target.key);
    }
    if (uncached.isEmpty() && !retarget)
        return;
    invokeWorker(
        [urls = std::move(uncached), headers = std::move(headers), retarget](
            ArtworkFetchWorker *worker) mutable { worker->prefetch(std::move(urls), std::move(headers), retarget); });
}

ArtworkService::DecodeTotals ArtworkService::decodeTotals() const
{
    QMutexLocker locker(&m_decodeTotalsMutex);
    return m_decodeTotals;
}

int ArtworkService::outstandingRequests() const
{
    return static_cast<int>(m_responses.size() + m_waitingDecode.size()) + m_decoding;
}

void ArtworkService::seedOrigin(const QUrl& url)
{
    if (!m_networkProfile || !Http::validUrl(url))
        return;
    const QString key = artworkOrigin(url);
    if (m_seenOrigins.contains(key))
        return;
    m_seenOrigins.insert(key);
    const double hint = artworkRoundTripHint(m_networkProfile(QUrl(key)), QDateTime::currentMSecsSinceEpoch());
    if (hint > 0)
        invokeWorker([key, hint](ArtworkFetchWorker *worker) { worker->seedOrigin(key, hint); });
}

void ArtworkService::setOffline(bool offline)
{
    m_offline = offline;
    if (offline)
        m_retryTimer.stop();
    else
        retryFailed();
    invokeWorker([offline](ArtworkFetchWorker *worker) {
        worker->m_offline = offline;
        if (!offline) {
            for (auto& origin : worker->m_origins)
                origin.connectionRetried = false;
        }
    });
}

void ArtworkService::retryFailed()
{
    if (m_offline || m_failed.isEmpty() || m_retryTimer.isActive())
        return;
    m_retryQueue = m_failed.keys();
    m_retryTimer.start();
}

void ArtworkService::setMetered(bool metered)
{
    invokeWorker([metered](ArtworkFetchWorker *worker) { worker->setMetered(metered); });
}

QTimer *ArtworkService::openingTimer() const
{
    return m_worker->m_openingTimer;
}

void ArtworkService::setOpeningItem(const QString& itemId)
{
    invokeWorker([itemId](ArtworkFetchWorker *worker) { worker->setOpeningItem(itemId); });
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
    m_failed.clear();
    m_retryQueue.clear();
    m_retryTimer.stop();
    for (const auto& response : std::as_const(m_responses)) {
        if (response)
            response->cancel();
    }
    invokeWorker([](ArtworkFetchWorker *worker) { worker->cancelAll(); });
}

void ArtworkService::clearCache()
{
    cancelRequests();
    m_byteCache->clear();
    invokeWorker([](ArtworkFetchWorker *worker) { worker->clearCache(); });
    // The thumbnail pool has one thread. Run behind any last writer.
    if (!m_thumbnailDirectory.isEmpty())
        m_thumbnailPool->start([directory = m_thumbnailDirectory] { QDir(directory).removeRecursively(); });
}

void ArtworkService::setVideoExpanded(bool expanded)
{
    if (m_lowMemory)
        m_byteCache->setMaximumBytes(expanded ? std::min(m_byteCacheBytes, 8 * 1024 * 1024) : m_byteCacheBytes);
}

void ArtworkService::releaseMemory(bool aggressive)
{
    cancelPrefetches();
    if (m_byteCache)
        m_byteCache->clear();
    if (aggressive) {
        for (const auto& item : std::exchange(m_waitingDecode, {})) {
            if (item.response)
                item.response->cancel();
        }
        m_decodePool.clear();
    }
}

ArtworkService::Target ArtworkService::targetFor(const QUrl& identity) const
{
    const bool scoped = identity.scheme() == QLatin1String("spool-artwork");
    const auto resource = !scoped ? ArtworkSource::ImageResource { identity, {} }
        : m_source                ? m_source->resolveImage(identity)
                                  : ArtworkSource::ImageResource {};
    if (resource.keep) {
        const QUrl kept = artworkKeptUrl(resource.url, resource.headers);
        return { kept, resource.headers, cacheKeyForUrl(kept) };
    }
    // Only the lines above mark a picture as kept. An address that came with
    // such a mark would be answered with another account's pictures.
    const QUrl url = artworkKept(resource.url) ? resource.url.adjusted(QUrl::RemoveFragment) : resource.url;
    return { url, resource.headers, artworkCacheKey(scoped ? identity : url, url, resource.headers) };
}

int ArtworkService::requestImage(QUrl url, QSize requestedSize, ArtworkImageResponse *response)
{
    Q_ASSERT(thread() == QThread::currentThread());
    const auto *items = m_pictureItems.object(url);
    const QSet<QString> itemIds = items ? *items : QSet<QString>();
    const bool preview
        = url.scheme() == QLatin1String("spool-artwork") && url.path().startsWith(QLatin1String("/preview/"));
    Target target = targetFor(url);
    url = std::move(target.url);
    QByteArray headers = std::move(target.headers);
    const QString key = std::move(target.key);
    const bool approvedLocal
        = !validArtworkUrl(url) && validApprovedLocalArtworkUrl(url) && m_source && m_source->allowsLocalArtwork(url);
    if (!validArtworkUrl(url) && !approvedLocal) {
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
        Async::background(
            [cancelled, closing = m_closing, key, url, directory = m_thumbnailDirectory, cache = m_byteCache] {
                QString error;
                if (cancelled->load() || closing->load())
                    return std::tuple(QByteArray(), error, qint64(0), qint64(0));
                const qint64 started = monotonicNs();
                const QByteArray bytes = localThumbnail(url, directory, error);
                if (error.isEmpty() && !cancelled->load())
                    cache->insert(key, bytes);
                return std::tuple(bytes, error, started, monotonicNs() - started);
            },
            m_thumbnailPool.get())
            .then(this, [this, requestId, queued](const std::tuple<QByteArray, QString, qint64, qint64>& made) {
                const auto& [bytes, error, started, fetched] = made;
                if (started)
                    handleRenderFetched(requestId, bytes, error, true, started - queued, fetched);
            });
        return requestId;
    }
    seedOrigin(url);
    invokeWorker([requestId, url = std::move(url), key, headers = std::move(headers), approvedLocal, itemIds, preview](
                     ArtworkFetchWorker *worker) mutable {
        worker->fetchRender(requestId, std::move(url), key, std::move(headers), approvedLocal, itemIds, preview);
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

// The bytes are in the byte cache already, put there where they arrived, so
// a response cancelled meanwhile loses nothing.
void ArtworkService::handleRenderFetched(
    int requestId, QByteArray bytes, QString error, bool diskCache, qint64 queueNs, qint64 fetchNs, bool transient)
{
    const qint64 startedNs = m_requestStarts.take(requestId);
    const QPointer<ArtworkImageResponse> response = m_responses.take(requestId);
    if (!response || response->cancelled()) {
        invokeWorker([requestId](ArtworkFetchWorker *worker) { worker->delivered(requestId); });
        return;
    }
    if (!transient)
        m_failed.remove(response->identity);
    else if (!m_failed.contains(response->identity))
        m_failed.insert(response->identity, new Failure);
    // Hold the worker's byte reservation through decode and frame delivery.
    // A tile may disappear without ever emitting finished().
    auto release = [worker = m_worker, requestId] { worker->delivered(requestId); };
    connect(response, &QQuickImageResponse::finished, m_worker, release);
    connect(response, &QObject::destroyed, m_worker, release);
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
    startDecode(response, std::move(bytes), timing);
}

void ArtworkService::startDecode(ArtworkImageResponse *response, QByteArray bytes, Timing timing)
{
    if (!response)
        return;
    if (timing.decodeQueueNs == 0)
        timing.decodeQueueNs = monotonicNs();
    if (m_decoding >= m_decodePool.maxThreadCount() + ArtworkDeliveryQueue::kMaxDeliveriesPerTick) {
        m_waitingDecode.push_back({ response, std::move(bytes), timing });
        return;
    }
    ++m_decoding;
    const QPointer<ArtworkImageResponse> self(response);
    const auto cancelled = response->cancellation();
    // Clearing the pool skips the work function. The response still has to
    // settle so Qt can release it and request the image again.
    auto discard = qScopeGuard([this, self] {
        QMetaObject::invokeMethod(
            this,
            [this, self] {
                decodeDelivered();
                if (self)
                    self->finish({}, QStringLiteral("Artwork decoding cancelled"));
            },
            Qt::QueuedConnection);
    });
    m_decodePool.start(QRunnable::create(
        [this, self, cancelled, bytes = std::move(bytes), timing, discard = std::move(discard)]() mutable {
            if (cancelled->load())
                return;
            const qint64 decodeStartedNs = monotonicNs();
            QString error;
            QImage image = decodeArtwork(bytes, timing.requestedSize, &error);
            const qint64 decodeFinishedNs = monotonicNs();
            if (cancelled->load())
                return;
            timing.decodeQueueNs = std::max<qint64>(0, decodeStartedNs - timing.decodeQueueNs);
            timing.decodeNs = std::max<qint64>(0, decodeFinishedNs - decodeStartedNs);
            {
                QMutexLocker locker(&m_decodeTotalsMutex);
                m_decodeTotals.decodeNs += timing.decodeNs;
                m_decodeTotals.pixels += static_cast<qint64>(image.width()) * image.height();
                m_decodeTotals.images += 1;
            }
            discard.dismiss();
            timing.resultSize = image.size();
            QMetaObject::invokeMethod(
                this,
                [this, self, image = std::move(image), error = std::move(error), timing]() mutable {
                    enqueueDelivery([this, self, image = std::move(image), error = std::move(error), timing]() mutable {
                        decodeDelivered();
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

void ArtworkService::decodeDelivered()
{
    --m_decoding;
    while (!m_waitingDecode.empty()) {
        auto item = std::move(m_waitingDecode.front());
        m_waitingDecode.pop_front();
        if (item.response && !item.response->cancelled()) {
            startDecode(item.response, std::move(item.bytes), item.timing);
            break;
        }
    }
}

void ArtworkService::enqueueDelivery(std::function<void()> deliver)
{
    m_pendingDeliveries.enqueue(std::move(deliver));
    if (!m_deliveryTimer.isActive()) {
        m_pendingDeliveries.beginTick();
        m_deliveryTimer.start();
    }
    drainDeliveries();
}

void ArtworkService::drainDeliveries()
{
    m_pendingDeliveries.drain(this);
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
