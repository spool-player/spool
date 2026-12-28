#include "platform/webos/WebOSVideoCodecs.h"

#include "TestMain.h"
#include "TestRequire.h"

using Spool::webOSVideoCodecs;
using SpoolTests::require;

SPOOL_TEST_MAIN("webos-video-codecs")
{
    const auto initial = webOSVideoCodecs();
    require(initial.contains("h264") && initial.contains("hevc"), "a cold start can play AVC and HEVC");
    require(webOSVideoCodecs({}) == initial, "an empty probe keeps the initial codecs");
    const auto limited = webOSVideoCodecs({ "h264" });
    require(!limited.contains("hevc") && limited.contains("mpeg2video"),
        "a shorter hardware list replaces the initial one and retains software decoding");
    return 0;
}
