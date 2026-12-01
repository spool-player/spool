#include "TestMain.h"
#include <QtGlobal>

namespace {
int mediaInterpreter(int argc, char **argv)
{
    qputenv("QV4_FORCE_INTERPRETER", "1");
    return SpoolTests::invoke("provider-media-page", argc, argv);
}
int bundledInterpreter(int argc, char **argv)
{
    qputenv("QV4_FORCE_INTERPRETER", "1");
    // Compare the exact same runner and arguments; only QV4 mode differs.
    return SpoolTests::invoke("bundled-jellyfin", argc, argv);
}
[[maybe_unused]] const bool mediaRegistered
    = SpoolTests::registerTest("provider-media-page-interpreter", mediaInterpreter);
[[maybe_unused]] const bool interpreterRegistered
    = SpoolTests::registerTest("bundled-jellyfin-interpreter", bundledInterpreter);
}
