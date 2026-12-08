#include "platform/CredentialStore.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QString>
#include <QUuid>
#include <QtGlobal>

#include <cstdlib>

#ifdef Q_OS_WIN
#include <windows.h>

#include <wincred.h>
#endif

using namespace Spool;

namespace {

using SpoolTests::require;

#ifdef Q_OS_WIN
DWORD countMatchingCredentials(const QString& filter)
{
    DWORD count = 0;
    PCREDENTIALW *credentials = nullptr;
    if (!CredEnumerateW(reinterpret_cast<LPCWSTR>(filter.utf16()), 0, &count, &credentials)) {
        require(
            GetLastError() == ERROR_NOT_FOUND, "CredEnumerateW should only fail when no matching credentials exist");
        return 0;
    }
    CredFree(credentials);
    return count;
}

bool writeRawCredential(const QString& targetName, const QByteArray& bytes)
{
    CREDENTIALW credential {};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = const_cast<LPWSTR>(reinterpret_cast<LPCWSTR>(targetName.utf16()));
    credential.CredentialBlobSize = static_cast<DWORD>(bytes.size());
    credential.CredentialBlob
        = bytes.isEmpty() ? nullptr : reinterpret_cast<LPBYTE>(const_cast<char *>(bytes.constData()));
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    credential.UserName = const_cast<LPWSTR>(L"Spool");
    return CredWriteW(&credential, 0) != FALSE;
}

QString makeLargeConfig(int repeatCount)
{
    QJsonObject config;
    // Include multi-byte UTF-8 characters so chunk boundaries split across them.
    config.insert(QStringLiteral("token"), QStringLiteral("win-cred-secret-\u00e9-\u2605"));
    QString addons;
    for (int i = 0; i < repeatCount; ++i)
        addons.append(QStringLiteral("https://addon.example/%1/manifest-\u00fc\u266b.json;").arg(i));
    config.insert(QStringLiteral("addons"), addons);
    return QString::fromUtf8(QJsonDocument(config).toJson(QJsonDocument::Compact));
}
#endif

} // namespace

SPOOL_TEST_MAIN("windows-credential-store")
{
#ifdef Q_OS_WIN
    const QByteArray previousDir = qgetenv("SPOOL_CREDENTIAL_STORE_DIR");
    const bool hadPreviousDir = qEnvironmentVariableIsSet("SPOOL_CREDENTIAL_STORE_DIR");
    qunsetenv("SPOOL_CREDENTIAL_STORE_DIR");
    const auto restoreEnv = qScopeGuard([&] {
        if (hadPreviousDir)
            qputenv("SPOOL_CREDENTIAL_STORE_DIR", previousDir);
        else
            qunsetenv("SPOOL_CREDENTIAL_STORE_DIR");
    });

    const QString profileId = QStringLiteral("spool-test-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString baseTarget = QStringLiteral("spool-jellyfin/%1").arg(profileId);
    const QString allFilter = baseTarget + QLatin1Char('*');
    const QString chunkFilter = baseTarget + QStringLiteral("/chunk/*");
    const auto cleanup = qScopeGuard([&] { CredentialStore::remove(profileId); });

    // Legacy single-blob entry written directly at spool-jellyfin/<profileId> still loads.
    const QString legacyJson = QStringLiteral("{\"token\":\"legacy-single-blob\"}");
    require(writeRawCredential(baseTarget, legacyJson.toUtf8()), "legacy raw credential writes");
    require(CredentialStore::load(profileId) == legacyJson, "legacy single-blob credential loads unchanged");

    // Configuration well over 8 KiB splits across chunks and round-trips losslessly.
    const QString largeConfig = makeLargeConfig(240);
    require(largeConfig.toUtf8().size() > 8192, "large test configuration exceeds 8 KiB");
    require(CredentialStore::save(profileId, largeConfig), "saving >8 KiB configuration succeeds");
    const DWORD largeChunkCount = countMatchingCredentials(chunkFilter);
    require(largeChunkCount >= 3, "large configuration stores continuation chunks under spool-jellyfin/");
    require(CredentialStore::load(profileId) == largeConfig, "loading >8 KiB configuration returns exact payload");

    // Crossing 10+ chunks tests multi-digit chunk counts in the chunk-0 header.
    const QString veryLargeConfig = makeLargeConfig(650);
    require(veryLargeConfig.toUtf8().size() > 24576, "very large test configuration exceeds 24 KiB");
    require(CredentialStore::save(profileId, veryLargeConfig), "saving >24 KiB configuration succeeds");
    require(countMatchingCredentials(chunkFilter) >= 10, "very large configuration uses 10+ continuation chunks");
    require(CredentialStore::load(profileId) == veryLargeConfig, "loading >24 KiB configuration returns exact payload");

    // Shrinking to fewer chunks removes stale trailing chunks and never appends them.
    const QString mediumConfig = makeLargeConfig(90);
    require(mediumConfig.toUtf8().size() > CRED_MAX_CREDENTIAL_BLOB_SIZE
            && mediumConfig.toUtf8().size() < largeConfig.toUtf8().size(),
        "medium configuration is multi-chunk but smaller than large configuration");
    require(CredentialStore::save(profileId, mediumConfig), "overwriting with fewer chunks succeeds");
    const DWORD mediumChunkCount = countMatchingCredentials(chunkFilter);
    require(mediumChunkCount > 0 && mediumChunkCount < largeChunkCount, "stale trailing chunks are removed");
    require(CredentialStore::load(profileId) == mediumConfig, "loading shrunk multi-chunk configuration succeeds");

    // Shrinking to a single chunk removes all continuation chunks.
    const QString smallConfig = QStringLiteral("{\"token\":\"small-after-large\"}");
    require(CredentialStore::save(profileId, smallConfig), "overwriting with single-chunk configuration succeeds");
    require(countMatchingCredentials(chunkFilter) == 0, "shrinking to a single chunk removes all continuation chunks");
    require(CredentialStore::load(profileId) == smallConfig, "loading single-chunk configuration succeeds");

    // A stray trailing chunk is ignored on load and cleaned up by remove().
    const QString strayChunk = baseTarget + QStringLiteral("/chunk/1");
    require(writeRawCredential(strayChunk, QByteArrayLiteral("stale-tail")), "stray chunk writes");
    require(CredentialStore::load(profileId) == smallConfig, "stale trailing chunk is never appended");
    CredentialStore::remove(profileId);
    require(countMatchingCredentials(allFilter) == 0, "remove() deletes single-chunk target and stray chunks");

    // A missing continuation chunk makes load() fail closed instead of returning truncated data.
    require(CredentialStore::save(profileId, largeConfig), "re-saving >8 KiB configuration succeeds");
    require(CredDeleteW(reinterpret_cast<LPCWSTR>(strayChunk.utf16()), CRED_TYPE_GENERIC, 0) != FALSE,
        "deleting chunk 1 succeeds");
    require(CredentialStore::load(profileId).isEmpty(), "missing continuation chunk fails closed");

    // Full save + remove of >8 KiB configuration leaves zero chunks behind.
    require(CredentialStore::save(profileId, largeConfig), "saving >8 KiB configuration before remove succeeds");
    require(CredentialStore::load(profileId) == largeConfig, "saved >8 KiB configuration loads before remove");
    CredentialStore::remove(profileId);
    require(CredentialStore::load(profileId).isEmpty(), "removed configuration no longer loads");
    require(countMatchingCredentials(allFilter) == 0, "remove() leaves no chunks behind");
#endif
    return EXIT_SUCCESS;
}
