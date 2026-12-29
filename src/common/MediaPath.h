#pragma once

#include <QDir>
#include <QFileInfo>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace Spool {

struct MediaPath {
    QString path;
    QString key;
};

// A handle to a mapped or substituted drive can name its target instead.
// Keep the chosen path for I/O and fold only case and separators for lookup.
inline MediaPath windowsMediaPath(const QString& path, QString resolved)
{
    if (path.isEmpty())
        return {};
    resolved.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (resolved.startsWith(QStringLiteral("//?/")))
        resolved.remove(0, 4);
    if (path.size() >= 3 && path.at(1) == QLatin1Char(':') && resolved.size() >= 3 && resolved.at(1) == QLatin1Char(':')
        && path.front().toUpper() == resolved.front().toUpper())
        return { resolved, resolved };
    return { path, path.toCaseFolded().replace(QLatin1Char('\\'), QLatin1Char('/')) };
}

// Qt alone can retain the caller's capitalization and DOS short names.
inline MediaPath mediaPath(const QFileInfo& info)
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
        return windowsMediaPath(path, {});
    const DWORD size = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
    QString resolved(size, Qt::Uninitialized);
    const DWORD length = size
        ? GetFinalPathNameByHandleW(handle, reinterpret_cast<LPWSTR>(resolved.data()), size, FILE_NAME_NORMALIZED)
        : 0;
    CloseHandle(handle);
    if (length && length < size) {
        resolved.truncate(length);
        return windowsMediaPath(path, resolved);
    }
    return windowsMediaPath(path, {});
#else
    return { path, path };
#endif
}

} // namespace Spool
