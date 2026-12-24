#pragma once

#include "../common/TlsTrust.h"
#include "../models/LibraryListModel.h"
#include "../provider/ProviderRegistry.h"
#include "../provider/SourceHub.h"
#include "ArtworkService.h"
#include "LibraryQuery.h"

#include <QCryptographicHash>
#include <QDir>
#include <QSettings>

#include <algorithm>

namespace Spool {

inline QString localStateDirectory(const QString& dataRoot, const QString& account)
{
    const auto digest = QCryptographicHash::hash(account.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QDir(dataRoot).filePath(QStringLiteral("local-state/") + QString::fromLatin1(digest));
}

inline void connectAccountCleanup(ProviderRegistry& providers, LibraryListModel& libraries, TlsTrustController& trust,
    ArtworkService& artwork, const QString& dataRoot, const QString& bundleDirectory)
{
    QObject::connect(&providers, &ProviderRegistry::accountOriginsRemoved, &trust,
        [&trust, bundleDirectory](const QList<QUrl>& removed, const QList<QUrl>& kept) {
            trust.forgetUnusedOrigins(removed, kept, bundleDirectory);
        });
    QObject::connect(&providers, &ProviderRegistry::lastAccountRemoved, &artwork, &ArtworkService::clearCache);
    QObject::connect(
        &providers, &ProviderRegistry::accountRemoved, &libraries, [&providers, &libraries](const QString& id) {
            QSettings().remove(libraryViewSettingsGroup(id));
            // Order and hidden entries name only the start of the ID. While
            // another viewer shares it, an entry may belong to either, so it
            // goes with the last of them.
            const auto retained = providers.retainedAccountIds();
            libraries.forgetLibraries([&](const QString& library) {
                return SourceHub::belongsTo(library, id) && std::ranges::none_of(retained, [&](const auto& other) {
                    return SourceHub::belongsTo(library, other);
                });
            });
        });
    // Earlier keys hashed both IDs together. Only the last removal can
    // retire choices for libraries that were never reopened.
    QObject::connect(&providers, &ProviderRegistry::lastAccountRemoved, &libraries,
        [] { QSettings().remove(QStringLiteral("browse/libraryViews/v1")); });

    // Only local folders write this per-account directory. Downloads live
    // separately in offline-state and survive removal of their source.
    QObject::connect(&providers, &ProviderRegistry::accountRemoved, &providers, [dataRoot](const QString& id) {
        const auto path = localStateDirectory(dataRoot, id);
        if (!dataRoot.isEmpty() && QFileInfo(path).isDir() && !QFileInfo(path).isSymLink())
            QDir(path).removeRecursively();
    });
}

} // namespace Spool
