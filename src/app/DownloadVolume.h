#pragma once

#include <QByteArray>
#include <QString>

namespace Spool {

struct DownloadVolume {
    bool connected = true;
    QByteArray fileSystem;

    bool tooLarge(qint64 bytes) const
    {
        // FAT stores a file's byte count in an unsigned 32-bit field.
        if (bytes < (1LL << 32))
            return false;
        const auto type = fileSystem.toLower();
        return type == "vfat" || type == "fat32" || type == "fat" || type == "msdos" || type == "msdosfs";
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
