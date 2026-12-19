#include "StorageSpace.h"

#include "media/MediaTypes.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QStorageInfo>
#include <QUrlQuery>

#include <algorithm>
#include <utility>

namespace Spool::StorageSpace {

namespace {

    // The address an entry is stored under: each credential becomes its
    // fingerprint, so two accounts on one server still keep separate entries.
    // Qt calls the cache's own virtual functions with an address that went
    // through here already, so a fingerprint stays as it is.
    QUrl storedUrl(const QUrl& url, QList<QByteArray> *credentials = nullptr)
    {
        static const QString marker = QStringLiteral("spool-sha256-");
        const auto fingerprint = [&](const QString& value) {
            if (value.isEmpty() || (value.startsWith(marker) && value.size() == marker.size() + 64))
                return value;
            if (credentials)
                *credentials << value.toUtf8() << QUrl::toPercentEncoding(value);
            return marker
                + QString::fromLatin1(QCryptographicHash::hash(value.toUtf8(), QCryptographicHash::Sha256).toHex());
        };
        QUrl stored = url;
        if (!url.password().isEmpty())
            stored.setPassword(fingerprint(url.password(QUrl::FullyDecoded)));
        if (!url.hasQuery())
            return stored;
        const auto items = QUrlQuery(url).queryItems(QUrl::FullyEncoded);
        QUrlQuery query;
        bool changed = false;
        for (const auto& [name, value] : items) {
            const bool credential = isDiagnosticCredentialKey(QUrl::fromPercentEncoding(name.toUtf8()));
            const QString kept = credential ? fingerprint(QUrl::fromPercentEncoding(value.toUtf8())) : value;
            changed |= kept != value;
            query.addQueryItem(name, kept);
        }
        if (changed)
            stored.setQuery(query);
        return stored;
    }

    QNetworkCacheMetaData storedMetaData(QNetworkCacheMetaData metaData)
    {
        QList<QByteArray> credentials;
        metaData.setUrl(storedUrl(metaData.url(), &credentials));
        // A reply can repeat the address it was asked for, as a redirect does.
        auto headers = metaData.rawHeaders();
        headers.removeIf([&](const QNetworkCacheMetaData::RawHeader& header) {
            return std::ranges::any_of(
                credentials, [&](const QByteArray& credential) { return header.second.contains(credential); });
        });
        metaData.setRawHeaders(headers);
        return metaData;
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

void GuardedDiskCache::updateMetaData(const QNetworkCacheMetaData& metaData)
{
    QNetworkDiskCache::updateMetaData(storedMetaData(metaData));
}

QIODevice *GuardedDiskCache::data(const QUrl& url)
{
    return QNetworkDiskCache::data(storedUrl(url));
}

bool GuardedDiskCache::remove(const QUrl& url)
{
    return QNetworkDiskCache::remove(storedUrl(url));
}

QIODevice *GuardedDiskCache::prepare(const QNetworkCacheMetaData& metaData)
{
    m_space.setPath(cacheDirectory());
    if (m_space.low())
        return nullptr;
    return QNetworkDiskCache::prepare(storedMetaData(metaData));
}

} // namespace Spool::StorageSpace
