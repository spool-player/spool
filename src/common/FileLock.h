#pragma once

#include <QFile>

#include <atomic>
#include <optional>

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

    // Waits only for a busy lock. On the main thread only with Closing, as Spool
    // ends: what is left of one second for all files together.
    static constexpr int Closing = -1;
    static inline std::atomic<int> closingLeftMs = 1000;
    State take(int waitMs = 0);
    // Only for a name that no other process will ever ask for.
    void remove();

private:
    State tryNow();

    QFile m_file;
    bool m_mine = false;
};

// A lifetime lock. Keep the local claim even when the profile can lock:
// a network volume may stop supporting locks between two launches.
class InstanceLock {
public:
    explicit InstanceLock(const QString& path);
    FileLock::State take(int waitMs = 0);
    void remove();

private:
    std::optional<FileLock> m_local;
    FileLock m_profile;
};

} // namespace Spool
