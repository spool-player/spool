#include "cache/DatabaseManager.h"
#include "platform/CredentialStore.h"

#include "DurableStateFixture.h"
#include "TestMain.h"
#include "TestRequire.h"

#include "SyscallFault.h"

#include <QCoreApplication>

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

} // namespace

// The TV incident: with the partition full, the first write failed with
// SQLITE_FULL and the healthy database was set aside as corrupt, WAL deleted.
SPOOL_TEST_MAIN("database-storage-full")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "storage-full directory should exist");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    const QString accountId = QStringLiteral("storage-full-account");
    seedSignedInState(cachePath, accountId);
    const QByteArray before = fileBytes(statePath);

    fillTheVolumeForSqlite();
    DatabaseManager full;
    NoticeRecorder recorder(full);
    require(full.initialize(cachePath), "a full disk should not block startup");
    require(QCoro::waitFor(full.loadSettingAsync(QString(ProviderAccountsKey))) == accountsJson(accountId),
        "a full disk must keep the accounts readable for the session");
    QCoreApplication::processEvents();
    require(recorder.notice == QStringLiteral("Storage is full. Spool could not save; free space and restart."),
        "a full disk should tell the user what to do");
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
