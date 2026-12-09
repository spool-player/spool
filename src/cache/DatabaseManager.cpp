#include "DatabaseManager.h"

#include "../common/StorageSpace.h"
#include "../diagnostics/Diagnostics.h"
#include "../platform/CredentialStore.h"
#include <QCoroFuture>

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QMetaObject>
#include <QPointer>
#include <QPromise>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTimeZone>
#include <QTimer>
#include <QVariant>
#include <QVector>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>

namespace Spool {

namespace {

    enum class StoreStatus {
        Ready,
        Corrupt, // SQLite found the bytes damaged: set aside and rebuild.
        Unavailable, // Full disk, I/O error, permissions, locks: the file is fine.
        Unsupported, // A schema this build does not know.
    };

    struct StoreOpen {
        StoreStatus status = StoreStatus::Ready;
        int code = 0; // SQLite's primary result code, when it reported one.
        QString error;

        bool ready() const
        {
            return status == StoreStatus::Ready;
        }
    };

} // namespace

class DatabaseWorker final : public QObject {
    Q_OBJECT

public:
    DatabaseWorker()
    {
        m_accessTimer.setInterval(5000);
        m_accessTimer.setSingleShot(true);
        connect(&m_accessTimer, &QTimer::timeout, this, [this] {
            if (!flushCacheAccesses() && !m_pendingAccesses.isEmpty())
                m_accessTimer.start();
        });
    }

    bool initialize(const QString& cachePath)
    {
        QElapsedTimer timer;
        timer.start();
        // A missing or incompatible Qt plugin is an environment failure, not
        // evidence that the user's durable state is corrupt.
        m_database = QSqlDatabase::addDatabase(
            QStringLiteral("QSQLITE"), QStringLiteral("spool_native_state_") + m_connectionId);
        if (!m_database.isValid()) {
            qWarning() << "database: SQLite driver unavailable; local account data left unchanged";
            return false;
        }
        const QFileInfo cacheInfo(cachePath);
        if (!QDir().mkpath(cacheInfo.absolutePath())) {
            qWarning() << "database: failed to create data directory for" << cachePath;
            return initializeTransient();
        }
        QFile::setPermissions(
            cacheInfo.absolutePath(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

        const QString statePath = cacheInfo.dir().filePath(QStringLiteral("state.sqlite"));
        const StoreOpen state = openState(statePath);
        switch (state.status) {
        case StoreStatus::Ready:
            restoreFromBackup(statePath);
            break;
        case StoreStatus::Corrupt:
            qWarning() << "database: durable state is corrupt; preserving and rebuilding" << statePath << state.error;
            if (!recoverState(statePath))
                return false;
            addNotice(QStringLiteral(
                "Local account data could not be read and was reset. A diagnostic backup was preserved."));
            break;
        case StoreStatus::Unavailable:
        case StoreStatus::Unsupported:
            // Nothing about the file says it is damaged: leave it exactly as
            // it is, save nothing this session and try again next launch.
            qWarning() << "database: durable state left unchanged; not saving this session" << statePath
                       << "sqlite code" << state.code << state.error;
            if (!openStateWithoutWrites(statePath, state.status == StoreStatus::Unsupported))
                return false;
            addNotice(unsavedStateNotice(state, statePath));
            break;
        }
        qInfo() << "startup: durable database ready in" << timer.elapsed() << "ms";
        const StoreOpen cache = openCache(cachePath);
        if (cache.status == StoreStatus::Unavailable) {
            qWarning() << "database: cache unavailable; caching in memory this session" << cachePath << "sqlite code"
                       << cache.code << cache.error;
            closeForRecovery(m_cacheDatabase);
            if (!openCache(QStringLiteral(":memory:")).ready())
                return false;
        } else if (!cache.ready()) {
            qWarning() << "database: invalid cache; preserving and rebuilding" << cachePath << cache.error;
            if (!recoverCache(cachePath))
                return false;
            addNotice(QStringLiteral("The local cache was damaged and has been rebuilt."));
        }
        m_space.setPath(cacheInfo.absolutePath());
        if (m_space.low()) {
            qWarning() << "database: less than" << StorageSpace::LowThresholdBytes / (1024 * 1024)
                       << "MB free; optional cache writes stop";
            addNotice(QStringLiteral(
                "Storage is almost full. Spool stopped caching to keep your saved data safe; free some space."));
        }
        qInfo() << "startup: database worker ready in" << timer.elapsed() << "ms";
        return true;
    }

    QString recoveryNotice() const
    {
        return m_recoveryNotice;
    }

    QVariant value(const QString& key)
    {
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral("SELECT value FROM kv WHERE key = ?"));
        query.addBindValue(key);
        if (!query.exec() || !query.next())
            return {};
        return query.value(0);
    }

    QVariantMap values(const QStringList& keys)
    {
        QVariantMap result;
        if (keys.isEmpty())
            return result;

        QStringList placeholders;
        placeholders.reserve(keys.size());
        for (const QString& key : keys) {
            result.insert(key, {});
            placeholders.append(QStringLiteral("?"));
        }

        QSqlQuery query(m_database);
        query.prepare(QStringLiteral("SELECT key, value FROM kv WHERE key IN (%1)").arg(placeholders.join(',')));
        for (const QString& key : keys)
            query.addBindValue(key);
        if (!query.exec()) {
            qWarning() << "database: batch value load failed" << query.lastError().text();
            return result;
        }
        while (query.next())
            result.insert(query.value(0).toString(), query.value(1));
        return result;
    }

    void setValue(const QString& key, const QVariant& value)
    {
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral("INSERT INTO kv(key, value) VALUES(?, ?) "
                                     "ON CONFLICT(key) DO UPDATE SET value = excluded.value"));
        query.addBindValue(key);
        const QString text = value.toString();
        query.addBindValue(text.isNull() ? QStringLiteral("") : text);
        if (!query.exec())
            qWarning() << "database: setting write failed" << query.lastError().text();
    }

