#include "DatabaseManager.h"
#include "StateCopy.h"

#include "../common/NetworkDrive.h"
#include "../common/StateFile.h"
#include "../common/StorageSpace.h"
#include "../diagnostics/Diagnostics.h"
#include "../platform/CredentialStore.h"
#include <QCoroFuture>

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QPointer>
#include <QPromise>
#include <QRegularExpression>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QTimer>
#include <QUrl>
#include <QVariant>

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace Spool {

namespace {

    enum class StoreStatus {
        Ready,
        Corrupt, // SQLite found the bytes damaged: set aside and rebuild.
        Outdated, // An older build's schema, which nothing migrates: set aside and rebuild.
        Unavailable, // Full disk, I/O error, permissions, locks: the file is fine.
        Unsupported, // A newer build's schema: left for that build.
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

    // Written with every save that holds an account, in its transaction, so
    // a later launch can tell a user who signed out of everything from a
    // database that never had a sign-in.
    constexpr QLatin1StringView AccountSavedKey("state/accountSaved");

    // A database is its main file, the WAL holding every commit since the
    // last checkpoint, and the WAL index. A set moves in this order, WAL first,
    // so no step leaves a stale WAL beside a fresh database.
    constexpr std::array<QLatin1StringView, 3> SetSuffixes { QLatin1StringView("-wal"), QLatin1StringView("-shm"),
        QLatin1StringView("") };

    QJsonArray accountRows(const QString& accountsJson)
    {
        return QJsonDocument::fromJson(accountsJson.toUtf8()).object().value(QStringLiteral("accounts")).toArray();
    }

    const QString RemovedPrefix = QStringLiteral("providers/removed/1/");
    const QString BackupPattern = QString(ProviderAccountsKey) + QStringLiteral("/invalid/*");

    // A truncated list can still name viewers. Only the IDs protect sync
    // data. Never authenticate anyone from the contents of a damaged copy.
    const QRegularExpression BackupId(QStringLiteral("\"id\"\\s*:\\s*\"([^\"]+)\""));

    QJsonArray backupRows(const QString& backup)
    {
        // Complete rows retain their metadata. A truncated row can still
        // identify a returning viewer if it got as far as "module".
        static const QRegularExpression moduleField(QStringLiteral("\"module\"\\s*:\\s*\"[^\"]+\""));
        QJsonArray rows;
        auto fields = BackupId.globalMatch(backup);
        while (fields.hasNext()) {
            const auto match = fields.next();
            const auto id = match.captured(1);
            const auto first = backup.lastIndexOf('{', match.capturedStart());
            const auto last = backup.indexOf('}', match.capturedEnd());
            QJsonObject row;
            if (first >= 0 && last >= 0)
                row = QJsonDocument::fromJson(backup.mid(first, last - first + 1).toUtf8()).object();
            if (row.value(QStringLiteral("id")).toString() != id) {
                row = { { QStringLiteral("id"), id } };
                const auto module = moduleField.match(backup, match.capturedEnd());
                if (module.hasMatch()) {
                    const auto start = match.capturedStart();
                    const auto prefix = backup.mid(start, module.capturedEnd() - start);
                    const auto fields = QJsonDocument::fromJson('{' + prefix.toUtf8() + '}').object();
                    for (const auto name : { QLatin1String("module"), QLatin1String("key") })
                        if (fields.value(name).isString())
                            row.insert(name, fields.value(name));
                }
            }
            rows.append(row);
        }
        return rows;
    }

    void collectBackupOrigins(BackupAccountOrigins& accounts, const QJsonObject& row)
    {
        auto& viewer = accounts[row.value(QStringLiteral("id")).toString()];
        viewer.identities.insert(
            { row.value(QStringLiteral("module")).toString(), row.value(QStringLiteral("key")).toString() });
        for (const auto& origin : row.value(QStringLiteral("origins")).toArray())
            viewer.origins.append(QUrl(origin.toString()));
    }

    bool holdsAccounts(const QString& accountsJson)
    {
        return !accountRows(accountsJson).isEmpty();
    }

} // namespace

class DatabaseWorker final : public QObject {
    Q_OBJECT

public:
    bool initialize(
        const QString& cachePath, std::shared_ptr<StateCopyStore> store, bool (*networkDrive)(const QString&))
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
        m_copy.store = store;
        const QFileInfo cacheInfo(cachePath);
        if (store)
            m_copy.historyPath = cacheInfo.dir().filePath(QStringLiteral("watch-history.json"));
        const QString statePath = cacheInfo.dir().filePath(QStringLiteral("state.sqlite"));
        if (!QDir().mkpath(cacheInfo.absolutePath())) {
            qWarning() << "database: failed to create data directory for" << cachePath;
            return initializeTransient(statePath);
        }
        QFile::setPermissions(
            cacheInfo.absolutePath(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

        m_networkDrive = networkDrive(cacheInfo.absolutePath());
        // A set a crash left half moved is finished before its file opens.
        if (!finishInterruptedMoves(statePath)) {
            qWarning() << "database: could not finish an interrupted backup move; not saving this session";
            return initializeTransient(statePath);
        }
        const bool missing = store && !QFileInfo::exists(statePath);
        const StoreOpen state = missing ? restoreCopy(statePath, false) : openState(statePath);
        switch (state.status) {
        case StoreStatus::Ready:
            // Even a healthy database must leave a newer copy alone.
            if (store && !missing) {
                const auto marker = value(QStringLiteral("state/tvCopy")).toString();
                if (!marker.isEmpty() && StateFile::read(m_copy.historyPath, 1).status != StateFile::Status::Ready)
                    m_copy.read(m_recoveryNotice, marker);
                else
                    m_copy.readHeader(m_recoveryNotice);
            }
            // A .corrupt-* set may have been made before the last removal.
            if (!store && restoreFromBackup(statePath))
                addNotice(QStringLiteral(
                    "Spool restored your accounts from a backup it kept after an earlier storage error."));
            break;
        case StoreStatus::Corrupt:
        case StoreStatus::Outdated:
            qWarning() << "database: durable state is"
                       << (state.status == StoreStatus::Corrupt ? "corrupt;" : "outdated;")
                       << "preserving and rebuilding" << statePath << state.error;
            if (!recoverState(statePath, state.status))
                return false;
            break;
        case StoreStatus::Unavailable:
        case StoreStatus::Unsupported:
            // Nothing about the file says it is damaged: leave it exactly as
            // it is, save nothing this session and try again next launch.
            qWarning() << "database: durable state left unchanged; not saving this session" << statePath
                       << "sqlite code" << state.code << state.error;
            setUnsaved(unsavedStateNotice(state, statePath));
            if (!openStateWithoutWrites(statePath, state.status == StoreStatus::Unsupported))
                return false;
            addNotice(m_unsavedReason);
            break;
        }
        if (store && m_database.databaseName() == QStringLiteral(":memory:"))
            return openCache(QStringLiteral(":memory:")).ready();
        if (m_copy.store && m_unsavedReason.isEmpty()) {
            m_copyTimer = new QTimer(this);
            m_copyTimer->setSingleShot(true);
            connect(m_copyTimer, &QTimer::timeout, this, [this] {
                if (!m_copy.playing)
                    saveCopy();
            });
            saveCopy();
        }
        qInfo() << "startup: durable database ready in" << timer.elapsed() << "ms";
        // A cache move that cannot be finished costs the cache, not durable state.
        const StoreOpen cache = finishInterruptedMoves(cachePath)
            ? openCache(cachePath)
            : StoreOpen { StoreStatus::Unavailable, 0, QStringLiteral("interrupted backup move") };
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
        m_initialized = true;
        return true;
    }

    QString recoveryNotice() const
    {
        return m_recoveryNotice;
    }

    // Why nothing this session changes reaches durable state, or empty when
    // it does. Read from any thread; set on this one and never cleared.
    QString unsavedReason() const
    {
        const QMutexLocker lock(&m_unsavedLock);
        return m_unsavedReason;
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

    // Holds every key asked for, null when it was never saved. Empty when the
    // read failed, so nobody takes that for "nothing was saved".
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
            return {};
        }
        while (query.next())
            result.insert(query.value(0).toString(), query.value(1));
        if (query.lastError().isValid()) {
            qWarning() << "database: batch value load stopped" << query.lastError().text();
            return {};
        }
        return result;
    }

    std::optional<AccountRemoval> pendingRemovals()
    {
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral("SELECT key, value FROM kv WHERE key GLOB ? OR key GLOB ?"));
        query.addBindValue(BackupPattern);
        query.addBindValue(RemovedPrefix + QLatin1Char('*'));
        if (!query.exec())
            return std::nullopt;
        AccountRemoval result;
        while (query.next()) {
            const auto key = query.value(0).toString();
            if (key.startsWith(RemovedPrefix))
                result.ids.append(key.mid(RemovedPrefix.size()));
            else
                for (const auto& row : backupRows(query.value(1).toString()))
                    collectBackupOrigins(result.backedUp, row.toObject());
        }
        if (query.lastError().isValid())
            return std::nullopt;
        return result;
    }

    // Whether the value reached durable state.
    bool setValue(const QString& key, const QVariant& value)
    {
        return writeValues({ { key, value } });
    }

    bool updateValue(const QString& key, const SettingChange& change, AccountRemoval *removal = nullptr)
    {
        return writeValues({}, { { key, change } }, removal);
    }

    void setValues(const QVariantMap& values, const SettingChanges& changes)
    {
        if (values.isEmpty() && changes.isEmpty())
            return;
        if (!m_unsavedReason.isEmpty())
            throw std::runtime_error(m_unsavedReason.toStdString());
        if (!writeValues(values, changes))
            throw std::runtime_error(
                m_unsavedReason.isEmpty() ? "Could not persist settings transaction" : m_unsavedReason.toStdString());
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
                const QString key = query.value(1).toString();
                track = SeriesTrackPreference { key.section(u'\n', 0, 0), query.value(2).toInt(),
                    query.value(3).toBool(), key.section(u'\n', 2), key.section(u'\n', 1, 1).toInt() };
            }
        }
        return result;
    }

    void setSeriesTrackPreference(
        const SeriesTrackScope& scope, TrackKind kind, const std::optional<SeriesTrackPreference>& preference)
    {
        if (!m_unsavedReason.isEmpty())
            return;
        QSqlQuery query(m_database);
        const QString kindName = kind == TrackKind::Audio ? QStringLiteral("audio") : QStringLiteral("subtitle");
        if (!preference) {
            query.prepare(QStringLiteral("DELETE FROM series_track_preferences "
                                         "WHERE account_id = ? AND series_id = ? AND kind = ?"));
            query.addBindValue(scope.accountId);
            query.addBindValue(scope.seriesId);
            query.addBindValue(kindName);
            if (!query.exec()) {
                qWarning() << "database: could not delete series track preference" << query.lastError().text();
                stopSavingAfter(query.lastError());
            } else if (m_copyTimer)
                saveCopy();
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
        // The opaque key includes the role and title. Language codes and
        // normalized title keys are single lines.
        query.addBindValue(preference->key + u'\n' + QString::number(preference->roles) + u'\n' + preference->title);
        query.addBindValue(preference->occurrence);
        query.addBindValue(preference->forced);
        if (!query.exec()) {
            qWarning() << "database: could not save series track preference" << query.lastError().text();
            stopSavingAfter(query.lastError());
        } else if (m_copyTimer)
            saveCopy();
    }

    void finishAccountRemoval(const QString& id, bool removed, bool done)
    {
        if (!m_unsavedReason.isEmpty())
            return;
        QSqlQuery query(m_database);
        if (removed) {
            // This window or another may have saved after the removal transaction.
            const auto forget = [&id](const QString& saved) {
                auto rows = QJsonDocument::fromJson(saved.toUtf8()).object();
                return rows.take(id).isUndefined()
                    ? saved
                    : QString::fromUtf8(QJsonDocument(rows).toJson(QJsonDocument::Compact));
            };
            if (!updateValue(PlayOutboxKey, forget) || !updateValue(ServerOverridesKey, forget))
                return;
            query.prepare(QStringLiteral("DELETE FROM series_track_preferences WHERE account_id = ?"));
            query.addBindValue(id);
            if (!query.exec())
                return stopSavingAfter(query.lastError());
        }
        query.prepare(QStringLiteral("DELETE FROM kv WHERE key = ?"));
        query.bindValue(0, QStringLiteral("settingsSync/state/") + id);
        if (removed && !query.exec())
            return stopSavingAfter(query.lastError());
        query.bindValue(0, RemovedPrefix + id);
        if (done && !query.exec())
            stopSavingAfter(query.lastError());
        else if (done && m_copyTimer)
            saveCopy();
    }

    void playing(bool active)
    {
        m_copy.playing = active;
        if (!active && m_copyTimer && m_copyDirty)
            saveCopy();
    }

    void flushCopy()
    {
        if (m_copyDirty)
            saveCopy();
    }

signals:
    // A durable write failed mid-session, so nothing more is saved; reason
    // says why, for the user.
    void savingStopped(QString reason);

private:
    friend class DatabaseManager;

    // SQLite primary result codes (sqlite3.h). Qt reports SQLite's extended
    // code as text; its low byte is the primary code.
    static constexpr int SqlitePermission = 3;
    static constexpr int SqliteBusy = 5;
    static constexpr int SqliteLocked = 6;
    static constexpr int SqliteNoMemory = 7;
    static constexpr int SqliteReadOnly = 8;
    static constexpr int SqliteReadOnlyRollback = 776;
    static constexpr int SqliteIoError = 10;
    static constexpr int SqliteCorrupt = 11;
    static constexpr int SqliteFull = 13;
    static constexpr int SqliteCantOpen = 14;
    static constexpr int SqliteProtocol = 15;
    static constexpr int SqliteNoLargeFiles = 22;
    static constexpr int SqliteNotADatabase = 26;
    static constexpr int StateSchemaVersion = 3;
    static constexpr qsizetype MaximumBackups = 3;
    static constexpr QLatin1StringView StampFormat { "yyyyMMdd'T'HHmmsszzz'Z'" };

    // Only SQLite's own verdict on the file's bytes means corruption. A full
    // disk, an I/O or permission error, or a lock says nothing about the data.
    static StoreOpen failure(const QSqlError& error)
    {
        const int code = error.nativeErrorCode().toInt() & 0xff;
        const bool corrupt = code == SqliteCorrupt || code == SqliteNotADatabase;
        return { corrupt ? StoreStatus::Corrupt : StoreStatus::Unavailable, code, error.text() };
    }

    static QString advice(int sqliteCode)
    {
#if defined(SPOOL_WEBOS)
        return DatabaseManager::unsavedAdvice(sqliteCode, true);
#else
        return DatabaseManager::unsavedAdvice(sqliteCode, false);
#endif
    }

    // Whether a write failed for a reason outside its statement: the volume,
    // the disk, permissions, locks, memory or damage, which every later write
    // would meet too. A statement SQLite refuses (a constraint) is not one.
    static bool environmental(const QSqlError& error)
    {
        const QString native = error.nativeErrorCode();
        if (native.isEmpty())
            return true;
        switch (native.toInt() & 0xff) {
        case SqlitePermission:
        case SqliteBusy:
        case SqliteLocked:
        case SqliteNoMemory:
        case SqliteReadOnly:
        case SqliteIoError:
        case SqliteCorrupt:
        case SqliteFull:
        case SqliteCantOpen:
        case SqliteProtocol:
        case SqliteNoLargeFiles:
        case SqliteNotADatabase:
            return true;
        default:
            return false;
        }
    }

    void setUnsaved(const QString& reason)
    {
        const QMutexLocker lock(&m_unsavedLock);
        m_unsavedReason = reason;
    }

    // A durable write SQLite could not make mid-session (the volume filled,
    // an I/O error, a lock) stops every later one, just as one at startup
    // does: a change saved in part would leave the account list and the
    // credential store out of step. The file keeps what it last committed.
    void stopSavingAfter(const QSqlError& error)
    {
        if (!m_unsavedReason.isEmpty() || !environmental(error))
            return;
        const int code = error.nativeErrorCode().toInt() & 0xff;
        qWarning() << "database: durable write failed; not saving the rest of this session; sqlite code" << code
                   << error.text();
        setUnsaved(code == SqliteFull || StorageSpace::isLow(m_database.databaseName())
                ? QString(StorageSpace::FullNotice)
                : QStringLiteral("Spool could not save its data and will not save changes. ") + advice(code));
        if (m_initialized)
            emit savingStopped(m_unsavedReason);
        else
            addNotice(m_unsavedReason);
    }

    // Runs a transaction statement. QSqlDatabase::commit() reports no SQLite
    // code, and a full disk in WAL mode first shows at COMMIT.
    static QSqlError runStatement(const QSqlDatabase& database, const QString& sql)
    {
        QSqlQuery query(database);
        return query.exec(sql) ? QSqlError() : query.lastError();
    }

    // Run on the database thread, after earlier sync writes and before
    // publishing the removal. A failure must roll back the account list too.
    QSqlError retireAccounts(QVariantMap& values, AccountRemoval& removal)
    {
        auto& live = removal.live;
        for (const auto& row : accountRows(values.value(QString(ProviderAccountsKey)).toString()))
            live.insert(row.toObject().value(QStringLiteral("id")).toString());

        QSqlQuery query(m_database);
        query.prepare(QStringLiteral("SELECT key, value FROM kv WHERE key GLOB ? "
                                     "OR key IN ('settingsSync/overrides', 'settingsSync/audioFilterRecovery', ?, ?)"));
        query.addBindValue(BackupPattern);
        query.addBindValue(QString(PlayOutboxKey));
        query.addBindValue(QString(ServerOverridesKey));
        if (!query.exec())
            return query.lastError();
        // A sign-in after damage gets a fresh local ID. Find all old IDs
        // before scrubbing any copy or control, independent of SQLite row order.
        QMap<QString, QJsonArray> backups;
        QMap<QString, QString> controls;
        while (query.next()) {
            const auto key = query.value(0).toString();
            const auto stored = query.value(1).toString();
            if (!key.startsWith(ProviderAccountsKey)) {
                controls.insert(key, stored);
                continue;
            }
            const auto rows = backupRows(stored);
            backups.insert(key, rows);
            for (const auto& value : rows) {
                const auto row = value.toObject();
                const auto id = row.value(QStringLiteral("id")).toString();
                const auto identity = std::pair { row.value(QStringLiteral("module")).toString(),
                    row.value(QStringLiteral("key")).toString() };
                if ((live.isEmpty() || removal.identities.contains(identity)) && !live.contains(id)
                    && !removal.ids.contains(id))
                    removal.ids.append(id);
            }
        }
        if (query.lastError().isValid())
            return query.lastError();
        if (live.isEmpty()) {
            query.prepare(QStringLiteral("DELETE FROM kv WHERE key GLOB ?"));
            query.addBindValue(BackupPattern);
            if (!query.exec())
                return query.lastError();
        } else {
            for (auto it = backups.cbegin(); it != backups.cend(); ++it) {
                QJsonArray kept;
                for (const auto& row : it.value()) {
                    const auto id = row.toObject().value(QStringLiteral("id")).toString();
                    if (removal.ids.contains(id))
                        continue;
                    kept.append(row);
                    collectBackupOrigins(removal.backedUp, row.toObject());
                }
                values.insert(it.key(),
                    QString::fromUtf8(QJsonDocument(QJsonObject { { QStringLiteral("accounts"), kept } })
                            .toJson(QJsonDocument::Compact)));
            }
        }
        for (auto it = controls.cbegin(); it != controls.cend(); ++it) {
            const auto document = QJsonDocument::fromJson(it.value().toUtf8());
            auto rows = document.object();
            for (const auto& id : removal.ids)
                rows.remove(id);
            // A damaged row naming a removed viewer cannot be salvaged.
            // Unrelated unreadable data must still be left alone.
            if (rows.size() != document.object().size()
                || (!document.isObject()
                    && std::ranges::any_of(removal.ids, [&](const auto& id) { return it.value().contains(id); })))
                values.insert(it.key(), QString::fromUtf8(QJsonDocument(rows).toJson(QJsonDocument::Compact)));
        }
        query.prepare(QStringLiteral("DELETE FROM kv WHERE key = ?"));
        for (const auto& id : removal.ids) {
            // One marker per ID so another window cannot overwrite a pending removal.
            values.insert(RemovedPrefix + id, QStringLiteral("1"));
            query.bindValue(0, QStringLiteral("settingsSync/state/") + id);
            if (!query.exec())
                return query.lastError();
        }
        return {};
    }

    void saveCopy(StateCopy::Save mode = StateCopy::Save::All)
    {
        m_copyTimer->stop();
        const bool saved = m_copy.save(m_database, mode);
        m_copyDirty = !saved || mode == StateCopy::Save::Immediate;
        if (!saved && !std::exchange(m_copy.warned, true)) {
            const auto warning = QStringLiteral("Spool could not keep a complete copy of your data outside the cache.");
            if (m_initialized)
                emit savingStopped(warning);
            else
                addNotice(warning);
        }
    }

    QSqlError insertValues(const QVariantMap& values)
    {
        QSqlQuery query(m_database);
        if (!query.prepare(QStringLiteral("INSERT INTO kv(key, value) VALUES(?, ?) "
                                          "ON CONFLICT(key) DO UPDATE SET value = excluded.value")))
            return query.lastError();
        for (auto it = values.cbegin(); it != values.cend(); ++it) {
            query.bindValue(0, it.key());
            const QString text = it.value().toString();
            query.bindValue(1, text.isNull() ? QStringLiteral("") : text);
            if (!query.exec())
                return query.lastError();
        }
        return {};
    }

    // Writes values in one transaction, with the account marker when they
    // save a sign-in, so neither lands without the other. The values named in
    // `changes` are made from what is saved. False when they did not reach
    // durable state.
    bool writeValues(QVariantMap values, const SettingChanges& changes = {}, AccountRemoval *removal = nullptr)
    {
        if (!m_unsavedReason.isEmpty())
            return false;
        // Reserve the writer before reading what is saved: nothing can then
        // change it before the commit, and SQLite cannot wait for a competing
        // writer when upgrading a read transaction.
        QSqlError error = runStatement(m_database, QStringLiteral("BEGIN IMMEDIATE"));
        if (error.isValid()) {
            qWarning() << "database: setting write failed" << error.text();
            stopSavingAfter(error);
            return false;
        }
        bool same = values.isEmpty() && !removal;
        for (auto it = changes.cbegin(); it != changes.cend() && !error.isValid(); ++it) {
            QSqlQuery query(m_database);
            query.prepare(QStringLiteral("SELECT value FROM kv WHERE key = ?"));
            query.addBindValue(it.key());
            const auto saved = query.exec() && query.next() ? query.value(0).toString() : QString();
            error = query.lastError();
            const auto changed = error.isValid() ? QString() : it.value()(saved);
            if (!changed) {
                runStatement(m_database, QStringLiteral("ROLLBACK"));
                return false;
            }
            same &= *changed == saved;
            values.insert(it.key(), *changed);
        }
        if (same && !error.isValid()) {
            runStatement(m_database, QStringLiteral("ROLLBACK"));
            return true;
        }
        if (const auto accounts = values.constFind(QString(ProviderAccountsKey));
            accounts != values.cend() && holdsAccounts(accounts.value().toString()))
            values.insert(QString(AccountSavedKey), QStringLiteral("1"));
        if (!error.isValid() && removal)
            error = retireAccounts(values, *removal);
        if (!error.isValid())
            error = insertValues(values);
        // A completed removal must never be followed by an older queued copy.
        const bool removing = removal && m_copyTimer && !error.isValid();
        if (removing)
            saveCopy(StateCopy::Save::Removal);
        if (!error.isValid())
            error = runStatement(m_database, QStringLiteral("COMMIT"));
        if (!error.isValid()) {
            if (m_copyTimer && !removing) {
                if (values.contains(QString(ProviderAccountsKey)) || values.contains(QString(PlayOutboxKey))
                    || values.contains(QStringLiteral("client/deviceId")))
                    saveCopy(m_copy.playing ? StateCopy::Save::Immediate : StateCopy::Save::All);
                else {
                    m_copyDirty = true;
                    if (!m_copyTimer->isActive())
                        m_copyTimer->start(1000);
                }
            }
            return true;
        }
        runStatement(m_database, QStringLiteral("ROLLBACK"));
        if (removing) {
            runStatement(m_database, QStringLiteral("DELETE FROM kv WHERE key='state/tvCopy'"));
            saveCopy();
        }
        qWarning() << "database: setting write failed" << error.text();
        stopSavingAfter(error);
        return false;
    }

    // NORMAL survives app crashes but may drop the last commits on power loss:
    // fine for the disposable cache, not for accounts and settings.
    QSqlError prepareConnection(QSqlDatabase& database, bool durable)
    {
        QSqlQuery query(database);
        // SQLite checkpoints the WAL under an exclusive lock when changing
        // back to DELETE. A busy writer or a refused mode must leave the
        // database alone and take the usual read-only path.
        if (m_networkDrive && database.databaseName() != QStringLiteral(":memory:")) {
            if (!query.exec(QStringLiteral("PRAGMA journal_mode = DELETE")) || !query.next()
                || query.value(0).toString() != QStringLiteral("delete"))
                return QSqlError(QStringLiteral("Cannot switch journal mode"), query.lastError().text(),
                    QSqlError::StatementError, QString::number(SqliteBusy));
            query.finish();
        } else if (!query.exec(QStringLiteral("PRAGMA journal_mode = WAL"))
            && (query.lastError().nativeErrorCode().toInt() & 0xff) != SqliteBusy) {
            // Another window creating a local file turns WAL on for both.
            return query.lastError();
        }
        for (const QString& pragma :
            { durable ? QStringLiteral("PRAGMA synchronous = FULL") : QStringLiteral("PRAGMA synchronous = NORMAL"),
                QStringLiteral("PRAGMA temp_store = MEMORY"), QStringLiteral("PRAGMA busy_timeout = 5000") }) {
            if (!query.exec(pragma) && (query.lastError().nativeErrorCode().toInt() & 0xff) != SqliteBusy)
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
    // is set aside with its WAL. With account, a sound file that holds no
    // sign-in whose credential is still stored is reported as unreadable:
    // nothing in it is worth restoring.
    StoreOpen inspectState(const QString& path, bool account = false) const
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
                const auto check = [&] { return query.exec(QStringLiteral("PRAGMA quick_check")) && query.next(); };
                bool checked = check();
                if (!checked && query.lastError().nativeErrorCode().toInt() == SqliteReadOnlyRollback) {
                    // SQLite needs write access to roll back an interrupted DELETE journal,
                    // even if the profile has since moved to a local disk.
                    query = QSqlQuery();
                    database.close();
                    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_URI"));
                    database.setDatabaseName(QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded) + "?mode=rw");
                    if (database.open()) {
                        QSqlQuery recover(database);
                        recover.exec(QStringLiteral("PRAGMA user_version"));
                    }
                    database.close();
                    database.setDatabaseName(path);
                    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
                    if (database.open()) {
                        query = QSqlQuery(database);
                        checked = check();
                    }
                }
                if (!checked) {
                    result = failure(database.isOpen() ? query.lastError() : database.lastError());
                } else if (query.value(0).toString() != QStringLiteral("ok")) {
                    result = { StoreStatus::Corrupt, SqliteCorrupt, query.value(0).toString() };
                } else if (!query.exec(QStringLiteral("PRAGMA user_version")) || !query.next()) {
                    result = failure(query.lastError());
                } else if (const int version = query.value(0).toInt(); version > StateSchemaVersion) {
                    result = { StoreStatus::Unsupported, 0, QStringLiteral("schema version %1").arg(version) };
                } else if (version != 0 && version < StateSchemaVersion) {
                    result = { StoreStatus::Outdated, 0, QStringLiteral("schema version %1").arg(version) };
                } else if (account && !holdsStoredSignIn(database)) {
                    result = { StoreStatus::Unavailable, 0, QStringLiteral("no signed-in account") };
                }
                query = QSqlQuery();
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
        // URI names let a backup be attached read-only (restoreFromBackup).
        if (!ensureConnection(m_database, QStringLiteral("spool_native_state_") + m_connectionId, path,
                QStringLiteral("QSQLITE_OPEN_URI")))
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
        // Builds before 0.11 saved accounts without the marker: it is added
        // the first time such a file opens, before a sign-out can empty it.
        if (holdsAccount(m_database, false).value_or(false)) {
            query.prepare(QStringLiteral("INSERT OR IGNORE INTO kv(key, value) VALUES(?, '1')"));
            query.addBindValue(QString(AccountSavedKey));
            if (!query.exec()) {
                qWarning() << "database: could not mark saved accounts" << query.lastError().text();
                return failure(query.lastError());
            }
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
            return QString(StorageSpace::FullNotice);
        return QStringLiteral("Spool could not open its saved data and will not save changes. ") + advice(state.code);
    }

    // Whether database holds a sign-in: a legacy profile or a saved provider
    // account. With history, one it held once counts too. Empty when its
    // settings cannot be read.
    static std::optional<bool> holdsAccount(const QSqlDatabase& database, bool history)
    {
        QSqlQuery query(database);
        if (query.exec(QStringLiteral("SELECT 1 FROM profiles LIMIT 1")) && query.next())
            return true;
        query.prepare(QStringLiteral("SELECT key, value FROM kv WHERE key IN (?, ?)"));
        query.addBindValue(QString(ProviderAccountsKey));
        query.addBindValue(QString(AccountSavedKey));
        if (!query.exec())
            return std::nullopt;
        while (query.next()) {
            if (query.value(0).toString() == AccountSavedKey ? history : holdsAccounts(query.value(1).toString()))
                return true;
        }
        return false;
    }

    // Whether database holds a sign-in, a legacy profile or a provider
    // account, whose credential is still stored. A false reset left the
    // credentials behind, and signing out deletes them: without one, a
    // database holds what the user chose to leave, not a lost sign-in.
    static bool holdsStoredSignIn(const QSqlDatabase& database)
    {
        QStringList ids;
        QSqlQuery query(database);
        if (query.exec(QStringLiteral("SELECT profile_id FROM profiles"))) {
            while (query.next())
                ids.append(query.value(0).toString());
        }
        query.prepare(QStringLiteral("SELECT value FROM kv WHERE key = ?"));
        query.addBindValue(QString(ProviderAccountsKey));
        if (query.exec() && query.next()) {
            for (const QJsonValue& row : accountRows(query.value(0).toString()))
                ids.append(row.toObject().value(QStringLiteral("id")).toString());
        }
        return std::any_of(ids.cbegin(), ids.cend(),
            [](const QString& id) { return !id.isEmpty() && !CredentialStore::load(id).isEmpty(); });
    }

    // The newest backup set SQLite reads as sound that holds a sign-in with
    // a stored credential: the one a self-heal restores, and so the one no
    // pruning may delete.
    QString restorableBackup(const QString& path) const
    {
        for (const QString& set : backupSets(path)) {
            if (QFileInfo::exists(set) && inspectState(set, true).ready())
                return set;
        }
        return {};
    }

    // Until 0.11 a full disk or an I/O error was taken for corruption: the
    // healthy database was set aside and the user met the setup screen. A
    // state database that never held an account, beside a sound backup set
    // that does and whose credential is still stored, is that trace, so the
    // newest such set's accounts come back. Its other rows fill only what
    // the live file lacks: nothing set since is reverted. The set is attached
    // read-only: its WAL is never checkpointed.
    bool restoreFromBackup(const QString& path)
    {
        if (holdsAccount(m_database, true).value_or(true))
            return false;
        const QString backup = restorableBackup(path);
        if (backup.isEmpty())
            return false;
        QUrl source = QUrl::fromLocalFile(backup);
        source.setQuery(QStringLiteral("mode=ro"));
        QSqlQuery query(m_database);
        query.prepare(QStringLiteral("ATTACH DATABASE ? AS backup"));
        query.addBindValue(source.toString(QUrl::FullyEncoded));
        if (!query.exec()) {
            qWarning() << "database: could not attach state backup" << backup << query.lastError().text();
            return false;
        }
        QSqlError error = runStatement(m_database, QStringLiteral("BEGIN"));
        bool restored = !error.isValid();
        if (restored) {
            // The accounts and the device ID their sign-ins were made with
            // replace what the empty state saved; the rest only fills gaps.
            query.prepare(QStringLiteral("INSERT OR REPLACE INTO main.kv SELECT * FROM backup.kv WHERE key IN (?, ?)"));
            query.addBindValue(QString(ProviderAccountsKey));
            query.addBindValue(QStringLiteral("client/deviceId"));
            restored = query.exec();
            if (restored) {
                query.prepare(QStringLiteral("INSERT OR REPLACE INTO main.kv(key, value) VALUES(?, '1')"));
                query.addBindValue(QString(AccountSavedKey));
                restored = query.exec()
                    && query.exec(QStringLiteral("INSERT OR IGNORE INTO main.kv SELECT * FROM backup.kv"))
                    && query.exec(QStringLiteral("INSERT OR IGNORE INTO main.profiles SELECT * FROM backup.profiles"))
                    && query.exec(QStringLiteral("INSERT OR IGNORE INTO main.series_track_preferences "
                                                 "SELECT * FROM backup.series_track_preferences"));
            }
            error = restored ? runStatement(m_database, QStringLiteral("COMMIT")) : query.lastError();
            restored = !error.isValid();
            if (!restored)
                runStatement(m_database, QStringLiteral("ROLLBACK"));
        }
        query.exec(QStringLiteral("DETACH DATABASE backup"));
        if (!restored) {
            qWarning() << "database: could not restore state backup" << backup << error.text();
            stopSavingAfter(error);
            return false;
        }
        qInfo() << "database: restored durable state from" << backup;
        return true;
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
        if (existingVersion > 4)
            return { StoreStatus::Unsupported, 0, QStringLiteral("cache schema version %1").arg(existingVersion) };
        // Older caches held series selections whose account and track
        // identities cannot be recovered, and a general entry table nothing
        // reads any more. Both go; durable settings live separately.
        if (existingVersion > 0 && existingVersion < 4) {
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
        if (!query.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS home_payload ("
                                       "key TEXT PRIMARY KEY,"
                                       "schema_version INTEGER NOT NULL,"
                                       "payload BLOB NOT NULL,"
                                       "saved_at INTEGER NOT NULL"
                                       ")"))
            || !query.exec(QStringLiteral("PRAGMA user_version = 4"))) {
            qWarning() << "database: cache schema creation failed" << query.lastError().text();
            return failure(query.lastError());
        }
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

    // Present only while a set moves: path + this + the set's stamp.
    static QString movePrefix(const QString& path)
    {
        return path + QStringLiteral(".moving-");
    }

    // A stamp that no backup set or move of path uses yet: the clock's,
    // moved past any taken one, so a set never lands on another's names.
    static QString freshStamp(const QString& path)
    {
        for (QDateTime at = QDateTime::currentDateTimeUtc();; at = at.addMSecs(1)) {
            const QString stamp = at.toString(StampFormat);
            if (!QFileInfo::exists(movePrefix(path) + stamp)
                && std::none_of(SetSuffixes.cbegin(), SetSuffixes.cend(),
                    [&](QLatin1StringView suffix) { return QFileInfo::exists(backupPrefix(path) + stamp + suffix); }))
                return stamp;
        }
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

    // Moves the set at path aside as one backup set under a marker naming
    // its stamp, so a crash mid-move is finished on the next launch rather
    // than leaving a main file without its WAL. Then prunes old sets, but
    // never keep: the newest set a self-heal could restore.
    static bool preserveBrokenDatabase(const QString& path, const QString& keep = {})
    {
        const QString stamp = freshStamp(path);
        const QString backup = backupPrefix(path) + stamp;
        const QString marker = movePrefix(path) + stamp;
        if (QFile intent(marker); !intent.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            qWarning() << "database: could not mark a backup move" << marker << intent.errorString();
            return false;
        }
        QStringList moved;
        for (const QLatin1StringView suffix : SetSuffixes) {
            if (!QFileInfo::exists(path + suffix))
                continue;
            if (!QFile::rename(path + suffix, backup + suffix)) {
                qWarning() << "database: could not set aside" << path + suffix;
                bool undone = true;
                for (const QString& done : std::as_const(moved))
                    undone = QFile::rename(backup + done, path + done) && undone;
                // Half undone, the marker stays and the next launch finishes the move.
                if (undone)
                    QFile::remove(marker);
                return false;
            }
            QFile::setPermissions(backup + suffix, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            moved.append(suffix);
        }
        // A marker that outlived the move would carry the next database away.
        if (!QFile::remove(marker)) {
            qWarning() << "database: could not clear the backup move marker" << marker;
            return false;
        }

        const QDateTime oldestAllowed = QDateTime::currentDateTimeUtc().addDays(-30);
        const QStringList sets = backupSets(path);
        for (qsizetype index = 0; index < sets.size(); ++index) {
            const QDateTime stamped = QDateTime::fromString(
                QFileInfo(sets.at(index)).fileName().mid(QFileInfo(backupPrefix(path)).fileName().size()), StampFormat);
            const bool expired
                = stamped.isValid() && QDateTime(stamped.date(), stamped.time(), QTimeZone::UTC) < oldestAllowed;
            if ((index < MaximumBackups && !expired) || sets.at(index) == keep)
                continue;
            for (const QLatin1StringView suffix : SetSuffixes)
                QFile::remove(sets.at(index) + suffix);
        }
        return true;
    }

    // Finishes each set move a crash cut short, in the same order, before
    // anything opens path. False if one cannot be finished: path must not
    // then be opened, or its main file would run without its WAL.
    static bool finishInterruptedMoves(const QString& path)
    {
        const QFileInfo info(path);
        const QString prefix = QFileInfo(movePrefix(path)).fileName();
        for (const QString& name : info.dir().entryList({ prefix + QLatin1Char('*') }, QDir::Files | QDir::Hidden)) {
            QString marker = info.dir().filePath(name);
            QString backup = backupPrefix(path) + name.mid(prefix.size());
            // Something wrote path again since the crash (an older build, a
            // second instance), so a file of it already has a backup under
            // this stamp. What is there now moves as a set of its own, under
            // a fresh stamp: nothing is overwritten, and the move ends.
            if (std::any_of(SetSuffixes.cbegin(), SetSuffixes.cend(), [&](QLatin1StringView suffix) {
                    return QFileInfo::exists(path + suffix) && QFileInfo::exists(backup + suffix);
                })) {
                const QString stamp = freshStamp(path);
                if (!QFile::rename(marker, movePrefix(path) + stamp)) {
                    qWarning() << "database: could not restamp an interrupted backup move" << marker;
                    return false;
                }
                marker = movePrefix(path) + stamp;
                backup = backupPrefix(path) + stamp;
            }
            for (const QLatin1StringView suffix : SetSuffixes) {
                if (!QFileInfo::exists(path + suffix))
                    continue;
                if (!QFile::rename(path + suffix, backup + suffix)) {
                    qWarning() << "database: could not finish setting aside" << path + suffix;
                    return false;
                }
                QFile::setPermissions(backup + suffix, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            }
            if (!QFile::remove(marker))
                return false;
            qWarning() << "database: finished an interrupted backup move to" << backup;
        }
        return true;
    }

    // Never expose a half-written database. On a full disk SQLite can
    // leave committed rows in the WAL even after the last connection closes.
    bool stageCopy(const QString& path, const QVariantMap& rows)
    {
        QTemporaryDir staging(path + QStringLiteral(".XXXXXX"));
        if (!staging.isValid())
            return false;
        const auto staged = staging.filePath(QStringLiteral("state.sqlite"));
        const bool written = openState(staged).ready() && writeValues(rows) && m_copy.restoreTracks(m_database);
        m_database.close();
        return written && !QFileInfo::exists(staged + QStringLiteral("-wal")) && inspectState(staged).ready()
            && QFile::rename(staged, path);
    }

    // Called only when the live file is missing or has just been set aside.
    StoreOpen restoreCopy(const QString& path, bool setAside)
    {
        const auto rows = m_copy.read(m_recoveryNotice);
        for (const auto suffix : { "-wal", "-shm", "-journal" }) {
            if (QFileInfo::exists(path + suffix) && !QFile::remove(path + suffix))
                return transientState(rows);
        }
        if (rows.isEmpty())
            return openState(path);
        if (!stageCopy(path, rows) || !openState(path).ready())
            return transientState(rows);
        if (setAside)
            addNotice(QStringLiteral("Spool set aside the unreadable data and restored your saved copy."));
        return {};
    }

    // Sets the damaged or outdated file aside with its WAL and starts afresh
    // at path, restoring the newest sound backup's accounts if it has one.
    // If the file cannot be moved, nothing is saved this session.
    bool recoverState(const QString& path, StoreStatus status)
    {
        closeForRecovery(m_database);
        const bool useCopy = bool(m_copy.store);
        const bool preserved = preserveBrokenDatabase(path, restorableBackup(path));
        if (!preserved && useCopy)
            return transientState(m_copy.read(m_recoveryNotice)).ready();
        if (preserved && (useCopy ? restoreCopy(path, true) : openState(path)).ready()) {
            if (!useCopy && restoreFromBackup(path))
                addNotice(QStringLiteral("Saved data was damaged and was set aside. Spool restored your accounts "
                                         "from an earlier backup."));
            else if (status == StoreStatus::Outdated)
                addNotice(QStringLiteral("Saved data from an older version of Spool could not be used, so Spool "
                                         "started fresh. A backup was kept."));
            else
                addNotice(QStringLiteral(
                    "Local account data could not be read and was reset. A diagnostic backup was preserved."));
            return true;
        }
        closeForRecovery(m_database);
        setUnsaved(QStringLiteral("Spool could not reset its damaged saved data and will not save changes. ")
            + advice(SqliteCantOpen));
        addNotice(m_unsavedReason);
        return openState(QStringLiteral(":memory:")).ready();
    }

    bool recoverCache(const QString& path)
    {
        closeForRecovery(m_cacheDatabase);
        if (preserveBrokenDatabase(path) && openCache(path).ready())
            return true;
        closeForRecovery(m_cacheDatabase);
        return openCache(QStringLiteral(":memory:")).ready();
    }

    StoreOpen transientState(const QVariantMap& rows)
    {
        closeForRecovery(m_database);
        setUnsaved(rows.isEmpty()
                ? QStringLiteral("Local storage is unavailable, so Spool will not save changes. ")
                    + advice(SqliteCantOpen)
                : QStringLiteral("Spool is using your saved copy for this session and cannot save changes. "
                                 "Free some space and restart to try again."));
        m_recoveryNotice = m_unsavedReason;
        const auto state = openState(QStringLiteral(":memory:"));
        if (state.ready() && !rows.isEmpty()) {
            if (const auto error = insertValues(rows); error.isValid())
                return failure(error);
            if (!m_copy.restoreTracks(m_database))
                return { StoreStatus::Unavailable, 0, QStringLiteral("track restore failed") };
        }
        return state;
    }

    bool initializeTransient(const QString& statePath)
    {
        const auto rows = m_copy.store && !QFileInfo::exists(statePath) ? m_copy.read(m_recoveryNotice) : QVariantMap();
        return transientState(rows).ready() && openCache(QStringLiteral(":memory:")).ready();
    }

    // The first notice is the one that matters most; later ones are logged.
    void addNotice(const QString& notice)
    {
        if (m_recoveryNotice.isEmpty())
            m_recoveryNotice = notice;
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

    void retainHomePayloads(const QSet<QString>& owners)
    {
        // A merged Home contains titles from every member. Its exact scope
        // cannot be used again after removal. Other scopes are still valid.
        QSqlQuery query(m_cacheDatabase);
        if (!runCacheQuery(query, QStringLiteral("SELECT key FROM home_payload")))
            return;
        QStringList gone;
        while (nextCacheRow(query)) {
            const auto key = query.value(0).toString();
            if (!std::ranges::all_of(key.split(QLatin1Char('+')), [&](const auto& id) { return owners.contains(id); }))
                gone.append(key);
        }
        // What a locked cache keeps now goes on the next call.
        QSqlQuery remove(m_cacheDatabase);
        for (const auto& key : std::as_const(gone))
            if (!runCacheQuery(remove, QStringLiteral("DELETE FROM home_payload WHERE key = ?"), { key }))
                return;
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
        flushCopy();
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
    QString m_recoveryNotice;
    mutable QMutex m_unsavedLock;
    QString m_unsavedReason;
    bool m_networkDrive = false;
    bool m_initialized = false;
    StateCopy m_copy;
    QTimer *m_copyTimer = nullptr;
    bool m_copyDirty = false;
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

bool DatabaseManager::initialize(const QString& databasePath, std::shared_ptr<StateCopyStore> copy)
{
    Diagnostics::Phase phase(QStringLiteral("database"), QStringLiteral("initialize"));
    if (m_worker)
        return true;

    m_stateDirectory = QFileInfo(databasePath).absolutePath();
    QDir().mkpath(m_stateDirectory);

    m_worker = new DatabaseWorker();
    m_worker->moveToThread(&m_thread);
    connect(m_worker, &DatabaseWorker::savingStopped, this, &DatabaseManager::recoveryNotice);
    m_thread.setObjectName(QStringLiteral("database-worker"));
    m_thread.start();

    auto promise = std::make_shared<QPromise<bool>>();
    promise->start();
    m_initializationFuture = promise->future();
    QPointer<DatabaseManager> manager(this);
    QMetaObject::invokeMethod(m_worker,
        [manager, worker = m_worker, databasePath, promise, copy = std::move(copy),
            networkDrive = m_networkDrive ? m_networkDrive : isNetworkDrive]() {
            const bool success = worker->initialize(databasePath, copy, networkDrive);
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
                    else {
                        manager->m_initializationError = QCoreApplication::translate("AppController",
                            "Spool couldn’t open its storage. Restart Spool; if it keeps failing, check free space and "
                            "folder permissions.");
                        emit manager->initializationFailed(manager->m_initializationError);
                    }
                },
                Qt::QueuedConnection);
        });
    return true;
}

QString DatabaseManager::unsavedAdvice(int sqliteCode, bool webOS)
{
    switch (sqliteCode) {
    case DatabaseWorker::SqliteBusy:
    case DatabaseWorker::SqliteLocked:
    case DatabaseWorker::SqliteNoMemory:
    case DatabaseWorker::SqliteProtocol:
        break;
    default:
        if (webOS)
            return QStringLiteral("Unplug the TV for a minute, or reinstall Spool.");
    }
    return QStringLiteral("Restart to try again.");
}

QString DatabaseManager::unsavedReason() const
{
    if (!m_worker || !m_initializationFuture.isValid() || !m_initializationFuture.isFinished())
        return {};
    return m_worker->unsavedReason();
}

bool DatabaseManager::hasInitializationFailed() const
{
    return !m_initializationError.isEmpty()
        || (m_initializationFuture.isValid() && m_initializationFuture.isFinished()
            && !m_initializationFuture.result());
}

QString DatabaseManager::initializationError() const
{
    if (!m_initializationError.isEmpty())
        return m_initializationError;
    if (m_initializationFuture.isValid() && m_initializationFuture.isFinished() && !m_initializationFuture.result())
        return QCoreApplication::translate("AppController",
            "Spool couldn’t open its storage. Restart Spool; if it keeps failing, check free space and folder "
            "permissions.");
    return {};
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

void DatabaseManager::retainHomePayloads(const QSet<QString>& owners)
{
    invokeOnWorkerAsync([this, owners] { m_worker->retainHomePayloads(owners); });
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

QCoro::Task<std::optional<AccountRemoval>> DatabaseManager::pendingRemovals()
{
    if (!co_await awaitInitialization())
        co_return std::nullopt;
    auto *worker = m_worker;
    co_return co_await workerTask(worker, [worker] { return worker->pendingRemovals(); });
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
        const auto deviceKey = QStringLiteral("client/deviceId");
        auto values = worker->values(keys + QStringList { deviceKey });
        const auto deviceId = values.take(deviceKey).toString();
        return StartupState { deviceId, std::move(values) };
    });
}

void DatabaseManager::saveSetting(const QString& key, const QString& value)
{
    invokeOnWorkerAsync([this, key, value]() { m_worker->setValue(key, value); });
}

QFuture<bool> DatabaseManager::commitSetting(const QString& key, const QString& value)
{
    return updateSetting(key, [value](const QString&) { return value; });
}

QFuture<bool> DatabaseManager::updateSetting(
    const QString& key, SettingChange change, std::shared_ptr<AccountRemoval> removal)
{
    auto promise = std::make_shared<QPromise<bool>>();
    promise->start();
    QFuture<bool> future = promise->future();
    DatabaseWorker *worker = m_worker;
    auto save = [worker, key, change = std::move(change), promise, removal, notice = removalNotice()] {
        const bool saved = worker && worker->updateValue(key, change, removal.get());
        if (QFile file(notice); saved && removal && file.open(QIODevice::WriteOnly))
            file.write(QByteArray::number(QDateTime::currentMSecsSinceEpoch()));
        promise->addResult(saved);
        promise->finish();
    };
    if (!worker || !QMetaObject::invokeMethod(worker, save, Qt::QueuedConnection))
        save();
    return future;
}

std::optional<QString> DatabaseManager::savedNow(const QString& key)
{
    QVariantMap values;
    if (m_worker && m_thread.isRunning())
        QMetaObject::invokeMethod(m_worker, [&] { values = m_worker->values({ key }); }, Qt::BlockingQueuedConnection);
    return values.isEmpty() ? std::nullopt : std::optional(values.value(key).toString());
}

void DatabaseManager::flush()
{
    if (m_worker && m_thread.isRunning())
        QMetaObject::invokeMethod(m_worker, &DatabaseWorker::flushCopy, Qt::BlockingQueuedConnection);
}

void DatabaseManager::historySaved()
{
    invokeOnWorkerAsync([this] {
        if (m_worker->m_copyTimer)
            m_worker->saveCopy();
    });
}

void DatabaseManager::setPlaybackActive(bool active)
{
    invokeOnWorkerAsync([this, active] { m_worker->playing(active); });
}

QCoro::Task<void> DatabaseManager::saveSettings(QVariantMap serializedValues, SettingChanges changes)
{
    if (!co_await awaitInitialization())
        throw std::runtime_error("Settings database is unavailable");
    DatabaseWorker *worker = m_worker;
    co_await workerTask(worker, [worker, values = std::move(serializedValues), changes = std::move(changes)] {
        if (!worker)
            throw std::runtime_error("Settings database is closed");
        worker->setValues(values, changes);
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

void DatabaseManager::finishAccountRemoval(const QString& id, bool removed, bool done)
{
    if (m_worker)
        invokeOnWorkerAsync([this, id, removed, done] { m_worker->finishAccountRemoval(id, removed, done); });
}

QCoro::Task<int> DatabaseManager::schemaVersionAsync()
{
    if (!co_await awaitInitialization())
        co_return 0;
    DatabaseWorker *worker = m_worker;
    co_return co_await workerTask(worker, [worker]() { return worker ? worker->schemaVersion() : 0; });
}

} // namespace Spool

#include "DatabaseManager.moc"
