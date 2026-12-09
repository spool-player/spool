#pragma once

#include <QByteArrayView>
#include <QString>
#include <QStringList>

namespace Spool::CoreDumps {

// The most an opted-in dump may write, and the largest leftover dump the
// startup sweep keeps.
inline constexpr qint64 RetainedLimitBytes = 256LL * 1024 * 1024;

// Whether the kernel writes this process's dumps into its working directory:
// always on webOS (core_pattern is "core", inside a partition the OS and every
// developer app share), and on Linux systems whose core_pattern is a relative
// path rather than a pipe or an absolute path.
bool landInWorkingDirectory();
// The same verdict for one kernel.core_pattern value.
bool landInWorkingDirectory(QByteArrayView corePattern);

// Stops the kernel writing dumps, unless SPOOL_CORE_DUMPS=1 asks for one,
// which is then capped at RetainedLimitBytes. Call it again once launch
// parameters have changed the environment.
void limit();

// Deletes this executable's dumps (files named core or core.<n>) from each of
// directories, all but the newest, and that one too if it is larger than
// limitBytes. Returns the paths it removed, for the log.
QStringList removeStale(
    const QStringList& directories, const QString& executable, qint64 limitBytes = RetainedLimitBytes);

} // namespace Spool::CoreDumps
