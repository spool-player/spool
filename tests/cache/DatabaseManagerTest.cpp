#include "cache/DatabaseManager.h"
#include "platform/CredentialStore.h"

#include "DurableStateFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include <QCoroTask>

#include <QAbstractEventDispatcher>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <iostream>

using namespace Spool;

namespace Spool {

// Inspect connection-local PRAGMAs and counters on their owning thread. A
// separate SQLite connection cannot observe synchronous, temp_store or changes.
struct DatabaseManagerTestAccess {
    static void inspect(DatabaseManager& manager, const std::function<void()>& callback)
    {
        SpoolTests::require(QMetaObject::invokeMethod(QAbstractEventDispatcher::instance(&manager.m_thread), callback,
                                Qt::BlockingQueuedConnection),
            "worker inspection should run");
    }
};

} // namespace Spool

namespace {

using SpoolTests::require;
using namespace SpoolTests::DurableState;

std::atomic<bool> settingWriteErrorLogged = false;

QSqlDatabase workerConnection(const QString& path)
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

qint64 scalar(QSqlDatabase connection, const QString& sql)
{
    QSqlQuery query(connection);
    require(query.exec(sql) && query.next(), "scalar query should succeed");
    return query.value(0).toLongLong();
}

void testBatchedAccesses(DatabaseManager& database, const QString& path)
{
    const QString ns = QStringLiteral("batch-access");
    const auto barrier = [&] { QCoro::waitFor(database.schemaVersionAsync()); };
    const auto changes = [&] {
        qint64 result = 0;
        DatabaseManagerTestAccess::inspect(
            database, [&] { result = scalar(workerConnection(path), QStringLiteral("SELECT total_changes()")); });
        return result;
    };
    const auto load = [&](const QString& key) { return QCoro::waitFor(database.loadCacheEntryAsync(ns, key)); };
    database.evictCacheEntries(0);
    database.saveCacheEntry(ns, QStringLiteral("first"), QByteArrayLiteral("first"));
    database.saveCacheEntry(ns, QStringLiteral("second"), QByteArrayLiteral("second"));
    barrier();
    const qint64 before = changes();
    QElapsedTimer benchmark;
    benchmark.start();
    for (int i = 0; i < 100; ++i)
        require(load(QStringLiteral("first")) == QByteArrayLiteral("first"), "repeated cache hit should load");
    std::cout << "100 cache hits: " << benchmark.elapsed() << " ms; SQLite writes: " << changes() - before << '\n';
    require(changes() == before, "100 cache hits must perform zero immediate SQLite writes");
    DatabaseManagerTestAccess::inspect(database, [&] {
        QSqlQuery fault(workerConnection(path));
        require(fault.exec(QStringLiteral("CREATE TRIGGER reject_cache_touch BEFORE UPDATE ON cache_entries "
                                          "BEGIN SELECT RAISE(ABORT, 'touch fault'); END")),
            "touch failure trigger should install");
    });
    database.evictCacheEntries(1);
    barrier();
    require(changes() == before, "failed touch flush must neither commit updates nor evict using stale LRU order");
    DatabaseManagerTestAccess::inspect(database, [&] {
        const auto connection = workerConnection(path);
        require(scalar(connection, QStringLiteral("SELECT COUNT(*) FROM cache_entries")) == 2,
            "failed touch flush must retain all rows");
        QSqlQuery fault(connection);
        require(fault.exec(QStringLiteral("DROP TRIGGER reject_cache_touch")), "touch failure trigger should remove");
    });
    database.evictCacheEntries(1);
    barrier();
    require(changes() == before + 2, "eviction should coalesce 100 touches to one update plus one deletion");
    require(load(QStringLiteral("second")).isEmpty(), "untouched newer insertion should be evicted before a read hit");
    require(load(QStringLiteral("first")) == QByteArrayLiteral("first"), "most recently read row should survive");

    // A later write must supersede a queued read, even within one clock tick.
    database.saveCacheEntry(ns, QStringLiteral("second"), QByteArrayLiteral("second"));
    require(!load(QStringLiteral("first")).isEmpty(), "first should receive another queued touch");
    require(!load(QStringLiteral("second")).isEmpty(), "second should receive a queued touch");
    database.saveCacheEntry(ns, QStringLiteral("first"), QByteArrayLiteral("rewritten"));
    database.evictCacheEntries(1);
    barrier();
    require(load(QStringLiteral("second")).isEmpty(), "queued touch must not overwrite a more recent write");
    require(load(QStringLiteral("first")) == QByteArrayLiteral("rewritten"), "most recent write should survive");

    const qint64 beforeTimer = changes();
    // The worker has its own event loop, so no GUI event processing is needed.
    QElapsedTimer deadline;
    deadline.start();
    while (changes() == beforeTimer && deadline.elapsed() < 10000)
        QThread::msleep(50);
    require(changes() == beforeTimer + 1, "periodic flush should persist the pending touch exactly once");

    database.invalidateCacheNamespace(ns);
    database.saveCacheEntry(ns, QStringLiteral("first"), QByteArrayLiteral("fresh"));
    database.saveCacheEntry(ns, QStringLiteral("second"), QByteArrayLiteral("second"));
    require(!load(QStringLiteral("first")).isEmpty(), "shutdown touch should be pending");
    database.shutdown();
    require(database.initialize(path), "database should reopen after flushing on shutdown");
    database.evictCacheEntries(1);
    barrier();
    require(load(QStringLiteral("second")).isEmpty(), "shutdown must flush touches before the next eviction");
    require(load(QStringLiteral("first")) == QByteArrayLiteral("fresh"), "shutdown must preserve most recent access");
    database.invalidateCacheNamespace(ns);
    barrier();

    database.saveCacheEntry(ns, QStringLiteral("shared"), QByteArrayLiteral("first namespace"));
    database.saveCacheEntry(QStringLiteral("other"), QStringLiteral("shared"), QByteArrayLiteral("other namespace"));
    require(!QCoro::waitFor(database.loadCacheEntryAsync(QStringLiteral("other"), QStringLiteral("shared"))).isEmpty(),
        "other namespace should have its own pending access");
    require(!load(QStringLiteral("shared")).isEmpty(), "same key in first namespace should have a separate access");
    const qint64 beforeNamespaces = changes();
    database.evictCacheEntries(1);
    barrier();
    require(changes() == beforeNamespaces + 3, "same key in two namespaces must flush two touches plus one deletion");
    require(QCoro::waitFor(database.loadCacheEntryAsync(QStringLiteral("other"), QStringLiteral("shared"))).isEmpty(),
        "eviction should use each namespace's distinct access order");
    require(load(QStringLiteral("shared")) == QByteArrayLiteral("first namespace"),
        "latest namespace access should survive");
    database.invalidateCacheNamespace(ns);
    barrier();
}

// Real damage is set aside as a whole set: the commit that lives only in the
// WAL must come back when the backup set is opened.
void testCorruptionPreservesTheWal()
{
    QTemporaryDir directory;
    require(directory.isValid(), "corruption directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    {
        DatabaseManager seed;
        require(seed.initialize(cachePath), "corruption seed should open");
        seed.saveSeriesTrackPreference({ QStringLiteral("account"), QStringLiteral("series") }, TrackKind::Audio,
            SeriesTrackPreference { QStringLiteral("lang:en"), 1, false });
        QCoro::waitFor(seed.saveSettings({ { QStringLiteral("client/deviceId"), QStringLiteral("device") } }));
        seed.shutdown();
    }
    QByteArray mainImage;
    QByteArray walImage;
    qint64 pageSize = 0;
    qint64 damagedPage = 0;
    {
        QSqlDatabase writer = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("wal-writer"));
        writer.setDatabaseName(statePath);
        require(writer.open(), "WAL writer should open");
        QSqlQuery query(writer);
        require(query.exec(QStringLiteral("PRAGMA wal_autocheckpoint = 0")), "checkpoints should be off");
        query.prepare(QStringLiteral("INSERT INTO kv(key, value) VALUES(?, ?)"));
        query.addBindValue(QString(ProviderAccountsKey));
        query.addBindValue(accountsJson(QStringLiteral("wal-only")));
        require(query.exec(), "the last commit should land in the WAL");
        // What a crash leaves on disk: the commit lives only in the WAL.
        mainImage = fileBytes(statePath);
        walImage = fileBytes(statePath + QStringLiteral("-wal"));
        pageSize = scalar(writer, QStringLiteral("PRAGMA page_size"));
        damagedPage = scalar(
            writer, QStringLiteral("SELECT rootpage FROM sqlite_master WHERE name = 'series_track_preferences'"));
        query = QSqlQuery();
        writer.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("wal-writer"));
    require(!walImage.isEmpty() && damagedPage > 1, "crash image should hold a WAL and a separate table page");
    mainImage.replace((damagedPage - 1) * pageSize, pageSize, QByteArray(pageSize, '\xff'));
    writeFile(statePath, mainImage);
    writeFile(statePath + QStringLiteral("-wal"), walImage);
    QFile::remove(statePath + QStringLiteral("-shm"));

