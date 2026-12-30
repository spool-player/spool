#pragma once

#include "TestMain.h"

#include "app/DownloadManager.h"
#include "app/HomeModelController.h"
#include "app/LibraryPrefetchController.h"
#include "app/LocalizationManager.h"
#include "app/RemoteTargetsController.h"
#include "app/RouterController.h"
#include "app/SettingsController.h"
#include "app/SettingsSyncController.h"
#include "cache/DatabaseManager.h"
#include "provider/ItemStateLedger.h"
#include "provider/ProviderCapabilities.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"
#include "providers/ProviderFixture.h"

#include <QJsonDocument>
#include <QPointer>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlPropertyMap>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <functional>
#include <utility>

// Inert services for the real AppShell. Playback transitions are driven by
// the test, and window and store requests never reach the desktop.
class ShellServices final : public QQmlPropertyMap {
    Q_OBJECT
public:
    explicit ShellServices(QObject *parent)
        : QQmlPropertyMap(this, parent)
    {
    }
    Q_INVOKABLE void setImmersive(bool) { }
    Q_INVOKABLE void setTitlebarVisible(bool) { }
    Q_INVOKABLE void setScreenBrightness(qreal) { }
    Q_INVOKABLE void goHome() { }
    Q_INVOKABLE void stepLocalPlaybackQueue(int step)
    {
        insert("lastStep", step);
    }
    Q_INVOKABLE void seekBack()
    {
        insert("positionSeconds", value("positionSeconds").toInt() - 10);
    }
    Q_INVOKABLE void seekForward()
    {
        insert("positionSeconds", value("positionSeconds").toInt() + 10);
    }
    Q_INVOKABLE void togglePause()
    {
        insert("paused", !value("paused").toBool());
    }
    Q_INVOKABLE void stopWithReason(const QString&, bool)
    {
        insert("visible", false);
    }
    // What the viewer says about the place, as PlayerController takes it.
    Q_INVOKABLE void answerPlaceQuestion(bool goThere)
    {
        insert("placeAnswer", goThere ? "there" : "here");
        insert("placeQuestion", QVariantMap {});
    }
    Q_INVOKABLE void dismissPlaceQuestion()
    {
        insert("placeAnswer", "later");
        insert("placeQuestion", QVariantMap {});
    }
    // A folder of the list on screen, which takes that list's place.
    Q_INVOKABLE void playFromModel(QObject *, int)
    {
        insert(QStringLiteral("visit"), value(QStringLiteral("visit")).toInt() + 1);
    }
    Q_INVOKABLE QVariantMap browsePlace() const
    {
        const int visit = value(QStringLiteral("visit")).toInt();
        return visit > 0 ? QVariantMap { { QStringLiteral("browseKind"), QStringLiteral("folder") },
            { QStringLiteral("browseId"), visit } }
                         : QVariantMap {};
    }
    Q_INVOKABLE bool returnToBrowse(const QVariantMap& place)
    {
        insert(QStringLiteral("browsed"), place.value(QStringLiteral("browseId")));
        return true;
    }
    Q_INVOKABLE void refresh(bool) { }
    Q_INVOKABLE void setMenuItem(const QVariant&) { }
    // Closing the dialog, as AppController does; the test opens it.
    Q_INVOKABLE void dismissPlayProblem()
    {
        insert(QStringLiteral("playProblem"), QVariantMap {});
    }
    Q_INVOKABLE void leavePage()
    {
        dismissPlayProblem();
        insert(QStringLiteral("pagesLeft"), value(QStringLiteral("pagesLeft")).toInt() + 1);
    }
    // One Play on its way, as the test says.
    Q_INVOKABLE bool callOffPlay()
    {
        const bool starting = !value(QStringLiteral("startingPlayItemId")).toString().isEmpty();
        insert(QStringLiteral("startingPlayItemId"), QString());
        return starting;
    }
    // A start that is still on its way, and the gap it is to fill.
    Q_INVOKABLE bool cancelPendingPlayback()
    {
        const bool starting = value(QStringLiteral("playbackStarting")).toBool();
        for (const auto *key : { "playbackStarting", "playbackTransition", "busy" })
            insert(QLatin1String(key), false);
        return starting;
    }
    // Every sign-in the shell reported, as "account" or "account failed".
    Q_INVOKABLE void playAfterSignIn(const QString& accountId, bool signedIn)
    {
        insert(QStringLiteral("signIns"),
            value(QStringLiteral("signIns")).toStringList()
                << (signedIn ? accountId : accountId + QStringLiteral(" failed")));
    }
signals:
    void openSearchKind(QString query, QString kind, QString title);
    void pointerBackRequested();
    void pointerForwardRequested();
    void platformSurfaceExposed(bool);
    void releasePreviewMemory();
    void aggressiveMemoryPressure();
    void expandPlayerRequested();
    void toastMessage(QString, bool);
    void remoteUiActionRequested(QString);
    void remoteMessageRequested(QString);
    void remoteContentRequested(QString, QString, QString);
    void updated(QString, QString, QString, bool);
    void installed(QString);
    void setupReady(QString);
    void problem(QString);
    void reviewRequested(QString);
    void updateWaiting(QString, QString);
    void filesClassified(QString, QStringList, QStringList, QString);
    void fileInspectionFinished(QString, QVariantMap, QString);
    void fileInstallationFinished(QString, QString, QString);
};

