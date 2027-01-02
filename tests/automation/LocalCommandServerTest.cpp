#include "automation/LocalCommandServer.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "app/ArtworkService.h"
#include "app/HomeModelController.h"
#include "app/OpenRequests.h"
#include "app/RouterController.h"
#include "app/SearchController.h"
#include "app/SettingsSchema.h"
#include "automation/LocalControlProtocol.h"
#include "cache/DatabaseManager.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"

#include <QDataStream>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLocalSocket>
#include <QNetworkProxy>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSet>
#include <QSettings>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#ifdef Q_OS_UNIX
#include <csignal>
#include <sys/resource.h>
#endif
#include <atomic>
#include <clocale>
#include <functional>
#include <memory>
#include <utility>

extern "C" {
#include <mpv/client.h>
}

namespace Spool {
struct LocalCommandServerTestAccess {
    static mpv_handle *core(PlayerController& player)
    {
        return player.m_mpvLifecycle.handle();
    }

    static void prepareDistantFilm(PlayerController& player)
    {
        // Defer dispatch so we can inspect the command without opening a network connection.
        player.m_sessionActive = true;
        player.m_seekDispatchReady = false;
        player.m_session.url = QStringLiteral("https://media.example/film.mkv");
        player.m_session.sourceBitrate = 90'000'000;
        player.m_positionTracker.setDuration(300);
        player.m_seekRanges = { QPointF(0, 30) };
        player.m_keyframeInterval = 2;
        player.m_networkMetrics[QStringLiteral("transport-samples")]
            = QVariantList { QVariantMap { { "path-rtt-ms", 150.0 } } };
        player.m_networkMetrics[QStringLiteral("capacity-bytes-per-second")] = 12'000'000;
    }

    static QByteArray seekFlags(const PlayerController& player)
    {
        return player.m_pendingSeekFlags;
    }
};
}

using namespace Spool;
using SpoolTests::require;

namespace {
class CommandFixtureProvider final : public Provider, public SearchSource {
public:
    CommandFixtureProvider(const QString& id, const QString& fixturePath, QObject *parent)
        : Provider(parent)
        , m_local(id, { fixturePath })
    {
        m_local.scan();
    }

    QString id() const override
    {
        return m_local.id();
    }
    QString displayName() const override
    {
        return QStringLiteral("Command fixture");
    }
    Capabilities capabilities() const override
    {
        return Provider::Search;
    }
    PlaybackSource *playback() override
    {
        return m_local.playback();
    }
    Catalog *catalog() override
    {
        return m_local.catalog();
    }
    ArtworkSource *artwork() override
    {
        return m_local.artwork();
    }
    SearchSource *search() override
    {
        return this;
    }
    bool ready() const override
    {
        return true;
    }
    bool signedIn() const override
    {
        return true;
    }
    QCoro::Task<std::vector<MovieItem>> fetchSearchSuggestions(int) override
    {
        co_return std::vector<MovieItem> {};
    }

