#pragma once

#include <QByteArray>
#include <QDir>
#include <QFileInfo>
#include <QStringList>

namespace Spool {

struct DownloadVolume {
    bool connected = true;
    QByteArray fileSystem;
    qint64 fatLimit = 1LL << 32;
    QString mountPoint = {};
    // Free bytes, or -1 to ask the system.
    qint64 available = -1;

    bool tooLarge(qint64 bytes) const
    {
        // FAT stores a file's byte count in an unsigned 32-bit field.
        if (bytes < fatLimit)
            return false;
        const auto type = fileSystem.toLower();
        return type == "vfat" || type == "fat32" || type == "fat" || type == "msdos" || type == "msdosfs";
    }

    static QString locate(const QString& relative, qint64 bytes, const QStringList& folders)
    {
        if (relative.isEmpty() || !QDir::isRelativePath(relative) || QDir::cleanPath(relative) != relative
            || relative.startsWith(QStringLiteral("../")))
            return {};
        for (const auto& folder : folders) {
            const QFileInfo file(QDir(folder).filePath(relative));
            if (file.isFile() && (bytes < 0 || file.size() == bytes))
                return folder;
        }
        return {};
    }

    // webOS mounts a partition under /tmp/usb/<disk>/<partition>.
    // Its parent can still be a perfectly writable temporary directory.
    static bool usbMounted(const QString& path, const QString& root)
    {
        return root.startsWith(QStringLiteral("/tmp/usb/")) && root.count(QLatin1Char('/')) >= 4
            && (path == root || path.startsWith(root + QLatin1Char('/')));
    }
};

} // namespace Spool
