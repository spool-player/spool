#pragma once

#include <QString>

namespace Spool::CredentialStore {

QString load(const QString& profileId);
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
bool save(const QString& profileId, const QString& accessToken, bool signIn = false);
#else
bool save(const QString& profileId, const QString& accessToken);
inline bool save(const QString& profileId, const QString& accessToken, bool)
{
    return save(profileId, accessToken);
}
#endif
// Whether nothing is stored any more.
bool remove(const QString& profileId);
void clear();

} // namespace Spool::CredentialStore
