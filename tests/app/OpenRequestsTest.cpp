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
#ifdef Q_OS_WIN
    const QString hardName = QStringLiteral("film #1 100%.mkv");
#else
    const QString hardName = QStringLiteral("a:b.mkv");
#endif
    const auto file = [&](const QString& name) { return QUrl::fromLocalFile(directory.filePath(name)); };
    for (const QString& name : { QStringLiteral("film one.mkv"), hardName })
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
    require(parse({ hardName }).urls == QList<QUrl> { file(hardName) }, "a file name keeps its literal punctuation");
#ifdef Q_OS_WIN
    for (const QString& path : { QStringLiteral(R"(C:\Videos\a.mkv)"), QStringLiteral("C:/Videos/a.mkv") })
        require(parse({ path }).urls == QList<QUrl> { QUrl::fromLocalFile(QStringLiteral("C:/Videos/a.mkv")) },
            "a drive letter is never read as a URL scheme");
#endif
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
    require(parse({ QStringLiteral("--"), QStringLiteral("{}") }).urls == QList<QUrl> { file(QStringLiteral("{}")) },
        "after -- a name that reads as launch parameters is still a file");
    require(parse({ QStringLiteral("--help") }).help && !parse({ QStringLiteral("film one.mkv") }).help,
        "help is an option");

    require(linkInText(QStringLiteral("Big film\nWatch https://media.example/a.mkv."))
            == QUrl(QStringLiteral("https://media.example/a.mkv")),
        "a shared link is found in the sentence around it");
    require(linkInText(QStringLiteral("ftp://media.example/a and https:// too")).isEmpty(),
        "text without a web link has none");

    // Any Android app can send anything to this one, past the manifest too.
    const QString package = QStringLiteral("com.example.player");
    const auto view = [&](const char *address, const char *type, bool granted) {
        return openableAddress({ false, QLatin1String(address), QLatin1String(type), granted }, package);
    };
    const auto share = [&](const char *text) {
        return openableAddress({ true, QLatin1String(text), QStringLiteral("text/plain"), true }, package);
    };
    require(view("content://media/external/video/media/7", "video/mp4", true)
                == QUrl(QStringLiteral("content://media/external/video/media/7"))
            && view("https://media.example/a", "Audio/MPEG", false) == QUrl(QStringLiteral("https://media.example/a"))
            && share("Watch https://media.example/a.mkv!") == QUrl(QStringLiteral("https://media.example/a.mkv")),
        "a lent media file, a media link and a shared link open");
    require(share("content://media/external/video/media/7").isEmpty()
            && share("file:///data/user/0/com.example.player/files/film.mkv").isEmpty()
            && share("/data/user/0/com.example.player/files/film.mkv").isEmpty(),
        "shared text names nothing on this device");
    require(view("file:///data/user/0/com.example.player/files/film.mkv", "video/mp4", true).isEmpty(),
        "another app opens no path");
    require(view("content://media/external/video/media/7", "video/mp4", false).isEmpty(),
        "a file that was not lent along stays closed");
    // Android looks at an address letter by letter. One that QUrl spells
    // differently is not the one whose loan Android looked at.
    for (const char *respelled : { "Content://media/external/video/media/7", "content://Media/external/video/media/7",
             "content://media/external/%76ideo/media/7", "content://10%40com.example.player/film.mkv",
             "content://com%2Eexample.player/film.mkv", "content:media/7", "content:///video/7" })
        require(view(respelled, "video/mp4", true).isEmpty(), respelled);
    require(!view("content://10@some_files.example/document/primary%3AFilm%20(2010).mkv", "video/mp4", true).isEmpty(),
        "an address QUrl leaves alone opens, whatever it holds");
    require(view("content://com.example.player.files/film.mkv", "video/mp4", true).isEmpty()
            && view("content://10@com.example.player/film.mkv", "video/mp4", true).isEmpty()
            && view("content://0@com.example.player.files/film.mkv", "video/mp4", true).isEmpty()
            && !view("content://com.example.playerstore/film.mkv", "video/mp4", true).isEmpty(),
        "another app opens none of this app's own files");
    require(view("https://media.example/", "text/html", false).isEmpty()
            && view("https://media.example/a", "", false).isEmpty()
            && view("content://media/external/images/media/7", "image/png", true).isEmpty()
            && view("video/mp4", "video/mp4", true).isEmpty(),
        "only what is said to be video or audio opens");
    for (const char *type : { "video/", "audio//bad", "video/ mp4", "video/mp4/x", "video/;codecs=x", "xvideo/mp4" })
        require(view("https://media.example/a", type, false).isEmpty(), type);
    for (const char *type : { "video/*", "audio/x-wav", "video/vnd.dlna.mpeg-tts", "video/mp4; codecs=\"avc1\"" })
        require(!view("https://media.example/a", type, false).isEmpty(), type);

    OpenRequests requests;
    int arrivals = 0;
    QObject::connect(&requests, &OpenRequests::arrived, &app, [&] { ++arrivals; });
    // Finder and iOS send one event per file.
    for (const QString& name : { QStringLiteral("film one.mkv"), hardName }) {
        QFileOpenEvent event(file(name));
        QCoreApplication::sendEvent(&app, &event);
    }
    require(requests.take().isEmpty(), "a request is not handed over in parts");
    waitFor(arrivals, 1, "files opened together arrive once");
    require(requests.take() == QVariantList { file(QStringLiteral("film one.mkv")), file(hardName) }
            && requests.take().isEmpty(),
        "they are handed over together, and once");
    return 0;
}
