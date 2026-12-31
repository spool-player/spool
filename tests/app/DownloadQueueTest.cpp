#include "../media/MediaLengthFixture.h"
#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/DownloadManager.h"
#include "cache/DatabaseManager.h"
#include "common/DriveTask.h"
#include "common/StorageSpace.h"
#include "common/TlsTrust.h"
#include "platform/CredentialStore.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"
#include <QCoreApplication>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSemaphore>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslServer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <QtEndian>
#include <atomic>
#include <csignal>
#include <functional>
#include <memory>
#ifdef Q_OS_UNIX
#include <sys/resource.h>
#endif

// A queue left alone for a night: questions, a server that is away for a
// while, a full drive. The provider only passes each question on to the server
// here, so every test says in C++ what its source answers.
namespace {
using namespace Spool;
using SpoolTests::require;
using SpoolTests::waitUntil;

const char *const source = R"JS(
export function createSource(config, sourceHost) {
    function ask(host, operation, args) {
        return host.http(config.origin + '/' + operation + '?' + encodeURIComponent(JSON.stringify(args)),
            {retry: false}).then(response => {
            if (response.status !== 200) throw new Error('http_' + response.status);
            let body;
            try { body = JSON.parse(response.body); } catch (_) { throw new Error('invalid_response'); }
            if (body.error) throw new Error(body.error);
            return body;
        });
    }
    return {
        describe: () => ({capabilities: {downloads: true, downloadTranscode: true}}),
        details: (args, host) => ask(host, 'details', args),
        episodes: (args, host) => ask(host, 'episodes', args),
        download: (args, host) => ask(host, 'download', args),
        downloadRelease: () => ({})
    };
}
)JS";

struct File {
    QByteArray body;
    bool length = true;
    bool validator = true;
    // How much of it arrives before the test lets go of the rest.
    qint64 holdAt = -1;
    // What the server calls this version, if not after what is in it.
    QByteArray tag;
};

QByteArray read(const QString& path)
{
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "a downloaded file opens");
    return file.readAll();
}

struct Source {
    using Answer = std::function<QJsonObject(const QJsonObject& args)>;

    Source()
    {
        require(root.isValid() && server.listen(QHostAddress::LocalHost), "a private folder and a server");
        qputenv("SPOOL_DATA_HOME", root.path().toUtf8());
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", root.filePath("credentials").toUtf8());
        QFile file(SpoolTests::fixturePath("tests/media/fixtures/remux-h264.mp4"));
        require(file.open(QIODevice::ReadOnly), "a real film");
        film = file.readAll();
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            while (auto *socket = server.nextPendingConnection())
                serve(socket);
        });
        origin = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        auto tls = QSslConfiguration::defaultConfiguration();
        tls.setLocalCertificate(QSslCertificate(read(SpoolTests::fixturePath("tests/fixtures/tls-test-cert.pem"))));
        tls.setPrivateKey(QSslKey(read(SpoolTests::fixturePath("tests/fixtures/tls-test-key.pem")), QSsl::Rsa));
        secure.setSslConfiguration(tls);
        require(secure.listen(QHostAddress::LocalHost), "a server nobody trusts yet");
        QObject::connect(&secure, &QTcpServer::pendingConnectionAvailable, &secure, [this] {
            while (auto *socket = secure.nextPendingConnection())
                serve(socket);
        });
        secureOrigin = QStringLiteral("https://127.0.0.1:%1").arg(secure.serverPort());
        require(database.initialize(root.filePath("cache.sqlite")), "a database");
        auto package = ProviderFixture::withManifest(ProviderFixture::package(),
            { { "capabilities", QJsonArray { "downloads", "downloadTranscode" } },
                { "origins", QJsonArray { origin, secureOrigin } } });
        package.files["logic/provider.mjs"] = source;
        require(ProviderPackage::install(package, root.filePath("providers")).has_value(), "the source installs");
        open();
        account = addAccount("queue");
    }

    void close()
    {
        hub.reset();
        registry.reset();
    }
    // As when Spool starts.
    void open()
    {
        close();
        registry = std::make_unique<ProviderRegistry>(&database);
        registry->setRuntimeEnvironment({},
            { [this](QNetworkAccessManager *network) { trust.attachNetworkAccessManager(network, "Provider"); }, {},
                {} });
        registry->setInstallDirectory(root.filePath("providers"));
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        QCoro::waitFor(registry->restore());
        QObject::connect(registry.get(), &ProviderRegistry::componentRequested, &server,
            [this](QObject *context) { questions.push_back(qobject_cast<ProviderUiContext *>(context)); });
    }

    std::unique_ptr<DownloadManager> manager(const QString& name, DownloadManager::VolumeLookup volume = nullptr)
    {
        // Mobile only accepts app storage or a picked folder. Give each list its own app storage.
        qputenv("SPOOL_DATA_HOME", root.filePath(name).toUtf8());
        auto downloads = std::make_unique<DownloadManager>(
            hub.get(), root.filePath(name), &trust, nullptr, DownloadManager::localStorage(), nullptr, volume);
        QObject::connect(downloads.get(), &DownloadManager::toastRequested, &server,
            [this](const QString& message, bool) { toasts.append(message); });
        QObject::connect(downloads.get(), &DownloadManager::announced, &server,
            [this](const QString& message) { toasts.append(message); });
        return downloads;
    }

    // The same name again signs that account in again.
    QString addAccount(const QString& name, const QString& at = {})
    {
        const QPointer<Provider> before = hub->source(account);
        const QString added = registry->finishSetup({},
            { { "module", "fixture.test" }, { "account", name }, { "label", name },
                { "configuration", QVariantMap { { "origin", at.isEmpty() ? origin : at } } } });
        waitUntil([&] { return registry->sourceRunning(added) && (added != account || hub->source(added) != before); },
            "the account runs, with a new source");
        return added;
    }
    QString id(const QString& name) const
    {
        return hub->scoped(account, name);
    }
    void start(DownloadManager& downloads, const QString& name, bool converted = false) const
    {
        const auto options = hub->downloadOptions(id(name));
        require(options.size() > 1, "the source offers downloads");
        downloads.start(id(name), options.at(converted ? 1 : 0).toMap());
    }
    // The whole season at once, as the dialog does it.
    void startSeason(DownloadManager& downloads, const QStringList& names)
    {
        episodes = names;
        downloads.open(id("season"), { { "type", "Season" }, { "seriesId", id("series") } });
        waitUntil([&] { return downloads.selectionEpisodes().value("total").toInt() == names.size(); },
            "the season is counted");
        downloads.startEpisodes(hub->downloadOptions(id("season")).front().toMap());
    }
    QVariant field(const DownloadManager& downloads, const QString& name, const char *key) const
    {
        return downloads.statusFor(id(name)).value(key);
    }
    QString row(const DownloadManager& downloads, const QString& name) const
    {
        return field(downloads, name, "id").toString();
    }
    void removeAndWait(DownloadManager& downloads, const QString& name) const
    {
        downloads.remove(row(downloads, name));
        waitUntil([&] { return row(downloads, name).isEmpty(); }, "the file is removed");
    }
    void waitForState(const DownloadManager& downloads, const QString& name, const char *state) const
    {
        waitUntil([&] { return field(downloads, name, "state") == state; },
            qPrintable(name + " becomes " + state + ", not " + field(downloads, name, "state").toString() + ' '
                + field(downloads, name, "waiting").toString() + ": " + field(downloads, name, "error").toString()));
    }
    // The last question on screen. The older ones are gone or still open.
    ProviderUiContext *question(qsizetype count) const
    {
        waitUntil([&] { return questions.size() >= count; }, "the source's question opens");
        require(questions.size() == count, "and only that one");
        return questions.back();
    }
    qsizetype asked(const QString& operation, const QString& name) const
    {
        return calls.value(operation + '/' + name).size();
    }
    QJsonObject lastCall(const QString& name) const
    {
        const auto all = calls.value("download/" + name);
        return all.isEmpty() ? QJsonObject {} : all.back();
    }
    QJsonObject plan(const QString& file, const QString& container = "mp4") const
    {
        return { { "url", origin + "/file/" + file }, { "container", container } };
    }
    // Another film of the same length, which differs at both ends.
    QByteArray otherFilm(char mark) const
    {
        QByteArray other = film;
        other[40] = other.back() = mark;
        return other;
    }
    void release(const QString& file)
    {
        files[file].holdAt = -1;
        if (const auto socket = held.take(file)) {
            socket->write(files[file].body.mid(socket->property("sent").toLongLong()));
            socket->disconnectFromHost();
        }
    }
    void answer(const QString& name, const QJsonObject& answer)
    {
        waitUntil([&] { return parked.value(name) != nullptr; }, "the source asks");
        send(parked.take(name), answer);
    }
    void drop(const QString& file)
    {
        if (const auto socket = held.take(file))
            socket->abort();
    }

    void serve(QTcpSocket *socket)
    {
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket, request = QByteArray()]() mutable {
            request += socket->readAll();
            if (!request.contains("\r\n\r\n"))
                return;
            const QString target = QString::fromLatin1(request.split(' ').value(1));
            if (target.startsWith("/file/"))
                return sendFile(socket, target.mid(6), request);
            const QString operation = target.mid(1, target.indexOf('?') - 1);
            const auto args
                = QJsonDocument::fromJson(QByteArray::fromPercentEncoding(target.section('?', 1).toLatin1())).object();
            const QString name = args.value("itemId").toString();
            calls[operation + '/' + name].push_back(args);
            if (operation == "download" && later.contains(name)) {
                parked[name] = socket;
                return;
            }
            if (instead && operation == insteadOf)
                return send(socket, instead());
            send(socket, operation == "download" ? download(name, args) : describe(operation, name));
        });
    }
    QJsonObject download(const QString& name, const QJsonObject& args)
    {
        const auto answer = answers.value(name);
        return answer ? answer(args) : plan(name);
    }
    QJsonObject describe(const QString& operation, const QString& name) const
    {
        const auto item = [this](const QString& id) {
            const bool episode = episodes.contains(id);
            QJsonObject item { { "id", id }, { "title", "Title " + id }, { "type", episode ? "Episode" : "Movie" },
                { "runtimeTicks", runtimeTicks.value(id, "10000000") } };
            if (episode) {
                item.insert("seriesName", "Orbital Watch");
                item.insert("season", 1);
                item.insert("episode", int(episodes.indexOf(id)) + 1);
                item.insert("playable", true);
                item.insert("variants", QJsonArray { QJsonObject { { "id", "file-" + id } } });
            }
            if (versionTicks.contains(id)) {
                QJsonArray variants;
                for (const auto& [version, ticks] : versionTicks.value(id))
                    variants.append(QJsonObject { { "id", version }, { "runtimeTicks", ticks } });
                item.insert("variants", variants);
            }
            return item;
        };
        if (operation == "details")
            return { { "item", item(name) } };
        QJsonArray items;
        for (const auto& episode : episodes)
            items.append(item(episode));
        return { { "exhausted", true }, { "items", items } };
    }
    static void send(QTcpSocket *socket, const QJsonObject& answer)
    {
        // "status" and "page" are for the server itself, the rest is the source's answer.
        const int status = answer.value("status").toInt(200);
        const QByteArray body = answer.contains("page") ? answer.value("page").toString().toUtf8()
                                                        : QJsonDocument(answer).toJson(QJsonDocument::Compact);
        QByteArray header = "HTTP/1.1 " + QByteArray::number(status)
            + " Status\r\nContent-Type: " + QByteArray(answer.contains("page") ? "text/html" : "application/json")
            + "\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n";
        if (answer.contains("retryAfter"))
            header += "Retry-After: " + answer.value("retryAfter").toString().toLatin1() + "\r\n";
        socket->write(header + "\r\n" + body);
        socket->disconnectFromHost();
    }
    void sendFile(QTcpSocket *socket, const QString& name, const QByteArray& request)
    {
        ++fetched[name];
        if (refusals.value(name) > 0) {
            --refusals[name];
            return send(socket, refusal);
        }
        if (!files.contains(name))
            files.insert(name, { film });
        const File file = files.value(name);
        const QByteArray etag = '"' + (file.tag.isEmpty() ? QByteArray::number(qHash(file.body)) : file.tag) + '"';
        qint64& offset = offsets[name] = 0;
        for (const auto& line : request.split('\n')) {
            if (line.toLower().startsWith("range: bytes=") && file.validator && request.contains(etag))
                offset = line.mid(13).split('-').front().toLongLong();
        }
        QByteArray header = offset > 0
            ? "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + QByteArray::number(offset) + '-'
                + QByteArray::number(file.body.size() - 1) + '/' + QByteArray::number(file.body.size()) + "\r\n"
            : QByteArray("HTTP/1.1 200 OK\r\n");
        header += "Content-Type: video/mp4\r\nConnection: close\r\n";
        if (file.validator)
            header += "ETag: " + etag + "\r\n";
        if (file.length)
            header += "Content-Length: " + QByteArray::number(file.body.size() - offset) + "\r\n";
        socket->write(header + "\r\n");
        if (file.holdAt < 0) {
            socket->write(file.body.mid(offset));
            socket->disconnectFromHost();
            return;
        }
        socket->write(file.body.mid(offset, std::max<qint64>(0, file.holdAt - offset)));
        socket->setProperty("sent", std::max(offset, file.holdAt));
        held[name] = socket;
    }

    QTemporaryDir root;
    QTcpServer server;
    QString origin;
    // The same server under a certificate nobody trusts yet.
    QSslServer secure;
    QString secureOrigin;
    TlsTrustController trust;
    QByteArray film;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    QString account;
    QHash<QString, Answer> answers;
    // What every call of one operation gets while the server is not itself.
    std::function<QJsonObject()> instead;
    QString insteadOf;
    QHash<QString, File> files;
    QHash<QString, QString> runtimeTicks;
    QHash<QString, QList<std::pair<QString, QString>>> versionTicks;
    QStringList episodes;
    QHash<QString, QPointer<QTcpSocket>> held;
    QHash<QString, QList<QJsonObject>> calls;
    // Titles whose source gets its answer when the test says so.
    QSet<QString> later;
    QHash<QString, QPointer<QTcpSocket>> parked;
    QHash<QString, int> fetched;
    // Where the last answer for a file began.
    QHash<QString, qint64> offsets;
    // How often the server refuses a file, and what it says then.
    QHash<QString, int> refusals;
    QJsonObject refusal { { "status", 401 } };
    QList<QPointer<ProviderUiContext>> questions;
    QStringList toasts;
};