    DatabaseManager damaged;
    NoticeRecorder recorder(damaged);
    require(damaged.initialize(cachePath), "corrupt durable state should not block startup");
    require(QCoro::waitFor(damaged.loadSettingAsync(QString(ProviderAccountsKey))).isEmpty(),
        "corrupt durable state should restart empty");
    QCoreApplication::processEvents();
    require(recorder.notice.contains(QStringLiteral("was reset")), "a reset should be announced");
    damaged.shutdown();

    const QStringList backups = stateBackups(directory);
    const auto set = std::find_if(backups.cbegin(), backups.cend(), [](const QString& name) {
        return !name.endsWith(QLatin1String("-wal")) && !name.endsWith(QLatin1String("-shm"));
    });
    require(set != backups.cend() && backups.contains(*set + QStringLiteral("-wal")),
        "the backup set must keep the WAL beside the database it belongs to");
    {
        QSqlDatabase reopened = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("backup-set"));
        reopened.setDatabaseName(directory.filePath(*set));
        require(reopened.open(), "backup set should open");
        QSqlQuery query(reopened);
        query.prepare(QStringLiteral("SELECT value FROM kv WHERE key = ?"));
        query.addBindValue(QString(ProviderAccountsKey));
        require(query.exec() && query.next() && query.value(0).toString() == accountsJson(QStringLiteral("wal-only")),
            "reopening the backup set must recover the last committed row");
        query = QSqlQuery();
        reopened.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("backup-set"));
}

