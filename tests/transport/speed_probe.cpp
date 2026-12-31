// Runs Spool's speed test once against one address, without a window, sound
// or a profile. The request comes on standard input as one JSON object,
// {"url", "range", "headers", "insecure"}, so that no address or sign-in
// appears in a command line. It prints one JSON line each half second and one
// at the end. `--limit SECONDS` (30 unless given) and Ctrl+C end it early,
// with a last line that says so.
#include "provider/ScriptBridge.h"
#include "provider/SpeedTest.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>

#include <atomic>
#include <csignal>
#include <cstdio>

namespace {

std::atomic_bool interrupted = false;

void print(QVariantMap line)
{
    std::fputs(QJsonDocument(QJsonObject::fromVariantMap(line)).toJson(QJsonDocument::Compact).constData(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QStringList arguments = app.arguments();
    const qsizetype limitAt = arguments.indexOf(QStringLiteral("--limit"));
    const int limit = limitAt > 0 && limitAt + 1 < arguments.size() ? arguments[limitAt + 1].toInt() : 30;
    if (limit < 1 || limit > 120) {
        std::fputs("--limit takes 1 to 120 seconds\n", stderr);
        return 2;
    }
    QFile input;
    if (!input.open(stdin, QIODevice::ReadOnly))
        return 2;
    const QVariantMap options = QJsonDocument::fromJson(input.readAll()).object().toVariantMap();
    QNetworkAccessManager network;
    // A private test origin signs its own certificate.
    if (options.value(QStringLiteral("insecure")).toBool())
        QObject::connect(&network, &QNetworkAccessManager::sslErrors,
            [](QNetworkReply *reply, const QList<QSslError>&) { reply->ignoreSslErrors(); });
    Spool::ScriptAccess access;
    access.network = &network;
    access.origins = { QUrl(options.value(QStringLiteral("url")).toString())
            .adjusted(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment) };
    QElapsedTimer elapsed;
    elapsed.start();
    const auto end = [&elapsed](const QString& error, QVariantMap result) {
        result.remove(QStringLiteral("origin"));
        const qint64 about = result.value(QStringLiteral("about-bitrate")).toLongLong();
        result.insert(QStringLiteral("says"),
            !error.isEmpty() ? QStringLiteral("nothing")
                : about > 0  ? QStringLiteral("about")
                             : QStringLiteral("at least"));
        result.insert(QStringLiteral("error"), error);
        result.insert(QStringLiteral("seconds"), elapsed.nsecsElapsed() / 1e9);
        result.insert(QStringLiteral("end"), true);
        print(std::move(result));
        QCoreApplication::exit(error.isEmpty() ? 0 : 1);
    };
    auto *test = new Spool::SpeedTest(&access, end, &app);
    test->setProgress(print);
    // Stopping from outside aborts the transfers and keeps nothing.
    const auto stop = [&](const char *why) {
        if (!test)
            return;
        delete std::exchange(test, nullptr);
        end(QString::fromLatin1(why), {});
    };
    QTimer::singleShot(limit * 1000, &app, [&] { stop("time_limit"); });
    std::signal(SIGINT, [](int) { interrupted = true; });
    std::signal(SIGTERM, [](int) { interrupted = true; });
    QTimer watch;
    QObject::connect(&watch, &QTimer::timeout, &app, [&] {
        if (interrupted)
            stop("interrupted");
    });
    watch.start(100);
    QMetaObject::invokeMethod(&app, [&] { test->start(options); }, Qt::QueuedConnection);
    return app.exec();
}
