#include "DeviceIdentity.h"

#include <QCryptographicHash>
#include <QSysInfo>
#include <QUuid>

#if defined(SPOOL_WEBOS)
#include <QDeadlineTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#elif defined(Q_OS_ANDROID)
#include <QCoreApplication>
#include <QJniObject>
#elif defined(Q_OS_IOS) || defined(Q_OS_TVOS)
#include <Security/Security.h>
#endif

namespace Spool::DeviceIdentity {
namespace {
#if defined(Q_OS_IOS) || defined(Q_OS_TVOS)
    QByteArray keychainId()
    {
        const auto query
            = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(query, kSecClass, kSecClassGenericPassword);
        CFDictionarySetValue(query, kSecAttrService, CFSTR("com.sachk.spool.audio-filter-device.v1"));
        CFDictionarySetValue(query, kSecAttrAccount, CFSTR("device"));
        CFDictionarySetValue(query, kSecReturnData, kCFBooleanTrue);
        CFTypeRef value = nullptr;
        OSStatus status = SecItemCopyMatching(query, &value);
        QByteArray id;
        if (status == errSecItemNotFound) {
            id = QUuid::createUuid().toRfc4122();
            const auto data = CFDataCreate(nullptr, reinterpret_cast<const UInt8 *>(id.constData()), id.size());
            CFDictionaryRemoveValue(query, kSecReturnData);
            CFDictionarySetValue(query, kSecValueData, data);
            CFDictionarySetValue(query, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
            status = SecItemAdd(query, nullptr);
            CFRelease(data);
            if (status != errSecSuccess) {
                id.clear();
                if (status == errSecDuplicateItem) {
                    CFDictionaryRemoveValue(query, kSecValueData);
                    CFDictionaryRemoveValue(query, kSecAttrAccessible);
                    CFDictionarySetValue(query, kSecReturnData, kCFBooleanTrue);
                    status = SecItemCopyMatching(query, &value);
                }
            }
        }
        if (status == errSecSuccess && value && CFGetTypeID(value) == CFDataGetTypeID()) {
            const auto data = static_cast<CFDataRef>(value);
            if (CFDataGetLength(data) == 16)
                id = QByteArray(reinterpret_cast<const char *>(CFDataGetBytePtr(data)), 16);
        }
        if (value)
            CFRelease(value);
        CFRelease(query);
        return id;
    }
#endif

    QByteArray platformIdentifier()
    {
#if defined(SPOOL_WEBOS)
        QProcess luna;
        luna.setStandardErrorFile(QProcess::nullDevice());
        // Keep stdin open while the interactive client waits for Luna's reply.
        luna.start(QStringLiteral("/usr/bin/luna-send-pub"),
            { QStringLiteral("-i"), QStringLiteral("luna://com.webos.service.sm/deviceid/getIDs"),
                QStringLiteral(R"({"idType":["LGUDID"]})") },
            QIODevice::ReadWrite);
        QByteArray bytes;
        const QDeadlineTimer deadline(2000);
        while (!luna.canReadLine() && luna.bytesAvailable() <= 4096 && !deadline.hasExpired()) {
            if (!luna.waitForReadyRead(static_cast<int>(deadline.remainingTime())))
                break;
        }
        if (luna.bytesAvailable() <= 4096)
            bytes = luna.readAllStandardOutput();
        if (luna.state() != QProcess::NotRunning) {
            luna.kill();
            luna.waitForFinished(100);
        }
        const auto reply = QJsonDocument::fromJson(bytes).object();
        if (reply.value(QStringLiteral("returnValue")).toBool()) {
            const auto ids = reply.value(QStringLiteral("idList")).toArray();
            for (const auto& id : ids) {
                const auto row = id.toObject();
                if (row.value(QStringLiteral("idType")) == QLatin1String("LGUDID")) {
                    const QUuid uuid(row.value(QStringLiteral("idValue")).toString());
                    if (!uuid.isNull())
                        return uuid.toRfc4122();
                }
            }
        }
        return {};
#elif defined(Q_OS_ANDROID)
        const QJniObject context = QNativeInterface::QAndroidApplication::context();
        if (!context.isValid())
            return {};
        const auto resolver = context.callObjectMethod("getContentResolver", "()Landroid/content/ContentResolver;");
        if (!resolver.isValid())
            return {};
        const auto key = QJniObject::fromString(QStringLiteral("android_id"));
        return QJniObject::callStaticObjectMethod("android/provider/Settings$Secure", "getString",
            "(Landroid/content/ContentResolver;Ljava/lang/String;)Ljava/lang/String;", resolver.object(),
            key.object<jstring>())
            .toString()
            .toLatin1();
#elif defined(Q_OS_IOS) || defined(Q_OS_TVOS)
        return keychainId();
#else
        return QSysInfo::machineUniqueId();
#endif
    }
}

QString audioDeviceDocumentKey(QByteArrayView platformId, QByteArrayView accountSalt, QByteArrayView accountScope)
{
    if (platformId.isEmpty() || accountSalt.size() != 16 || accountScope.isEmpty())
        return {};
    static constexpr char domain[] = "com.sachk.spool/audio-filter-device/v2";
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayView(domain, sizeof(domain)));
    hash.addData(accountSalt);
    hash.addData(accountScope);
    hash.addData(QByteArrayView("\0", 1));
    hash.addData(platformId);
    auto bytes = hash.result().left(16);
    bytes[6] = char((bytes[6] & 0x0f) | 0x80);
    bytes[8] = char((bytes[8] & 0x3f) | 0x80);
    return QUuid::fromRfc4122(bytes).toString(QUuid::WithoutBraces);
}

QString readAudioDeviceDocumentKey(QByteArrayView accountSalt, QByteArrayView accountScope)
{
    return audioDeviceDocumentKey(platformIdentifier(), accountSalt, accountScope);
}

QString audioOutputSecret(QByteArrayView platformId, QByteArrayView accountSalt, QByteArrayView accountScope)
{
    if (platformId.isEmpty() || accountSalt.size() != 16 || accountScope.isEmpty())
        return {};
    static constexpr char domain[] = "com.sachk.spool/audio-output-names/v1";
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayView(domain, sizeof(domain)));
    hash.addData(accountSalt);
    hash.addData(accountScope);
    hash.addData(QByteArrayView("\0", 1));
    hash.addData(platformId);
    return QString::fromLatin1(hash.result().toHex());
}

QString readAudioOutputSecret(QByteArrayView accountSalt, QByteArrayView accountScope)
{
    return audioOutputSecret(platformIdentifier(), accountSalt, accountScope);
}

} // namespace Spool::DeviceIdentity