// A database the old code wrongly reset comes back by itself on launch; one
// the user emptied stays empty, and a damaged backup is never restored.
void testHealthyBackupIsRestored()
{
    QTemporaryDir directory;
    require(directory.isValid(), "self-heal directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    const QString accountId = QStringLiteral("self-heal-account");
    const QString healthyBackup = statePath + QStringLiteral(".corrupt-20261209T143745123Z");
    seedSignedInState(cachePath, accountId);
    // What a false reset left behind: the healthy file set aside, and a new
    // database the next launch used for nothing but a fresh device ID.
    require(QFile::rename(statePath, healthyBackup), "healthy state should be set aside as the old code did");
    {
        QSqlDatabase fresh = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("fresh-state"));
        fresh.setDatabaseName(statePath);
        require(fresh.open(), "fresh state should open");
        QSqlQuery query(fresh);
        require(query.exec(QStringLiteral("CREATE TABLE kv (key TEXT PRIMARY KEY, value TEXT NOT NULL)"))
                && query.exec(QStringLiteral("INSERT INTO kv VALUES ('client/deviceId', 'fresh-device')")),
            "fresh state should hold only a device ID");
        query = QSqlQuery();
        fresh.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("fresh-state"));

    DatabaseManager healed;
    NoticeRecorder recorder(healed);
    require(healed.initialize(cachePath), "self-heal should not block startup");
    require(QCoro::waitFor(healed.loadSettingAsync(QString(ProviderAccountsKey))) == accountsJson(accountId),
        "an empty state next to a healthy backup must get its accounts back");
    require(QCoro::waitFor(healed.loadDeviceIdAsync()) == QStringLiteral("device-") + accountId,
        "the restored device ID must replace the one the empty state invented");
    require(CredentialStore::load(accountId) == credentialFor(accountId),
        "the restored account must still find its credential");
    QCoreApplication::processEvents();
    require(recorder.notice.contains(QStringLiteral("restored your accounts")), "a restore should be announced");
    // The user then signs out of everything.
    const QString signedOut = QStringLiteral(R"({"format":2,"accounts":[]})");
    QCoro::waitFor(healed.saveSettings({ { QString(ProviderAccountsKey), signedOut } }));
    healed.shutdown();

    DatabaseManager emptied;
    require(emptied.initialize(cachePath), "emptied state should reopen");
    require(QCoro::waitFor(emptied.loadSettingAsync(QString(ProviderAccountsKey))) == signedOut,
        "a database the user emptied must not be refilled from an old backup");
    emptied.shutdown();

    // A newest backup that fails quick_check is never restored.
    for (const QString& suffix : { QString(), QStringLiteral("-wal"), QStringLiteral("-shm") })
        QFile::remove(statePath + suffix);
    const QString damagedBackup = statePath + QStringLiteral(".corrupt-20261210T010000000Z");
    QByteArray damagedImage = fileBytes(healthyBackup);
    const qsizetype pageSize = 4096;
    require(damagedImage.size() > 2 * pageSize, "backup should span several pages");
    damagedImage.replace(damagedImage.size() - pageSize, pageSize, QByteArray(pageSize, '\xff'));
    writeFile(damagedBackup, damagedImage);
    DatabaseManager refused;
    NoticeRecorder refusedRecorder(refused);
    require(refused.initialize(cachePath), "a damaged backup should not block startup");
    require(QCoro::waitFor(refused.loadSettingAsync(QString(ProviderAccountsKey))).isEmpty(),
        "a damaged newest backup must not be restored");
    QCoreApplication::processEvents();
    require(refusedRecorder.notice.isEmpty(), "nothing restored, nothing announced");
    refused.shutdown();
    CredentialStore::remove(accountId);
}

} // namespace

