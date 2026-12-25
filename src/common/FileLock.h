#pragma once

#include <QFile>

namespace Spool {

// A lock that one window holds at a time. The system drops it with the process,
// however that ends, so the file itself says nothing and is never deleted.
class FileLock {
public:
    enum class State {
        Mine,
        Busy, // Another window has it.
        // This folder cannot lock: read-only, full, or on a server without locks.
        // Go on as the only window, and ask again next time.
        Impossible,
    };

    explicit FileLock(const QString& path)
        : m_file(path)
    {
    }

    // Waits only for a busy lock. Not on the main thread, but as Spool closes.
    State take(int waitMs = 0);

private:
    State tryNow();

    QFile m_file;
    bool m_mine = false;
};

} // namespace Spool
