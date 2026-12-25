#include "../CredentialStore.h"
#include "../common/CredentialStoreFileBackend.h"

#include <QDebug>
#include <QProcess>

namespace Spool::CredentialStore {
namespace {

    struct SecretResult {
        bool success = false;
        QByteArray output;
        // It ran and named no error. `clear` fails like that when nothing is stored.
        bool quiet = false;
    };

    SecretResult runSecretTool(const QStringList& arguments, const QByteArray& input = {})
    {
        QProcess process;
        process.setProgram(QStringLiteral("secret-tool"));
        process.setArguments(arguments);
        process.start();
        if (!process.waitForStarted(3000)) {
            qWarning() << "credential store: secret-tool could not start; check the Linux runtime prerequisites";
            return {};
        }
        if (!input.isEmpty()) {
            process.write(input);
            process.closeWriteChannel();
        }
        if (!process.waitForFinished(10000)) {
            qWarning() << "credential store: secret-tool timed out";
            process.kill();
            process.waitForFinished();
            return {};
        }
        const bool ran = process.exitStatus() == QProcess::NormalExit;
        return { ran && process.exitCode() == 0, process.readAllStandardOutput(),
            ran && process.readAllStandardError().isEmpty() };
    }

    QStringList attributes(const QString& profileId)
    {
        return { QStringLiteral("application"), QStringLiteral("spool"), QStringLiteral("profile"), profileId };
    }

} // namespace

QString load(const QString& profileId)
{
    if (profileId.isEmpty())
        return {};
    if (FileBackend::enabled())
        return FileBackend::load(profileId);
    const SecretResult result = runSecretTool(QStringList { QStringLiteral("lookup") } + attributes(profileId));
    return result.success ? QString::fromUtf8(result.output).trimmed() : QString();
}

bool save(const QString& profileId, const QString& accessToken)
{
    if (profileId.isEmpty() || accessToken.isEmpty())
        return false;
    if (FileBackend::enabled())
        return FileBackend::save(profileId, accessToken);
    return runSecretTool(
        QStringList { QStringLiteral("store"), QStringLiteral("--label=Spool") } + attributes(profileId),
        accessToken.toUtf8())
        .success;
}

bool remove(const QString& profileId)
{
    if (profileId.isEmpty())
        return true;
    if (FileBackend::enabled())
        return FileBackend::remove(profileId);
    const SecretResult result = runSecretTool(QStringList { QStringLiteral("clear") } + attributes(profileId));
    return result.success || result.quiet;
}

void clear()
{
    if (FileBackend::enabled()) {
        FileBackend::clear();
        return;
    }
    runSecretTool({ QStringLiteral("clear"), QStringLiteral("application"), QStringLiteral("spool") });
}

} // namespace Spool::CredentialStore