    QCoro::Task<std::vector<MovieItem>> searchItems(QString query, int limit) override
    {
        if (query != QLatin1String("fixture"))
            co_return co_await m_local.searchItems(query, limit);
        MovieItem movie;
        movie.id = QStringLiteral("feature");
        movie.title = QStringLiteral("Fixture feature");
        movie.itemType = QStringLiteral("Movie");
        movie.year = 2024;
        movie.runtimeTicks = 42 * 10'000'000;
        MediaSourceInfo source;
        source.bitRate = 8'000'000;
        movie.mediaSources.append(source);
        MovieItem series;
        series.id = QStringLiteral("series");
        series.title = QStringLiteral("Fixture series");
        series.itemType = QStringLiteral("Series");
        std::vector<MovieItem> items { series, movie };
        items.resize(std::min(items.size(), size_t(limit)));
        co_return items;
    }

private:
    LocalProvider m_local;
};

// A same-item restart resumes mid-file, which the 0.2 s FLAC fixture cannot seek.
bool writeSilentWav(const QString& path, int seconds)
{
    constexpr quint32 rate = 8000;
    const quint32 bytes = rate * 2 * quint32(seconds);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    QDataStream out(&file);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32(36 + bytes);
    out.writeRawData("WAVEfmt ", 8);
    out << quint32(16) << quint16(1) << quint16(1) << rate << quint32(rate * 2) << quint16(2) << quint16(16);
    out.writeRawData("data", 4);
    out << bytes;
    const QByteArray silence(int(bytes), '\0');
    out.writeRawData(silence.constData(), int(silence.size()));
    return out.status() == QDataStream::Ok;
}

void waitUntil(const std::function<bool()>& condition, const char *message)
{
    SpoolTests::waitForCondition(condition, 5000);
    require(condition(), message);
}

std::atomic_int mpvProbeMessages = 0;
void collectMpvProbe(QtMsgType, const QMessageLogContext&, const QString& message)
{
    if (message.startsWith(QStringLiteral("mpv/")) && message.endsWith(QStringLiteral("spoolet-runtime-log-probe")))
        ++mpvProbeMessages;
}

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
        "unkeyed settings-get returns persisted values");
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
            QJsonObject { { "key", "playback/maxStreamingThreads" }, { "value", 33 } },
            QJsonObject { { "key", "playback/maxStreamingThreads" }, { "value", 1.5 } },
            QJsonObject { { "key", "playback/maxStreamingThreads" }, { "value", "8" } },
            QJsonObject { { "key", "playback/renderQuality" }, { "value", "invented-quality" } },
            QJsonObject { { "key", "diagnostics/mpvLogLevel" }, { "value", "invalid" } },
            QJsonObject { { "key", "i18n/locale" }, { "value", "not-a-locale" } },
            QJsonObject { { "key", "playback/seekPreviews" }, { "value", "false" } },
            QJsonObject { { "key", "playback/seekPreviews" }, { "value", 1 } },
            QJsonObject { { "key", "playback/seekPreviews" }, { "value", QJsonArray {} } },
            QJsonObject { { "key", "playback/seekPreviews" }, { "value", QJsonObject {} } },
            QJsonObject { { "key", "playback/seekPreviews" }, { "value", QJsonValue::Null } },
            QJsonObject { { "key", "playback/seekPreviews" } },
            QJsonObject { { "key", "playback/mpvConfigDirectory" }, { "value", "/tmp/remote-mpv" } },
            QJsonObject { { "key", "playback/volume" }, { "value", 30 } },
            QJsonObject { { "key", "playback/muted" }, { "value", true } },
            QJsonObject { { "key", "playback/mpvConfigMode" }, { "value", "custom" } } }) {
        require(errorCode(client.command("settings-set", args)) == "invalid_argument",
            "settings-set rejects unknown, non-persisted, unsupported and invalid values");
        require(values() == before, "rejected settings writes have no observable mutation");
    }
    require(client.result("settings-get", { { "key", "action/downloads" } })["values"].toObject().contains(
                "action/downloads"),
        "settings-get can read a non-writable schema entry");
    QHash<QString, QJsonObject> listed;
    for (const auto& value : client.result("settings-list")["settings"].toArray()) {
        const auto row = value.toObject();
        const auto key = row["key"].toString();
        require(!key.isEmpty() && !listed.contains(key) && row.contains("value") && row.contains("default")
                && !row["type"].toString().isEmpty() && !row["description"].toString().isEmpty(),
            "settings list exposes one complete row per schema entry");
        listed.insert(key, row);
    }
    require(listed.size() == settingSpecs().size(), "settings list covers the full public schema");
    for (const auto& spec : settingSpecs()) {
        const auto row = listed.value(QLatin1String(spec.key));
        require(!row.isEmpty() && row["default"] == QJsonValue::fromVariant(settingDefaultValue(spec)),
            "settings list uses the declared default for every key");
    }
    for (const auto& key : { "diagnostics/mpvLogLevel", "diagnostics/logPlayerStats", "playback/threadedStreaming",
             "playback/logStreamingPerformance" })
        require(listed.value(QLatin1String(key))["category"] == "diagnostics", "diagnostics are discoverable together");
    const QString secretKey = QStringLiteral("credentials/accessToken");
    const QString secret = QStringLiteral("private-setting-fixture");
    QCoro::waitFor(database.saveSettings({ { secretKey, secret } }));
    require(errorCode(client.command("settings-get", { { "key", secretKey } })) == "invalid_argument"
            && errorCode(client.command("settings-set", { { "key", secretKey }, { "value", "replacement" } }))
                == "invalid_argument"
            && !client.result("settings-get")["values"].toObject().contains(secretKey)
            && !QJsonDocument(client.result("settings-list")).toJson().contains(secret.toUtf8())
            && QCoro::waitFor(database.loadSettingAsync(secretKey)) == secret,
        "credential storage stays out of list, get and set");
    const auto changed = client.result("settings-set", { { "key", "playback/seekPreviews" }, { "value", false } });
    require(changed["key"] == "playback/seekPreviews" && !changed["value"].toBool(true),
        "valid settings mutation reports its committed value");
    require(client.result("settings-get", { { "key", "playback/seekPreviews" } })["values"].toObject()
                == QJsonObject { { "playback/seekPreviews", false } }
            && QCoro::waitFor(database.loadSettingAsync("playback/seekPreviews", "missing")) == "false",
        "settings write reaches both live reads and persistence before success");
    client.result("settings-set", { { "key", "playback/seekPreviews" }, { "value", before["playback/seekPreviews"] } });
    for (const int threads : { 1, 16, 32 })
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
    client.result("navigate", { { "route", "settings" }, { "rowKey", "playback/watchedThresholdPercent" } });
    require(router.route() == "settings" && router.args()["rowKey"] == "playback/watchedThresholdPercent",
        "settings opens at one setting");
    client.result("navigate", { { "route", "settings" }, { "categoryId", "streaming" } });
    require(router.route() == "settings" && router.args() == QVariantMap { { "categoryId", "streaming" } },
        "settings opens at one group");
    require(errorCode(client.command("navigate", { { "route", "settings" }, { "rowKey", "playback/unknown" } }))
                == "invalid_argument"
            && errorCode(client.command("navigate", { { "route", "settings" }, { "categoryId", "unknown" } }))
                == "invalid_argument"
            && router.args()["categoryId"] == "streaming",
        "an unknown setting or group leaves the route untouched");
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
    for (const QString& command :
        { QStringLiteral("pause"), QStringLiteral("resume"), QStringLiteral("seek"), QStringLiteral("click") })
        require(errorCode(client.command(command)) == "no_playback", "transport commands require active playback");
    require(client.command("stop")["ok"].toBool(), "stop is accepted without active playback");
}