    void setValues(const QVariantMap& values)
    {
        if (values.isEmpty())
            return;
        if (!m_database.transaction())
            throw std::runtime_error("Could not begin settings transaction");
        QSqlQuery query(m_database);
        bool ok = query.prepare(QStringLiteral("INSERT INTO kv(key, value) VALUES(?, ?) "
                                               "ON CONFLICT(key) DO UPDATE SET value = excluded.value"));
        for (auto it = values.cbegin(); ok && it != values.cend(); ++it) {
            query.bindValue(0, it.key());
            const QString text = it.value().toString();
            query.bindValue(1, text.isNull() ? QStringLiteral("") : text);
            ok = query.exec();
        }
        if (!ok || !m_database.commit()) {
            m_database.rollback();
            throw std::runtime_error("Could not persist settings transaction");
        }
    }

    SeriesTrackPreferences seriesTrackPreferences(const SeriesTrackScope& scope)
    {
        SeriesTrackPreferences result;
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral("SELECT kind, track_key, occurrence, forced FROM series_track_preferences "
                                     "WHERE account_id = ? AND series_id = ?"));
        query.addBindValue(scope.accountId);
        query.addBindValue(scope.seriesId);
        if (query.exec()) {
            while (query.next()) {
                auto& track = query.value(0).toString() == QLatin1String("audio") ? result.audio : result.subtitle;
                track = SeriesTrackPreference { query.value(1).toString(), query.value(2).toInt(),
                    query.value(3).toBool() };
            }
        }
        return result;
    }

    void setSeriesTrackPreference(
        const SeriesTrackScope& scope, TrackKind kind, const std::optional<SeriesTrackPreference>& preference)
    {
        QSqlQuery query(m_database);
        const QString kindName = kind == TrackKind::Audio ? QStringLiteral("audio") : QStringLiteral("subtitle");
        if (!preference) {
            query.prepare(QStringLiteral("DELETE FROM series_track_preferences "
                                         "WHERE account_id = ? AND series_id = ? AND kind = ?"));
            query.addBindValue(scope.accountId);
            query.addBindValue(scope.seriesId);
            query.addBindValue(kindName);
            if (!query.exec())
                qWarning() << "database: could not delete series track preference" << query.lastError().text();
            return;
        }
        query.prepare(QStringLiteral(
            "INSERT INTO series_track_preferences "
            "(account_id, series_id, kind, track_key, occurrence, forced) VALUES (?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(account_id, series_id, kind) DO UPDATE SET "
            "track_key = excluded.track_key, occurrence = excluded.occurrence, forced = excluded.forced"));
        query.addBindValue(scope.accountId);
        query.addBindValue(scope.seriesId);
        query.addBindValue(kindName);
        query.addBindValue(preference->key.isEmpty() ? QStringLiteral("") : preference->key);
        query.addBindValue(preference->occurrence);
        query.addBindValue(preference->forced);
        if (!query.exec())
            qWarning() << "database: could not save series track preference" << query.lastError().text();
    }

    void clearSeriesTrackPreferences(const QString& accountId)
    {
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral("DELETE FROM series_track_preferences WHERE account_id = ?"));
        query.addBindValue(accountId);
        if (!query.exec())
            qWarning() << "database: could not clear series track preferences" << query.lastError().text();
    }

