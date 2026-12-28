#include "provider/ProviderStore.h"
#include "ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "cache/DatabaseManager.h"
#include "provider/ProviderRegistry.h"
#ifdef Q_OS_ANDROID
#include <QJniObject>
#elif defined(Q_OS_LINUX)
#include "LentFiles.h"
#endif

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonArray>
#include <QMutex>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>

using namespace Spool;

namespace {

void require(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << "spool-test-require: provider-store: " << message << '\n';
        std::exit(1);
    }
}

// The store's "providers:" log lines, as the app's log would carry them.
QStringList g_providerLines;
QMutex g_providerLinesMutex;

void collectProviderLines(QtMsgType, const QMessageLogContext&, const QString& message)
{
    if (!message.startsWith(QStringLiteral("providers:")))
        return;
    const QMutexLocker lock(&g_providerLinesMutex);
    g_providerLines.append(message);
}

bool logged(const QString& line)
{
    const QMutexLocker lock(&g_providerLinesMutex);
    return g_providerLines.contains(line);
}

void waitUntil(const std::function<bool()>& condition, const char *message)
{
    require(SpoolTests::waitForEvent(condition), message);
}

// A request written to a connection the system already closed: it fails at
// once, in transport, with no status.
class DeadConnectionReply final : public QNetworkReply {
public:
    explicit DeadConnectionReply(const QNetworkRequest& request)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(QNetworkAccessManager::GetOperation);
        setError(QNetworkReply::UnknownNetworkError, {});
        open(QIODevice::ReadOnly);
        setFinished(true);
    }
    void abort() override { }

protected:
    qint64 readData(char *, qint64) override
    {
        return -1;
    }
};

// The store only follows https links; this sends every one of them to the
// local fixture server instead, as http://127.0.0.1:<port>/<host><path>.
class LocalNetwork final : public QNetworkAccessManager {
public:
    quint16 port = 0;
    // Host and path ("checks.test/official.json") whose next request meets a
    // dead connection.
    QSet<QString> deadOnce;

protected:
    QNetworkReply *createRequest(Operation operation, const QNetworkRequest& request, QIODevice *data) override
    {
        if (deadOnce.remove(request.url().host() + request.url().path()))
            return new DeadConnectionReply(request);
        QNetworkRequest local(request);
        QUrl url = request.url();
        url.setPath(QLatin1Char('/') + url.host() + url.path());
        url.setScheme(QStringLiteral("http"));
        url.setHost(QStringLiteral("127.0.0.1"));
        url.setPort(port);
        local.setUrl(url);
        return QNetworkAccessManager::createRequest(operation, local, data);
    }
};

QVariantMap entryFor(const QByteArray& archive, const QString& id, const QString& version, const QString& url)
{
    return { { QStringLiteral("id"), id }, { QStringLiteral("name"), QStringLiteral("Fixture ") + id },
        { QStringLiteral("version"), version }, { QStringLiteral("format"), 3 }, { QStringLiteral("url"), url },
        { QStringLiteral("sha256"),
            QString::fromLatin1(QCryptographicHash::hash(archive, QCryptographicHash::Sha256).toHex()) } };
}

// A release built for a newer host: it declares a capability this one does
// not know, as Jellyfin 0.2.18's liveTv is to a host from before Live TV.
QByteArray newerHostArchive(const QString& id, const QString& version)
{
    auto contents = ProviderFixture::package(id, version);
    QJsonObject manifest = QJsonDocument::fromJson(contents.files.value(QStringLiteral("manifest.json"))).object();
    QJsonArray capabilities = manifest.value(QStringLiteral("capabilities")).toArray();
    capabilities.append(QStringLiteral("capabilityFromANewerHost"));
    manifest.insert(QStringLiteral("capabilities"), capabilities);
    contents.files.insert(QStringLiteral("manifest.json"), QJsonDocument(manifest).toJson());
    return ProviderFixture::archive(contents);
}

QByteArray catalog(const QVariantList& entries)
{
    return QJsonDocument(QJsonObject { { QStringLiteral("providers"), QJsonArray::fromVariantList(entries) } })
        .toJson();
}

bool listed(const QVariantList& entries, const QString& id, const char *flag = nullptr)
{
    for (const QVariant& value : entries) {
        const QVariantMap entry = value.toMap();
        if (entry.value(QStringLiteral("id")) == id)
            return !flag || entry.value(QLatin1String(flag)).toBool();
    }
    return false;
}

} // namespace