void testSearchAndPlayback(const Client& client, ProviderRegistry& registry, SourceHub& hub, AppController& app,
    RouterController& router, PlayerController& player, const QTemporaryDir& temporary)
{
    const auto add = [&](const QString& account) {
        const QString id = registry.finishSetup(
            {}, { { "module", "fixture.automation" }, { "account", account }, { "label", account } });
        waitUntil([&] { return hub.source(id) != nullptr; }, "fixture account is signed in");
        return id.left(8);
    };
    require(errorCode(client.command("play", { { "id", "feature" } })) == "invalid_argument",
        "bare IDs require a signed-in account");
    const QString first = add(QStringLiteral("first"));
    const QString route = router.route();
    const QString uiQuery = app.search()->query();
    const auto query
        = QJsonObject { { "query", "fixture" }, { "kind", "movie" }, { "limit", 1 }, { "account", first } };
    const QJsonArray rows = client.result("search", query)["items"].toArray();
    require(rows
            == QJsonArray { QJsonObject { { "id", first + QStringLiteral(":feature") }, { "name", "Fixture feature" },
                { "year", 2024 }, { "kind", "movie" }, { "durationSeconds", 42 }, { "bitrate", 8'000'000 } } },
        "scoped search filters by kind before limiting and returns only public item metadata");
    require(router.route() == route && app.search()->query() == uiQuery,
        "search leaves the active UI route and query alone");
    require(client.result("search", { { "query", "fixture" } })["items"].toArray().size() == 2,
        "unscoped search searches the selected provider");
    require(
        errorCode(client.command("search", { { "query", "fixture" }, { "account", "00000000" } })) == "invalid_argument"
            && errorCode(client.command("search", { { "query", "fixture" }, { "limit", 1.5 } })) == "invalid_argument",
        "search validates source availability and integer result limits");

#ifndef Q_OS_ANDROID
    QFile config(temporary.filePath(QStringLiteral("mpv.conf")));
    require(config.open(QIODevice::WriteOnly) && config.write("ao=null\nloop-file=inf\n") > 0,
        "silent playback fixture config writes");
    config.close();
    player.setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, temporary.path() });
    const auto getMuted = [&] {
        auto *handle = LocalCommandServerTestAccess::core(player);
        int value = 0;
        require(handle && mpv_get_property(handle, "mute", MPV_FORMAT_FLAG, &value) >= 0,
            "the live mpv core exposes its initial mute property");
        return value != 0;
    };
    const auto audio
        = client.result("search", { { "query", "audio" }, { "kind", "audio" }, { "account", first } })["items"]
              .toArray();
    require(!audio.isEmpty(), "local fixture has an audio-only item that needs no renderer");
    const QString qualifiedId = audio[0].toObject()["id"].toString();
    bool mutedAtStart = false;
    const auto started = QObject::connect(&player, &PlayerController::sessionActiveChanged, &player, [&] {
        if (player.sessionActive())
            mutedAtStart = player.muted() && !player.fileLoaded();
    });
    player.setMuted(false);
    client.result("settings-set", { { "key", "diagnostics/mpvLogLevel" }, { "value", "no" } });
    const auto play
        = client.result("play", { { "id", SourceHub::rawId(qualifiedId) }, { "fromStart", true }, { "muted", true } });
    require(play["accepted"].toBool() && play["id"] == qualifiedId, "one signed-in account qualifies a bare item ID");
    waitUntil([&] { return player.fileLoaded(); }, "muted fixture reaches real audio playback");
    require(mutedAtStart && getMuted(), "session publishes muted before loading and the adopted mpv core starts muted");
    QObject::disconnect(started);
    require(!client.result("mute", { { "muted", false } })["playback"].toObject()["muted"].toBool(),
        "mute off changes the active session immediately");
    waitUntil([&] { return !getMuted(); }, "mute off reaches the active core");
    require(client.result("mute", { { "muted", true } })["playback"].toObject()["muted"].toBool(),
        "mute on changes the active session immediately");

    auto *core = LocalCommandServerTestAccess::core(player);
    const char *printCommand[] { "print-text", "spoolet-runtime-log-probe", nullptr };
    const auto handler = qInstallMessageHandler(collectMpvProbe);
    require(mpv_command(core, printCommand) >= 0, "mpv accepts a log probe with logging disabled");
    client.result("settings-set", { { "key", "diagnostics/mpvLogLevel" }, { "value", "info" } });
    require(mpvProbeMessages.load() == 0 && LocalCommandServerTestAccess::core(player) == core,
        "setting a live log level leaves the current core running");
    require(mpv_command(core, printCommand) >= 0, "mpv accepts a log probe after the live settings update");
    waitUntil([] { return mpvProbeMessages.load() == 1; }, "active core emits newly enabled informational logs");
    qInstallMessageHandler(handler);

    bool replaced = false;
    const auto stopped
        = QObject::connect(&player, &PlayerController::playbackStopped, &player, [&] { replaced = true; });
    player.setFileAudioDelayMs(120);
    app.selectStreamingQuality(1'000'000, 0);
    waitUntil([&] { return replaced && player.fileLoaded(); }, "a quality change replaces the muted session's core");
    QObject::disconnect(stopped);
    require(player.muted() && getMuted(), "a same-item quality change keeps the session mute on the new core");
    waitUntil([&] { return player.fileAudioDelayMs() == 120; }, "it restarts the same item, so its delay stays too");

    const auto playing = client.result("status");
    require(!playing["playback"].toObject()["title"].toString().isEmpty()
            && !playing["source"].toObject()["playMethod"].toString().isEmpty(),
        "status names the running session and its source");
    require(!client.result("stop")["playback"].toObject()["muted"].toBool() && !player.muted(),
        "ending a muted session restores the user's prior mute preference");
    const auto ended = client.result("status");
    require(ended["playback"].toObject()["title"].toString().isEmpty()
            && ended["source"].toObject()["sourceId"].toString().isEmpty()
            && ended["source"].toObject()["playMethod"].toString().isEmpty(),
        "status does not report the ended session as current, as it did after a failed play");
    require(
        errorCode(client.command("mute", { { "muted", true } })) == "no_playback", "mute requires an active session");
    const QString second = add(QStringLiteral("second"));
    const auto ambiguous = client.command("play", { { "id", "feature" } });
    const QString message = ambiguous["error"].toObject()["message"].toString();
    require(errorCode(ambiguous) == "invalid_argument" && message.contains(first) && message.contains(second),
        "ambiguous bare IDs list available source IDs");
