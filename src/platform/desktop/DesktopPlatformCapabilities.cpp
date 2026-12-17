#include "platform/PlatformCapabilities.h"

namespace Spool {

const PlatformCapabilities& platformCapabilities()
{
    static const PlatformCapabilities capabilities {
#if defined(Q_OS_MACOS)
        .deviceName = QStringLiteral("macOS Desktop"),
#elif defined(Q_OS_WIN)
        .deviceName = QStringLiteral("Windows Desktop"),
#else
        .deviceName = QStringLiteral("Linux Desktop"),
#endif
    };
    return capabilities;
}

} // namespace Spool
