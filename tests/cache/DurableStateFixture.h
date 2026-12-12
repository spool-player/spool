#pragma once

#include "TestRequire.h"
#include "cache/DatabaseManager.h"
#include "platform/CredentialStore.h"

#include <QCoroTask>
#include <QDir>
#include <QFile>
#include <QObject>
#include <QTemporaryDir>

// Durable state as a signed-in user leaves it, for the recovery selectors.
namespace SpoolTests::DurableState {

inline QByteArray fileBytes(const QString& path)
{
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "database file should be readable");
    return file.readAll();
}

inline void writeFile(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    require(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size(),
        "database file should be writable");
}

inline QStringList stateBackups(const QTemporaryDir& directory)
{
    return QDir(directory.path()).entryList({ QStringLiteral("state.sqlite.corrupt-*") }, QDir::Files);
}

inline QString accountsJson(const QString& accountId)
{
    return QStringLiteral(R"({"format":2,"accounts":[{"id":"%1","module":"spool.example"}]})").arg(accountId);
}

inline QString credentialFor(const QString& accountId)
{
    return QStringLiteral(R"({"token":"%1"})").arg(accountId);
}

// A signed-in account after a clean shutdown: its row in durable state, its
// configuration in the credential store.
inline void seedSignedInState(const QString& cachePath, const QString& accountId)
{
    require(Spool::CredentialStore::save(accountId, credentialFor(accountId)), "account credential should be stored");
    Spool::DatabaseManager seed;
    require(seed.initialize(cachePath), "seed database should open");
    QCoro::waitFor(seed.saveSettings({ { QString(Spool::ProviderAccountsKey), accountsJson(accountId) },
        { QStringLiteral("client/deviceId"), QStringLiteral("device-") + accountId } }));
    seed.shutdown();
}

struct NoticeRecorder {
    explicit NoticeRecorder(Spool::DatabaseManager& manager)
    {
        QObject::connect(
            &manager, &Spool::DatabaseManager::recoveryNotice, [this](const QString& text) { notice = text; });
    }
    QString notice;
};

} // namespace SpoolTests::DurableState
