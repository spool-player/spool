#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QString>
#include <QStringList>

namespace Spool::CoreDumps {

// The most an opted-in dump may write, and the largest leftover dump the
// startup sweep keeps.
inline constexpr qint64 RetainedLimitBytes = 256LL * 1024 * 1024;

// kernel.core_pattern, which says where and under what name the kernel
// writes this process's dumps: read from /proc on Linux, "core" on webOS
// when its jail hides /proc/sys, empty elsewhere.
QByteArray corePattern();

// Whether dumps land in the working directory: on webOS, inside a partition
// the OS and every developer app share, and on Linux systems whose
// core_pattern is a relative path rather than a pipe or an absolute path.
bool landInWorkingDirectory(QByteArrayView corePattern);
// Whether removeStale finds the dumps corePattern names: exactly "core"
// (with core_uses_pid, core.<pid>) or "core.%p", the kernel's own default
// and webOS's. Names any other pattern gives (%e, %t, a subdirectory, another
// stem) are not derived, so those dumps are limited but never swept.
bool sweepable(QByteArrayView corePattern);

// Stops the kernel writing dumps, unless SPOOL_CORE_DUMPS=1 asks for one,
// which is then capped at RetainedLimitBytes. Call it again once launch
// parameters have changed the environment.
void limit();

// Deletes this executable's dumps from each of directories, all but the
// newest, and that one too if it is larger than limitBytes. A dump is a file
// named core or core.<n> whose ELF notes (NT_AUXV, NT_FILE) say the program
// that dumped it, the file mapped at its entry point, is executable at this
// very path; any file that cannot be read as such stays. Returns the paths
// it removed, for the log.
QStringList removeStale(
    const QStringList& directories, const QString& executable, qint64 limitBytes = RetainedLimitBytes);

} // namespace Spool::CoreDumps