QByteArray downloaded(const DownloadManager& downloads)
{
    const auto files = downloads.libraryFiles();
    require(files.size() == 1, "one finished file");
    return read(files.front().toMap().value("path").toString());
}
qsizetype partsIn(const QString& folder)
{
    qsizetype parts = 0;
    for (QDirIterator it(folder, { "*.part" }, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories); it.hasNext();
        it.next())
        ++parts;
    return parts;
}
QJsonObject savedRow(const QString& ledger)
{
    return QJsonDocument::fromJson(read(ledger + "/downloads.json")).object().value("jobs").toArray().last().toObject();
}
// A film with two versions, of which the source still has those named.
Source::Answer versions(const Source& from, const QString& name, const std::shared_ptr<QStringList>& there)
{
    return [&from, name, there](const QJsonObject& args) -> QJsonObject {
        const QString version = args.value("variantId").toString();
        if (version.isEmpty()) {
            QJsonArray variants;
            for (const auto& id : *there)
                variants.append(QJsonObject { { "id", id }, { "label", "Version " + id } });
            return { { "pick", QJsonObject { { "kind", "download" }, { "variants", variants } } } };
        }
        if (!there->contains(version))
            return { { "error", "selected_variant_unavailable" } };
        return from.plan(name + '-' + version);
    };
}

