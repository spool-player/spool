#pragma once

#include "TestRequire.h"
#include "cache/DatabaseManager.h"

#include <QAbstractEventDispatcher>
#include <QMetaObject>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QString>

#include <functional>

namespace Spool {

// Inspect connection-local PRAGMAs and counters on their owning thread. A
// separate SQLite connection cannot observe synchronous, temp_store or changes.
struct DatabaseManagerTestAccess {
    static void useNetworkDrive(DatabaseManager& manager)
    {
        manager.m_networkDrive = [](const QString&) { return true; };
    }
    static void inspect(DatabaseManager& manager, const std::function<void()>& callback)
    {
        SpoolTests::require(QMetaObject::invokeMethod(QAbstractEventDispatcher::instance(&manager.m_thread), callback,
                                Qt::BlockingQueuedConnection),
            "worker inspection should run");
    }
};

} // namespace Spool

namespace SpoolTests {

// The worker's own connection to path; call it on the worker's thread.
inline QSqlDatabase workerConnection(const QString& path)
{
    for (const QString& name : QSqlDatabase::connectionNames()) {
        if (!name.startsWith(QStringLiteral("spool_native_")))
            continue;
        const auto connection = QSqlDatabase::database(name, false);
        if (connection.databaseName() == path)
            return connection;
    }
    require(false, "worker connection should exist");
    return {};
}

// From here on SQLite refuses every write the worker makes to statePath with
// SQLITE_READONLY, as for a volume remounted read-only mid-session.
inline void refuseDurableWrites(Spool::DatabaseManager& manager, const QString& statePath)
{
    Spool::DatabaseManagerTestAccess::inspect(manager, [&] {
        QSqlQuery query(workerConnection(statePath));
        require(query.exec(QStringLiteral("PRAGMA query_only = 1")), "durable writes should be refused");
    });
}

} // namespace SpoolTests
