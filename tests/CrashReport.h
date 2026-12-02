#pragma once

namespace SpoolTests {

// Makes a dying selector say why in its own log: the uncaught exception
// (type and what()) or the fatal signal / Windows exception, followed by a
// symbolised backtrace, all on stderr and prefixed "spool-test-crash: ".
// Every previous handler still runs afterwards, so the process dies with the
// same signal or NTSTATUS and platform crash reporters are unaffected.
// Mobile test bundles report only the uncaught exception: their OS crash
// reporter owns fatal signals and stacks.
void installCrashReport();

// "SIGABRT", "EXCEPTION_ACCESS_VIOLATION", ... for a crashed child's exit code
// as QProcess reports it (Unix signal number, Windows NTSTATUS); else nullptr.
const char *crashName(int exitCode);

} // namespace SpoolTests
