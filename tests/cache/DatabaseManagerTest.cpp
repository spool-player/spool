#include "cache/DatabaseManager.h"
#include "common/NetworkDrive.h"
#include "platform/CredentialStore.h"

#include "DatabaseManagerTestAccess.h"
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
#include <QFileInfo>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <stdexcept>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

using namespace Spool;

namespace {

using SpoolTests::require;
using SpoolTests::workerConnection;
using namespace SpoolTests::DurableState;

std::atomic<bool> settingWriteErrorLogged = false;

qint64 scalar(QSqlDatabase connection, const QString& sql)
{
    QSqlQuery query(connection);
    require(query.exec(sql) && query.next(), "scalar query should succeed");
    return query.value(0).toLongLong();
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

QString loadSetting(DatabaseManager& database, const QString& key)
{
    return QCoro::waitFor(database.loadSettingAsync(key));
}

// A backup set name stamped days ago, in the format the database uses.
QString backupSet(const QString& statePath, int daysAgo)
{
    return statePath + QStringLiteral(".corrupt-")
        + QDateTime::currentDateTimeUtc().addDays(-daysAgo).toString(QStringLiteral("yyyyMMdd'T'HHmmsszzz'Z'"));
}

// What a crash leaves when the last commit, an account signed in with its
// credential stored, lives only in the WAL: the main file and WAL images,
// after which path holds no files.
struct CrashImage {
    QByteArray main;
    QByteArray wal;
};

CrashImage walOnlyAccount(const QString& statePath, const QString& accountId)
{
    require(
        CredentialStore::save(accountId, credentialFor(accountId)), "the WAL account's credential should be stored");
    CrashImage image;
    {
        QSqlDatabase writer = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("crash-writer"));
        writer.setDatabaseName(statePath);
        require(writer.open(), "crash writer should open");
        QSqlQuery query(writer);
        require(query.exec(QStringLiteral("PRAGMA wal_autocheckpoint = 0")), "checkpoints should be off");
        query.prepare(QStringLiteral("INSERT OR REPLACE INTO kv(key, value) VALUES(?, ?)"));
        query.addBindValue(QString(ProviderAccountsKey));
        query.addBindValue(accountsJson(accountId));
        require(query.exec(), "the last commit should land in the WAL");
        image = { fileBytes(statePath), fileBytes(statePath + QStringLiteral("-wal")) };
        query = QSqlQuery();
        writer.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("crash-writer"));
    require(!image.wal.isEmpty(), "the crash image should hold a WAL");
    for (const QString& suffix : { QString(), QStringLiteral("-wal"), QStringLiteral("-shm") })
        QFile::remove(statePath + suffix);
    return image;
}

QString saveFailure(DatabaseManager& database)
{
    try {
        QCoro::waitFor(database.saveSettings({ { QStringLiteral("unsaved/probe"), QStringLiteral("value") } }));
    } catch (const std::exception& error) {
        return QString::fromUtf8(error.what());
    }
    return {};
}

// Writes a durable row the way another build would, with no Spool code.
void runRawState(const QString& statePath, const QString& sql, const QStringList& arguments = {})
{
    {
        QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("raw-state"));
        raw.setDatabaseName(statePath);
        require(raw.open(), "raw state connection should open");
        QSqlQuery query(raw);
        query.prepare(sql);
        for (const QString& argument : arguments)
            query.addBindValue(argument);
        require(query.exec(), "raw state statement should run");
        query = QSqlQuery();
        raw.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("raw-state"));
}

void setRawSetting(const QString& statePath, const QString& key, const QString& value)
{
    runRawState(statePath, QStringLiteral("INSERT OR REPLACE INTO kv(key, value) VALUES(?, ?)"), { key, value });
}

// A state database as a build before 0.11 left it: the same schema, but no
// marker that it ever saved an account.
void forgetAccountMarker(const QString& statePath)
{
    runRawState(statePath, QStringLiteral("DELETE FROM kv WHERE key = 'state/accountSaved'"));
}

