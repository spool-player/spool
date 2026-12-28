#include "platform/PlatformPlaybackRuntime.h"

#include "platform/webos/WebOSMpvRuntime.h"
#include "platform/webos/WebOSVideoCodecs.h"

#include <QDebug>
#include <QMetaObject>
#include <QPointer>

namespace Spool {
qint64 platformAudioDecodeCpuTimeNs()
{
    return WebOSMpvRuntime::audioDecodeCpuTimeNs();
}

void configurePlatformPlaybackCapabilities(VideoCodecCapabilityApplier apply, QObject& callbackContext)
{
    apply(webOSVideoCodecs(), true);
    QPointer<QObject> guardedContext(&callbackContext);
    WebOSMpvRuntime::probeStarfishVideoCodecsAsync([apply, guardedContext](const QStringList& codecs) {
        if (!guardedContext)
            return;
        QMetaObject::invokeMethod(
            guardedContext,
            [apply, codecs] {
                if (codecs.isEmpty()) {
                    qWarning() << "playback capabilities: Starfish probe returned no codecs; retaining initial codecs";
                    return;
                }
                qInfo() << "playback capabilities: Starfish codecs" << codecs;
                apply(webOSVideoCodecs(codecs), true);
            },
            Qt::QueuedConnection);
    });
}

} // namespace Spool