int answersTest(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    Source at;
    // The answer holds through a pause, a lost connection and a new start.
    {
        const auto there = std::make_shared<QStringList>(QStringList { "a", "b" });
        at.answers["film"] = versions(at, "film", there);
        at.files["film-b"] = { at.otherFilm('b'), true, true, 64 };
        auto downloads = at.manager("kept");
        at.start(*downloads, "film");
        auto *question = at.question(1);
        waitUntil(
            [&] { return at.field(*downloads, "film", "waiting") == "choice"; }, "the row says what it waits for");
        int waiting = -1;
        require(!downloads->activeTransfer(&waiting) && waiting == 0, "a question is not a stopped download");
        question->complete({ { "variantId", "b" } });
        const auto arrived = [&] { return at.field(*downloads, "film", "received").toLongLong() == 64; };
        waitUntil(arrived, "the chosen version arrives");
        downloads->pause(at.row(*downloads, "film"));
        downloads->resume(at.row(*downloads, "film"));
        waitUntil([&] { return at.fetched["film-b"] == 2; }, "a pause goes on with the same version");
        at.drop("film-b");
        waitUntil([&] { return at.fetched["film-b"] == 3; }, "so does a lost connection");
        require(savedRow(at.root.filePath("kept")).value("answer").toObject() == QJsonObject { { "variantId", "b" } },
            "the answer is saved with the download");
        downloads.reset();
        at.files["film-b"].holdAt = -1;
        downloads = at.manager("kept");
        at.waitForState(*downloads, "film", "complete");
        require(at.questions.size() == 1, "nothing is asked twice");
        require(downloaded(*downloads) == at.otherFilm('b'), "the file is the version that was chosen");
    }
    // The chosen version is gone: say so and ask again. Closing that question
    // keeps what had arrived.
    {
        at.questions.clear();
        const auto there = std::make_shared<QStringList>(QStringList { "a", "b" });
        at.answers["gone"] = versions(at, "gone", there);
        at.files["gone-b"] = { at.otherFilm('b'), true, true, 64 };
        auto downloads = at.manager("gone");
        at.start(*downloads, "gone");
        at.question(1)->complete({ { "variantId", "b" } });
        waitUntil([&] { return at.field(*downloads, "gone", "received").toLongLong() == 64; }, "a part arrives");
        downloads->pause(at.row(*downloads, "gone"));
        *there = { "a" };
        at.toasts.clear();
        downloads->resume(at.row(*downloads, "gone"));
        auto *again = at.question(2);
        const QString sentence = "The version you chose is no longer there. Choose another.";
        require(at.toasts == QStringList { "Title gone: " + sentence }, "the new question says why it is there");
        again->close();
        at.waitForState(*downloads, "gone", "paused");
        require(at.field(*downloads, "gone", "error") == sentence
                && at.field(*downloads, "gone", "received").toLongLong() == 64
                && partsIn(downloads->destination()) == 1,
            "a closed question pauses the download with all it has");
        downloads->resume(at.row(*downloads, "gone"));
        at.question(3)->complete({ { "variantId", "a" } });
        at.waitForState(*downloads, "gone", "complete");
        require(downloaded(*downloads) == at.film, "the other version is whole, not mixed with the first");
    }
    // Spool ends after another version was chosen and before the old part is
    // gone. This server calls both versions the same, and an older list does
    // not say which one the part is of.
    for (const bool marked : { true, false }) {
        at.questions.clear();
        at.files.clear();
        const auto there = std::make_shared<QStringList>(QStringList { "a", "b" });
        const auto away = std::make_shared<bool>(false);
        at.answers["crash"] = [away, answer = versions(at, "crash", there)](const QJsonObject& args) {
            return *away && args.value("variantId") == "a" ? QJsonObject { { "status", 503 } } : answer(args);
        };
        at.files["crash-a"] = { at.film, true, true, -1, "same" };
        at.files["crash-b"] = { at.otherFilm('b'), true, true, 64, "same" };
        auto downloads = at.manager(marked ? "crash" : "crash-unmarked");
        at.start(*downloads, "crash");
        at.question(1)->complete({ { "variantId", "b" } });
        waitUntil([&] { return at.field(*downloads, "crash", "received").toLongLong() == 64; }, "a part arrives");
        downloads->pause(at.row(*downloads, "crash"));
        const QString ledger = at.root.filePath(marked ? "crash" : "crash-unmarked");
        require(!savedRow(ledger).value("partOf").toString().isEmpty(), "the list says what the part is of");
        if (!marked) {
            downloads.reset();
            auto list = QJsonDocument::fromJson(read(ledger + "/downloads.json")).object();
            auto row = list.value("jobs").toArray().first().toObject();
            row.remove("partOf");
            list.insert("jobs", QJsonArray { row });
            QFile file(ledger + "/downloads.json");
            require(file.open(QIODevice::WriteOnly) && file.write(QJsonDocument(list).toJson()) > 0, "an older list");
            file.close();
            downloads = at.manager("crash-unmarked");
        }
        *there = { "a" };
        *away = true;
        downloads->resume(at.row(*downloads, "crash"));
        at.question(2)->complete({ { "variantId", "a" } });
        waitUntil([&] { return at.field(*downloads, "crash", "waiting") == "server"; }, "the server goes away");
        require(savedRow(ledger).value("answer").toObject() == QJsonObject { { "variantId", "a" } }
                && partsIn(downloads->destination()) == 1,
            "the new choice is saved beside the old part");
        downloads.reset();
        *away = false;
        downloads = at.manager(marked ? "crash" : "crash-unmarked");
        at.waitForState(*downloads, "crash", "complete");
        require(downloaded(*downloads) == at.film, "nothing of the old version is left in the new one");
    }
    // What else an answer holds may change. The file it names is the same.
    {
        at.questions.clear();
        const auto there = std::make_shared<QStringList>(QStringList { "a", "b" });
        at.answers["more"] = versions(at, "more", there);
        at.files["more-b"] = { at.otherFilm('b'), true, true, 64 };
        auto downloads = at.manager("more");
        at.start(*downloads, "more");
        at.question(1)->complete({ { "variantId", "b" }, { "origin", "https://media.example" } });
        waitUntil([&] { return at.field(*downloads, "more", "received").toLongLong() == 64; }, "a part arrives");
        downloads.reset();
        downloads = at.manager("more");
        // A link is not saved, so the source asks again.
        at.question(2)->complete({ { "variantId", "b" }, { "label", "Version b" } });
        waitUntil([&] { return at.fetched["more-b"] == 2; }, "the same version goes on");
        require(at.offsets["more-b"] == 64, "after the part that is there");
        at.release("more-b");
        at.waitForState(*downloads, "more", "complete");
        require(downloaded(*downloads) == at.otherFilm('b'), "and is whole");
    }
    // Spool ends with a whole file that the saved list still calls unfinished.
    for (const bool validator : { true, false }) {
        for (const bool damaged : { false, true }) {
            const QString name = QString("whole-%1-%2").arg(validator).arg(damaged);
            at.answers[name] = [&, name](const QJsonObject&) {
                QJsonObject plan = at.plan(name);
                plan.insert("size", QString::number(at.film.size()));
                return plan;
            };
            at.files[name] = { at.film, true, validator, 64 };
            auto downloads = at.manager(name);
            at.start(*downloads, name);
            waitUntil([&] { return at.field(*downloads, name, "received").toLongLong() == 64; }, "a part arrives");
            downloads.reset();
            at.files[name].holdAt = -1;
            // As long as it should be, but its last box reaches past the end.
            const QByteArray torn = at.film.chopped(8).insert(qFromBigEndian<quint32>(at.film.constData()),
                QByteArray("\0\0\0\x08"
                           "free",
                    8));
            QFile part(savedRow(at.root.filePath(name)).value("temporary").toString());
            require(part.open(QIODevice::WriteOnly) && part.write(damaged ? torn : at.film) == at.film.size(),
                "the rest arrives before Spool ends");
            part.close();
            downloads = at.manager(name);
            at.waitForState(*downloads, name, "complete");
            require(downloaded(*downloads) == at.film, "the finished file is the film");
            require(at.fetched[name] >= 2 == damaged, "and only a damaged one is loaded again");
        }
    }
    // The only version left is taken without a question, and from its beginning.
    {
        at.questions.clear();
        const auto there = std::make_shared<QStringList>(QStringList { "a", "b" });
        at.answers["last"] = versions(at, "last", there);
        at.files["last-a"] = { at.film, true, true, -1, "same" };
        at.files["last-b"] = { at.otherFilm('b'), true, true, 64, "same" };
        at.versionTicks["last"] = { { "a", "10000000" }, { "b", "10000000" } };
        auto downloads = at.manager("last");
        at.start(*downloads, "last");
        at.question(1)->complete({ { "variantId", "b" } });
        waitUntil([&] { return at.field(*downloads, "last", "received").toLongLong() == 64; }, "a part arrives");
        downloads->pause(at.row(*downloads, "last"));
        *there = { "a" };
        at.versionTicks["last"] = { { "a", "10000000" } };
        downloads->resume(at.row(*downloads, "last"));
        at.waitForState(*downloads, "last", "complete");
        require(at.questions.size() == 1 && downloaded(*downloads) == at.film,
            "the last version is whole, not mixed with the one that is gone");
    }
    // Two questions on screen leave both places to downloads that need none.
    {
        at.questions.clear();
        const auto there = std::make_shared<QStringList>(QStringList { "a", "b" });
        auto downloads = at.manager("places");
        int open = 0;
        for (const auto name : { "ask-1", "ask-2", "ask-3" }) {
            at.answers[name] = versions(at, name, there);
            at.start(*downloads, name);
            if (open < 2)
                at.question(++open);
        }
        at.start(*downloads, "plain");
        at.waitForState(*downloads, "plain", "complete");
        waitUntil([&] { return at.field(*downloads, "ask-3", "waiting") == "choice"; }, "the third one would ask");
        at.question(2)->complete({ { "variantId", "a" } });
        at.waitForState(*downloads, "ask-2", "complete");
        at.question(3)->complete({ { "variantId", "a" } });
        at.waitForState(*downloads, "ask-3", "complete");
        require(at.field(*downloads, "ask-1", "waiting") == "choice", "the first one still waits for its answer");
    }
    // An answer that means nothing after a restart is not kept.
    {
        at.questions.clear();
        const auto pick = std::make_shared<QJsonObject>(QJsonObject { { "kind", "stream" } });
        at.answers["stream"] = [&, pick](const QJsonObject& args) -> QJsonObject {
            return args.contains("stream") ? at.plan("stream") : QJsonObject { { "pick", *pick } };
        };
        at.files["stream"] = { at.film, true, true, 64 };
        auto downloads = at.manager("lasting");
        at.start(*downloads, "stream");
        at.question(1)->complete({ { "stream", "7" } });
        waitUntil([&] { return at.fetched["stream"] == 1; }, "the stream starts");
        require(savedRow(at.root.filePath("lasting")).value("answer").toObject().isEmpty(),
            "only the source knows whether its answer lasts");
        downloads->pause(at.row(*downloads, "stream"));
        pick->insert("lasting", true);
        downloads->resume(at.row(*downloads, "stream"));
        at.question(2)->complete({ { "stream", "seven" } });
        waitUntil([&] { return at.fetched["stream"] == 2; }, "the stream goes on");
        require(
            savedRow(at.root.filePath("lasting")).value("answer").toObject() == QJsonObject { { "stream", "seven" } },
            "a lasting answer is saved");
        downloads->pause(at.row(*downloads, "stream"));
        at.files["stream"].holdAt = -1;
        downloads->resume(at.row(*downloads, "stream"));
        at.waitForState(*downloads, "stream", "complete");
        require(at.questions.size() == 2, "and sent again");
    }
    // Only plain values are written down. The rest holds until Spool ends.
    {
        at.questions.clear();
        at.answers["plain-values"] = [&at](const QJsonObject& args) -> QJsonObject {
            return args.contains("stream")
                ? at.plan("plain-values")
                : QJsonObject { { "pick", QJsonObject { { "kind", "stream" }, { "lasting", true } } } };
        };
        at.files["plain-values"] = { at.film, true, true, 64 };
        auto downloads = at.manager("plain-values");
        const auto saved = [&] { return savedRow(at.root.filePath("plain-values")).value("answer").toObject(); };
        int question = 0;
        const auto answer = [&](const QVariantMap& choice) {
            at.start(*downloads, "plain-values");
            at.question(++question)->complete(choice);
            waitUntil([&] { return at.field(*downloads, "plain-values", "received").toLongLong() == 64; }, "it runs");
        };
        const auto clear = [&] {
            downloads->pause(at.row(*downloads, "plain-values"));
            at.removeAndWait(*downloads, "plain-values");
        };
        const QVariantList secret { "https://media.example/film?key=abc", "https://media.example/film", "film?key=abc",
            "magnet:film", QString(513, 'a'), QVariantList { "a" }, QVariantMap { { "a", 1 } } };
        for (const auto& value : secret) {
            answer({ { "stream", value }, { "file", 1 } });
            require(saved().isEmpty(), "an answer that could be a key or a link is not written down");
            clear();
        }
        answer({ { "stream", QString(512, 'a') }, { "file", 1 }, { "dubbed", true }, { "part", {} } });
        require(saved().value("stream").toString().size() == 512 && saved().value("file") == 1
                && saved().value("dubbed") == true,
            "a name, a number and a yes are");
        clear();
        answer({ { "stream", secret.front() } });
        downloads->pause(at.row(*downloads, "plain-values"));
        downloads->resume(at.row(*downloads, "plain-values"));
        waitUntil([&] { return at.field(*downloads, "plain-values", "received").toLongLong() == 64; }, "it goes on");
        require(at.questions.size() == question, "nothing is asked again while Spool runs");
        downloads.reset();
        downloads = at.manager("plain-values");
        at.question(question + 1);
    }
    return 0;
}