SPOOL_TEST_MAIN("provider-store")
{
    QCoreApplication app(argc, argv);

    struct Case {
        const char *input;
        const char *feed;
    };
    for (const Case& row : std::initializer_list<Case> {
             { "github.com/spool-player/spool-jellyfin",
                 "https://github.com/spool-player/spool-jellyfin/releases/latest/download/spool-provider.json" },
             { "https://github.com/o/r.git", "https://github.com/o/r/releases/latest/download/spool-provider.json" },
             { "https://github.com/o/r/tree/main/logic",
                 "https://github.com/o/r/releases/latest/download/spool-provider.json" },
             { "https://github.com/o/r/releases/download/v1.0.0/o.r-1.0.0.tar.zst",
                 "https://github.com/o/r/releases/download/v1.0.0/spool-provider.json" },
             { "https://github.com/o/r/releases/download/v1.0.0/o.r-1.0.0.szo",
                 "https://github.com/o/r/releases/download/v1.0.0/spool-provider.json" },
             { "https://gitlab.com/group/sub/project",
                 "https://gitlab.com/group/sub/project/-/releases/permalink/latest/downloads/spool-provider.json" },
             { "https://gitlab.com/group/project/-/releases",
                 "https://gitlab.com/group/project/-/releases/permalink/latest/downloads/spool-provider.json" },
             { "https://gitlab.example.org/team/provider",
                 "https://gitlab.example.org/team/provider/-/releases/permalink/latest/downloads/spool-provider.json" },
             { "http://example.org/feeds/mine.json", "https://example.org/feeds/mine.json" },
             { "example.org", "https://example.org/spool-provider.json" },
             { "https://user.github.io/provider/", "https://user.github.io/provider/spool-provider.json" },
             { "", "" },
         }) {
        const QString actual = ProviderStore::feedUrlFor(QLatin1String(row.input)).toString();
        if (actual != QLatin1String(row.feed)) {
            std::cerr << row.input << " -> " << actual.toStdString() << '\n';
            require(false, "a link resolves to where its feed is published");
        }
    }

    QHash<QByteArray, QByteArray> routes;
    QHash<QByteArray, QPointer<QTcpSocket>> heldReplies;
    QHash<QByteArray, QByteArray> redirects;
    // Paths that answer with an ETag, and how many conditional requests were
    // answered 304.
    QHash<QByteArray, QByteArray> etags;
    int notModified = 0;
    QList<QByteArray> requested;
    int requests = 0;
    std::function<void()> onRequest;
    const auto respond = [&routes, &etags](QTcpSocket *socket, const QByteArray& path) {
        const bool found = routes.contains(path);
        const QByteArray body = routes.value(path);
        const QByteArray etag = etags.value(path);
        socket->write((found ? "HTTP/1.1 200 OK" : "HTTP/1.1 404 Not Found")
            + (etag.isEmpty() ? QByteArray() : "\r\nETag: " + etag)
            + QByteArray("\r\nConnection: close\r\nContent-Length: ") + QByteArray::number(body.size()) + "\r\n\r\n"
            + body);
        socket->disconnectFromHost();
    };
    QTcpServer server;
    require(server.listen(QHostAddress::LocalHost), "fixture server listens");
    QObject::connect(&server, &QTcpServer::newConnection, &app, [&] {
        while (QTcpSocket *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            const auto readRequest = [&, socket] {
                const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                socket->setProperty("request", request);
                if (!request.contains("\r\n\r\n"))
                    return;
                ++requests;
                const QByteArray path = request.split(' ').value(1);
                requested.append(path);
                if (onRequest)
                    onRequest();
                if (const auto destination = redirects.value(path); !destination.isEmpty()) {
                    socket->write("HTTP/1.1 302 Found\r\nLocation: " + destination
                        + "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
                    socket->disconnectFromHost();
                    return;
                }
                if (path.startsWith("/pending.test/"))
                    return;
                if (const QByteArray etag = etags.value(path);
                    !etag.isEmpty() && request.contains("If-None-Match: " + etag + "\r\n")) {
                    ++notModified;
                    socket->write("HTTP/1.1 304 Not Modified\r\nETag: " + etag
                        + "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
                    socket->disconnectFromHost();
                    return;
                }
                if (heldReplies.contains(path))
                    heldReplies[path] = socket;
                else
                    respond(socket, path);
            };
            QObject::connect(socket, &QTcpSocket::readyRead, socket, readRequest);
            if (socket->bytesAvailable())
                readRequest();
        }
    });
    LocalNetwork network;
    network.port = server.serverPort();

    QTemporaryDir directory;
    require(directory.isValid(), "temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "database opens");
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(directory.filePath(QStringLiteral("providers")));
    registry.loadModules();
    QCoro::waitFor(registry.restore());

    {
        const QString key = QStringLiteral("providers/origins/1");
        const QString saved = QStringLiteral(
            R"({"kept":{"channel":"url","feed":"https://example.test/feed.json","dismissedVersion":"2"}})");
        QCoro::waitFor(database.saveSettings({ { key, saved } }));
        QCoro::waitFor(registry.install(ProviderFixture::package("fixture.retry")));
        auto db = QSqlDatabase::addDatabase("QSQLITE", "origins-fault");
        db.setDatabaseName(directory.filePath("state.sqlite"));
        require(db.open() && QSqlQuery(db).exec("ALTER TABLE kv RENAME TO unavailable"), "fail the origins read");
        ProviderStore store(&registry, &database, &network, QUrl("https://store.test/"));
        int notices = 0;
        QObject::connect(&store, &ProviderStore::problem, [&] { ++notices; });
        // A successful retry can supersede a failed read whose continuation is still queued.
        waitUntil([&] { return notices > 0; }, "a failed origins read is reported");
        require(QSqlQuery(db).exec("ALTER TABLE unavailable RENAME TO kv"), "restore the origins table");
        store.uninstall("fixture.retry");
        waitUntil([&] { return !registry.module("fixture.retry"); }, "uninstall retries the origins read");
        require(QJsonDocument::fromJson(QCoro::waitFor(database.loadSettingAsync(key)).toUtf8())
                == QJsonDocument::fromJson(saved.toUtf8()),
            "an origins read failure cannot erase another source's feed and dismissal");
        QCoreApplication::processEvents();
        require(notices == 1, "a failed origins read is reported once");
        db = {};
        QSqlDatabase::removeDatabase("origins-fault");
        QCoro::waitFor(database.saveSettings({ { key, QString() } }));
    }

    {
        const QUrl pendingBase(QStringLiteral("https://pending.test/"));
        auto pendingNetwork = std::make_unique<LocalNetwork>();
        pendingNetwork->port = server.serverPort();
        ProviderStore store(&registry, &database, pendingNetwork.get(), pendingBase);
        const int before = requests;
        store.refresh(false);
        waitUntil([&] { return requests > before; }, "catalogue request reaches the stalled server");
        pendingNetwork.reset();
        waitUntil([&] { return !store.loading(); }, "deleting the network manager settles the pending catalogue");
        require(!store.error().isEmpty(), "the cancelled catalogue reports a network error");

        auto discarded = std::make_unique<ProviderStore>(&registry, &database, &network, pendingBase);
        const int beforeDiscard = requests;
        discarded->addFromUrl(QStringLiteral("https://pending.test/spool-provider.json"));
        waitUntil([&] { return requests > beforeDiscard; }, "the feed request reaches the stalled server");
        const QPointer<QNetworkReply> reply(network.findChild<QNetworkReply *>());
        require(reply && !reply->isFinished(), "the store has a reply in flight");
        discarded.reset();
        waitUntil(
            [&] {
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                return !reply;
            },
            "destroying the store aborts and deletes its feed reply");
    }

    {
        DatabaseManager isolated;
        require(isolated.initialize(directory.filePath("removal.sqlite")), "removal database opens");
        ProviderRegistry owner(&isolated);
        owner.setInstallDirectory(directory.filePath("removal"));
        owner.loadModules();
        QCoro::waitFor(owner.restore());
        const QString id = "fixture.retained";
        QCoro::waitFor(owner.install(ProviderFixture::package(id)));
        const auto viewer = owner.finishSetup({},
            { { "module", id }, { "account", "viewer" }, { "label", "Viewer" }, { "configuration", QVariantMap {} } });
        waitUntil([&] { return owner.accountSaved(viewer); }, "the account is on disk");
        const QString origins = "providers/origins/1";
        const QString saved = R"({"fixture.retained":{"channel":"file"}})";
        QCoro::waitFor(isolated.saveSettings(
            { { origins, saved }, { "providers/accounts/2", R"({"format":3,"accounts":{"shape":"unknown"}})" } }));
        ProviderStore store(&owner, &isolated, &network, QUrl("https://store.test/"));
        bool refused = false;
        QObject::connect(&owner, &ProviderRegistry::problem, &store, [&] { refused = true; });
        store.uninstall(id);
        waitUntil([&] { return refused && !owner.removingAccount(viewer); }, "the account removal was refused");
        require(owner.module(id) && QCoro::waitFor(isolated.loadSettingAsync(origins)) == saved,
            "a refused removal keeps the installed provider's update origin");
    }

    const QByteArray v1 = ProviderFixture::archive(ProviderFixture::package(QStringLiteral("fixture.test")));
    const QByteArray v2
        = ProviderFixture::archive(ProviderFixture::package(QStringLiteral("fixture.test"), QStringLiteral("1.1.0")));
    const QByteArray other = ProviderFixture::archive(ProviderFixture::package(QStringLiteral("fixture.other")));
    const QByteArray linked = ProviderFixture::archive(ProviderFixture::package(QStringLiteral("fixture.linked")));
    redirects.insert("/store.test/v1.tar.zst", "https://cdn.test/v1.tar.zst");
    routes.insert("/cdn.test/v1.tar.zst", v1);
    redirects.insert("/downgrade.test/spool-provider.json", "http://cdn.test/insecure?proof=fixture-secret");
    routes.insert("/store.test/v2.tar.zst", v2);
    routes.insert("/store.test/other.tar.zst", other);
    routes.insert("/feed.test/linked.tar.zst", linked);
    QVariantMap tampered = entryFor(other, QStringLiteral("fixture.bad"), QStringLiteral("1.0.0"),
        QStringLiteral("https://store.test/other.tar.zst"));
    routes.insert("/store.test/official.json",
        catalog({ entryFor(v1, QStringLiteral("fixture.test"), QStringLiteral("1.0.0"),
                      QStringLiteral("https://store.test/v1.tar.zst")),
            tampered,
            QVariantMap { { QStringLiteral("id"), QStringLiteral("insecure") },
                { QStringLiteral("name"), QStringLiteral("x") }, { QStringLiteral("version"), QStringLiteral("1.0.0") },
                { QStringLiteral("url"), QStringLiteral("http://x/y") },
                { QStringLiteral("sha256"), QString(64, QLatin1Char('0')) } } }));
    routes.insert("/store.test/index.json",
        catalog({ entryFor(other, QStringLiteral("fixture.other"), QStringLiteral("1.0.0"),
            QStringLiteral("https://store.test/other.tar.zst")) }));
    routes.insert("/feed.test/spool-provider.json",
        QJsonDocument(QJsonObject::fromVariantMap(entryFor(linked, QStringLiteral("fixture.linked"),
                          QStringLiteral("1.0.0"), QStringLiteral("https://feed.test/linked.tar.zst"))))
            .toJson());

    {
        const auto key = QStringLiteral("providers/origins/1");
        const auto damaged = QStringLiteral("{damaged");
        QCoro::waitFor(database.saveSettings({ { key, damaged } }));
        QCoro::waitFor(registry.install(ProviderFixture::package("fixture.removable")));
        ProviderStore store(&registry, &database, &network, QUrl("https://store.test/"));
        int notices = 0;
        QObject::connect(&store, &ProviderStore::problem, [&] { ++notices; });
        store.refresh(true);
        waitUntil([&] { return !store.loading() && notices == 1; }, "the damaged update settings are reported");
        for (int attempt = 1; attempt <= 2; ++attempt) {
            store.install("fixture.test");
            waitUntil([&] { return notices >= attempt + 1; }, "the refused install reports a problem");
            require(notices == attempt + 1 && !registry.module("fixture.test"),
                "every install refused for unreadable origins explains why");
        }
        store.uninstall("fixture.removable");
        waitUntil([&] { return !registry.module("fixture.removable"); }, "damaged origins allow uninstall");
        require(QCoro::waitFor(database.loadSettingAsync(key)) == damaged, "uninstall preserves unreadable origins");
        QCoro::waitFor(database.saveSettings({ { key, QString() } }));
    }
    QStringList installed;
    QStringList problems;
    {
        ProviderStore store(&registry, &database, &network, QUrl(QStringLiteral("https://store.test/")));
        QObject::connect(
            &store, &ProviderStore::installed, [&](const QString& id, const QString&) { installed.append(id); });
        QObject::connect(&store, &ProviderStore::problem, [&](const QString& message) { problems.append(message); });
        require(listed(store.official(), QStringLiteral("spool.jellyfin"), "installed"),
            "bundled providers are listed before the store answers");

        store.refresh(true);
        waitUntil([&] { return !store.loading(); }, "the catalogue loads");
        require(store.error().isEmpty(), "the catalogue loads without error");
        require(listed(store.official(), QStringLiteral("fixture.test"), "compatible")
                && !listed(store.official(), QStringLiteral("insecure")),
            "entries without an https link and a digest are skipped");
        require(listed(store.community(), QStringLiteral("fixture.other")), "community providers are listed");

        QVariantList transferHistory;
        QObject::connect(&store, &ProviderStore::busyChanged, [&] {
            for (const auto& transfer : store.transfers())
                transferHistory.append(transfer);
        });
        store.install(QStringLiteral("fixture.test"));
        waitUntil([&] { return installed.contains(QStringLiteral("fixture.test")); }, "a store install completes");
        require(registry.module(QStringLiteral("fixture.test")), "and registers the provider");
        require(requested.contains("/cdn.test/v1.tar.zst"), "a public package can move to an HTTPS CDN");
        bool downloaded = false, installing = false;
        for (const auto& transfer : transferHistory) {
            const auto row = transfer.toMap();
            require(row.value("id") == "fixture.test" && row.value("name") == "Fixture fixture.test",
                "transfer progress belongs to the selected provider");
            downloaded
                |= row.value("received").toLongLong() == v1.size() && row.value("total").toLongLong() == v1.size();
            installing |= row.value("state") == "installing";
        }
        require(downloaded && installing && store.transfers().isEmpty(),
            "download byte progress reaches validation/installation then closes on success");
        require(
            listed(store.official(), QStringLiteral("fixture.test"), "installed"), "the listing shows it installed");

        store.install(QStringLiteral("fixture.bad"));
        waitUntil([&] { return !problems.isEmpty(); }, "a mismatching download is reported");
        require(
            problems.last().contains(QStringLiteral("didn’t match")) && !registry.module(QStringLiteral("fixture.bad")),
            "a download whose digest or identity differs is never installed");

        require(store.transfers().isEmpty(), "failed validation closes the progress popup too");
        store.install(QStringLiteral("fixture.other"));
        waitUntil([&] { return installed.contains(QStringLiteral("fixture.other")); }, "a community install completes");

        store.addFromUrl(QStringLiteral("feed.test"));
        waitUntil(
            [&] { return installed.contains(QStringLiteral("fixture.linked")); }, "a provider installs from a link");
        require(
            listed(store.community(), QStringLiteral("fixture.linked"), "fromUrl"), "and is listed as added by link");
        problems.clear();
        store.addFromUrl(QStringLiteral("https://nowhere.test/"));
        waitUntil([&] { return !problems.isEmpty(); }, "a missing feed is reported");
        require(problems.last().contains(QStringLiteral("No spool-provider.json")), "as a missing feed");
        problems.clear();
        store.addFromUrl(QStringLiteral("https://downgrade.test/"));
        waitUntil([&] { return !problems.isEmpty(); }, "an insecure provider feed redirect is refused");
        require(!requested.contains("/cdn.test/insecure?proof=fixture-secret")
                && !problems.last().contains(QStringLiteral("fixture-secret")),
            "the insecure peer is never contacted and errors do not echo redirect secrets");
    }

    // A fresh store (a later launch) installing before its update check must
    // keep what the previous one remembered about where providers came from.
    routes.insert("/store.test/official.json",
        catalog({ entryFor(v2, QStringLiteral("fixture.test"), QStringLiteral("1.1.0"),
            QStringLiteral("https://store.test/v2.tar.zst")) }));
    {
        ProviderStore store(&registry, &database, &network, QUrl(QStringLiteral("https://store.test/")));
        store.uninstall(QStringLiteral("fixture.other"));
        waitUntil([&] { return !registry.module(QStringLiteral("fixture.other")); }, "a provider can be removed");
        waitUntil([&] { return listed(store.community(), QStringLiteral("fixture.linked"), "fromUrl"); },
            "providers added by link are remembered across launches");
        QCoro::waitFor(registry.install(ProviderFixture::package(QStringLiteral("fixture.manual"))));
        require(listed(store.community(), QStringLiteral("fixture.manual"), "installed"),
            "an installed provider is listed even with no catalogue entry for it");

        store.checkForUpdates(QStringLiteral("ask"));
        waitUntil([&] { return store.updates().size() == 1; }, "a newer official release is offered");
        require(registry.module(QStringLiteral("fixture.test"))->manifest.version == QStringLiteral("1.0.0"),
            "asking does not install");
        installed.clear();
        QObject::connect(
            &store, &ProviderStore::installed, [&](const QString& id, const QString&) { installed.append(id); });
        store.checkForUpdates(QStringLiteral("auto"));
        waitUntil([&] { return installed.contains(QStringLiteral("fixture.test")); }, "automatic updates install");
        require(registry.module(QStringLiteral("fixture.test"))->manifest.version == QStringLiteral("1.1.0")
                && store.updates().isEmpty(),
            "the new version replaces the old and the offer goes away");
    }

    // A curated build (Google Play, the App Store) installs from the store's
    // catalogues and never follows a provider's own link.
    const QByteArray linkedV2
        = ProviderFixture::archive(ProviderFixture::package(QStringLiteral("fixture.linked"), QStringLiteral("1.1.0")));
    routes.insert("/feed.test/linked2.tar.zst", linkedV2);
    routes.insert("/feed.test/spool-provider.json",
        QJsonDocument(QJsonObject::fromVariantMap(entryFor(linkedV2, QStringLiteral("fixture.linked"),
                          QStringLiteral("1.1.0"), QStringLiteral("https://feed.test/linked2.tar.zst"))))
            .toJson());
    const auto checked = [&](ProviderStore& store) {
        bool done = false;
        const auto connection = QObject::connect(&store, &ProviderStore::updatesChanged, [&] { done = true; });
        store.checkForUpdates(QStringLiteral("ask"));
        waitUntil([&] { return done; }, "the update check finishes");
        QObject::disconnect(connection);
    };
    {
        ProviderStore store(
            &registry, &database, &network, QUrl(QStringLiteral("https://store.test/")), ProviderSources::Curated);
        require(store.storeAvailable() && !store.linksAllowed(), "a curated build has the store and no links");
        problems.clear();
        QObject::connect(&store, &ProviderStore::problem, [&](const QString& message) { problems.append(message); });
        requested.clear();
        store.addFromUrl(QStringLiteral("feed.test"));
        require(problems.size() == 1
                && problems.last().contains(QStringLiteral("only installs providers from its store"))
                && requested.isEmpty(),
            "adding by link is refused without a request");
        checked(store);
        require(!requested.contains("/feed.test/spool-provider.json") && store.updates().isEmpty(),
            "a provider added by link is not updated from its link");
        store.refresh(true);
        waitUntil([&] { return !store.loading(); }, "the curated catalogue loads");
        require(listed(store.official(), QStringLiteral("fixture.test"), "installed"), "and lists the store");
    }
    {
        ProviderStore store(&registry, &database, &network, QUrl(QStringLiteral("https://store.test/")));
        checked(store);
        require(store.updates().size() == 1, "an open build does follow the link, so the check above meant something");
    }

    // The asynchronous catalogue/feed reply can outlive a closed store.
    for (const bool fromUrl : { false, true }) {
        auto store = std::make_unique<ProviderStore>(
            &registry, &database, &network, QUrl(QStringLiteral("https://store.test/")));
        onRequest = [&store] { store.reset(); };
        bool replied = false;
        const auto connection
            = QObject::connect(&network, &QNetworkAccessManager::finished, [&replied] { replied = true; });
        if (fromUrl)
            store->addFromUrl(QStringLiteral("feed.test"));
        else
            store->checkForUpdates(QStringLiteral("ask"));
        waitUntil([&] { return replied; }, "the request completes after the store has been destroyed");
        require(!store, "the store was destroyed before the fixture sent its reply");
        onRequest = {};
        QObject::disconnect(connection);
    }

    // A bundled build has no store and loads nothing from disk, even with
    // providers installed there by an earlier build.
    {
        ProviderRegistry bundledRegistry(&database);
        bundledRegistry.loadModules();
        require(bundledRegistry.module(QStringLiteral("spool.jellyfin"))
                && !bundledRegistry.module(QStringLiteral("fixture.test")),
            "a bundled build runs only its own providers");
        ProviderStore store(&bundledRegistry, &database, &network, QUrl(QStringLiteral("https://store.test/")),
            ProviderSources::Bundled);
        require(!store.storeAvailable() && !store.linksAllowed(), "a bundled build has no store");
        requested.clear();
        store.refresh(true);
        store.checkForUpdates(QStringLiteral("auto"));
        store.startUpdateSchedule();
        store.checkNow();
        store.setForeground(false);
        store.setForeground(true);
        store.addFromUrl(QStringLiteral("feed.test"));
        QCoreApplication::processEvents();
        require(!store.loading() && requested.isEmpty(), "and asks the network for nothing");
        require(listed(store.official(), QStringLiteral("spool.jellyfin"), "installed"),
            "its bundled providers are still listed");
        bool refused = false;
        try {
            QCoro::waitFor(bundledRegistry.install(ProviderFixture::package(QStringLiteral("fixture.manual"))));
        } catch (const std::exception&) {
            refused = true;
        }
        require(refused, "and its registry has nowhere to install to");
    }
    {
        const QString originsKey = QStringLiteral("providers/origins/1");
        auto origins = QJsonDocument::fromJson(QCoro::waitFor(database.loadSettingAsync(originsKey)).toUtf8()).object();
        origins.insert("fixture.file", QJsonObject { { "channel", "file" }, { "dismissedVersion", "2.0.0" } });
        QCoro::waitFor(database.saveSettings({ { originsKey, QString::fromUtf8(QJsonDocument(origins).toJson()) } }));
        ProviderStore store(&registry, &database, &network, QUrl(QStringLiteral("https://store.test/")));
        problems.clear();
        QObject::connect(&store, &ProviderStore::problem, [&](const QString& message) { problems.append(message); });
        QObject::connect(
            &store, &ProviderStore::installed, [&](const QString& id, const QString&) { installed.append(id); });
        QHash<QString, QVariantMap> inspectionOutcomes;
        QHash<QString, QVariantMap> installationOutcomes;
        QObject::connect(&store, &ProviderStore::fileInspectionFinished,
            [&](const QString& request, const QVariantMap& preview, const QString& error) {
                require(!inspectionOutcomes.contains(request), "inspection completion is exactly once per request");
                inspectionOutcomes.insert(request, { { "preview", preview }, { "error", error } });
            });
        QObject::connect(&store, &ProviderStore::fileInstallationFinished,
            [&](const QString& token, const QString& moduleId, const QString& error) {
                installationOutcomes.insert(token, { { "id", moduleId }, { "error", error } });
            });
        QVariantList localTransfers;
        QObject::connect(&store, &ProviderStore::busyChanged, [&] {
            for (const QVariant& value : store.transfers()) {
                if (!value.toMap().value("operationToken").toString().isEmpty())
                    localTransfers.append(value);
            }
        });
        const QString path = directory.filePath(QStringLiteral("review.szo"));
        const QUrl fileUrl = QUrl::fromLocalFile(path);
        const auto writeFile = [&](const QByteArray& bytes) {
            QFile file(path);
            require(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size(),
                "the local package fixture is written");
        };
        const auto inspect = [&](const QByteArray& bytes) {
            writeFile(bytes);
            const QString request = store.inspectFile(fileUrl);
            require(
                !inspectionOutcomes.contains(request), "inspection result arrives after its request ID is returned");
            store.addFromUrl(QString()); // Unrelated global error must not complete this request.
            waitUntil([&] { return inspectionOutcomes.contains(request); }, "scoped local inspection completes");
            return inspectionOutcomes.value(request).value("preview").toMap();
        };
        const QString id = QStringLiteral("fixture.file");
        const QByteArray first = ProviderFixture::archive(ProviderFixture::package(id));
        const QByteArray second = ProviderFixture::archive(ProviderFixture::package(id, QStringLiteral("1.1.0")));
        const QVariantMap preview = inspect(first);
        const QString token = preview.value("token").toString();
        require(!token.isEmpty() && preview.value("publisherVerified") == false
                && preview.value("provenance") == "local-file" && preview.value("installedVersion").toString().isEmpty()
                && preview.value("sha256").toString()
                    == QString::fromLatin1(QCryptographicHash::hash(first, QCryptographicHash::Sha256).toHex())
                && !registry.module(id) && !QFileInfo::exists(QDir(registry.installDirectory()).filePath(id)),
            "inspection binds actual bytes without registering code or writing an installed package");
        store.installInspected(QStringLiteral("not-the-token"));
        require(!registry.module(id), "a guessed token cannot authorize installation");
        store.cancelInspection(token);
        store.installInspected(token);
        require(!registry.module(id) && store.busy().isEmpty(), "cancelled consent cannot later be replayed");

        const QString approved = inspect(first).value("token").toString();
        writeFile(second);
        // Neither a guess nor another operation's cancel spends this consent.
        store.installInspected(QStringLiteral("not-the-token"));
        store.cancelInspection(QStringLiteral("unrelated-operation"));
        store.installInspected(approved);
        store.addFromUrl(QString());
        require(!installationOutcomes.contains(approved), "an unrelated global error cannot finish a local install");
        waitUntil([&] { return installed.contains(id); }, "an approved local file installs");
        require(installationOutcomes.value(approved).value("id") == id
                && installationOutcomes.value(approved).value("error").toString().isEmpty(),
            "local installation success carries the approved token and module identity");
        qint64 expectedBytes = 0;
        const auto expectedPackage = ProviderFixture::package(id);
        for (const QByteArray& bytes : expectedPackage.files)
            expectedBytes += bytes.size();
        bool completedBytes = false;
        for (const QVariant& value : localTransfers) {
            const QVariantMap row = value.toMap();
            if (row.value("operationToken") != approved)
                continue;
            require(row.value("id") == id && row.value("state") == "installing",
                "local transfer progress stays correlated with the approved provider");
            completedBytes |= row.value("received").toLongLong() == expectedBytes
                && row.value("total").toLongLong() == expectedBytes;
        }
        require(completedBytes && store.transfers().isEmpty(),
            "real staged-file byte progress reaches completion and the transfer closes");
        require(registry.module(id)->manifest.version == "1.0.0",
            "changing the pathname after inspection cannot swap in unapproved bytes");
        QFile installedManifest(registry.module(id)->file(QStringLiteral("manifest.json")).toLocalFile());
        require(installedManifest.open(QIODevice::ReadOnly)
                && QJsonDocument::fromJson(installedManifest.readAll()).object().value("version").toString() == "1.0.0",
            "the immutable approved version reaches disk, not just the module listing");

        const QVariantMap update = inspect(second);
        require(update.value("isUpdate").toBool() && update.value("installedVersion") == "1.0.0"
                && update.value("version") == "1.1.0" && update.value("installedProvenance") == "file"
                && update.value("warning").toString().contains(QStringLiteral("renewed trust")),
            "a file-provider update displays old/new versions and renewed credential trust");
        installed.removeAll(id);
        store.installInspected(update.value("token").toString());
        waitUntil([&] { return installed.contains(id); }, "renewed consent installs a local update");
        require(registry.module(id)->manifest.version == "1.1.0", "the approved local update is active");
        const auto saved = QJsonDocument::fromJson(QCoro::waitFor(database.loadSettingAsync(originsKey)).toUtf8())
                               .object()
                               .value(id)
                               .toObject();
        require(saved.value("channel") == "file" && saved.value("dismissedVersion") == "2.0.0"
                && saved.value("previousVersion") == "1.0.0"
                && update.value("warning").toString().contains("dismissed"),
            "a file update explains and preserves the update channel and dismissed version");
        const QVariantMap asking = inspect(ProviderFixture::archive(
            ProviderFixture::withManifest(ProviderFixture::package(id, QStringLiteral("1.1.1")),
                { { QStringLiteral("optionalCapabilities"),
                    QJsonArray { QStringLiteral("liveTv"), QStringLiteral("fromANewerHost") } } })));
        require(asking.value("capabilities").toStringList().contains(QStringLiteral("liveTv"))
                && asking.value("addedCapabilities").toStringList() == QStringList { QStringLiteral("liveTv") }
                && asking.value("unknownCapabilities").toStringList()
                    == QStringList { QStringLiteral("fromANewerHost") }
                && !asking.value("capabilities").toStringList().contains(QStringLiteral("fromANewerHost")),
            "the review shows optional capabilities as added, and apart the ones this host does not have");
        store.cancelInspection(asking.value("token").toString());
        require(inspect(first).isEmpty() && registry.module(id)->manifest.version == "1.1.0",
            "a stale local version cannot delete the active newer installation");
        {
            writeFile(newerHostArchive(id, QStringLiteral("1.2.0")));
            const QString request = store.inspectFile(fileUrl);
            waitUntil([&] { return inspectionOutcomes.contains(request); }, "a newer host's package is inspected");
            require(!inspectionOutcomes.value(request).value("error").toString().isEmpty()
                    && inspectionOutcomes.value(request).value("preview").toMap().isEmpty(),
                "a sideloaded package needing a capability this host lacks is refused before consent");
            require(registry.module(id) && registry.module(id)->manifest.version == "1.1.0"
                    && QFileInfo::exists(QDir(registry.installDirectory()).filePath(id + "/1.1.0")),
                "the refused sideload leaves the installed provider in place");
        }

        store.refresh(true);
        waitUntil([&] { return !store.loading(); }, "takeover catalogue loads");
        require(!registry.module(QStringLiteral("fixture.other"))
                && inspect(ProviderFixture::archive(ProviderFixture::package(QStringLiteral("fixture.other"))))
                    .isEmpty(),
            "a local package cannot claim an identity in the loaded store catalogue before its first install");
        installed.removeAll(QStringLiteral("fixture.other"));
        store.install(QStringLiteral("fixture.other"));
        waitUntil([&] { return installed.contains(QStringLiteral("fixture.other")); }, "community identity exists");
        for (const QString& trusted :
            { QStringLiteral("spool.jellyfin"), QStringLiteral("fixture.test"), QStringLiteral("fixture.other"),
                QStringLiteral("fixture.linked"), QStringLiteral("fixture.manual") }) {
            const QString version = registry.module(trusted)->manifest.version;
            auto takeover = ProviderFixture::package(trusted, QStringLiteral("999.0.0"));
            QJsonObject manifest = QJsonDocument::fromJson(takeover.files.value("manifest.json")).object();
            manifest.insert("publisher", registry.module(trusted)->manifest.publisher);
            takeover.files["manifest.json"] = QJsonDocument(manifest).toJson();
            require(inspect(ProviderFixture::archive(takeover)).isEmpty()
                    && registry.module(trusted)->manifest.version == version
                    && problems.last().contains(QStringLiteral("unverified local file")),
                "matching identity and publisher claims never authorize trusted-distribution takeover");
        }
        const QString relinkedId = QStringLiteral("fixture.linked");
        const QString linkedVersion = registry.module(relinkedId)->manifest.version;
        routes.insert("/other-feed.test/spool-provider.json",
            QJsonDocument(QJsonObject::fromVariantMap(entryFor(linkedV2, relinkedId, QStringLiteral("1.1.0"),
                              QStringLiteral("https://other-feed.test/linked.tar.zst"))))
                .toJson());
        const qsizetype problemCount = problems.size();
        store.addFromUrl(QStringLiteral("other-feed.test"));
        waitUntil([&] { return problems.size() > problemCount; }, "the alternate feed is denied");
        require(registry.module(relinkedId)->manifest.version == linkedVersion
                && !requested.contains("/other-feed.test/linked.tar.zst"),
            "an installed URL provider accepts updates only from its own feed");

        const QString cancelledId = QStringLiteral("fixture.cancelled");
        const QString cancelled
            = inspect(ProviderFixture::archive(ProviderFixture::package(cancelledId))).value("token").toString();
        store.installInspected(cancelled);
        require(!registry.module(cancelledId) && store.busy().contains(cancelledId),
            "approval returns while staging is still busy and before the provider is active");
        store.cancelInspection();
        waitUntil([&] { return !store.busy().contains(cancelledId); }, "cancelled staging settles");
        require(!registry.module(cancelledId)
                && !QFileInfo::exists(QDir(registry.installDirectory()).filePath(cancelledId + "/1.0.0")),
            "cancellation during async staging never activates candidate bytes");

        const QString revisedId = QStringLiteral("fixture.revised");
        const QString revised
            = inspect(ProviderFixture::archive(ProviderFixture::package(revisedId))).value("token").toString();
        QCoro::waitFor(registry.install(ProviderFixture::package(revisedId, QStringLiteral("1.1.0"))));
        store.installInspected(revised);
        require(registry.module(revisedId)->manifest.version == "1.1.0",
            "replacement after preview invalidates consent before stale activation");

        writeFile(QByteArrayLiteral("not a package"));
        QHash<QString, QVariantMap> classifications;
        QObject::connect(&store, &ProviderStore::filesClassified,
            [&](const QString& request, const QVariantList& packages, const QVariantList& media, const QString& error) {
                classifications.insert(request, { { "packages", packages }, { "media", media }, { "error", error } });
            });
        const auto classify = [&](const QVariantList& urls) {
            const QString request = store.classifyFiles(urls);
            require(!classifications.contains(request), "classification completion follows returned request ownership");
            waitUntil([&] { return classifications.contains(request); }, "scoped file classification completes");
            return classifications.value(request);
        };
        require(store.isPackageCandidate(fileUrl), "a malformed dedicated-suffix file stays a package candidate");
        require(inspect(QByteArrayLiteral("not a package")).isEmpty(), "malformed candidates report an error");
        const QString unlabeledPath = directory.filePath(QStringLiteral("unlabeled.bin"));
        require(QFile::copy(path, unlabeledPath), "unlabeled negative fixture is copied");
        require(classify({ QUrl::fromLocalFile(unlabeledPath) }).value("media").toList().size() == 1,
            "ordinary bytes are classified as media without package filename guessing");
        writeFile(first);
        QFile::remove(unlabeledPath);
        require(QFile::copy(path, unlabeledPath)
                && classify({ QUrl::fromLocalFile(unlabeledPath) }).value("packages").toList().size() == 1,
            "asynchronous bounded content sniff recognizes an unlabeled provider archive");
#ifdef Q_OS_UNIX
        const QString fifoPath = directory.filePath(QStringLiteral("special.pipe"));
        require(::mkfifo(QFile::encodeName(fifoPath).constData(), 0600) == 0, "native FIFO fixture is created");
        const QUrl fifoUrl = QUrl::fromLocalFile(fifoPath);
        require(!store.isPackageCandidate(fifoUrl), "cheap filename hint never opens a special file");
        bool heartbeat = false;
        QTimer::singleShot(0, &app, [&] { heartbeat = true; });
        const QVariantMap special = classify({ fifoUrl });
        require(heartbeat && !special.value("error").toString().isEmpty()
                && special.value("packages").toList().isEmpty() && special.value("media").toList().isEmpty(),
            "a real FIFO is rejected off-thread without blocking GUI events or falling back to media");
        const QString specialRequest = store.inspectFile(fifoUrl);
        waitUntil(
            [&] { return inspectionOutcomes.contains(specialRequest); }, "special-file inspection rejects safely");
        require(!inspectionOutcomes.value(specialRequest).value("error").toString().isEmpty(),
            "the consent inspection path also refuses nonregular files before opening them");
#endif
#ifdef Q_OS_LINUX
        const QString lentId = QStringLiteral("fixture.lent");
        const QByteArray lentBytes = ProviderFixture::archive(ProviderFixture::package(lentId));
#ifdef Q_OS_ANDROID
        // Exercise SpoolActivity.openLent with a private FileProvider. Only the
        // display name identifies the package, and the path disappears after open.
        const QJniObject context = QNativeInterface::QAndroidApplication::context();
        const QString cache = context.callObjectMethod("getCacheDir", "()Ljava/io/File;")
                                  .callObjectMethod<jstring>("getAbsolutePath")
                                  .toString();
        require(!cache.isEmpty() && QDir(cache).mkpath("lent"), "create the lender's cache");
        QTemporaryDir loan(cache + "/lent/XXXXXX");
        require(loan.isValid(), "create the lender's directory");
        QFile document(loan.filePath("1"));
        require(document.open(QIODevice::WriteOnly) && document.write(lentBytes) == lentBytes.size(),
            "write the lent package");
        document.close();
        const QUrl lentPackage(QStringLiteral("content://%1.lender/documents/%2/1?displayName=lent.szo")
                .arg(context.callObjectMethod<jstring>("getPackageName").toString(), QDir(loan.path()).dirName()));
#else
        SpoolTests::Lender lender;
        const QUrl lentPackage(QStringLiteral("content://lender.invalid/document/1"));
        lender.documents[lentPackage.toString()] = { QStringLiteral("lent.szo"), lentBytes, {} };
#endif
        require(classify({ lentPackage }).value("packages").toList() == QVariantList { lentPackage },
            "a lent provider package is known by its owner's name for it");
#ifdef Q_OS_ANDROID
        require(document.remove(), "the lender withdraws the package before inspection");
#endif
        const QString lentRequest = store.inspectFile(lentPackage);
        waitUntil([&] { return inspectionOutcomes.contains(lentRequest); }, "a lent provider package is inspected");
        const QVariantMap lentPreview = inspectionOutcomes.value(lentRequest).value("preview").toMap();
        require(lentPreview.value("id") == lentId, "a lent provider package is read from the one time it was opened");
        store.cancelInspection(lentPreview.value("token").toString());
#ifndef Q_OS_ANDROID
        require(lender.opened == 1 && lender.askedOnGuiThread == 0, "one background open for the lent package");
        // A worker can still hold the last file reference after reporting its result.
        SpoolTests::waitUntil([&] { return lender.closed == 1; }, "the inspected package is given back");
        // What nobody takes goes back to its owner.
        const QUrl lentFilm(QStringLiteral("content://lender.invalid/document/2"));
        lender.documents[lentFilm.toString()] = { QStringLiteral("film.mkv"), "film", {} };
        require(classify({ lentFilm }).value("media").toList() == QVariantList { lentFilm } && lender.closed == 1,
            "a lent film waits open for whoever plays it");
        store.releaseFiles();
        require(!store.takeLentFile(lentFilm), "a released film is no longer available to play");
        SpoolTests::waitUntil([&] { return lender.closed == 2; }, "a lent film nobody plays is given back");
        // Its owner may take a while, and nobody who gave up waits for that.
        const QUrl slowFilm(QStringLiteral("content://lender.invalid/document/3"));
        QSemaphore answers;
        lender.documents[slowFilm.toString()] = { QStringLiteral("slow.mkv"), "film", {}, &answers };
        const QString abandoned = store.classifyFiles({ slowFilm, lentFilm });
        SpoolTests::waitUntil([&] { return lender.opened == 3; }, "a slow lender is asked for its film");
        store.releaseFiles();
        const bool opensOthers = classify({ fileUrl }).value("error").toString().isEmpty();
        answers.release();
        SpoolTests::waitUntil([&] { return lender.closed == 3; }, "a film that arrives after Cancel is given back");
        require(lender.opened == 3 && !classifications.contains(abandoned) && !store.takeLentFile(slowFilm),
            "Cancel asks for no more films and gets no answer");
        require(opensOthers, "other files open while a slow lender is still at it");
#endif
#endif
        const QVariantMap missing
            = classify({ QUrl::fromLocalFile(directory.filePath(QStringLiteral("missing.mkv"))) });
        const QVariantMap folder = classify({ QUrl::fromLocalFile(directory.path()) });
        require(missing.value("error").toString().contains(QStringLiteral("missing.mkv"))
                && folder.value("error").toString().contains(QStringLiteral("folder"))
                && missing.value("media").toList().isEmpty() && folder.value("media").toList().isEmpty(),
            "a path that cannot play is refused with its own reason");

        // A provider's link gets the same question as its file; any other link is media.
        const QString sharedId = QStringLiteral("fixture.shared");
        const QByteArray shared = ProviderFixture::archive(ProviderFixture::package(sharedId));
        const QUrl packageLink(QStringLiteral("https://shared.test/fixture.szo"));
        const QUrl feedLink(QStringLiteral("https://shared.test/spool-provider.json"));
        const QUrl film(QStringLiteral("https://shared.test/film.mkv"));
        const QVariantMap links = classify({ packageLink, film, feedLink });
        require(links.value("packages").toList() == QVariantList { packageLink, feedLink }
                && links.value("media").toList() == QVariantList { film },
            "provider links are told apart from media links");
        const auto inspectLink = [&](const QUrl& url) {
            const QString request = store.inspectFile(url);
            waitUntil([&] { return inspectionOutcomes.contains(request); }, "a provider link is inspected");
            return inspectionOutcomes.value(request);
        };
        routes.insert("/shared.test/fixture.szo", shared);
        const auto publish = [&](const QByteArray& archive) {
            routes.insert("/shared.test/spool-provider.json",
                QJsonDocument(QJsonObject::fromVariantMap(
                                  entryFor(archive, sharedId, QStringLiteral("1.0.0"), packageLink.toString())))
                    .toJson());
        };
        publish(shared);
        for (const QUrl& url : { packageLink, feedLink }) {
            const QVariantMap preview = inspectLink(url).value("preview").toMap();
            require(preview.value("id") == sharedId && preview.value("host") == "shared.test"
                    && preview.value("publisherVerified") == false && !registry.module(sharedId),
                "a provider link asks for consent, naming where it came from, before anything installs");
            store.cancelInspection(preview.value("token").toString());
        }
        // The question names the host the code came from, not only the link's.
        const QByteArray sharedEntry = routes.value("/shared.test/spool-provider.json");
        routes.insert("/packages.test/fixture.szo", shared);
        routes.insert("/shared.test/spool-provider.json",
            QByteArray(sharedEntry).replace("https://shared.test/", "https://packages.test/"));
        const QVariantMap elsewhere = inspectLink(feedLink).value("preview").toMap();
        require(elsewhere.value("host") == "packages.test" && elsewhere.value("linkHost") == "shared.test",
            "a feed's package on another host is named as coming from there");
        store.cancelInspection(elsewhere.value("token").toString());
        redirects.insert("/shared.test/moved.szo", "https://packages.test/fixture.szo");
        const QVariantMap moved
            = inspectLink(QUrl(QStringLiteral("https://shared.test/moved.szo"))).value("preview").toMap();
        require(moved.value("host") == "packages.test" && moved.value("linkHost") == "shared.test",
            "a redirected package is named as coming from where it was served");
        store.cancelInspection(moved.value("token").toString());
        // Another port may be somebody else's server.
        redirects.insert("/shared.test/moved.szo", "https://shared.test:8443/fixture.szo");
        const QVariantMap ported
            = inspectLink(QUrl(QStringLiteral("https://shared.test:443/moved.szo"))).value("preview").toMap();
        require(ported.value("host") == "shared.test:8443" && ported.value("linkHost") == "shared.test",
            "a package from another port names the port, and the usual port goes without saying");
        store.cancelInspection(ported.value("token").toString());
        publish(first);
        const QVariantMap tampered = inspectLink(feedLink);
        require(tampered.value("preview").toMap().isEmpty() && !tampered.value("error").toString().isEmpty(),
            "a download that is not what its feed published is refused");
        const qsizetype requestsBefore = requested.size();
        const QVariantMap plain = inspectLink(QUrl(QStringLiteral("http://shared.test/fixture.szo")));
        require(!plain.value("error").toString().isEmpty() && requested.size() == requestsBefore,
            "provider code is never fetched over plain http");
    }

    {
        // Registry lifecycle risks differ from the Store's token checks.
        const QString id = QStringLiteral("fixture.file");
        bool approved = true;
        auto revoked
            = registry.install(ProviderFixture::package(id, QStringLiteral("1.2.0")), [&approved] { return approved; });
        approved = false;
        bool cancelled = false;
        try {
            QCoro::waitFor(std::move(revoked));
        } catch (const std::exception&) {
            cancelled = true;
        }
        require(cancelled && registry.module(id)->manifest.version == "1.1.0"
                && QFileInfo::exists(QDir(registry.installDirectory()).filePath(id + "/1.1.0"))
                && !QFileInfo::exists(QDir(registry.installDirectory()).filePath(id + "/1.2.0")),
            "revoked admission after staging preserves installed bytes and module identity");

        auto stale = registry.install(ProviderFixture::package(id, QStringLiteral("1.2.0")));
        QCoro::waitFor(registry.install(ProviderFixture::package(id, QStringLiteral("1.3.0"))));
        cancelled = false;
        try {
            QCoro::waitFor(std::move(stale));
        } catch (const std::exception&) {
            cancelled = true;
        }
        require(cancelled && registry.module(id)->manifest.version == "1.3.0"
                && !QFileInfo::exists(QDir(registry.installDirectory()).filePath(id + "/1.2.0")),
            "a superseded registry transaction cannot activate stale staged bytes");

        auto owner = std::make_unique<ProviderRegistry>(&database);
        const QString root = directory.filePath(QStringLiteral("abandoned-owner"));
        owner->setInstallDirectory(root);
        auto abandoned = owner->install(ProviderFixture::package(QStringLiteral("fixture.abandoned")));
        auto queued
            = owner->install(ProviderFixture::package(QStringLiteral("fixture.abandoned"), QStringLiteral("1.1.0")));
        auto removal = owner->uninstall(QStringLiteral("fixture.abandoned"));
        owner.reset();
        cancelled = false;
        try {
            QCoro::waitFor(std::move(abandoned));
        } catch (const std::exception&) {
            cancelled = true;
        }
        require(cancelled && !QFileInfo::exists(QDir(root).filePath(QStringLiteral("fixture.abandoned/1.0.0"))),
            "destroying the registry during staging cannot publish a package");
        cancelled = false;
        try {
            QCoro::waitFor(std::move(queued));
        } catch (const std::exception&) {
            cancelled = true;
        }
        QCoro::waitFor(std::move(removal));
        require(cancelled && !QFileInfo::exists(QDir(root).filePath(QStringLiteral("fixture.abandoned/1.1.0"))),
            "queued install and removal settle without revisiting the destroyed registry");
    }

    for (ProviderSources policy : { ProviderSources::Curated, ProviderSources::Bundled }) {
        ProviderStore store(&registry, &database, &network, QUrl(QStringLiteral("https://store.test/")), policy);
        int rejected = 0;
        QObject::connect(&store, &ProviderStore::problem, [&](const QString&) { ++rejected; });
        store.inspectFile(QUrl::fromLocalFile(directory.filePath(QStringLiteral("review.szo"))));
        waitUntil([&] { return rejected == 1; }, "restricted policy returns its queued inspection error");
        require(rejected == 1 && store.busy().isEmpty(),
            "restricted source policies reject local inspection without any code or disk work");
    }

    const QUrl storeUrl(QStringLiteral("https://store.test/"));
    const auto deliver = [&](const QByteArray& path) {
        bool finished = false;
        const auto connection = QObject::connect(&network, &QNetworkAccessManager::finished, [&](QNetworkReply *reply) {
            if (reply->url().path().toUtf8() == path)
                finished = true;
        });
        respond(heldReplies.take(path), path);
        waitUntil([&] { return finished; }, "the held response reaches the network consumer");
        QObject::disconnect(connection);
    };
    {
        const QByteArray path = "/store.test/official.json";
        const QString id = QStringLiteral("fixture.late-catalogue");
        auto entry = entryFor(v1, id, QStringLiteral("1.0.0"), QStringLiteral("https://store.test/v1.tar.zst"));
        entry.insert(QStringLiteral("icon"), QStringLiteral("icons/late.png"));
        routes.insert(path, catalog({ entry }));
        heldReplies.insert(path, {});
        auto store = std::make_unique<ProviderStore>(&registry, &database, &network, storeUrl);
        bool finished = false;
        const auto connection = QObject::connect(&network, &QNetworkAccessManager::finished, [&](QNetworkReply *reply) {
            if (reply->url().path().toUtf8() == path)
                finished = true;
        });
        store->checkForUpdates(QStringLiteral("ask"));
        waitUntil([&] { return heldReplies.value(path); }, "the store is awaiting an icon-bearing catalogue response");
        store.reset();
        if (QTcpSocket *socket = heldReplies.take(path))
            respond(socket, path);
        waitUntil([&] { return finished; }, "destroying the store settles its in-flight catalogue response");
        QObject::disconnect(connection);
        // Drain any late reply without reusing the freed store address.
        QCoreApplication::processEvents();
    }

    const auto publish = [&](const QString& id, const QString& host, const QString& version) {
        const QByteArray archive = ProviderFixture::archive(ProviderFixture::package(id, version));
        const QString url = QStringLiteral("https://%1/%2.tar.zst").arg(host, version);
        routes.insert(QByteArray("/") + host.toUtf8() + '/' + version.toUtf8() + ".tar.zst", archive);
        const auto entry = entryFor(archive, id, version, url);
        routes.insert(QByteArray("/") + host.toUtf8() + "/spool-provider.json",
            QJsonDocument(QJsonObject::fromVariantMap(entry)).toJson());
        return entry;
    };
    const QString linkedId = QStringLiteral("fixture.linked");
    const QString linkedHost = QStringLiteral("feed.test");
    {
        const QString otherId = QStringLiteral("fixture.unrelated");
        publish(otherId, linkedHost, QStringLiteral("1.1.0"));
        const auto unknown = entryFor(v2, QStringLiteral("fixture.manual"), QStringLiteral("1.1.0"),
            QStringLiteral("https://store.test/v2.tar.zst"));
        routes.insert("/store.test/official.json", catalog({ unknown }));
        ProviderStore store(&registry, &database, &network, storeUrl);
        checked(store);
        require(store.updates().isEmpty(), "neither a mismatched feed ID nor an unknown origin can offer an update");
        store.update(otherId);
        store.update(QStringLiteral("fixture.manual"));
        store.updateAll();
        require(
            store.busy().isEmpty() && !registry.module(otherId), "neither update entry point can install the new ID");
    }
    {
        // If this ID also appears in a catalogue, use the verified feed
        // entry and retain the linked origin, not the catalogue's bytes.
        publish(linkedId, linkedHost, QStringLiteral("1.1.0"));
        const auto catalogue = publish(linkedId, QStringLiteral("store.test"), QStringLiteral("1.2.0"));
        routes.insert("/store.test/official.json", catalog({ catalogue }));
        ProviderStore store(&registry, &database, &network, storeUrl);
        checked(store);
        require(listed(store.updates(), linkedId), "the matching feed offers an update");
        requested.clear();
        store.update(linkedId);
        waitUntil([&] { return store.busy().isEmpty(); }, "the linked update completes");
        require(registry.module(linkedId)->manifest.version == QStringLiteral("1.1.0")
                && requested.contains("/feed.test/1.1.0.tar.zst") && !requested.contains("/store.test/1.2.0.tar.zst"),
            "a catalogue entry cannot replace a verified linked update");
    }
    {
        routes.insert("/store.test/official.json", catalog({}));
        const QString secondId = QStringLiteral("fixture.second-link");
        const QString secondHost = QStringLiteral("second-feed.test");
        const QByteArray firstFeed = "/feed.test/spool-provider.json";
        const QByteArray secondFeed = "/second-feed.test/spool-provider.json";
        ProviderStore store(&registry, &database, &network, storeUrl);
        const auto addSecond = [&] {
            publish(secondId, secondHost, QStringLiteral("1.0.0"));
            store.addFromUrl(secondHost);
            waitUntil([&] { return registry.module(secondId) && store.busy().isEmpty(); }, "the second link installs");
        };
        addSecond();
        publish(linkedId, linkedHost, QStringLiteral("1.2.0"));
        publish(secondId, secondHost, QStringLiteral("1.2.0"));
        heldReplies.insert(firstFeed, {});
        heldReplies.insert(secondFeed, {});
        int checks = 0;
        QObject::connect(&store, &ProviderStore::updatesChanged, [&] { ++checks; });
        store.checkForUpdates(QStringLiteral("ask"));
        waitUntil([&] { return heldReplies.value(firstFeed) || heldReplies.value(secondFeed); },
            "the scan is awaiting its first linked feed");
        const bool firstIsLinked = bool(heldReplies.value(firstFeed));
        const QByteArray earlierFeed = firstIsLinked ? firstFeed : secondFeed;
        const QByteArray laterFeed = firstIsLinked ? secondFeed : firstFeed;
        const QString removed = firstIsLinked ? linkedId : secondId;
        const QString remaining = firstIsLinked ? secondId : linkedId;
        deliver(earlierFeed);
        waitUntil(
            [&] { return heldReplies.value(laterFeed); }, "the first candidate was collected before the next feed");
        // Direct registry removal leaves the origin intact; origin equality
        // alone is not sufficient to keep the candidate valid.
        QCoro::waitFor(registry.uninstall(removed));
        deliver(laterFeed);
        waitUntil([&] { return checks == 1; }, "the scan publishes after the second feed completes");
        require(store.updates().size() == 1 && listed(store.updates(), remaining),
            "only the still-installed provider is offered after both feeds complete");

        // Uninstall after a manual prompt already received the candidate.
        QCoro::waitFor(registry.uninstall(remaining));
        require(checks == 2 && store.updates().isEmpty(), "removal also withdraws the published offer");
        store.update(remaining);
        store.updateAll();
        require(store.busy().isEmpty() && !registry.module(removed) && !registry.module(remaining),
            "neither a collected nor a published stale candidate can reinstall a removed provider");

        addSecond();
        publish(secondId, secondHost, QStringLiteral("1.2.0"));
        checked(store);
        require(listed(store.updates(), secondId), "a fresh update is offered before starting the transfer");
        const QByteArray packagePath = "/second-feed.test/1.2.0.tar.zst";
        heldReplies.insert(packagePath, {});
        QStringList problems;
        QObject::connect(&store, &ProviderStore::problem, [&](const QString& problem) { problems.append(problem); });
        store.update(secondId);
        waitUntil([&] { return heldReplies.value(packagePath); }, "the update archive is in flight");
        QCoro::waitFor(registry.uninstall(secondId));
        deliver(packagePath);
        waitUntil([&] { return store.busy().isEmpty(); }, "the in-flight update is cancelled");
        require(problems.size() == 1 && !registry.module(secondId)
                && !QFileInfo::exists(QDir(registry.installDirectory()).filePath(secondId)),
            "a valid late update archive cannot reactivate a removed provider or leave installed files");
    }
    {
        const QString id = QStringLiteral("spool.jellyfin");
        const auto bundledVersion = registry.module(id)->manifest.version;
        const QString overrideVersion = QStringLiteral("900.0.0");
        const QString latestVersion = QStringLiteral("901.0.0");
        const QString officialHost = QStringLiteral("store.test");
        ProviderStore store(&registry, &database, &network, storeUrl);
        QStringList problems;
        QObject::connect(&store, &ProviderStore::problem, [&](const QString& problem) { problems.append(problem); });
        const auto offer = [&](const QString& version) {
            routes.insert("/store.test/official.json", catalog({ publish(id, officialHost, version) }));
        };
        const auto haveBundled = [&] {
            const auto *module = registry.module(id);
            return module && module->bundled && module->manifest.version == bundledVersion;
        };
        const auto updateAndWait = [&](const char *message) {
            QEventLoop completion;
            bool installed = false;
            const qsizetype problemsBefore = problems.size();
            QString lastBusy;
            QObject::connect(&store, &ProviderStore::busyChanged, &completion, [&] {
                const QString state = store.busy().value(id).toString();
                if (!state.isEmpty())
                    lastBusy = state;
            });
            QObject::connect(&store, &ProviderStore::installed, &completion, [&](const QString& installedId) {
                if (installedId == id) {
                    installed = true;
                    completion.quit();
                }
            });
            QObject::connect(&store, &ProviderStore::problem, &completion, &QEventLoop::quit);
            store.update(id);
            if (!installed && problems.size() == problemsBefore) {
                // The staging worker syncs every file to disk before activation.
                QTimer::singleShot(std::chrono::seconds(30), Qt::PreciseTimer, &completion, &QEventLoop::quit);
                completion.exec();
            }
            if (!installed) {
                QString stage = lastBusy.isEmpty() ? QStringLiteral("starting the update") : lastBusy;
                if (lastBusy == QStringLiteral("installing")) {
                    const auto *module = registry.module(id);
                    const QDir providerDir(QDir(registry.installDirectory()).filePath(id));
                    if (module && module->manifest.version == overrideVersion)
                        stage = QStringLiteral("finishing the store update after registration");
                    else if (providerDir.exists(overrideVersion))
                        stage = QStringLiteral("registering the activated package");
                    else if (!providerDir.entryList({ QStringLiteral(".staging-*") }, QDir::Dirs | QDir::Hidden)
                                 .isEmpty())
                        stage = QStringLiteral("staging files or activating the staged package");
                    else
                        stage = QStringLiteral("validating the archive or preparing staging");
                }
                const QString detail = problems.size() > problemsBefore ? problems.last() : QStringLiteral("timed out");
                require(false, qPrintable(QStringLiteral("%1 (%2: %3)").arg(QLatin1String(message), stage, detail)));
            }
            require(store.busy().isEmpty(), "the completed official update clears the busy state");
        };
        const auto installOverride = [&] {
            offer(overrideVersion);
            checked(store);
            require(listed(store.updates(), id), "the bundled provider can receive an official update");
            updateAndWait("the official override finishes installing");
            require(registry.module(id)->overridesBundled && registry.module(id)->manifest.version == overrideVersion,
                "the official override shadows the bundled copy");
        };
        const auto rollback = [&] {
            QCoro::waitFor(registry.uninstall(id));
            require(haveBundled(), "removing an official override restores its bundled copy");
        };

        publish(linkedId, linkedHost, QStringLiteral("2.0.0"));
        store.addFromUrl(linkedHost);
        waitUntil([&] { return registry.module(linkedId) && store.busy().isEmpty(); }, "the linked feed installs");
        installOverride();
        offer(latestVersion);
        const QByteArray linkedFeed = "/feed.test/spool-provider.json";
        heldReplies.insert(linkedFeed, {});
        int checks = 0;
        const auto connection = QObject::connect(&store, &ProviderStore::updatesChanged, [&] { ++checks; });
        store.checkForUpdates(QStringLiteral("auto"));
        waitUntil([&] { return heldReplies.value(linkedFeed); }, "the update scan waits on the linked feed");
        rollback();
        deliver(linkedFeed);
        waitUntil([&] { return checks == 1; }, "the scan finishes after restoring the bundled copy");
        QObject::disconnect(connection);
        require(!listed(store.updates(), id) && !listed(store.official(), id, "updateAvailable"),
            "the scan and catalogue do not offer an update for the rolled-back installation");
        store.update(id);
        store.updateAll();
        require(store.busy().isEmpty(), "neither update entry point starts a stale transfer after rollback");

        installOverride();
        offer(latestVersion);
        checked(store);
        require(listed(store.updates(), id), "a scan of the new installation can offer the latest release");
        const QByteArray packagePath = "/store.test/901.0.0.tar.zst";
        heldReplies.insert(packagePath, {});
        store.update(id);
        waitUntil([&] { return heldReplies.value(packagePath); }, "the official update archive is in flight");
        rollback();
        deliver(packagePath);
        waitUntil([&] { return store.busy().isEmpty(); }, "the in-flight official update is cancelled");
        require(
            haveBundled() && problems.size() == 1 && !QFileInfo::exists(QDir(registry.installDirectory()).filePath(id)),
            "a late official update cannot undo rollback or leave installed files");

        // A staging failure advances the registry revision without changing the
        // installed module; refreshing the catalogue must allow a manual retry.
        offer(overrideVersion);
        checked(store);
        require(listed(store.updates(), id), "the bundled provider is offered an official update before staging fails");
        const QString blocker = QDir(registry.installDirectory()).filePath(id);
        {
            QFile file(blocker);
            require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "create staging blocker file");
            file.write("blocked");
        }
        const int problemsBefore = problems.size();
        store.update(id);
        waitUntil([&] { return store.busy().isEmpty() && problems.size() > problemsBefore; },
            "the blocked staging attempt reports a failure");
        require(haveBundled() && !listed(store.updates(), id),
            "staging failure preserves the bundled module and clears the stale scan offer");
        require(QFile::remove(blocker), "repair install destination");
        store.refresh();
        waitUntil([&] { return listed(store.official(), id, "updateAvailable"); },
            "refreshing the catalogue offers the repaired manual update");
        updateAndWait("the manual retry after refresh finishes installing");
        require(registry.module(id)->overridesBundled && registry.module(id)->manifest.version == overrideVersion,
            "manual retry succeeds after staging failure and catalogue refresh");

        // A catalogue that lists, as an entry's own version, a release needing
        // a capability this host lacks gets it downloaded and refused while
        // validating; the host keeps what it has. `releases`, below, is how a
        // catalogue keeps such a release from hosts that cannot run it.
        const QString newerVersion = QStringLiteral("902.0.0");
        const QByteArray newer = newerHostArchive(id, newerVersion);
        routes.insert("/store.test/902.0.0.tar.zst", newer);
        routes.insert("/store.test/official.json",
            catalog({ entryFor(newer, id, newerVersion, QStringLiteral("https://store.test/902.0.0.tar.zst")) }));
        checked(store);
        require(listed(store.updates(), id), "nothing filters a release for a newer host out of the catalogue");
        const qsizetype problemsBeforeNewer = problems.size();
        store.update(id);
        waitUntil([&] { return store.busy().isEmpty() && problems.size() > problemsBeforeNewer; },
            "the update for a newer host is refused");
        const auto *kept = registry.module(id);
        require(kept && kept->manifest.version == overrideVersion
                && QFileInfo::exists(QDir(registry.installDirectory()).filePath(id + "/" + overrideVersion))
                && !QFileInfo::exists(QDir(registry.installDirectory()).filePath(id + "/" + newerVersion)),
            "a refused update leaves the installed provider active and its files in place");
        rollback();
        checked(store);
        require(listed(store.updates(), id), "the bundled copy is offered the same release");
        store.update(id);
        waitUntil([&] { return store.busy().isEmpty() && problems.size() > problemsBeforeNewer + 1; },
            "the same release is refused over the bundled copy");
        require(haveBundled(), "a refused update over the bundled copy leaves the bundled provider active");

        // A release for newer hosts goes in its entry's `releases`, naming
        // the capabilities it needs. Hosts from before the field read only
        // the entry's own version; this one passes over a release needing
        // what it lacks, so never downloads it or says it didn't match.
        const auto targeted = [&](const QString& version, const QByteArray& archive, const QString& needs) {
            const QString path = QStringLiteral("/store.test/%1.tar.zst").arg(version);
            routes.insert(path.toUtf8(), archive);
            QVariantMap release
                = entryFor(archive, id, version, QStringLiteral("https://store.test/%1.tar.zst").arg(version));
            release.insert(QStringLiteral("requires"), QStringList { needs });
            QVariantMap entry = publish(id, officialHost, overrideVersion);
            entry.insert(QStringLiteral("releases"), QVariantList { release });
            routes.insert("/store.test/official.json", catalog({ entry }));
            checked(store);
            return path.toUtf8();
        };
        const auto officialVersion = [&] {
            for (const QVariant& value : store.official()) {
                if (value.toMap().value(QStringLiteral("id")) == id)
                    return value.toMap().value(QStringLiteral("version")).toString();
            }
            return QString();
        };
        const QString unknownNeeds = QStringLiteral("904.0.0");
        const qsizetype problemsBeforeTargeted = problems.size();
        const QByteArray unknownPath
            = targeted(unknownNeeds, newerHostArchive(id, unknownNeeds), QStringLiteral("capabilityFromANewerHost"));
        require(officialVersion() == overrideVersion && listed(store.updates(), id),
            "a release needing a capability this host lacks is passed over for the entry's own version");
        updateAndWait("the entry's own version installs");
        require(registry.module(id)->manifest.version == overrideVersion && problems.size() == problemsBeforeTargeted
                && !requested.contains(unknownPath),
            "the release for a newer host is never downloaded or refused");
        const QString liveVersion = QStringLiteral("905.0.0");
        targeted(
            liveVersion, ProviderFixture::archive(ProviderFixture::package(id, liveVersion)), QStringLiteral("liveTv"));
        require(officialVersion() == liveVersion && listed(store.updates(), id),
            "a host that knows what a release needs is offered it");
        updateAndWait("the release this host can run installs");
        require(registry.module(id)->manifest.version == liveVersion && problems.size() == problemsBeforeTargeted,
            "a host that knows what a release needs takes it");
    }
    {
        // Adding the first account with a bundled provider: a choice made
        // while the add-account page's catalogue refresh is still in flight
        // waits for it, updates, and only then opens the new release's setup.
        const QString id = QStringLiteral("spool.emby");
        const QByteArray path = "/store.test/official.json";
        require(registry.module(id) && registry.module(id)->bundled && !registry.module(id)->overridesBundled
                && registry.accounts().isEmpty(),
            "the bundled provider has no accounts");
        const QString newVersion = QStringLiteral("900.0.0");
        routes.insert(path, catalog({ publish(id, QStringLiteral("store.test"), newVersion) }));
        ProviderStore store(&registry, &database, &network, storeUrl);
        QStringList problems;
        QObject::connect(&store, &ProviderStore::problem, [&](const QString& problem) { problems.append(problem); });
        QStringList readyVersions;
        QObject::connect(&store, &ProviderStore::setupReady, [&](const QString& readyId) {
            const auto *module = registry.module(readyId);
            readyVersions.append(module ? module->manifest.version : QString());
        });
        const auto settle = [](std::chrono::milliseconds duration) {
            QEventLoop loop;
            QTimer::singleShot(duration, &loop, &QEventLoop::quit);
            loop.exec();
        };
        heldReplies.insert(path, {});
        store.refresh(false);
        waitUntil([&] { return heldReplies.value(path); }, "the add-account catalogue refresh is in flight");
        store.prepareSetup(id);
        settle(std::chrono::milliseconds(300));
        require(readyVersions.isEmpty() && registry.module(id)->bundled,
            "a choice made during the catalogue refresh waits for it");
        deliver(path);
        waitUntil([&] { return !readyVersions.isEmpty() || !problems.isEmpty(); }, "the chosen provider is ready");
        require(problems.isEmpty() && readyVersions == QStringList { newVersion },
            "setup opens only after the bundled provider is updated to the catalogue's release");
        require(registry.module(id)->overridesBundled && store.busy().isEmpty(), "the update shadows the bundled copy");

        // Relaunching keeps the update, still updatable from the store.
        {
            ProviderRegistry relaunched(&database);
            relaunched.setInstallDirectory(registry.installDirectory());
            relaunched.loadModules();
            const auto *module = relaunched.module(id);
            require(module && module->overridesBundled && module->manifest.version == newVersion,
                "the bundled copy does not revert the update after a relaunch");
            routes.insert(path, catalog({ publish(id, QStringLiteral("store.test"), QStringLiteral("901.0.0")) }));
            ProviderStore relaunchedStore(&relaunched, &database, &network, storeUrl);
            checked(relaunchedStore);
            require(listed(relaunchedStore.updates(), id), "the relaunched update keeps its official origin");
        }

        // A store that does not answer in time sets up what is installed.
        heldReplies.insert(path, {});
        store.refresh(false);
        waitUntil([&] { return heldReplies.value(path); }, "a slow catalogue refresh is in flight");
        readyVersions.clear();
        QElapsedTimer waited;
        waited.start();
        store.prepareSetup(id);
        waitUntil([&] { return !readyVersions.isEmpty(); }, "a slow catalogue does not hold setup for long");
        require(waited.elapsed() >= 3000 && readyVersions == QStringList { newVersion } && problems.isEmpty(),
            "after a bounded wait, setup opens with the installed release");
        deliver(path);
        require(store.busy().isEmpty() && registry.module(id)->manifest.version == newVersion,
            "a late catalogue does not start an update behind the setup");

        // Offline, likewise.
        {
            routes.remove(path);
            ProviderStore offline(&registry, &database, &network, storeUrl);
            QStringList offlineReady;
            QObject::connect(&offline, &ProviderStore::setupReady,
                [&](const QString& readyId) { offlineReady.append(registry.module(readyId)->manifest.version); });
            offline.refresh(false);
            offline.prepareSetup(id);
            waitUntil([&] { return !offlineReady.isEmpty(); }, "an unreachable store does not hold setup");
            require(!offline.error().isEmpty() && offlineReady == QStringList { newVersion }
                    && registry.module(id)->manifest.version == newVersion,
                "offline, setup opens with the installed release");
        }

        // A provider only in the catalogue is installed first.
        const QString freshId = QStringLiteral("fixture.fresh");
        routes.insert(path, catalog({ publish(freshId, QStringLiteral("store.test"), QStringLiteral("1.0.0")) }));
        store.refresh(false);
        readyVersions.clear();
        store.prepareSetup(freshId);
        waitUntil([&] { return !readyVersions.isEmpty() || !problems.isEmpty(); }, "the new provider is ready");
        require(problems.isEmpty() && readyVersions == QStringList { QStringLiteral("1.0.0") },
            "a provider from the catalogue is installed before its setup opens");

        // Choosing the same provider again while the first choice is still
        // waiting (Back, reopen, tap) joins it: one update, one setup.
        struct Ready {
            QString id;
            QString version;
        };
        const auto prepare = [&](ProviderStore& target, QList<Ready>& ready, QStringList& failures) {
            QObject::connect(&target, &ProviderStore::setupReady, [&](const QString& readyId) {
                const auto *module = registry.module(readyId);
                ready.append({ readyId, module ? module->manifest.version : QString() });
            });
            QObject::connect(
                &target, &ProviderStore::problem, [&](const QString& problem) { failures.append(problem); });
        };
        const auto versionsFor = [](const QList<Ready>& ready, const QString& readyId) {
            QStringList versions;
            for (const Ready& row : ready) {
                if (row.id == readyId)
                    versions.append(row.version);
            }
            return versions;
        };
        {
            const QString version = QStringLiteral("910.0.0");
            routes.insert(path, catalog({ publish(id, QStringLiteral("store.test"), version) }));
            ProviderStore retap(&registry, &database, &network, storeUrl);
            QList<Ready> ready;
            QStringList failures;
            prepare(retap, ready, failures);
            heldReplies.insert(path, {});
            retap.refresh(false);
            waitUntil([&] { return heldReplies.value(path); }, "the catalogue refresh is in flight for a re-tap");
            retap.prepareSetup(id);
            retap.prepareSetup(id);
            deliver(path);
            waitUntil([&] { return !ready.isEmpty() || !failures.isEmpty(); }, "the re-tapped provider is ready");
            waitUntil([&] { return retap.busy().isEmpty(); }, "the re-tapped update settles");
            settle(std::chrono::milliseconds(300));
            require(failures.isEmpty() && versionsFor(ready, id) == QStringList { version },
                "a repeated choice never opens setup on the release being replaced");
        }

        // Tile A, tile B, tile A again: the provider still to install is
        // installed once, without a spurious "already being changed".
        {
            const QString otherId = QStringLiteral("fixture.aba");
            routes.insert(path,
                catalog({ publish(id, QStringLiteral("store.test"), QStringLiteral("910.0.0")),
                    publish(otherId, QStringLiteral("store.test"), QStringLiteral("1.0.0")) }));
            ProviderStore aba(&registry, &database, &network, storeUrl);
            QList<Ready> ready;
            QStringList failures;
            prepare(aba, ready, failures);
            heldReplies.insert(path, {});
            aba.refresh(false);
            waitUntil([&] { return heldReplies.value(path); }, "the catalogue refresh is in flight for A, B, A");
            aba.prepareSetup(otherId);
            aba.prepareSetup(id);
            aba.prepareSetup(otherId);
            deliver(path);
            waitUntil([&] { return !versionsFor(ready, otherId).isEmpty() || !failures.isEmpty(); },
                "the provider chosen twice is ready");
            waitUntil([&] { return aba.busy().isEmpty(); }, "A, B, A settles");
            settle(std::chrono::milliseconds(300));
            require(failures.isEmpty() && versionsFor(ready, otherId) == QStringList { QStringLiteral("1.0.0") }
                    && versionsFor(ready, id) == QStringList { QStringLiteral("910.0.0") },
                "choosing A, B, A installs A once and opens each setup once");
        }

        // A background update under way when the provider is chosen decides
        // which release is set up.
        {
            const QString version = QStringLiteral("920.0.0");
            const QByteArray archivePath = "/store.test/920.0.0.tar.zst";
            routes.insert(path, catalog({ publish(id, QStringLiteral("store.test"), version) }));
            ProviderStore background(&registry, &database, &network, storeUrl);
            QList<Ready> ready;
            QStringList failures;
            prepare(background, ready, failures);
            checked(background);
            require(listed(background.updates(), id), "the background update is offered");
            heldReplies.insert(archivePath, {});
            background.update(id);
            waitUntil([&] { return heldReplies.value(archivePath); }, "the background update is downloading");
            background.prepareSetup(id);
            settle(std::chrono::milliseconds(300));
            require(ready.isEmpty(), "a choice made during a background update waits for it");
            deliver(archivePath);
            waitUntil([&] { return !ready.isEmpty() || !failures.isEmpty(); }, "setup follows the background update");
            require(failures.isEmpty() && versionsFor(ready, id) == QStringList { version },
                "setup opens on the release the background update installed");
        }

        // An update that fails its check says so and opens nothing; the
        // installed release stays.
        {
            QVariantMap bad = publish(id, QStringLiteral("store.test"), QStringLiteral("930.0.0"));
            bad.insert(QStringLiteral("sha256"), QString(64, QLatin1Char('0')));
            routes.insert(path, catalog({ bad }));
            ProviderStore failing(&registry, &database, &network, storeUrl);
            QList<Ready> ready;
            QStringList failures;
            prepare(failing, ready, failures);
            failing.refresh(false);
            failing.prepareSetup(id);
            waitUntil([&] { return !failures.isEmpty() || !ready.isEmpty(); }, "the failing update settles");
            settle(std::chrono::milliseconds(300));
            require(ready.isEmpty() && failures.size() == 1 && failing.busy().isEmpty()
                    && registry.module(id)->manifest.version == QStringLiteral("920.0.0"),
                "a failed update opens no setup and keeps the installed release");
        }
    }

    // Updates keep themselves current and say so: the schedule, conditional
    // requests, installs at a quiet moment, "Not now", and the review of
    // access a community provider adds.
    {
        const QUrl base(QStringLiteral("https://cadence.test/"));
        const QString cadence = QStringLiteral("fixture.cadence");
        const QString gate = QStringLiteral("fixture.gate");
        int etagRevision = 0;
        const auto release = [&](const QString& id, const QString& version, const QStringList& origins = {},
                                 const QString& notes = {}) {
            auto contents = ProviderFixture::package(id, version);
            if (!origins.isEmpty()) {
                QJsonObject manifest
                    = QJsonDocument::fromJson(contents.files.value(QStringLiteral("manifest.json"))).object();
                manifest.insert(QStringLiteral("origins"), QJsonArray::fromStringList(origins));
                contents.files.insert(QStringLiteral("manifest.json"), QJsonDocument(manifest).toJson());
            }
            const QByteArray archive = ProviderFixture::archive(contents);
            const QString file = QStringLiteral("%1-%2.tar.zst").arg(id, version);
            routes.insert("/cadence.test/" + file.toUtf8(), archive);
            QVariantMap entry = entryFor(archive, id, version, QStringLiteral("https://cadence.test/") + file);
            if (!notes.isEmpty())
                entry.insert(QStringLiteral("notes"), notes);
            return entry;
        };
        const auto publish = [&](const QByteArray& name, const QVariantList& entries) {
            const QByteArray path = "/cadence.test/" + name;
            routes.insert(path, catalog(entries));
            etags.insert(path, '"' + QByteArray::number(++etagRevision) + '"');
        };
        const auto checkOnce = [&](ProviderStore& store) {
            store.checkNow();
            require(store.checking(), "a check starts at once");
            waitUntil([&] { return !store.checking(); }, "the check finishes");
        };
        const auto info = [](ProviderStore& store, const QString& id) { return store.updateInfo().value(id).toMap(); };
        const auto version = [&](const QString& id) {
            const ProviderModule *module = registry.module(id);
            return module ? module->manifest.version : QString();
        };
        const auto settle = [](std::chrono::milliseconds duration) {
            QEventLoop loop;
            QTimer::singleShot(duration, &loop, &QEventLoop::quit);
            loop.exec();
        };
        struct Updated {
            QString id;
            QString version;
            bool background;
        };
        QList<Updated> updates;
        const auto watch = [&](ProviderStore& store) {
            QObject::connect(&store, &ProviderStore::updated,
                [&](const QString& id, const QString&, const QString& version, bool background) {
                    updates.append({ id, version, background });
                });
        };

        publish("official.json", { release(cadence, QStringLiteral("1.0.0")) });
        publish("index.json", { release(gate, QStringLiteral("1.0.0")) });
        {
            ProviderStore store(&registry, &database, &network, base);
            store.refresh(true);
            waitUntil([&] { return !store.loading(); }, "the cadence catalogues load");
            store.install(cadence);
            store.install(gate);
            waitUntil([&] { return !version(cadence).isEmpty() && !version(gate).isEmpty(); },
                "an official and a community provider install");
        }

        // A release published after the launch check is found by the
        // periodic one and installed, saying it happened in the background.
        {
            ProviderStore store(&registry, &database, &network, base);
            ProviderUpdateSchedule::Timings timings;
            timings.launchDelay = std::chrono::milliseconds(10);
            timings.period = std::chrono::milliseconds(200);
            timings.jitter = std::chrono::milliseconds(0);
            store.setUpdateTimings(timings);
            watch(store);
            store.setUpdatePolicy(QStringLiteral("auto"));
            store.startUpdateSchedule();
            waitUntil([&] { return info(store, cadence).value("checkedAt").toLongLong() > 0 && !store.checking(); },
                "the launch check finishes");
            require(store.updates().isEmpty() && info(store, cadence).value("checkError").toString().isEmpty(),
                "nothing is new at launch");
            const qint64 beforeInstall = QDateTime::currentMSecsSinceEpoch();
            publish(
                "official.json", { release(cadence, QStringLiteral("1.1.0"), {}, QStringLiteral("Fixes skipping.")) });
            waitUntil([&] { return !updates.isEmpty(); }, "the periodic check finds the later release");
            require(updates.size() == 1 && updates.first().id == cadence && updates.first().version == "1.1.0"
                    && updates.first().background && version(cadence) == QStringLiteral("1.1.0"),
                "an automatic install replaces the provider and says it did so in the background");
            const QVariantMap current = info(store, cadence);
            require(current.value("state") == "current" && current.value("installedVersion") == "1.1.0"
                    && current.value("previousVersion") == "1.0.0" && current.value("notes") == "Fixes skipping."
                    && current.value("installedAt").toLongLong() >= beforeInstall,
                "the provider says what it runs, what it replaced, when, and what is new");
        }
        {
            ProviderStore store(&registry, &database, &network, base);
            waitUntil([&] { return info(store, cadence).value("installedAt").toLongLong() > 0; },
                "when it was installed is remembered across launches");
        }

        // Ask first lists a release and does not install it; an unchanged
        // catalogue answers 304 and still counts, offering the same release.
        publish("official.json", { release(cadence, QStringLiteral("1.2.0")) });
        {
            ProviderStore store(&registry, &database, &network, base);
            store.setUpdatePolicy(QStringLiteral("ask"));
            checkOnce(store);
            require(store.updates().size() == 1 && version(cadence) == QStringLiteral("1.1.0")
                    && info(store, cadence).value("state") == "available"
                    && info(store, cadence).value("version") == "1.2.0",
                "ask first offers the release without installing it");
            const int before = notModified;
            const qint64 checkedBefore = info(store, cadence).value("checkedAt").toLongLong();
            settle(std::chrono::milliseconds(5));
            checkOnce(store);
            require(notModified > before, "the second check is answered 304");
            require(info(store, cadence).value("checkError").toString().isEmpty()
                    && info(store, cadence).value("checkedAt").toLongLong() > checkedBefore
                    && store.updates().size() == 1
                    && store.updates().first().toMap().value("version") == QStringLiteral("1.2.0"),
                "a 304 is a successful check that reuses what the catalogue said");

            // "Not now" holds for this version, across launches.
            store.dismissUpdate(cadence);
            require(store.updates().first().toMap().value("dismissed").toBool(), "not now dismisses this version");
        }
        {
            ProviderStore store(&registry, &database, &network, base);
            store.setUpdatePolicy(QStringLiteral("ask"));
            checkOnce(store);
            require(store.updates().size() == 1 && store.updates().first().toMap().value("dismissed").toBool(),
                "the dismissal is remembered by the next launch");
            publish("official.json", { release(cadence, QStringLiteral("1.3.0")) });
            checkOnce(store);
            require(store.updates().size() == 1 && store.updates().first().toMap().value("version") == "1.3.0"
                    && !store.updates().first().toMap().value("dismissed").toBool(),
                "a newer version is offered again");
        }

        // Only when I check: no background request at all, but the button works.
        {
            ProviderStore store(&registry, &database, &network, base);
            ProviderUpdateSchedule::Timings timings;
            timings.launchDelay = std::chrono::milliseconds(10);
            timings.foregroundDelay = std::chrono::milliseconds(10);
            store.setUpdateTimings(timings);
            store.setUpdatePolicy(QStringLiteral("manual"));
            requested.clear();
            store.startUpdateSchedule();
            store.setForeground(false);
            store.setForeground(true);
            settle(std::chrono::milliseconds(150));
            require(requested.isEmpty() && info(store, cadence).value("checkedAt").toLongLong() == 0,
                "only when I check makes no background request");
            checkOnce(store);
            require(requested.contains("/cadence.test/official.json") && store.updates().size() == 1,
                "the button still checks");
        }

        // Leaving "Only when I check" on a device that never checked checks soon.
        {
            ProviderStore store(&registry, &database, &network, base);
            ProviderUpdateSchedule::Timings timings;
            timings.launchDelay = std::chrono::milliseconds(10);
            timings.foregroundDelay = std::chrono::milliseconds(10);
            store.setUpdateTimings(timings);
            store.setUpdatePolicy(QStringLiteral("manual"));
            store.startUpdateSchedule();
            settle(std::chrono::milliseconds(50));
            requested.clear();
            store.setUpdatePolicy(QStringLiteral("ask"));
            waitUntil([&] { return requested.contains("/cadence.test/official.json") && !store.checking(); },
                "switching to ask first checks like a return to the foreground");
        }

        // A catalogue that does not answer fails only what updates from it.
        {
            ProviderStore store(&registry, &database, &network, base);
            store.setUpdatePolicy(QStringLiteral("ask"));
            const QByteArray index = "/cadence.test/index.json";
            const QByteArray catalogue = routes.take(index);
            const QByteArray tag = etags.take(index);
            checkOnce(store);
            routes.insert(index, catalogue);
            etags.insert(index, tag);
            const QVariantMap failed = info(store, gate);
            const QVariantMap answered = info(store, cadence);
            require(failed.value("checkError") == QStringLiteral("Couldn’t reach the provider store")
                    && failed.value("checkedAt").toLongLong() == 0,
                "the community provider says its store did not answer");
            require(answered.value("checkError").toString().isEmpty() && answered.value("checkedAt").toLongLong() > 0
                    && answered.value("state") == "available",
                "the official provider was checked and still offers its release");
        }

        // An automatic install waits while something plays.
        {
            ProviderStore store(&registry, &database, &network, base);
            watch(store);
            updates.clear();
            store.setUpdatePolicy(QStringLiteral("auto"));
            store.setPlaybackActive(true);
            checkOnce(store);
            settle(std::chrono::milliseconds(100));
            require(info(store, cadence).value("state") == "waiting" && version(cadence) == QStringLiteral("1.1.0")
                    && updates.isEmpty(),
                "an automatic install waits for playback to finish");
            store.setPlaybackActive(false);
            waitUntil([&] { return !updates.isEmpty(); }, "the install runs once playback stops");
            require(updates.first().background && version(cadence) == QStringLiteral("1.3.0"),
                "and installs the waiting release in the background");
        }

        // An update the viewer asks for while something plays waits too, and
        // says so once.
        publish("official.json", { release(cadence, QStringLiteral("1.3.5")) });
        {
            ProviderStore store(&registry, &database, &network, base);
            watch(store);
            updates.clear();
            QStringList waits;
            QObject::connect(
                &store, &ProviderStore::updateWaiting, [&](const QString& id, const QString&) { waits.append(id); });
            store.setUpdatePolicy(QStringLiteral("ask"));
            checkOnce(store);
            store.setPlaybackActive(true);
            store.update(cadence);
            store.update(cadence);
            settle(std::chrono::milliseconds(100));
            require(info(store, cadence).value("state") == "waiting" && version(cadence) == QStringLiteral("1.3.0")
                    && store.busy().isEmpty() && waits == QStringList { cadence },
                "an update pressed during playback installs nothing and says once that it waits");
            store.setPlaybackActive(false);
            waitUntil([&] { return version(cadence) == QStringLiteral("1.3.5"); }, "it installs when playback ends");
            require(updates.size() == 1 && !updates.first().background, "as the viewer's own update");
        }

        // A community update that adds an origin waits for the viewer in every
        // policy; the same change from the official store does not.
        publish(
            "index.json", { release(gate, QStringLiteral("1.1.0"), { QStringLiteral("https://api.example.com") }) });
        publish("official.json",
            { release(cadence, QStringLiteral("1.4.0"), { QStringLiteral("https://api.example.com") }) });
        {
            ProviderStore store(&registry, &database, &network, base);
            watch(store);
            updates.clear();
            QStringList reviews;
            QObject::connect(&store, &ProviderStore::reviewRequested, [&](const QString& id) { reviews.append(id); });
            store.setUpdatePolicy(QStringLiteral("auto"));
            checkOnce(store);
            waitUntil([&] { return info(store, gate).value("state") == "review" && version(cadence) == "1.4.0"; },
                "the community update waits for review while the official one installs");
            require(version(gate) == QStringLiteral("1.0.0")
                    && info(store, gate).value("changes").toStringList()
                        == QStringList { QStringLiteral("Can now connect to api.example.com") },
                "the held update names the access it adds");
            require(info(store, cadence).value("changes").toStringList()
                    == QStringList { QStringLiteral("Can now connect to api.example.com") },
                "the official update says what it added after installing");
            store.acknowledgeChanges(cadence, QStringLiteral("1.3.5"));
            require(!info(store, cadence).value("changes").toStringList().isEmpty(),
                "closing an older version does not acknowledge a new update");
            store.acknowledgeChanges(cadence, version(cadence));
            require(info(store, cadence).value("changes").toStringList().isEmpty()
                    && !info(store, gate).value("changes").toStringList().isEmpty(),
                "leaving the page clears only that installed update's notice");
            require(reviews.isEmpty(), "a background hold asks nobody");
            store.updateAll();
            store.update(gate);
            require(reviews == QStringList { gate } && store.busy().isEmpty(),
                "updating a held provider asks for review instead of installing");
            store.approveUpdate(gate);
            waitUntil([&] { return version(gate) == QStringLiteral("1.1.0"); }, "an approved update installs");
            require(std::any_of(updates.cbegin(), updates.cend(),
                        [&](const Updated& update) { return update.id == gate && !update.background; }),
                "an approved update is the viewer's own");
        }

        // Notes: one plain sentence or two, or nothing.
        {
            const QByteArray bytes = v1;
            const auto entry = [&](const QString& id, const QVariant& notes) {
                QVariantMap result
                    = entryFor(bytes, id, QStringLiteral("1.0.0"), QStringLiteral("https://cadence.test/x.tar.zst"));
                result.insert(QStringLiteral("notes"), notes);
                return result;
            };
            QVariantMap withRelease = entry(QStringLiteral("notes.release"), QStringLiteral("The old release"));
            withRelease.insert(QStringLiteral("releases"),
                QVariantList { QVariantMap { { QStringLiteral("version"), QStringLiteral("2.0.0") },
                    { QStringLiteral("url"), QStringLiteral("https://cadence.test/y.tar.zst") },
                    { QStringLiteral("sha256"), QString(64, QLatin1Char('a')) },
                    { QStringLiteral("notes"), QStringLiteral("The new release") } } });
            QVariantMap releaseWithout = withRelease;
            releaseWithout.insert(QStringLiteral("id"), QStringLiteral("notes.silent"));
            QVariantList releases = releaseWithout.value(QStringLiteral("releases")).toList();
            QVariantMap silent = releases.first().toMap();
            silent.remove(QStringLiteral("notes"));
            releaseWithout.insert(QStringLiteral("releases"), QVariantList { silent });
            publish("official.json",
                { entry(QStringLiteral("notes.trimmed"), QStringLiteral("  Fixes skipping.  ")),
                    entry(QStringLiteral("notes.longest"), QString(300, QLatin1Char('a'))),
                    entry(QStringLiteral("notes.long"), QString(301, QLatin1Char('a'))),
                    entry(QStringLiteral("notes.link"), QStringLiteral("Read more at https://example.com")),
                    entry(QStringLiteral("notes.lines"), QStringLiteral("One\nTwo")),
                    entry(QStringLiteral("notes.reordered"), QStringLiteral("Safe \u202eetadpu")),
                    entry(QStringLiteral("notes.hebrew"), QStringLiteral("\u05e9\u05dc\u05d5\u05dd\u200f!")),
                    entry(QStringLiteral("notes.number"), 3), withRelease, releaseWithout });
            ProviderStore store(&registry, &database, &network, base);
            store.refresh(false);
            waitUntil([&] { return !store.loading(); }, "the notes catalogue loads");
            QHash<QString, QVariant> notes;
            for (const QVariant& value : store.official())
                notes.insert(value.toMap().value("id").toString(), value.toMap().value("notes"));
            require(notes.value("notes.trimmed") == QStringLiteral("Fixes skipping."), "notes are trimmed");
            require(notes.value("notes.longest").toString().size() == 300, "300 characters is enough");
            require(!notes.value("notes.long").isValid() && !notes.value("notes.link").isValid()
                    && !notes.value("notes.lines").isValid() && !notes.value("notes.number").isValid(),
                "notes that are too long, link out, span lines or are not text are dropped");
            require(!notes.value("notes.reordered").isValid() && notes.value("notes.hebrew").isValid(),
                "notes that reorder other text are dropped, right-to-left ones are not");
            require(notes.value("notes.release") == QStringLiteral("The new release")
                    && !notes.value("notes.silent").isValid(),
                "a chosen release brings its own notes, never the entry's");
        }
    }

    // Update checks cannot silently miss: they repeat, retry what failed,
    // fail one source at a time, follow a catalogue however it arrives, wait
    // for playback, log every decision, and update bundled providers from
    // the catalogue that lists them.
    {
        const QUrl base(QStringLiteral("https://checks.test/"));
        const QString official = QStringLiteral("fixture.checked");
        const QString community = QStringLiteral("fixture.listed");
        const QString linked = QStringLiteral("fixture.fed");
        // A provider this build bundles and the tests have not replaced.
        const QString bundled = [&] {
            for (const QString& id : registry.moduleIds()) {
                const ProviderModule *module = registry.module(id);
                if (module->bundled && !module->overridesBundled && !module->native)
                    return id;
            }
            return QString();
        }();
        int etagRevision = 0;
        const auto release = [&](const QString& id, const QString& version, const QJsonArray& optional = {}) {
            const QByteArray archive = ProviderFixture::archive(ProviderFixture::withManifest(
                ProviderFixture::package(id, version), { { QStringLiteral("optionalCapabilities"), optional } }));
            const QString file = QStringLiteral("%1-%2.tar.zst").arg(id, version);
            routes.insert("/checks.test/" + file.toUtf8(), archive);
            return entryFor(archive, id, version, QStringLiteral("https://checks.test/") + file);
        };
        const auto publish = [&](const QByteArray& name, const QVariantList& entries) {
            const QByteArray path = "/checks.test/" + name;
            routes.insert(path, catalog(entries));
            etags.insert(path, '"' + QByteArray::number(++etagRevision) + '"');
        };
        const auto withdraw = [&](const QByteArray& name) {
            routes.remove("/checks.test/" + name);
            etags.remove("/checks.test/" + name);
        };
        const auto feed = [&](const QString& version) {
            const QVariantMap entry = release(linked, version);
            routes.insert("/fed.test/spool-provider.json", QJsonDocument(QJsonObject::fromVariantMap(entry)).toJson());
        };
        const auto version = [&](const QString& id) {
            const ProviderModule *module = registry.module(id);
            return module ? module->manifest.version : QString();
        };
        const auto checkOnce = [&](ProviderStore& store, const QString& policy) {
            bool done = false;
            const auto connection = QObject::connect(&store, &ProviderStore::updatesChanged, [&] { done = true; });
            store.checkForUpdates(policy);
            waitUntil([&] { return done; }, "the update check finishes");
            QObject::disconnect(connection);
        };
        const auto offered = [](ProviderStore& store, const QString& id) {
            for (const QVariant& value : store.updates()) {
                if (value.toMap().value("id").toString() == id)
                    return value.toMap().value("version").toString();
            }
            return QString();
        };
        const auto quick = [] {
            ProviderUpdateSchedule::Timings timings;
            timings.launchDelay = std::chrono::milliseconds(10);
            timings.foregroundDelay = std::chrono::milliseconds(10);
            timings.period = std::chrono::milliseconds(300);
            timings.jitter = std::chrono::milliseconds(0);
            timings.retries = { std::chrono::milliseconds(100), std::chrono::milliseconds(100),
                std::chrono::milliseconds(100), std::chrono::milliseconds(100) };
            return timings;
        };
        const QtMessageHandler previousHandler = qInstallMessageHandler(collectProviderLines);

        const QString subtle = QStringLiteral("fixture.optional");
        const QString vouched = QStringLiteral("fixture.vouched");
        const QJsonArray first { QStringLiteral("liveTv") };
        const QJsonArray later { QStringLiteral("liveTv"), QStringLiteral("lanProbe"),
            QStringLiteral("fromANewerHost") };

        // 0. Choosing a provider approves the optional capabilities it names.
        // A later release's new ones come with an official source, and wait
        // for the viewer from any other.
        publish("official.json", { release(vouched, QStringLiteral("1.0.0"), first) });
        publish("index.json", { release(subtle, QStringLiteral("1.0.0"), first) });
        {
            ProviderStore store(&registry, &database, &network, base);
            store.refresh(true);
            waitUntil([&] { return !store.loading(); }, "the optional capability catalogues load");
            store.install(vouched);
            store.install(subtle);
            waitUntil(
                [&] { return !version(vouched).isEmpty() && !version(subtle).isEmpty() && store.busy().isEmpty(); },
                "an official and a community provider with optional capabilities install");
            require(registry.grantedCapabilities(subtle).contains(QStringLiteral("liveTv"))
                    && registry.capabilitiesAwaitingApproval(subtle).isEmpty(),
                "a community provider the viewer installed has the optional capability it names");
            publish("official.json", { release(vouched, QStringLiteral("1.1.0"), later) });
            publish("index.json", { release(subtle, QStringLiteral("1.1.0"), later) });
            store.checkForUpdates(QStringLiteral("auto"));
            waitUntil(
                [&] {
                    return version(vouched) == QStringLiteral("1.1.0") && version(subtle) == QStringLiteral("1.1.0")
                        && store.busy().isEmpty();
                },
                "both update on their own");
            require(registry.grantedCapabilities(vouched).contains(QStringLiteral("lanProbe"))
                    && registry.capabilitiesAwaitingApproval(vouched).isEmpty(),
                "an official update gets its new optional capability");
            require(registry.grantedCapabilities(subtle).contains(QStringLiteral("liveTv"))
                    && !registry.grantedCapabilities(subtle).contains(QStringLiteral("lanProbe"))
                    && registry.capabilitiesAwaitingApproval(subtle) == QStringList { QStringLiteral("lanProbe") },
                "a community update runs without its new optional capability until the viewer approves it");
        }
        QCoro::waitFor(registry.uninstall(vouched));
        QCoro::waitFor(registry.uninstall(subtle));

        publish("official.json", { release(official, QStringLiteral("1.0.0")) });
        publish("index.json", { release(community, QStringLiteral("1.0.0")) });
        feed(QStringLiteral("1.0.0"));
        {
            ProviderStore store(&registry, &database, &network, base);
            store.refresh(true);
            waitUntil([&] { return !store.loading(); }, "the catalogues load");
            store.install(official);
            store.install(community);
            store.addFromUrl(QStringLiteral("fed.test"));
            waitUntil(
                [&] {
                    return !version(official).isEmpty() && !version(community).isEmpty() && !version(linked).isEmpty()
                        && store.busy().isEmpty();
                },
                "an official, a community and a linked provider install");
        }

        // 1. Launch, then the periodic check, which finds a later release.
        // Every check says what asked for it and what each source answered.
        {
            ProviderStore store(&registry, &database, &network, base);
            store.setUpdateTimings(quick());
            store.setUpdatePolicy(QStringLiteral("auto"));
            store.startUpdateSchedule();
            waitUntil([&] { return logged(QStringLiteral("providers: fixture.checked 1.0.0: up to date")); },
                "the launch check finds nothing new");
            require(logged(QStringLiteral("providers: update check (launch), policy auto, official ok, community ok"))
                    && logged(QStringLiteral("providers: fixture.listed 1.0.0: up to date"))
                    && logged(QStringLiteral("providers: fixture.fed 1.0.0: up to date")),
                "the launch check logs itself and every provider it considered");
            publish("official.json", { release(official, QStringLiteral("1.1.0")) });
            waitUntil([&] { return version(official) == QStringLiteral("1.1.0"); },
                "the periodic check installs the later release");
            require(
                logged(QStringLiteral("providers: fixture.checked 1.0.0: installing 1.1.0")), "the install is logged");
            waitUntil(
                [&] {
                    return logged(QStringLiteral("providers: update check (timer), policy auto, official unchanged, "
                                                 "community unchanged"));
                },
                "an unchanged catalogue answers 304 and says so");
        }

        // 2. A check that fails is retried soon, not in six hours.
        withdraw("official.json");
        {
            ProviderStore store(&registry, &database, &network, base);
            store.setUpdateTimings(quick());
            store.setUpdatePolicy(QStringLiteral("auto"));
            store.startUpdateSchedule();
            waitUntil(
                [&] {
                    return logged(QStringLiteral("providers: fixture.checked 1.1.0: catalogue failed (not_found)"));
                },
                "the official catalogue does not answer");
            require(logged(QStringLiteral("providers: update check (launch), policy auto, official failed (not_found), "
                                          "community ok")),
                "the check says which catalogue failed");
            publish("official.json", { release(official, QStringLiteral("1.2.0")) });
            waitUntil([&] { return version(official) == QStringLiteral("1.2.0"); }, "the retry installs it");
            require(logged(QStringLiteral(
                        "providers: update check (retry), policy auto, official ok, community unchanged")),
                "the check that found it was a retry");
        }

        // 3. One source failing fails only what updates from it, and what it
        // offered before stays offered.
        publish("official.json", { release(official, QStringLiteral("1.3.0")) });
        publish("index.json", { release(community, QStringLiteral("1.1.0")) });
        feed(QStringLiteral("1.1.0"));
        {
            ProviderStore store(&registry, &database, &network, base);
            checkOnce(store, QStringLiteral("ask"));
            require(offered(store, official) == "1.3.0" && offered(store, community) == "1.1.0"
                    && offered(store, linked) == "1.1.0",
                "every source offers its release");
            withdraw("index.json");
            checkOnce(store, QStringLiteral("ask"));
            require(offered(store, official) == "1.3.0" && offered(store, linked) == "1.1.0"
                    && offered(store, community) == "1.1.0",
                "a failing community catalogue leaves the others alone and its own offer standing");
            // The failed download says what happened, without the address.
            require(logged(QStringLiteral("providers: download failed: network, error 203, status 404, 1 attempt")),
                "a failed download says how it failed");
            require(logged(QStringLiteral("providers: fixture.listed 1.0.0: offered 1.1.0 (source did not answer)"))
                    && logged(QStringLiteral("providers: fixture.checked 1.2.0: offered 1.3.0")),
                "and the log says which");
            publish("index.json", { release(community, QStringLiteral("1.1.0")) });
            withdraw("official.json");
            checkOnce(store, QStringLiteral("ask"));
            require(offered(store, official) == "1.3.0" && offered(store, community) == "1.1.0",
                "a failing official catalogue leaves the community offers alone");
            publish("official.json", { release(official, QStringLiteral("1.3.0")) });
            routes.remove("/fed.test/spool-provider.json");
            checkOnce(store, QStringLiteral("ask"));
            require(offered(store, official) == "1.3.0" && offered(store, linked) == "1.1.0"
                    && logged(QStringLiteral("providers: fixture.fed 1.0.0: offered 1.1.0 (source did not answer)")),
                "a failing feed affects its own provider alone");
            feed(QStringLiteral("1.1.0"));
            // Under Automatic, an offer kept from a source that did not
            // answer waits for a check in which it does.
            withdraw("official.json");
            checkOnce(store, QStringLiteral("auto"));
            waitUntil(
                [&] {
                    return version(community) == QStringLiteral("1.1.0") && version(linked) == QStringLiteral("1.1.0")
                        && store.busy().isEmpty();
                },
                "what answered installs");
            require(version(official) == QStringLiteral("1.2.0") && offered(store, official) == "1.3.0"
                    && logged(
                        QStringLiteral("providers: fixture.checked 1.2.0: offered 1.3.0 (source did not answer)")),
                "what did not answer stays offered and is not downloaded");
            publish("official.json", { release(official, QStringLiteral("1.3.0")) });
        }

        // 4. A catalogue a page fetches rebuilds the offers and, under
        // Automatic, installs them, as the scheduled check would.
        {
            ProviderStore store(&registry, &database, &network, base);
            store.setUpdatePolicy(QStringLiteral("ask"));
            store.refresh(false);
            waitUntil([&] { return offered(store, official) == "1.3.0"; }, "a page's refresh offers the release");
            require(logged(QStringLiteral("providers: update check (catalogue refresh), policy ask, official ok")),
                "the refresh is logged as a check");
            store.setUpdatePolicy(QStringLiteral("auto"));
            waitUntil([&] { return version(official) == QStringLiteral("1.3.0"); },
                "choosing automatic installs what is offered");
            publish("official.json", { release(official, QStringLiteral("1.4.0")) });
            store.refresh(false);
            waitUntil([&] { return version(official) == QStringLiteral("1.4.0"); },
                "a release that arrives with a page's refresh installs under automatic");
        }

        // 5. An automatic install waits while something plays.
        publish("official.json", { release(official, QStringLiteral("1.5.0")) });
        {
            ProviderStore store(&registry, &database, &network, base);
            store.setPlaybackActive(true);
            checkOnce(store, QStringLiteral("auto"));
            require(logged(QStringLiteral("providers: fixture.checked 1.4.0: waiting for playback"))
                    && version(official) == QStringLiteral("1.4.0") && store.busy().isEmpty(),
                "nothing installs while playing");
            store.setPlaybackActive(false);
            waitUntil(
                [&] { return version(official) == QStringLiteral("1.5.0"); }, "the install runs once playback stops");
        }

        // 8. Leaving "Only when I check" checks soon.
        {
            ProviderStore store(&registry, &database, &network, base);
            store.setUpdateTimings(quick());
            store.setUpdatePolicy(QStringLiteral("manual"));
            store.startUpdateSchedule();
            store.setForeground(false);
            store.setForeground(true);
            requested.clear();
            QElapsedTimer quiet;
            quiet.start();
            waitUntil([&] { return quiet.elapsed() > 150; }, "a quiet moment passes");
            require(requested.isEmpty(), "only when I check asks nothing in the background");
            store.setUpdatePolicy(QStringLiteral("ask"));
            waitUntil(
                [&] {
                    return logged(QStringLiteral("providers: update check (policy), policy ask, official ok, "
                                                 "community ok"));
                },
                "switching to ask first checks like a return to the foreground");
        }

        // 7. A bundled provider updates from the official catalogue when it
        // lists the id, else from the community catalogue; never both.
        require(registry.module(bundled) && registry.module(bundled)->bundled, "the bundled provider is present");
        const QString bundledVersion = version(bundled);
        // The index lists official providers too: a row marked official is
        // not a community listing, whichever catalogue arrives first.
        {
            ProviderStore store(&registry, &database, &network, base);
            store.setUpdatePolicy(QStringLiteral("auto"));
            QVariantMap officialRow = release(bundled, QStringLiteral("905.0.0"));
            officialRow.insert(QStringLiteral("official"), true);
            publish("official.json", { release(official, QStringLiteral("1.5.0")) });
            publish("index.json", { release(community, QStringLiteral("1.1.0")), officialRow });
            heldReplies.insert("/checks.test/official.json", {});
            store.refresh(true);
            waitUntil(
                [&] {
                    return logged(
                        QStringLiteral("providers: update check (catalogue refresh), policy auto, community ok"));
                },
                "the index arrives before the official catalogue");
            require(version(bundled) == bundledVersion && offered(store, bundled).isEmpty() && store.busy().isEmpty(),
                "a bundled first-party provider is not offered from the index");
            waitUntil(
                [&] { return heldReplies.value("/checks.test/official.json"); }, "the official catalogue is asked");
            deliver("/checks.test/official.json");
            waitUntil([&] { return !store.loading(); }, "the official catalogue arrives");
            withdraw("official.json");
            checkOnce(store, QStringLiteral("auto"));
            require(version(bundled) == bundledVersion && offered(store, bundled).isEmpty() && store.busy().isEmpty()
                    && logged(
                        QStringLiteral("providers: %1 %2: catalogue failed (not_found)").arg(bundled, bundledVersion)),
                "with the official catalogue failing, it waits for that catalogue");
        }
        // A package that replaced a bundled provider outside the store keeps
        // to itself: no catalogue updates it.
        {
            QCoro::waitFor(registry.install(ProviderFixture::package(bundled, QStringLiteral("904.0.0"))));
            require(registry.module(bundled)->overridesBundled, "a package outside the store replaces the bundled one");
            ProviderStore store(&registry, &database, &network, base);
            publish("official.json",
                { release(official, QStringLiteral("1.5.0")), release(bundled, QStringLiteral("906.0.0")) });
            checkOnce(store, QStringLiteral("auto"));
            QElapsedTimer quiet;
            quiet.start();
            waitUntil([&] { return quiet.elapsed() > 100; }, "a quiet moment passes");
            require(version(bundled) == QStringLiteral("904.0.0") && offered(store, bundled).isEmpty()
                    && !logged(QStringLiteral("providers: %1 904.0.0: installing 906.0.0").arg(bundled)),
                "it is neither offered nor installed");
            QCoro::waitFor(registry.uninstall(bundled));
            require(version(bundled) == bundledVersion, "the bundled copy is back");
        }
        {
            ProviderStore store(&registry, &database, &network, base);
            // The add-account page shows both lists one after the other: each
            // id has one row, which offers what its own catalogue lists.
            const auto row = [&store](const QString& id) {
                QStringList rows;
                for (const auto& [list, entries] :
                    { std::pair { "official", store.official() }, std::pair { "community", store.community() } }) {
                    for (const QVariant& value : entries) {
                        const QVariantMap entry = value.toMap();
                        if (entry.value("id").toString() == id)
                            rows.append(QLatin1String(list)
                                + (entry.value("updateAvailable").toBool()
                                        ? " offers " + entry.value("version").toString()
                                        : QString()));
                    }
                }
                return rows.join(", ");
            };
            publish("official.json", { release(official, QStringLiteral("1.5.0")) });
            publish("official.json",
                { release(official, QStringLiteral("1.5.0")), release(bundled, QStringLiteral("900.0.0")) });
            publish("index.json", { release(community, QStringLiteral("1.1.0")) });
            checkOnce(store, QStringLiteral("ask"));
            require(offered(store, bundled) == "900.0.0", "a bundled provider the official catalogue lists is offered");
            publish("official.json", { release(official, QStringLiteral("1.5.0")) });
            publish("index.json",
                { release(community, QStringLiteral("1.1.0")), release(bundled, QStringLiteral("900.1.0")) });
            checkOnce(store, QStringLiteral("ask"));
            require(offered(store, bundled) == "900.1.0",
                "a bundled provider only the community catalogue lists is offered from it");
            require(
                row(bundled) == "official offers 900.1.0", "its one row stays with the bundled ones and offers that");
            store.update(bundled);
            // A community release that asks for more access than the bundled
            // copy had waits for the viewer's OK first.
            waitUntil(
                [&] {
                    return store.updateInfo().value(bundled).toMap().value("state") == "review"
                        || version(bundled) == QStringLiteral("900.1.0");
                },
                "the community release is installed or held for review");
            store.approveUpdate(bundled);
            waitUntil([&] { return version(bundled) == QStringLiteral("900.1.0") && store.busy().isEmpty(); },
                "and installs from it");
            require(registry.module(bundled)->overridesBundled, "over the bundled copy");
            publish("index.json",
                { release(community, QStringLiteral("1.1.0")), release(bundled, QStringLiteral("901.0.0")) });
            checkOnce(store, QStringLiteral("ask"));
            require(offered(store, bundled) == "901.0.0", "its next community release is offered too");
            require(row(bundled) == "community offers 901.0.0", "a community release has its one row there");
            publish("official.json",
                { release(official, QStringLiteral("1.5.0")), release(bundled, QStringLiteral("899.0.0")) });
            checkOnce(store, QStringLiteral("ask"));
            require(offered(store, bundled).isEmpty()
                    && logged(QStringLiteral("providers: %1 900.1.0: not newer").arg(bundled)),
                "listed in both, it follows the official catalogue alone");
            require(row(bundled) == "official", "and has one row, without the community's offer");
            publish("official.json",
                { release(official, QStringLiteral("1.5.0")), release(bundled, QStringLiteral("903.0.0")) });
            checkOnce(store, QStringLiteral("ask"));
            require(offered(store, bundled) == "903.0.0", "and takes the official release");
            require(row(bundled) == "official offers 903.0.0", "which offers that release");
            publish("official.json",
                { release(official, QStringLiteral("1.5.0")), release(community, QStringLiteral("9.0.0")) });
            publish("index.json", { release(community, QStringLiteral("1.2.0")) });
            checkOnce(store, QStringLiteral("ask"));
            require(offered(store, community) == "1.2.0" && row(community) == "official offers 1.2.0",
                "an installed community provider that both catalogues list keeps updating from the community");
            QCoro::waitFor(registry.uninstall(bundled));
            require(registry.module(bundled) && registry.module(bundled)->bundled, "the bundled copy is back");
        }

        // A catalogue request that meets a connection the system closed
        // while the app was away is tried again, and the check succeeds.
        {
            ProviderStore store(&registry, &database, &network, base);
            const qsizetype before = [] {
                const QMutexLocker lock(&g_providerLinesMutex);
                return g_providerLines.size();
            }();
            network.deadOnce.insert(QStringLiteral("checks.test/official.json"));
            checkOnce(store, QStringLiteral("ask"));
            const QMutexLocker lock(&g_providerLinesMutex);
            const QStringList lines = g_providerLines.mid(before);
            require(network.deadOnce.isEmpty() && lines.filter(QStringLiteral("download failed")).isEmpty()
                    && !lines.filter(QStringLiteral("providers: update check (manual), policy ask, official ok"))
                        .isEmpty(),
                "a dead connection is retried and the official catalogue answers");
        }

        // 6. The log carries ids, versions and codes, never an address.
        qInstallMessageHandler(previousHandler);
        {
            const QMutexLocker lock(&g_providerLinesMutex);
            require(!g_providerLines.isEmpty(), "scans were logged");
            for (const QString& line : std::as_const(g_providerLines)) {
                require(!line.contains(QStringLiteral("://")) && !line.contains(QStringLiteral("checks.test"))
                        && !line.contains(QStringLiteral("fed.test")),
                    "no log line names an address");
            }
        }
    }
    return 0;
}
