#pragma once

// The real-server selectors run the bundled providers, or with
// SPOOL_TEST_PROVIDER_PACKAGES set to a directory the packages in it, which
// then replace the bundled ones as an update from the store does. Their
// versions must be newer than the bundled ones.

#include "TestRequire.h"
#include "cache/DatabaseManager.h"
#include "provider/ProviderPackage.h"
#include "provider/ProviderRegistry.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

namespace SpoolTests {

// Call before loadModules() and restore().
inline void installProvidersUnderTest(Spool::DatabaseManager& database, const QString& installDirectory)
{
    const QString packages = qEnvironmentVariable("SPOOL_TEST_PROVIDER_PACKAGES");
    if (packages.isEmpty())
        return;
    const QDir directory(packages);
    QJsonObject origins;
    for (const QString& name : directory.entryList({ QStringLiteral("*.szo") }, QDir::Files)) {
        QFile file(directory.filePath(name));
        require(file.open(QIODevice::ReadOnly), "the provider package opens");
        const auto package = Spool::ProviderPackage::read(file.readAll());
        require(
            package && Spool::ProviderPackage::install(*package, installDirectory), "the provider package installs");
        origins.insert(package->manifest.id, QJsonObject { { "channel", "official" } });
    }
    require(!origins.isEmpty(), "SPOOL_TEST_PROVIDER_PACKAGES holds provider packages");
    const QString saved = QString::fromUtf8(QJsonDocument(origins).toJson(QJsonDocument::Compact));
    database.updateSetting(QString(Spool::ProviderOriginsKey), [saved](const QString&) { return saved; });
}

} // namespace SpoolTests
