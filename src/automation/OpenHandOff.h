#pragma once

#include <QList>
#include <QUrl>

#include <chrono>
#include <memory>

namespace Spool {
class InstanceLock;

// One process at a time plays from a data directory's database. The first one
// there holds `lock` for its lifetime; a later launch with something to open
// gives it to the running app through the app's private command server.
enum class HandOff {
    // Nobody else is running on this data directory: open it here.
    OpenHere,
    // The running app has it.
    Delivered,
    // An app is running but did not confirm receipt. Never open a second player.
    Unreachable,
    // The directory cannot be locked, so nobody can tell whether one runs.
    CannotLock,
};

// Discovery and the shell taking a request each get their own wait.
inline constexpr std::chrono::milliseconds OpenHandOffWait { 30'000 };

// `wait` covers an app that is still starting. With nothing to open this only
// takes the lock if it is free.
HandOff handOffOpenRequest(const QList<QUrl>& urls, const QString& dataDirectory, std::unique_ptr<InstanceLock>& lock,
    std::chrono::milliseconds wait);

} // namespace Spool
