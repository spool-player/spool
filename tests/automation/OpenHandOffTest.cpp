#include "automation/OpenHandOff.h"
#include "TestWait.h"

#include "TestMain.h"
#include "TestRequire.h"
#include "app/OpenRequests.h"
#include "automation/LocalCommandServer.h"
#include "automation/LocalControlProtocol.h"
#include "common/FileLock.h"
#include "platform/NativeAppWindow.h"

#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QQuickWindow>
#include <QSemaphore>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <memory>

using namespace Spool;
using namespace std::chrono_literals;
using SpoolTests::require;

SPOOL_TEST_MAIN("open-hand-off")
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    QTemporaryDir data;
    QTemporaryDir otherData;
    require(data.isValid() && otherData.isValid(), "private data directories");
    qputenv("SPOOL_DATA_HOME", data.path().toUtf8());
#ifdef Q_OS_UNIX
    QTemporaryDir runtime(QStringLiteral("/tmp/spool-open-XXXXXX"));
    require(runtime.isValid(), "short private socket runtime");
    qputenv("XDG_RUNTIME_DIR", runtime.path().toUtf8());
#endif

    OpenRequests requests;
    QList<QVariantList> received;
    const auto intake = QObject::connect(&requests, &OpenRequests::arrived, &app, [&] {
        // The first window is still coming up. Its shell takes the files
        // after the ordinary command deadline, while the server runs.
        if (received.isEmpty())
            QTimer::singleShot(LocalControl::RequestTimeoutMs + 1000, &app, [&] { received.append(requests.take()); });
        else
            received.append(requests.take());
    });
    NativeAppWindow window(QStringLiteral("spool.open.unit"));
    LocalCommandServer server(nullptr, nullptr, &window, nullptr, nullptr, &requests);

    // A second launch is another process; here it is another thread, while the
    // running app keeps its event loop.
    const auto runClient = [](QThread *thread) {
        QEventLoop loop;
        QObject::connect(thread, &QThread::finished, &loop, &QEventLoop::quit);
        thread->start();
        if (!thread->isFinished())
            loop.exec();
        thread->wait();
    };
    const auto launch = [&](const QList<QUrl>& urls, const QString& directory, std::chrono::milliseconds wait) {
        HandOff outcome = HandOff::Unreachable;
        std::unique_ptr<InstanceLock> lock;
        const std::unique_ptr<QThread> second(
            QThread::create([&] { outcome = handOffOpenRequest(urls, directory, lock, wait); }));
        runClient(second.get());
        return outcome;
    };
    const auto settle = [&](qsizetype expected) {
        QElapsedTimer clock;
        clock.start();
        SpoolTests::waitForEvent([&] { return received.size() >= expected; }, 5000);
        const auto left = 200 - clock.elapsed();
        if (left > 0)
            SpoolTests::turn(left);
        return received.size() == expected;
    };
    const QList<QUrl> film { QUrl(QStringLiteral("file:///media/a%20film.mkv")),
        QUrl(QStringLiteral("https://media.example/b.mkv?t=%2F")) };
    const QVariantList filmReceived { film.at(0), film.at(1) };

    const auto leaveLock = [](const QString& path, const QByteArray& contents) {
        QFile file(path);
        require(file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size(), "leave a lock behind");
    };
    const QString runningPath = data.filePath(QStringLiteral("running.lock"));
    for (const auto& contents : { QByteArray("2147483647\nspool\nprevious-host\n"),
             QByteArray::number(QCoreApplication::applicationPid()) + "\nspool\nprevious-host\n", QByteArray(),
             QByteArray("broken") }) {
        leaveLock(runningPath, contents);
        require(launch(film, data.path(), 0ms) == HandOff::OpenHere,
            "a dead owner, reused PID or unreadable owner record cannot keep a film out");
    }
    require(QFile::remove(runningPath) && QDir().mkdir(runningPath), "make the profile lock unavailable");
    {
        std::unique_ptr<InstanceLock> owner;
        require(handOffOpenRequest(film, data.path(), owner, 0ms) == HandOff::OpenHere && owner
                && launch(film, data.path(), 0ms) == HandOff::Unreachable,
            "a profile without a usable lock still admits exactly one player");
        require(QDir().rmdir(runningPath), "restore the profile lock path");
        require(launch(film, data.path(), 0ms) == HandOff::Unreachable,
            "a folder that can lock again still has the same owner");
    }

    std::unique_ptr<InstanceLock> first;
    require(handOffOpenRequest(film, data.path(), first, 0ms) == HandOff::OpenHere && first,
        "the first launch on a data directory opens its own files");
    require(launch({}, data.path(), 0ms) == HandOff::OpenHere, "a launch with nothing to open still starts");
    require(launch(film, data.path(), 100ms) == HandOff::Unreachable,
        "an app that cannot be asked never gets a second player on its database");

    QString error;
    const QDir registry(LocalControl::directory(&error));
    leaveLock(registry.filePath(QStringLiteral("open-unit.lock")), "2147483647\nspool\nprevious-host\n");
    QTimer::singleShot(200ms, &app, [&] { require(server.start("open-unit", &error), "command server starts"); });
    require(launch(film, data.path(), 10s) == HandOff::Delivered && settle(1) && received.last() == filmReceived,
        "a launch while the app still starts waits for it, and its files arrive once and unchanged");

    QList<QUrl> many;
    QVariantList manyReceived;
    for (int index = 0; index < 250; ++index) {
        many.append(QUrl::fromLocalFile(QStringLiteral("/media/%1/%2.flac").arg(QString(400, u'x')).arg(index)));
        manyReceived.append(many.last());
    }
    require(launch(many, data.path(), 0ms) == HandOff::Delivered && settle(2) && received.last() == manyReceived,
        "more files than one request frame holds still open as one request");

    // All of a request opens or none of it: the sender says so.
    require(launch({ film.first(),
                       QUrl(QStringLiteral("https://media.example/") + QString(LocalControl::MaxRequestBytes, u'x')) },
                data.path(), 0ms)
                != HandOff::Delivered
            && launch(film, data.path(), 0ms) == HandOff::Delivered && settle(3) && received.last() == filmReceived,
        "a request too large to send leaves nothing behind for the next one");
    {
        const QDir local(
            QDir(QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation)).filePath("spool-locks"));
        const auto files = [&] { return registry.entryList(QDir::Files) + local.entryList(QDir::Files); };
        const auto before = files();
        LocalCommandServer unnamed(nullptr, nullptr, &window, nullptr, nullptr, &requests);
        require(unnamed.start({}, &error) && files().size() > before.size(), "a window gets a name of its own");
        unnamed.stop();
        require(files() == before, "a name used once leaves no lock files behind");

        QSemaphore looking;
        const std::unique_ptr<QThread> look(QThread::create([&] {
            InstanceLock lock(registry.filePath(QStringLiteral("looked-at.lock")));
            require(lock.take() == FileLock::State::Mine, "another launch looks at a name left by a crash");
            looking.release();
            QThread::msleep(100);
        }));
        look->start();
        looking.acquire();
        LocalCommandServer named(nullptr, nullptr, &window, nullptr, nullptr, &requests);
        require(named.start("looked-at", &error), "a look at its name does not stop a starting window");
        look->wait();
    }
    LocalCommandServer duplicate(nullptr, nullptr, &window, nullptr, nullptr, &requests);
    require(!duplicate.start("open-unit", &error) && error.contains("already in use"),
        "a live command name stays reserved");
    const QJsonObject running
        = LocalControl::readDescriptor(registry.filePath(registry.entryList({ QStringLiteral("*.json") }).value(0)));
    for (const QJsonValue& bad : { QJsonValue(7), QJsonValue(QString()), QJsonValue(QStringLiteral("http://[")) }) {
        QJsonObject reply;
        const std::unique_ptr<QThread> client(QThread::create([&] {
            reply = LocalControl::request(running, QStringLiteral("open-urls"),
                { { QStringLiteral("urls"), QJsonArray { film.first().toString(), bad } } });
        }));
        runClient(client.get());
        require(reply.contains(QStringLiteral("error")) && !reply.value(QStringLiteral("ok")).toBool() && settle(3),
            "a request with an entry that is no address is refused whole");
    }

    require(launch(film, otherData.path(), 0ms) == HandOff::OpenHere && settle(3),
        "a launch with another data directory is another app");
    // Close just before the shell can take the incoming files. A nested
    // event loop during playback teardown can still serve a second socket.
    QObject::disconnect(intake);
    bool closing = false;
    QObject::connect(&window, &NativeAppWindow::closeRequested, &app, [&] {
        closing = true;
        require(!registry.exists(running.value(QStringLiteral("instance")).toString() + QStringLiteral(".json")),
            "the command server is unpublished before shutdown can process events");
    });
    QObject::connect(&requests, &OpenRequests::arrived, &app, [&] { emit window.closeRequested(); });
    QObject::connect(&window, &NativeAppWindow::closeRequested, &app, [&] { first.reset(); });
    const auto interrupted = launch(film, data.path(), 10s);
    require(interrupted == HandOff::OpenHere && closing && requests.take().isEmpty(),
        "a launch gets no success until the shell has taken its files");
    require(launch(film, data.path(), 0ms) == HandOff::OpenHere, "a closed app does not receive files");

    // Not contention: the lock file cannot exist below a file.
    const QString unlockable = data.filePath(QStringLiteral("not-a-directory"));
    require(QFile(unlockable).open(QIODevice::WriteOnly), "a file stands where the data directory should be");
    require(launch(film, unlockable, 0ms) != HandOff::OpenHere,
        "without the lock, a second player on the same database cannot be ruled out");
    require(launch({}, unlockable, 0ms) == HandOff::OpenHere, "start-up reports an unusable data directory itself");
    return 0;
}
