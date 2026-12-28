#include "../CredentialStore.h"
#include "../common/CredentialStoreFileBackend.h"
#include "CredentialChunks.h"

#include <windows.h>

#include <wincred.h>

namespace Spool::CredentialStore {
namespace {

    QString target(const QString& profileId)
    {
        return QStringLiteral("spool-jellyfin/%1").arg(profileId);
    }

    struct WindowsStore {
        static constexpr qsizetype maxBytes = CRED_MAX_CREDENTIAL_BLOB_SIZE;

        bool read(const QString& name, QByteArray& out)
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

        bool write(const QString& name, const QByteArray& blob)
        {
            if (blob.size() > maxBytes)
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

        bool erase(const QString& name)
        {
            return CredDeleteW(reinterpret_cast<LPCWSTR>(name.utf16()), CRED_TYPE_GENERIC, 0)
                || GetLastError() == ERROR_NOT_FOUND;
        }

        bool list(const QString& prefix, QStringList& names)
        {
            const QString filter = prefix + QLatin1Char('*');
            DWORD count = 0;
            PCREDENTIALW *credentials = nullptr;
            if (!CredEnumerateW(reinterpret_cast<LPCWSTR>(filter.utf16()), 0, &count, &credentials))
                return GetLastError() == ERROR_NOT_FOUND;
            for (DWORD index = 0; index < count; ++index) {
                if (credentials[index]->Type == CRED_TYPE_GENERIC)
                    names.append(QString::fromWCharArray(credentials[index]->TargetName));
            }
            CredFree(credentials);
            return true;
        }
    } store;

} // namespace

QString load(const QString& profileId)
{
    if (FileBackend::enabled())
        return FileBackend::load(profileId);
    return Chunks::load(store, target(profileId));
}

bool save(const QString& profileId, const QString& accessToken)
{
    if (FileBackend::enabled())
        return FileBackend::save(profileId, accessToken);
    return Chunks::save(store, target(profileId), accessToken);
}

bool remove(const QString& profileId)
{
    if (FileBackend::enabled())
        return FileBackend::remove(profileId);
    return Chunks::remove(store, target(profileId));
}

void clear()
{
    if (FileBackend::enabled()) {
        FileBackend::clear();
        return;
    }
    Chunks::clean(store, QStringLiteral("spool-jellyfin/"));
}

} // namespace Spool::CredentialStore
