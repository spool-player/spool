#pragma once

#include <QHash>
#include <QNetworkRequest>
#include <QSet>
#include <QString>
#include <QUrl>
#include <QVariantMap>

#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <utility>

class QObject;

namespace Spool {

double artworkRoundTripHint(const QVariantMap& profile, qint64 now);
QString artworkOrigin(const QUrl& url);
QString artworkCacheKey(const QUrl& identity, const QUrl& resolved, const QByteArray& headers);
// A protected picture that may be kept is known by its address with the
// headers' fingerprint as the fragment, which is not part of the request.
QUrl artworkKeptUrl(QUrl url, const QByteArray& headers);
bool artworkKept(const QUrl& url);
QNetworkRequest artworkNetworkRequest(const QUrl& url, const QByteArray& headers = {});

struct ArtworkRenderRequest {
    int requestId = 0;
    QUrl url;
    qint64 queuedNs = 0;
    QString key;
    QByteArray headers;
    // Every title known to show this picture.
    QSet<QString> itemIds = {};
    bool preview = false;
};

// Outside playback startup only origin heads need inspection: a blocked origin may have thousands of
// posters queued. Among eligible heads, always select the oldest enqueue.
class ArtworkRenderQueue final {
public:
    ArtworkRenderQueue() = default;
    ArtworkRenderQueue(const ArtworkRenderQueue&) = delete;
    ArtworkRenderQueue& operator=(const ArtworkRenderQueue&) = delete;

    void enqueue(ArtworkRenderRequest request);
    bool cancel(int requestId);
    // Another title now waits for a queued picture.
    void addItems(int requestId, const QSet<QString>& itemIds);
    std::optional<ArtworkRenderRequest> takeNext(
        const std::function<bool(const QString&)>& eligible, const QString& opening = {});
    bool empty() const
    {
        return m_index.isEmpty();
    }
    qsizetype size() const
    {
        return m_index.size();
    }
    void clear();

private:
    struct Pending {
        ArtworkRenderRequest request;
        quint64 sequence;
    };
    using Queue = std::list<Pending>;
    struct Handle {
        QString origin;
        Queue::iterator position;
    };
    QHash<QString, std::shared_ptr<Queue>> m_origins;
    QHash<int, Handle> m_index;
    quint64 m_sequence = 0;
};

// Keep several screens of speculative work, including active fetches. Evict
// the oldest waiting work when browsing outruns downloads; never evict active
// identities, which must remain deduplicated through retargeting.
class ArtworkPrefetchQueue final {
public:
    static constexpr qsizetype kCapacity = 128;
    void enqueue(const QUrl& url);
    QUrl head() const
    {
        return m_pending.front();
    }
    QUrl takeNext();
    void complete(const QUrl& url);
    void retarget();
    bool empty() const
    {
        return m_pending.empty();
    }
    qsizetype seenCount() const
    {
        return m_seen.size();
    }

private:
    std::deque<QUrl> m_pending;
    QSet<QString> m_seen;
};

// Each completion becomes a scene-graph texture upload. Share one budget
// across arrivals so large batches cannot clump into one long frame; the
// service advances it on its 16 ms timer, with no clock needed in tests.
class ArtworkDeliveryQueue final {
public:
    static constexpr int kMaxDeliveriesPerTick = 6;
    void enqueue(std::function<void()> deliver)
    {
        m_pending.push_back(std::move(deliver));
    }
    void beginTick()
    {
        m_delivered = 0;
    }
    void drain(const QObject *owner = nullptr);
    bool empty() const
    {
        return m_pending.empty();
    }
    qsizetype size() const
    {
        return static_cast<qsizetype>(m_pending.size());
    }

private:
    std::deque<std::function<void()>> m_pending;
    int m_delivered = 0;
};

} // namespace Spool
