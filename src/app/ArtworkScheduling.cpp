#include "ArtworkScheduling.h"
#include "../common/HttpRequest.h"
#include "../common/StorageSpace.h"
#include "ArtworkConcurrency.h"

#include <QCryptographicHash>
#include <QHttp1Configuration>
#include <QPointer>

#include <algorithm>

namespace Spool {

double artworkRoundTripHint(const QVariantMap& profile, qint64 now)
{
    // Speed tests and playback share fresh, origin-scoped samples. Use a
    // conservative half of the best TTFB only on a fast line. The first
    // real connection replaces the hint, even after a network change.
    const auto samples = profile.value(QStringLiteral("transport-samples")).toList();
    double best = 0;
    for (const auto& value : samples) {
        const auto sample = value.toMap();
        const qint64 age = now - sample.value(QStringLiteral("updated-at-ms")).toLongLong();
        const double ttfb = sample.value(QStringLiteral("ttfb-ms")).toDouble();
        if (age >= 0 && age < 24 * 60 * 60 * 1000 && ttfb > 0
            && sample.value(QStringLiteral("ordered-bytes-per-second")).toDouble() >= 2'500'000)
            best = best > 0 ? std::min(best, ttfb) : ttfb;
    }
    return best >= 80 ? best / 2 : -1;
}

QString artworkOrigin(const QUrl& url)
{
    return url.toString(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment | QUrl::RemoveUserInfo);
}

QString artworkCacheKey(const QUrl& identity, const QUrl& resolved, const QByteArray& headers)
{
    QString key = identity.toString(QUrl::FullyEncoded);
    if (identity.scheme() == QLatin1String("spool-artwork")) {
        key += QLatin1Char(':') + resolved.toString(QUrl::FullyEncoded);
        if (!headers.isEmpty())
            key += QLatin1Char(':')
                + QString::fromLatin1(QCryptographicHash::hash(headers, QCryptographicHash::Sha256).toHex());
    }
    return key;
}

QUrl artworkKeptUrl(QUrl url, const QByteArray& headers)
{
    url.setFragment(StorageSpace::DiskCachePartition::fingerprint(headers));
    return url;
}

bool artworkKept(const QUrl& url)
{
    return StorageSpace::DiskCachePartition::isFingerprint(url.fragment());
}

QNetworkRequest artworkNetworkRequest(const QUrl& url, const QByteArray& headers)
{
    const bool kept = artworkKept(url);
    QNetworkRequest request(kept ? url.adjusted(QUrl::RemoveFragment) : url);
    Http::configure(request, 15000, QNetworkRequest::UserVerifiedRedirectPolicy);
    // Qt otherwise caps HTTP/1.1 at six connections, hiding the adaptive limit.
    QHttp1Configuration http1;
    http1.setNumberOfConnectionsPerHost(ArtworkConcurrency::kMaximum);
    request.setHttp1Configuration(http1);
    if (headers.isEmpty() || kept) {
        request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::PreferCache);
    } else {
        // Qt's disk cache is URL-only, and previews of one play are not kept.
        request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
        request.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
    }
    for (const QByteArray& line : headers.split('\n')) {
        const auto colon = line.indexOf(':');
        if (colon > 0)
            request.setRawHeader(line.left(colon), line.mid(colon + 1).trimmed());
    }
    return request;
}

void ArtworkRenderQueue::enqueue(ArtworkRenderRequest request)
{
    const QString origin = artworkOrigin(request.url);
    auto& queue = m_origins[origin];
    if (!queue)
        queue = std::make_shared<Queue>();
    const int id = request.requestId;
    queue->push_back({ std::move(request), m_sequence++ });
    m_index.insert(id, { origin, std::prev(queue->end()) });
}

bool ArtworkRenderQueue::cancel(int requestId)
{
    const auto handle = m_index.find(requestId);
    if (handle == m_index.end())
        return false;
    const auto origin = m_origins.find(handle->origin);
    (*origin)->erase(handle->position);
    if ((*origin)->empty())
        m_origins.erase(origin);
    m_index.erase(handle);
    return true;
}

void ArtworkRenderQueue::addItems(int requestId, const QSet<QString>& itemIds)
{
    if (const auto handle = m_index.constFind(requestId); handle != m_index.cend())
        handle->position->request.itemIds.unite(itemIds);
}

std::optional<ArtworkRenderRequest> ArtworkRenderQueue::takeNext(
    const std::function<bool(const QString&)>& eligible, const QString& opening)
{
    Pending *selected = nullptr;
    for (auto it = m_origins.begin(); it != m_origins.end(); ++it) {
        if (!eligible(it.key()))
            continue;
        for (Pending& entry : **it) {
            const auto& picture = entry.request;
            if (!opening.isEmpty() && !picture.preview && !picture.itemIds.contains(opening)
                && !picture.url.isLocalFile() && picture.url.scheme() != QLatin1String("qrc"))
                continue;
            if (!selected || entry.sequence < selected->sequence)
                selected = &entry;
            break;
        }
    }
    if (!selected)
        return std::nullopt;
    ArtworkRenderRequest request = std::move(selected->request);
    cancel(request.requestId);
    return request;
}

void ArtworkRenderQueue::clear()
{
    m_index.clear();
    m_origins.clear();
}

void ArtworkPrefetchQueue::enqueue(const QUrl& url)
{
    const QString key = url.toString(QUrl::FullyEncoded);
    if (key.isEmpty() || m_seen.contains(key))
        return;
    if (m_seen.size() >= kCapacity) {
        if (m_pending.empty())
            return;
        m_seen.remove(m_pending.front().toString(QUrl::FullyEncoded));
        m_pending.pop_front();
    }
    m_seen.insert(key);
    m_pending.push_back(url);
}

QUrl ArtworkPrefetchQueue::takeNext()
{
    QUrl url = std::move(m_pending.front());
    m_pending.pop_front();
    return url;
}

void ArtworkPrefetchQueue::complete(const QUrl& url)
{
    m_seen.remove(url.toString(QUrl::FullyEncoded));
}

void ArtworkPrefetchQueue::retarget()
{
    for (const QUrl& url : m_pending)
        complete(url);
    m_pending.clear();
}

void ArtworkDeliveryQueue::drain(const QObject *owner)
{
    const bool hasOwner = owner != nullptr;
    const QPointer<const QObject> guard(owner);
    while ((!hasOwner || guard) && !m_pending.empty() && m_delivered < kMaxDeliveriesPerTick) {
        auto deliver = std::move(m_pending.front());
        m_pending.pop_front();
        ++m_delivered;
        deliver();
    }
}

} // namespace Spool
