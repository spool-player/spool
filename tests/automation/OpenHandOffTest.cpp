#include "automation/OpenHandOff.h"
#include "TestWait.h"

#include "TestMain.h"
#include "TestRequire.h"
#include "app/OpenRequests.h"
#include "automation/LocalCommandServer.h"
#include "automation/LocalControlProtocol.h"
#include "platform/NativeAppWindow.h"

#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QLockFile>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QThread>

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
    const auto intake
        = QObject::connect(&requests, &OpenRequests::arrived, &app, [&] { received.append(requests.take()); });
    NativeAppWindow window(QStringLiteral("spool.open.unit"));
    LocalCommandServer server(nullptr, nullptr, &window, nullptr, nullptr, &requests);

    // A second launch is another process; here it is another thread, while the
    // running app keeps its event loop.
    const auto runClient = [](QThread *thread, const std::function<void()>& meanwhile = {}) {
        QEventLoop loop;
        QObject::connect(thread, &QThread::finished, &loop, &QEventLoop::quit);
        thread->start();
        if (meanwhile)
            meanwhile();
        if (!thread->isFinished())
            loop.exec();
        thread->wait();
    };
    const auto launch = [&](const QList<QUrl>& urls, const QString& directory, std::chrono::milliseconds wait,
                            const std::function<void()>& meanwhile = {}) {
        HandOff outcome = HandOff::Unreachable;
        std::unique_ptr<QLockFile> lock;
        const std::unique_ptr<QThread> second(
            QThread::create([&] { outcome = handOffOpenRequest(urls, directory, lock, wait); }));
        runClient(second.get(), meanwhile);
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

    std::unique_ptr<QLockFile> first;
    require(handOffOpenRequest(film, data.path(), first, 0ms) == HandOff::OpenHere && first,
        "the first launch on a data directory opens its own files");
    require(launch({}, data.path(), 0ms) == HandOff::OpenHere, "a launch with nothing to open still starts");
    require(launch(film, data.path(), 100ms) == HandOff::Unreachable,
        "an app that cannot be asked never gets a second player on its database");

    QString error;
    require(launch(film, data.path(), 10s, [&] { require(server.start({}, &error), "command server starts"); })
                == HandOff::Delivered
            && settle(1) && received.last() == filmReceived,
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
    const QDir registry(LocalControl::directory(&error));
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
    const auto interrupted = launch(film, data.path(), 0ms);
    require(interrupted != HandOff::Delivered && closing && requests.take().isEmpty(),
        "a launch gets no success until the shell has taken its files");
    first.reset();
    require(launch(film, data.path(), 0ms) == HandOff::OpenHere, "a closed app does not receive files");

    // Not contention: the lock file cannot exist below a file.
    const QString unlockable = data.filePath(QStringLiteral("not-a-directory"));
    require(QFile(unlockable).open(QIODevice::WriteOnly), "a file stands where the data directory should be");
    require(launch(film, unlockable, 0ms) != HandOff::OpenHere,
        "without the lock, a second player on the same database cannot be ruled out");
    require(launch({}, unlockable, 0ms) == HandOff::OpenHere, "start-up reports an unusable data directory itself");
    return 0;
}
