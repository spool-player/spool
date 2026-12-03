#include "DatabaseManager.h"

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
#include <QTimer>
#include <QVariant>
#include <QVector>

#include <algorithm>
#include <atomic>
#include <memory>
#include <stdexcept>

namespace Spool {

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
        if (!openState(statePath)) {
            qWarning() << "database: invalid durable state; preserving and rebuilding" << statePath;
            if (!recoverState(statePath))
                return false;
            m_recoveryNotice = QStringLiteral(
                "Local account data could not be read and was reset. A diagnostic backup was preserved.");
        }
        qInfo() << "startup: durable database ready in" << timer.elapsed() << "ms";
        if (!openCache(cachePath)) {
            qWarning() << "database: invalid cache; preserving and rebuilding" << cachePath;
            if (!recoverCache(cachePath))
                return false;
            if (m_recoveryNotice.isEmpty())
                m_recoveryNotice = QStringLiteral("The local cache was damaged and has been rebuilt.");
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
    static bool quickCheck(QSqlDatabase& database)
    {
        QSqlQuery query(database);
        return query.exec(QStringLiteral("PRAGMA quick_check")) && query.next()
            && query.value(0).toString() == QStringLiteral("ok");
    }

    // NORMAL survives app crashes but may drop the last commits on power loss:
    // fine for the disposable cache, not for accounts and settings.
    static bool prepareConnection(QSqlDatabase& database, bool durable)
    {
        QSqlQuery query(database);
        return query.exec(QStringLiteral("PRAGMA journal_mode = WAL"))
            && query.exec(
                durable ? QStringLiteral("PRAGMA synchronous = FULL") : QStringLiteral("PRAGMA synchronous = NORMAL"))
            && query.exec(QStringLiteral("PRAGMA temp_store = MEMORY"))
            && query.exec(QStringLiteral("PRAGMA busy_timeout = 5000"));
    }

    static void secureDatabaseFiles(const QString& path)
    {
        constexpr auto permissions = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
        for (const QString& candidate : { path, path + QStringLiteral("-wal"), path + QStringLiteral("-shm") }) {
            if (QFileInfo::exists(candidate))
                QFile::setPermissions(candidate, permissions);
        }
    }

    static bool ensureConnection(QSqlDatabase& database, const QString& connectionName, const QString& path)
    {
        if (!database.isValid()) {
            if (QSqlDatabase::contains(connectionName))
                database = QSqlDatabase::database(connectionName);
            else
                database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
        }
        database.setDatabaseName(path);
        if (!database.open()) {
            qWarning() << "database: failed to open" << path << database.lastError().text();
            return false;
        }
        return true;
    }

    bool openState(const QString& path)
    {
        if (!ensureConnection(m_database, QStringLiteral("spool_native_state_") + m_connectionId, path)
            || !quickCheck(m_database) || !prepareConnection(m_database, true))
            return false;
        secureDatabaseFiles(path);
        QSqlQuery query(m_database);
        if (!query.exec(QStringLiteral("PRAGMA user_version")) || !query.next())
            return false;
        const int existingVersion = query.value(0).toInt();
        if (existingVersion != 0 && existingVersion != 3)
            return false;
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
            || !query.exec(QStringLiteral("PRAGMA user_version = 3"))) {
            qWarning() << "database: durable schema creation failed" << query.lastError().text();
            return false;
        }
        return true;
    }

    bool openCache(const QString& path)
    {
        if (!ensureConnection(m_cacheDatabase, QStringLiteral("spool_native_cache_") + m_connectionId, path)
            || !prepareConnection(m_cacheDatabase, false))
            return false;
        secureDatabaseFiles(path);
        QSqlQuery query(m_cacheDatabase);
        if (!query.exec(QStringLiteral("PRAGMA user_version")) || !query.next())
            return false;
        const int existingVersion = query.value(0).toInt();
        if (existingVersion > 3)
            return false;
        // Discard the old series selections from the cache; their account and
        // track identities cannot be recovered. Durable settings live separately.
        if (existingVersion > 0 && existingVersion < 3) {
            if (!m_cacheDatabase.transaction())
                return false;
            if (!query.exec(QStringLiteral("DROP TABLE IF EXISTS cache_entries"))
                || !query.exec(QStringLiteral("DROP TABLE IF EXISTS home_payload"))
                || !query.exec(QStringLiteral("PRAGMA user_version = 0")) || !m_cacheDatabase.commit()) {
                m_cacheDatabase.rollback();
                return false;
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
            return false;
        }
        // The access index gives a cheap high-water mark even for a large cache.
        if (!query.exec(QStringLiteral("SELECT accessed_at FROM cache_entries ORDER BY accessed_at DESC LIMIT 1")))
            return false;
        m_lastAccessTime = query.next() ? query.value(0).toLongLong() : 0;
        return !query.lastError().isValid();
    }

    static void closeForRecovery(QSqlDatabase& database)
    {
        if (database.isValid())
            database.close();
    }

    static bool preserveBrokenDatabase(const QString& path)
    {
        QFile::remove(path + QStringLiteral("-wal"));
        QFile::remove(path + QStringLiteral("-shm"));
        if (!QFileInfo::exists(path))
            return true;
        const QString backup = path + QStringLiteral(".corrupt-")
            + QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd'T'HHmmsszzz'Z'"));
        if (!QFile::rename(path, backup))
            return false;
        QFile::setPermissions(backup, QFileDevice::ReadOwner | QFileDevice::WriteOwner);

        const QFileInfo fileInfo(path);
        QDir directory = fileInfo.dir();
        const QFileInfoList backups
            = directory.entryInfoList({ fileInfo.fileName() + QStringLiteral(".corrupt-*") }, QDir::Files, QDir::Time);
        constexpr qsizetype maximumBackups = 3;
        const QDateTime oldestAllowed = QDateTime::currentDateTimeUtc().addDays(-30);
        for (qsizetype index = 0; index < backups.size(); ++index) {
            if (index >= maximumBackups || backups.at(index).lastModified() < oldestAllowed)
                QFile::remove(backups.at(index).absoluteFilePath());
        }
        return true;
    }

    bool recoverState(const QString& path)
    {
        closeForRecovery(m_database);
        if (preserveBrokenDatabase(path) && openState(path))
            return true;
        closeForRecovery(m_database);
        return openState(QStringLiteral(":memory:"));
    }

    bool recoverCache(const QString& path)
    {
        m_accessTimer.stop();
        m_pendingAccesses.clear();
        closeForRecovery(m_cacheDatabase);
        if (preserveBrokenDatabase(path) && openCache(path))
            return true;
        closeForRecovery(m_cacheDatabase);
        return openCache(QStringLiteral(":memory:"));
    }

    bool initializeTransient()
    {
        m_recoveryNotice = QStringLiteral(
            "Local storage is unavailable. Account data and cache changes will last only until the app closes.");
        return openState(QStringLiteral(":memory:")) && openCache(QStringLiteral(":memory:"));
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
        // Qt exposes SQLite's extended error codes; their low byte is the
        // primary code (SQLITE_CORRUPT / SQLITE_NOTADB).
        const int code = error.nativeErrorCode().toInt() & 0xff;
        if (code != 11 && code != 26)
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
        if (encoded.isEmpty() || key.isEmpty())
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
