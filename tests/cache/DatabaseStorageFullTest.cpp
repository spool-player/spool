#include "cache/DatabaseManager.h"
#include "platform/CredentialStore.h"

#include "DurableStateFixture.h"
#include "TestMain.h"
#include "TestRequire.h"

#include "SyscallFault.h"

#include <QCoreApplication>
#include <QFileInfo>

#include <cerrno>

using namespace Spool;
using namespace SpoolTests::DurableState;
using SpoolTests::require;

namespace {

// From here on the kernel answers every pwrite64 of more than one byte with
// ENOSPC. That is how SQLite writes pages, WAL headers and frames, while it
// grows the WAL index one byte per page: a nearly full partition, as on the
// TV, which had room for the index but not for the next frame.
void fillTheVolumeForSqlite()
{
    SpoolTests::SyscallFault::fail(__NR_pwrite64, ENOSPC, 1);
}

QByteArray fileOrNothing(const QString& path)
{
    return QFileInfo::exists(path) ? fileBytes(path) : QByteArray();
}

} // namespace

// The TV incident: with the partition full, the first write failed with
// SQLITE_FULL and the healthy database was set aside as corrupt, WAL deleted.
// Here the volume first fills while a session runs, then stays full for the
// next launch.
SPOOL_TEST_MAIN("database-storage-full")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "storage-full directory should exist");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    const QString walPath = statePath + QStringLiteral("-wal");
    const QString accountId = QStringLiteral("storage-full-account");
    const QString storageFull = QStringLiteral("Storage is full. Spool could not save; free space and restart.");
    seedSignedInState(cachePath, accountId);

    {
        DatabaseManager session;
        NoticeRecorder recorder(session);
        require(session.initialize(cachePath), "the session should open with room to save");
        QCoro::waitFor(session.saveSettings({ { QStringLiteral("storage/before"), QStringLiteral("saved") } }));
        require(session.unsavedReason().isEmpty(), "the session saves while there is room");
        const QByteArray mainBefore = fileBytes(statePath);
        const QByteArray walBefore = fileOrNothing(walPath);

        fillTheVolumeForSqlite();
        require(!session.commitSetting(QString(ProviderAccountsKey), QStringLiteral(R"({"format":2,"accounts":[]})"))
                    .result(),
            "an account list the full disk refused must be reported as not saved");
        QCoreApplication::processEvents();
        require(session.unsavedReason() == storageFull && recorder.notice == storageFull,
            "the first write a full disk refuses must stop the session saving, and say what to do");
        bool refused = false;
        try {
            QCoro::waitFor(session.saveSettings({ { QStringLiteral("storage/after"), QStringLiteral("unsaved") } }));
        } catch (const std::exception& error) {
            refused = QString::fromUtf8(error.what()) == storageFull;
        }
        require(refused, "a later save must fail with the same reason");
        require(QCoro::waitFor(session.loadSettingAsync(QString(ProviderAccountsKey))) == accountsJson(accountId),
            "the session keeps reading the account list it last saved");
        session.shutdown();
        require(fileBytes(statePath) == mainBefore && fileOrNothing(walPath) == walBefore,
            "a write the full disk refused must leave the durable state as it was");
    }
    const QByteArray before = fileBytes(statePath);

    DatabaseManager full;
    NoticeRecorder recorder(full);
    require(full.initialize(cachePath), "a full disk should not block startup");
    require(QCoro::waitFor(full.loadSettingAsync(QString(ProviderAccountsKey))) == accountsJson(accountId),
        "a full disk must keep the accounts readable for the session");
    QCoreApplication::processEvents();
    require(recorder.notice == storageFull, "a full disk should tell the user what to do");
    require(full.unsavedReason() == recorder.notice, "a full disk should mark the session as saving nothing");
    // A write made during the session must not reach the file either.
    full.saveSetting(QStringLiteral("storage/full"), QStringLiteral("unsaved"));
    full.shutdown();

    require(fileBytes(statePath) == before, "a full disk must leave the durable state byte for byte unchanged");
    require(stateBackups(directory).isEmpty(), "a full disk must not be mistaken for corruption");
    require(
        CredentialStore::load(accountId) == credentialFor(accountId), "a full disk must leave credentials untouched");
    return 0;
}