private:
    // SQLite primary result codes (sqlite3.h). Qt reports SQLite's extended
    // code as text; its low byte is the primary code.
    static constexpr int SqliteCorrupt = 11;
    static constexpr int SqliteFull = 13;
    static constexpr int SqliteNotADatabase = 26;
    static constexpr int StateSchemaVersion = 3;
    static constexpr qsizetype MaximumBackups = 3;

    // Only SQLite's own verdict on the file's bytes means corruption. A full
    // disk, an I/O or permission error, or a lock says nothing about the data.
    static StoreOpen failure(const QSqlError& error)
    {
        const int code = error.nativeErrorCode().toInt() & 0xff;
        const bool corrupt = code == SqliteCorrupt || code == SqliteNotADatabase;
        return { corrupt ? StoreStatus::Corrupt : StoreStatus::Unavailable, code, error.text() };
    }

    // NORMAL survives app crashes but may drop the last commits on power loss:
    // fine for the disposable cache, not for accounts and settings.
    static QSqlError prepareConnection(QSqlDatabase& database, bool durable)
    {
        QSqlQuery query(database);
        for (const QString& pragma : { QStringLiteral("PRAGMA journal_mode = WAL"),
                 durable ? QStringLiteral("PRAGMA synchronous = FULL") : QStringLiteral("PRAGMA synchronous = NORMAL"),
                 QStringLiteral("PRAGMA temp_store = MEMORY"), QStringLiteral("PRAGMA busy_timeout = 5000") }) {
            if (!query.exec(pragma))
                return query.lastError();
        }
        return {};
    }

    static void secureDatabaseFiles(const QString& path)
    {
        constexpr auto permissions = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
        for (const QString& candidate : { path, path + QStringLiteral("-wal"), path + QStringLiteral("-shm") }) {
            if (QFileInfo::exists(candidate))
                QFile::setPermissions(candidate, permissions);
        }
    }

    static bool ensureConnection(
        QSqlDatabase& database, const QString& connectionName, const QString& path, const QString& options = {})
    {
        if (!database.isValid()) {
            if (QSqlDatabase::contains(connectionName))
                database = QSqlDatabase::database(connectionName);
            else
                database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
        }
        database.setConnectOptions(options);
        database.setDatabaseName(path);
        if (!database.open()) {
            qWarning() << "database: failed to open" << path << database.lastError().text();
            return false;
        }
        return true;
    }

    // Read-only, so neither a full disk nor a failed write can pass for
    // damage, and a damaged file is never written or checkpointed before it
    // is set aside with its WAL.
    StoreOpen inspectState(const QString& path) const
    {
        if (!QFileInfo::exists(path))
            return {};
        const QString name = QStringLiteral("spool_native_inspect_") + m_connectionId;
        StoreOpen result;
        {
            QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
            database.setDatabaseName(path);
            if (!database.open()) {
                result = failure(database.lastError());
            } else {
                QSqlQuery query(database);
                if (!query.exec(QStringLiteral("PRAGMA quick_check")) || !query.next()) {
                    result = failure(query.lastError());
                } else if (query.value(0).toString() != QStringLiteral("ok")) {
                    result = { StoreStatus::Corrupt, SqliteCorrupt, query.value(0).toString() };
                } else if (!query.exec(QStringLiteral("PRAGMA user_version")) || !query.next()) {
                    result = failure(query.lastError());
                } else if (const int version = query.value(0).toInt(); version != 0 && version != StateSchemaVersion) {
                    result = { StoreStatus::Unsupported, 0, QStringLiteral("schema version %1").arg(version) };
                }
            }
            database.close();
        }
        QSqlDatabase::removeDatabase(name);
        return result;
    }

    StoreOpen openState(const QString& path)
    {
        if (StoreOpen inspected = inspectState(path); !inspected.ready())
            return inspected;
        if (!ensureConnection(m_database, QStringLiteral("spool_native_state_") + m_connectionId, path))
            return failure(m_database.lastError());
        if (const QSqlError error = prepareConnection(m_database, true); error.isValid())
            return failure(error);
        secureDatabaseFiles(path);
        QSqlQuery query(m_database);
        if (!query.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS kv ("
                                       "key TEXT PRIMARY KEY,"
                                       "value TEXT NOT NULL"
                                       ")"))
            || !query.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS profiles ("
                                          "profile_id TEXT PRIMARY KEY,"
                                          "server_id TEXT NOT NULL,"
                                          "server_name TEXT NOT NULL,"
                                          "server_url TEXT NOT NULL,"
                                          "user_id TEXT NOT NULL,"
                                          "user_name TEXT NOT NULL,"
                                          "avatar_tag TEXT NOT NULL,"
                                          "last_used_at INTEGER NOT NULL,"
                                          "created_at INTEGER NOT NULL,"
                                          "needs_authentication INTEGER NOT NULL"
                                          ")"))
            || !query.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS profiles_usage "
                                          "ON profiles(last_used_at DESC, created_at ASC)"))
            || !query.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS series_track_preferences ("
                                          "account_id TEXT NOT NULL,"
                                          "series_id TEXT NOT NULL,"
                                          "kind TEXT NOT NULL,"
                                          "track_key TEXT NOT NULL,"
                                          "occurrence INTEGER NOT NULL,"
                                          "forced INTEGER NOT NULL,"
                                          "PRIMARY KEY(account_id, series_id, kind)"
                                          ")"))
            || !query.exec(QStringLiteral("PRAGMA user_version = %1").arg(StateSchemaVersion))) {
            qWarning() << "database: durable schema creation failed" << query.lastError().text();
            return failure(query.lastError());
        }
        return {};
    }

    // The state file stays exactly as it is: read it if SQLite can, so the
    // accounts still sign in, but write nothing to it this session. The reader
    // opens while the failed connection still holds the WAL index: closing
    // that last connection first would delete it, and a full disk cannot
    // make a new one.
    bool openStateWithoutWrites(const QString& path, bool unsupported)
    {
        QSqlDatabase reader;
        if (!unsupported && QFileInfo::exists(path)
            && ensureConnection(reader, QStringLiteral("spool_native_state_readonly_") + m_connectionId, path,
                QStringLiteral("QSQLITE_OPEN_READONLY"))) {
            bool readable = false;
            {
                QSqlQuery query(reader);
                readable = query.exec(QStringLiteral("PRAGMA user_version")) && query.next()
                    && query.value(0).toInt() == StateSchemaVersion;
            }
            if (readable) {
                closeDatabase(m_database);
                m_database = reader;
                return true;
            }
            closeDatabase(reader);
        }
        closeForRecovery(m_database);
        return openState(QStringLiteral(":memory:")).ready();
    }

    static QString unsavedStateNotice(const StoreOpen& state, const QString& path)
    {
        if (state.status == StoreStatus::Unsupported)
            return QStringLiteral("Saved data is from a newer version of Spool and was left unchanged. "
                                  "Changes will not be saved until Spool is updated.");
        if (state.code == SqliteFull || StorageSpace::isLow(path))
            return QStringLiteral("Storage is full. Spool could not save; free space and restart.");
        return QStringLiteral("Spool could not open its saved data and will not save changes. Restart to try again.");
    }

    // Rows that show the database once held a sign-in, or -1 if unreadable.
    int accountRows(const QString& schema)
    {
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral("SELECT (SELECT COUNT(*) FROM %1.kv WHERE key = ?) "
                                     "+ (SELECT COUNT(*) FROM %1.profiles)")
                .arg(schema));
        query.addBindValue(QString(ProviderAccountsKey));
        return query.exec() && query.next() ? query.value(0).toInt() : -1;
    }

    // Until 0.11 a full disk or an I/O error was taken for corruption: the
    // healthy database was set aside and the user met the setup screen. A
    // state database that never held an account, next to a newest backup set
    // that is sound and did, is that trace, so its rows are copied back.
    void restoreFromBackup(const QString& path)
    {
        const QStringList backups = backupSets(path);
        if (backups.isEmpty() || !QFileInfo::exists(backups.front()) || accountRows(QStringLiteral("main")) != 0)
            return;
        const QString& backup = backups.front();
        if (const StoreOpen inspected = inspectState(backup); !inspected.ready()) {
            qWarning() << "database: newest state backup is not restorable" << backup << inspected.error;
            return;
        }
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral("ATTACH DATABASE ? AS backup"));
        query.addBindValue(backup);
        if (!query.exec()) {
            qWarning() << "database: could not attach state backup" << backup << query.lastError().text();
            return;
        }
        bool restored = false;
        if (accountRows(QStringLiteral("backup")) > 0 && m_database.transaction()) {
            restored = query.exec(QStringLiteral("INSERT OR REPLACE INTO main.kv SELECT * FROM backup.kv"))
                && query.exec(QStringLiteral("INSERT OR REPLACE INTO main.profiles SELECT * FROM backup.profiles"))
                && query.exec(QStringLiteral("INSERT OR REPLACE INTO main.series_track_preferences "
                                             "SELECT * FROM backup.series_track_preferences"))
                && m_database.commit();
            if (!restored) {
                qWarning() << "database: could not restore state backup" << backup << query.lastError().text();
                m_database.rollback();
            }
        }
        query.exec(QStringLiteral("DETACH DATABASE backup"));
        if (!restored)
            return;
        qInfo() << "database: restored durable state from" << backup;
        addNotice(QStringLiteral("Spool restored your accounts from a backup it kept after an earlier storage error."));
    }

    StoreOpen openCache(const QString& path)
    {
        if (!ensureConnection(m_cacheDatabase, QStringLiteral("spool_native_cache_") + m_connectionId, path))
            return failure(m_cacheDatabase.lastError());
        if (const QSqlError error = prepareConnection(m_cacheDatabase, false); error.isValid())
            return failure(error);
        secureDatabaseFiles(path);
        QSqlQuery query(m_cacheDatabase);
        if (!query.exec(QStringLiteral("PRAGMA user_version")) || !query.next())
            return failure(query.lastError());
        const int existingVersion = query.value(0).toInt();
        // A newer build's cache is disposable: it is rebuilt, not refused.
        if (existingVersion > 3)
            return { StoreStatus::Unsupported, 0, QStringLiteral("cache schema version %1").arg(existingVersion) };
        // Discard the old series selections from the cache; their account and
        // track identities cannot be recovered. Durable settings live separately.
        if (existingVersion > 0 && existingVersion < 3) {
            if (!m_cacheDatabase.transaction())
                return failure(m_cacheDatabase.lastError());
            if (!query.exec(QStringLiteral("DROP TABLE IF EXISTS cache_entries"))
                || !query.exec(QStringLiteral("DROP TABLE IF EXISTS home_payload"))
                || !query.exec(QStringLiteral("PRAGMA user_version = 0")) || !m_cacheDatabase.commit()) {
                const QSqlError error = query.lastError().isValid() ? query.lastError() : m_cacheDatabase.lastError();
                m_cacheDatabase.rollback();
                return failure(error);
            }
        }
        if (!query.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS cache_entries ("
                                       "namespace TEXT NOT NULL,"
                                       "key TEXT NOT NULL,"
                                       "value BLOB NOT NULL,"
                                       "updated_at INTEGER NOT NULL,"
                                       "accessed_at INTEGER NOT NULL,"
                                       "expires_at INTEGER,"
                                       "PRIMARY KEY(namespace, key)"
                                       ")"))
            || !query.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS cache_entries_expiry "
                                          "ON cache_entries(expires_at)"))
            || !query.exec(QStringLiteral("CREATE INDEX IF NOT EXISTS cache_entries_access "
                                          "ON cache_entries(accessed_at)"))
            || !query.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS home_payload ("
                                          "key TEXT PRIMARY KEY,"
                                          "schema_version INTEGER NOT NULL,"
                                          "payload BLOB NOT NULL,"
                                          "saved_at INTEGER NOT NULL"
                                          ")"))
            || !query.exec(QStringLiteral("PRAGMA user_version = 3"))) {
            qWarning() << "database: cache schema creation failed" << query.lastError().text();
            return failure(query.lastError());
        }
        // The access index gives a cheap high-water mark even for a large cache.
        if (!query.exec(QStringLiteral("SELECT accessed_at FROM cache_entries ORDER BY accessed_at DESC LIMIT 1")))
            return failure(query.lastError());
        m_lastAccessTime = query.next() ? query.value(0).toLongLong() : 0;
        if (query.lastError().isValid())
            return failure(query.lastError());
        return {};
    }

    static void closeForRecovery(QSqlDatabase& database)
    {
        if (database.isValid())
            database.close();
    }

    static QString backupPrefix(const QString& path)
    {
        return path + QStringLiteral(".corrupt-");
    }

    // Every diagnostic backup set of path, newest first: each name carries a
    // fixed-width UTC timestamp. A set is the main file plus its -wal and -shm.
    static QStringList backupSets(const QString& path)
    {
        const QFileInfo info(path);
        QStringList sets;
        const QStringList names = info.dir().entryList(
            { QFileInfo(backupPrefix(path)).fileName() + QLatin1Char('*') }, QDir::Files | QDir::Hidden);
        for (QString name : names) {
            if (name.endsWith(QLatin1String("-wal")) || name.endsWith(QLatin1String("-shm")))
                name.chop(4);
            const QString set = info.dir().filePath(name);
            if (!sets.contains(set))
                sets.append(set);
        }
        std::sort(sets.begin(), sets.end(), std::greater<>());
        return sets;
    }

    // A database is its main file, the WAL holding every commit since the
    // last checkpoint, and the WAL index. They move as one set, WAL first, so
    // no step leaves a stale WAL beside a fresh database or drops a commit.
    static bool preserveBrokenDatabase(const QString& path)
    {
        const QString backup
            = backupPrefix(path) + QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd'T'HHmmsszzz'Z'"));
        QStringList moved;
        for (const QString& suffix : { QStringLiteral("-wal"), QStringLiteral("-shm"), QString() }) {
            if (!QFileInfo::exists(path + suffix))
                continue;
            if (!QFile::rename(path + suffix, backup + suffix)) {
                qWarning() << "database: could not set aside" << path + suffix;
                for (const QString& done : std::as_const(moved))
                    QFile::rename(backup + done, path + done);
                return false;
            }
            QFile::setPermissions(backup + suffix, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            moved.append(suffix);
        }

        const QDateTime oldestAllowed = QDateTime::currentDateTimeUtc().addDays(-30);
        const QStringList sets = backupSets(path);
        for (qsizetype index = 0; index < sets.size(); ++index) {
            const QDateTime stamped = QDateTime::fromString(
                QFileInfo(sets.at(index)).fileName().mid(QFileInfo(backupPrefix(path)).fileName().size()),
                QStringLiteral("yyyyMMdd'T'HHmmsszzz'Z'"));
            const bool expired
                = stamped.isValid() && QDateTime(stamped.date(), stamped.time(), QTimeZone::UTC) < oldestAllowed;
            if (index < MaximumBackups && !expired)
                continue;
            for (const QString& suffix : { QString(), QStringLiteral("-wal"), QStringLiteral("-shm") })
                QFile::remove(sets.at(index) + suffix);
        }
        return true;
    }

    bool recoverState(const QString& path)
    {
        closeForRecovery(m_database);
        if (preserveBrokenDatabase(path) && openState(path).ready())
            return true;
        closeForRecovery(m_database);
        return openState(QStringLiteral(":memory:")).ready();
    }

    bool recoverCache(const QString& path)
    {
        m_accessTimer.stop();
        m_pendingAccesses.clear();
        closeForRecovery(m_cacheDatabase);
        if (preserveBrokenDatabase(path) && openCache(path).ready())
            return true;
        closeForRecovery(m_cacheDatabase);
        return openCache(QStringLiteral(":memory:")).ready();
    }

    bool initializeTransient()
    {
        m_recoveryNotice = QStringLiteral(
            "Local storage is unavailable. Account data and cache changes will last only until the app closes.");
        return openState(QStringLiteral(":memory:")).ready() && openCache(QStringLiteral(":memory:")).ready();
    }

    // The first notice is the one that matters most; later ones are logged.
    void addNotice(const QString& notice)
    {
        if (m_recoveryNotice.isEmpty())
            m_recoveryNotice = notice;
    }

    // Millisecond wall time can tie (or move backwards). Keep each touch strictly
    // ordered, including writes, so batching never changes the eviction order.
    qint64 nextAccessTime()
    {
        m_lastAccessTime = std::max(QDateTime::currentMSecsSinceEpoch(), m_lastAccessTime + 1);
        return m_lastAccessTime;
    }

    void cacheError(const QSqlError& error)
    {
        qWarning() << "database: cache query failed" << error.text();
        if (failure(error).status != StoreStatus::Corrupt)
            return;
        const QString path = m_cacheDatabase.databaseName();
        if (!recoverCache(path))
            qWarning() << "database: cache rebuild failed";
    }

    bool runCacheQuery(QSqlQuery& query, const QString& sql, const QVariantList& arguments = {})
    {
        bool ok = query.prepare(sql);
        if (ok) {
            for (const QVariant& argument : arguments)
                query.addBindValue(argument);
            ok = query.exec();
        }
        if (!ok) {
            const QSqlError error = query.lastError();
            query = QSqlQuery(); // Finalize before closing/rebuilding its connection.
            cacheError(error);
        }
        return ok;
    }

    bool nextCacheRow(QSqlQuery& query)
    {
        if (query.next())
            return true;
        if (query.lastError().isValid()) {
            const QSqlError error = query.lastError();
            query = QSqlQuery();
            cacheError(error);
        }
        return false;
    }

    bool flushCacheAccesses()
    {
        m_accessTimer.stop();
        if (m_pendingAccesses.isEmpty())
            return true;
        if (!m_cacheDatabase.transaction()) {
            cacheError(m_cacheDatabase.lastError());
            return false;
        }
        QSqlQuery query(m_cacheDatabase);
        bool ok = query.prepare(QStringLiteral("UPDATE cache_entries SET accessed_at = ? "
                                               "WHERE namespace = ? AND key = ?"));
        for (auto it = m_pendingAccesses.cbegin(); ok && it != m_pendingAccesses.cend(); ++it) {
            query.bindValue(0, it.value());
            query.bindValue(1, it.key().first);
            query.bindValue(2, it.key().second);
            ok = query.exec();
        }
        QSqlError error = query.lastError();
        query = QSqlQuery();
        if (ok) {
            ok = m_cacheDatabase.commit();
            error = m_cacheDatabase.lastError();
        }
        if (!ok) {
            m_cacheDatabase.rollback();
            cacheError(error);
            return false;
        }
        m_pendingAccesses.clear();
        return true;
    }

public:
    QJsonObject homePayload(const QString& key, int schemaVersion)
    {
        QSqlQuery query(m_cacheDatabase);
        if (!runCacheQuery(query,
                QStringLiteral("SELECT payload FROM home_payload "
                               "WHERE key = ? AND schema_version = ?"),
                { key, schemaVersion })
            || !nextCacheRow(query))
            return {};
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(query.value(0).toByteArray(), &error);
        if (error.error == QJsonParseError::NoError && document.isObject())
            return document.object();
        query = QSqlQuery();
        QSqlQuery remove(m_cacheDatabase);
        runCacheQuery(remove, QStringLiteral("DELETE FROM home_payload WHERE key = ?"), { key });
        return {};
    }

    void setHomePayload(const QString& key, int schemaVersion, const QJsonObject& payload)
    {
        const QByteArray encoded = QJsonDocument(payload).toJson(QJsonDocument::Compact);
        if (encoded.isEmpty() || key.isEmpty() || m_space.low())
            return;
        QSqlQuery query(m_cacheDatabase);
        runCacheQuery(query,
            QStringLiteral("INSERT INTO home_payload(key, schema_version, payload, saved_at) "
                           "VALUES(?, ?, ?, ?) "
                           "ON CONFLICT(key) DO UPDATE SET "
                           "schema_version = excluded.schema_version, "
                           "payload = excluded.payload, saved_at = excluded.saved_at"),
            { key, schemaVersion, encoded, QDateTime::currentMSecsSinceEpoch() });
    }

    int schemaVersion()
    {
        QSqlQuery query(m_cacheDatabase);
        if (!runCacheQuery(query, QStringLiteral("PRAGMA user_version")) || !nextCacheRow(query))
            return 0;
        return query.value(0).toInt();
    }

    QByteArray cacheValue(const QString& nameSpace, const QString& key, qint64 maxAgeMs)
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        QSqlQuery query(m_cacheDatabase);
        if (!runCacheQuery(query,
                QStringLiteral("SELECT value, updated_at, expires_at FROM cache_entries "
                               "WHERE namespace = ? AND key = ?"),
                { nameSpace, key })
            || !nextCacheRow(query))
            return {};

        const qint64 updatedAt = query.value(1).toLongLong();
        const qint64 expiresAt = query.value(2).toLongLong();
        const bool expired = expiresAt > 0 && expiresAt <= now;
        const bool stale = maxAgeMs >= 0 && updatedAt < now - maxAgeMs;
        if (expired || stale) {
            query = QSqlQuery();
            removeCacheValue(nameSpace, key);
            return {};
        }

        m_pendingAccesses.insert({ nameSpace, key }, nextAccessTime());
        if (!m_accessTimer.isActive())
            m_accessTimer.start();
        return query.value(0).toByteArray();
    }

    void setCacheValue(
        const QString& nameSpace, const QString& key, const QByteArray& value, qint64 ttlMs, qint64 requestedAtMs)
    {
        // Cached rows are optional: leave the last free space to durable state.
        if (m_space.low())
            return;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        // The TTL runs from the caller's save request, not from whenever the
        // worker gets to the INSERT, so a busy worker cannot extend it.
        QVariant expiresAt;
        if (ttlMs > 0)
            expiresAt = requestedAtMs + ttlMs;
        QSqlQuery query(m_cacheDatabase);
        if (runCacheQuery(query,
                QStringLiteral("INSERT INTO cache_entries(namespace, key, value, updated_at, "
                               "accessed_at, expires_at) VALUES(?, ?, ?, ?, ?, ?) "
                               "ON CONFLICT(namespace, key) DO UPDATE SET "
                               "value = excluded.value, updated_at = excluded.updated_at, "
                               "accessed_at = excluded.accessed_at, expires_at = excluded.expires_at"),
                { nameSpace, key, value, now, nextAccessTime(), expiresAt }))
            m_pendingAccesses.remove({ nameSpace, key });
    }

    void removeCacheValue(const QString& nameSpace, const QString& key)
    {
        QSqlQuery query(m_cacheDatabase);
        if (runCacheQuery(
                query, QStringLiteral("DELETE FROM cache_entries WHERE namespace = ? AND key = ?"), { nameSpace, key }))
            m_pendingAccesses.remove({ nameSpace, key });
    }

    void invalidateCacheNamespace(const QString& nameSpace)
    {
        QSqlQuery query(m_cacheDatabase);
        if (runCacheQuery(query, QStringLiteral("DELETE FROM cache_entries WHERE namespace = ?"), { nameSpace })) {
            for (auto it = m_pendingAccesses.begin(); it != m_pendingAccesses.end();) {
                if (it.key().first == nameSpace)
                    it = m_pendingAccesses.erase(it);
                else
                    ++it;
            }
        }
    }

    void evictCacheEntries(int maximumEntries)
    {
        // Never choose victims using stale access times, even if a flush fails.
        if (!flushCacheAccesses()) {
            if (!m_pendingAccesses.isEmpty())
                m_accessTimer.start();
            return;
        }
        QSqlQuery expired(m_cacheDatabase);
        if (!runCacheQuery(expired,
                QStringLiteral("DELETE FROM cache_entries WHERE expires_at IS NOT NULL "
                               "AND expires_at <= ?"),
                { QDateTime::currentMSecsSinceEpoch() }))
            return;

        QSqlQuery countQuery(m_cacheDatabase);
        if (!runCacheQuery(countQuery, QStringLiteral("SELECT COUNT(*) FROM cache_entries"))
            || !nextCacheRow(countQuery))
            return;
        const int removeCount = countQuery.value(0).toInt() - std::max(0, maximumEntries);
        countQuery = QSqlQuery();
        if (removeCount <= 0)
            return;

        QSqlQuery victims(m_cacheDatabase);
        if (!runCacheQuery(victims,
                QStringLiteral("SELECT namespace, key FROM cache_entries "
                               "ORDER BY accessed_at ASC LIMIT ?"),
                { removeCount }))
            return;
        QVector<QPair<QString, QString>> keys;
        while (nextCacheRow(victims))
            keys.push_back({ victims.value(0).toString(), victims.value(1).toString() });
        victims = QSqlQuery();
        for (const auto& [nameSpace, key] : keys)
            removeCacheValue(nameSpace, key);
    }

    // Sign-ins the native Jellyfin client saved, read once to carry them
    // over to provider accounts.
    QVariantList legacyAccounts()
    {
        QVariantList accounts;
        QSqlQuery query(m_database);
        if (!query.exec(QStringLiteral("SELECT profile_id, server_id, server_name, server_url, user_id, user_name, "
                                       "last_used_at FROM profiles")))
            return accounts;
        while (query.next()) {
            accounts.append(QVariantMap { { QStringLiteral("serverId"), query.value(1) },
                { QStringLiteral("serverName"), query.value(2) }, { QStringLiteral("server"), query.value(3) },
                { QStringLiteral("userId"), query.value(4) }, { QStringLiteral("userName"), query.value(5) },
                { QStringLiteral("lastUsed"), query.value(6) },
                { QStringLiteral("token"), CredentialStore::load(query.value(0).toString()) } });
        }
        return accounts;
    }

    void close()
    {
        flushCacheAccesses();
        closeDatabase(m_cacheDatabase);
        closeDatabase(m_database);
    }

