#pragma once

#include "../common/TlsTrust.h"
#include "../models/LibraryListModel.h"
#include "../provider/ProviderRegistry.h"
#include "../provider/SourceHub.h"
#include "ArtworkService.h"
#include "LibraryQuery.h"

#include <QDir>
#include <QRegularExpression>
#include <QSettings>

#include <algorithm>

namespace Spool {

inline QString localStateDirectory(const QString& dataRoot, const QString& account)
{
    return QDir(dataRoot).filePath(QStringLiteral("local-state/") + accountStateDigest(account));
}

inline void connectAccountCleanup(ProviderRegistry& providers, SourceHub& hub, LibraryListModel& libraries,
    TlsTrustController& trust, ArtworkService& artwork, const QString& dataRoot, const QString& bundleDirectory)
{
    QObject::connect(&providers, &ProviderRegistry::accountOriginsRemoving, &trust,
        [&trust, bundleDirectory](const QList<QUrl>& removed, const QList<QUrl>& kept) {
            trust.forgetUnusedOrigins(removed, kept, bundleDirectory);
        });
    QObject::connect(&providers, &ProviderRegistry::lastAccountRemoved, &artwork, &ArtworkService::clearCache);
    QObject::connect(&hub, &SourceHub::homeOwnersChanged, &libraries,
        [&providers, &libraries, dataRoot](const QSet<QString>& owners) {
            // Order and hidden slots name only the start of the ID.
            libraries.forgetLibraries([&](const QString& library) {
                return std::ranges::none_of(owners, [&](const auto& id) { return SourceHub::belongsTo(library, id); });
            });

            QSet<QString> kept;
            for (const auto& id : owners)
                kept.insert(accountStateDigest(id));
            QSettings settings;
            // Earlier keys hashed both IDs together. Only the last removal can retire them.
            if (providers.retainedAccountIds().isEmpty())
                settings.remove(QStringLiteral("browse/libraryViews/v1"));
            settings.beginGroup(QString(LibraryViewsGroup));
            for (const auto& group : settings.childGroups())
                if (!kept.contains(group))
                    settings.remove(group);

            // Only per-account progress directories, never a link or the media folders.
            const QDir local(QDir(dataRoot).filePath(QStringLiteral("local-state")));
            if (dataRoot.isEmpty() || QFileInfo(local.path()).isSymLink())
                return;
            static const QRegularExpression digest(QStringLiteral("^[0-9a-f]{64}$"));
            for (const auto& name : local.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
                if (digest.match(name).hasMatch() && !kept.contains(name))
                    QDir(local.filePath(name)).removeRecursively();
        });
}

} // namespace Spool
