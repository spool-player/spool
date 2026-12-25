#include "../CredentialStore.h"
#include "../common/CredentialStoreFileBackend.h"

#include <QByteArray>
#include <QByteArrayView>
#include <QCryptographicHash>
#include <QList>

#include <windows.h>

#include <wincred.h>

namespace Spool::CredentialStore {
namespace {

    constexpr qsizetype kMaxChunkBytes = CRED_MAX_CREDENTIAL_BLOB_SIZE;
    // 0xFF cannot appear in valid UTF-8, so legacy and single-chunk entries
    // stored as raw UTF-8 can never collide with a chunked header.
    constexpr char kChunkHeaderPrefixBytes[] = "\xFF"
                                               "spool-chunks:1:";
    constexpr QByteArrayView kChunkHeaderPrefix(kChunkHeaderPrefixBytes, sizeof(kChunkHeaderPrefixBytes) - 1);
    constexpr qsizetype kSha256HexBytes = 64;
    constexpr int kMaxChunkCount = 65536;

    QString target(const QString& profileId)
    {
        return QStringLiteral("spool-jellyfin/%1").arg(profileId);
    }

    QString chunkPrefix(const QString& profileId)
    {
        return QStringLiteral("spool-jellyfin/%1/chunk/").arg(profileId);
    }

    QString chunkTarget(const QString& profileId, int index)
    {
        return chunkPrefix(profileId) + QString::number(index);
    }

    bool readBlob(const QString& name, QByteArray& out)
    {
        PCREDENTIALW credential = nullptr;
        if (!CredReadW(reinterpret_cast<LPCWSTR>(name.utf16()), CRED_TYPE_GENERIC, 0, &credential))
            return false;
        out = credential->CredentialBlobSize > 0
            ? QByteArray(reinterpret_cast<const char *>(credential->CredentialBlob),
                  static_cast<qsizetype>(credential->CredentialBlobSize))
            : QByteArray();
        CredFree(credential);
        return true;
    }

    bool writeBlob(const QString& name, const QByteArray& blob)
    {
        if (blob.size() > kMaxChunkBytes)
            return false;
        CREDENTIALW credential {};
        credential.Type = CRED_TYPE_GENERIC;
        credential.TargetName = const_cast<LPWSTR>(reinterpret_cast<LPCWSTR>(name.utf16()));
        credential.CredentialBlobSize = static_cast<DWORD>(blob.size());
        credential.CredentialBlob
            = blob.isEmpty() ? nullptr : reinterpret_cast<LPBYTE>(const_cast<char *>(blob.constData()));
        credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
        credential.UserName = const_cast<LPWSTR>(L"Spool");
        return CredWriteW(&credential, 0) != FALSE;
    }

    void deleteTrailingChunks(const QString& profileId, int keepCount)
    {
        const QString prefix = chunkPrefix(profileId);
        const QString filter = prefix + QLatin1Char('*');
        DWORD count = 0;
        PCREDENTIALW *credentials = nullptr;
        if (!CredEnumerateW(reinterpret_cast<LPCWSTR>(filter.utf16()), 0, &count, &credentials))
            return;
        for (DWORD index = 0; index < count; ++index) {
            const QString name = QString::fromWCharArray(credentials[index]->TargetName);
            if (!name.startsWith(prefix, Qt::CaseInsensitive))
                continue;
            bool ok = false;
            const int chunkIndex = name.mid(prefix.size()).toInt(&ok);
            if (keepCount <= 1 || !ok || chunkIndex < 1 || chunkIndex >= keepCount)
                CredDeleteW(credentials[index]->TargetName, CRED_TYPE_GENERIC, 0);
        }
        CredFree(credentials);
    }