private:
    static void closeDatabase(QSqlDatabase& database)
    {
        if (!database.isValid())
            return;
        const QString connectionName = database.connectionName();
        database.close();
        database = {};
        QSqlDatabase::removeDatabase(connectionName);
    }
    inline static std::atomic<quint64> s_nextConnectionId { 0 };
    const QString m_connectionId = QString::number(s_nextConnectionId.fetch_add(1, std::memory_order_relaxed));
    QSqlDatabase m_database;
    QSqlDatabase m_cacheDatabase;
    QTimer m_accessTimer { this };
    QHash<QPair<QString, QString>, qint64> m_pendingAccesses;
    qint64 m_lastAccessTime = 0;
    QString m_recoveryNotice;
    StorageSpace::LowSpaceProbe m_space;
};

namespace {

    template <typename Callback>
    QCoro::Task<std::invoke_result_t<Callback>> workerTask(DatabaseWorker *worker, Callback callback)
    {
        using Result = std::invoke_result_t<Callback>;
        auto promise = std::make_shared<QPromise<Result>>();
        promise->start();
        QFuture<Result> future = promise->future();
        auto finish = [promise, callback = std::move(callback)]() mutable {
            try {
                promise->addResult(std::invoke(callback));
            } catch (...) {
                promise->setException(std::current_exception());
            }
            promise->finish();
        };
        if (!worker || !QMetaObject::invokeMethod(worker, finish, Qt::QueuedConnection))
            finish();
        co_return co_await qCoro(future).result();
    }