SPOOL_TEST_MAIN("database-manager")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "temporary directory should be available");
    const QString credentialPath = directory.filePath(QStringLiteral("credentials"));
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", credentialPath.toUtf8());
    const QString databasePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));

    {
        QSqlDatabase invalid = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("invalid-seed"));
        invalid.setDatabaseName(databasePath);
        require(invalid.open(), "invalid cache seed should open");
        QSqlQuery query(invalid);
        require(query.exec(QStringLiteral("PRAGMA user_version = 999")), "invalid schema should be seeded");
        invalid.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("invalid-seed"));

    DatabaseManager database;
    bool recoveryNotified = false;
    QObject::connect(
        &database, &DatabaseManager::recoveryNotice, [&recoveryNotified](const QString&) { recoveryNotified = true; });
    require(database.initialize(databasePath), "database should rebuild an unsupported cache");
    require(QCoro::waitFor(database.loadCacheEntryAsync(QStringLiteral("test"), QStringLiteral("missing"))).isEmpty(),
        "recovered cache can be read and contains no stale rows");
    QCoreApplication::processEvents();
    require(recoveryNotified, "cache recovery should produce a user-visible notice");
    require(QDir(directory.path()).entryList({ QStringLiteral("cache.sqlite.corrupt-*") }, QDir::Files).size() == 1,
        "future cache should be preserved as a diagnostic backup");

    DatabaseManagerTestAccess::inspect(database, [&] {
        for (const QString& path : { databasePath, statePath }) {
            const auto connection = workerConnection(path);
            QSqlQuery journal(connection);
            require(journal.exec(QStringLiteral("PRAGMA journal_mode")) && journal.next()
                    && journal.value(0).toString() == QStringLiteral("wal"),
                "worker connection should use WAL");
            // Durable state keeps FULL so a power cut cannot drop committed
            // accounts or settings; the disposable cache trades that for speed.
            require(scalar(connection, QStringLiteral("PRAGMA synchronous")) == (path == statePath ? 2 : 1),
                "state should use synchronous=FULL and cache synchronous=NORMAL");
            require(scalar(connection, QStringLiteral("PRAGMA temp_store")) == 2,
                "worker connection should use temp_store=MEMORY");
        }
    });
    testBatchedAccesses(database, databasePath);

    database.saveSetting(QStringLiteral("batch/first"), QStringLiteral("one"));
    database.saveSetting(QStringLiteral("batch/second"), QStringLiteral("two"));
    const QVariantMap batch = QCoro::waitFor(database.loadValuesAsync(
        { QStringLiteral("batch/first"), QStringLiteral("batch/second"), QStringLiteral("batch/missing") }));
    require(batch.value(QStringLiteral("batch/first")).toString() == QStringLiteral("one"),
        "batch read should return the first stored value");
    require(batch.value(QStringLiteral("batch/second")).toString() == QStringLiteral("two"),
        "batch read should return the second stored value");
    require(!batch.value(QStringLiteral("batch/missing")).isValid(),
        "batch read should preserve a missing value as invalid");

    QCoro::waitFor(database.saveSettings({ { QStringLiteral("transaction/value"), QStringLiteral("old") },
        { QStringLiteral("transaction/intent"), QStringLiteral("old-intent") } }));
    {
        QSqlDatabase fault = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("settings-fault"));
        fault.setDatabaseName(statePath);
        require(fault.open(), "settings fault connection should open");
        QSqlQuery query(fault);
        require(
            query.exec(QStringLiteral("CREATE TRIGGER reject_settings_intent BEFORE INSERT ON kv "
                                      "WHEN NEW.key = 'transaction/value' BEGIN SELECT RAISE(ABORT, 'fault'); END")),
            "transaction failure trigger should install");
        bool failed = false;
        try {
            QCoro::waitFor(
                database.saveSettings({ { QStringLiteral("transaction/intent"), QStringLiteral("new-intent") },
                    { QStringLiteral("transaction/value"), QStringLiteral("new") } }));
        } catch (const std::exception&) {
            failed = true;
        }
        require(failed, "failed transaction must propagate to the awaiting caller");
        const auto previousHandler
            = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext&, const QString& message) {
                  if (type == QtWarningMsg && message.startsWith(QStringLiteral("database: setting write failed"))
                      && message.contains(QStringLiteral("fault")))
                      settingWriteErrorLogged = true;
              });
        database.saveSetting(QStringLiteral("transaction/value"), QStringLiteral("rejected"));
        require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("transaction/value"))) == QStringLiteral("old"),
            "failed individual write must leave the durable setting unchanged");
        qInstallMessageHandler(previousHandler);
        require(settingWriteErrorLogged, "failed setValue should log SQLite's error text");
        const QVariantMap unchanged = QCoro::waitFor(
            database.loadValuesAsync({ QStringLiteral("transaction/intent"), QStringLiteral("transaction/value") }));
        require(unchanged.value(QStringLiteral("transaction/intent")) == QStringLiteral("old-intent")
                && unchanged.value(QStringLiteral("transaction/value")) == QStringLiteral("old"),
            "failure committed intent without its setting value");
        require(query.exec(QStringLiteral("DROP TRIGGER reject_settings_intent")), "failure trigger should remove");
        fault.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("settings-fault"));
    QCoro::waitFor(database.saveSettings({ { QStringLiteral("transaction/intent"), QStringLiteral("new-intent") },
        { QStringLiteral("transaction/value"), QStringLiteral("new") } }));
    require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("transaction/value"))) == QStringLiteral("new")
            && QCoro::waitFor(database.loadSettingAsync(QStringLiteral("transaction/intent")))
                == QStringLiteral("new-intent"),
        "successful retry did not durably commit both settings and intent");

    QCoro::waitFor(database.saveSettings({ { QStringLiteral("transaction/intent"), QString() } }));
    const QVariant cleared = QCoro::waitFor(database.loadValuesAsync({ QStringLiteral("transaction/intent") }))
                                 .value(QStringLiteral("transaction/intent"));
    require(cleared.isValid() && !cleared.isNull() && cleared.toString().isEmpty(),
        "clearing a pending application must persist empty text, not violate the SQL NOT NULL constraint");
    {
        QTemporaryDir otherDirectory;
        require(otherDirectory.isValid(), "independent database directory should exist");
        DatabaseManager other;
        require(other.initialize(otherDirectory.filePath(QStringLiteral("cache.sqlite"))),
            "second concurrent database worker should initialize");
        QCoro::waitFor(database.saveSettings({ { QStringLiteral("replica/value"), QStringLiteral("first") } }));
        QCoro::waitFor(other.saveSettings({ { QStringLiteral("replica/value"), QStringLiteral("second") } }));
        require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("replica/value"))) == QStringLiteral("first")
                && QCoro::waitFor(other.loadSettingAsync(QStringLiteral("replica/value"))) == QStringLiteral("second"),
            "concurrent database workers shared a connection or durable state");
        other.shutdown();
        require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("replica/value"))) == QStringLiteral("first"),
            "shutting down a replica removed another worker's connection");
    }

    // The native Jellyfin client's sign-ins stay readable for the one-time
    // move to provider accounts; the token only ever lives in the credential store.
    const QString legacyToken = QStringLiteral("secret");
    require(CredentialStore::save(QStringLiteral("profile"), legacyToken), "legacy token should be stored");
    {
        QSqlDatabase seed = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("legacy-seed"));
        seed.setDatabaseName(statePath);
        require(seed.open(), "durable state should open for legacy seed");
        QSqlQuery query(seed);
        require(query.exec(QStringLiteral("INSERT INTO profiles VALUES ('profile', 'server', 'Server', "
                                          "'https://example.test', 'user', 'User', '', 2, 1, 0)")),
            "legacy profile should be seeded");
        seed.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("legacy-seed"));
    const auto requireLegacyAccount = [&](DatabaseManager& manager, const char *message) {
        const QVariantList accounts = QCoro::waitFor(manager.loadLegacyAccountsAsync());
        require(accounts.size() == 1, message);
        const QVariantMap account = accounts.front().toMap();
        require(account.value(QStringLiteral("server")).toString() == QStringLiteral("https://example.test")
                && account.value(QStringLiteral("userId")).toString() == QStringLiteral("user")
                && account.value(QStringLiteral("token")).toString() == legacyToken,
            message);
    };
    requireLegacyAccount(database, "legacy sign-in should be readable with its token");