#else
    Q_UNUSED(player);
    Q_UNUSED(temporary);
#endif
    require(errorCode(client.command("play-url", { { "url", "ftp://invalid.example/test" } })) == "invalid_argument"
            && errorCode(client.command("play-file", { { "path", "relative.mkv" } })) == "invalid_argument",
        "direct playback admits only explicit HTTP(S) URLs and absolute file paths");
}

void testTimelineClick(const Client& client, PlayerController& player)
{
    LocalCommandServerTestAccess::prepareDistantFilm(player);
    require(errorCode(client.command("click", { { "seconds", -1 } })) == "invalid_argument"
            && errorCode(client.command("click", { { "seconds", 301 } })) == "invalid_argument",
        "timeline clicks must stay inside the active session");
    client.result("seek", { { "seconds", 150 } });
    require(LocalCommandServerTestAccess::seekFlags(player) == "absolute+exact", "seek keeps the exact target");
    client.result("click", { { "seconds", 180 } });
    require(LocalCommandServerTestAccess::seekFlags(player) == "absolute+keyframes",
        "an expensive uncached click follows the timeline to a keyframe");
    client.result("click", { { "seconds", 15 } });
    require(LocalCommandServerTestAccess::seekFlags(player) == "absolute+exact", "a cached click stays exact");
    client.result("stop");
}