    QString settingFromWorker(DatabaseWorker *worker, const QString& key, const QString& defaultValue)
    {
        const QVariant value = worker->value(key);
        if (!value.isValid() || value.toString().isEmpty())
            return defaultValue;
        return value.toString();
    }

} // namespace

DatabaseManager::DatabaseManager(QObject *parent)
    : QObject(parent)
{
}

DatabaseManager::~DatabaseManager()
{
    shutdown();
}

bool DatabaseManager::initialize(const QString& databasePath)
{
    Diagnostics::Phase phase(QStringLiteral("database"), QStringLiteral("initialize"));
    if (m_worker)
        return true;

    QDir().mkpath(QFileInfo(databasePath).absolutePath());

    m_worker = new DatabaseWorker();
    m_worker->moveToThread(&m_thread);
    m_thread.setObjectName(QStringLiteral("database-worker"));
    m_thread.start();

    auto promise = std::make_shared<QPromise<bool>>();
    promise->start();
    m_initializationFuture = promise->future();
    QPointer<DatabaseManager> manager(this);
    QMetaObject::invokeMethod(m_worker, [manager, worker = m_worker, databasePath, promise]() {
        const bool success = worker->initialize(databasePath);
        const QString recoveryNotice = worker->recoveryNotice();
        promise->addResult(success);
        promise->finish();
        if (success && recoveryNotice.isEmpty())
            return;
        QMetaObject::invokeMethod(
            manager,
            [manager, success, recoveryNotice]() {
                if (!manager)
                    return;
                if (success)
                    emit manager->recoveryNotice(recoveryNotice);
                else
                    emit manager->initializationFailed(QStringLiteral("Could not open the application database"));
            },
            Qt::QueuedConnection);
    });
    return true;
}

