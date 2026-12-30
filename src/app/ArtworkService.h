#pragma once

#include "../media/MediaTypes.h"
#include "../provider/ArtworkSource.h"
#include "ArtworkPrefetcher.h"
#include "ArtworkScheduling.h"

#include <QByteArray>
#include <QCache>
#include <QHash>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QVariant>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>

class QQuickImageResponse;

namespace Spool {

class ArtworkByteCache final {
public:
    explicit ArtworkByteCache(int maximumBytes);

    QByteArray get(const QString& key);
    // Unlike get(), leaves the entry's place in the eviction order alone.
    bool contains(const QString& key);
    void insert(const QString& key, QByteArray bytes);
    void clear();
    void setMaximumBytes(int bytes);

private:
    QMutex m_mutex;
    QCache<QString, QByteArray> m_cache;
};

class TlsTrustController;
class ArtworkFetchWorker;
class ArtworkImageResponse;

class ArtworkService final : public QObject, public ArtworkPrefetcher {
    Q_OBJECT
    Q_PROPERTY(QString downloadStatus READ downloadStatus NOTIFY downloadStatusChanged)
public:
    // The artwork disk cache and local thumbnails live in directories of
    // their own under cacheRoot; empty, nothing is kept on disk.
    ArtworkService(QString cacheRoot, qint64 networkCacheBytes, int byteCacheBytes, int decodeThreads,
        TlsTrustController *tlsTrust, QObject *parent = nullptr);
    ~ArtworkService() override;

    Q_INVOKABLE QString url(const QVariant& item, const QString& kind, int width = 0) const;
    QString itemUrl(const MovieItem& item, bool landscape, int width = 0) const override;
    // Where image URLs come from. Unset, every request resolves to no URL.
    void setSource(const ArtworkSource *source);
    void setUiWidth(int width);
    // Which codec to ask the server for, and how hard it should compress.
    // Format is "webp" or "jpeg"; anything else falls back to the platform
    // default. The two qualities are kept apart because the same number means
    // different things to the two encoders -- JPEG needs about 82 to match
    // what WebP does at 75 -- and because a client that switches format
    // should land on URLs other clients of that format already asked for, so
    // the server's own encoded-image cache is shared rather than duplicated.
    void setArtworkEncoding(const QString& format, int webpQuality, int jpegQuality);
    QQuickImageResponse *requestImageResponse(const QString& id, const QSize& requestedSize);
    void prefetch(const QStringList& urls, bool retarget = false) override;
    void cancelPrefetches() override;
    void cancelRequests();
    void clearCache();
    void releaseMemory(bool aggressive);
    void setLowMemory(bool lowMemory)
    {
        m_lowMemory = lowMemory;
    }
    Q_INVOKABLE void setVideoExpanded(bool expanded);
    // Artwork downloads open at once per server: zero adapts to the server's
    // latency and load, a positive number is fixed.
    void setDownloadLimit(int fixed);
    void setOffline(bool offline);
    void retryFailed();
    void setMetered(bool metered);
    void setOpeningItem(const QString& itemId);
    // Called once per origin on the GUI thread, before the first download.
    void setNetworkProfileLookup(std::function<QVariantMap(const QUrl&)> lookup)
    {
        m_networkProfile = std::move(lookup);
    }
    // What the adaptive limit has settled on, per server, for settings.
    QString downloadStatus() const
    {
        return m_downloadStatus;
    }
    void setDownloadStatus(QString status);
    // How much artwork is still on its way: requests that have not produced an
    // image yet, plus images decoded but not yet handed to the scene graph.
    // Zero means everything asked for has arrived, which is what "wait until
    // the pictures are there" means for an automated run.
    int outstandingRequests() const;
    // Conservative: includes an HTTP request until Qt resolves its disk-cache
    // status. Memory-cache hits and local-file decoding do not enter this state.
    bool fetching() const
    {
        return m_fetching;
    }
    // Cumulative decode work since the process started: how long decoding has
    // taken on the pool threads, and how many pixels came out of it. Both are
    // what a source size actually changes, and unlike wall-clock settle time
    // they do not depend on how fast the GPU or the network happen to be.
    struct DecodeTotals {
        qint64 decodeNs = 0;
        qint64 pixels = 0;
        int images = 0;
    };
    DecodeTotals decodeTotals() const;

