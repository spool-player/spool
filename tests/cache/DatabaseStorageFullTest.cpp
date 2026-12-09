#include "cache/DatabaseManager.h"
#include "platform/CredentialStore.h"

#include "DurableStateFixture.h"
#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QtEndian>

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <iterator>

using namespace Spool;
using namespace SpoolTests::DurableState;
using SpoolTests::require;

namespace {

#if defined(__x86_64__)
constexpr __u32 kAuditArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr __u32 kAuditArch = AUDIT_ARCH_AARCH64;
#else
#error "database-storage-full needs the seccomp audit architecture of this CPU"
#endif

// From here on the kernel answers every pwrite64 of more than one byte with
// ENOSPC. That is how SQLite writes pages, WAL headers and frames, while it
// grows the WAL index one byte per page: a nearly full partition, as on the
// TV, which had room for the index but not for the next frame. Logging and
// ordinary file writes (write(2)) carry on. A filter cannot be removed,
// which is why this scenario is a selector, and a process, of its own.
void fillTheVolumeForSqlite()
{
    constexpr auto countLowWord = offsetof(seccomp_data, args) + 2 * sizeof(__u64);
    static_assert(Q_BYTE_ORDER == Q_LITTLE_ENDIAN, "the count's low word is read first");
    sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kAuditArch, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_pwrite64, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, countLowWord),
        BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, 1, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (ENOSPC & SECCOMP_RET_DATA)),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    sock_fprog program { static_cast<unsigned short>(std::size(filter)), filter };
    require(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0, "no_new_privs should be settable");
    require(syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program) == 0,
        "the ENOSPC filter should install");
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
    // A write made during the session must not reach the file either.
    full.saveSetting(QStringLiteral("storage/full"), QStringLiteral("unsaved"));
    full.shutdown();

    require(fileBytes(statePath) == before, "a full disk must leave the durable state byte for byte unchanged");
    require(stateBackups(directory).isEmpty(), "a full disk must not be mistaken for corruption");
    require(
        CredentialStore::load(accountId) == credentialFor(accountId), "a full disk must leave credentials untouched");
    return 0;
}