QCoro::Task<bool> DatabaseManager::awaitInitialization()
{
    const QFuture<bool> initialization = m_initializationFuture;
    if (!initialization.isValid())
        co_return false;
    const QPointer<DatabaseManager> manager(this);
    const bool initialized = co_await initialization;
    co_return initialized&& manager;
}

void DatabaseManager::shutdown()
{
    Diagnostics::Phase phase(QStringLiteral("shutdown"), QStringLiteral("database_shutdown"));
    if (!m_worker)
        return;

    QMetaObject::invokeMethod(m_worker, [this]() { m_worker->close(); }, Qt::BlockingQueuedConnection);
    m_thread.quit();
    m_thread.wait();
    delete m_worker;
    m_worker = nullptr;
}

QCoro::Task<QVariantList> DatabaseManager::loadLegacyAccountsAsync()
{
    if (!co_await awaitInitialization())
        co_return QVariantList {};
    DatabaseWorker *worker = m_worker;
    co_return co_await workerTask(worker, [worker]() { return worker ? worker->legacyAccounts() : QVariantList {}; });
}

QCoro::Task<QString> DatabaseManager::loadDeviceIdAsync()
{
    if (!co_await awaitInitialization())
        co_return QString();
    DatabaseWorker *worker = m_worker;
    co_return co_await workerTask(worker,
        [worker]() { return worker ? worker->value(QStringLiteral("client/deviceId")).toString() : QString(); });
}

