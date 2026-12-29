#pragma once

#include <QSaveFile>
#include <QThread>

#include <functional>

namespace Spool {

inline bool savePrivateFile(
    const QString& path, const QByteArray& data, const std::function<bool(QSaveFile&)>& commit = &QSaveFile::commit)
{
    // On Windows a reader can keep the target from being replaced even
    // under a write lock. A failed commit discards the temporary file,
    // so write the same bytes again while the caller still holds the lock.
    // Five tries, however long one takes: a slow disk must not use them up.
    for (int pauseMs = 10;; pauseMs *= 2) {
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
            || file.write(data) != data.size())
            return false;
        if (commit(file))
            return true;
        if (file.error() != QFileDevice::RenameError || pauseMs > 80)
            return false;
        QThread::msleep(pauseMs);
    }
}

} // namespace Spool