// The key reply is the state after the key took effect; callers read it.
// Stand in for a page whose Return handler navigates and then waits in a
// nested event loop, as the renderer handoff does when playback starts.
void testNavigationKey(const Client& client, NativeAppWindow& window, RouterController& router)
{
    // Navigate somewhere the reply cannot already report.
    const QString before = router.route();
    const QString target = before == "itemDetails" ? QStringLiteral("personDetails") : QStringLiteral("itemDetails");
    class NavigatingPage final : public QObject {
    public:
        NavigatingPage(RouterController& router, QString target)
            : m_router(router)
            , m_target(std::move(target))
        {
        }
        int presses = 0;

    protected:
        bool eventFilter(QObject *, QEvent *event) override
        {
            if (event->type() != QEvent::KeyPress || static_cast<QKeyEvent *>(event)->key() != Qt::Key_Return)
                return false;
            ++presses;
            m_router.push(m_target);
            QEventLoop handoff;
            QTimer::singleShot(50, &handoff, &QEventLoop::quit);
            handoff.exec(QEventLoop::ExcludeUserInputEvents);
            return true;
        }

    private:
        RouterController& m_router;
        QString m_target;
    } page(router, target);
    window.installEventFilter(&page);
    const auto reply = client.result("key", { { "name", "ok" } });
    window.removeEventFilter(&page);
    // Keys raise the app window by design; keep the rest of the suite unexposed.
    window.hide();
    require(page.presses == 1 && router.route() == target, "ok reaches the window once as Return");
    require(reply["route"] == target && reply["canBack"].toBool(),
        "the key reply carries the route its handler navigated to");
    require(client.command("status")["ok"].toBool(), "the listener serves the next command after a navigating key");
}