void DatabaseManager::saveDeviceId(const QString& deviceId)
{
    invokeOnWorkerAsync([this, deviceId]() { m_worker->setValue(QStringLiteral("client/deviceId"), deviceId); });
}

QCoro::Task<QJsonObject> DatabaseManager::loadHomePayloadAsync(QString key, int schemaVersion)
{
    if (!co_await awaitInitialization())
        co_return QJsonObject();
    if (key.isEmpty())
        co_return QJsonObject();
    DatabaseWorker *worker = m_worker;
    co_return co_await workerTask(worker,
        [worker, key, schemaVersion]() { return worker ? worker->homePayload(key, schemaVersion) : QJsonObject(); });
}

void DatabaseManager::saveHomePayload(const QString& key, int schemaVersion, const QJsonObject& payload)
{
    if (key.isEmpty() || payload.isEmpty())
        return;
    invokeOnWorkerAsync(
        [this, key, schemaVersion, payload]() { m_worker->setHomePayload(key, schemaVersion, payload); });
}

QCoro::Task<QString> DatabaseManager::loadSettingAsync(QString key, QString defaultValue)
{
    if (!co_await awaitInitialization())
        co_return defaultValue;
    DatabaseWorker *worker = m_worker;
    co_return co_await workerTask(worker,
        [worker, key, defaultValue]() { return worker ? settingFromWorker(worker, key, defaultValue) : defaultValue; });
}

