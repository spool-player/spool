#include "platform/PlatformPlaybackRuntime.h"

#include "platform/webos/WebOSMpvRuntime.h"
#include "platform/webos/WebOSVideoCodecs.h"

namespace Spool {
qint64 platformAudioDecodeCpuTimeNs()
{
    return WebOSMpvRuntime::audioDecodeCpuTimeNs();
}

QStringList platformVideoCodecs()
{
    return webOSVideoCodecs();
}

} // namespace Spool