// Identity lookup, activation and idle against a small real scene. A press
// held past 1 ms is a press-and-hold here, so a click that let the event loop
// turn between press and release would be read as a hold, not a click.
void testSceneQueries(const Client& client, NativeAppWindow& window, AppController& app, const QTemporaryDir& temporary)
{
    const QString path = temporary.filePath(QStringLiteral("scene.qml"));
    QFile file(path);
    require(file.open(QIODevice::WriteOnly) && file.write(R"(import QtQuick
Item {
    id: root
    width: 400; height: 300
    property int clicks: 0
    property int rightClicks: 0
    property int holds: 0
    component Card: Rectangle {
        property var item: ({})
        property string label: ""
        width: 80; height: 40
        Text { anchors.centerIn: parent; text: parent.label }
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            pressAndHoldInterval: 1
            onPressAndHold: root.holds++
            onClicked: mouse => mouse.button === Qt.RightButton ? root.rightClicks++ : root.clicks++
        }
    }
    Card { objectName: "card"; x: 10; y: 10; item: ({ id: "acct0001:movie" }); label: "Journey Film" }
    Card { x: 110; y: 10; label: "Twin" }
    Card { x: 210; y: 10; label: "Twin" }
    Card { x: 10; y: 60; label: "Hidden"; visible: false }
    Card { x: 110; y: 60; label: "Faded"; opacity: 0 }
    Item {
        x: 10; y: 110; width: 100; height: 40; clip: true
        Card { x: 150; label: "Clipped" }
    }
    Item {
        objectName: "otherRow"; x: 210; y: 110; width: 100; height: 40
        Card { label: "S01E01 · Journey Episode" }
    }
    TextInput {
        objectName: "bareSecret"; x: 10; y: 160; width: 80; height: 20
        echoMode: TextInput.Password; text: "Swordfish-42"
    }
    Item {
        objectName: "aliasedSecret"; x: 110; y: 160; width: 80; height: 20
        property alias text: aliased.text
        property string label: "Password"
        TextInput { id: aliased; anchors.fill: parent; echoMode: TextInput.NoEcho; text: "Swordfish-42" }
    }
    Item {
        objectName: "revealedSecret"; x: 210; y: 160; width: 80; height: 20
        property int echoMode: TextInput.PasswordEchoOnEdit
        property alias text: revealed.text
        TextInput { id: revealed; anchors.fill: parent; text: "Swordfish-42" }
    }
    TextInput { x: 310; y: 160; width: 80; height: 20; text: "Plain entry" }
    // A dialog's scrim and a menu's backdrop take the click; hover-only and
    // disabled areas, siblings beneath in z, and a view's own tap layer
    // (MediaRow's, GridPointerArea) that hands the tap to its card, do not.
    Card { x: 10; y: 210; label: "Covered" }
    Item {
        x: 5; y: 205; width: 90; height: 50
        MouseArea { objectName: "scrim"; anchors.fill: parent }
    }
    Card { x: 110; y: 210; label: "Tapped" }
    Item {
        x: 105; y: 205; width: 90; height: 50
        Rectangle {
            anchors.fill: parent; color: "transparent"
            TapHandler { gesturePolicy: TapHandler.ReleaseWithinBounds }
        }
    }
    Card { x: 210; y: 210; label: "Passive" }
    Item {
        x: 205; y: 205; width: 90; height: 50
        Item { objectName: "backdrop"; anchors.fill: parent; TapHandler {} }
    }
    Card { x: 310; y: 210; label: "Hovered" }
    MouseArea { x: 305; y: 205; width: 90; height: 50; acceptedButtons: Qt.NoButton; hoverEnabled: true }
    Card { x: 10; y: 255; z: 1; label: "Raised" }
    MouseArea { x: 5; y: 250; width: 90; height: 50 }
    Card { x: 110; y: 255; label: "Unblocked" }
    MouseArea { x: 105; y: 250; width: 90; height: 50; enabled: false }
    Item {
        x: 210; y: 255; width: 80; height: 40
        Card { label: "Routed" }
        Item {
            objectName: "rowPointerArea"; anchors.fill: parent; z: 3
            TapHandler { gesturePolicy: TapHandler.DragThreshold; onTapped: root.clicks++ }
        }
    }
    Item {
        objectName: "appShell"
        property var providerOverlay: null
        property bool networkConsentPending: false
        property bool tlsTrustPending: false
    }
    Item {
        objectName: "shellRouteStack"
        property bool ready: true
        property var pendingLoader: null
        property var uiTransitionToken: 0
        property Item activeItem: Item { objectName: "page"; property bool contentReady: true }
    }
})") > 0,
        "scene fixture is written");
    file.close();
    window.resize(400, 300);
    window.setSource(QUrl::fromLocalFile(path));
    QObject *scene = window.rootObject();
    require(scene && window.status() == QQuickView::Ready, "scene fixture loads");

    const auto find = [&](QJsonObject args) { return client.result("find", args); };
    const auto movie = find({ { "itemId", "acct0001:movie" } });
    require(
        movie["count"] == 1 && movie["inView"] == 1 && movie["matches"].toArray()[0].toObject()["objectName"] == "card",
        "find resolves a card by its scoped model id");
    require(find({ { "label", "Journey Film" } })["count"] == 1,
        "a control and its own caption are one match, outermost first");
    require(find({ { "label", "Journey Epis" } })["count"] == 0
            && find({ { "label", "Journey Episode" }, { "contains", true }, { "within", "otherRow" } })["count"] == 1
            && find({ { "label", "Journey Film" }, { "within", "otherRow" } })["count"] == 0,
        "labels match exactly unless a substring is asked for, and within limits the subtree");
    for (const QString& label : { QStringLiteral("Hidden"), QStringLiteral("Faded"), QStringLiteral("Clipped") }) {
        const auto found = find({ { "label", label } });
        require(
            found["count"] == 1 && found["inView"] == 0, "hidden, transparent and clipped controls are not in view");
        require(errorCode(client.command("activate", { { "label", label } })) == "not_found",
            "activation refuses a control nobody could click");
    }
    require(errorCode(client.command("activate", { { "label", "Twin" } })) == "ambiguous",
        "activation refuses an ambiguous label instead of picking one");
    require(errorCode(client.command("find", {})) == "invalid_argument"
            && errorCode(client.command("activate", { { "label", "Journey Film" }, { "button", "middle" } }))
                == "invalid_argument",
        "find needs a selector and activation a known button");

    const auto activated = client.result("activate", { { "itemId", "acct0001:movie" } });
    require(activated["activated"].toObject()["objectName"] == "card" && activated["state"].isObject(),
        "activation reports its target and the resulting state");
    require(scene->property("clicks").toInt() == 1 && scene->property("holds").toInt() == 0,
        "activation is one click, delivered before any press-and-hold timer can run");
    client.result("activate", { { "label", "Journey Film" }, { "button", "right" } });
    require(scene->property("rightClicks").toInt() == 1 && scene->property("holds").toInt() == 0,
        "activation can deliver the secondary button");
    // Control: the same press held across event-loop turns is a hold.
    const QJsonObject centre { { "x", 50 }, { "y", 30 } };
    auto press = centre;
    press.insert("action", "press");
    client.result("pointer", press);
    waitUntil([&] { return scene->property("holds").toInt() == 1; }, "a held press becomes press-and-hold");
    auto release = centre;
    release.insert("action", "release");
    client.result("pointer", release);
    require(scene->property("clicks").toInt() == 1, "a press-and-hold does not also click");

    const QList<std::pair<QString, QString>> covered { { QStringLiteral("Covered"), QStringLiteral("\"scrim\"") },
        { QStringLiteral("Tapped"), QStringLiteral("Rectangle") },
        { QStringLiteral("Passive"), QStringLiteral("\"backdrop\"") } };
    for (const auto& [label, cover] : covered) {
        const auto blocked = client.command("activate", { { "label", label } });
        require(errorCode(blocked) == "blocked" && blocked["error"].toObject()["message"].toString().contains(cover),
            "activation refuses a control a modal covers and names what covers it");
    }
    require(scene->property("clicks").toInt() == 1, "a refused activation delivers no click");
    // Control: a real click on a covered control does not reach it either.
    auto covering = QJsonObject { { "x", 250 }, { "y", 230 }, { "action", "click" } };
    client.result("pointer", covering);
    require(scene->property("clicks").toInt() == 1, "the covering tap handler takes a real click too");
    for (const QString& label :
        { QStringLiteral("Hovered"), QStringLiteral("Raised"), QStringLiteral("Unblocked"), QStringLiteral("Routed") })
        client.result("activate", { { "label", label } });
    require(scene->property("clicks").toInt() == 5,
        "hover-only and disabled areas, siblings beneath in z and a view's own tap layer do not block activation");

    auto *shell = scene->findChild<QObject *>(QStringLiteral("appShell"));
    require(shell, "shell fixture is reachable");
    // Libraries still loading after the sign-in above clear the flag when they
    // finish, and every command runs the event loop that lets them.
    const auto heldBusy = QObject::connect(&app, &AppController::busyChanged, &app, [&] {
        if (!app.property("busy").toBool())
            app.setProperty("busy", true);
    });
    app.setProperty("busy", true);
    require(!client.result("idle")["idle"].toBool()
            && client.result("idle")["pending"].toArray().contains(QJsonValue("app-busy")),
        "busy work holds idle open");
    shell->setProperty("providerOverlay", QVariant::fromValue<QObject *>(shell));
    const auto picking = client.result("idle");
    require(picking["idle"].toBool() && picking["awaitingInput"].toArray() == QJsonArray { "provider-screen" },
        "a provider screen waiting for a person settles idle and is named as awaited input");
    shell->setProperty("providerOverlay", QVariant());
    shell->setProperty("networkConsentPending", true);
    require(client.result("idle")["awaitingInput"].toArray() == QJsonArray { "network-consent" },
        "a connection prompt is awaited input too");
    shell->setProperty("networkConsentPending", false);
    QObject::disconnect(heldBusy);
    app.setProperty("busy", false);

    auto *routes = scene->findChild<QObject *>(QStringLiteral("shellRouteStack"));
    auto *page = scene->findChild<QObject *>(QStringLiteral("page"));
    require(routes && page, "route fixture is reachable");
    const auto idle = client.result("idle");
    require(idle["idle"].toBool() && idle["pending"].toArray().isEmpty(), "a settled scene is idle");
    page->setProperty("contentReady", false);
    routes->setProperty("uiTransitionToken", 7);
    routes->setProperty("pendingLoader", QVariant::fromValue<QObject *>(page));
    const auto busy = client.result("idle")["pending"].toArray();
    require(busy.contains(QJsonValue("page-content")) && busy.contains(QJsonValue("route-transition"))
            && busy.contains(QJsonValue("route-loading")) && !client.result("idle")["idle"].toBool(),
        "idle names each unsettled route stage");
    routes->setProperty("uiTransitionToken", 0);
    routes->setProperty("pendingLoader", QVariant());
    require(client.result("idle")["idle"].toBool(),
        "idle returns once the route closes its transition, as RouteStack's watchdog does for a stuck page");

    // A password is never a label: not a bare field's, not a wrapper's that
    // aliases one (TextFieldRow), not a revealed field's in a secret row.
    const QJsonObject exact { { "label", "Swordfish-42" } };
    const QJsonObject partial { { "label", "Swordfish" }, { "contains", true } };
    const QList<QJsonObject> replies { client.command("find", exact), client.command("find", partial),
        client.command("activate", exact), client.command("activate", partial),
        client.command("find", { { "objectName", "revealedSecret" } }),
        client.command("activate", { { "objectName", "bareSecret" } }), client.command("state"),
        client.command("idle") };
    require(replies[0]["result"].toObject()["count"] == 0 && replies[1]["result"].toObject()["count"] == 0
            && errorCode(replies[2]) == "not_found" && errorCode(replies[3]) == "not_found",
        "secret text matches no control, exactly or as a substring");
    require(replies[4]["result"].toObject()["count"] == 1 && replies[5]["ok"].toBool()
            && find({ { "label", "Password" } })["matches"].toArray()[0].toObject()["objectName"] == "aliasedSecret"
            && find({ { "label", "Plain entry" } })["count"] == 1,
        "secret fields still answer to their names and labels, and plain text still matches");
    for (const QJsonObject& reply : replies)
        require(!QJsonDocument(reply).toJson().contains("Swordfish"), "no reply carries secret text");
    window.setSource({});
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
    // A key command raises the window; draw it without a GPU on every host.
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    std::setlocale(LC_NUMERIC, "C");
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
    const QString media = temporary.filePath(QStringLiteral("media"));
    require(QDir().mkpath(media) && writeSilentWav(QDir(media).filePath("audio.wav"), 10),
        "private audio fixture is available to the fake provider");
    ProviderManifest fixture;
    fixture.id = QStringLiteral("fixture.automation");
    fixture.name = QStringLiteral("Automation fixture");
    fixture.version = QStringLiteral("1.0.0");
    registry.addNativeModule(fixture, [media](const QString& id, const QVariantMap&, QObject *parent) {
        return new CommandFixtureProvider(id, media, parent);
    });
    SourceHub sources(&registry);
    ArtworkService artwork(QString(), 0, 1024, 1, nullptr);
    artwork.setSource(&sources);
    NativeAppWindow window(QStringLiteral("spool.command.unit"));
    PlayerController player(&window, sources.playback(), nullptr, QString());
    AppController application(&database, &sources, &artwork, &player);
    RouterController router(QStringLiteral("home"));
    OpenRequests openRequests;
    LocalCommandServer server(&application, &router, &window, nullptr, &sources, &openRequests);
    QString error;
    const QString directory = LocalControl::directory(&error);
    const QString descriptorPath = QDir(directory).filePath("command-unit.json");