QJsonObject listed(const QString& id, const QString& item, const QString& dest, const QString& path,
    const QString& part, const char *state)
{
    return { { "id", id }, { "itemId", item }, { "title", item }, { "destination", dest }, { "path", path },
        { "temporary", part }, { "state", state }, { "received", "5" }, { "total", part.isEmpty() ? "5" : "50" },
        { "metadata", QJsonObject { { "container", "mp4" }, { "title", item } } } };
}
void writeList(const QString& folder, const QJsonArray& jobs, const QJsonObject& mounts = {})
{
    require(QDir().mkpath(folder), "create the download list folder");
    QFile list(QDir(folder).filePath("downloads.json"));
    require(list.open(QIODevice::WriteOnly)
            && list.write(
                   QJsonDocument(QJsonObject { { "version", 2 }, { "mounts", mounts }, { "jobs", jobs } }).toJson())
                > 0,
        "write the saved downloads");
}
QString uuid()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

void sameName(Source& at)
{
    const auto a = uuid();
    const QString ta = "content://fixture/tree/usb/document/albumA", tb = "content://fixture/tree/usb/document/albumB";
    const auto dir = at.root.filePath("same");
    auto removing = listed(a, at.id("a"), ta, "01 Intro.mp3", ta + "/part1", "paused");
    removing["removing"] = true;
    writeList(dir, { removing, listed(uuid(), at.id("b"), tb, "01 Intro.mp3", tb + "/part2", "paused") });
    DownloadManager downloads(at.hub.get(), dir, nullptr, nullptr, DownloadManager::Storage::Selectable,
        [](const QUrl&, const QStringList& names) {
            QHash<QString, QUrl> files;
            for (const auto& name : names)
                files.insert(name, name.startsWith("content") ? QUrl(name) : QUrl());
            return files;
        });

    waitUntil([&] { return !downloads.problem().isEmpty() || at.row(downloads, "a").isEmpty(); },
        "the document removal answers");
    require(at.row(downloads, "a") == a && downloads.problem().contains("Could not remove"),
        "an unreachable part keeps its row even when another folder has a song of that name");
}
void downloadAgain(Source& at)
{
    static QSemaphore drive;
    const auto dir = at.root.filePath("again");
    const auto films = at.root.filePath("downloads");
    const auto folder = QDir(films).filePath("Movies/Title replace");
    require(QDir().mkpath(folder), "the original movie folder");
    QFile film(QDir(folder).filePath("Title replace.mp4"));
    require(film.open(QIODevice::WriteOnly) && film.write("12345") == 5, "the original movie");
    film.close();
    writeList(
        dir, { listed(uuid(), at.id("replace"), films, film.fileName(), {}, "complete") }, { { films, "/media" } });
    DownloadManager downloads(
        at.hub.get(), dir, nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, [](const QString&) {
            if (!QThread::isMainThread()) {
                drive.acquire();
                drive.release();
            }
            return DownloadVolume { .connected = true, .mountPoint = "/media" };
        });

    downloads.remove(at.row(downloads, "replace"));
    require(downloads.markFor(at.id("replace")).isEmpty(), "the done mark goes away on Remove");
    at.start(downloads, "replace");
    waitUntil([&] { return downloads.jobs().size() == 2; }, "a new request does not join the row being removed");
    drive.release();
    waitUntil([&] { return downloads.jobs().size() == 1 && at.field(downloads, "replace", "state") == "complete"; },
        "the replacement finishes");
    require(at.fetched["replace"] == 1, "the replacement was fetched once");
    require(downloads.libraryFiles().size() == 1, "only the replacement is in the library");
    const auto file = downloads.libraryFiles().first().toMap();
    const auto path = file.value("path").toString();
    require(read(path) == at.film, "the old removal leaves the replacement intact");
    require(file.value("modified").toDateTime() == QFileInfo(path).lastModified(), "the library uses the date on disk");
}
void lastFilm(Source& at)
{
    const auto dir = at.root.filePath("last");
    const auto films = QDir(dir).filePath("films");
    require(QDir().mkpath(films), "films");
    auto row = listed(uuid(), at.id("one"), films, QDir(films).filePath("Movies/One/One.mp4"), {}, "complete");
    row["createdFolders"] = QJsonArray { films + "/Movies", films + "/Movies/One" };
    row["removing"] = true;
    writeList(dir, { row });
    DownloadManager downloads(at.hub.get(), dir, nullptr, nullptr, DownloadManager::Storage::Selectable);

    waitUntil(
        [&] { return downloads.jobs().isEmpty() || !downloads.problem().isEmpty(); }, "the saved removal settles");
    require(downloads.jobs().isEmpty(), "removal survives losing the last subfolder before the list was saved");
}
void manySongs(Source& at, bool returning)
{
    constexpr int count = 2000;
    const auto dir = at.root.filePath(returning ? "back" : "start");
    const auto films = QDir(dir).filePath("films");
    require(QDir().mkpath(films), "films");
    QJsonArray rows;
    for (int i = 0; i < count; ++i) {
        const auto path = QDir(films).filePath(QString("song%1.mp3").arg(i));
        QFile f(path);
        require(f.open(QIODevice::WriteOnly) && f.write("12345") == 5, "song");
        f.close();
        rows.append(listed(uuid(), at.id(QString("s%1").arg(i)), films, path, {}, "complete"));
    }
    writeList(dir, rows, { { films, "/music" } });
    LocalProvider library("spool-downloads", {}, nullptr, {}, QDir(dir).filePath("offline"));
    int rebuilds = 0;
    QObject::connect(&library, &Provider::contentChanged, &library, [&] { ++rebuilds; });
    waitUntil([&] { return rebuilds == 1; }, "initial library scan");
    rebuilds = 0;
    static std::atomic_bool plugged;
    plugged = !returning;
    DownloadManager downloads(at.hub.get(), dir, nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr,
        [](const QString&) { return DownloadVolume { .connected = plugged, .mountPoint = "/music" }; });
    if (returning)
        waitUntil([&] { return downloads.libraryFiles().isEmpty(); }, "the drive is away");
    int changes = 0;
    QObject::connect(&downloads, &DownloadManager::libraryChanged, &library, [&] {
        ++changes;
        const auto files = downloads.libraryFiles();
        library.setDownloadedFiles(files);
        require(changes == 1, "one library signal for a folder");
    });
    if (returning) {
        plugged = true;
        downloads.open();
    }
    waitUntil([&] { return rebuilds > 0; }, "the library rebuilds");
    const auto files = downloads.libraryFiles();
    require(files.size() == count
            && std::ranges::all_of(
                files, [](const auto& file) { return file.toMap().value("modified").toDateTime().isValid(); }),
        "all songs checked");
    require(changes == 1 && rebuilds == 1, "one library rebuild for all checked songs");
}

int seasonsTest(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    Source at;
    if (!DownloadManager::mobile()) {
        sameName(at);
        downloadAgain(at);
        lastFilm(at);
        manySongs(at, false);
        manySongs(at, true);
        at.toasts.clear();
    }
    // The notification pauses the queue in one step. No waiting episode starts in the gap.
    {
        const QStringList names { "first", "second", "third" };
        auto downloads = at.manager("background");
        downloads->setAllowMobileData(false);
        downloads->setMetered(true);
        for (const auto& name : names) {
            at.files[name] = { at.film, true, true, 64 };
            at.start(*downloads, name);
        }
        int pending = 0;
        require(!downloads->activeTransfer(&pending) && pending == 3, "all three wait for Wi-Fi");
        downloads->setMetered(false);
        waitUntil(
            [&] {
                return at.field(*downloads, "first", "received").toLongLong() == 64
                    && at.field(*downloads, "second", "received").toLongLong() == 64;
            },
            "two transfers have begun");
        const auto transfer = downloads->activeTransfer();
        require(transfer && !transfer->title.isEmpty() && transfer->received == 64 && transfer->total == at.film.size()
                && transfer->waiting == 1,
            "the notification has progress and the waiting count");
        downloads->pauseAll();
        for (const auto& name : names)
            at.waitForState(*downloads, name, "paused");
        int waiting = -1;
        require(!downloads->activeTransfer(&waiting) && waiting == 0 && !at.fetched["third"],
            "pause leaves no active transfer");
        downloads.reset();
        downloads = at.manager("background");
        for (const auto& name : names) {
            at.waitForState(*downloads, name, "paused");
            at.files[name].holdAt = -1;
        }
        downloads->resumeAll();
        for (const auto& name : names)
            at.waitForState(*downloads, name, "complete");
        require(at.offsets["first"] == 64 && at.offsets["second"] == 64 && !downloads->activeTransfer(),
            "the queue resumes from disk and releases the notification at the end");
        at.toasts.clear();
    }
    // The first answer serves the whole season.
    {
        const QStringList season { "one", "two", "three", "four" };
        for (const auto& name : season) {
            at.answers[name] = [&at, name](const QJsonObject& args) -> QJsonObject {
                if (args.contains("stream"))
                    return at.plan(name);
                const auto first = args.value("follow").toObject().value("stream").toString();
                if (first.isEmpty())
                    return { { "pick", QJsonObject { { "kind", "stream" }, { "lasting", true } } } };
                auto plan = at.plan(name);
                plan.insert("answer", QJsonObject { { "stream", first.section('/', 0, 0) + '/' + name } });
                return plan;
            };
        }
        // One of the first two asks. This one can only follow.
        at.files["three"] = { at.film, true, true, 64 };
        auto downloads = at.manager("season");
        at.startSeason(*downloads, season);
        at.question(1)->complete({ { "stream", "group/first" } });
        waitUntil([&] { return at.fetched["three"] == 1; }, "the third episode starts by itself");
        downloads->pause(at.row(*downloads, "three"));
        at.files["three"].holdAt = -1;
        downloads->resume(at.row(*downloads, "three"));
        for (const auto& name : season)
            at.waitForState(*downloads, name, "complete");
        require(at.questions.size() == 1, "a season asks once");
        require(at.lastCall("three").value("stream") == "group/three",
            "what the source found for an episode is kept like an answer");
        require(at.toasts.back() == "Orbital Watch: 4 episodes downloaded", "and the season ends as one");
    }
    // A source that can not follow still asks once. The rest waits for the viewer.
    {
        at.questions.clear();
        const QStringList season { "ask-one", "ask-two", "ask-three" };
        for (const auto& name : season) {
            at.answers[name] = [&at, name](const QJsonObject& args) -> QJsonObject {
                return args.contains("stream") ? at.plan(name)
                                               : QJsonObject { { "pick", QJsonObject { { "kind", "stream" } } } };
            };
        }
        auto downloads = at.manager("deaf");
        at.startSeason(*downloads, season);
        at.question(1)->complete({ { "stream", "1" } });
        const auto in = [&](const char *state) {
            QStringList found;
            for (const auto& name : season) {
                if (at.field(*downloads, name, "state") == state)
                    found.append(name);
            }
            return found;
        };
        waitUntil([&] { return in("complete").size() == 1 && in("paused").size() == 2; },
            "the answered episode arrives and the others wait for the viewer");
        const QStringList paused = in("paused");
        for (const auto& name : paused)
            require(at.field(*downloads, name, "error") == "Resume to choose a version.", "a paused row says why");
        require(at.questions.size() == 1, "a season asks once even then");
        downloads->resume(at.row(*downloads, paused.front()));
        at.question(2)->complete({ { "stream", "2" } });
        at.waitForState(*downloads, paused.front(), "complete");
    }
    // The first question closed: nothing of the season is lost or cancelled.
    {
        at.questions.clear();
        auto downloads = at.manager("closed");
        at.startSeason(*downloads, { "ask-one", "ask-two", "ask-three" });
        at.question(1)->close();
        for (const auto name : { "ask-one", "ask-two", "ask-three" })
            at.waitForState(*downloads, name, "paused");
        require(at.questions.size() == 1, "closing the question asks no other");
    }
    return 0;
}

