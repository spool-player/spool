#pragma once

#include "../media/MediaTypes.h"
#include "../provider/ArtworkSource.h"
#include "TrickplayDecoder.h"
#include <QCache>
#include <QDeadlineTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QQuickAsyncImageProvider>
#include <QQuickTextureFactory>
#include <QThreadPool>
#include <QVariantMap>
#include <atomic>
#include <memory>
#include <utility>

class QNetworkAccessManager;
class QNetworkReply;

namespace Spool {
class TlsTrustController;
class TrickplayImageResponse;

class TrickplayTextureFactory final : public QQuickTextureFactory {
public:
    explicit TrickplayTextureFactory(std::shared_ptr<const TrickplayTexture> texture);
    QSGTexture *createTexture(QQuickWindow *window) const override;
    QSize textureSize() const override;
    int textureByteCount() const override;
    QImage image() const override;
    const std::shared_ptr<const TrickplayTexture> texture;
};

class TrickplayService final : public QObject {
    Q_OBJECT
public:
    TrickplayService(const ArtworkSource *source, TlsTrustController *trust, QObject *parent = nullptr);
    ~TrickplayService() override;
    void setSession(const TrickplayInfo& info, double startSeconds);
    void setRemote()
    {
        m_remote = true;
    }
    void setWarmingAllowed(bool allowed);
    void networkRestored();
    void clear();
    void releaseMemory();
    void setAccurateDecoding(bool accurate);
    void setEnabled(bool enabled);
    bool available() const;
    bool fetching() const
    {
        return m_fetching;
    }
    QVariantMap frame(double seconds);
    QQuickImageResponse *requestImageResponse(const QString& id);
signals:
    void changed();
    // A preview request is (or stops being) on the network; it shares the
    // playback origin's link, so the transport must not learn from it.
    void fetchingChanged(bool active);

private:
    friend class TrickplayImageResponse;
    friend struct TrickplayServiceTestAccess;
    bool residentSheet() const;
    int textureIndex(int index) const;
    QString resourceUrl(int index) const;
    bool authorize(int index);
    void select(int index);
    void supersede(int preserveIndex);
    void request(int index, TrickplayImageResponse *response);
    void fetch(int index, bool speculative = false);
    void abortFetch();
    void decode(int index, QByteArray backing, bool speculative = false, qsizetype offset = 0, qsizetype length = -1);
    void startDecode(int index, bool speculative = false);
    void prefetch();
    void advanceRemote();
    void complete(int index, std::shared_ptr<const TrickplayTexture> image, const QString& error, bool speculative);
    const ArtworkSource *m_source;
    QNetworkAccessManager *m_network;
    QPointer<QNetworkReply> m_reply;
    bool m_fetching = false;
    void setFetching(bool active);
    QThreadPool m_pool;
    TrickplayInfo m_info;
    BifSequence m_bif;
    QCache<int, QByteArray> m_sheets { 32 * 1024 * 1024 };
    QCache<int, std::shared_ptr<const TrickplayTexture>> m_images { int(TrickplayDecodedByteBudget) };
    QHash<int, QList<QPointer<TrickplayImageResponse>>> m_waiters;
    std::shared_ptr<std::atomic_bool> m_cancelled;
    std::shared_ptr<std::atomic_bool> m_decodeCancelled;
    QString m_fetchUrl;
    QByteArray m_fetchBytes;
    bool m_remote = false;
    int m_warmSheet = -1;
    bool m_warmingAllowed = true;
    int m_consecutiveFailures = 0;
    QHash<int, QDeadlineTimer> m_failedSheets;
    quint64 m_generation = 0;
    bool m_decoding = false;
    bool m_decodeSpeculative = false;
    bool m_fetchSpeculative = false;
    int m_decodeIndex = -1;
    int m_fetchIndex = -1;
    int m_pendingIndex = -1;
    int m_selectedIndex = -1;
    int m_direction = 1;
    int m_prefetchAnchor = -1;
    int m_prefetchDirection = 0;
    int m_prefetchAttempts = 0;
    double m_startSeconds = 0;
    bool m_accurateDecoding = false;
    bool m_enabled = true;
};

class TrickplayImageProvider final : public QQuickAsyncImageProvider {
public:
    explicit TrickplayImageProvider(TrickplayService *service)
        : m_service(service)
    {
    }
    QQuickImageResponse *requestImageResponse(const QString& id, const QSize&) override;

private:
    QPointer<TrickplayService> m_service;
};
} // namespace Spool
