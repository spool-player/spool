#pragma once

#include <cstdlib>
#if defined(__GLIBC__)
#include <malloc.h>
#include <string_view>
#endif

namespace Spool {

#if defined(__GLIBC__) && defined(__linux__)
inline bool heapArenaLimitOverridden()
{
    if (std::getenv("MALLOC_ARENA_MAX"))
        return true;
    const char *value = std::getenv("GLIBC_TUNABLES");
    if (!value)
        return false;
    const std::string_view tunables(value);
    return tunables.starts_with("glibc.malloc.arena_max=")
        || tunables.find(":glibc.malloc.arena_max=") != std::string_view::npos;
}
#endif

// Set this before starting threads. Otherwise short-lived decoder threads
// can scatter live allocations across more arenas than trimming can reclaim.
inline void limitHeapArenas()
{
#if defined(__GLIBC__) && defined(__linux__)
    if (!heapArenaLimitOverridden())
        mallopt(M_ARENA_MAX, 4);
#endif
}

// After a large release, glibc can keep pages in the arenas of threads
// that have already exited. Walk the arenas off the GUI and render threads.
inline void trimHeap()
{
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

} // namespace Spool