    QList<QByteArray> splitPayload(const QByteArray& payload)
    {
        if (payload.size() <= kMaxChunkBytes)
            return { payload };

        const QByteArray digest = QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex();
        int chunkCount = 2;
        QByteArray header;
        qsizetype firstCapacity = 0;
        for (;;) {
            header = QByteArray(kChunkHeaderPrefix.data(), kChunkHeaderPrefix.size());
            header.append(QByteArray::number(chunkCount));
            header.append(':');
            header.append(digest);
            header.append('\n');
            firstCapacity = kMaxChunkBytes - header.size();
            if (firstCapacity <= 0)
                return {};
            const qsizetype remaining = payload.size() - firstCapacity;
            const qsizetype extra = (remaining + kMaxChunkBytes - 1) / kMaxChunkBytes;
            if (extra >= kMaxChunkCount)
                return {};
            const int needed = 1 + static_cast<int>(extra);
            if (needed == chunkCount)
                break;
            chunkCount = needed;
        }

        QList<QByteArray> chunks;
        chunks.reserve(chunkCount);
        QByteArray first = header;
        first.append(payload.constData(), firstCapacity);
        chunks.append(std::move(first));
        for (qsizetype offset = firstCapacity; offset < payload.size(); offset += kMaxChunkBytes)
            chunks.append(payload.mid(offset, kMaxChunkBytes));
        return chunks;
    }

} // namespace

QString load(const QString& profileId)
{
    if (FileBackend::enabled())
        return FileBackend::load(profileId);
    QByteArray first;
    if (!readBlob(target(profileId), first))
        return {};
    if (!first.startsWith(kChunkHeaderPrefix))
        return QString::fromUtf8(first);

    const qsizetype newline = first.indexOf('\n');
    if (newline < 0)
        return {};
    const QByteArray meta = first.mid(kChunkHeaderPrefix.size(), newline - kChunkHeaderPrefix.size());
    const qsizetype separator = meta.indexOf(':');
    if (separator <= 0)
        return {};
    bool ok = false;
    const int chunkCount = meta.left(separator).toInt(&ok);
    const QByteArray expectedDigest = meta.mid(separator + 1);
    if (!ok || chunkCount < 2 || chunkCount > kMaxChunkCount || expectedDigest.size() != kSha256HexBytes)
        return {};

    QByteArray assembled = first.mid(newline + 1);
    assembled.reserve(static_cast<qsizetype>(chunkCount) * kMaxChunkBytes);
    for (int index = 1; index < chunkCount; ++index) {
        QByteArray chunk;
        if (!readBlob(chunkTarget(profileId, index), chunk))
            return {};
        assembled.append(chunk);
    }
    if (QCryptographicHash::hash(assembled, QCryptographicHash::Sha256).toHex() != expectedDigest)
        return {};
    return QString::fromUtf8(assembled);
}

bool save(const QString& profileId, const QString& accessToken)
{
    if (FileBackend::enabled())
        return FileBackend::save(profileId, accessToken);
    const QList<QByteArray> chunks = splitPayload(accessToken.toUtf8());
    if (chunks.isEmpty() || chunks.size() > kMaxChunkCount)
        return false;
    const int chunkCount = static_cast<int>(chunks.size());
    // Write continuation chunks before replacing chunk 0 so an interrupted
    // save never leaves chunk 0 pointing at missing chunks.
    for (int index = 1; index < chunkCount; ++index) {
        if (!writeBlob(chunkTarget(profileId, index), chunks[index]))
            return false;
    }
    if (!writeBlob(target(profileId), chunks[0]))
        return false;
    deleteTrailingChunks(profileId, chunkCount);
    return true;
}

bool remove(const QString& profileId)
{
    if (FileBackend::enabled())
        return FileBackend::remove(profileId);
    const QString name = target(profileId);
    const bool gone = CredDeleteW(reinterpret_cast<LPCWSTR>(name.utf16()), CRED_TYPE_GENERIC, 0)
        || GetLastError() == ERROR_NOT_FOUND;
    deleteTrailingChunks(profileId, 1);
    return gone;
}

void clear()
{
    if (FileBackend::enabled()) {
        FileBackend::clear();
        return;
    }
    DWORD count = 0;
    PCREDENTIALW *credentials = nullptr;
    if (!CredEnumerateW(L"spool-jellyfin/*", 0, &count, &credentials))
        return;
    for (DWORD index = 0; index < count; ++index)
        CredDeleteW(credentials[index]->TargetName, CRED_TYPE_GENERIC, 0);
    CredFree(credentials);
}

} // namespace Spool::CredentialStore
