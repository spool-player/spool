#include "StorageSpace.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QStorageInfo>

#include <utility>

namespace Spool::StorageSpace {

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
    for (const QString& retired :
        { QStringLiteral("network-cache"), QStringLiteral("qml-image-cache/artwork/local-thumbnails-v1") })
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

QIODevice *GuardedDiskCache::prepare(const QNetworkCacheMetaData& metaData)
{
    m_space.setPath(cacheDirectory());
    if (m_space.low())
        return nullptr;
    return QNetworkDiskCache::prepare(metaData);
}

} // namespace Spool::StorageSpace