// Instantiated only by the dedicated integration test. No user accounts,
// settings, external network, playback devices or desktop windows are used.
class ExtensionIntegration final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString first MEMBER first CONSTANT)
    Q_PROPERTY(QString second MEMBER second CONSTANT)
    Q_PROPERTY(QString protectedAccount MEMBER protectedAccount NOTIFY changed)
    Q_PROPERTY(QObject *picker READ picker NOTIFY changed)
    Q_PROPERTY(int cycles MEMBER cycles NOTIFY changed)
public:
    explicit ExtensionIntegration(QObject *parent = nullptr)
        : QObject(parent)
    {
        if (!directory.isValid() || !server.listen(QHostAddress::LocalHost))
            qFatal("integration fixture could not initialize");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath("credentials").toUtf8());
        if (!database.initialize(directory.filePath("cache.sqlite")))
            qFatal("integration database could not initialize");
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (auto *socket = server.nextPendingConnection()) {
                auto buffer = std::make_shared<QByteArray>();
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, this, [this, socket, buffer] {
                    buffer->append(socket->readAll());
                    const auto split = buffer->indexOf("\r\n\r\n");
                    if (split < 0)
                        return;
                    int length = 0;
                    for (const auto& header : buffer->left(split).split('\n'))
                        if (header.toLower().startsWith("content-length:"))
                            length = header.mid(15).trimmed().toInt();
                    if (buffer->size() < split + 4 + length)
                        return;
                    const auto path = QString::fromUtf8(buffer->split(' ').value(1)).split('/');
                    const auto args = QJsonDocument::fromJson(buffer->mid(split + 4, length)).object().toVariantMap();
                    const auto operation = path.value(2);
                    const auto response = dispatch(path.value(1), operation, args);
                    const QByteArray body = QJsonDocument::fromVariant(response).toJson(QJsonDocument::Compact);
                    const bool fail = failStorage && operation == "dataRead";
                    const auto send = [guard = QPointer<QTcpSocket>(socket), body, fail] {
                        if (!guard)
                            return;
                        guard->write(QByteArray(fail ? "HTTP/1.1 503 Unavailable\r\n" : "HTTP/1.1 200 OK\r\n")
                            + "Content-Type: application/json\r\nConnection: close\r\nContent-Length: "
                            + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                        guard->disconnectFromHost();
                    };
                    socket->disconnect(this);
                    if (operation == "dataRead" && path.value(1) == "first" && std::exchange(holdRead, false))
                        heldRead = send;
                    else
                        send();
                });
            }
        });
        auto package = ProviderFixture::package("fixture.integration");
        auto manifest = QJsonDocument::fromJson(package.files["manifest.json"]).object();
        manifest["origins"] = QJsonArray { QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()) };
        manifest["capabilities"]
            = QJsonArray { "settingsStorage", "playbackPreferences", "remoteTargets", "accountActivation" };
        package.files["manifest.json"] = QJsonDocument(manifest).toJson();
        package.manifest = *Spool::ProviderManifest::parse(package.files["manifest.json"]);
        for (const auto& file : { QString("extension-integration.mjs"), QString("IntegrationPin.qml") }) {
            QFile input(SpoolTests::fixturePath("tests/providers/fixtures/") + file);
            if (!input.open(QIODevice::ReadOnly))
                qFatal("integration fixture missing");
            package.files[file.endsWith("mjs") ? "logic/provider.mjs" : "ui/Selection.qml"] = input.readAll();
        }
        const auto installs = directory.filePath("providers");
        if (!Spool::ProviderPackage::install(package, installs))
            qFatal("integration fixture installation failed");
        registry = std::make_unique<Spool::ProviderRegistry>(&database);
        registry->setInstallDirectory(installs);
        registry->loadModules();
        hub = std::make_unique<Spool::SourceHub>(registry.get());
        QCoro::waitFor(registry->restore());
        connect(registry.get(), &Spool::ProviderRegistry::componentRequested, this, [this](QObject *value) {
            context = value;
            emit changed();
        });
        first = add("first");
        second = add("second");
        settings = std::make_unique<Spool::SettingsController>(&database, nullptr, nullptr);
        settings->attachLocalization(&localization);
        sync = std::make_unique<Spool::SettingsSyncController>(settings.get(), &database, registry.get());
        settings->attachSync(sync.get());
        connect(sync.get(), &Spool::SettingsSyncController::cycleFinished, this, [this] {
            ++cycles;
            emit changed();
        });
        remote = std::make_unique<Spool::RemoteTargetsController>(hub.get(), registry.get(), nullptr);
        downloads = std::make_unique<Spool::DownloadManager>(hub.get(), directory.filePath("downloads"));
        QCoro::waitFor(settings->loadLocalAsync());
        QCoro::waitFor(sync->loadLocalAsync());
        prefetch = std::make_unique<Spool::LibraryPrefetchController>(hub->catalog(), hub->itemStates());
        home = std::make_unique<Spool::HomeModelController>(
            &database, hub->catalog(), hub->itemStates(), prefetch.get(), libraries);
        home->attachSettings(settings.get());
    }
    void expose(QQmlEngine *engine)
    {
        qml = engine->rootContext();
        auto *context = qml;
        context->setContextProperty("Integration", this);
        context->setContextProperty("Settings", settings.get());
        context->setContextProperty("SettingsSync", sync.get());
        context->setContextProperty("Providers", registry.get());
        context->setContextProperty("RemoteTargets", remote.get());
        context->setContextProperty("Downloads", downloads.get());
        context->setContextProperty("Sources", hub.get());
        context->setContextProperty("I18n", &localization);
        context->setContextProperty("Home", home.get());
        context->setContextProperty("Libraries", &libraries);
        auto *placeholders = new ShellServices(this);
        placeholders->insert("watchHistory", QVariant::fromValue<QObject *>(nullptr));
        placeholders->insert("official", registry->modules());
        placeholders->insert("storeAvailable", false);
        placeholders->insert("loading", false);
        placeholders->insert("error", QString());
        placeholders->insert("enabled", false);
        placeholders->insert("hdrPlayback", false);
        placeholders->insert("sessionActive", false);
        placeholders->insert("mediaKind", QStringLiteral("none"));
        placeholders->insert("fileLoaded", false);
        placeholders->insert("backAllowed", false);
        placeholders->insert("paused", false);
        placeholders->insert("lastStep", 0);
        placeholders->insert("title", QStringLiteral("Song"));
        placeholders->insert("seekable", true);
        placeholders->insert("positionSeconds", 30);
        placeholders->insert("live", false);
        placeholders->insert("speedTest", false);
        placeholders->insert("updates", QVariantList {});
        placeholders->insert("transfers", QVariantList {});
        placeholders->insert("currentEntry", QVariantMap {});
        placeholders->insert("startupError", QString());
        placeholders->insert("errorText", QString());
        placeholders->insert("busyText", QString());
        placeholders->insert("initialized", false);
        placeholders->insert("playbackTransition", false);
        placeholders->insert("reconnectingLive", false);
        placeholders->insert("changingChannel", false);
        placeholders->insert("playbackStarting", false);
        placeholders->insert("playProblem", QVariantMap {});
        placeholders->insert("placeQuestion", QVariantMap {});
        placeholders->insert("placeAnswer", QString());
        placeholders->insert("pagesLeft", 0);
        placeholders->insert("menuItem", QVariantMap {});
        placeholders->insert("startingPlayItemId", QString());
        placeholders->insert("signIns", QStringList {});
        placeholders->insert("browsed", QString());
        placeholders->insert("visible", false);
        placeholders->insert("busy", false);
        placeholders->insert("pending", false);
        placeholders->insert("pendingFingerprint", QString());
        placeholders->insert("localPlaylist", false);
        placeholders->insert("showing", false);
        placeholders->insert("hdrOutput", false);
        placeholders->insert("hdrSdrWhiteNits", 203);
        placeholders->insert("systemMemoryBytes", 0);
        placeholders->insert("embeddedVideoOutput", false);
        for (const auto *key : { "overlayX", "overlayY", "overlayWidth", "overlayHeight" })
            placeholders->insert(key, 0);
        placeholders->insert("connectionSpeedDescription", QString());
        context->setContextProperty("ProviderCapabilities", new Spool::ProviderCapabilities(this));
        context->setContextProperty("Router", new Spool::RouterController(QStringLiteral("settingsSync"), this));
        for (const auto *name :
            { "Player", "Store", "App", "Group", "NativeWindow", "PlayQueue", "Browse", "TlsTrust", "ItemState" })
            context->setContextProperty(name, placeholders);
    }
    // The system ended the app on `route` and starts it again.
    Q_INVOKABLE void bringBack(const QString& route, const QVariantMap& args)
    {
        Spool::RouterController ended(QStringLiteral("home"));
        ended.beginSession(false);
        ended.push(route, args);
        auto *router = new Spool::RouterController(QStringLiteral("home"), this);
        router->beginSession(true);
        qml->setContextProperty("Router", router);
    }
    Q_INVOKABLE bool expireSignIn()
    {
        try {
            QCoro::waitFor(hub->call(second, "remoteTargets", { { "expire", true } }));
        } catch (const std::exception&) {
            return hub->signInExpired(second);
        }
        return false;
    }
    Q_INVOKABLE void beginLibraries()
    {
        libraries.clear();
        home->setLibrariesLoading(true);
    }
    Q_INVOKABLE void finishLibraries(bool populated)
    {
        if (populated) {
            Spool::LibraryItem library;
            library.id = Spool::SourceHub::scoped(first, QStringLiteral("movies"));
            library.name = QStringLiteral("Movies");
            libraries.setLibraries({ library });
        }
        home->setLibrariesLoading(false);
    }
    Q_INVOKABLE QVariantMap stats(QString identity) const
    {
        return states.value(identity);
    }
    Q_INVOKABLE void changeAccountSetting(QString identity, QString key, QVariant value)
    {
        auto& state = states[identity];
        auto document = state.value("document").toMap();
        auto entries = document.value("entries").toMap();
        const auto clock = entries.value(key).toMap().value("clock").toULongLong() + 100000;
        entries.insert(key,
            QVariantMap { { "value", value }, { "clock", QString::number(clock) }, { "nonce", QString(32, 'a') } });
        document.insert("entries", entries);
        state.insert("document", document);
    }
    Q_INVOKABLE void holdNextRead()
    {
        holdRead = true;
    }
    Q_INVOKABLE bool readPending() const
    {
        return bool(heldRead);
    }
    Q_INVOKABLE void releaseRead()
    {
        std::exchange(heldRead, {})();
    }
    Q_INVOKABLE void setStorageFailure(bool fail)
    {
        failStorage = fail;
    }
    Q_INVOKABLE void startProtected()
    {
        protectedAccount = add("protected", true);
        emit changed();
    }
    Q_INVOKABLE bool running(QString id) const
    {
        return registry->sourceRunning(id);
    }
    Q_INVOKABLE QString capturePath(QString name) const
    {
        const auto path = qEnvironmentVariable("SPOOL_INTEGRATION_CAPTURES");
        if (path.isEmpty())
            return {};
        QDir().mkpath(path);
        return QDir(path).filePath(name + ".png");
    }
    QObject *picker() const
    {
        return context;
    }
