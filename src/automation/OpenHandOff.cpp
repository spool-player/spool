#include "OpenHandOff.h"

#include "LocalControlProtocol.h"

#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QLockFile>
#include <QThread>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace Spool {

using namespace std::chrono_literals;

namespace {

    // The published descriptor of the live app on this data directory.
    QJsonObject runningApp(const QString& dataDirectory)
    {
        QString error;
        const QDir registry(LocalControl::directory(&error));
        if (!error.isEmpty())
            return {};
        const QString key = LocalControl::dataDirectoryKey(dataDirectory);
        for (const QString& name : registry.entryList({ QStringLiteral("*.json") }, QDir::Files)) {
            const QJsonObject descriptor = LocalControl::readDescriptor(registry.filePath(name));
            if (descriptor.isEmpty() || descriptor.value(QStringLiteral("dataDirectory")).toString() != key)
                continue;
            // A crash leaves the descriptor behind, but not its lock.
            QLockFile instance(
                registry.filePath(descriptor.value(QStringLiteral("instance")).toString() + QStringLiteral(".lock")));
            instance.setStaleLockTime(0ms);
            if (!instance.tryLock(0ms) && instance.error() == QLockFile::LockFailedError)
                return descriptor;
        }
        return {};
    }

    enum class Reply { Accepted, Gone, Failed };

    Reply send(const QJsonObject& app, const QList<QUrl>& urls)
    {
        // Paths can outgrow one request frame, so they go a few at a time.
        constexpr qsizetype BatchBytes = LocalControl::MaxRequestBytes / 2;
        for (qsizetype next = 0; next < urls.size();) {
            QJsonArray batch;
            for (qsizetype bytes = 0; next < urls.size(); ++next) {
                const QByteArray url = urls.at(next).toEncoded();
                bytes += url.size() + 3;
                if (!batch.isEmpty() && bytes > BatchBytes)
                    break;
                batch.append(QString::fromLatin1(url));
            }
            const bool first = next == batch.size();
            const QJsonObject reply = LocalControl::request(app, QStringLiteral("open-urls"),
                { { QStringLiteral("urls"), batch }, { QStringLiteral("more"), next < urls.size() },
                    { QStringLiteral("activationToken"), qEnvironmentVariable("XDG_ACTIVATION_TOKEN") } });
            if (reply.value(QStringLiteral("ok")).toBool())
                continue;
            const QString code
                = reply.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toString();
            // Closing down: nothing was opened, so it is safe to look again.
            return first && (code == QLatin1String("unavailable") || code == QLatin1String("closed")) ? Reply::Gone
                                                                                                      : Reply::Failed;
        }
        return Reply::Accepted;
    }

} // namespace

HandOff handOffOpenRequest(const QList<QUrl>& urls, const QString& dataDirectory, std::unique_ptr<QLockFile>& lock,
    std::chrono::milliseconds wait)
{
    QDir().mkpath(dataDirectory);
    auto candidate = std::make_unique<QLockFile>(QDir(dataDirectory).filePath(QStringLiteral("running.lock")));
    candidate->setStaleLockTime(0ms);
    QElapsedTimer clock;
    clock.start();
    while (true) {
        const QJsonObject app = urls.isEmpty() ? QJsonObject {} : runningApp(dataDirectory);
        if (!app.isEmpty()) {
#ifdef Q_OS_WIN
            // Windows only lets the process the viewer just started bring
            // another one's window forward.
            AllowSetForegroundWindow(DWORD(app.value(QStringLiteral("pid")).toInteger()));
#endif
            // The sockets need a thread with an event dispatcher, and there is
            // no application object yet: this process may still become the app.
            Reply reply = Reply::Failed;
            const std::unique_ptr<QThread> exchange(QThread::create([&] { reply = send(app, urls); }));
            exchange->start();
            exchange->wait();
            if (reply != Reply::Gone)
                return reply == Reply::Accepted ? HandOff::Delivered : HandOff::Unreachable;
        } else if (candidate->tryLock(0ms)) {
            lock = std::move(candidate);
            return HandOff::OpenHere;
        } else if (urls.isEmpty() || candidate->error() != QLockFile::LockFailedError) {
            // A second window was asked for, or the directory cannot hold a
            // lock; start-up reports an unusable data directory itself.
            return HandOff::OpenHere;
        }
        if (clock.durationElapsed() >= wait)
            return HandOff::Unreachable;
        QThread::sleep(50ms);
    }
}

} // namespace Spool
