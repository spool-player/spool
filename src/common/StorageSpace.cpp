#include "StorageSpace.h"

#include "media/MediaTypes.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QStorageInfo>
#include <QUrlQuery>

#include <algorithm>
#include <array>
#include <utility>

namespace Spool::StorageSpace {

namespace {

    // The address an entry is stored under: each credential becomes its
    // fingerprint, so two accounts on one server still keep separate entries.
    // Qt hands back addresses that went through here already, so a
    // fingerprint stays as it is.
    const QString marker = QStringLiteral("spool-sha256-");

    QUrl storedUrl(const QUrl& url)
    {
        if (!url.hasQuery())
            return url;
        QUrlQuery query;
        bool changed = false;
        const auto items = QUrlQuery(url).queryItems(QUrl::FullyEncoded);
        for (const auto& [name, value] : items) {
            const QString plain = QUrl::fromPercentEncoding(value.toUtf8());
            QString kept = plain;
            if (isDiagnosticCredentialKey(QUrl::fromPercentEncoding(name.toUtf8()))) {
                if (!plain.isEmpty() && !plain.startsWith(marker))
                    kept = marker
                        + QString::fromLatin1(
                            QCryptographicHash::hash(plain.toUtf8(), QCryptographicHash::Sha256).toHex());
            } else if (const QUrl nested(plain); nested.hasQuery()) {
                // An address a server is asked to fetch can carry its own.
                if (const QUrl stored = storedUrl(nested); stored != nested)
                    kept = stored.toString(QUrl::FullyEncoded);
            }
            changed |= kept != plain;
            query.addQueryItem(name, kept == plain ? value : QString::fromLatin1(QUrl::toPercentEncoding(kept)));
        }
        if (!changed)
            return url;
        QUrl stored = url;
        stored.setQuery(query);
        return stored;
    }

    // Servers repeat the address they were asked for in several headers, so
    // only those that decide how long and how to read an entry are kept.
    QNetworkCacheMetaData storedMetaData(QNetworkCacheMetaData metaData)
    {
        static constexpr std::array kept { "age", "cache-control", "content-encoding", "content-length", "content-type",
            "date", "etag", "expires", "last-modified", "location", "pragma" };
        metaData.setUrl(storedUrl(metaData.url()));
        auto headers = metaData.rawHeaders();
        headers.removeIf([](const QNetworkCacheMetaData::RawHeader& header) {
            return std::ranges::none_of(
                kept, [&](const char *name) { return header.first.compare(name, Qt::CaseInsensitive) == 0; });
        });
        metaData.setRawHeaders(headers);
        auto attributes = metaData.attributes();
        attributes.remove(QNetworkRequest::RedirectionTargetAttribute);
        metaData.setAttributes(attributes);
        return metaData;
    }