    // What an address given to QML stands for, and its key in memory.
    struct Target {
        QUrl url;
        QByteArray headers;
        QString key;
    };
    Target targetFor(const QUrl& identity) const;
    int requestImage(QUrl url, QSize requestedSize, ArtworkImageResponse *response);
    void cancelRequest(int requestId);
    void handleRenderFetched(int requestId, QByteArray bytes, QString error, bool diskCache, qint64 queueNs,
        qint64 fetchNs, bool transient = false);

private:
    friend class ArtworkFetchWorker;
    friend struct PlayProblemTestAccess;
    QTimer *openingTimer() const;
    void setFetching(bool active)
    {
        if (m_fetching == active)
            return;
        m_fetching = active;
        emit fetchingChanged(active);
    }
    struct Timing {
        bool memoryCache = false;
        bool diskCache = false;
        bool network = false;
        bool cancelled = false;
        qint64 queueNs = 0;
        qint64 fetchNs = 0;
        qint64 decodeQueueNs = 0;
        qint64 decodeNs = 0;
        qint64 totalNs = 0;
        QSize requestedSize;
        QSize resultSize;
    };
    void startDecode(ArtworkImageResponse *response, QByteArray bytes, Timing timing);
    void decodeDelivered();
    void enqueueDelivery(std::function<void()> deliver);
    void drainDeliveries();
    void finishTiming(Timing timing);
    void flushTimingBatch();
    void seedOrigin(const QUrl& url);
    void invokeWorker(std::function<void(ArtworkFetchWorker *)> call);
    QString movieUrl(const MovieItem& item, const QString& kind, int width) const;
    QString buildUrl(const QString& itemId, const QString& tag, const QString& imageType, int maxWidth,
        int qualityOffset, int fillWidth = 0, int fillHeight = 0) const;
    QString buildLosslessUrl(const QString& itemId, const QString& tag, const QString& imageType, int maxWidth) const;
    // Lossy artwork is requested at the user's base quality shifted by a
    // per-kind offset, so one slider moves every kind together while keeping
    // the relative tuning between them. The offsets are relative to a poster,
    // and the shipped defaults reproduce the qualities the app requested
    // before the setting existed.
    int qualityForOffset(int offset) const;
    QString artworkFormat() const;

    QString m_thumbnailDirectory;
    const ArtworkSource *m_source = nullptr;
    // The image provider receives just the URL. Remember recent choices so
    // the title being opened can pass other posters, whatever their provider.
    // Episodes of one series often share a picture, so an address can have many.
    mutable QCache<QUrl, QSet<QString>> m_pictureItems { 1024 };
    QString m_artworkFormat;
    int m_webpQuality = 75;
    int m_jpegQuality = 82;
    int m_uiWidth = 1920;
    bool m_lowMemory = false;
    const int m_byteCacheBytes;
    std::shared_ptr<ArtworkByteCache> m_byteCache;
    mutable QMutex m_decodeTotalsMutex;
    DecodeTotals m_decodeTotals;
    QThreadPool m_decodePool;
    // Keep excess work compressed until a decoded picture leaves the queue.
    struct PendingDecode {
        QPointer<ArtworkImageResponse> response;
        QByteArray bytes;
        Timing timing;
    };
    std::deque<PendingDecode> m_waitingDecode;
    int m_decoding = 0;
    std::unique_ptr<QThreadPool> m_thumbnailPool = std::make_unique<QThreadPool>();
    const std::shared_ptr<std::atomic_bool> m_closing = std::make_shared<std::atomic_bool>(false);
    QThread m_workerThread;
    ArtworkFetchWorker *m_worker = nullptr;
    QHash<int, QPointer<ArtworkImageResponse>> m_responses;
    struct Failure {
        qint64 next = 0;
        int pause = 1000;
    };
    QCache<QUrl, Failure> m_failed { 1024 };
    QList<QUrl> m_retryQueue;
    QTimer m_retryTimer;
    bool m_offline = false;
    QHash<int, qint64> m_requestStarts;
    QList<Timing> m_timingBatch;
    QTimer m_timingBatchTimer;
    // Decoded images ready for the scene graph; completed a few per frame so
    // texture uploads from large batches don't clump into one long frame.
    ArtworkDeliveryQueue m_pendingDeliveries;
    QTimer m_deliveryTimer;
    int m_nextRequestId = 1;
    std::function<QVariantMap(const QUrl&)> m_networkProfile;
    QSet<QString> m_seenOrigins;
    QString m_downloadStatus;
    bool m_fetching = false;

signals:
    void downloadStatusChanged();
    void fetchingChanged(bool active);
    void retryPicture(const QString& url);
};

} // namespace Spool