QCoro::Task<QVariantMap> DatabaseManager::loadValuesAsync(QStringList keys)
{
    if (!co_await awaitInitialization())
        co_return QVariantMap();
    DatabaseWorker *worker = m_worker;
    co_return co_await workerTask(worker, [worker, keys]() { return worker ? worker->values(keys) : QVariantMap(); });
}
QCoro::Task<StartupState> DatabaseManager::loadStartupStateAsync(QStringList keys)
{
    if (!m_initializationFuture.isValid())
        co_return StartupState {};

    // Queue directly behind database initialization instead of resuming on
    // the GUI thread first. The snapshot is then read while QML is compiling,
    // and its completed future can resume routing on the first event-loop turn.
    DatabaseWorker *worker = m_worker;
    const QFuture<bool> initialization = m_initializationFuture;
    co_return co_await workerTask(worker, [worker, keys, initialization]() {
        if (!worker || !initialization.result())
            return StartupState {};
        return StartupState { worker->value(QStringLiteral("client/deviceId")).toString(), worker->values(keys) };
    });
}

void DatabaseManager::saveSetting(const QString& key, const QString& value)
{
    invokeOnWorkerAsync([this, key, value]() { m_worker->setValue(key, value); });
}

QCoro::Task<void> DatabaseManager::saveSettings(QVariantMap serializedValues)
{
    if (!co_await awaitInitialization())
        throw std::runtime_error("Settings database is unavailable");
    DatabaseWorker *worker = m_worker;
    co_await workerTask(worker, [worker, values = std::move(serializedValues)] {
        if (!worker)
            throw std::runtime_error("Settings database is closed");
        worker->setValues(values);
        return true;
    });
}

QCoro::Task<SeriesTrackPreferences> DatabaseManager::loadSeriesTrackPreferences(SeriesTrackScope scope)
{
    if (!scope.isValid() || !co_await awaitInitialization())
        co_return {};
    const QPointer<DatabaseWorker> worker(m_worker);
    co_return co_await workerTask(worker,
        [worker, scope]() { return worker ? worker->seriesTrackPreferences(scope) : SeriesTrackPreferences {}; });
}

void DatabaseManager::saveSeriesTrackPreference(
    const SeriesTrackScope& scope, TrackKind kind, const std::optional<SeriesTrackPreference>& preference)
{
    if (!m_worker || !scope.isValid())
        return;
    invokeOnWorkerAsync(
        [this, scope, kind, preference] { m_worker->setSeriesTrackPreference(scope, kind, preference); });
}

void DatabaseManager::clearSeriesTrackPreferences(const QString& accountId)
{
    if (!m_worker || accountId.isEmpty())
        return;
    invokeOnWorkerAsync([this, accountId] { m_worker->clearSeriesTrackPreferences(accountId); });
}

QCoro::Task<int> DatabaseManager::schemaVersionAsync()
{
    if (!co_await awaitInitialization())
        co_return 0;
    DatabaseWorker *worker = m_worker;
    co_return co_await workerTask(worker, [worker]() { return worker ? worker->schemaVersion() : 0; });
}

QCoro::Task<QByteArray> DatabaseManager::loadCacheEntryAsync(QString nameSpace, QString key, qint64 maxAgeMs)
{
    if (!co_await awaitInitialization())
        co_return QByteArray();
    DatabaseWorker *worker = m_worker;
    co_return co_await workerTask(worker, [worker, nameSpace, key, maxAgeMs]() {
        return worker ? worker->cacheValue(nameSpace, key, maxAgeMs) : QByteArray();
    });
}

void DatabaseManager::saveCacheEntry(
    const QString& nameSpace, const QString& key, const QByteArray& value, qint64 ttlMs)
{
    const qint64 requestedAtMs = QDateTime::currentMSecsSinceEpoch();
    invokeOnWorkerAsync([this, nameSpace, key, value, ttlMs, requestedAtMs]() {
        m_worker->setCacheValue(nameSpace, key, value, ttlMs, requestedAtMs);
    });
}

void DatabaseManager::invalidateCacheNamespace(const QString& nameSpace)
{
    invokeOnWorkerAsync([this, nameSpace]() { m_worker->invalidateCacheNamespace(nameSpace); });
}

void DatabaseManager::evictCacheEntries(int maximumEntries)
{
    invokeOnWorkerAsync([this, maximumEntries]() { m_worker->evictCacheEntries(maximumEntries); });
}

} // namespace Spool

#include "DatabaseManager.moc"
