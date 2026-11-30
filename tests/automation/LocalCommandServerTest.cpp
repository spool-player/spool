#include "automation/LocalCommandServer.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "app/AppController.h"
#include "app/ArtworkService.h"
#include "app/HomeModelController.h"
#include "app/RouterController.h"
#include "app/SettingsSchema.h"
#include "automation/LocalControlProtocol.h"
#include "cache/DatabaseManager.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QNetworkProxy>
#include <QSettings>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>

#include <memory>
#include <utility>

using namespace Spool;
using SpoolTests::require;

namespace {
QString errorCode(const QJsonObject& response)
{
    return response["error"].toObject()["code"].toString();
}

// Drive the real server and client in one event loop. The sole timer is a
// failure deadline; requests complete on socket signals, never fixed sleeps.
class Client {
public:
    explicit Client(QJsonObject descriptor)
        : descriptor(std::move(descriptor))
    {
    }
    QJsonObject descriptor;

    QJsonObject frame(QString command, QJsonObject args = {}) const
    {
        return { { "id", "unit-request" }, { "command", command }, { "args", args }, { "token", descriptor["token"] } };
    }
    std::unique_ptr<QIODevice> socket() const
    {
        if (descriptor["transport"] == "tcp") {
            auto tcp = std::make_unique<QTcpSocket>();
            tcp->setProxy(QNetworkProxy::NoProxy);
            return tcp;
        }
        return std::make_unique<QLocalSocket>();
    }
    void connectSocket(QIODevice *device) const
    {
        if (auto *tcp = qobject_cast<QTcpSocket *>(device))
            tcp->connectToHost(QHostAddress::LocalHost, quint16(descriptor["port"].toInt()));
        else
            static_cast<QLocalSocket *>(device)->connectToServer(descriptor["endpoint"].toString());
    }
    QJsonObject raw(const QByteArray& bytes) const
    {
        auto peer = socket();
        QEventLoop loop;
        QTimer deadline;
        deadline.setSingleShot(true);
        QByteArray received;
        bool disconnected = false;
        const auto connected = [&] { require(peer->write(bytes) == bytes.size(), "complete request queued"); };
        const auto closed = [&] {
            received += peer->readAll();
            disconnected = true;
            loop.quit();
        };
        if (auto *tcp = qobject_cast<QTcpSocket *>(peer.get())) {
            QObject::connect(tcp, &QTcpSocket::connected, &loop, connected);
            QObject::connect(tcp, &QTcpSocket::disconnected, &loop, closed);
        } else {
            auto *local = static_cast<QLocalSocket *>(peer.get());
            QObject::connect(local, &QLocalSocket::connected, &loop, connected);
            QObject::connect(local, &QLocalSocket::disconnected, &loop, closed);
        }
        QObject::connect(peer.get(), &QIODevice::readyRead, &loop, [&] { received += peer->readAll(); });
        QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
        deadline.start(5000);
        connectSocket(peer.get());
        loop.exec();
        require(disconnected, "server completes and disconnects before deadline");
        require(received.endsWith('\n') && received.count('\n') == 1, "exactly one newline-framed response");
        QJsonParseError error;
        const auto document = QJsonDocument::fromJson(received, &error);
        require(error.error == QJsonParseError::NoError && document.isObject(), "response is a JSON object");
        return document.object();
    }
    QJsonObject request(const QJsonObject& request) const
    {
        return raw(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    }
    QJsonObject command(QString command, QJsonObject args = {}) const
    {
        const auto response = request(frame(command, args));
        require(response["id"] == "unit-request", "dispatch preserves request identity");
        return response;
    }
    QJsonObject result(QString command, QJsonObject args = {}) const
    {
        const auto response = this->command(command, args);
        require(response["ok"].toBool(), "valid command succeeds");
        return response["result"].toObject();
    }
};

void testFraming(const Client& client)
{
    for (const QByteArray& bytes : { QByteArray("{broken}\n"), QByteArray("[]\n"), QByteArray("null\n"),
             QByteArray("{}\n{}\n"), QByteArray("{}\ntrailing") })
        require(errorCode(client.raw(bytes)) == "invalid_request", "server rejects malformed JSON and extra frames");
    for (const QJsonObject& changes :
        { QJsonObject { { "id", "" } }, QJsonObject { { "id", QString(129, 'x') } }, QJsonObject { { "id", 42 } },
            QJsonObject { { "command", false } }, QJsonObject { { "args", QJsonArray {} } } }) {
        auto frame = client.frame("settings-get");
        for (auto it = changes.begin(); it != changes.end(); ++it)
            frame[it.key()] = it.value();
        require(errorCode(client.request(frame)) == "invalid_request",
            "server validates request envelope types and bounds");
    }
    auto boundary = client.frame("settings-get");
    boundary["id"] = QString(128, 'x');
    require(client.request(boundary)["id"] == boundary["id"], "maximum valid request id is accepted");
    auto full = client.frame("settings-get", { { "padding", "" } });
    const auto overhead = QJsonDocument(full).toJson(QJsonDocument::Compact).size() + 1;
    full["args"] = QJsonObject { { "padding", QString(LocalControl::MaxRequestBytes - overhead, 'x') } };
    const auto exact = QJsonDocument(full).toJson(QJsonDocument::Compact) + '\n';
    require(exact.size() == LocalControl::MaxRequestBytes && client.raw(exact)["ok"].toBool(),
        "maximum valid frame size is accepted");
    require(errorCode(client.raw(QByteArray(LocalControl::MaxRequestBytes + 1, 'x'))) == "request_too_large",
        "real server rejects oversized input even without a newline");
    require(client.command("settings-get")["ok"].toBool(), "bad requests leave the listener healthy");
}

void testSettings(const Client& client, DatabaseManager& database)
{
    const auto values = [&] { return client.result("settings-get")["values"].toObject(); };
    const QJsonObject before = values();
    require(before.contains("playback/seekPreviews") && !before.contains("action/downloads"),
        "settings-get exposes playback allowlist without page actions");
    require(findSettingSpec("action/downloads") && !findSettingSpec("action/downloads")->persisted,
        "negative setting fixture is a real non-persisted schema row");
    require(findSettingSpec("playback/videoOutput")
            && !settingSupportedOnPlatform(*findSettingSpec("playback/videoOutput")),
        "negative platform fixture is unsupported on this desktop");
    for (const QJsonObject& args :
        { QJsonObject { { "key", "not/a/setting" }, { "value", true } },
            QJsonObject { { "key", "action/downloads" }, { "value", true } },
            QJsonObject { { "key", "playback/videoOutput" }, { "value", "direct" } }, QJsonObject { { "value", true } },
            QJsonObject { { "key", "playback/maxStreamingThreads" }, { "value", 0 } },
            QJsonObject { { "key", "playback/maxStreamingThreads" }, { "value", 17 } },
            QJsonObject { { "key", "playback/maxStreamingThreads" }, { "value", 1.5 } },
            QJsonObject { { "key", "playback/maxStreamingThreads" }, { "value", "8" } },
            QJsonObject { { "key", "playback/renderQuality" }, { "value", "invented-quality" } },
            QJsonObject { { "key", "playback/seekPreviews" }, { "value", "false" } },
            QJsonObject { { "key", "playback/seekPreviews" }, { "value", 1 } },
            QJsonObject { { "key", "playback/seekPreviews" }, { "value", QJsonArray {} } },
            QJsonObject { { "key", "playback/seekPreviews" }, { "value", QJsonObject {} } },
            QJsonObject { { "key", "playback/seekPreviews" }, { "value", QJsonValue::Null } },
            QJsonObject { { "key", "playback/seekPreviews" } } }) {
        require(errorCode(client.command("settings-set", args)) == "invalid_argument",
            "settings-set rejects unknown, non-persisted, unsupported and invalid values");
        require(values() == before, "rejected settings writes have no observable mutation");
    }
    require(errorCode(client.command("settings-get", { { "key", "action/downloads" } })) == "invalid_argument",
        "settings-get cannot read outside its allowlist");
    const auto changed = client.result("settings-set", { { "key", "playback/seekPreviews" }, { "value", false } });
    require(changed["key"] == "playback/seekPreviews" && !changed["value"].toBool(true),
        "valid settings mutation reports its committed value");
    require(client.result("settings-get", { { "key", "playback/seekPreviews" } })["values"].toObject()
                == QJsonObject { { "playback/seekPreviews", false } }
            && QCoro::waitFor(database.loadSettingAsync("playback/seekPreviews", "missing")) == "false",
        "settings write reaches both live reads and persistence before success");
    client.result("settings-set", { { "key", "playback/seekPreviews" }, { "value", before["playback/seekPreviews"] } });
    for (const int threads : { 1, 16 })
        require(
            client.result("settings-set", { { "key", "playback/maxStreamingThreads" }, { "value", threads } })["value"]
                == threads,
            "slider endpoints are accepted without clamping");
    require(client.result("settings-set", { { "key", "playback/streamingHttpVersion" }, { "value", "http1" } })["value"]
            == "http1",
        "schema choice writes accept a declared enum value");
    for (const QString& key :
        { QStringLiteral("playback/maxStreamingThreads"), QStringLiteral("playback/streamingHttpVersion") })
        client.result("settings-set", { { "key", key }, { "value", before[key] } });
    require(values() == before, "valid settings can be restored through the same command path");
}

void testRouting(const Client& client, AppController& application, RouterController& router)
{
    require(errorCode(client.command("unknown-unit-command")) == "unknown_command", "unknown command is explicit");
    require(
        client.result("status")["initialized"].toBool() && client.result("state")["route"].toString() == router.route(),
        "status and state route to the actual application snapshot");
    const auto details
        = client.result("navigate", { { "route", "providerDetails" }, { "moduleId", "fixture.module" } });
    require(router.route() == "providerDetails" && router.args()["moduleId"] == "fixture.module"
            && details["route"] == "providerDetails",
        "navigation dispatch forwards route arguments to the router");
    require(errorCode(client.command("navigate", { { "route", "arbitrary-route" } })) == "invalid_argument"
            && router.route() == "providerDetails",
        "invalid navigation leaves the current route untouched");
    require(errorCode(client.command("navigate", { { "route", "providerDetails" } })) == "invalid_argument",
        "provider details requires a module id");
    MovieItem first;
    first.id = QStringLiteral("fixture:first");
    first.title = QStringLiteral("First");
    first.itemType = QStringLiteral("Movie");
    auto second = first;
    second.id = QStringLiteral("fixture:second");
    application.home()->resumeItems()->setMovies({ first, second });
    auto next = second;
    next.id = QStringLiteral("fixture:next");
    application.home()->nextUpItems()->setMovies({ next });
    const auto resume = client.result("items", { { "kind", "resume" }, { "offset", 1 }, { "limit", 1 } });
    require(resume["count"] == 2 && resume["items"].toArray().size() == 1
            && resume["items"].toArray()[0].toObject()["id"] == second.id
            && resume["items"].toArray()[0].toObject()["index"] == 1,
        "items dispatch selects and paginates the resume model");
    require(client.result("items", { { "kind", "next-up" } })["items"].toArray()[0].toObject()["id"] == next.id
            && client.result("items", { { "kind", "libraries" } })["count"] == 0,
        "items routes independently to next-up and library inventories");
    for (const QJsonObject& args : { QJsonObject { { "kind", "unknown" } }, QJsonObject { { "offset", -1 } },
             QJsonObject { { "limit", 0 } }, QJsonObject { { "limit", 501 } } })
        require(errorCode(client.command("items", args)) == "invalid_argument", "item pagination bounds are enforced");
    for (const QString& command : { QStringLiteral("pause"), QStringLiteral("resume"), QStringLiteral("seek") })
        require(errorCode(client.command(command)) == "no_playback", "transport commands require active playback");
    require(client.command("stop")["ok"].toBool(), "stop is accepted without active playback");
}

void stopWithPartialClient(LocalCommandServer& server, const Client& client, const QString& descriptorPath)
{
    auto peer = client.socket();
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    bool connected = false;
    bool disconnected = false;
    const auto opened = [&] {
        connected = true;
        loop.quit();
    };
    const auto closed = [&] {
        disconnected = true;
        loop.quit();
    };
    if (auto *tcp = qobject_cast<QTcpSocket *>(peer.get())) {
        QObject::connect(tcp, &QTcpSocket::connected, &loop, opened);
        QObject::connect(tcp, &QTcpSocket::disconnected, &loop, closed);
    } else {
        auto *local = static_cast<QLocalSocket *>(peer.get());
        QObject::connect(local, &QLocalSocket::connected, &loop, opened);
        QObject::connect(local, &QLocalSocket::disconnected, &loop, closed);
    }
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    deadline.start(5000);
    client.connectSocket(peer.get());
    if (!connected)
        loop.exec();
    require(connected, "partial client connects");
    peer->write("{\"id\":");
    client.result("settings-get"); // Event-loop barrier: server has accepted pending peers.
    server.stop();
    if (!disconnected)
        loop.exec();
    require(
        disconnected && !QFileInfo::exists(descriptorPath), "stop disconnects partial clients and removes discovery");
    server.stop();
}
}

SPOOL_TEST_MAIN("local-command-server")
{
    // Real dispatch needs an unshown QQuickView, never the developer's display.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    QTemporaryDir temporary;
    require(temporary.isValid(), "private command-server fixture root");
    qputenv("SPOOL_DATA_HOME", temporary.path().toUtf8());
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", temporary.filePath("credentials").toUtf8());
#ifdef Q_OS_UNIX
    QTemporaryDir runtime(QStringLiteral("/tmp/spool-command-XXXXXX"));
    require(runtime.isValid(), "short private socket runtime");
    qputenv("XDG_RUNTIME_DIR", runtime.path().toUtf8());
#endif
    QCoreApplication::setOrganizationName(QStringLiteral("SpoolTests"));
    QCoreApplication::setApplicationName(QStringLiteral("LocalCommandServer"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, temporary.path());
    DatabaseManager database;
    require(database.initialize(temporary.filePath("cache.sqlite")), "command database opens");
    ProviderRegistry registry(&database);
    SourceHub sources(&registry);
    ArtworkService artwork(QString(), 0, 1024, 1, nullptr);
    artwork.setSource(&sources);
    NativeAppWindow window(QStringLiteral("spool.command.unit"));
    PlayerController player(&window, sources.playback(), nullptr, QString());
    AppController application(&database, &sources, &artwork, &player);
    RouterController router(QStringLiteral("home"));
    LocalCommandServer server(&application, &router, &window, nullptr, &sources);
    QString error;
    const QString directory = LocalControl::directory(&error);
    const QString descriptorPath = QDir(directory).filePath("command-unit.json");
    require(server.start("command-unit", &error), "real command server starts");
    Client client(LocalControl::readDescriptor(descriptorPath));
    require(!client.result("status")["initialized"].toBool(), "status is available before initialization");
    require(
        errorCode(client.command("settings-get")) == "not_ready", "dispatch rejects commands before initialization");
    QEventLoop initialize;
    QTimer deadline;
    deadline.setSingleShot(true);
    QObject::connect(&application, &AppController::initializedChanged, &initialize, &QEventLoop::quit);
    QObject::connect(&deadline, &QTimer::timeout, &initialize, &QEventLoop::quit);
    deadline.start(5000);
    application.initialize();
    if (!application.initialized())
        initialize.exec();
    require(application.initialized(), "real application initializes without providers or playback");
    testRouting(client, application, router);
    testSettings(client, database);
    testFraming(client);
    const auto oldToken = client.descriptor["token"];
    const QString oldEndpoint = client.descriptor["endpoint"].toString();
    LocalCommandServer neighbor(&application, &router, &window, nullptr, &sources);
    require(neighbor.start("neighbor-unit", &error), "independent neighboring instance starts");
    const QString neighborPath = QDir(directory).filePath("neighbor-unit.json");
    Client neighborClient(LocalControl::readDescriptor(neighborPath));
    stopWithPartialClient(server, client, descriptorPath);
    require(QFileInfo::exists(neighborPath) && neighborClient.command("settings-get")["ok"].toBool(),
        "stopping one instance preserves a neighboring descriptor and listener");
#ifdef Q_OS_UNIX
    require(!QFileInfo::exists(oldEndpoint), "local socket inode is removed on stop");
#endif
    require(server.startTcp("command-unit", 0, &error), "stopped instance releases its lock for TCP restart");
    Client tcp(LocalControl::readDescriptor(descriptorPath));
    require(tcp.descriptor["token"] != oldToken, "restart issues a fresh capability");
    auto retired = tcp.frame("settings-get");
    retired["token"] = oldToken;
    require(errorCode(tcp.request(retired)) == "unauthorized", "retired capability cannot dispatch after restart");
    testFraming(tcp);
    stopWithPartialClient(server, tcp, descriptorPath);
    {
        LocalCommandServer temporaryServer(&application, &router, &window, nullptr, &sources);
        require(temporaryServer.start("command-unit", &error), "clean shutdown permits local instance reuse");
    }
    require(!QFileInfo::exists(descriptorPath), "destructor removes descriptor");
    require(!window.isVisible(), "unit dispatch never exposes the window");
    return 0;
}
