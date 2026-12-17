#include "common/StorageSpace.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

using SpoolTests::require;

namespace {

void writeFile(const QString& path, qsizetype size)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    require(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(QByteArray(size, 'x')) == size,
        "fixture file should be written");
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

    // An install updated from a release that kept a main network cache, and
    // local thumbnails inside the artwork cache, loses both at startup.
    const QDir cache(root.filePath(QStringLiteral("cache")));
    const QStringList retired { QStringLiteral("network-cache/data8/f/entry.d"),
        QStringLiteral("qml-image-cache/artwork/local-thumbnails-v1/thumbnail.jpg") };
    const QStringList current { QStringLiteral("qml-image-cache/artwork/data8/f/entry.d"),
        QStringLiteral("qml-image-cache/local-thumbnails/thumbnail.jpg") };
    for (const QString& path : retired + current)
        writeFile(cache.filePath(path), 10);
    Spool::StorageSpace::removeRetiredCaches(cache.path());
    require(!QFileInfo::exists(cache.filePath(QStringLiteral("network-cache")))
            && !QFileInfo::exists(cache.filePath(QStringLiteral("qml-image-cache/artwork/local-thumbnails-v1"))),
        "retired cache directories are removed whole");
    for (const QString& path : current)
        require(QFileInfo::exists(cache.filePath(path)), "the caches this release uses are kept");
    return 0;
}