const QString kSignedOut = QStringLiteral(R"({"format":2,"accounts":[]})");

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
    setRawSetting(statePath, QStringLiteral("playback/volume"), QStringLiteral("30"));
    // What a false reset left behind: the healthy file set aside, and a new
    // database the next launch used for a fresh device ID, the setup
    // screen's LAN approval, which saves an account list with no account,
    // and a setting changed since.
    require(QFile::rename(statePath, healthyBackup), "healthy state should be set aside as the old code did");
    {
        QSqlDatabase fresh = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("fresh-state"));
        fresh.setDatabaseName(statePath);
        require(fresh.open(), "fresh state should open");
        QSqlQuery query(fresh);
        require(query.exec(QStringLiteral("CREATE TABLE kv (key TEXT PRIMARY KEY, value TEXT NOT NULL)"))
                && query.exec(QStringLiteral("INSERT INTO kv VALUES ('client/deviceId', 'fresh-device')"))
                && query.exec(QStringLiteral("INSERT INTO kv VALUES ('playback/volume', '80')"))
                && query.exec(QStringLiteral("INSERT INTO kv VALUES ('%1', '%2')")
                        .arg(QString(ProviderAccountsKey),
                            QStringLiteral(R"({"format":2,"accounts":[],"lanApproved":["spool.example"]})"))),
            "fresh state should hold a device ID, a setting and an empty account list");
        query = QSqlQuery();
        fresh.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("fresh-state"));

    DatabaseManager healed;
    NoticeRecorder recorder(healed);
    require(healed.initialize(cachePath), "self-heal should not block startup");
    require(QCoro::waitFor(healed.loadSettingAsync(QString(ProviderAccountsKey))) == accountsJson(accountId),
        "a state that saved only an empty account list, next to a healthy backup, must get its accounts back");
    require(QCoro::waitFor(healed.loadDeviceIdAsync()) == QStringLiteral("device-") + accountId,
        "the restored device ID must replace the one the empty state invented");
    require(loadSetting(healed, QStringLiteral("playback/volume")) == QStringLiteral("80"),
        "a setting changed since the false reset must not revert to the backup's");
    require(CredentialStore::load(accountId) == credentialFor(accountId),
        "the restored account must still find its credential");
    QCoreApplication::processEvents();
    require(recorder.notice.contains(QStringLiteral("restored your accounts")), "a restore should be announced");
    // The user then signs out of everything.
    const QString signedOut = kSignedOut;
    QCoro::waitFor(healed.saveSettings({ { QString(ProviderAccountsKey), signedOut } }));
    healed.shutdown();

    DatabaseManager emptied;
    require(emptied.initialize(cachePath), "emptied state should reopen");
    require(QCoro::waitFor(emptied.loadSettingAsync(QString(ProviderAccountsKey))) == signedOut,
        "a database the user emptied must not be refilled from an old backup");
    emptied.shutdown();

    // A newest backup that fails quick_check is never restored: the newest
    // sound one behind it is.
    for (const QString& suffix : { QString(), QStringLiteral("-wal"), QStringLiteral("-shm") })
        QFile::remove(statePath + suffix);
    const QString damagedBackup = statePath + QStringLiteral(".corrupt-20261210T010000000Z");
    QByteArray damagedImage;
    {
        QTemporaryDir other;
        require(other.isValid(), "damaged backup seed directory should exist");
        seedSignedInState(other.filePath(QStringLiteral("cache.sqlite")), QStringLiteral("damaged-account"));
        damagedImage = fileBytes(other.filePath(QStringLiteral("state.sqlite")));
        CredentialStore::remove(QStringLiteral("damaged-account"));
    }
    const qsizetype pageSize = 4096;
    require(damagedImage.size() > 2 * pageSize, "backup should span several pages");
    damagedImage.replace(damagedImage.size() - pageSize, pageSize, QByteArray(pageSize, '\xff'));
    writeFile(damagedBackup, damagedImage);
    DatabaseManager older;
    NoticeRecorder olderRecorder(older);
    require(older.initialize(cachePath), "a damaged backup should not block startup");
    require(QCoro::waitFor(older.loadSettingAsync(QString(ProviderAccountsKey))) == accountsJson(accountId),
        "a damaged newest backup must be passed over for the newest sound one");
    QCoreApplication::processEvents();
    require(olderRecorder.notice.contains(QStringLiteral("restored your accounts")), "a restore should be announced");
    older.shutdown();
    CredentialStore::remove(accountId);
}

