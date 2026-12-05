#pragma once

#include <QByteArrayView>
#include <QString>

namespace Spool::DeviceIdentity {

// The storage API uses UUID document keys. Account salts are 16 random bytes.
QString audioFilterSnapshotKey(QByteArrayView platformId, QByteArrayView accountSalt, QByteArrayView accountScope);
QString readAudioFilterSnapshotKey(QByteArrayView accountSalt, QByteArrayView accountScope);

} // namespace Spool::DeviceIdentity
