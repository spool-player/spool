#pragma once

#include "ProviderFixture.h"
#include "TestWait.h"
#include "app/SearchController.h"
#include "cache/DatabaseManager.h"
#include "provider/ItemStateLedger.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"

#include <QTemporaryDir>

namespace SpoolTests {

// The app always adds Downloads, even before the first download.
struct SearchFixture {
    QTemporaryDir directory;
    Spool::DatabaseManager database;
    Spool::ProviderRegistry registry { &database };
    Spool::LocalProvider downloads { "spool-downloads", {}, nullptr, {}, directory.filePath("offline-state") };
    Spool::SourceHub hub { &registry };
    Spool::ItemStateLedger& ledger = *hub.itemStates();
    Spool::SearchController search { &hub, &ledger, nullptr };

    SearchFixture()
    {
        require(directory.isValid() && database.initialize(directory.filePath("cache.sqlite")), "search database");
        const auto installs = directory.filePath("providers");
        require(Spool::ProviderPackage::install(ProviderFixture::package(), installs).has_value(), "search package");
        registry.setInstallDirectory(installs);
        registry.loadModules();
        QCoro::waitFor(registry.restore());
        hub.addSource(&downloads);
        waitUntil([&] { return downloads.ready(); }, "downloads ready");
    }

    QString add(const QString& viewer, const QString& server, const QVariantMap& configuration = {})
    {
        const auto id = registry.finishSetup({},
            { { "module", "fixture.test" }, { "account", viewer }, { "group", viewer }, { "label", viewer },
                { "detail", server }, { "configuration", configuration } });
        require(!id.isEmpty(), "search account saved");
        waitUntil([&] { return hub.source(id); }, "search source joined");
        return id;
    }

    void fail(const QString& account, const QString& code)
    {
        QCoro::waitFor(hub.call(account, "setFailure", { { "code", code } }));
    }

    void run(const QString& query)
    {
        if (query.isEmpty())
            search.retry();
        else
            search.search(query);
        waitUntil([&] { return !search.busy(); }, "search finished");
    }

    static QVariantList crowded()
    {
        QVariantList items;
        for (int i = 0; i < 203; ++i)
            items.append(QVariantMap { { "id", QString::number(i) }, { "title", QStringLiteral("Pilot %1").arg(i + 1) },
                { "type", i < 200 ? "Episode" : "Movie" } });
        return items;
    }
};

} // namespace SpoolTests
