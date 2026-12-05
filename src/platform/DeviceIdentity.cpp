#include "DeviceIdentity.h"

#include <QCryptographicHash>
#include <QSysInfo>
#include <QUuid>

#if defined(SPOOL_WEBOS)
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
        luna.start(QStringLiteral("/usr/bin/luna-send-pub"),
            { QStringLiteral("-n"), QStringLiteral("1"), QStringLiteral("luna://com.webos.service.sm/deviceid/getIDs"),
                QStringLiteral(R"({"idType":["LGUDID"]})") });
        if (!luna.waitForFinished(2000)) {
            luna.kill();
            luna.waitForFinished(100);
            return {};
        }
        if (luna.exitStatus() != QProcess::NormalExit || luna.exitCode() != 0 || luna.bytesAvailable() > 4096)
            return {};
        const auto reply = QJsonDocument::fromJson(luna.readAllStandardOutput()).object();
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
        const auto context = QNativeInterface::QAndroidApplication::context();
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

QString audioFilterSnapshotKey(QByteArrayView platformId)
{
    if (platformId.isEmpty())
        return {};
    static constexpr char salt[] = "com.sachk.spool/audio-filter-device/v1";
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayView(salt, sizeof(salt)));
    hash.addData(platformId);
    auto bytes = hash.result().left(16);
    bytes[6] = char((bytes[6] & 0x0f) | 0x80);
    bytes[8] = char((bytes[8] & 0x3f) | 0x80);
    return QUuid::fromRfc4122(bytes).toString(QUuid::WithoutBraces);
}

QString readAudioFilterSnapshotKey()
{
    return audioFilterSnapshotKey(platformIdentifier());
}

} // namespace Spool::DeviceIdentity