#if !defined(Q_OS_WIN) && !defined(SPOOL_APPLE_MOBILE)
    const QFileInfo credentialInfo(QDir(credentialPath).entryInfoList(QDir::Files).front());
    require((credentialInfo.permissions()
                & (QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ReadOther | QFileDevice::WriteOther))
            == 0,
        "credential file should be owner-only");
#endif
    QFile durableState(statePath);
    require(durableState.open(QIODevice::ReadOnly), "durable state should be readable for token inspection");
    require(!durableState.readAll().contains(legacyToken.toUtf8()),
        "SQLite durable state must not contain an access-token copy");
    durableState.close();
    database.saveDeviceId(QStringLiteral("device"));
    const StartupState startup = QCoro::waitFor(
        database.loadStartupStateAsync({ QStringLiteral("batch/first"), QStringLiteral("batch/missing") }));
    require(startup.deviceId == QStringLiteral("device"), "startup state should include the device identifier");
    require(startup.values.value(QStringLiteral("batch/first")).toString() == QStringLiteral("one"),
        "startup state should include requested values");
    require(!startup.values.value(QStringLiteral("batch/missing")).isValid(),
        "startup state should preserve missing values as invalid");

    const QJsonObject homePayload {
        { QStringLiteral("title"), QStringLiteral("Continue Watching") },
        { QStringLiteral("count"), 2 },
    };
    database.saveHomePayload(QStringLiteral("server/user"), 1, homePayload);
    require(QCoro::waitFor(database.loadHomePayloadAsync(QStringLiteral("server/user"), 1)) == homePayload,
        "home payload should load for matching schema");
    require(QCoro::waitFor(database.loadHomePayloadAsync(QStringLiteral("server/user"), 2)).isEmpty(),
        "home payload should not load for a different schema");

    {
        QSqlDatabase tamper = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("payload-tamper"));
        tamper.setDatabaseName(databasePath);
        require(tamper.open(), "cache tamper connection should open");
        QSqlQuery query(tamper);
        require(query.exec(QStringLiteral("UPDATE home_payload SET payload = 'not-json'")),
            "malformed home payload should be seeded");
        tamper.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("payload-tamper"));
    require(QCoro::waitFor(database.loadHomePayloadAsync(QStringLiteral("server/user"), 1)).isEmpty(),
        "malformed home payload should be treated as a cache miss");

    database.saveCacheEntry(QStringLiteral("test"), QStringLiteral("fresh"), QByteArrayLiteral("value"), 5000);
    require(QCoro::waitFor(database.loadCacheEntryAsync(QStringLiteral("test"), QStringLiteral("fresh")))
            == QByteArrayLiteral("value"),
        "fresh cache entry should load");

    database.invalidateCacheNamespace(QStringLiteral("test"));
    require(QCoro::waitFor(database.loadCacheEntryAsync(QStringLiteral("test"), QStringLiteral("fresh"))).isEmpty(),
        "namespace invalidation should remove entries");

    database.saveCacheEntry(QStringLiteral("test"), QStringLiteral("expired"), QByteArrayLiteral("value"), 1);
    QThread::msleep(5);
    require(QCoro::waitFor(database.loadCacheEntryAsync(QStringLiteral("test"), QStringLiteral("expired"))).isEmpty(),
        "expired cache entry should not load");

    database.saveCacheEntry(QStringLiteral("test"), QStringLiteral("old"), QByteArrayLiteral("old"));
    QThread::msleep(2);
    database.saveCacheEntry(QStringLiteral("test"), QStringLiteral("new"), QByteArrayLiteral("new"));
    database.evictCacheEntries(1);
    require(QCoro::waitFor(database.loadCacheEntryAsync(QStringLiteral("test"), QStringLiteral("old"))).isEmpty(),
        "least recently used entry should be evicted");
    require(QCoro::waitFor(database.loadCacheEntryAsync(QStringLiteral("test"), QStringLiteral("new")))
            == QByteArrayLiteral("new"),
        "newest cache entry should remain");
    // These two accounts produce the very same eight-character scoped ID.
    const SeriesTrackScope a { QStringLiteral("c0111ded-first"), QStringLiteral("c0111ded:series/opaque:part") };
    const SeriesTrackScope b { QStringLiteral("c0111ded-second"), a.seriesId };
    const SeriesTrackScope unrelated { a.accountId, QStringLiteral("c0111ded:another-series") };
    const SeriesTrackPreference japanese { QStringLiteral("lang:ja"), 1, false };
    const SeriesTrackPreference english { QStringLiteral("lang:en"), 1, false };
    const SeriesTrackPreference forced { QStringLiteral("lang:en"), 1, true };
    const SeriesTrackPreference off;
    database.saveSeriesTrackPreference(a, TrackKind::Audio, english);
    database.saveSeriesTrackPreference(a, TrackKind::Subtitle, forced);
    database.saveSeriesTrackPreference(a, TrackKind::Audio, japanese);
    database.saveSeriesTrackPreference(b, TrackKind::Subtitle, off);
    database.saveSeriesTrackPreference(unrelated, TrackKind::Audio, english);
    const auto firstAccount = QCoro::waitFor(database.loadSeriesTrackPreferences(a));
    require(firstAccount.audio == japanese && firstAccount.subtitle == forced,
        "changing audio must not wipe remembered forced subtitles");
    const auto secondAccount = QCoro::waitFor(database.loadSeriesTrackPreferences(b));
    require(!secondAccount.audio && secondAccount.subtitle == off,
        "an identical short scoped ID in another account must not share preferences");
    database.saveSeriesTrackPreference(a, TrackKind::Audio, std::nullopt);
    const auto clearedAudio = QCoro::waitFor(database.loadSeriesTrackPreferences(a));
    require(!clearedAudio.audio && clearedAudio.subtitle == forced, "clearing audio must not clear subtitles");
    database.shutdown();

    DatabaseManager persisted;
    require(persisted.initialize(databasePath), "durable settings should reopen");
    require(QCoro::waitFor(persisted.loadSettingAsync(QStringLiteral("batch/first"))) == QStringLiteral("one")
            && QCoro::waitFor(persisted.loadSettingAsync(QStringLiteral("batch/second"))) == QStringLiteral("two"),
        "individual setValue writes must survive closing and reopening");
    const QVariantMap durableBatch = QCoro::waitFor(
        persisted.loadValuesAsync({ QStringLiteral("transaction/value"), QStringLiteral("transaction/intent") }));
    require(durableBatch.value(QStringLiteral("transaction/value")) == QStringLiteral("new")
            && durableBatch.value(QStringLiteral("transaction/intent")).isValid()
            && durableBatch.value(QStringLiteral("transaction/intent")).toString().isEmpty(),
        "setValues must durably preserve both updated and cleared values");
    require(QCoro::waitFor(persisted.loadDeviceIdAsync()) == QStringLiteral("device"),
        "device identifier should survive reopening");
    persisted.shutdown();

    {
        QSqlDatabase old = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("old-row-seed"));
        old.setDatabaseName(databasePath);
        require(old.open(), "old row cache opens");
        QSqlQuery query(old);
        require(query.exec(QStringLiteral("PRAGMA user_version = 2")), "seed pre-preference cache");
        old.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("old-row-seed"));
    DatabaseManager upgraded;
    require(upgraded.initialize(databasePath), "old disposable rows rebuild");
    require(QCoro::waitFor(upgraded.loadCacheEntryAsync(QStringLiteral("test"), QStringLiteral("new"))).isEmpty(),
        "obsolete disposable rows must not survive a cache upgrade");
    require(QCoro::waitFor(upgraded.loadSettingAsync(QStringLiteral("batch/first"))) == QStringLiteral("one"),
        "discarding old rows preserves durable settings");
    requireLegacyAccount(upgraded, "discarding old rows preserves account credentials");
    require(QCoro::waitFor(upgraded.loadSeriesTrackPreferences(a)).subtitle == forced
            && QCoro::waitFor(upgraded.loadSeriesTrackPreferences(unrelated)).audio == english
            && QCoro::waitFor(upgraded.loadSeriesTrackPreferences(b)).subtitle == off,
        "series preferences survive database restart and disposable cache resets");
    upgraded.clearSeriesTrackPreferences(a.accountId);
    require(!QCoro::waitFor(upgraded.loadSeriesTrackPreferences(a)).subtitle
            && !QCoro::waitFor(upgraded.loadSeriesTrackPreferences(unrelated)).audio
            && QCoro::waitFor(upgraded.loadSeriesTrackPreferences(b)).subtitle == off,
        "account removal must erase all of that account's series and only that account's series");
    upgraded.shutdown();

    QFile corruptCache(databasePath);
    require(corruptCache.open(QIODevice::WriteOnly | QIODevice::Truncate), "cache should be writable for corruption");
    corruptCache.write("not a sqlite database");
    corruptCache.close();

    DatabaseManager recovered;
    require(recovered.initialize(databasePath), "corrupt disposable cache should not block startup");
    require(QCoro::waitFor(recovered.loadSettingAsync(QStringLiteral("batch/first"))) == QStringLiteral("one"),
        "cache recovery must preserve durable settings");
    requireLegacyAccount(recovered, "cache recovery must preserve legacy sign-ins");
    recovered.shutdown();

    // Damage a table's B-tree while leaving the schema and access index intact.
    // Startup should avoid scanning it, then the first failing query must rebuild.
    for (const QString& table : { QStringLiteral("home_payload"), QStringLiteral("cache_entries") }) {
        qint64 pageSize = 0;
        qint64 rootPage = 0;
        {
            QSqlDatabase seed = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("btree-seed"));
            seed.setDatabaseName(databasePath);
            require(seed.open(), "B-tree fault seed should open");
            QSqlQuery row(seed);
            const QString insert = table == QStringLiteral("home_payload")
                ? QStringLiteral("INSERT INTO home_payload VALUES ('damaged', 1, '{}', 0)")
                : QStringLiteral("INSERT INTO cache_entries VALUES ('test', 'damaged', X'01', 0, 0, NULL)");
            require(row.exec(insert), "corrupt table should have a row reachable through its healthy key index");
            pageSize = scalar(seed, QStringLiteral("PRAGMA page_size"));
            rootPage = scalar(seed, QStringLiteral("SELECT rootpage FROM sqlite_master WHERE name = '%1'").arg(table));
            seed.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("btree-seed"));
        QFile file(databasePath);
        require(rootPage > 1 && file.open(QIODevice::ReadWrite) && file.seek((rootPage - 1) * pageSize),
            "table root page should be writable");
        require(file.write(QByteArray(1, '\0')) == 1, "table root page should be corrupted");
        file.close();
        const auto backupsBefore
            = QDir(directory.path()).entryList({ QStringLiteral("cache.sqlite.corrupt-*") }, QDir::Files);

        DatabaseManager lazyRecovery;
        bool startupRecovered = false;
        QObject::connect(&lazyRecovery, &DatabaseManager::recoveryNotice,
            [&startupRecovered](const QString&) { startupRecovered = true; });
        require(lazyRecovery.initialize(databasePath), "unscanned cache corruption should not block startup");
        require(QCoro::waitFor(lazyRecovery.loadSettingAsync(QStringLiteral("batch/first"))) == QStringLiteral("one"),
            "lazy cache validation should keep state available");
        QCoreApplication::processEvents();
        require(!startupRecovered, "cache startup must not scan unrelated table B-trees");
        require(QDir(directory.path()).entryList({ QStringLiteral("cache.sqlite.corrupt-*") }, QDir::Files)
                == backupsBefore,
            "cache startup should defer deep corruption detection until the table is queried");
        if (table == QStringLiteral("home_payload"))
            require(QCoro::waitFor(lazyRecovery.loadHomePayloadAsync(QStringLiteral("damaged"), 1)).isEmpty(),
                "corrupt payload query should return a miss and rebuild");
        else
            require(QCoro::waitFor(lazyRecovery.loadCacheEntryAsync(QStringLiteral("test"), QStringLiteral("damaged")))
                        .isEmpty(),
                "corrupt cache entry query should return a miss and rebuild");
        require(QDir(directory.path()).entryList({ QStringLiteral("cache.sqlite.corrupt-*") }, QDir::Files)
                != backupsBefore,
            "query-detected corruption should preserve a diagnostic backup");
        lazyRecovery.saveCacheEntry(QStringLiteral("test"), QStringLiteral("rebuilt"), QByteArrayLiteral("healthy"));
        require(QCoro::waitFor(lazyRecovery.loadCacheEntryAsync(QStringLiteral("test"), QStringLiteral("rebuilt")))
                == QByteArrayLiteral("healthy"),
            "cache should accept writes after runtime corruption recovery");
        lazyRecovery.saveHomePayload(QStringLiteral("rebuilt"), 1, homePayload);
        require(QCoro::waitFor(lazyRecovery.loadHomePayloadAsync(QStringLiteral("rebuilt"), 1)) == homePayload,
            "home payload should accept writes after runtime corruption recovery");
        require(QCoro::waitFor(lazyRecovery.loadSettingAsync(QStringLiteral("batch/first"))) == QStringLiteral("one"),
            "runtime cache corruption recovery must preserve durable settings");
        requireLegacyAccount(lazyRecovery, "runtime cache corruption recovery must preserve sign-ins");
        lazyRecovery.shutdown();
        QThread::msleep(2);
    }

    for (int attempt = 0; attempt < 4; ++attempt) {
        QThread::msleep(2);
        QFile repeatedCorruption(databasePath);
        require(repeatedCorruption.open(QIODevice::WriteOnly | QIODevice::Truncate),
            "cache should remain writable for repeated corruption");
        repeatedCorruption.write("broken");
        repeatedCorruption.close();
        DatabaseManager retry;
        require(retry.initialize(databasePath), "repeated cache corruption should remain recoverable");
        retry.shutdown();
    }
    require(QDir(directory.path()).entryList({ QStringLiteral("cache.sqlite.corrupt-*") }, QDir::Files).size() == 3,
        "cache diagnostic backups should be capped");

    {
        QSqlDatabase futureState = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("future-state"));
        futureState.setDatabaseName(statePath);
        require(futureState.open(), "durable state should open for future-version seed");
        QSqlQuery query(futureState);
        require(query.exec(QStringLiteral("PRAGMA user_version = 999")), "future durable schema should be seeded");
        futureState.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("future-state"));

    const QByteArray futureBytes = fileBytes(statePath);
    DatabaseManager newerState;
    NoticeRecorder newerRecorder(newerState);
    require(newerState.initialize(databasePath), "future durable state should not block startup");
    require(QCoro::waitFor(newerState.loadLegacyAccountsAsync()).isEmpty()
            && QCoro::waitFor(newerState.loadSettingAsync(QStringLiteral("batch/first"))).isEmpty(),
        "durable state from a newer build must not be read as this build's schema");
    QCoreApplication::processEvents();
    require(newerRecorder.notice.contains(QStringLiteral("newer version")),
        "refusing a newer schema should tell the user why nothing saves");
    newerState.saveSetting(QStringLiteral("batch/first"), QStringLiteral("overwritten"));
    newerState.shutdown();
    require(
        fileBytes(statePath) == futureBytes, "durable state from a newer build must be left byte for byte as it is");
    require(CredentialStore::load(QStringLiteral("profile")) == legacyToken,
        "durable-state recovery must not erase credentials from the independent credential store");
    require(stateBackups(directory).isEmpty(), "a newer schema is not corruption and must not be set aside");

    QFile::setPermissions(databasePath, QFileDevice::ReadOwner);
    QFile::setPermissions(statePath, QFileDevice::ReadOwner);
    DatabaseManager readOnly;
    require(readOnly.initialize(databasePath), "read-only storage should fall back without blocking startup");
    readOnly.shutdown();
    QFile::setPermissions(databasePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    QFile::setPermissions(statePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    CredentialStore::remove(QStringLiteral("profile"));

    testCorruptionPreservesTheWal();
    testHealthyBackupIsRestored();
    return 0;
}
