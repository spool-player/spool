#include "platform/PlatformCapabilities.h"

namespace Spool {

const PlatformCapabilities& platformCapabilities()
{
    static const PlatformCapabilities capabilities {
        .deviceName = QStringLiteral("LG webOS TV"),
        .isTV = true,
        .isWebOS = true,
        .hasSystemFonts = false,
        .hasDesktopPointer = false,
    };
    return capabilities;
}

} // namespace Spool
