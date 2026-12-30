#pragma once

#include <iostream>

namespace SpoolTests {

[[noreturn]] void failRequirement(const char *message);

// Test selectors run in isolated children, so a failed requirement terminates
// only its selector and leaves the supervisor free to collect sibling results.
inline void require(bool condition, const char *message)
{
    if (!condition)
        failRequirement(message);
}

} // namespace SpoolTests
