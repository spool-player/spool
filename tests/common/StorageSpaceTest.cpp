#include "common/StorageSpace.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QUrl>

#include <memory>

using SpoolTests::require;

namespace {

void writeFile(const QString& path, qsizetype size)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    require(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(QByteArray(size, 'x')) == size,
        "fixture file should be written");
}

QByteArray everythingIn(const QString& directory)
{
    QByteArray all;
    QDirIterator entries(directory, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (entries.hasNext()) {
        QFile file(entries.next());
        require(file.open(QIODevice::ReadOnly), "a cache file should open");
        all += file.fileName().toUtf8() + file.readAll();
    }
    return all;
}

// Plex takes its sign-in token in the picture's address, which Qt writes into
// the cache file. The picture stays cached, the token does not.
void diskCacheKeepsNoCredential()
{
    QTemporaryDir directory;
    Spool::StorageSpace::GuardedDiskCache cache;
    cache.setCacheDirectory(directory.path());
    const auto picture = [](const QString& token) {
        return QUrl(QStringLiteral("https://server.invalid/photo?width=300&url=%2Fthumb%2F1&X-Plex-Token=") + token);
    };
    const auto store = [&](const QUrl& url, const QByteArray& bytes) {
        QNetworkCacheMetaData metaData;
        metaData.setUrl(url);
        metaData.setSaveToDisk(true);
        metaData.setRawHeaders({ { "Content-Type", "image/png" }, { "Content-Location", url.toEncoded() } });
        QIODevice *device = cache.prepare(metaData);
        require(device && device->write(bytes) == bytes.size(), "the cache should take a picture");
        cache.insert(device);
    };
    const auto cached = [&](const QUrl& url) {
        const std::unique_ptr<QIODevice> device(cache.data(url));
        return device ? device->readAll() : QByteArray();
    };
    const QUrl alice = picture(QStringLiteral("alice%2Bsecret"));
    const QUrl bob = picture(QStringLiteral("bob-secret"));
    const QUrl plain(QStringLiteral("https://server.invalid/photo?tag=abc"));
    store(alice, "alice's picture");
    store(bob, "bob's picture");
    store(plain, "plain picture");
    require(cached(alice) == "alice's picture" && cached(bob) == "bob's picture" && cached(plain) == "plain picture",
        "each account should find its own picture again");

    auto metaData = cache.metaData(alice);
    require(metaData.isValid() && metaData.rawHeaders().size() == 1,
        "only the header that repeats the address should be dropped");
    metaData.setUrl(alice);
    metaData.setRawHeaders({ { "Content-Type", "image/png" }, { "X-Refreshed", "yes" } });
    cache.updateMetaData(metaData);
    require(cached(alice) == "alice's picture" && cache.metaData(alice).rawHeaders().size() == 2,
        "a server's \"not modified\" should refresh the stored entry");

    const QByteArray files = everythingIn(directory.path());
    require(files.contains("X-Plex-Token") && files.contains("tag=abc"), "addresses should be readable in the files");
    require(!files.contains("+secret") && !files.contains("%2Bsecret") && !files.contains("bob-secret"),
        "no file may hold a sign-in token");
    require(cache.remove(alice) && cached(alice).isEmpty() && cached(bob) == "bob's picture",
        "removing one account's picture should keep the other's");
}

} // namespace

// On a nearly full volume the startup prune frees the caches and the rotated
// logs, but keeps each current log: at that point it is the last session's,
// the evidence of the crash that may have filled the disk.
SPOOL_TEST_MAIN("storage-space")
{
    QTemporaryDir directory;
    require(directory.isValid(), "storage directory should exist");
    const QDir root(directory.path());
    const QString images = root.filePath(QStringLiteral("cache/qml-image-cache"));
    const QString artwork = root.filePath(QStringLiteral("cache/artwork-cache"));
    writeFile(images + QStringLiteral("/a.png"), 100);
    writeFile(artwork + QStringLiteral("/data8/f/entry.d"), 200);
    const QString appLog = root.filePath(QStringLiteral("logs/spool.log"));
    const QString mpvLog = root.filePath(QStringLiteral("logs/spool-mpv.log"));
    for (const QString& log : { appLog, mpvLog }) {
        writeFile(log, 10);
        writeFile(log + QStringLiteral(".1"), 20);
        writeFile(log + QStringLiteral(".2"), 30);
    }
    const QString durable = root.filePath(QStringLiteral("logs/state.sqlite"));
    writeFile(durable, 40);

    const qint64 freed = Spool::StorageSpace::removeRegenerable({ images, artwork }, { appLog, mpvLog });
    require(freed == 100 + 200 + 2 * (20 + 30), "the prune should report the bytes it removed");
    require(QFileInfo::exists(appLog) && QFileInfo::exists(mpvLog), "the current logs must be kept");
    for (const QString& log : { appLog, mpvLog })
        require(!QFileInfo::exists(log + QStringLiteral(".1")) && !QFileInfo::exists(log + QStringLiteral(".2")),
            "rotated logs should go");
    require(QDir(images).isEmpty(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot) && QFileInfo(images).isDir()
            && !QFileInfo::exists(artwork + QStringLiteral("/data8/f/entry.d")) && QFileInfo(artwork).isDir(),
        "cache contents should go, their directories stay");
    require(QFileInfo::exists(durable), "nothing outside the caches and rotated logs is touched");

    // An install updated from a release that kept a main network cache, or an
    // artwork cache with whole addresses in it, loses both at startup.
    const QDir cache(root.filePath(QStringLiteral("cache")));
    const QStringList retired { QStringLiteral("network-cache/data8/f/entry.d"),
        QStringLiteral("qml-image-cache/artwork/data8/f/entry.d") };
    const QStringList current { QStringLiteral("qml-image-cache/pictures/data8/f/entry.d"),
        QStringLiteral("qml-image-cache/local-thumbnails/thumbnail.jpg") };
    for (const QString& path : retired + current)
        writeFile(cache.filePath(path), 10);
    Spool::StorageSpace::removeRetiredCaches(cache.path());
    require(!QFileInfo::exists(cache.filePath(QStringLiteral("network-cache")))
            && !QFileInfo::exists(cache.filePath(QStringLiteral("qml-image-cache/artwork"))),
        "retired cache directories are removed whole");
    for (const QString& path : current)
        require(QFileInfo::exists(cache.filePath(path)), "the caches this release uses are kept");

    diskCacheKeepsNoCredential();
    return 0;
}
