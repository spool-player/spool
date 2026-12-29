#pragma once

#include <QDir>
#include <QStorageInfo>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#elif defined(Q_OS_MACOS)
#include <sys/mount.h>
#endif

namespace Spool {

inline bool networkFileSystem(const QByteArray& type)
{
    return type == "nfs" || type == "nfs4" || type == "cifs" || type == "smb3" || type == "smbfs"
        || type == "fuse.sshfs" || type == "fuse.rclone" || type == "fuse.davfs" || type == "fuse.davfs2"
        || type == "fuse.gvfsd-fuse" || type == "fuse.s3fs" || type == "fuse.smbnetfs";
}

inline bool isNetworkDrive(const QString& folder)
{
#ifdef Q_OS_WIN
    auto root = QStorageInfo(folder).rootPath();
    if (root.isEmpty())
        return false;
    if (!root.endsWith(QLatin1Char('/')))
        root += QLatin1Char('/');
    root = QDir::toNativeSeparators(root);
    return GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16())) == DRIVE_REMOTE;
#elif defined(Q_OS_MACOS)
    struct statfs info {};
    return statfs(QFile::encodeName(folder).constData(), &info) == 0 && !(info.f_flags & MNT_LOCAL);
#elif defined(Q_OS_LINUX)
    return networkFileSystem(QStorageInfo(folder).fileSystemType());
#else
    Q_UNUSED(folder)
    return false;
#endif
}

} // namespace Spool
