#pragma once

#include <QStringList>

namespace Spool {

inline QStringList webOSVideoCodecs(QStringList hardware = {})
{
    // LG lists AVC and HEVC at Full HD on all webOS TV 22 models.
    if (hardware.isEmpty())
        hardware = { QStringLiteral("h264"), QStringLiteral("hevc") };
    static const QStringList software { QStringLiteral("mpeg1video"), QStringLiteral("mpeg2video"),
        QStringLiteral("mpeg4"), QStringLiteral("h263"), QStringLiteral("vc1") };
    for (const QString& codec : software) {
        if (!hardware.contains(codec, Qt::CaseInsensitive))
            hardware.push_back(codec);
    }
    return hardware;
}

} // namespace Spool
