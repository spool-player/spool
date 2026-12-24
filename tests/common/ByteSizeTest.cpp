#include "common/ByteSize.h"
#include "TestMain.h"
#include "TestRequire.h"

using namespace Spool;

SPOOL_TEST_MAIN("byte-size")
{
    using SpoolTests::require;
    require(byteSizeLabel(0) == "0 B" && byteSizeLabel(-1) == "0 B", "nothing reads as zero bytes");
    require(byteSizeLabel(1023) == "1023 B", "bytes have no fraction");
    require(byteSizeLabel(1536) == "1.5 KB" && byteSizeLabel(350LL << 20) == "350.0 MB"
            && byteSizeLabel(2LL << 30) == "2.0 GB" && byteSizeLabel(3LL << 40) == "3.0 TB",
        "each unit holds 1024 of the last");
    require(byteSizeLabel((1LL << 20) - 1) == "1.0 MB", "a size that rounds up to a whole unit is worded in it");
    require(byteSizeLabel(5000LL << 40) == "5000.0 TB", "the largest unit takes whatever is left");
    return 0;
}