signals:
    void changed();

private:
    QString add(const QString& identity, bool protectedSource = false)
    {
        const QString origin = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        const auto id = registry->finishSetup({},
            { { "module", "fixture.integration" }, { "account", identity }, { "label", identity },
                { "origins", QVariantList { origin } },
                { "configuration",
                    QVariantMap {
                        { "identity", identity }, { "server", origin }, { "protected", protectedSource } } } });
        registry->useAccount(id);
        return id;
    }
    QVariantMap dispatch(const QString& identity, const QString& operation, const QVariantMap& args)
    {
        auto& state = states[identity];
        if (state.isEmpty())
            state = { { "native",
                          QVariantMap { { "audioLanguage", "eng" }, { "audioMode", "Default" },
                              { "subtitleLanguage", "eng" }, { "subtitleMode", "Default" } } },
                { "writes", 0 }, { "remoteTargetRequests", 0 },
                { "queue",
                    QVariantList { QVariantMap { { "id", "movie" }, { "title", "Film" }, { "type", "Movie" },
                                       { "entryId", "one" } },
                        QVariantMap {
                            { "id", "movie" }, { "title", "Film" }, { "type", "Movie" }, { "entryId", "two" } } } } };
        if (operation == "preferencesRead")
            return { { "values", state["native"] },
                { "writable", QVariantList { "audioLanguage", "audioMode", "subtitleLanguage", "subtitleMode" } } };
        if (operation == "preferencesWrite") {
            auto values = state["native"].toMap();
            values.insert(args.value("values").toMap());
            state["native"] = values;
        } else if (operation == "dataInfo")
            return { { "maxBytes", 65536 }, { "conditionalWrites", false } };
        else if (operation == "dataRead")
            return state.contains("document") ? QVariantMap { { "found", true }, { "value", state.value("document") } }
                                              : QVariantMap { { "found", false } };
        else if (operation == "dataWrite") {
            state["document"] = args.value("value");
            state["writes"] = state["writes"].toInt() + 1;
        } else if (operation == "remoteTargets") {
            state["remoteTargetRequests"] = state["remoteTargetRequests"].toInt() + 1;
            return { { "targets",
                QVariantList { QVariantMap { { "id", "tv" }, { "name", "Loopback TV" },
                    { "commands", QVariantList { "pause", "queueRemove" } }, { "queueEditing", "in-place" } } } } };
        } else if (operation == "remoteState")
            return { { "state", "playing" }, { "commands", QVariantList { "pause", "queueRemove" } },
                { "positionTicks", "100000000" }, { "runtimeTicks", "1000000000" },
                { "queueRevision", QString::number(commands) } };
        else if (operation == "remoteQueue")
            return { { "items", state["queue"] }, { "cursor", QVariant::fromValue(nullptr) }, { "exhausted", true } };
        else if (operation == "remoteCommand") {
            ++commands;
            const auto command = args.value("command").toMap();
            if (command.value("action") == "queueRemove") {
                auto queue = state["queue"].toList();
                for (qsizetype i = queue.size(); i-- > 0;)
                    if (queue[i].toMap().value("entryId") == command.value("entryId"))
                        queue.removeAt(i);
                state["queue"] = queue;
            }
        }
        return {};
    }
    QTemporaryDir directory;
    QQmlContext *qml = nullptr;
    QTcpServer server;
    Spool::DatabaseManager database;
    Spool::LocalizationManager localization;
    QHash<QString, QVariantMap> states;
    std::unique_ptr<Spool::ProviderRegistry> registry;
    std::unique_ptr<Spool::SourceHub> hub;
    std::unique_ptr<Spool::SettingsController> settings;
    std::unique_ptr<Spool::LibraryPrefetchController> prefetch;
    Spool::LibraryListModel libraries;
    std::unique_ptr<Spool::HomeModelController> home;
    std::unique_ptr<Spool::SettingsSyncController> sync;
    std::unique_ptr<Spool::RemoteTargetsController> remote;
    std::unique_ptr<Spool::DownloadManager> downloads;
    QPointer<QObject> context;
    QString first, second, protectedAccount;
    std::function<void()> heldRead;
    bool holdRead = false;
    int cycles = 0, commands = 0;
    bool failStorage = false;
};
