#include "common/FileLock.h"

#include <QDeadlineTimer>
#include <QThread>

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
    for (const QDeadlineTimer end(waitMs);; QThread::msleep(20)) {
        if (const State state = tryNow(); state != State::Busy || end.hasExpired())
            return state;
    }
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

} // namespace Spool