// The self-heal reads the backup set through a read-only attachment: the
// commit that lives only in its WAL comes back, and the set stays byte for
// byte as it was kept.
void testRestoreLeavesTheBackupUntouched()
{
    QTemporaryDir directory;
    require(directory.isValid(), "read-only restore directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    seedSignedInState(cachePath, QStringLiteral("checkpointed"));
    const CrashImage image = walOnlyAccount(statePath, QStringLiteral("wal-only"));
    const QString backup = backupSet(statePath, 1);
    writeFile(backup, image.main);
    writeFile(backup + QStringLiteral("-wal"), image.wal);

    DatabaseManager healed;
    require(healed.initialize(cachePath), "a fresh state beside a WAL backup should open");
    require(loadSetting(healed, QString(ProviderAccountsKey)) == accountsJson(QStringLiteral("wal-only")),
        "the restore must read the commit that lives only in the backup's WAL");
    healed.shutdown();
    require(fileBytes(backup) == image.main, "restoring must not write the backup's main file");
    require(
        QFileInfo::exists(backup + QStringLiteral("-wal")) && fileBytes(backup + QStringLiteral("-wal")) == image.wal,
        "restoring must not checkpoint or delete the backup's WAL");
    CredentialStore::remove(QStringLiteral("checkpointed"));
    CredentialStore::remove(QStringLiteral("wal-only"));
}

// A crash between the WAL's move and the main file's leaves the move's
// marker. The next launch finishes the move instead of opening the main
// file without the WAL that belongs to it.
void testInterruptedMoveIsFinished()
{
    QTemporaryDir directory;
    require(directory.isValid(), "interrupted move directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    seedSignedInState(cachePath, QStringLiteral("checkpointed"));
    const CrashImage image = walOnlyAccount(statePath, QStringLiteral("wal-only"));
    const QString backup = backupSet(statePath, 0);
    const QString marker
        = statePath + QStringLiteral(".moving-") + backup.mid(backup.lastIndexOf(QLatin1Char('-')) + 1);
    writeFile(marker, {});
    writeFile(backup + QStringLiteral("-wal"), image.wal);
    writeFile(statePath, image.main);

    DatabaseManager resumed;
    require(resumed.initialize(cachePath), "an interrupted move should not block startup");
    require(loadSetting(resumed, QString(ProviderAccountsKey)) == accountsJson(QStringLiteral("wal-only")),
        "the main file must never open without its WAL: the set is finished and its last commit read");
    resumed.shutdown();
    require(!QFileInfo::exists(marker) && fileBytes(backup) == image.main
            && fileBytes(backup + QStringLiteral("-wal")) == image.wal,
        "the move should be finished under its own stamp, WAL beside its main file");
    CredentialStore::remove(QStringLiteral("checkpointed"));
    CredentialStore::remove(QStringLiteral("wal-only"));
}

// Pruning by age and count never takes the one set a self-heal can use, and
// the reset that prunes brings its accounts back at once.
void testPruneKeepsTheNewestHealthySet()
{
    QTemporaryDir directory;
    require(directory.isValid(), "pruning directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    seedSignedInState(cachePath, QStringLiteral("kept"));
    const QString healthy = backupSet(statePath, 40);
    require(QFile::rename(statePath, healthy), "a healthy set should be kept from long ago");
    QStringList unusable;
    for (int days = 3; days >= 1; --days) {
        unusable.append(backupSet(statePath, days));
        writeFile(unusable.back(), QByteArrayLiteral("a set with nothing to restore"));
    }
    writeFile(statePath, QByteArrayLiteral("real damage"));

    DatabaseManager recovered;
    NoticeRecorder recorder(recovered);
    require(recovered.initialize(cachePath), "real damage should not block startup");
    require(loadSetting(recovered, QString(ProviderAccountsKey)) == accountsJson(QStringLiteral("kept")),
        "a reset must bring back the accounts of the newest healthy set");
    QCoreApplication::processEvents();
    require(recorder.notice.contains(QStringLiteral("restored your accounts")), "the restore should be announced");
    recovered.shutdown();
    require(QFileInfo::exists(healthy), "the newest healthy set must survive pruning, however old");
    require(
        !QFileInfo::exists(unusable.front()) && QFileInfo::exists(unusable.at(1)) && QFileInfo::exists(unusable.at(2)),
        "other sets are still capped by count");
    CredentialStore::remove(QStringLiteral("kept"));
}

// A file from before schema 3 is set aside like a damaged one, so the next
// session saves again instead of refusing it as newer on every launch.
void testOlderSchemaStartsFresh()
{
    QTemporaryDir directory;
    require(directory.isValid(), "older schema directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    {
        QSqlDatabase old = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("older-state"));
        old.setDatabaseName(statePath);
        require(old.open(), "older state should open");
        QSqlQuery query(old);
        require(query.exec(QStringLiteral("CREATE TABLE kv (key TEXT PRIMARY KEY, value TEXT NOT NULL)"))
                && query.exec(QStringLiteral("INSERT INTO kv VALUES ('client/deviceId', 'old-device')"))
                && query.exec(QStringLiteral("PRAGMA user_version = 2")),
            "a schema 2 state should be seeded");
        query = QSqlQuery();
        old.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("older-state"));
    const QByteArray oldBytes = fileBytes(statePath);

    DatabaseManager upgraded;
    NoticeRecorder recorder(upgraded);
    require(upgraded.initialize(cachePath), "an older schema should not block startup");
    require(QCoro::waitFor(upgraded.loadDeviceIdAsync()).isEmpty(), "an older schema is not read as this one");
    QCoreApplication::processEvents();
    require(recorder.notice.contains(QStringLiteral("older version")), "the reset should say why");
    require(upgraded.unsavedReason().isEmpty() && saveFailure(upgraded).isEmpty(), "the fresh state saves again");
    upgraded.shutdown();
    const QStringList backups = stateBackups(directory);
    require(backups.size() == 1 && fileBytes(directory.filePath(backups.front())) == oldBytes,
        "the older file should be kept as it was");
    DatabaseManager reopened;
    require(reopened.initialize(cachePath), "the fresh state should reopen");
    require(loadSetting(reopened, QStringLiteral("unsaved/probe")) == QStringLiteral("value"),
        "a change after the reset should last");
    reopened.shutdown();
}

// A build before 0.11 saved no marker, so a user who signed out of
// everything there left only an empty account list. A backup from an
// earlier false reset holds accounts whose credentials that sign-out
// deleted: it is history, so nothing comes back and no setting reverts.
void testSignedOutUpgraderStaysSignedOut()
{
    QTemporaryDir directory;
    require(directory.isValid(), "signed-out upgrader directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    const QString accountId = QStringLiteral("signed-out-account");
    seedSignedInState(cachePath, accountId);
    setRawSetting(statePath, QStringLiteral("playback/volume"), QStringLiteral("30"));
    forgetAccountMarker(statePath);
    // The set an earlier false reset kept; since then the user changed a
    // setting and signed out, which deleted the credential.
    writeFile(backupSet(statePath, 2), fileBytes(statePath));
    setRawSetting(statePath, QString(ProviderAccountsKey), kSignedOut);
    setRawSetting(statePath, QStringLiteral("playback/volume"), QStringLiteral("80"));
    CredentialStore::remove(accountId);

    DatabaseManager upgraded;
    NoticeRecorder recorder(upgraded);
    require(upgraded.initialize(cachePath), "the signed-out state should open");
    require(loadSetting(upgraded, QString(ProviderAccountsKey)) == kSignedOut,
        "accounts the user removed must not come back from an old backup");
    require(loadSetting(upgraded, QStringLiteral("playback/volume")) == QStringLiteral("80"),
        "no setting may revert to an old backup's");
    QCoreApplication::processEvents();
    require(!recorder.notice.contains(QStringLiteral("restored")), "nothing was restored, so nothing is announced");
    upgraded.shutdown();
}

// A file a build before 0.11 left with accounts and no marker gets the
// marker on its first launch here, so signing out of everything later is
// never taken for a false reset, even beside a backup whose credential
// survived.
void testAccountMarkerIsBackfilled()
{
    QTemporaryDir directory;
    require(directory.isValid(), "marker backfill directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    const QString accountId = QStringLiteral("backfilled-account");
    seedSignedInState(cachePath, accountId);
    forgetAccountMarker(statePath);
    writeFile(backupSet(statePath, 1), fileBytes(statePath));
    {
        DatabaseManager upgraded;
        require(upgraded.initialize(cachePath), "the older build's state should open");
        require(loadSetting(upgraded, QStringLiteral("state/accountSaved")) == QStringLiteral("1"),
            "the first launch must mark a file that holds accounts");
        QCoro::waitFor(upgraded.saveSettings({ { QString(ProviderAccountsKey), kSignedOut } }));
        upgraded.shutdown();
    }
    DatabaseManager relaunched;
    require(relaunched.initialize(cachePath), "the signed-out state should reopen");
    require(loadSetting(relaunched, QString(ProviderAccountsKey)) == kSignedOut,
        "a sign-out after the upgrade must stay signed out");
    relaunched.shutdown();
    CredentialStore::remove(accountId);
}

// The marker is saved in the account list's own transaction: a list that
// holds an account never lands without it. A statement SQLite refuses is
// not a full disk, so the session goes on saving.
void testAccountMarkerSharesTheTransaction()
{
    QTemporaryDir directory;
    require(directory.isValid(), "marker transaction directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    const QString accounts = accountsJson(QStringLiteral("marked"));
    DatabaseManager database;
    require(database.initialize(cachePath), "marker transaction state should open");
    QCoro::waitFor(database.schemaVersionAsync());
    runRawState(statePath,
        QStringLiteral("CREATE TRIGGER reject_marker BEFORE INSERT ON kv WHEN NEW.key = 'state/accountSaved' "
                       "BEGIN SELECT RAISE(ABORT, 'marker fault'); END"));
    bool failed = false;
    try {
        QCoro::waitFor(database.saveSettings({ { QString(ProviderAccountsKey), accounts } }));
    } catch (const std::exception&) {
        failed = true;
    }
    database.saveSetting(QString(ProviderAccountsKey), accounts);
    require(failed && loadSetting(database, QString(ProviderAccountsKey)).isEmpty(),
        "an account list whose marker cannot be saved must not be saved either");
    require(database.unsavedReason().isEmpty(), "a refused statement must not stop the session saving");
    runRawState(statePath, QStringLiteral("DROP TRIGGER reject_marker"));
    QCoro::waitFor(database.saveSettings({ { QString(ProviderAccountsKey), accounts } }));
    require(loadSetting(database, QString(ProviderAccountsKey)) == accounts
            && loadSetting(database, QStringLiteral("state/accountSaved")) == QStringLiteral("1"),
        "the account list and its marker land together");
    database.shutdown();
}

// Whoever saves the account list acts on the answer, so there always is one,
// even for a save the storage was closed on.
void testCommitsAlwaysAnswer()
{
    QTemporaryDir directory;
    require(directory.isValid(), "commit directory should exist");
    DatabaseManager closed;
    require(!closed.commitSetting(QStringLiteral("key"), QStringLiteral("value")).result(),
        "storage that was never opened refuses the save");
    QFuture<bool> last;
    {
        DatabaseManager database;
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "commit state should open");
        for (int i = 0; i < 50; ++i)
            last = database.commitSetting(QStringLiteral("key"), QString::number(i));
    }
    require(last.isFinished() && !last.isCanceled() && last.resultCount() == 1 && last.result(),
        "a save still queued when the storage closes is made and answered");
}

// A move marker whose stamp another file already took (something wrote the
// database again after the crash) is finished under a fresh stamp, so it
// cannot fail on every launch: the session saves, nothing is overwritten,
// and the self-heal brings the moved accounts back. A cache marker never
// costs durable state.
void testClashingMoveTakesAFreshStamp()
{
    QTemporaryDir directory;
    require(directory.isValid(), "clashing move directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    const QString accountId = QStringLiteral("clash-account");
    seedSignedInState(cachePath, accountId);
    const QByteArray live = fileBytes(statePath);
    QStringList occupants;
    for (const QString& path : { statePath, cachePath }) {
        const QString backup = backupSet(path, 0);
        const QString stamp = backup.mid(backup.lastIndexOf(QLatin1Char('-')) + 1);
        writeFile(path + QStringLiteral(".moving-") + stamp, {});
        writeFile(backup, QByteArrayLiteral("the file the interrupted move had already set aside"));
        occupants.append(backup);
    }

    DatabaseManager resumed;
    NoticeRecorder recorder(resumed);
    require(resumed.initialize(cachePath), "a clashing move should not block startup");
    require(loadSetting(resumed, QString(ProviderAccountsKey)) == accountsJson(accountId),
        "the moved database's accounts must come back");
    QCoreApplication::processEvents();
    require(resumed.unsavedReason().isEmpty() && saveFailure(resumed).isEmpty(),
        "a clashing move must not leave every launch unsaved");
    require(recorder.notice.contains(QStringLiteral("restored your accounts")), "the restore should be announced");
    resumed.shutdown();
    for (const QString& occupant : std::as_const(occupants))
        require(fileBytes(occupant) == QByteArrayLiteral("the file the interrupted move had already set aside"),
            "the file already under the old stamp must stay as it was");
    require(QDir(directory.path()).entryList({ QStringLiteral("*.moving-*") }, QDir::Files).isEmpty(),
        "both moves should be finished");
    const QStringList backups = stateBackups(directory);
    require(std::any_of(backups.cbegin(), backups.cend(),
                [&](const QString& name) {
                    return directory.filePath(name) != occupants.front() && fileBytes(directory.filePath(name)) == live;
                }),
        "the live file should be set aside whole under a fresh stamp");
    CredentialStore::remove(accountId);
}

// SQLite errors that say nothing about the bytes leave the file alone: a
// file it cannot open (CANTOPEN) and one another connection holds locked
// (BUSY). The session saves nothing, says why, and the next launch reads it.
void testEnvironmentalErrorsLeaveStateAlone()
{
#ifdef Q_OS_UNIX
    if (geteuid() == 0)
        return; // File modes do not bind root.
    QTemporaryDir directory;
    require(directory.isValid(), "environmental error directory should exist");
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    const QString accountId = QStringLiteral("environment-account");
    seedSignedInState(cachePath, accountId);
    const QByteArray before = fileBytes(statePath);
    const QString notice
        = QStringLiteral("Spool could not open its saved data and will not save changes. Restart to try again.");
    const auto requireUnsaved = [&](DatabaseManager& database, NoticeRecorder& recorder, const char *message) {
        QCoro::waitFor(database.schemaVersionAsync());
        QCoreApplication::processEvents();
        require(recorder.notice == notice && database.unsavedReason() == notice && saveFailure(database) == notice,
            message);
    };

    QFile::setPermissions(statePath, {});
    {
        DatabaseManager unreadable;
        NoticeRecorder recorder(unreadable);
        require(unreadable.initialize(cachePath), "an unreadable state should not block startup");
        requireUnsaved(unreadable, recorder, "an unreadable state should save nothing and say so");
        unreadable.shutdown();
    }
    QFile::setPermissions(statePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    require(fileBytes(statePath) == before && stateBackups(directory).isEmpty(),
        "a file SQLite cannot open must be left exactly where and as it is");

    {
        QSqlDatabase holder = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("lock-holder"));
        holder.setDatabaseName(statePath);
        require(holder.open(), "the lock holder should open");
        QSqlQuery query(holder);
        require(query.exec(QStringLiteral("PRAGMA locking_mode = EXCLUSIVE"))
                && query.exec(QStringLiteral("SELECT COUNT(*) FROM kv")) && query.next(),
            "the lock holder should take the file");
        DatabaseManager locked;
        NoticeRecorder recorder(locked);
        require(locked.initialize(cachePath), "a locked state should not block startup");
        requireUnsaved(locked, recorder, "a locked state should save nothing and say so");
        locked.shutdown();
        query = QSqlQuery();
        holder.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("lock-holder"));
    require(fileBytes(statePath) == before && stateBackups(directory).isEmpty(),
        "a locked file must be left exactly where and as it is");

    DatabaseManager released;
    require(released.initialize(cachePath), "the released state should open");
    require(loadSetting(released, QString(ProviderAccountsKey)) == accountsJson(accountId)
            && released.unsavedReason().isEmpty(),
        "the next launch must read and save the untouched state again");
    released.shutdown();
    CredentialStore::remove(accountId);
#endif
}

// A folder webOS left to root stays closed however often Spool restarts; a lock
// or a lack of memory passes. Other systems say what they always said.
void testAdviceForUnsavedChanges()
{
    const QString restart = QStringLiteral("Restart to try again.");
    const QString television = QStringLiteral("Unplug the TV for a minute, or reinstall Spool.");
    for (const int refused : { 0, 3, 8, 10, 14 }) {
        require(DatabaseManager::unsavedAdvice(refused, true) == television,
            "a TV should name what helps when a restart cannot");
        require(DatabaseManager::unsavedAdvice(refused, false) == restart, "other systems keep their advice");
    }
    for (const int passing : { 5, 6, 7, 15 })
        require(DatabaseManager::unsavedAdvice(passing, true) == restart, "a restart cures a lock on a TV too");
}

void changeDrive()
{
    QTemporaryDir directory;
    const auto cache = directory.filePath("cache.sqlite");
    const auto state = directory.filePath("state.sqlite");
    {
        DatabaseManager local;
        require(local.initialize(cache), "local database opens");
        local.saveSetting("place", "in WAL");
        local.flush();
        DatabaseManager busy;
        DatabaseManagerTestAccess::useNetworkDrive(busy);
        require(busy.initialize(cache) && QCoro::waitFor(busy.loadSettingAsync("place")) == "in WAL"
                && !busy.unsavedReason().isEmpty(),
            "a live WAL stays readable with a notice");
        busy.shutdown();
        const auto mainImage = fileBytes(state);
        const auto wal = fileBytes(state + "-wal");
        require(!wal.isEmpty(), "capture uncheckpointed settings");
        local.shutdown();
        for (const auto& path : { state, state + "-wal" }) {
            QFile file(path);
            const auto& bytes = path == state ? mainImage : wal;
            require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "restore crash image");
        }
    }
    for (bool network : { true, false }) {
        DatabaseManager drive;
        if (network)
            DatabaseManagerTestAccess::useNetworkDrive(drive);
        require(drive.initialize(cache)
                && QCoro::waitFor(drive.loadSettingAsync("place")) == (network ? "in WAL" : "on share")
                && drive.unsavedReason().isEmpty(),
            "drive change keeps settings");
        DatabaseManagerTestAccess::inspect(drive, [&] {
            for (const auto& path : { state, cache }) {
                QSqlQuery query(workerConnection(path));
                require(query.exec("PRAGMA journal_mode") && query.next()
                        && query.value(0).toString() == (network ? "delete" : "wal"),
                    "journal follows drive");
            }
        });
        drive.saveSetting("place", "on share");
        drive.flush();
    }
}
void recoverJournal()
{
    QTemporaryDir directory;
    const auto cache = directory.filePath("cache.sqlite"), state = directory.filePath("state.sqlite");
    const auto journal = state + "-journal";
    DatabaseManager writer;
    DatabaseManagerTestAccess::useNetworkDrive(writer);
    require(writer.initialize(cache), "open share");
    writer.saveSetting("place", "kept");
    writer.flush();
    DatabaseManagerTestAccess::inspect(writer, [&] {
        QSqlQuery query(SpoolTests::workerConnection(state));
        require(query.exec("PRAGMA cache_size=2") && query.exec("BEGIN IMMEDIATE")
                && query.exec("UPDATE kv SET value='lost'")
                && query.exec("WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<200) INSERT INTO "
                              "kv SELECT i, zeroblob(3000) FROM n"),
            "spill uncommitted changes to disk");
        require(QFile::copy(state, state + ".copy") && QFile::copy(journal, journal + ".copy"), "copy crash image");
        require(query.exec("ROLLBACK"), "release writer");
    });
    writer.shutdown();
    for (bool network : { true, false }) {
        for (const auto& path : { state, journal }) {
            if (QFile::exists(path))
                require(QFile::remove(path), "clear previous copy");
            require(QFile::copy(path + ".copy", path), "restore interrupted save");
        }
#ifdef Q_OS_UNIX
        require(QFile::setPermissions(state, QFile::ReadOwner), "make state read only");
        if (!QFileInfo(state).isWritable()) {
            DatabaseManager locked;
            locked.initialize(cache);
            locked.flush();
            require(!locked.unsavedReason().isEmpty() && QFile::exists(journal), "keep unrecoverable journal");
            locked.shutdown();
        }
        require(QFile::setPermissions(state, QFile::ReadOwner | QFile::WriteOwner), "restore permissions");
#endif
        DatabaseManager reader;
        if (network)
            DatabaseManagerTestAccess::useNetworkDrive(reader);
        auto location = cache;
#ifdef Q_OS_LINUX
        if (network)
            location.prepend('/'); // A leading // must survive SQLite recovery as a path.
#endif
        require(reader.initialize(location) && QCoro::waitFor(reader.loadSettingAsync("place")) == "kept"
                && reader.unsavedReason().isEmpty(),
            "roll back hot journal before inspection");
    }
}
} // namespace

SPOOL_TEST_MAIN("database-manager")
{
    QCoreApplication app(argc, argv);
    testAdviceForUnsavedChanges();
    require(networkFileSystem("nfs4") && networkFileSystem("cifs") && networkFileSystem("fuse.sshfs")
            && !networkFileSystem("ext4") && !networkFileSystem("fuse.unknown"),
        "recognize network mounts");
    changeDrive();
    recoverJournal();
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
    require(QCoro::waitFor(database.loadHomePayloadAsync(QStringLiteral("missing"), 1)).isEmpty(),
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

    // These two accounts produce the very same eight-character scoped ID.
    const SeriesTrackScope a { QStringLiteral("c0111ded-first"), QStringLiteral("c0111ded:series/opaque:part") };
    const SeriesTrackScope b { QStringLiteral("c0111ded-second"), a.seriesId };
    const SeriesTrackScope unrelated { a.accountId, QStringLiteral("c0111ded:another-series") };
    const SeriesTrackPreference japanese { QStringLiteral("lang:ja"), 1, false };
    const SeriesTrackPreference english { QStringLiteral("lang:en"), 1, false };
    const SeriesTrackPreference forced { QStringLiteral("lang:en"), 1, true, "English SDH",
        SeriesTrackPreference::HearingImpaired };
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
    persisted.saveHomePayload(QStringLiteral("old-row"), 1, homePayload);
    require(QCoro::waitFor(persisted.loadHomePayloadAsync(QStringLiteral("old-row"), 1)) == homePayload,
        "a disposable row exists before the cache upgrade");
    persisted.shutdown();

    {
        QSqlDatabase old = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("old-row-seed"));
        old.setDatabaseName(databasePath);
        require(old.open(), "old row cache opens");
        QSqlQuery query(old);
        // What 0.11 and 0.12 leave behind: schema 3, its entry table filled.
        require(query.exec(QStringLiteral("CREATE TABLE cache_entries (namespace TEXT NOT NULL, key TEXT NOT NULL,"
                                          " value BLOB NOT NULL, updated_at INTEGER NOT NULL,"
                                          " accessed_at INTEGER NOT NULL, expires_at INTEGER,"
                                          " PRIMARY KEY(namespace, key))"))
                && query.exec(QStringLiteral("INSERT INTO cache_entries VALUES ('items', 'old', x'00', 1, 1, NULL)"))
                && query.exec(QStringLiteral("PRAGMA user_version = 3")),
            "seed the last release's cache");
        old.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("old-row-seed"));
    DatabaseManager upgraded;
    require(upgraded.initialize(databasePath), "old disposable rows rebuild");
    require(QCoro::waitFor(upgraded.loadHomePayloadAsync(QStringLiteral("old-row"), 1)).isEmpty(),
        "obsolete disposable rows must not survive a cache upgrade");
    require(QCoro::waitFor(upgraded.loadSettingAsync(QStringLiteral("batch/first"))) == QStringLiteral("one"),
        "discarding old rows preserves durable settings");
    requireLegacyAccount(upgraded, "discarding old rows preserves account credentials");
    require(QCoro::waitFor(upgraded.loadSeriesTrackPreferences(a)).subtitle == forced
            && QCoro::waitFor(upgraded.loadSeriesTrackPreferences(unrelated)).audio == english
            && QCoro::waitFor(upgraded.loadSeriesTrackPreferences(b)).subtitle == off,
        "series preferences survive database restart and disposable cache resets");
    upgraded.finishAccountRemoval(a.accountId, true, true);
    require(!QCoro::waitFor(upgraded.loadSeriesTrackPreferences(a)).subtitle
            && !QCoro::waitFor(upgraded.loadSeriesTrackPreferences(unrelated)).audio
            && QCoro::waitFor(upgraded.loadSeriesTrackPreferences(b)).subtitle == off,
        "account removal must erase all of that account's series and only that account's series");
    upgraded.finishAccountRemoval(b.accountId, true, true);
    require(!QCoro::waitFor(upgraded.loadSeriesTrackPreferences(b)).subtitle,
        "removing the last account clears its selection");
    upgraded.shutdown();
    {
        QSqlDatabase rebuilt = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("rebuilt-cache"));
        rebuilt.setDatabaseName(databasePath);
        require(rebuilt.open(), "rebuilt cache opens");
        QSqlQuery query(rebuilt);
        require(query.exec(QStringLiteral("SELECT count(*) FROM sqlite_master WHERE name = 'cache_entries'"))
                && query.next() && query.value(0).toInt() == 0,
            "the entry table nothing reads goes with the cache upgrade");
        rebuilt.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("rebuilt-cache"));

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

    // Damage the table's B-tree while leaving the schema intact. Startup
    // should avoid scanning it, then the first failing query must rebuild.
    {
        qint64 pageSize = 0;
        qint64 rootPage = 0;
        {
            QSqlDatabase seed = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("btree-seed"));
            seed.setDatabaseName(databasePath);
            require(seed.open(), "B-tree fault seed should open");
            QSqlQuery row(seed);
            require(row.exec(QStringLiteral("INSERT INTO home_payload VALUES ('damaged', 1, '{}', 0)")),
                "corrupt table should have a row reachable through its healthy key index");
            pageSize = scalar(seed, QStringLiteral("PRAGMA page_size"));
            rootPage = scalar(seed, QStringLiteral("SELECT rootpage FROM sqlite_master WHERE name = 'home_payload'"));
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
        require(QCoro::waitFor(lazyRecovery.loadHomePayloadAsync(QStringLiteral("damaged"), 1)).isEmpty(),
            "corrupt payload query should return a miss and rebuild");
        require(QDir(directory.path()).entryList({ QStringLiteral("cache.sqlite.corrupt-*") }, QDir::Files)
                != backupsBefore,
            "query-detected corruption should preserve a diagnostic backup");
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
    testRestoreLeavesTheBackupUntouched();
    testInterruptedMoveIsFinished();
    testPruneKeepsTheNewestHealthySet();
    testOlderSchemaStartsFresh();
    testSignedOutUpgraderStaysSignedOut();
    testAccountMarkerIsBackfilled();
    testCommitsAlwaysAnswer();
    testAccountMarkerSharesTheTransaction();
    testClashingMoveTakesAFreshStamp();
    testEnvironmentalErrorsLeaveStateAlone();
    return 0;
}