#ifdef Q_OS_UNIX
    {
        // The file size limit applies to every thread. Let the database
        // worker finish creating its files before simulating a full disk.
        QCoro::waitFor(database.loadDeviceIdAsync());
        require(database.unsavedReason().isEmpty(), "the command database can save before the disk fills");
        std::signal(SIGXFSZ, SIG_IGN);
        rlimit before {};
        getrlimit(RLIMIT_FSIZE, &before);
        const rlimit none { 0, before.rlim_max };
        setrlimit(RLIMIT_FSIZE, &none);
        const bool started = server.start("command-unit", &error);
        setrlimit(RLIMIT_FSIZE, &before);
        require(!started && error.contains("Cannot publish instance discovery"),
            "an empty lock needs no write, but a full disk prevents publishing the descriptor");
    }
#endif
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
    testNavigationKey(client, window, router);
    testSettings(client, database);
    testFraming(client);
    const auto oldToken = client.descriptor["token"];
    const QString oldEndpoint = client.descriptor["endpoint"].toString();
    LocalCommandServer neighbor(&application, &router, &window, nullptr, &sources, &openRequests);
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
    testNavigationKey(tcp, window, router);
    QCoro::waitFor(registry.restore());
    testSearchAndPlayback(tcp, registry, sources, application, router, player, temporary);
    testSceneQueries(tcp, window, application, temporary);
    testTimelineClick(tcp, player);
    stopWithPartialClient(server, tcp, descriptorPath);
    {
        LocalCommandServer temporaryServer(&application, &router, &window, nullptr, &sources, &openRequests);
        require(temporaryServer.start("command-unit", &error), "clean shutdown permits local instance reuse");
    }
    require(!QFileInfo::exists(descriptorPath), "destructor removes descriptor");
    require(!window.isVisible(), "unit dispatch never exposes the window");
    return 0;
}
