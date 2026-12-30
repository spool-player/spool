#pragma once

#include <sys/stat.h>

namespace Spool::LinuxFilePermissions {

// Set once at startup, before any worker can create files. Never relax the
// process mask to publish media while private data is being written.
inline mode_t sessionMask = 0077;

inline void makePrivate()
{
    sessionMask = umask(0077);
}

} // namespace Spool::LinuxFilePermissions