    // A redirect is useless without its target, so one that leads to an
    // address with a credential is not stored at all.
    bool redirectsToCredential(const QNetworkCacheMetaData& metaData)
    {
        return std::ranges::any_of(metaData.rawHeaders(), [](const QNetworkCacheMetaData::RawHeader& header) {
            const QUrl target = QUrl::fromEncoded(header.second);
            return header.first.compare("location", Qt::CaseInsensitive) == 0 && storedUrl(target) != target;
        });
    }

} // namespace

qint64 availableBytes(const QString& path)
{
    if (path.isEmpty())
        return -1;
    QFileInfo existing(path);
    while (!existing.exists()) {
        const QString parent = existing.absolutePath();
        if (parent == existing.absoluteFilePath())
            return -1;
        existing = QFileInfo(parent);
    }
    const QStorageInfo storage(existing.absoluteFilePath());
    if (!storage.isValid() || !storage.isReady())
        return -1;
    return storage.bytesAvailable();
}

bool isLow(const QString& path)
{
    const qint64 available = availableBytes(path);
    return available >= 0 && available < LowThresholdBytes;
}

bool isFull(const QString& path)
{
    const qint64 available = availableBytes(path);
    return available >= 0 && available < 1024 * 1024;
}

qint64 removeRegenerable(const QStringList& directories, const QStringList& logs)
{
    qint64 removed = 0;
    const auto removeFile = [&removed](const QFileInfo& file) {
        const qint64 size = file.size();
        if (QFile::remove(file.absoluteFilePath()))
            removed += size;
    };
    for (const QString& directory : directories) {
        if (directory.isEmpty())
            continue;
        QDirIterator entries(directory, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
        while (entries.hasNext())
            removeFile(entries.nextFileInfo());
    }
    for (const QString& log : logs) {
        for (const QString& rotated : { log + QStringLiteral(".1"), log + QStringLiteral(".2") }) {
            if (const QFileInfo info(rotated); info.isFile())
                removeFile(info);
        }
    }
    return removed;
}

void removeRetiredCaches(const QString& cacheRoot)
{
    if (cacheRoot.isEmpty())
        return;
    for (const QString& retired : { QStringLiteral("network-cache"), QStringLiteral("qml-image-cache/artwork") })
        QDir(QDir(cacheRoot).filePath(retired)).removeRecursively();
}

LowSpaceProbe::LowSpaceProbe(QString path)
    : m_path(std::move(path))
{
}

void LowSpaceProbe::setPath(const QString& path)
{
    if (path == m_path)
        return;
    m_path = path;
    m_checked.invalidate();
}

bool LowSpaceProbe::low()
{
    if (!m_checked.isValid() || m_checked.elapsed() >= 1000) {
        m_low = isLow(m_path);
        m_checked.start();
    }
    return m_low;
}

QNetworkCacheMetaData GuardedDiskCache::metaData(const QUrl& url)
{
    return QNetworkDiskCache::metaData(storedUrl(url));
}

QIODevice *GuardedDiskCache::data(const QUrl& url)
{
    return QNetworkDiskCache::data(storedUrl(url));
}

bool GuardedDiskCache::remove(const QUrl& url)
{
    return QNetworkDiskCache::remove(storedUrl(url));
}

// Every entry is written through here, also one Qt refreshes after a server
// answered "not modified".
QIODevice *GuardedDiskCache::prepare(const QNetworkCacheMetaData& metaData)
{
    m_space.setPath(cacheDirectory());
    if (m_space.low() || redirectsToCredential(metaData))
        return nullptr;
    return QNetworkDiskCache::prepare(storedMetaData(metaData));
}

DiskCachePartition::DiskCachePartition(GuardedDiskCache *cache, const QString& partition)
    : m_cache(cache)
    , m_partition(partition)
{
}

QString DiskCachePartition::fingerprint(const QByteArray& headers)
{
    return marker + QString::fromLatin1(QCryptographicHash::hash(headers, QCryptographicHash::Sha256).toHex());
}

bool DiskCachePartition::isFingerprint(const QString& text)
{
    return text.startsWith(marker);
}

// Stored addresses come back from the cache with their partition.
QUrl DiskCachePartition::partitioned(QUrl url) const
{
    static const QString name = QStringLiteral("spool-headers");
    QUrlQuery query(url);
    if (query.queryItemValue(name) == m_partition)
        return url;
    query.addQueryItem(name, m_partition);
    url.setQuery(query);
    return url;
}

QNetworkCacheMetaData DiskCachePartition::metaData(const QUrl& url)
{
    return m_cache ? m_cache->metaData(partitioned(url)) : QNetworkCacheMetaData();
}

void DiskCachePartition::updateMetaData(const QNetworkCacheMetaData& metaData)
{
    QNetworkCacheMetaData kept = metaData;
    kept.setUrl(partitioned(metaData.url()));
    if (m_cache)
        m_cache->updateMetaData(kept);
}

QIODevice *DiskCachePartition::data(const QUrl& url)
{
    return m_cache ? m_cache->data(partitioned(url)) : nullptr;
}

bool DiskCachePartition::remove(const QUrl& url)
{
    return m_cache && m_cache->remove(partitioned(url));
}

qint64 DiskCachePartition::cacheSize() const
{
    return m_cache ? m_cache->cacheSize() : 0;
}

QIODevice *DiskCachePartition::prepare(const QNetworkCacheMetaData& metaData)
{
    QNetworkCacheMetaData kept = metaData;
    kept.setUrl(partitioned(metaData.url()));
    return m_cache ? m_cache->prepare(kept) : nullptr;
}

void DiskCachePartition::insert(QIODevice *device)
{
    if (m_cache)
        m_cache->insert(device);
}

void DiskCachePartition::clear()
{
    if (m_cache)
        m_cache->clear();
}

} // namespace Spool::StorageSpace
