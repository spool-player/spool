#pragma once

#include <cstdlib>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace Spool {

// After a large release, glibc can keep pages in the arenas of threads
// that have already exited. Walk the arenas off the GUI and render threads.
inline void trimHeap()
{
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

} // namespace Spool
