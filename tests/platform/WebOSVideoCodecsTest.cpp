#include "platform/webos/WebOSVideoCodecs.h"

#include "TestMain.h"
#include "TestRequire.h"

using Spool::webOSVideoCodecs;
using SpoolTests::require;

SPOOL_TEST_MAIN("webos-video-codecs")
{
    require(webOSVideoCodecs()
            == QStringList { "h264", "hevc", "vp9", "av1", "mpeg1video", "mpeg2video", "mpeg4", "h263", "vc1" },
        "all Starfish and software codecs are available at startup");
    return 0;
}
