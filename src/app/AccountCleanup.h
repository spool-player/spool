#pragma once

#include "../common/TlsTrust.h"
#include "../models/LibraryListModel.h"
#include "../models/WatchHistoryModel.h"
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
    ArtworkService& artwork, WatchHistoryModel& history, const QString& dataRoot, const QString& bundleDirectory)
{
    QObject::connect(&providers, &ProviderRegistry::accountOriginsRemoving, &trust,
        [&trust, bundleDirectory](const QList<QUrl>& removed, const QList<QUrl>& kept) {
            trust.forgetUnusedOrigins(removed, kept, bundleDirectory);
        });
    QObject::connect(&providers, &ProviderRegistry::lastAccountRemoved, &artwork, &ArtworkService::clearCache);
    QObject::connect(&providers, &ProviderRegistry::accountRemoved, &libraries,
        [&providers, &libraries, &history, dataRoot](const QString& id, bool *done) {
            QSettings().remove(libraryViewSettingsGroup(id));
            // Order and hidden slots go with the last viewer sharing their prefix.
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
                *done &= QDir(progress.filePath()).removeRecursively();
            *done &= history.clearAccount(id);
        });
}

} // namespace Spool
