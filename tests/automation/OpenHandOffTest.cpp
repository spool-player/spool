#include "automation/OpenHandOff.h"

#include "TestMain.h"
#include "TestRequire.h"
#include "app/OpenRequests.h"
#include "automation/LocalCommandServer.h"
#include "platform/NativeAppWindow.h"

#include <QDir>
#include <QElapsedTimer>
#include <QGuiApplication>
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
    QObject::connect(&requests, &OpenRequests::arrived, &app, [&] { received.append(requests.take()); });
    NativeAppWindow window(QStringLiteral("spool.open.unit"));
    LocalCommandServer server(nullptr, nullptr, &window, nullptr, nullptr, &requests);

    // A second launch is another process; here it is another thread, while the
    // running app keeps its event loop.
    const auto launch = [&](const QList<QUrl>& urls, const QString& directory, std::chrono::milliseconds wait,
                            const std::function<void()>& meanwhile = {}) {
        HandOff outcome = HandOff::Unreachable;
        std::unique_ptr<QLockFile> lock;
        const std::unique_ptr<QThread> second(
            QThread::create([&] { outcome = handOffOpenRequest(urls, directory, lock, wait); }));
        second->start();
        if (meanwhile)
            meanwhile();
        while (!second->isFinished())
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        return outcome;
    };
    const auto settle = [&](qsizetype expected) {
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < (received.size() < expected ? 5000 : 200))
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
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

    require(launch(film, otherData.path(), 0ms) == HandOff::OpenHere && settle(2),
        "a launch with another data directory is another app");
    server.stop();
    first.reset();
    require(launch(film, data.path(), 0ms) == HandOff::OpenHere, "a closed app does not receive files");
    return 0;
}
