#pragma once

#include <QElapsedTimer>
#include <QNetworkDiskCache>
#include <QPointer>
#include <QString>
#include <QStringList>

namespace Spool::StorageSpace {

// Below this much free space the next SQLite WAL frame can fail with
// SQLITE_FULL. The app then prunes its own caches and stops optional writes
// so that accounts and settings can still be saved.
inline constexpr qint64 LowThresholdBytes = 64LL * 1024 * 1024;

// Free bytes an unprivileged writer can use on the volume holding path (or
// its nearest existing parent), or -1 when the volume cannot be queried.
qint64 availableBytes(const QString& path);
bool isLow(const QString& path);
// Too little for the smallest save.
bool isFull(const QString& path);

// The one notice about it. Saving to the database stays off for the session.
inline constexpr QLatin1StringView FullNotice("Storage is full. Spool could not save; free space and restart.");

// Deletes regenerable files: everything inside each of directories (which
// stay in place) and the rotated copies (.1, .2) of each of logs. The logs
// themselves stay: at startup they hold the last session, the evidence of
// whatever filled the disk. Returns the bytes removed.
qint64 removeRegenerable(const QStringList& directories, const QStringList& logs);

// Deletes what earlier releases cached under cacheRoot and this one never
// reads: the main network cache, and the artwork cache whose entries could
// hold a sign-in token.
void removeRetiredCaches(const QString& cacheRoot);

// Free space for checks on write paths: re-read at most once a second.
class LowSpaceProbe final {
public:
    explicit LowSpaceProbe(QString path = {});
    void setPath(const QString& path);
    bool low();

private:
    QString m_path;
    QElapsedTimer m_checked;
    bool m_low = false;
};

// A network disk cache that stores nothing while the volume is low on space,
// and never writes a credential: Qt keeps each entry's whole address in its
// file, and some servers take their sign-in token in the address.
class GuardedDiskCache final : public QNetworkDiskCache {
public:
    using QNetworkDiskCache::QNetworkDiskCache;
    QNetworkCacheMetaData metaData(const QUrl& url) override;
    QIODevice *data(const QUrl& url) override;
    bool remove(const QUrl& url) override;
    QIODevice *prepare(const QNetworkCacheMetaData& metaData) override;

private:
    LowSpaceProbe m_space;
};

// The part of a disk cache that holds what was fetched with one set of request
// headers. Qt knows an entry by its address alone and does not tell the cache
// which headers a request had, so each set has its own network manager with
// one of these; `partition` is the headers' fingerprint.
class DiskCachePartition final : public QAbstractNetworkCache {
public:
    DiskCachePartition(GuardedDiskCache *cache, const QString& partition);
    static QString fingerprint(const QByteArray& headers);
    static bool isFingerprint(const QString& text);

    QNetworkCacheMetaData metaData(const QUrl& url) override;
    void updateMetaData(const QNetworkCacheMetaData& metaData) override;
    QIODevice *data(const QUrl& url) override;
    bool remove(const QUrl& url) override;
    qint64 cacheSize() const override;
    QIODevice *prepare(const QNetworkCacheMetaData& metaData) override;
    void insert(QIODevice *device) override;
    void clear() override;

private:
    QUrl partitioned(QUrl url) const;

    QPointer<GuardedDiskCache> m_cache;
    QString m_partition;
};

} // namespace Spool::StorageSpace
