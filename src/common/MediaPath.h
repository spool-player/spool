#pragma once

#include <QDir>
#include <QFileInfo>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace Spool {

// Use the filesystem's spelling for both the library key and offline lookup.
// Qt alone can retain the caller's capitalization and DOS short names.
inline QString mediaPath(const QFileInfo& info)
{
    const QString path = info.canonicalFilePath();
#ifdef Q_OS_WIN
    if (path.isEmpty())
        return {};
    const QString native = QDir::toNativeSeparators(path);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return path;
    const DWORD size = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
    QString resolved(size, Qt::Uninitialized);
    const DWORD length = size
        ? GetFinalPathNameByHandleW(handle, reinterpret_cast<LPWSTR>(resolved.data()), size, FILE_NAME_NORMALIZED)
        : 0;
    CloseHandle(handle);
    if (length && length < size) {
        resolved.truncate(length);
        resolved = QDir::fromNativeSeparators(resolved);
        if (resolved.startsWith(QStringLiteral("//?/UNC/")))
            return QStringLiteral("//") + resolved.mid(8);
        if (resolved.size() > 5 && resolved.startsWith(QStringLiteral("//?/")) && resolved.at(5) == QLatin1Char(':'))
            return resolved.mid(4);
    }
#endif
    return path;
}

} // namespace Spool
