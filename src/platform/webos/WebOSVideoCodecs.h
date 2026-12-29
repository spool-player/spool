#pragma once

#include <QStringList>

namespace Spool {

inline QStringList webOSVideoCodecs()
{
    // The four decoders registered by mpv/video/decode/vd_starfish.c, then software decoding.
    return { QStringLiteral("h264"), QStringLiteral("hevc"), QStringLiteral("vp9"), QStringLiteral("av1"),
        QStringLiteral("mpeg1video"), QStringLiteral("mpeg2video"), QStringLiteral("mpeg4"), QStringLiteral("h263"),
        QStringLiteral("vc1") };
}

} // namespace Spool
