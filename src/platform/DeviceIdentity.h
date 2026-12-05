#pragma once

#include <QByteArrayView>
#include <QString>

namespace Spool::DeviceIdentity {

inline constexpr auto WebOSRecoveryKey = "device/audioFilterRecovery";

// The provider storage API uses UUID document keys. Only the salted
// app-specific derivative leaves the platform boundary.
QString audioFilterSnapshotKey(QByteArrayView platformId);
QString readAudioFilterSnapshotKey();

} // namespace Spool::DeviceIdentity
