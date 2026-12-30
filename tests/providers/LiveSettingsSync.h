#pragma once

// Settings Sync between two installs through a bundled provider and a real
// server: live-jellyfin-settings-sync and live-emby-settings-sync run it.

#include "LiveServerSession.h"
#include "ProviderUnderTest.h"
#include "app/AudioLibrarySync.h"
#include "app/SettingsController.h"
#include "app/SettingsSyncController.h"
#include "cache/DatabaseManager.h"
#include "player/AudioFilters.h"

#include <QJsonDocument>
#include <QTemporaryDir>

#include <iostream>
#include <memory>

namespace LiveServer {

inline const QString ProfileKey = QString::fromLatin1(AudioFilters::ProfileKey);
inline const QString ScalarKey = QStringLiteral("playback/autoSkipIntro");

inline void step(const char *text)
{
    std::cout << "settings-sync step: " << text << '\n' << std::flush;
}

// One Spool install: its own database, provider registry and device id.
struct Device {
    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    std::unique_ptr<SettingsController> settings;
    std::unique_ptr<SettingsSyncController> sync;
    QString account;
    int cycles = 0;

    Device(const QString& name, const Server& server)
    {
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "database opens");
        registry = std::make_unique<ProviderRegistry>(&database);
        const QString installs = directory.filePath(QStringLiteral("providers"));
        SpoolTests::installProvidersUnderTest(database, installs);
        registry->setInstallDirectory(installs);
        registry->setRuntimeEnvironment(
            { { "id", "spool-sync-" + name }, { "name", "Spool sync " + name }, { "app", "Spool" },
                { "version", "0.0.0" }, { "platform", "linux" }, { "locale", "en" } },
            {});
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        QCoro::waitFor(registry->restore());
        account = signIn(*registry, *hub, server);
        settings = std::make_unique<SettingsController>(&database, nullptr, nullptr);
        sync = std::make_unique<SettingsSyncController>(
            settings.get(), &database, registry.get(), nullptr, ("live-device-" + name).toUtf8());
        settings->attachSync(sync.get());
        QObject::connect(sync.get(), &SettingsSyncController::cycleFinished, [this] { ++cycles; });
        QCoro::waitFor(settings->loadLocalAsync());
        QCoro::waitFor(sync->loadLocalAsync());
        waitUntil([this] { return sync->accountId() == account && cycles > 0 && !sync->busy(); },
            "settings sync links the signed-in account", 30000);
    }
    void cycle()
    {
        waitUntil([this] { return !sync->busy(); }, "an earlier sync attempt settles", 30000);
        const int before = cycles;
        sync->retry();
        waitUntil([&] { return cycles > before && !sync->busy(); }, "a sync attempt completes", 30000);
    }
    void edit(const QString& key, const QVariant& value)
    {
        QCoro::waitFor(settings->applyValues({ { key, value } }, ChangeOrigin::User));
    }
    QString status(const QString& key) const
    {
        return sync->states().value(key).toMap().value(QStringLiteral("status")).toString();
    }
    QStringList chainNames() const
    {
        QStringList names;
        for (const auto& row : settings->audioFilters())
            names.append(row.toMap().value(QStringLiteral("name")).toString());
        return names;
    }
    QByteArray document(const QString& key)
    {
        const auto result
            = QCoro::waitFor(registry->callSource(account, QStringLiteral("dataRead"), { { "key", key } }));
        return QJsonDocument::fromVariant(result).toJson(QJsonDocument::Compact);
    }
};

inline int checkSettingsSync(const Server& server)
{
    QTemporaryDir credentials;
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", credentials.path().toUtf8());

    step("sign in two installs");
    Device first(QStringLiteral("first"), server);
    Device second(QStringLiteral("second"), server);

    step("a portable setting reaches the other install");
    const bool skip = !first.settings->value(ScalarKey).toBool();
    first.edit(ScalarKey, skip);
    first.cycle();
    second.cycle();
    require(second.settings->value(ScalarKey).toBool() == skip && first.status(ScalarKey) == QStringLiteral("synced"),
        "a portable setting synchronizes through the server");

    const auto info = QCoro::waitFor(first.registry->callSource(first.account, QStringLiteral("dataInfo")));
    const int documents = info.value(QStringLiteral("maxDocuments"), 1).toInt();
    std::cout << "settings-sync documents: " << documents << '\n';
    // The bundled provider keeps many documents; a one-document account is
    // covered by settings-sync-controller.
    require(documents >= 2, "the bundled provider keeps the library in its own document");
    step("chains and the default stack reach the other install, output stacks do not");
    auto profile = AudioFilters::defaults();
    auto& eq = profile.filters[4];
    eq.name = QStringLiteral("Live EQ");
    profile.defaultStack.entries.prepend({ eq.id, true });
    const auto output = AudioFilters::outputKey(QStringLiteral("pulse/live-speakers"));
    profile.outputs.insert(output, { QStringLiteral("Speakers"), { { eq.id, true } } });
    first.edit(ProfileKey, AudioFilters::encodeProfile(profile));
    first.sync->setAudioFilterRecoveryEnabled(true);
    first.cycle();
    second.cycle();
    require(second.chainNames().contains(QStringLiteral("Live EQ"))
            && second.settings->audioFilterStack({}).first().toMap().value(QStringLiteral("name")) == "Live EQ"
            && !second.settings->hasAudioFilterStack(output),
        "the library syncs and output stacks stay with their device");

    step("a chain deleted on one install is deleted on the other");
    const auto g2 = QString::fromLatin1(AudioFilters::G2Id);
    require(second.settings->removeAudioFilter(g2).isEmpty(), "remove a chain");
    second.cycle();
    first.cycle();
    require(!first.chainNames().contains(QStringLiteral("G2 speakers"))
            && first.status(ProfileKey) == QStringLiteral("synced")
            && second.status(ProfileKey) == QStringLiteral("synced"),
        "the deletion converges");

    step("no document carries a credential");
    const auto token = first.registry->accountList().front().configuration.value(QStringLiteral("token")).toString();
    for (const auto& key : { QStringLiteral("278fca80-aaf9-4d32-8458-388836790234"),
             QString::fromLatin1(AudioLibrarySync::LibraryDocument) }) {
        const auto stored = first.document(key);
        require(!token.isEmpty() && !stored.contains(token.toUtf8()) && !stored.contains(server.password.toUtf8())
                && !stored.contains("\"token\""),
            "a synchronized document never contains the account token or password");
    }
    std::cout << "live settings sync ok\n";
    return 0;
}

} // namespace LiveServer
