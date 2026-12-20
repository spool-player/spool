#pragma once

#include "../provider/ProviderRegistry.h"

#include <QCryptographicHash>
#include <QDir>

namespace Spool {

inline QString localStateDirectory(const QString& dataRoot, const QString& account)
{
    const auto digest = QCryptographicHash::hash(account.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QDir(dataRoot).filePath(QStringLiteral("local-state/") + QString::fromLatin1(digest));
}

inline void connectLocalStateCleanup(ProviderRegistry& providers, const QString& dataRoot)
{
    // Only local folders write this per-account directory. Downloads live
    // separately in offline-state and survive removal of their source.
    QObject::connect(&providers, &ProviderRegistry::accountRemoved, &providers, [dataRoot](const QString& id) {
        const auto path = localStateDirectory(dataRoot, id);
        if (!dataRoot.isEmpty() && QFileInfo(path).isDir() && !QFileInfo(path).isSymLink())
            QDir(path).removeRecursively();
    });
}

} // namespace Spool
