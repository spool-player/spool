#include "cache/DatabaseManager.h"
#include "platform/CredentialStore.h"

#include "DurableStateFixture.h"
#include "TestMain.h"
#include "TestRequire.h"

#include "SyscallFault.h"

#include <QCoreApplication>

#include <cerrno>
#include <exception>

using namespace Spool;
using namespace SpoolTests::DurableState;
using SpoolTests::require;

// A disk that fails reads: SQLite reports SQLITE_IOERR, which says nothing
// about the bytes. The file stays where and as it is, nothing is saved this
// session, and the session says so.
SPOOL_TEST_MAIN("database-io-error")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "I/O error directory should exist");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    const QString cachePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString statePath = directory.filePath(QStringLiteral("state.sqlite"));
    const QString accountId = QStringLiteral("io-error-account");
    seedSignedInState(cachePath, accountId);
    const QByteArray before = fileBytes(statePath);

    // SQLite reads pages with pread64; QFile and the log use read and write.
    SpoolTests::SyscallFault::fail(__NR_pread64, EIO, 0);
    DatabaseManager failing;
    NoticeRecorder recorder(failing);
    require(failing.initialize(cachePath), "a failing disk should not block startup");
    QCoro::waitFor(failing.schemaVersionAsync());
    QCoreApplication::processEvents();
    const QString notice
        = QStringLiteral("Spool could not open its saved data and will not save changes. Restart to try again.");
    require(recorder.notice == notice && failing.unsavedReason() == notice,
        "an I/O error should tell the user nothing is saved");
    QString refused;
    try {
        QCoro::waitFor(failing.saveSettings({ { QStringLiteral("io/error"), QStringLiteral("unsaved") } }));
    } catch (const std::exception& error) {
        refused = QString::fromUtf8(error.what());
    }
    require(refused == notice, "a settings save in that session should fail with the reason");
    failing.shutdown();

    require(fileBytes(statePath) == before, "an I/O error must leave the durable state byte for byte unchanged");
    require(stateBackups(directory).isEmpty(), "an I/O error must not be mistaken for corruption");
    require(
        CredentialStore::load(accountId) == credentialFor(accountId), "an I/O error must leave credentials untouched");
    return 0;
}
