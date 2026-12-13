#pragma once

#include <QByteArrayView>
#include <QString>

namespace Spool::DeviceIdentity {

// The storage API uses UUID document keys. Account salts are 16 random bytes.
QString audioDeviceDocumentKey(QByteArrayView platformId, QByteArrayView accountSalt, QByteArrayView accountScope);
QString readAudioDeviceDocumentKey(QByteArrayView accountSalt, QByteArrayView accountScope);
// The HMAC key for this device's output names, as hex. It needs the platform
// ID, so account data alone cannot test guesses at an output name.
QString audioOutputSecret(QByteArrayView platformId, QByteArrayView accountSalt, QByteArrayView accountScope);
QString readAudioOutputSecret(QByteArrayView accountSalt, QByteArrayView accountScope);

} // namespace Spool::DeviceIdentity
