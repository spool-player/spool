#pragma once

#include <QStringList>
#include <QtGlobal>

namespace Spool {

qint64 platformAudioDecodeCpuTimeNs();

// An empty list leaves playback unrestricted.
QStringList platformVideoCodecs();

} // namespace Spool
