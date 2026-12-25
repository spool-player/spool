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
    QObject::connect(&providers, &ProviderRegistry::accountOriginsRemoving, &trust,
        [&trust, bundleDirectory](const QList<QUrl>& removed, const QList<QUrl>& kept) {
            trust.forgetUnusedOrigins(removed, kept, bundleDirectory);
        });
    QObject::connect(&providers, &ProviderRegistry::lastAccountRemoved, &artwork, &ArtworkService::clearCache);
    QObject::connect(&providers, &ProviderRegistry::accountRemoved, &libraries,
        [&providers, &libraries, dataRoot](const QString& id) {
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
            // Earlier keys hashed both IDs together. They go with the last removal.
            if (retained.isEmpty())
                QSettings().remove(QStringLiteral("browse/libraryViews/v1"));
            const QFileInfo progress(localStateDirectory(dataRoot, id));
            if (!dataRoot.isEmpty() && progress.isDir() && !progress.isSymLink()
                && !QFileInfo(progress.absolutePath()).isSymLink())
                QDir(progress.filePath()).removeRecursively();
        });
}

} // namespace Spool