int busyServerTest(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    Source at;
    // A server that restarts, a proxy or a hotel's sign-in page before it: the
    // queue waits and goes on by itself.
    const QList<std::pair<QString, QJsonObject>> away {
        { "starting", { { "status", 503 } } },
        { "failing", { { "status", 500 } } },
        { "asked too often", { { "status", 429 } } },
        { "a redirect to nowhere", { { "status", 302 } } },
        { "a sign-in page", { { "page", "<!DOCTYPE html><html>Welcome to the hotel</html>" } } },
    };
    for (qsizetype index = 0; index < away.size(); ++index) {
        const auto& [reason, answer] = away.at(index);
        const QStringList season { QString("%1-one").arg(index), QString("%1-two").arg(index),
            QString("%1-three").arg(index) };
        auto downloads = at.manager(QString("away-%1").arg(index));
        at.toasts.clear();
        at.instead = [&at, answer] { return answer; };
        // The second half of them only fails once the source negotiates.
        at.insteadOf = index % 2 ? "download" : "details";
        at.episodes = season;
        for (const auto& name : season)
            at.start(*downloads, name);
        at.toasts.clear();
        for (const auto& name : season)
            waitUntil([&] { return at.field(*downloads, name, "waiting") == "server"; },
                qPrintable(reason + ": " + name + " waits for the server, not "
                    + at.field(*downloads, name, "state").toString() + ' '
                    + at.field(*downloads, name, "waiting").toString()));
        SpoolTests::turn(1500);
        require(at.toasts.isEmpty() && at.field(*downloads, season[0], "waiting") == "server",
            "one more try later nothing has failed");
        at.instead = {};
        for (const auto& name : season)
            at.waitForState(*downloads, name, "complete");
    }
    // Titles of their own trouble stand in front. The others do not wait for them.
    {
        auto downloads = at.manager("bad-titles");
        const QStringList bad { "bad-1", "bad-2", "bad-3" }, good { "good-1", "good-2", "good-3", "good-4" };
        for (const auto& name : bad) {
            at.answers[name] = [&at, name](const QJsonObject&) {
                at.later.insert(name); // Stop at the next try.
                return QJsonObject { { "status", 500 } };
            };
        }
        for (const auto& name : bad + good)
            at.start(*downloads, name);
        waitUntil([&] { return !at.parked.isEmpty(); }, "a failed title is tried again");
        for (const auto& name : good)
            require(at.field(*downloads, name, "state") != "queued", "every waiting title starts before a retry");
        for (const auto& name : good)
            at.waitForState(*downloads, name, "complete");
        at.later.clear();
        at.parked.clear();
    }
    // One server is away with all it has. Another one goes on.
    {
        auto downloads = at.manager("two-servers");
        const auto first = at.account;
        for (const auto name : { "down-1", "down-2", "down-3" }) {
            at.answers[name] = [](const QJsonObject&) { return QJsonObject { { "status", 503 } }; };
            at.start(*downloads, name);
        }
        at.account = at.addAccount("second");
        for (const auto name : { "up-1", "up-2", "up-3" })
            at.start(*downloads, name);
        for (const auto name : { "up-1", "up-2", "up-3" })
            at.waitForState(*downloads, name, "complete");
        at.account = first;
        for (const auto name : { "down-1", "down-2", "down-3" })
            waitUntil([&] { return at.field(*downloads, name, "waiting") == "server"; },
                "the server that is away is waited for");
    }
    // The server names the pause. Only the viewer can shorten it.
    {
        auto downloads = at.manager("named");
        at.insteadOf = "download";
        const auto pause = [&] { return downloads->findChild<QTimer *>("pause"); };
        const auto refusal
            = [](const char *seconds) { return QJsonObject { { "status", 429 }, { "retryAfter", seconds } }; };
        const QStringList songs { "a", "b", "c", "d", "e", "f" };
        at.later = { "a", "b" };
        for (const auto& song : songs)
            at.start(*downloads, song);
        at.answer("a", refusal("20"));
        waitUntil([&] { return at.field(*downloads, "a", "waiting") == "server"; }, "a short retry");
        const auto last = downloads->activeTransfer();
        at.answer("b", at.plan("b"));
        at.waitForState(*downloads, "b", "complete");
        const auto waiting = downloads->activeTransfer();
        require(last && waiting && waiting->title == last->title, "a short retry keeps the last title");
        at.later.clear();
        pause()->start(0);
        for (const auto& song : songs)
            at.waitForState(*downloads, song, "complete");
        require(!downloads->activeTransfer(), "the last song releases protection");

        at.later = { "named", "beside", "sooner", "longer" };
        at.start(*downloads, "named");
        at.start(*downloads, "beside");
        at.answer("named", refusal("600"));
        waitUntil([&] { return at.field(*downloads, "named", "waiting") == "server"; }, "the server asks for a pause");
        at.start(*downloads, "after");
        // What was asked before it may still be answered.
        at.answer("beside", at.plan("beside"));
        at.waitForState(*downloads, "beside", "complete");
        downloads->retryWaiting();
        SpoolTests::turn(200);
        require(at.asked("download", "named") == 1 && at.asked("details", "after") == 0
                && at.field(*downloads, "after", "waiting") == "server",
            "neither an answer nor a new network ends the pause");
        int pending = 0;
        require(!downloads->activeTransfer(&pending) && pending == 2,
            "a long retry releases protection with two titles waiting");
        require(pause()->remainingTime() > 500'000, "it lasts as long as the server said");
        at.later.remove("named");
        pause()->start(0);
        at.waitForState(*downloads, "named", "complete");
        at.waitForState(*downloads, "after", "complete");
        // Of two pauses the longer one counts, whichever comes first.
        for (const bool longerFirst : { false, true }) {
            at.later = { "sooner", "longer" };
            at.start(*downloads, "sooner");
            at.start(*downloads, "longer");
            const auto shorter = [&] { at.answer("sooner", refusal("600")); };
            if (!longerFirst)
                shorter();
            at.answer("longer", refusal("1800"));
            if (longerFirst)
                shorter();
            for (const auto name : { "sooner", "longer" })
                waitUntil([&] { return at.field(*downloads, name, "waiting") == "server"; }, "both wait");
            waitUntil([&] { return pause()->remainingTime() > 1'700'000; }, "for the longer pause");
            at.later.clear();
            pause()->start(0);
            for (const auto name : { "sooner", "longer" }) {
                at.waitForState(*downloads, name, "complete");
                at.removeAndWait(*downloads, name);
            }
        }
        at.instead = [] { return QJsonObject { { "status", 503 }, { "retryAfter", "600" } }; };
        at.start(*downloads, "long");
        waitUntil([&] { return at.field(*downloads, "long", "waiting") == "server"; }, "a long pause");
        at.instead = {};
        downloads->pause(at.row(*downloads, "long"));
        downloads->resume(at.row(*downloads, "long"));
        at.waitForState(*downloads, "long", "complete");
    }
    // What is refused for good fails at once, and one press tries it all again.
    {
        auto downloads = at.manager("refused");
        for (const int status : { 403, 404, 410 }) {
            at.instead = [status] { return QJsonObject { { "status", status } }; };
            at.start(*downloads, QString("refused-%1").arg(status));
            at.waitForState(*downloads, QString("refused-%1").arg(status), "failed");
        }
        at.instead = {};
        at.start(*downloads, "called-off");
        downloads->cancel(at.row(*downloads, "called-off"));
        downloads->retryAll();
        for (const int status : { 403, 404, 410 })
            at.waitForState(*downloads, QString("refused-%1").arg(status), "complete");
        require(at.field(*downloads, "called-off", "state") == "cancelled", "a cancelled download stays cancelled");
    }
    return 0;
}

// A conversion comes without a size. Whether all of it is there, only its length tells.
int lengthTest(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    using namespace MediaLengthFixture;
    Source at;
    const auto ticks = [](int minutes) { return QString::number(qint64(minutes) * 60 * 10'000'000); };
    const auto serve = [&](const QString& name, const QByteArray& body, int minutes) {
        at.answers[name]
            = [&at, name, body](const QJsonObject&) { return at.plan(name, body.startsWith("\x1a") ? "mkv" : "mp4"); };
        at.files[name] = { body, false, false };
        at.runtimeTicks[name] = minutes < 0 ? QString("0") : ticks(minutes);
    };
    auto downloads = at.manager("length");
    const auto ends = [&](const QString& name, const char *state) {
        at.start(*downloads, name, true);
        at.waitForState(*downloads, name, state);
    };
    const QByteArray hour = matroska(3600), film = fragments(3600);
    // The converter broke off after 26 of 60 minutes, and the server ended the answer in good order.
    for (const auto& [name, body] : { std::pair { "mkv", hour }, std::pair { "mp4", film } }) {
        serve(name, body.first(body.size() * 26 / 60), 60);
        ends(name, "failed");
        const QString error = at.field(*downloads, name, "error").toString();
        require(error.startsWith("Incomplete: the server sent only 2") && error.endsWith(" of 60 minutes. Try again."),
            qPrintable(error));
        require(downloads->libraryFiles().isEmpty() && partsIn(downloads->destination()) == 0,
            "half a film is not offered offline");
        at.files[name].body = body;
        downloads->retry(at.row(*downloads, name));
        at.waitForState(*downloads, name, "complete");
        at.removeAndWait(*downloads, name);
    }
    // It cannot go on where it was, and the row knows.
    serve("paused", hour, 60);
    at.files["paused"].holdAt = 4096;
    at.start(*downloads, "paused", true);
    waitUntil([&] { return at.field(*downloads, "paused", "received").toLongLong() > 0; }, "a conversion runs");
    require(at.field(*downloads, "paused", "restarts").toBool(), "a conversion has no way back");
    downloads->pause(at.row(*downloads, "paused"));
    require(at.field(*downloads, "paused", "restarts").toBool(), "also while it is paused");
    at.removeAndWait(*downloads, "paused");
    // Broken off within a cluster, twice at the same place, and a film with nothing in it.
    const QByteArray minute = matroska(60), empty = matroska(0, 3600);
    for (const auto& [name, body, minutes] : { std::tuple { "torn", hour.first(hour.size() * 26 / 60), 60 },
             std::tuple { "short-torn", minute.first(minute.size() * 4 / 10), 1 }, std::tuple { "empty", empty, 60 },
             std::tuple { "index-only", indexed(3600).first(indexed(3600).indexOf("mdat") - 4), 60 } }) {
        serve(name, body, minutes);
        ends(name, "failed");
        downloads->retry(at.row(*downloads, name));
        at.waitForState(*downloads, name, "failed");
        // Counted by its questions: Qt may ask a server that closes the connection twice.
        require(at.calls[QString("download/") + name].size() == 2 && downloads->libraryFiles().isEmpty(),
            "what is broken is never taken, however often it comes");
        at.removeAndWait(*downloads, name);
    }
    // Whole as far as it goes, but neither its header nor the library ends there.
    serve("promise", matroska(1500, 3600), 60);
    ends("promise", "failed");
    at.removeAndWait(*downloads, "promise");
    // Its header alone says too much, which is no reason to throw a whole file away.
    serve("overstated", matroska(3600, 7200), 60);
    ends("overstated", "complete");
    serve("overstated-alone", matroska(3600, 7200), -1);
    ends("overstated-alone", "complete");
    // The header knows better than the library that the film is shorter.
    serve("wrong-title", matroska(3600, 3600), 90);
    ends("wrong-title", "complete");
    serve("credits", matroska(3600 - 110), 60);
    ends("credits", "complete");
    serve("no-title-length", hour, -1);
    ends("no-title-length", "complete");
    serve("not-understood", at.film, 60);
    at.files["not-understood"].body.replace("mvhd", "free");
    ends("not-understood", "complete");
    // Nothing but the library says that this one should be longer. The second
    // try ends at the same place, so that is how long it is, also after a restart.
    serve("library-is-wrong", hour, 90);
    ends("library-is-wrong", "failed");
    require(partsIn(downloads->destination()) == 1, "a whole file is not thrown away for that");
    downloads.reset();
    downloads = at.manager("length");
    downloads->retry(at.row(*downloads, "library-is-wrong"));
    at.waitForState(*downloads, "library-is-wrong", "complete");
    require(at.fetched["library-is-wrong"] == 2, "the viewer had it loaded once more");
    // The viewer can also take what there is.
    serve("kept", hour, 90);
    ends("kept", "failed");
    require(at.field(*downloads, "kept", "keep").toBool(), "the row offers it");
    downloads.reset();
    downloads = at.manager("length");
    require(at.field(*downloads, "kept", "keep").toBool(), "also after a restart");
    downloads->keep(at.row(*downloads, "kept"));
    at.waitForState(*downloads, "kept", "complete");
    require(at.fetched["kept"] == 1 && !at.field(*downloads, "kept", "keep").toBool(), "nothing is loaded again");
    // While it is loaded again there is nothing whole to keep.
    serve("half-again", hour, 90);
    ends("half-again", "failed");
    at.files["half-again"].holdAt = 4096;
    downloads->retry(at.row(*downloads, "half-again"));
    waitUntil([&] { return at.field(*downloads, "half-again", "received").toLongLong() == 4096; }, "it runs again");
    downloads->pause(at.row(*downloads, "half-again"));
    downloads->keep(at.row(*downloads, "half-again"));
    require(
        at.field(*downloads, "half-again", "state") == "paused" && !at.field(*downloads, "half-again", "keep").toBool(),
        "a piece is nothing to keep");
    at.removeAndWait(*downloads, "half-again");
    // A shorter version of a longer film.
    serve("versions", hour, 90);
    at.versionTicks["versions"] = { { "long", ticks(90) }, { "short", ticks(60) } };
    at.answers["versions"] = [&at](const QJsonObject& args) -> QJsonObject {
        if (args.contains("variantId") || args.contains("part"))
            return at.plan("versions", "mkv");
        return { { "pick",
            QJsonObject {
                { "kind", "download" }, { "variants", QJsonArray { QJsonObject { { "id", "short" } } } } } } };
    };
    at.start(*downloads, "versions", true);
    at.question(1)->complete({ { "variantId", "short" } });
    at.waitForState(*downloads, "versions", "complete");
    // One part of a film is no film cut short.
    at.answers["part"] = at.answers["versions"];
    at.runtimeTicks["part"] = ticks(120);
    at.start(*downloads, "part", true);
    at.question(2)->complete({ { "part", "1" } });
    at.waitForState(*downloads, "part", "complete");
    // Nor one that also names the version it is of. Only its source can say how long it is.
    serve("half", hour, 120);
    at.versionTicks["half"] = { { "long", ticks(120) }, { "short", ticks(60) } };
    QString said;
    at.answers["half"] = [&](const QJsonObject& args) -> QJsonObject {
        if (!args.contains("partId"))
            return { { "pick", QJsonObject { { "kind", "download" }, { "lasting", true } } } };
        auto plan = at.plan("half", "mkv");
        if (!said.isEmpty())
            plan.insert("runtimeTicks", said);
        return plan;
    };
    at.start(*downloads, "half", true);
    at.question(3)->complete({ { "variantId", "long" }, { "partId", "2" } });
    at.waitForState(*downloads, "half", "complete");
    at.removeAndWait(*downloads, "half");
    said = ticks(90);
    at.start(*downloads, "half", true);
    at.question(4)->complete({ { "variantId", "long" }, { "partId", "2" } });
    at.waitForState(*downloads, "half", "failed");
    return 0;
}

// What the drives of this test have free beyond Spool's own reserve.
std::atomic<qint64> roomLeft = 0;
DownloadVolume smallDrive(const QString& path)
{
    DownloadVolume volume { true, "ext4" };
    const bool roomy = path.contains("roomy");
    volume.mountPoint = roomy ? "/roomy" : "/small";
    volume.available = StorageSpace::LowThresholdBytes + (roomy ? 1'000'000'000 : roomLeft.load());
    return volume;
}

// The same drives, which let the first who asks wait for a while.
std::atomic<bool> drivesAnswer = true, askedByInterface = false;
std::atomic<int> drivesAsked = 0;
DownloadVolume slowDrive(const QString& path)
{
    if (!drivesAnswer && QThread::currentThread() == QCoreApplication::instance()->thread()) {
        askedByInterface = true;
    } else if (!drivesAnswer && drivesAsked++ == 0) {
        while (!drivesAnswer)
            QThread::msleep(5);
    }
    return smallDrive(path);
}
// Every look at a drive is over, and so is what followed from it.
void waitForDrives()
{
    for (int round = 0; round < 2; ++round) {
        waitUntil([] { return Async::driveThreads.isEmpty(); }, "the drives answer");
        QCoreApplication::processEvents();
    }
}

int spaceTest(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    Source at;
    const qint64 size = at.film.size();
    const auto sized = [&](const QString& name, int films) {
        at.files[name] = { at.film + QByteArray((films - 1) * size, 'x') };
        at.answers[name] = [&at, name, bytes = films * size](const QJsonObject&) {
            auto plan = at.plan(name);
            plan.insert("size", QString::number(bytes));
            return plan;
        };
    };
    const auto errorOf = [&](const DownloadManager& downloads, const QString& name) {
        return at.field(downloads, name, "error").toString();
    };
    // Only what does not fit waits, and it is said once.
    {
        roomLeft = 3 * size;
        auto downloads = at.manager("fits", smallDrive);
        at.toasts.clear();
        for (const auto name : { "big", "bigger" }) {
            sized(name, 10);
            at.start(*downloads, name);
            at.waitForState(*downloads, name, "paused");
        }
        for (const auto name : { "small", "smaller" }) {
            sized(name, 1);
            at.start(*downloads, name);
        }
        for (const auto name : { "small", "smaller" })
            at.waitForState(*downloads, name, "complete");
        for (const auto name : { "big", "bigger" }) {
            at.waitForState(*downloads, name, "paused");
            require(errorOf(*downloads, name).startsWith("Not enough space: needs "), "the row says why");
        }
        require(at.toasts.filter("Not enough space") == QStringList { "Not enough space for Title big. It is paused." },
            "a full drive is said once");
        // Another folder on another drive is not full.
        qputenv("SPOOL_DATA_HOME", at.root.filePath("roomy").toUtf8());
        downloads->resetDestination();
        require(downloads->destination().contains("roomy"), "the other drive is chosen");
        sized("elsewhere", 10);
        at.start(*downloads, "elsewhere");
        at.waitForState(*downloads, "elsewhere", "complete");
        // Room for one of them: it goes on by itself when something is deleted.
        roomLeft = 11 * size;
        at.files["big"].holdAt = 64;
        at.removeAndWait(*downloads, "small");
        waitUntil([&] { return at.fetched["big"] == 1; }, "a download goes on once there is room");
        SpoolTests::turn(200);
        require(at.field(*downloads, "bigger", "state") == "paused", "the room is given out once");
        at.release("big");
        at.waitForState(*downloads, "big", "complete");
        at.waitForState(*downloads, "bigger", "complete");
    }
    // A viewer's pause supersedes the automatic retry when room returns.
    {
        roomLeft = 0;
        auto downloads = at.manager("pause-all", smallDrive);
        sized("blocked", 1);
        at.start(*downloads, "blocked");
        at.waitForState(*downloads, "blocked", "paused");
        require(!downloads->activeTransfer(), "waiting for room needs no service");
        downloads->pauseAll();
        require(!savedRow(at.root.filePath("pause-all")).value("noSpace").toBool(), "the viewer decides when to go on");
    }
    // Two films that fit only one at a time.
    {
        roomLeft = size + size / 2;
        for (const auto name : { "first", "second" })
            sized(name, 1);
        at.files["first"].holdAt = 64;
        auto downloads = at.manager("shared", smallDrive);
        at.start(*downloads, "first");
        waitUntil([&] { return at.fetched["first"] == 1; }, "the first one runs");
        at.start(*downloads, "second");
        at.waitForState(*downloads, "second", "paused");
        require(errorOf(*downloads, "second").endsWith(" left beside the other downloads."),
            qPrintable(errorOf(*downloads, "second")));
        require(at.fetched["second"] == 0, "nothing is loaded that will not fit");
        at.release("first");
        at.waitForState(*downloads, "first", "complete");
        at.waitForState(*downloads, "second", "complete");
    }
    // The room goes while a film is on its way: another program took it.
    const auto large = [&](const QString& name) {
        at.files[name] = { at.film + QByteArray(9 * 1024 * 1024, 'x') };
        at.files[name].holdAt = 64;
        return at.files[name].body.size();
    };
    const auto runs = [&](const DownloadManager& downloads, const QString& name) {
        waitUntil([&] { return at.field(downloads, name, "received").toLongLong() == 64; }, "a part arrives");
    };
    const auto deleteSomething = [&](DownloadManager& downloads) {
        at.start(downloads, "something");
        downloads.cancel(at.row(downloads, "something"));
        downloads.remove(at.row(downloads, "something"));
    };
    {
        const qint64 bytes = large("taken");
        roomLeft = 2 * bytes;
        auto downloads = at.manager("taken", smallDrive);
        at.start(*downloads, "taken");
        runs(*downloads, "taken");
        roomLeft = bytes / 4;
        at.release("taken");
        at.waitForState(*downloads, "taken", "paused");
        const qint64 kept = at.field(*downloads, "taken", "received").toLongLong();
        require(errorOf(*downloads, "taken").startsWith("Not enough space: needs ") && kept < bytes,
            "it stops before the drive is full");
        // Nothing looks while a phone has Spool in the background.
        auto *look = downloads->findChild<QTimer *>("room");
        waitUntil([&] { return look && look->isActive(); }, "room is looked for while something waits for it");
        downloads->setBackground(true);
        deleteSomething(*downloads);
        waitForDrives();
        require(!look->isActive(), "but not in the background");
        roomLeft = 2 * bytes;
        downloads->setBackground(false);
        at.waitForState(*downloads, "taken", "complete");
        require(!look->isActive(), "nor when nothing waits");
    }
    // A drive that takes its time holds up its own download and nothing else.
    // The second one is paused meanwhile, and the third has all arrived by then.
    for (const int round : { 1, 2, 3 }) {
        const bool paused = round == 2;
        const QString name = QString("slow-%1").arg(round);
        qint64 bytes = large(name);
        if (round == 3) {
            bytes = 4 * 1024 * 1024 + 20'000;
            at.files[name].body.truncate(bytes);
        }
        roomLeft = 4 * bytes;
        auto downloads = at.manager(name, slowDrive);
        at.start(*downloads, name);
        runs(*downloads, name);
        drivesAsked = 0;
        drivesAnswer = askedByInterface = false;
        at.release(name);
        waitUntil([] { return drivesAsked > 0 || askedByInterface; }, "the drive is asked on the way");
        SpoolTests::turn(200);
        require(!askedByInterface && drivesAsked == 1, "by its own thread, once");
        require(at.field(*downloads, name, "state") == "downloading"
                && (round == 3 || at.field(*downloads, name, "received").toLongLong() < bytes),
            "nothing goes on before it answers");
        if (paused) {
            downloads->pause(at.row(*downloads, name));
            const qint64 kept = at.field(*downloads, name, "received").toLongLong();
            at.files[name].holdAt = kept + 64;
            downloads->resume(at.row(*downloads, name));
            waitUntil([&] { return at.field(*downloads, name, "received").toLongLong() == kept + 64; },
                qPrintable(QString("it goes on from %1, not %2 ").arg(kept).arg(at.offsets[name])
                    + at.field(*downloads, name, "state").toString()));
            // The first look only ends now, and finds the drive full.
            roomLeft = 0;
        }
        drivesAnswer = true;
        waitForDrives();
        require(at.field(*downloads, name, "state") != "paused", "a late answer changes nothing");
        roomLeft = 4 * bytes;
        at.release(name);
        at.waitForState(*downloads, name, "complete");
        require(downloaded(*downloads) == at.files[name].body && at.fetched[name] == (paused ? 2 : 1),
            "the file is whole, and loaded once");
    }
    // A conversion without a size grows into the room of a film beside it.
    for (const bool filmFirst : { false, true }) {
        const QString film = QString("reserved-%1").arg(filmFirst), growing = QString("growing-%1").arg(filmFirst);
        const qint64 bytes = large(film);
        large(growing);
        at.files[growing].length = at.files[growing].validator = false;
        roomLeft = 2 * bytes;
        auto downloads = at.manager(film, smallDrive);
        at.start(*downloads, film);
        runs(*downloads, film);
        at.start(*downloads, growing, true);
        runs(*downloads, growing);
        roomLeft = bytes / 4;
        // Its part goes with it, and so the room is there again.
        QObject::connect(
            downloads.get(), &DownloadManager::toastRequested, downloads.get(), [bytes] { roomLeft = 2 * bytes; });
        at.release(filmFirst ? film : growing);
        at.waitForState(*downloads, growing, "paused");
        at.release(film);
        at.waitForState(*downloads, film, "complete");
        require(at.fetched[film] == 1, "the film keeps its room");
    }
#ifdef Q_OS_UNIX
    // The drive refuses a write before Spool looked again.
    {
        const qint64 bytes = large("refused-write");
        roomLeft = 2 * bytes;
        auto downloads = at.manager("refused-write", smallDrive);
        at.start(*downloads, "refused-write");
        runs(*downloads, "refused-write");
        roomLeft = 0;
        const auto ignored = std::signal(SIGXFSZ, SIG_IGN);
        rlimit usual {};
        require(getrlimit(RLIMIT_FSIZE, &usual) == 0, "the usual limit");
        rlimit small = usual;
        small.rlim_cur = 1024 * 1024;
        require(setrlimit(RLIMIT_FSIZE, &small) == 0, "a small limit");
        at.release("refused-write");
        at.waitForState(*downloads, "refused-write", "paused");
        require(setrlimit(RLIMIT_FSIZE, &usual) == 0, "the usual limit again");
        std::signal(SIGXFSZ, ignored);
        roomLeft = 2 * bytes;
        deleteSomething(*downloads);
        at.waitForState(*downloads, "refused-write", "complete");
    }
#endif
    // Room that was made while Spool was closed.
    {
        roomLeft = 0;
        sized("closed", 1);
        auto downloads = at.manager("closed-ledger", smallDrive);
        at.start(*downloads, "closed");
        at.waitForState(*downloads, "closed", "paused");
        downloads.reset();
        roomLeft = 2 * size;
        downloads = at.manager("closed-ledger", smallDrive);
        at.waitForState(*downloads, "closed", "complete");
    }
    // Nobody knows what a conversion needs. The queue waits for one press.
    {
        roomLeft = -1;
        const QStringList names { "converted-1", "converted-2", "converted-3", "converted-4" };
        auto downloads = at.manager("converted", smallDrive);
        at.toasts.clear();
        for (const auto& name : names)
            at.start(*downloads, name, true);
        for (const auto& name : names)
            at.waitForState(*downloads, name, "paused");
        require(at.toasts.filter("Not enough space").size() == 1 && at.asked("download", "converted-3") == 0
                && at.asked("download", "converted-4") == 0,
            "a full drive is not tried again for every conversion");
        roomLeft = 100 * size;
        downloads->resumeAll();
        for (const auto& name : names)
            at.waitForState(*downloads, name, "complete");
    }
    return 0;
}

// An account without the right to download: once is enough to know.
int refusedTest(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    Source at;
    QStringList season;
    for (int episode = 1; episode <= 12; ++episode)
        season.append("episode-" + QString::number(episode));
    const QString sentence = "This server does not let this account download.";
    int asked = 0;
    QString allowed;
    for (const auto& name : std::as_const(season)) {
        at.answers[name] = [&, name](const QJsonObject&) -> QJsonObject {
            ++asked;
            if (name != allowed)
                return { { "error", "download_permission_denied" } };
            return at.plan(name);
        };
    }
    auto downloads = at.manager("refused");
    const auto count = [&](const char *state) {
        return std::ranges::count_if(
            season, [&](const auto& name) { return at.field(*downloads, name, "state") == state; });
    };
    at.toasts.clear();
    at.startSeason(*downloads, season);
    waitUntil([&] { return count("failed") == season.size(); }, "the season ends");
    require(asked <= 2, "only what was under way asked the server");
    for (const auto& name : std::as_const(season))
        require(at.field(*downloads, name, "error") == sentence, "every row says why");
    require(at.toasts.filter(sentence) == QStringList { "Orbital Watch: " + sentence }
            && at.toasts.filter("failed").isEmpty(),
        "and one message says it for all");
    // An account that may download some of them: the others are still asked for.
    allowed = "episode-1";
    asked = 0;
    downloads->retryAll();
    waitUntil([&] { return count("complete") == 1; }, "the allowed one arrives");
    const int before = asked;
    downloads->retryAll();
    waitUntil([&] { return count("failed") == season.size() - 1; }, "the others are refused");
    require(asked - before == season.size() - 1, "each on its own");
    // What may only be about one title ends no other.
    const QList<std::pair<QString, QJsonObject>> single { { "status", { { "status", 403 } } },
        { "item", { { "error", "download_not_permitted" } } } };
    for (const auto& [name, answer] : single) {
        const QStringList titles { name + "-1", name + "-2", name + "-3", name + "-4" };
        for (const auto& title : { titles[0], titles[1] })
            at.answers[title] = [answer](const QJsonObject&) { return answer; };
        auto queue = at.manager("single-" + name);
        at.startSeason(*queue, titles);
        for (const auto& title : { titles[2], titles[3] })
            at.waitForState(*queue, title, "complete");
        for (const auto& title : { titles[0], titles[1] })
            at.waitForState(*queue, title, "failed");
    }
    return 0;
}
// An account that cannot be used for now: what it still has to fetch waits, says
// for what, and goes on by itself.
int accountsTest(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    Source at;
    const auto waiting = [&](const DownloadManager& downloads, const QString& name, const char *reason) {
        waitUntil([&] { return at.field(downloads, name, "waiting") == reason; },
            qPrintable(name + " waits for " + reason + ", not " + at.field(downloads, name, "waiting").toString() + ' '
                + at.field(downloads, name, "state").toString() + ": "
                + at.field(downloads, name, "error").toString()));
        require(at.field(downloads, name, "state") == "queued", "it is not over");
    };
    // The sign-in is refused, by the source or by the file's own server.
    for (const bool byFile : { false, true }) {
        const QString first = byFile ? "file" : "source";
        bool expired = !byFile;
        const auto answer = [&](const QString& name) {
            return [&, name](const QJsonObject&) -> QJsonObject {
                if (expired)
                    return { { "error", "auth_required" } };
                expired = byFile && at.fetched[first] == 0;
                return at.plan(name);
            };
        };
        at.answers[first] = answer(first);
        at.answers[first + "-next"] = answer(first + "-next");
        at.refusals[first] = byFile ? 1 : 0;
        auto downloads = at.manager("expired-" + first);
        at.start(*downloads, first);
        waiting(*downloads, first, "signIn");
        const auto asked = at.asked("download", first);
        at.start(*downloads, first + "-next");
        waiting(*downloads, first + "-next", "signIn");
        require(at.asked("download", first) == asked && at.asked("download", first + "-next") == 0,
            "nobody asks a source that needs a sign-in");
        expired = false;
        ++at.fetched[first];
        at.addAccount("queue");
        at.waitForState(*downloads, first, "complete");
        at.waitForState(*downloads, first + "-next", "complete");
    }
    // An address can be older than the sign-in, once.
    {
        auto downloads = at.manager("old-address");
        at.refusals["old"] = 1;
        at.start(*downloads, "old");
        at.waitForState(*downloads, "old", "complete");
        at.refusals["never"] = 100;
        at.start(*downloads, "never");
        at.waitForState(*downloads, "never", "failed");
        require(at.fetched["never"] == 2 && at.field(*downloads, "never", "error").toString().startsWith("Sign in"),
            "a file that is always refused says so after one fresh address");
    }
    // A second try is due when its account has another address.
    {
        at.refusal = { { "status", 503 }, { "retryAfter", "5" } };
        at.refusals["before"] = 100;
        at.answers["moved"] = [&](const QJsonObject&) { return at.plan("before"); };
        auto downloads = at.manager("moved");
        at.start(*downloads, "moved");
        const auto retry = [&] { return downloads->findChild<QTimer *>("retry"); };
        waitUntil([&] { return retry() != nullptr; }, "the server asks for a moment");
        retry()->stop();
        at.answers["moved"] = [&](const QJsonObject&) { return at.plan("after"); };
        at.addAccount("queue");
        retry()->start(0);
        at.waitForState(*downloads, "moved", "complete");
        require(at.fetched["before"] == 1 && at.fetched["after"] == 1, "the new address is asked for, not the old one");
        at.refusal = { { "status", 401 } };
    }
    // The viewer decides about a certificate: once for all that waits.
    for (const bool trusted : { false, true }) {
        const QStringList names { trusted ? "trusted" : "declined", trusted ? "trusted-too" : "declined-too" };
        for (const auto& name : names)
            at.answers[name] = [&, name](const QJsonObject&) -> QJsonObject {
                return { { "url", at.secureOrigin + "/file/" + name }, { "container", "mp4" } };
            };
        auto downloads = at.manager(names.front());
        for (const auto& name : names)
            at.start(*downloads, name);
        for (const auto& name : names)
            waiting(*downloads, name, "certificate");
        require(at.trust.pending(), "the viewer is asked");
        if (trusted)
            at.trust.trustOnce();
        else
            at.trust.cancel();
        for (const auto& name : names)
            at.waitForState(*downloads, name, trusted ? "complete" : "failed");
        require(!at.trust.pending(), "and not asked again");
        if (!trusted)
            require(at.field(*downloads, names.front(), "error").toString().contains("certificate"),
                "a declined certificate is named");
    }
    // The source itself cannot reach a server it does not trust.
    {
        const QString first = at.account;
        at.account = at.addAccount("secure", at.secureOrigin);
        auto downloads = at.manager("secure");
        at.trust.forgetUnusedOrigins({ QUrl(at.secureOrigin) }, {}, {});
        at.start(*downloads, "secure");
        waiting(*downloads, "secure", "certificate");
        at.trust.trustOnce();
        at.waitForState(*downloads, "secure", "complete");
        at.account = first;
    }
    // The credential store is locked when Spool starts.
    {
        const auto downloads = at.manager("locked");
        at.files["locked"] = { at.film, true, true, 64 };
        at.start(*downloads, "locked");
        waitUntil([&] { return at.field(*downloads, "locked", "received").toLongLong() == 64; }, "some of it arrives");
    }
    at.release("locked");
    at.close(); // Ends once every sign-in is stored.
    const QString secret = CredentialStore::load(at.account);
    require(!secret.isEmpty(), "the sign-in is stored");
    CredentialStore::remove(at.account);
    at.open();
    {
        auto downloads = at.manager("locked");
        waiting(*downloads, "locked", "credentials");
        require(CredentialStore::save(at.account, secret), "the store opens");
        downloads->unlock(at.row(*downloads, "locked"));
        at.waitForState(*downloads, "locked", "complete");
        // Turned off, an account is not waited for.
        at.answers["off"] = [](const QJsonObject&) -> QJsonObject { return { { "error", "auth_required" } }; };
        at.start(*downloads, "off");
        waiting(*downloads, "off", "signIn");
        at.registry->setAccountEnabled(at.account, false);
        at.waitForState(*downloads, "off", "failed");
        require(at.field(*downloads, "off", "error").toString().startsWith("Account unavailable"), "and it says so");
    }
    return 0;
}
} // namespace

[[maybe_unused]] const bool answersRegistered = SpoolTests::registerTest("download-answers", answersTest);
[[maybe_unused]] const bool busyServerRegistered = SpoolTests::registerTest("download-busy-server", busyServerTest);
[[maybe_unused]] const bool lengthRegistered = SpoolTests::registerTest("download-length", lengthTest);
[[maybe_unused]] const bool spaceRegistered = SpoolTests::registerTest("download-space", spaceTest);
[[maybe_unused]] const bool refusedRegistered = SpoolTests::registerTest("download-refused", refusedTest);
[[maybe_unused]] const bool seasonsRegistered = SpoolTests::registerTest("download-seasons", seasonsTest);
[[maybe_unused]] const bool accountsRegistered = SpoolTests::registerTest("download-accounts", accountsTest);
