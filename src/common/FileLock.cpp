#include "common/FileLock.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QStandardPaths>
#include <QThread>

#include <algorithm>

#ifdef Q_OS_WIN
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <sys/file.h>
#endif

namespace Spool {

FileLock::State FileLock::take(int waitMs)
{
    const int limit = waitMs == Closing ? std::max(0, closingLeftMs.load()) : waitMs;
    QElapsedTimer waited;
    waited.start();
    State state = tryNow();
    while (state == State::Busy && waited.elapsed() < limit) {
        QThread::msleep(20);
        state = tryNow();
    }
    if (waitMs == Closing)
        closingLeftMs -= int(waited.elapsed());
    return state;
}

FileLock::State FileLock::tryNow()
{
    if (m_mine)
        return State::Mine;
    // Qt keeps the file from programs that Spool starts.
    if (!m_file.isOpen() && !m_file.open(QIODevice::ReadWrite))
        return State::Impossible;
#ifdef Q_OS_WIN
    OVERLAPPED start {};
    m_mine = LockFileEx(reinterpret_cast<HANDLE>(_get_osfhandle(m_file.handle())),
        LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &start);
    const bool busy = !m_mine && GetLastError() == ERROR_LOCK_VIOLATION;
#else
    m_mine = flock(m_file.handle(), LOCK_EX | LOCK_NB) == 0;
    const bool busy = !m_mine && errno == EWOULDBLOCK;
#endif
    return m_mine ? State::Mine : busy ? State::Busy : State::Impossible;
}

void FileLock::remove()
{
    m_file.close();
    m_mine = false;
    m_file.remove();
}

InstanceLock::InstanceLock(const QString& path)
    : m_profile(path)
{
#if !defined(SPOOL_ANDROID) && !defined(SPOOL_APPLE_MOBILE) && !defined(SPOOL_WEBOS)
    const QFileInfo file(path);
    const QString directory = file.dir().canonicalPath();
#ifdef Q_OS_WIN
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
#else
    const QString base = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
#endif
    if (directory.isEmpty() || !QFileInfo(directory).isDir() || base.isEmpty())
        return;
    const QString local = QDir(base).filePath(QStringLiteral("spool-locks"));
    if (QDir().mkpath(local)) {
        const QByteArray key = QDir(directory).filePath(file.fileName()).toUtf8();
        m_local.emplace(QDir(local).filePath(
            QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Sha256).toHex())));
    }
#endif
}

void InstanceLock::remove()
{
    if (m_local)
        m_local->remove();
    m_profile.remove();
}

FileLock::State InstanceLock::take(int waitMs)
{
    using State = FileLock::State;
    const auto local = m_local ? m_local->take(waitMs) : State::Impossible;
    if (local == State::Busy)
        return State::Busy;
    const auto profile = m_profile.take(waitMs);
    return profile == State::Impossible ? local : profile;
}

} // namespace Spool
