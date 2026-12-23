#include "LocalControlProtocol.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QNetworkProxy>
#if QT_CONFIG(process)
#include <QProcess>
#endif
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QUuid>
#include <algorithm>
#include <type_traits>
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace Spool::LocalControl {
namespace {
    QString privateDirectory(const QString& base, QString *error)
    {
        if (base.isEmpty()) {
            *error = QStringLiteral("No user-local runtime directory is available");
            return {};
        }
        const QString path = QDir(base).filePath(QStringLiteral("spool-control"));
        if (!QFileInfo::exists(path) && !QDir().mkdir(path)) {
            *error = QStringLiteral("Cannot create the local control directory");
            return {};
        }
#ifdef Q_OS_UNIX
        struct stat info {};
        const QByteArray encoded = QFile::encodeName(path);
        if (lstat(encoded.constData(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != geteuid()
            || chmod(encoded.constData(), 0700) != 0) {
            *error = QStringLiteral("Local control directory is not a private owned directory");
            return {};
        }
#else
        if (QFileInfo(path).isSymLink() || !QFileInfo(path).isDir()) {
            *error = QStringLiteral("Local control directory is not a user directory");
            return {};
        }
#endif
        return path;
    }
}

QString directory(QString *error)
{
    QString base = qEnvironmentVariable("SPOOL_DATA_HOME");
    if (!base.isEmpty()) {
        if (!QDir::isAbsolutePath(base)) {
            *error = QStringLiteral("The explicit data directory must be absolute");
            return {};
        }
        base = QDir(base).filePath(QStringLiteral("runtime"));
        if (!QDir().mkpath(base)) {
            *error = QStringLiteral("Cannot create the explicit runtime directory");
            return {};
        }
    } else {
#ifdef SPOOL_WEBOS
        base = QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
                   .filePath(QStringLiteral("runtime"));
        if (!QDir().mkpath(base)) {
            *error = QStringLiteral("Cannot create the app runtime directory");
            return {};
        }
#else
#if defined(SPOOL_ANDROID) || defined(SPOOL_APPLE_MOBILE)
        base = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
#elif defined(Q_OS_UNIX)
        base = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
#else
        base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
#endif
#endif
    }
    return privateDirectory(base, error);
}

QString localEndpoint(const QString& registryDirectory, const QString& instance, QString *error)
{
    const QString root = QFileInfo(registryDirectory).canonicalFilePath();
    if (root.isEmpty() || !validInstance(instance)) {
        *error = QStringLiteral("Cannot resolve the control registry or instance identifier");
        return {};
    }
    QByteArray identity = root.toUtf8();
    identity.append('\0');
    identity.append(instance.toUtf8());
    const QString suffix
        = QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex().left(24));
#ifdef Q_OS_UNIX
    QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (!runtime.isEmpty()) {
        struct stat base {};
        if (!QDir::isAbsolutePath(runtime) || lstat(QFile::encodeName(runtime).constData(), &base) != 0
            || !S_ISDIR(base.st_mode) || base.st_uid != geteuid() || (base.st_mode & 0077) != 0) {
            *error = QStringLiteral("XDG_RUNTIME_DIR must be an absolute private owned directory");
            return {};
        }
    } else {
        runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    }
    const QString sockets = privateDirectory(runtime, error);
    if (sockets.isEmpty())
        return {};
    const QString endpoint = QDir(sockets).filePath(QStringLiteral("s-") + suffix);
    if (QFile::encodeName(endpoint).size() >= qsizetype(sizeof(sockaddr_un {}.sun_path))) {
        *error = QStringLiteral(
            "The OS user runtime directory is too long for a UNIX socket; use a shorter private runtime directory");
        return {};
    }
    return endpoint;
#else
    return QStringLiteral("spool-control-") + suffix;
#endif
}

QString dataDirectoryKey(const QString& path)
{
    const QString canonical = QFileInfo(path).canonicalFilePath();
    return canonical.isEmpty()
        ? QString()
        : QString::fromLatin1(QCryptographicHash::hash(canonical.toUtf8(), QCryptographicHash::Sha256).toHex());
}

bool validInstance(const QString& instance)
{
    static const QRegularExpression expression(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.-]{0,63}$"));
    return expression.match(instance).hasMatch();
}

bool privateFile(const QString& path)
{
#ifdef Q_OS_UNIX
    struct stat info {};
    const QByteArray encoded = QFile::encodeName(path);
    return lstat(encoded.constData(), &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == geteuid()
        && (info.st_mode & 0077) == 0;
#else
    return QFileInfo(path).isFile() && !QFileInfo(path).isSymLink();
#endif
}

QJsonObject readDescriptor(const QString& path)
{
    if (!privateFile(path))
        return {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 4096)
        return {};
    const QJsonObject result = QJsonDocument::fromJson(file.readAll()).object();
    const QString instance = result.value(QStringLiteral("instance")).toString();
    const QString endpoint = result.value(QStringLiteral("endpoint")).toString();
    const QString token = result.value(QStringLiteral("token")).toString();
    if (!validInstance(instance) || token.size() != 64 || endpoint.isEmpty() || endpoint.size() > 256)
        return {};
    if (result.value(QStringLiteral("transport")).toString() == QStringLiteral("tcp")) {
        const int port = result.value(QStringLiteral("port")).toInt();
        if (endpoint != QStringLiteral("127.0.0.1") || port < 1 || port > 65535)
            return {};
        return result;
    }
    if (result.contains(QStringLiteral("transport")))
        return {};
    QString error;
    const QString expected = localEndpoint(QFileInfo(path).absolutePath(), instance, &error);
#ifdef Q_OS_UNIX
    if (expected.isEmpty() || endpoint != expected)
        return {};
#else
    const QString prefix = expected + QLatin1Char('-');
    const QString nonce = endpoint.mid(prefix.size());
    if (expected.isEmpty() || !endpoint.startsWith(prefix) || nonce.size() != 32
        || std::any_of(nonce.cbegin(), nonce.cend(),
            [](QChar value) { return !((value >= '0' && value <= '9') || (value >= 'a' && value <= 'f')); }))
        return {};
#endif
    return result;
}

bool validSshHost(const QString& host)
{
    static const QRegularExpression expression(
        QStringLiteral("^(?:[A-Za-z0-9_][A-Za-z0-9_.-]*@)?[A-Za-z0-9][A-Za-z0-9_.-]{0,252}$"));
    return expression.match(host).hasMatch();
}

QByteArray sshExchange(const QString& host, const QString& command, const QByteArray& input, int timeoutMs,
    qsizetype maxBytes, QString *error, int forwardPort)
{
    if (!validSshHost(host)) {
        *error = QStringLiteral("Invalid SSH host; use [USER@]HOST without options or shell syntax");
        return {};
    }
#if QT_CONFIG(process)
    QElapsedTimer clock;
    clock.start();
    const auto remaining = [&] { return qMax(0, timeoutMs - int(clock.elapsed())); };
    QProcess process;
    process.setStandardErrorFile(QProcess::nullDevice());
    QStringList arguments { QStringLiteral("-F"), QStringLiteral("/dev/null"), QStringLiteral("-T"),
        QStringLiteral("-o"), QStringLiteral("BatchMode=yes"), QStringLiteral("-o"),
        QStringLiteral("StrictHostKeyChecking=yes"), QStringLiteral("-o"), QStringLiteral("ConnectTimeout=10"),
        QStringLiteral("-o"), QStringLiteral("ConnectionAttempts=1"), QStringLiteral("-o"),
        QStringLiteral("ServerAliveInterval=5"), QStringLiteral("-o"), QStringLiteral("ServerAliveCountMax=1"),
        QStringLiteral("-o"), QStringLiteral("ClearAllForwardings=yes"), QStringLiteral("-o"),
        QStringLiteral("ControlMaster=no"), QStringLiteral("-o"), QStringLiteral("ControlPath=none") };
    if (forwardPort > 0)
        arguments << QStringLiteral("-W") << QStringLiteral("127.0.0.1:%1").arg(forwardPort);
    arguments.append(host);
    if (!command.isEmpty())
        arguments.append(command);
    process.start(QStringLiteral("ssh"), arguments);
    if (!process.waitForStarted(remaining())) {
        *error = QStringLiteral("Cannot start SSH");
    } else if (process.write(input) != input.size()) {
        *error = QStringLiteral("Cannot send SSH input");
    } else {
        // Script execution needs EOF to finish reading the script. Forwarded
        // requests must not half-close TCP while an async operation is pending.
        bool inputClosed = forwardPort <= 0;
        if (inputClosed)
            process.closeWriteChannel();
        QByteArray output;
        while (true) {
            output += process.readAllStandardOutput();
            if (output.size() > maxBytes) {
                *error = QStringLiteral("SSH response exceeds the size limit");
                break;
            }
            if (!inputClosed && output.contains('\n')) {
                process.closeWriteChannel();
                inputClosed = true;
            }
            if (process.state() == QProcess::NotRunning) {
                if (process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0)
                    return output;
                *error = QStringLiteral(
                    "SSH failed; check trusted host key, noninteractive authentication and forwarding");
                break;
            }
            if (remaining() <= 0) {
                *error = QStringLiteral("SSH command timed out");
                break;
            }
            process.waitForReadyRead(remaining());
        }
    }
    if (process.state() != QProcess::NotRunning) {
        process.kill();
        process.waitForFinished(1000);
    }
    return {};
#else
    Q_UNUSED(command)
    Q_UNUSED(input)
    Q_UNUSED(timeoutMs)
    Q_UNUSED(maxBytes)
    Q_UNUSED(forwardPort)
    *error = QStringLiteral("SSH transport is unavailable on this platform");
    return {};
#endif
}

QJsonObject requestSsh(const QString& host, const QJsonObject& descriptor, const QString& command,
    const QJsonObject& arguments, int timeoutMs)
{
    const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const int port = descriptor.value(QStringLiteral("port")).toInt();
    if (descriptor.value(QStringLiteral("transport")).toString() != QStringLiteral("tcp")
        || descriptor.value(QStringLiteral("endpoint")).toString() != QStringLiteral("127.0.0.1") || port < 1
        || port > 65535 || descriptor.value(QStringLiteral("token")).toString().size() != 64)
        return failure(
            id, QStringLiteral("invalid_descriptor"), QStringLiteral("Remote control requires loopback TCP"));
    const QByteArray bytes
        = QJsonDocument(QJsonObject { { QStringLiteral("id"), id }, { QStringLiteral("command"), command },
                            { QStringLiteral("args"), arguments },
                            { QStringLiteral("token"), descriptor.value(QStringLiteral("token")) } })
              .toJson(QJsonDocument::Compact)
        + '\n';
    if (bytes.size() > MaxRequestBytes)
        return failure(id, QStringLiteral("request_too_large"), QStringLiteral("Request exceeds 64 KiB"));
    QString error;
    const QByteArray reply = sshExchange(host, {}, bytes, timeoutMs, MaxResponseBytes, &error, port);
    if (!error.isEmpty())
        return failure(id, QStringLiteral("ssh_failed"), error);
    QJsonParseError parseError;
    const QJsonObject result = QJsonDocument::fromJson(reply.trimmed(), &parseError).object();
    if (parseError.error != QJsonParseError::NoError || result.value(QStringLiteral("id")).toString() != id
        || !result.value(QStringLiteral("ok")).isBool())
        return failure(
            id, QStringLiteral("invalid_response"), QStringLiteral("Invalid response or mismatched request ID"));
    return result;
}

QJsonObject failure(const QString& id, const QString& code, const QString& message)
{
    return { { QStringLiteral("id"), id }, { QStringLiteral("ok"), false },
        { QStringLiteral("error"),
            QJsonObject { { QStringLiteral("code"), code }, { QStringLiteral("message"), message } } } };
}

QJsonObject request(const QJsonObject& descriptor, const QString& command, const QJsonObject& arguments, int timeoutMs)
{
    const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QJsonObject message { { QStringLiteral("id"), id }, { QStringLiteral("command"), command },
        { QStringLiteral("args"), arguments }, { QStringLiteral("token"), descriptor.value(QStringLiteral("token")) } };
    const QByteArray bytes = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    if (bytes.size() > MaxRequestBytes)
        return failure(id, QStringLiteral("request_too_large"), QStringLiteral("Request exceeds 64 KiB"));
    QElapsedTimer elapsed;
    elapsed.start();
    const auto remaining = [&] { return qMax(0, timeoutMs - int(elapsed.elapsed())); };
    const bool remote = descriptor.value(QStringLiteral("transport")).toString() == QStringLiteral("tcp");
    if (remote
        && (descriptor.value(QStringLiteral("endpoint")).toString() != QStringLiteral("127.0.0.1")
            || descriptor.value(QStringLiteral("port")).toInt() < 1
            || descriptor.value(QStringLiteral("port")).toInt() > 65535))
        return failure(id, QStringLiteral("invalid_descriptor"), QStringLiteral("TCP control must use IPv4 loopback"));
    const auto exchange = [&](auto& socket) -> QJsonObject {
        using Socket = std::remove_reference_t<decltype(socket)>;
        if (!socket.waitForConnected(remaining()))
            return failure(id, QStringLiteral("unavailable"), QStringLiteral("Instance is not reachable"));
        if (socket.write(bytes) != bytes.size())
            return failure(id, QStringLiteral("write_failed"), QStringLiteral("Could not send command"));
        while (socket.bytesToWrite() > 0) {
            if (remaining() <= 0)
                return failure(id, QStringLiteral("timeout"), QStringLiteral("Command write timed out"));
            // A peer can finish its reply and close while the wait processes
            // completion. The drained write buffer, not another notification,
            // determines whether the complete request has been sent.
            if (!socket.waitForBytesWritten(remaining()) && socket.bytesToWrite() > 0)
                return failure(id, QStringLiteral("timeout"), QStringLiteral("Command write timed out"));
        }
        QByteArray reply;
        while (true) {
            reply += socket.readAll();
            if (reply.size() > MaxResponseBytes)
                return failure(id, QStringLiteral("response_too_large"), QStringLiteral("Response exceeds 1 MiB"));
            if (reply.contains('\n'))
                break;
            if (remaining() <= 0)
                return failure(
                    id, QStringLiteral("timeout"), QStringLiteral("Instance did not complete command in time"));
            if (!socket.waitForReadyRead(remaining()) && socket.bytesAvailable() == 0) {
                // A peer that hung up before its newline will never answer:
                // the instance dropped the request or its process went away.
                // Only a peer still connected at the deadline is slow.
                if (socket.state() != Socket::ConnectedState)
                    return failure(id, QStringLiteral("closed"),
                        QStringLiteral("Instance closed the connection without a complete reply"));
                return failure(
                    id, QStringLiteral("timeout"), QStringLiteral("Instance did not complete command in time"));
            }
        }
        QJsonParseError parseError;
        const QJsonObject result = QJsonDocument::fromJson(reply.left(reply.indexOf('\n')), &parseError).object();
        if (parseError.error != QJsonParseError::NoError || result.value(QStringLiteral("id")).toString() != id
            || !result.value(QStringLiteral("ok")).isBool())
            return failure(
                id, QStringLiteral("invalid_response"), QStringLiteral("Invalid response or mismatched request ID"));
        return result;
    };
    if (remote) {
        QTcpSocket socket;
        socket.setProxy(QNetworkProxy::NoProxy);
        socket.setReadBufferSize(MaxResponseBytes + 1);
        socket.connectToHost(QHostAddress::LocalHost, quint16(descriptor.value(QStringLiteral("port")).toInt()));
        return exchange(socket);
    }
    QLocalSocket socket;
    socket.setReadBufferSize(MaxResponseBytes + 1);
    socket.connectToServer(descriptor.value(QStringLiteral("endpoint")).toString());
    return exchange(socket);
}
}
