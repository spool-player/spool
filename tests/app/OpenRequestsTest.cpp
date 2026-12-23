#include "app/OpenRequests.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileOpenEvent>
#include <QTemporaryDir>

using namespace Spool;

namespace {

using SpoolTests::require;

void waitFor(const int& count, int expected, const char *message)
{
    QElapsedTimer deadline;
    deadline.start();
    while (count < expected && deadline.elapsed() < 5000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    require(count == expected, message);
}

} // namespace

SPOOL_TEST_MAIN("open-requests")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "fixture directory");
    const auto file = [&](const QString& name) { return QUrl::fromLocalFile(directory.filePath(name)); };
    for (const QString& name : { QStringLiteral("film one.mkv"), QStringLiteral("a:b.mkv") })
        require(QFile(directory.filePath(name)).open(QIODevice::WriteOnly), "media fixture");
    const auto parse = [&](const QStringList& arguments) {
        return parseOpenArguments(QStringList { QStringLiteral("spool") } + arguments, directory.path());
    };

    require(parse({ QStringLiteral("film one.mkv"), QStringLiteral("https://media.example/a.mkv?t=1") }).urls
            == QList<QUrl> { file(QStringLiteral("film one.mkv")),
                QUrl(QStringLiteral("https://media.example/a.mkv?t=1")) },
        "files and links are media, in the order given");
    require(parse({ file(QStringLiteral("film one.mkv")).toString(QUrl::FullyEncoded) }).urls
            == QList<QUrl> { file(QStringLiteral("film one.mkv")) },
        "a file manager's file URL names the same file as its path");
    require(parse({ QStringLiteral("a:b.mkv") }).urls == QList<QUrl> { file(QStringLiteral("a:b.mkv")) },
        "a file on disk is never read as a URL scheme");
    require(parse({ QStringLiteral("nonsense") }).urls == QList<QUrl> { file(QStringLiteral("nonsense")) },
        "a name that does not exist reaches the shell, which says so");
    require(parse({ QStringLiteral("ftp://media.example/a.mkv") }).urls
            == QList<QUrl> { QUrl(QStringLiteral("ftp://media.example/a.mkv")) },
        "an address Spool cannot open is not mistaken for a file");

    require(parse({ QStringLiteral(R"({"params":{"SPOOL_AUTOMATION_PORT":"0"}})"), QStringLiteral("--no-local-control"),
                      QStringLiteral("--data-dir"), QStringLiteral("film one.mkv"), QStringLiteral("--play"),
                      QStringLiteral("item"), QStringLiteral("--instance=name"), QStringLiteral("-platform"),
                      QStringLiteral("offscreen") })
                .urls.isEmpty(),
        "launch parameters, options and their values keep their meaning");
    require(parse({ QStringLiteral("--"), QStringLiteral("--help") }).urls
            == QList<QUrl> { file(QStringLiteral("--help")) },
        "everything after -- is a file");
    require(parse({ QStringLiteral("--help") }).help && !parse({ QStringLiteral("film one.mkv") }).help,
        "help is an option");

    require(linkInText(QStringLiteral("Big film\nWatch https://media.example/a.mkv."))
            == QUrl(QStringLiteral("https://media.example/a.mkv")),
        "a shared link is found in the sentence around it");
    require(linkInText(QStringLiteral("ftp://media.example/a and https:// too")).isEmpty(),
        "text without a web link has none");

    OpenRequests requests;
    int arrivals = 0;
    QObject::connect(&requests, &OpenRequests::arrived, &app, [&] { ++arrivals; });
    // Finder and iOS send one event per file.
    for (const QString& name : { QStringLiteral("film one.mkv"), QStringLiteral("a:b.mkv") }) {
        QFileOpenEvent event(file(name));
        QCoreApplication::sendEvent(&app, &event);
    }
    require(requests.take().isEmpty(), "a request is not handed over in parts");
    waitFor(arrivals, 1, "files opened together arrive once");
    require(requests.take() == QVariantList { file(QStringLiteral("film one.mkv")), file(QStringLiteral("a:b.mkv")) }
            && requests.take().isEmpty(),
        "they are handed over together, and once");
    return 0;
}
