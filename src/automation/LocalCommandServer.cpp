#include "LocalCommandServer.h"
#include "LocalControlProtocol.h"
#include "SceneQuery.h"
#include "app/AppController.h"
#include "app/DownloadManager.h"
#include "app/OpenRequests.h"
#include "app/RouterController.h"
#include "app/SettingsSchema.h"
#include "app/SettingsSyncController.h"
#include "common/AsyncTask.h"
#include "common/FileLock.h"
#include "common/PrivateFile.h"
#include "platform/NativeAppWindow.h"
#include "platform/PlatformPaths.h"
#include "provider/SourceHub.h"
#ifdef Q_OS_IOS
#include "platform/ios/IOSKeyboardInput.h"
#include <QGuiApplication>
#include <QInputMethod>
#endif
#include <QRegularExpression>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QInputMethodEvent>
#include <QInputMethodQueryEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLocalSocket>
#include <QMouseEvent>
#include <QNetworkProxy>
#include <QPointer>
#include <QQuickItem>
#include <QSaveFile>
#include <QTcpSocket>
#include <QTimer>
#include <QUuid>
#include <climits>
#include <cmath>
#include <stdexcept>
#ifdef Q_OS_UNIX
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Spool {
namespace {
    const QString SyncEnabledKey = QStringLiteral("settingsSync/enabled");
    const QString SyncStatusKey = QStringLiteral("settingsSync/status");
    bool visibleSetting(const SettingSpec& spec)
    {
        static const QRegularExpression sensitiveKey(QStringLiteral("credential|password|passwd|secret|token|"
                                                                    "api[-_]?key|private[-_]?key|authorization"),
            QRegularExpression::CaseInsensitiveOption);
        return !spec.sensitive && !sensitiveKey.match(QLatin1String(spec.key)).hasMatch();
    }

    bool writableSetting(const SettingSpec& spec)
    {
        // mpv loads mpv.conf and scripts from the configured directory, so a
        // remote client must not be able to choose or enable that code path.
        const QLatin1String key(spec.key);
        if (key == QLatin1String("playback/mpvConfigDirectory") || key == QLatin1String("playback/mpvConfigMode"))
            return false;
        return settingSupportedOnPlatform(spec) && key != QLatin1String("playback/volume")
            && key != QLatin1String("playback/muted")
            && (spec.persisted || QLatin1String(spec.key) == QLatin1String("action/subtitleAppearancePreset"));
    }

    QJsonObject searchItemJson(const MovieItem& item)
    {
        QJsonObject row { { QStringLiteral("id"), item.id }, { QStringLiteral("name"), item.title },
            { QStringLiteral("year"), item.year > 0 ? QJsonValue(item.year) : QJsonValue(QJsonValue::Null) },
            { QStringLiteral("kind"), item.itemType.toLower() } };
        if (item.runtimeTicks > 0)
            row.insert(QStringLiteral("durationSeconds"), item.runtimeTicks / 10'000'000.0);
        if (!item.mediaSources.isEmpty() && item.mediaSources.first().bitRate > 0)
            row.insert(QStringLiteral("bitrate"), item.mediaSources.first().bitRate);
        return row;
    }

    QCoro::Task<MovieItem> itemStateTask(QPointer<SourceHub> sources, QString itemId, QString field, QJsonValue value)
    {
        if (field == QStringLiteral("played"))
            co_await sources->setItemPlayed(itemId, value.toBool());
        else if (field == QStringLiteral("favorite"))
            co_await sources->setItemFavorite(itemId, value.toBool());
        else if (field == QStringLiteral("position"))
            co_await sources->setItemPlaybackPosition(itemId, qint64(value.toDouble() * 10'000'000.0));
        if (!sources)
            throw std::runtime_error("source_unavailable");
        co_return co_await sources->fetchItemDetails(itemId);
    }

    QJsonObject itemJson(const MovieItem& item, int index)
    {
        QJsonArray sources;
        for (const auto& source : item.mediaSources) {
            int width = 0;
            int height = 0;
            for (const auto& stream : source.streams) {
                width = qMax(width, stream.width);
                height = qMax(height, stream.height);
            }
            sources.append(QJsonObject { { QStringLiteral("bitrate"), source.bitRate },
                { QStringLiteral("sizeBytes"), double(source.size) }, { QStringLiteral("width"), width },
                { QStringLiteral("height"), height } });
        }
        return { { QStringLiteral("index"), index }, { QStringLiteral("id"), item.id },
            { QStringLiteral("title"), item.title }, { QStringLiteral("type"), item.itemType },
            { QStringLiteral("playable"), item.isPlayable() }, { QStringLiteral("sources"), sources } };
    }
    void closeSocket(QIODevice *socket, bool abort)
    {
        if (auto *local = qobject_cast<QLocalSocket *>(socket)) {
            if (abort)
                local->abort();
            else
                local->disconnectFromServer();
        } else if (auto *tcp = qobject_cast<QTcpSocket *>(socket)) {
            if (abort)
                tcp->abort();
            else
                tcp->disconnectFromHost();
        }
    }

    // The object keyboard input would reach, if it is an editable field.
    QObject *editableFocus(QWindow *window)
    {
        QObject *focus = window->focusObject();
        if (!focus)
            return nullptr;
        QInputMethodQueryEvent query(Qt::ImEnabled | Qt::ImReadOnly);
        QCoreApplication::sendEvent(focus, &query);
        return query.value(Qt::ImEnabled).toBool() && !query.value(Qt::ImReadOnly).toBool() ? focus : nullptr;
    }

    // A commit sent straight to the field, as an input method would send it.
    bool commitText(QObject *field, const QString& text)
    {
        QInputMethodEvent commit;
        commit.setCommitString(text);
        QCoreApplication::sendEvent(field, &commit);
        return commit.isAccepted();
    }

#ifdef Q_OS_IOS
    // Sees whether input typed through UIKit reached the field.
    class InputWitness final : public QObject {
    public:
        explicit InputWitness(QEvent::Type type)
            : m_type(type)
        {
        }
        bool delivered = false;

    protected:
        bool eventFilter(QObject *, QEvent *event) override
        {
            delivered = delivered || event->type() == m_type;
            return false;
        }

    private:
        QEvent::Type m_type;
    };
#endif
}

LocalCommandServer::LocalCommandServer(AppController *app, RouterController *router, NativeAppWindow *window,
    DownloadManager *downloads, SourceHub *sources, OpenRequests *openRequests)
    : m_app(app)
    , m_router(router)
    , m_window(window)
    , m_downloads(downloads)
    , m_sources(sources)
    , m_openRequests(openRequests)
{
    const auto shutdown = [this] {
        stop();
        if (m_openRequests)
            m_openRequests->discard();
    };
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, shutdown);
    connect(window, &NativeAppWindow::closeRequested, this, shutdown);
    m_inputClock.start();
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    m_server.setMaxPendingConnections(8);
    connect(&m_server, &QLocalServer::newConnection, this, &LocalCommandServer::acceptConnections);
    m_capture.settle.setSingleShot(true);
    m_capture.deadline.setSingleShot(true);
    connect(&m_capture.settle, &QTimer::timeout, this, [this] { stopCapture(QStringLiteral("settled")); });
    connect(&m_capture.deadline, &QTimer::timeout, this, [this] { stopCapture(QStringLiteral("deadline")); });
    m_tcpServer.setProxy(QNetworkProxy::NoProxy);
    m_tcpServer.setMaxPendingConnections(8);
    connect(&m_tcpServer, &QTcpServer::newConnection, this, &LocalCommandServer::acceptConnections);
}
LocalCommandServer::~LocalCommandServer()
{
    stop();
}

bool LocalCommandServer::start(const QString& requestedInstance, QString *error)
{
    return startInternal(requestedInstance, -1, error);
}

bool LocalCommandServer::startTcp(const QString& requestedInstance, quint16 port, QString *error)
{
    return startInternal(requestedInstance, port, error);
}

bool LocalCommandServer::startInternal(const QString& requestedInstance, int tcpPort, QString *error)
{
    const QString directory = LocalControl::directory(error);
    if (directory.isEmpty())
        return false;
    m_generatedName = requestedInstance.isEmpty();
    m_instance = m_generatedName ? QStringLiteral("%1-%2")
                                       .arg(QCoreApplication::applicationPid())
                                       .arg(QUuid::createUuid().toString(QUuid::Id128).left(8))
                                 : requestedInstance;
    if (!LocalControl::validInstance(m_instance)) {
        *error = QStringLiteral("Instance must be 1-64 ASCII letters, digits, dots, underscores or hyphens");
        return false;
    }
    m_lock = std::make_unique<InstanceLock>(QDir(directory).filePath(m_instance + QStringLiteral(".lock")));
    // After a crash, a launch that looks for a running Spool takes this name for a moment.
    if (const auto state = m_lock->take(1000); state != FileLock::State::Mine) {
        m_lock.reset();
        *error = state == FileLock::State::Busy ? QStringLiteral("Instance identifier is already in use")
                                                : QStringLiteral("The control lock file could not be written");
        return false;
    }
    QString endpoint
        = tcpPort < 0 ? LocalControl::localEndpoint(directory, m_instance, error) : QStringLiteral("127.0.0.1");
    if (endpoint.isEmpty()) {
        m_lock.reset();
        return false;
    }
#ifndef Q_OS_UNIX
    if (tcpPort < 0)
        endpoint += QLatin1Char('-') + QUuid::createUuid().toString(QUuid::Id128);
#endif
#ifdef Q_OS_UNIX
    if (tcpPort < 0) {
        struct stat address {};
        if (lstat(QFile::encodeName(endpoint).constData(), &address) == 0) {
            if (!S_ISSOCK(address.st_mode) || address.st_uid != geteuid()) {
                *error = QStringLiteral("The reserved control address is not an owned socket");
                m_lock.reset();
                return false;
            }
            QLocalSocket live;
            live.connectToServer(endpoint);
            if (live.waitForConnected(100)) {
                *error = QStringLiteral("The reserved control address is already listening");
                m_lock.reset();
                return false;
            }
            if (live.error() != QLocalSocket::ConnectionRefusedError) {
                *error = QStringLiteral("Cannot establish that the reserved control socket is stale");
                m_lock.reset();
                return false;
            }
            // The selected registry/instance lock is held. Remove only its
            // unreachable, owned socket left by an interrupted process.
            if (!QLocalServer::removeServer(endpoint)) {
                *error = QStringLiteral("Cannot remove the stale owned control socket");
                m_lock.reset();
                return false;
            }
        } else if (errno != ENOENT) {
            *error = QStringLiteral("Cannot inspect the reserved control address");
            m_lock.reset();
            return false;
        }
    }
#endif
    const bool listening
        = tcpPort < 0 ? m_server.listen(endpoint) : m_tcpServer.listen(QHostAddress::LocalHost, quint16(tcpPort));
    if (!listening) {
        *error = QStringLiteral("Cannot listen on the private local socket");
        m_lock.reset();
        return false;
    }
    m_token = QUuid::createUuid().toString(QUuid::Id128) + QUuid::createUuid().toString(QUuid::Id128);
    m_descriptorPath = QDir(directory).filePath(m_instance + QStringLiteral(".json"));
    QJsonObject data { { QStringLiteral("instance"), m_instance }, { QStringLiteral("endpoint"), endpoint },
        { QStringLiteral("token"), m_token }, { QStringLiteral("pid"), QCoreApplication::applicationPid() },
        { QStringLiteral("dataDirectory"), LocalControl::dataDirectoryKey(persistentDataRoot()) } };
    if (tcpPort >= 0) {
        data.insert(QStringLiteral("transport"), QStringLiteral("tcp"));
        data.insert(QStringLiteral("endpoint"), QStringLiteral("127.0.0.1"));
        data.insert(QStringLiteral("port"), m_tcpServer.serverPort());
    }
    const QByteArray bytes = QJsonDocument(data).toJson(QJsonDocument::Compact);
    if (!savePrivateFile(m_descriptorPath, bytes)) {
        *error = QStringLiteral("Cannot publish instance discovery");
        stop();
        return false;
    }
    return true;
}

void LocalCommandServer::stop()
{
    m_server.close();
    m_tcpServer.close();
    const auto connections = std::exchange(m_connections, {});
    for (QIODevice *socket : connections) {
        disconnect(socket, nullptr, this, nullptr);
        closeSocket(socket, true);
        socket->deleteLater();
    }
    if (!m_descriptorPath.isEmpty()) {
        QFile::remove(m_descriptorPath);
        m_descriptorPath.clear();
    }
    if (m_lock && m_generatedName)
        m_lock->remove();
    m_lock.reset();
}

void LocalCommandServer::acceptConnections()
{
    while (m_server.hasPendingConnections())
        acceptSocket(m_server.nextPendingConnection());
    while (m_tcpServer.hasPendingConnections())
        acceptSocket(m_tcpServer.nextPendingConnection());
}

void LocalCommandServer::acceptSocket(QIODevice *socket)
{
    socket->setParent(this);
    if (m_connections.size() >= 8) {
        closeSocket(socket, true);
        socket->deleteLater();
        return;
    }
    m_connections.insert(socket);
    const auto disconnected = [this, socket] {
        m_connections.remove(socket);
        socket->deleteLater();
    };
    if (auto *local = qobject_cast<QLocalSocket *>(socket)) {
        local->setReadBufferSize(LocalControl::MaxRequestBytes + 1);
        connect(local, &QLocalSocket::disconnected, this, disconnected);
    } else if (auto *tcp = qobject_cast<QTcpSocket *>(socket)) {
        tcp->setReadBufferSize(LocalControl::MaxRequestBytes + 1);
        connect(tcp, &QTcpSocket::disconnected, this, disconnected);
    }
    QTimer::singleShot(LocalControl::RequestTimeoutMs, this, [this, socket = QPointer<QIODevice>(socket)] {
        if (!socket || !m_connections.contains(socket) || socket->property("waitingForOpen").toBool())
            return;
        reject(socket, socket->property("requestId").toString(), QStringLiteral("timeout"),
            QStringLiteral("Request did not complete before the server deadline"));
        closeSocket(socket, true);
    });
    auto buffer = std::make_shared<QByteArray>();
    connect(socket, &QIODevice::readyRead, this, [this, socket, buffer] {
        if (socket->property("dispatched").toBool()) {
            if (socket->bytesAvailable() > 0)
                closeSocket(socket, true);
            return;
        }
        *buffer += socket->readAll();
        if (buffer->size() > LocalControl::MaxRequestBytes) {
            reject(socket, {}, QStringLiteral("request_too_large"), QStringLiteral("Request exceeds 1 MiB"));
            return;
        }
        const qsizetype newline = buffer->indexOf('\n');
        if (newline < 0)
            return;
        socket->setProperty("dispatched", true);
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(buffer->left(newline), &error);
        if (newline != buffer->size() - 1 || error.error != QJsonParseError::NoError || !document.isObject()) {
            reject(socket, {}, QStringLiteral("invalid_request"),
                QStringLiteral("Expected one newline-framed JSON object"));
            return;
        }
        const QJsonObject request = document.object();
        const QString id = request.value(QStringLiteral("id")).toString();
        socket->setProperty("requestId", id);
        if (id.isEmpty() || id.size() > 128 || !request.value(QStringLiteral("args")).isObject()
            || !request.value(QStringLiteral("command")).isString()) {
            reject(socket, id, QStringLiteral("invalid_request"),
                QStringLiteral("Missing or invalid id, command or args"));
            return;
        }
        if (request.value(QStringLiteral("token")).toString() != m_token) {
            reject(socket, id, QStringLiteral("unauthorized"), QStringLiteral("Invalid local capability"));
            return;
        }
        dispatch(socket, request);
    });
}

void LocalCommandServer::finish(QIODevice *socket, const QString& id, const QJsonObject& result)
{
    if (socket->property("finished").toBool())
        return;
    socket->setProperty("finished", true);
    QByteArray bytes = QJsonDocument(result).toJson(QJsonDocument::Compact) + '\n';
    if (bytes.size() > LocalControl::MaxResponseBytes)
        bytes = QJsonDocument(LocalControl::failure(id, QStringLiteral("response_too_large"),
                                  QStringLiteral("Result exceeds 1 MiB; request a smaller page")))
                    .toJson(QJsonDocument::Compact)
            + '\n';
    socket->write(bytes);
    // A key or pointer action can queue expensive UI work for the next GUI
    // turn. Hand off the reply now rather than waiting for a write notifier
    // to run after that work. flush() never waits for the peer to read.
    if (auto *local = qobject_cast<QLocalSocket *>(socket))
        local->flush();
    else if (auto *tcp = qobject_cast<QTcpSocket *>(socket))
        tcp->flush();
    closeSocket(socket, false);
}
void LocalCommandServer::reject(QIODevice *socket, const QString& id, const QString& code, const QString& message)
{
    finish(socket, id, LocalControl::failure(id, code, message));
}

// Where keyboard input lands: the focused item's QML type, the nearest
// ancestor with an objectName, and whether it can be seen. Types and object
// names only, never text or bound values.
QJsonObject LocalCommandServer::focusState() const
{
    QQuickItem *item = m_window->activeFocusItem();
    if (!item)
        return { { QStringLiteral("item"), QJsonValue::Null } };
    QString named;
    for (QQuickItem *ancestor = item; ancestor && named.isEmpty(); ancestor = ancestor->parentItem())
        named = ancestor->objectName();
    QString type = QString::fromLatin1(item->metaObject()->className());
    type = type.section(QStringLiteral("_QML"), 0, 0);
    return { { QStringLiteral("item"), type }, { QStringLiteral("named"), named },
        { QStringLiteral("visible"), item->isVisible() },
        { QStringLiteral("contentItem"), item == m_window->contentItem() } };
}

QJsonObject LocalCommandServer::state() const
{
    const auto player = m_app->player();
    const auto sampledPosition = player->sampledPositionSeconds();
    // Deliberate allowlist: no URLs, provider properties, credentials, logs or arbitrary QML values.
    return { { QStringLiteral("instance"), m_instance }, { QStringLiteral("pid"), QCoreApplication::applicationPid() },
        { QStringLiteral("initialized"), m_app->initialized() }, { QStringLiteral("route"), m_router->route() },
        { QStringLiteral("routeItemId"), m_router->args().value(QStringLiteral("itemId")).toString() },
        { QStringLiteral("canBack"), m_router->canPop() }, { QStringLiteral("busy"), m_app->property("busy").toBool() },
        { QStringLiteral("appError"), !m_app->property("errorText").toString().isEmpty() },
        { QStringLiteral("browseLoading"), m_app->browse()->loadingMore() },
        { QStringLiteral("homeLoading"), m_app->home()->loading() },
        { QStringLiteral("libraries"), int(m_app->libraries()->libraries().size()) },
        { QStringLiteral("libraryRetries"), m_app->libraryRetries() },
        { QStringLiteral("inFlightRequests"), m_sources->inFlightRequests() },
        { QStringLiteral("accounts"), QJsonArray::fromVariantList(m_sources->accountStatus()) },
        { QStringLiteral("visual"), QJsonObject::fromVariantMap(m_window->automationVisualState()) },
        { QStringLiteral("focus"), focusState() },
        { QStringLiteral("source"), QJsonObject::fromVariantMap(m_app->streamingQualitySource()) },
        { QStringLiteral("network"), QJsonObject::fromVariantMap(player->networkMetrics()) },
        { QStringLiteral("playback"),
            QJsonObject { { QStringLiteral("active"), player->sessionActive() },
                { QStringLiteral("loaded"), player->fileLoaded() }, { QStringLiteral("paused"), player->paused() },
                { QStringLiteral("muted"), player->muted() }, { QStringLiteral("ready"), player->playbackReady() },
                // The last session's title outlives it; like the system media
                // controls, name only what is playing.
                { QStringLiteral("title"), player->sessionActive() ? player->title() : QString() },
                { QStringLiteral("pauseCommand"), player->pauseCommandState() },
                { QStringLiteral("positionSampleAgeMs"), player->positionSampleAgeMs() },
                { QStringLiteral("mpvEventAgeMs"), player->mpvEventAgeMs() },
                { QStringLiteral("pauseRequestAgeMs"), player->pauseRequestAgeMs() },
                { QStringLiteral("mpvEndReason"), player->mpvEndReason() },
                { QStringLiteral("mpvEndError"), player->mpvEndError() },
                { QStringLiteral("position"), player->positionSeconds() },
                { QStringLiteral("sampledPosition"),
                    sampledPosition ? QJsonValue(*sampledPosition) : QJsonValue(QJsonValue::Null) },
                { QStringLiteral("duration"), player->durationSeconds() },
                { QStringLiteral("failed"), !player->errorText().isEmpty() },
                { QStringLiteral("embeddedVideo"), player->embeddedVideoOutput() },
                { QStringLiteral("buffering"), player->buffering() },
                { QStringLiteral("bufferingShown"), player->bufferingShown() } } },
        { QStringLiteral("window"),
            QJsonObject { { QStringLiteral("width"), m_window->width() },
                { QStringLiteral("height"), m_window->height() }, { QStringLiteral("exposed"), m_window->isExposed() },
                { QStringLiteral("devicePixelRatio"), m_window->devicePixelRatio() } } } };
}

QJsonObject LocalCommandServer::items(const QJsonObject& args) const
{
    const QString kind = args.value(QStringLiteral("kind")).toString(QStringLiteral("browse"));
    const int offset = args.value(QStringLiteral("offset")).toInt(0);
    const int limit = args.value(QStringLiteral("limit")).toInt(100);
    QJsonArray rows;
    int count = 0;
    if (kind == QStringLiteral("libraries")) {
        const auto& libraries = m_app->libraries()->libraries();
        count = int(libraries.size());
        for (int index = offset; index < count && index - offset < limit; ++index) {
            const auto& library = libraries[size_t(index)];
            rows.append(QJsonObject { { QStringLiteral("index"), index }, { QStringLiteral("id"), library.id },
                { QStringLiteral("title"), library.name }, { QStringLiteral("type"), library.collectionType },
                { QStringLiteral("placement"),
                    library.homeOnly ? QStringLiteral("home") : QStringLiteral("library") } });
        }
    } else {
        MovieGridModel *model = kind == QStringLiteral("resume") ? m_app->home()->resumeItems()
            : kind == QStringLiteral("next-up")                  ? m_app->home()->nextUpItems()
                                                                 : m_app->browse()->items();
        count = model->count();
        for (int index = offset; index < count && index - offset < limit; ++index)
            rows.append(itemJson(model->movieAt(index), index));
    }
    return { { QStringLiteral("kind"), kind }, { QStringLiteral("offset"), offset }, { QStringLiteral("count"), count },
        { QStringLiteral("items"), rows },
        { QStringLiteral("sortBy"), m_app->browse()->query().value(QStringLiteral("sortBy")).toString() },
        { QStringLiteral("sortOrder"), m_app->browse()->query().value(QStringLiteral("sortOrder")).toString() },
        { QStringLiteral("hasMore"), kind == QStringLiteral("browse") && m_app->browse()->hasMore() } };
}

void LocalCommandServer::screenshot(QIODevice *socket, const QString& id, const QString& path)
{
    if (!m_window->isExposed() || m_window->width() <= 0 || m_window->height() <= 0) {
        reject(socket, id, QStringLiteral("not_exposed"),
            QStringLiteral("Window must be exposed to capture a rendered frame"));
        return;
    }
    // Swap notification originates on the render thread. Readback and saving run on the GUI thread, after that frame.
    connect(
        m_window, &QQuickWindow::frameSwapped, socket,
        [this, socket, id, path] {
            if (socket->property("finished").toBool() || !socket->isOpen())
                return;
            const QImage image = m_window->grabWindow();
            if (image.isNull()) {
                reject(socket, id, QStringLiteral("capture_failed"),
                    QStringLiteral("Qt framebuffer readback returned no image"));
                return;
            }
            QSaveFile file(path);
            if (!file.open(QIODevice::WriteOnly)
                || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) || !image.save(&file, "PNG")
                || !file.commit()) {
                reject(socket, id, QStringLiteral("save_failed"),
                    QStringLiteral("Could not atomically save the PNG file"));
                return;
            }
            const bool videoIncluded = !m_app->player()->sessionActive()
                || m_app->player()->mediaKind() != QStringLiteral("video") || m_app->player()->embeddedVideoOutput();
            const QJsonObject result { { QStringLiteral("path"), path }, { QStringLiteral("width"), image.width() },
                { QStringLiteral("height"), image.height() }, { QStringLiteral("bytes"), QFileInfo(path).size() },
                { QStringLiteral("format"), QStringLiteral("PNG") }, { QStringLiteral("frameAwaited"), true },
                { QStringLiteral("videoIncluded"), videoIncluded },
                { QStringLiteral("capture"), QStringLiteral("QQuickWindow::grabWindow after frameSwapped") },
                { QStringLiteral("limitation"),
                    videoIncluded
                        ? QStringLiteral("Qt window framebuffer, including embedded scene-graph video; PNG is not a "
                                         "calibrated HDR capture")
                        : QStringLiteral("Video is on a separate native plane; this captures the Qt UI only") },
                { QStringLiteral("state"), state() } };
            finish(socket, id,
                { { QStringLiteral("id"), id }, { QStringLiteral("ok"), true }, { QStringLiteral("result"), result } });
        },
        Qt::ConnectionType(Qt::QueuedConnection | Qt::SingleShotConnection));
    // Request a scene-graph repaint, not just a platform-window update event.
    // QQuickWindow::update() schedules a frame even when the scene is unchanged.
    m_window->update();
}

QString LocalCommandServer::startCapture(const QJsonObject& args)
{
    const QString directory = args.value(QStringLiteral("dir")).toString();
    const int settleMs = args.value(QStringLiteral("settleMs")).toInt(1500);
    const int maxMs = args.value(QStringLiteral("maxMs")).toInt(10000);
    if (directory.isEmpty() || !QDir::isAbsolutePath(directory) || !QFileInfo(directory).isDir())
        return QStringLiteral("Capture needs an existing absolute directory");
    if (!QDir(directory).entryList({ QStringLiteral("frame-*.png") }, QDir::Files).isEmpty())
        return QStringLiteral("Capture directory already holds frames; use an empty one");
    if (settleMs < 100 || settleMs > 30000 || maxMs < 500 || maxMs > 120000)
        return QStringLiteral("settleMs must be 100..30000 and maxMs 500..120000");
    if (!m_window->isExposed())
        return QStringLiteral("Window must be exposed to capture rendered frames");
    if (m_capture.running)
        stopCapture(QStringLiteral("restarted"));
    m_capture.running = true;
    m_capture.directory = directory;
    m_capture.stopReason.clear();
    m_capture.rendered = 0;
    m_capture.saved = 0;
    m_capture.lastDigest.clear();
    m_capture.index = {};
    m_capture.clock.start();
    m_capture.settle.setInterval(settleMs);
    m_capture.deadline.setInterval(maxMs);
    // Queued: frameSwapped is emitted on the render thread, and the readback
    // must run on the GUI thread after that frame. The grab renders the same
    // scene again without swapping, so it cannot feed back into this signal.
    m_capture.frames
        = connect(m_window, &QQuickWindow::frameSwapped, this, [this] { captureFrame(); }, Qt::QueuedConnection);
    m_capture.settle.start();
    m_capture.deadline.start();
    // Record the state the change starts from.
    m_window->update();
    return {};
}

void LocalCommandServer::captureFrame()
{
    if (!m_capture.running)
        return;
    ++m_capture.rendered;
    const QImage image = m_window->grabWindow();
    if (image.isNull())
        return;
    const QByteArray digest = QCryptographicHash::hash(
        QByteArrayView(reinterpret_cast<const char *>(image.constBits()), image.sizeInBytes()),
        QCryptographicHash::Sha1);
    // Qt also swaps for changes too small to see, and the grab can repeat a
    // frame; only a visible change counts as activity.
    if (digest == m_capture.lastDigest)
        return;
    m_capture.lastDigest = digest;
    const QString name = QStringLiteral("frame-%1.png").arg(m_capture.saved, 4, 10, QLatin1Char('0'));
    if (!image.save(QDir(m_capture.directory).filePath(name), "PNG")) {
        stopCapture(QStringLiteral("save_failed"));
        return;
    }
    m_capture.index.append(QJsonObject { { QStringLiteral("frame"), m_capture.saved }, { QStringLiteral("file"), name },
        { QStringLiteral("ms"), double(m_capture.clock.nsecsElapsed()) / 1e6 },
        { QStringLiteral("route"), m_router->route() } });
    ++m_capture.saved;
    m_capture.settle.start();
}

void LocalCommandServer::stopCapture(const QString& reason)
{
    if (!m_capture.running)
        return;
    disconnect(m_capture.frames);
    m_capture.settle.stop();
    m_capture.deadline.stop();
    m_capture.running = false;
    m_capture.stopReason = reason;
    QSaveFile file(QDir(m_capture.directory).filePath(QStringLiteral("index.json")));
    if (file.open(QIODevice::WriteOnly)) {
        const QJsonObject index { { QStringLiteral("frames"), m_capture.index },
            { QStringLiteral("rendered"), m_capture.rendered }, { QStringLiteral("stopReason"), reason },
            { QStringLiteral("width"), m_window->width() }, { QStringLiteral("height"), m_window->height() } };
        file.write(QJsonDocument(index).toJson(QJsonDocument::Indented));
        file.commit();
    }
}

QJsonObject LocalCommandServer::captureStatus() const
{
    return { { QStringLiteral("running"), m_capture.running }, { QStringLiteral("dir"), m_capture.directory },
        { QStringLiteral("rendered"), m_capture.rendered }, { QStringLiteral("saved"), m_capture.saved },
        { QStringLiteral("stopReason"), m_capture.stopReason },
        { QStringLiteral("elapsedMs"), m_capture.clock.isValid() ? double(m_capture.clock.elapsed()) : 0.0 },
        { QStringLiteral("route"), m_router->route() } };
}

// Pointer input goes through the window like a platform event. A click's
// press and release are delivered back to back in this one call, so no timer
// (long-press, press-and-hold) can fire between them however slow the host.
void LocalCommandServer::deliverPointer(const QString& action, const QPointF& local)
{
    const QPointF global(m_window->mapToGlobal(local.toPoint()));
    QMouseEvent move(QEvent::MouseMove, local, global, Qt::NoButton, m_pointerButtons, Qt::NoModifier);
    move.setTimestamp(ulong(m_inputClock.elapsed()));
    QCoreApplication::sendEvent(m_window, &move);
    if (action == QStringLiteral("click") || action == QStringLiteral("right-click")
        || action == QStringLiteral("press")) {
        const auto button = action == QStringLiteral("right-click") ? Qt::RightButton : Qt::LeftButton;
        m_pointerButtons = button;
        QMouseEvent press(QEvent::MouseButtonPress, local, global, button, m_pointerButtons, Qt::NoModifier);
        press.setTimestamp(ulong(m_inputClock.elapsed()));
        QCoreApplication::sendEvent(m_window, &press);
    }
    if (action == QStringLiteral("click") || action == QStringLiteral("right-click")
        || action == QStringLiteral("release")) {
        const auto button = m_pointerButtons.testFlag(Qt::RightButton) ? Qt::RightButton : Qt::LeftButton;
        m_pointerButtons = Qt::NoButton;
        QMouseEvent release(QEvent::MouseButtonRelease, local, global, button, m_pointerButtons, Qt::NoModifier);
        release.setTimestamp(ulong(m_inputClock.elapsed()));
        QCoreApplication::sendEvent(m_window, &release);
    }
}

#ifdef Q_OS_IOS
void LocalCommandServer::IOSTyping::addTo(QJsonObject& result) const
{
    result.insert(QStringLiteral("keyboard"), keyboard);
    result.insert(QStringLiteral("keyboardAttachMs"), double(attachMs));
    result.insert(QStringLiteral("keyboardMs"), double(typeMs));
}

// The keyboard types into Qt's text responder only while UIKit has attached
// the keyboard to it, and UIKit attaches it only to the key window's first
// responder. An app nothing has touched can have no key window: Qt asks for
// one when it first shows the window, while the scene is still inactive, and
// a simulator launched for a test never becomes key on its own. Ask again the
// way Qt's window activation does, let Qt's responder take the keyboard, then
// type through it. The wait runs on a timer, so the GUI thread stays free.
void LocalCommandServer::typeOnIOS(
    QIODevice *socket, const QString& id, const QString& text, std::function<void(IOSTyping)> typed)
{
    constexpr qint64 AttachMs = 3000;
    constexpr qint64 RetryMs = 500;
    struct Attach {
        QElapsedTimer clock;
        qint64 askedAt = -RetryMs;
    };
    const auto attach = std::make_shared<Attach>();
    attach->clock.start();
    // Returns true once the request has its answer.
    const auto step = [this, socket, id, text, typed = std::move(typed), attach] {
        QObject *focus = editableFocus(m_window);
        if (!focus) {
            reject(socket, id, QStringLiteral("no_text_focus"), QStringLiteral("Focus an editable text field first"));
            return true;
        }
        const IOSKeyboardTarget target = iosKeyboardTarget(m_window);
        if (target == IOSKeyboardTarget::Ready) {
            // Return reaches the field as a key press, text as a commit.
            InputWitness witness(text == QStringLiteral("\n") ? QEvent::KeyPress : QEvent::InputMethod);
            const QPointer<QObject> field(focus);
            focus->installEventFilter(&witness);
            const qint64 attachMs = attach->clock.elapsed();
            const bool sent = typeThroughIOSKeyboard(m_window, text);
            const qint64 typeMs = attach->clock.elapsed() - attachMs;
            if (field)
                field->removeEventFilter(&witness);
            if (!sent || !witness.delivered) {
                reject(socket, id, QStringLiteral("text_not_delivered"),
                    QStringLiteral("UIKit's text responder did not deliver the input to the focused field"));
                return true;
            }
            typed({ true, attachMs, typeMs });
            return true;
        }
        const qint64 elapsed = attach->clock.elapsed();
        if (elapsed >= AttachMs) {
            if (target == IOSKeyboardTarget::WindowNotKey) {
                // UIKit keeps no keyboard session for a window that is not
                // key, so the plugin's outside-edit notice for a direct
                // delivery has no input delegate to reach: nothing waits on
                // the keyboard daemon.
                typed({ false, elapsed, 0 });
                return true;
            }
            reject(socket, id, QStringLiteral("no_text_responder"),
                QStringLiteral("The window is key, but no text responder for the focused field took UIKit's "
                               "keyboard within %1 ms")
                    .arg(AttachMs));
            return true;
        }
        if (elapsed - attach->askedAt >= RetryMs) {
            attach->askedAt = elapsed;
            // Qt's plugin attaches its text responder when a field gains
            // focus in the active window, and re-asserts it on an input
            // method update. Enablement alone reports no text change to UIKit.
            if (target == IOSKeyboardTarget::WindowNotKey)
                m_window->requestActivate();
            else
                QGuiApplication::inputMethod()->update(Qt::ImEnabled);
        }
        return false;
    };
    if (step())
        return;
    auto *poll = new QTimer(socket);
    poll->setInterval(20);
    connect(poll, &QTimer::timeout, poll, [poll, step] {
        if (step()) {
            poll->stop();
            poll->deleteLater();
        }
    });
    poll->start();
}
#endif

QJsonObject LocalCommandServer::idleState() const
{
    QJsonArray pending = SceneQuery::pendingWork(m_window);
    // A provider screen or a connection prompt waits for a person, not for
    // work. The operation that raised it stays busy until they answer, so it
    // is named as awaited input instead of holding idle open.
    const QJsonArray awaiting = SceneQuery::awaitedInput(m_window);
    if (m_app->property("busy").toBool() && awaiting.isEmpty())
        pending.append(QStringLiteral("app-busy"));
    if (m_app->browse()->loadingMore())
        pending.append(QStringLiteral("browse-loading"));
    if (m_pointerButtons != Qt::NoButton)
        pending.append(QStringLiteral("pointer-held"));
    return { { QStringLiteral("idle"), pending.isEmpty() }, { QStringLiteral("pending"), pending },
        { QStringLiteral("awaitingInput"), awaiting }, { QStringLiteral("route"), m_router->route() } };
}

void LocalCommandServer::dispatch(QIODevice *socket, const QJsonObject& request)
{
    const QString id = request.value(QStringLiteral("id")).toString();
    const QString command = request.value(QStringLiteral("command")).toString();
    const QJsonObject args = request.value(QStringLiteral("args")).toObject();
    const auto done = [this, socket, id](const QJsonObject& result) {
        finish(socket, id,
            { { QStringLiteral("id"), id }, { QStringLiteral("ok"), true }, { QStringLiteral("result"), result } });
    };
    const auto invalid = [this, socket, id](const QString& message) {
        reject(socket, id, QStringLiteral("invalid_argument"), message);
    };
    if (command == QStringLiteral("status") || command == QStringLiteral("state")) {
        done(state());
        return;
    }
    if (command == QStringLiteral("open-urls")) {
        // From a second launch, which may come while this one still starts.
        QList<QUrl> urls;
        const QJsonArray values = args.value(QStringLiteral("urls")).toArray();
        for (const QJsonValue& value : values) {
            const QUrl url = QUrl::fromEncoded(value.toString().toLatin1(), QUrl::StrictMode);
            if (!url.isValid() || url.scheme().isEmpty())
                break;
            urls.append(url);
        }
        // All of it or nothing: the launch that sent it says which.
        if (urls.isEmpty() || urls.size() != values.size() || !m_openRequests || !m_openRequests->add(urls)) {
            invalid(QStringLiteral("Supply up to %1 encoded URLs").arg(OpenRequests::MaxWaiting));
            return;
        }
        // The authenticated request is now in the batch. Its lifetime is
        // tied to the sender, shell intake and shutdown, not the command
        // timer: a timeout here would reject files we are about to open.
        socket->setProperty("waitingForOpen", true);
        // The launch the viewer clicked owns the right to raise a window.
        const QByteArray activationToken = args.value(QStringLiteral("activationToken")).toString().toUtf8();
        if (!activationToken.isEmpty())
            qputenv("XDG_ACTIVATION_TOKEN", activationToken);
        // A close during the collection interval drops the socket instead.
        // The sender can then open the files once the old window is gone.
        connect(
            m_openRequests, &OpenRequests::taken, socket, [done] { done({ { QStringLiteral("accepted"), true } }); },
            Qt::SingleShotConnection);
        m_window->bringToFront();
        return;
    }
    if (!m_app->initialized()) {
        reject(socket, id, QStringLiteral("not_ready"), QStringLiteral("Application initialization has not completed"));
        return;
    }
    if (command == QStringLiteral("items")) {
        const QString kind = args.value(QStringLiteral("kind")).toString(QStringLiteral("browse"));
        if (!QStringList { QStringLiteral("browse"), QStringLiteral("libraries"), QStringLiteral("resume"),
                QStringLiteral("next-up") }
                .contains(kind)
            || args.value(QStringLiteral("offset")).toInt(0) < 0 || args.value(QStringLiteral("limit")).toInt(100) < 1
            || args.value(QStringLiteral("limit")).toInt(100) > 500) {
            invalid(QStringLiteral("Kind must be browse/libraries/resume/next-up; offset >= 0, limit 1..500"));
            return;
        }
        done(items(args));
    } else if (command == QStringLiteral("search")) {
        const QString query = args.value(QStringLiteral("query")).toString().trimmed();
        const auto kind = args.value(QStringLiteral("kind"));
        const auto account = args.value(QStringLiteral("account"));
        const auto limitArg = args.value(QStringLiteral("limit"));
        const int limit = limitArg.isUndefined() ? 20 : limitArg.toInt(-1);
        if (query.isEmpty() || query.size() > 512 || limit < 1 || limit > 100
            || (!kind.isUndefined()
                && (!kind.isString() || kind.toString().trimmed().isEmpty() || kind.toString().size() > 64))
            || (!account.isUndefined() && (!account.isString() || account.toString().size() != 8))) {
            invalid(QStringLiteral(
                "Search requires a query (1..512 characters), optional kind and source ID, and limit 1..100"));
            return;
        }
        auto *operation = new QObject(socket);
        Async::runScoped(
            operation, m_sources->searchForControl(query, limit, kind.toString().trimmed(), account.toString()),
            [done, operation](const std::vector<MovieItem>& items) {
                QJsonArray rows;
                for (const auto& item : items)
                    rows.append(searchItemJson(item));
                done({ { QStringLiteral("items"), rows } });
                operation->deleteLater();
            },
            [this, socket, id, invalid, operation](const std::exception_ptr& error) {
                try {
                    std::rethrow_exception(error);
                } catch (const std::invalid_argument&) {
                    invalid(QStringLiteral("Select a signed-in source that supports search"));
                } catch (...) {
                    reject(
                        socket, id, QStringLiteral("provider_failed"), QStringLiteral("Search could not be completed"));
                }
                operation->deleteLater();
            },
            "local control search");
    } else if (command == QStringLiteral("catalog")) {
        const auto library = m_app->libraries()->libraryById(args.value(QStringLiteral("libraryId")).toString());
        const auto offsetValue = args.value(QStringLiteral("offset"));
        const auto limitValue = args.value(QStringLiteral("limit"));
        const double offset = offsetValue.isUndefined() ? 0 : offsetValue.toDouble(-1);
        const double limit = limitValue.isUndefined() ? 100 : limitValue.toDouble(-1);
        if (library.id.isEmpty() || offset < 0 || offset > INT_MAX || std::floor(offset) != offset || limit < 1
            || limit > 100 || std::floor(limit) != limit) {
            invalid(QStringLiteral("Use a current library ID, integer offset >= 0 and limit 1..100"));
            return;
        }
        auto *operation = new QObject(socket);
        Async::runScoped(
            operation,
            m_sources->fetchBrowsePage(BrowseDescriptor::library(library.id, library.collectionType, library.name),
                int(offset), int(limit),
                { { QStringLiteral("sortBy"), QStringLiteral("SortName") },
                    { QStringLiteral("sortOrder"), QStringLiteral("Ascending") } },
                std::nullopt),
            [done, operation, limit](const PagedMovieItems& page) {
                QJsonArray rows;
                for (size_t index = 0; index < page.items.size() && index < size_t(limit); ++index)
                    rows.append(itemJson(page.items[index], page.startIndex + int(index)));
                done({ { QStringLiteral("items"), rows }, { QStringLiteral("offset"), page.startIndex },
                    { QStringLiteral("total"), page.totalRecordCount }, { QStringLiteral("exhausted"), page.exhausted },
                    { QStringLiteral("seekable"), page.seekable } });
                operation->deleteLater();
            },
            [this, socket, id, operation](const std::exception_ptr&) {
                reject(socket, id, QStringLiteral("provider_failed"), QStringLiteral("Catalog page could not be read"));
                operation->deleteLater();
            },
            "local control catalog");
    } else if (command == QStringLiteral("speed-test")) {
        if (args.contains(QStringLiteral("refresh")) && !args.value(QStringLiteral("refresh")).isBool()) {
            invalid(QStringLiteral("refresh must be a boolean"));
            return;
        }
        if (args.value(QStringLiteral("refresh")).toBool())
            m_app->refreshConnectionSpeed();
        done(QJsonObject::fromVariantMap(m_sources->speedTestStatus()));
    } else if (command == QStringLiteral("downloads")) {
        const QString action = args.value(QStringLiteral("action")).toString(QStringLiteral("list"));
        if ((action == QStringLiteral("start") || action == QStringLiteral("retry")) && !m_downloads->enabled()) {
            invalid(QStringLiteral("Offline downloads are disabled in Settings → Downloads"));
            return;
        }
        if (action == QStringLiteral("list")) {
            QJsonArray jobs;
            for (const QVariant& value : m_downloads->jobs()) {
                const QVariantMap row = value.toMap();
                QJsonObject job;
                for (const auto& key : { "id", "itemId", "title", "state", "received", "total", "quality" })
                    job.insert(QLatin1String(key), QJsonValue::fromVariant(row.value(QLatin1String(key))));
                job.insert(QStringLiteral("failed"),
                    row.value(QStringLiteral("state")).toString() == QStringLiteral("failed"));
                jobs.append(job);
            }
            done({ { QStringLiteral("jobs"), jobs } });
        } else if (action == QStringLiteral("options") || action == QStringLiteral("start")) {
            const QString itemId = args.value(QStringLiteral("itemId")).toString();
            const QVariantList options = m_sources->downloadOptions(itemId);
            if (options.isEmpty()) {
                invalid(QStringLiteral("Select an item from a download-capable account"));
                return;
            }
            if (action == QStringLiteral("options")) {
                QJsonArray rows;
                for (qsizetype index = 0; index < options.size(); ++index) {
                    QJsonObject row = QJsonObject::fromVariantMap(options.at(index).toMap());
                    row.insert(QStringLiteral("index"), int(index));
                    rows.append(row);
                }
                done({ { QStringLiteral("options"), rows } });
            } else {
                const int index = args.value(QStringLiteral("index")).toInt(-1);
                if (index < 0 || index >= options.size()) {
                    invalid(QStringLiteral("Select an index from downloads options"));
                    return;
                }
                m_downloads->start(itemId, options.at(index).toMap());
                done({ { QStringLiteral("accepted"), true },
                    { QStringLiteral("completion"),
                        QStringLiteral("Poll downloads list; provider choice may be required") } });
            }
        } else if (action == QStringLiteral("cancel") || action == QStringLiteral("retry")
            || action == QStringLiteral("remove") || action == QStringLiteral("play")) {
            const QString jobId = args.value(QStringLiteral("jobId")).toString();
            bool found = false;
            for (const QVariant& value : m_downloads->jobs()) {
                if (value.toMap().value(QStringLiteral("id")).toString() == jobId) {
                    if (value.toMap().value(QStringLiteral("elsewhere")).toBool()) {
                        invalid(QStringLiteral("This download is in the other Spool window"));
                        return;
                    }
                    found = true;
                    break;
                }
            }
            if (!found) {
                invalid(QStringLiteral("Select a job ID from downloads list"));
                return;
            }
            if (action == QStringLiteral("play")) {
                const QString itemId = m_downloads->offlineItemId(jobId);
                if (itemId.isEmpty()) {
                    invalid(QStringLiteral("Download is not available for offline playback"));
                    return;
                }
                m_app->playLocalItemId(itemId);
            } else if (action == QStringLiteral("cancel")) {
                m_downloads->cancel(jobId);
            } else if (action == QStringLiteral("retry")) {
                m_downloads->retry(jobId);
            } else {
                m_downloads->remove(jobId);
            }
            done({ { QStringLiteral("accepted"), true } });
        } else {
            invalid(QStringLiteral("Unknown downloads action"));
        }
    } else if (command == QStringLiteral("qualities")) {
        const QVariantList inventory = m_app->streamingQualityOptions();
        QJsonArray options;
        for (qsizetype index = 0; index < inventory.size(); ++index) {
            QJsonObject option = QJsonObject::fromVariantMap(inventory.at(index).toMap());
            option.insert(QStringLiteral("index"), int(index));
            options.append(option);
        }
        done({ { QStringLiteral("options"), options },
            { QStringLiteral("source"), QJsonObject::fromVariantMap(m_app->streamingQualitySource()) },
            { QStringLiteral("policy"), m_app->connectionSpeedDescription() }, { QStringLiteral("state"), state() } });
    } else if (command == QStringLiteral("quality")) {
        const int index = args.value(QStringLiteral("index")).toInt(-1);
        const QVariantList options = m_app->streamingQualityOptions();
        if (!m_app->player()->sessionActive() || index < 0 || index >= options.size()) {
            invalid(QStringLiteral("Select an index from qualities while playback is active"));
            return;
        }
        const QVariantMap row = options.at(index).toMap();
        m_app->selectStreamingQuality(
            row.value(QStringLiteral("bitrate")).toLongLong(), row.value(QStringLiteral("height")).toInt());
        done({ { QStringLiteral("accepted"), true }, { QStringLiteral("option"), QJsonObject::fromVariantMap(row) },
            { QStringLiteral("completion"),
                QStringLiteral("Stream renegotiation is asynchronous; poll status and qualities") } });
    } else if (command == QStringLiteral("screenshot")) {
        const QString path = args.value(QStringLiteral("path")).toString();
        if (!QDir::isAbsolutePath(path) || path.size() > 4096) {
            invalid(QStringLiteral("Screenshot requires an absolute output path"));
            return;
        }
        screenshot(socket, id, path);
    } else if (command == QStringLiteral("text")) {
        const QJsonValue value = args.value(QStringLiteral("text"));
        if (!value.isString() || value.toString().size() > 4096) {
            invalid(QStringLiteral("Text must be a string of at most 4096 characters"));
            return;
        }
        QObject *focus = editableFocus(m_window);
        if (!focus) {
            reject(socket, id, QStringLiteral("no_text_focus"), QStringLiteral("Focus an editable text field first"));
            return;
        }
#ifdef Q_OS_IOS
        // A commit sent straight to the field is an outside edit to Qt's
        // plugin, which tells UIKit, and UIKit then waits on the main thread
        // for its keyboard queue: it held a loaded simulator past the client
        // deadline. The keyboard's own text comes through Qt's text responder,
        // which UIKit is not told about. Type there, as the keyboard does.
        typeOnIOS(socket, id, value.toString(), [this, done, text = value.toString()](IOSTyping typing) {
            QJsonObject result;
            result.insert(QStringLiteral("accepted"), typing.keyboard || commitText(editableFocus(m_window), text));
            typing.addTo(result);
            done(result);
        });
#else
        done({ { QStringLiteral("accepted"), commitText(focus, value.toString()) } });
#endif
    } else if (command == QStringLiteral("preview")) {
        const double seconds = args.value(QStringLiteral("seconds")).toDouble(-1);
        const double duration = m_app->player()->durationSeconds();
        if (!m_app->player()->sessionActive() || !m_app->player()->trickplayAvailable() || !std::isfinite(seconds)
            || seconds < 0 || duration <= 0 || seconds > duration) {
            invalid(QStringLiteral("Preview requires available trickplay and seconds within the active timeline"));
            return;
        }
        const QVariantMap bar = m_window->automationVisualState().value(QStringLiteral("seekBar")).toMap();
        if (bar.isEmpty() || bar.value(QStringLiteral("width")).toDouble() <= 0) {
            reject(socket, id, QStringLiteral("controls_hidden"),
                QStringLiteral("Raise playback controls with key up, then retry preview"));
            return;
        }
        const QPointF local(bar.value(QStringLiteral("x")).toDouble()
                + qBound(0.001, seconds / duration, 0.999) * bar.value(QStringLiteral("width")).toDouble(),
            bar.value(QStringLiteral("y")).toDouble() + bar.value(QStringLiteral("height")).toDouble() / 2.0);
        const QPointF global(m_window->mapToGlobal(local.toPoint()));
        QMouseEvent move(QEvent::MouseMove, local, global, Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(m_window, &move);
        done({ { QStringLiteral("accepted"), true }, { QStringLiteral("seconds"), seconds },
            { QStringLiteral("completion"),
                QStringLiteral(
                    "Actual timeline hover dispatched; poll state.visual.previewTexture.ready before screenshot") },
            { QStringLiteral("state"), state() } });
    } else if (command == QStringLiteral("pointer")) {
        const QString action = args.value(QStringLiteral("action")).toString();
        const double x = args.value(QStringLiteral("x")).toDouble(-1);
        const double y = args.value(QStringLiteral("y")).toDouble(-1);
        if (!QStringList { QStringLiteral("move"), QStringLiteral("click"), QStringLiteral("press"),
                QStringLiteral("release"), QStringLiteral("right-click") }
                .contains(action)
            || !std::isfinite(x) || !std::isfinite(y) || x < 0 || y < 0 || x >= m_window->width()
            || y >= m_window->height()) {
            invalid(QStringLiteral("Pointer action must be move/click/press/release/right-click within the window"));
            return;
        }
        if (action != QStringLiteral("release") && action != QStringLiteral("move")
            && m_pointerButtons != Qt::NoButton) {
            invalid(QStringLiteral("Release the held pointer button before another press"));
            return;
        }
        deliverPointer(action, QPointF(x, y));
        done(state());
    } else if (command == QStringLiteral("settings-list")) {
        QJsonArray rows;
        for (const auto& entry : settingSchemaModel()) {
            const QVariantMap row = entry.toMap();
            const QString key = row.value(QStringLiteral("key")).toString();
            const auto& spec = *findSettingSpec(key);
            if (!visibleSetting(spec))
                continue;
            const bool transport = spec.target == SettingTarget::ThreadedStreaming
                || spec.target == SettingTarget::LogStreamingPerformance;
            const bool supported = settingSupportedOnPlatform(spec);
            QJsonObject info { { QStringLiteral("key"), key },
                { QStringLiteral("type"), QJsonValue::fromVariant(row.value(QStringLiteral("type"))) },
                { QStringLiteral("value"), QJsonValue::fromVariant(m_app->settings()->value(key)) },
                { QStringLiteral("default"), QJsonValue::fromVariant(settingDefaultValue(spec)) },
                { QStringLiteral("description"), QString::fromUtf8(*spec.description ? spec.description : spec.title) },
                { QStringLiteral("category"),
                    transport ? QStringLiteral("diagnostics") : QString::fromLatin1(spec.categoryId) },
                { QStringLiteral("supported"), supported }, { QStringLiteral("writable"), writableSetting(spec) } };
            if (spec.type == SettingType::Toggle)
                info.insert(QStringLiteral("allowedValues"), QJsonArray { false, true });
            if (spec.choiceCount)
                info.insert(QStringLiteral("allowedValues"),
                    QJsonValue::fromVariant(row.value(QStringLiteral("choiceValues"))));
            if (spec.type == SettingType::Slider) {
                info.insert(QStringLiteral("minimum"), spec.minimum);
                info.insert(QStringLiteral("maximum"), spec.maximum);
                info.insert(QStringLiteral("step"), spec.step);
                if (spec.normalizer == SettingNormalizer::PowerOfTwoRange) {
                    QJsonArray values;
                    for (int power = spec.minimum; power <= spec.maximum; power *= 2)
                        values.append(power);
                    info.insert(QStringLiteral("allowedValues"), values);
                }
            }
            rows.append(info);
        }
        done({ { QStringLiteral("settings"), rows } });
    } else if (command == QStringLiteral("settings-get") || command == QStringLiteral("settings-set")) {
        const QString key = args.value(QStringLiteral("key")).toString();
        const bool reading = command == QStringLiteral("settings-get");
        if (key == SyncEnabledKey || key == SyncStatusKey) {
            auto *sync = m_app->settingsSync();
            if (!sync) {
                reject(socket, id, QStringLiteral("unavailable"), QStringLiteral("Settings sync is unavailable"));
                return;
            }
            if (reading) {
                const QJsonValue value
                    = key == SyncEnabledKey ? QJsonValue(sync->enabled()) : QJsonValue(sync->status());
                done({ { QStringLiteral("values"), QJsonObject { { key, value } } } });
                return;
            }
            const QJsonValue value = args.value(QStringLiteral("value"));
            if (key != SyncEnabledKey || !value.isBool()) {
                invalid(QStringLiteral("Settings sync accepts a boolean value for settingsSync/enabled"));
                return;
            }
            sync->setEnabled(value.toBool());
            done({ { QStringLiteral("key"), key }, { QStringLiteral("value"), sync->enabled() } });
            return;
        }
        auto *settings = m_app->settings();
        const SettingSpec *spec = findSettingSpec(key);
        if ((!key.isEmpty() && (!spec || !visibleSetting(*spec)))
            || (args.contains(QStringLiteral("key")) && key.isEmpty())) {
            invalid(QStringLiteral("Unknown setting"));
            return;
        }
        if (reading) {
            QJsonObject values;
            if (spec) {
                values.insert(key, QJsonValue::fromVariant(settings->value(key)));
            } else {
                for (const auto& row : settingSpecs()) {
                    if (row.persisted && visibleSetting(row)) {
                        const QString rowKey = QString::fromLatin1(row.key);
                        values.insert(rowKey, QJsonValue::fromVariant(settings->value(rowKey)));
                    }
                }
            }
            done({ { QStringLiteral("values"), values } });
            return;
        }
        const QVariant value = args.value(QStringLiteral("value")).toVariant();
        if (!spec || !writableSetting(*spec) || !settingAcceptsValue(*spec, value)) {
            invalid(QStringLiteral("Value rejected by the application's settings schema"));
            return;
        }
        if (m_settingPending) {
            reject(socket, id, QStringLiteral("busy"), QStringLiteral("A local setting write is still pending"));
            return;
        }
        const QVariantMap values
            = spec->persisted ? QVariantMap { { key, value } } : subtitleAppearancePresetValues(value.toString());
        m_settingPending = true;
        QObject *operation = new QObject(socket);
        connect(operation, &QObject::destroyed, this, [this] { m_settingPending = false; });
        Async::runScoped(
            operation, settings->applyValues(values, ChangeOrigin::User),
            [this, done, operation, key] {
                done({ { QStringLiteral("key"), key },
                    { QStringLiteral("value"), QJsonValue::fromVariant(m_app->settings()->value(key)) } });
                operation->deleteLater();
            },
            [this, socket, id, operation](const std::exception_ptr&) {
                reject(socket, id, QStringLiteral("settings_failed"),
                    QStringLiteral("Application could not commit the setting"));
                operation->deleteLater();
            },
            "local control setting");
    } else if (command == QStringLiteral("capture-start")) {
        const QString error = startCapture(args);
        if (!error.isEmpty()) {
            invalid(error);
            return;
        }
        done(captureStatus());
    } else if (command == QStringLiteral("capture-status")) {
        done(captureStatus());
    } else if (command == QStringLiteral("capture-stop")) {
        stopCapture(QStringLiteral("stopped"));
        done(captureStatus());
    } else if (command == QStringLiteral("idle")) {
        done(idleState());
    } else if (command == QStringLiteral("find") || command == QStringLiteral("activate")) {
        const auto selector = SceneQuery::Selector::fromJson(args);
        const QString button = args.value(QStringLiteral("button")).toString(QStringLiteral("left"));
        if (selector.empty() || (button != QStringLiteral("left") && button != QStringLiteral("right"))) {
            invalid(QStringLiteral("Select by objectName, itemId or label (optionally within an objectName); "
                                   "button is left or right"));
            return;
        }
        const auto matches = SceneQuery::find(m_window, selector);
        QJsonArray described;
        QList<SceneQuery::Match> inView;
        for (const auto& match : matches) {
            described.append(SceneQuery::describe(match));
            if (match.inView())
                inView.append(match);
        }
        if (command == QStringLiteral("find")) {
            done({ { QStringLiteral("count"), matches.size() }, { QStringLiteral("inView"), inView.size() },
                { QStringLiteral("matches"), described }, { QStringLiteral("idle"), idleState() } });
            return;
        }
        if (inView.size() != 1) {
            reject(socket, id, inView.isEmpty() ? QStringLiteral("not_found") : QStringLiteral("ambiguous"),
                QStringLiteral("Activation needs exactly one shown, unclipped match; %1 in view of %2")
                    .arg(inView.size())
                    .arg(matches.size()));
            return;
        }
        if (!inView.first().item->isEnabled()) {
            reject(socket, id, QStringLiteral("disabled"), QStringLiteral("The selected control is disabled"));
            return;
        }
        if (m_pointerButtons != Qt::NoButton) {
            invalid(QStringLiteral("Release the held pointer button before another press"));
            return;
        }
        // Dialogs are modal: a scrim takes every click meant for the page
        // beneath. Say so rather than report a click that reached nothing.
        const QPointF point = inView.first().visible.center();
        if (const QQuickItem *cover = SceneQuery::cover(m_window, inView.first().item, point,
                button == QStringLiteral("right") ? Qt::RightButton : Qt::LeftButton)) {
            reject(socket, id, QStringLiteral("blocked"),
                QStringLiteral("The selected control is covered by %1, which would take the click")
                    .arg(SceneQuery::coverName(cover)));
            return;
        }
        QJsonObject target = SceneQuery::describe(inView.first());
        deliverPointer(
            button == QStringLiteral("right") ? QStringLiteral("right-click") : QStringLiteral("click"), point);
        done({ { QStringLiteral("activated"), target }, { QStringLiteral("state"), state() } });
    } else if (command == QStringLiteral("open")) {
        // Opens an item through the shell, with the same route, model and
        // snapshot a person's selection would use.
        const QString source = args.value(QStringLiteral("source")).toString();
        const int index = args.value(QStringLiteral("index")).toInt(-1);
        QObject *shell = m_window->rootObject()
            ? m_window->rootObject()->findChild<QObject *>(QStringLiteral("appShell"))
            : nullptr;
        QVariant opened;
        if (!shell
            || !QMetaObject::invokeMethod(shell, "automationOpen", Q_RETURN_ARG(QVariant, opened),
                Q_ARG(QVariant, source), Q_ARG(QVariant, index))
            || !opened.toBool()) {
            invalid(QStringLiteral("Source must be browse, resume, next-up, context or similar, with an index "
                                   "present in that row"));
            return;
        }
        done(state());
    } else if (command == QStringLiteral("item-state")) {
        const QString itemId = args.value(QStringLiteral("id")).toString();
        const QString field = args.value(QStringLiteral("field")).toString();
        if (m_sources->accountOf(itemId).isEmpty() || SourceHub::rawId(itemId).isEmpty()) {
            invalid(QStringLiteral("item-state requires an account-qualified item ID"));
            return;
        }
        if (!field.isEmpty()
            && !QStringList { QStringLiteral("played"), QStringLiteral("favorite"), QStringLiteral("position") }
                .contains(field)) {
            invalid(QStringLiteral("Field must be played, favorite or position"));
            return;
        }
        if (field == QStringLiteral("position")) {
            const double ticks = args.value(QStringLiteral("value")).toDouble(-1) * 10'000'000.0;
            if (!(ticks >= 0 && ticks < 0x1p63)) {
                invalid(QStringLiteral("Position must be a nonnegative number of seconds within the supported range"));
                return;
            }
        }
        QObject *operation = new QObject(socket);
        Async::runScoped(
            operation, itemStateTask(m_sources, itemId, field, args.value(QStringLiteral("value"))),
            [done, operation, itemId](const MovieItem& item) {
                done({ { QStringLiteral("id"), itemId }, { QStringLiteral("title"), item.title },
                    { QStringLiteral("type"), item.itemType }, { QStringLiteral("played"), item.played },
                    { QStringLiteral("favorite"), item.favorite },
                    { QStringLiteral("positionSeconds"), double(item.resumeTicks) / 1e7 } });
                operation->deleteLater();
            },
            [this, socket, id, operation](const std::exception_ptr&) {
                reject(socket, id, QStringLiteral("provider_failed"),
                    QStringLiteral("The provider rejected the item state request"));
                operation->deleteLater();
            },
            "local control item state");
    } else if (command == QStringLiteral("library")) {
        if (!m_app->openLibraryById(args.value(QStringLiteral("id")).toString())) {
            invalid(QStringLiteral("Library ID is not in the current qualified library inventory"));
            return;
        }
        m_router->push(QStringLiteral("libraryGrid"),
            { { QStringLiteral("libraryId"), args.value(QStringLiteral("id")).toString() } });
        done(state());
    } else if (command == QStringLiteral("browse-sort")) {
        const QString sortBy = args.value(QStringLiteral("sortBy")).toString();
        const QString sortOrder = args.value(QStringLiteral("sortOrder")).toString();
        if (m_app->browse()->libraryId().isEmpty()
            || !QRegularExpression(QStringLiteral("^[A-Za-z][A-Za-z0-9]{0,63}$")).match(sortBy).hasMatch()
            || (sortOrder != QStringLiteral("Ascending") && sortOrder != QStringLiteral("Descending"))) {
            invalid(QStringLiteral("Open a library and supply a sort key with Ascending or Descending"));
            return;
        }
        m_app->browse()->setSort(sortBy, sortOrder);
        done(state());
    } else if (command == QStringLiteral("load-more")) {
        m_app->browse()->prefetchNextPage();
        done(state());
    } else if (command == QStringLiteral("navigate") || command == QStringLiteral("home")) {
        const QString route = command == QStringLiteral("home") ? QStringLiteral("home")
                                                                : args.value(QStringLiteral("route")).toString();
        if (!QStringList { QStringLiteral("home"), QStringLiteral("search"), QStringLiteral("settings"),
                QStringLiteral("settingsSync"), QStringLiteral("providerDetails"), QStringLiteral("subtitleSettings") }
                .contains(route)) {
            invalid(QStringLiteral(
                "Navigation supports home, search, settings, settingsSync, providerDetails or subtitleSettings"));
            return;
        }
        if (route == QStringLiteral("providerDetails")) {
            const QString moduleId = args.value(QStringLiteral("moduleId")).toString();
            if (moduleId.isEmpty()) {
                invalid(QStringLiteral("Provider details requires an opaque module ID"));
                return;
            }
            m_app->handleLocalControl({ { QStringLiteral("command"), QStringLiteral("stop") } });
            m_router->push(route, { { QStringLiteral("moduleId"), moduleId } });
        } else if (route == QStringLiteral("subtitleSettings")) {
            const QString rowKey = args.value(QStringLiteral("rowKey")).toString();
            const SettingSpec *spec = rowKey.isEmpty() ? nullptr : findSettingSpec(rowKey);
            if (!rowKey.isEmpty() && (!spec || !rowKey.startsWith(QStringLiteral("subtitles/")))) {
                invalid(QStringLiteral("Subtitle settings requires a stable subtitle setting key"));
                return;
            }
            m_app->handleLocalControl({ { QStringLiteral("command"), QStringLiteral("stop") } });
            m_router->push(route, { { QStringLiteral("rowKey"), rowKey } });
        } else if (route == QStringLiteral("settings")
            && (args.contains(QStringLiteral("rowKey")) || args.contains(QStringLiteral("categoryId")))) {
            const QString rowKey = args.value(QStringLiteral("rowKey")).toString();
            const QString categoryId = args.value(QStringLiteral("categoryId")).toString();
            const bool known = rowKey.isEmpty()
                ? std::ranges::any_of(settingSpecs(),
                      [&](const SettingSpec& spec) { return categoryId == QLatin1String(spec.categoryId); })
                : findSettingSpec(rowKey) != nullptr;
            if (!known) {
                invalid(QStringLiteral("Settings requires a stable setting key or group"));
                return;
            }
            // A film playing small goes on beside the page.
            if (!m_app->property("playerMinimized").toBool())
                m_app->handleLocalControl({ { QStringLiteral("command"), QStringLiteral("stop") } });
            m_router->push(route,
                rowKey.isEmpty() ? QVariantMap { { QStringLiteral("categoryId"), categoryId } }
                                 : QVariantMap { { QStringLiteral("rowKey"), rowKey } });
        } else if (route == QStringLiteral("settingsSync")) {
            m_app->handleLocalControl({ { QStringLiteral("command"), QStringLiteral("stop") } });
            m_router->push(route);
        } else {
            m_app->handleLocalControl(
                { { QStringLiteral("command"), QStringLiteral("navigate") }, { QStringLiteral("to"), route } });
        }
        done(state());
    } else if (command == QStringLiteral("back") || command == QStringLiteral("key")) {
        QString name = command == QStringLiteral("back") ? QStringLiteral("back")
                                                         : args.value(QStringLiteral("name")).toString().toLower();
        if (name == QStringLiteral("ok"))
            name = QStringLiteral("select");
        if (!QStringList { QStringLiteral("up"), QStringLiteral("down"), QStringLiteral("left"),
                QStringLiteral("right"), QStringLiteral("select"), QStringLiteral("back"), QStringLiteral("space"),
                QStringLiteral("home"), QStringLiteral("end"), QStringLiteral("pageup"), QStringLiteral("pagedown") }
                .contains(name)) {
            invalid(QStringLiteral("Unsupported navigation key"));
            return;
        }
        m_window->bringToFront();
        // The actual app window is the target even if the WM denies activation to a background CLI.
        const QHash<QString, int> keys { { QStringLiteral("up"), Qt::Key_Up }, { QStringLiteral("down"), Qt::Key_Down },
            { QStringLiteral("left"), Qt::Key_Left }, { QStringLiteral("right"), Qt::Key_Right },
            { QStringLiteral("select"), Qt::Key_Return }, { QStringLiteral("back"), Qt::Key_Back },
            { QStringLiteral("space"), Qt::Key_Space }, { QStringLiteral("home"), Qt::Key_Home },
            { QStringLiteral("end"), Qt::Key_End }, { QStringLiteral("pageup"), Qt::Key_PageUp },
            { QStringLiteral("pagedown"), Qt::Key_PageDown } };
        const auto sendKey = [this, key = keys.value(name)] {
            QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
            QKeyEvent release(QEvent::KeyRelease, key, Qt::NoModifier);
            QCoreApplication::sendEvent(m_window, &press);
            QCoreApplication::sendEvent(m_window, &release);
        };
#ifdef Q_OS_IOS
        // Return in a field being edited comes from UIKit's keyboard, which
        // types it as a newline through Qt's text responder. A key event sent
        // straight to the window makes the field's Return commit report an
        // outside edit, with the same wait as text above.
        if (name == QStringLiteral("select") && editableFocus(m_window)) {
            typeOnIOS(socket, id, QStringLiteral("\n"), [this, done, sendKey](IOSTyping typing) {
                if (!typing.keyboard)
                    sendKey();
                QJsonObject result = state();
                typing.addTo(result);
                done(result);
            });
            return;
        }
#endif
        sendKey();
        done(state());
    } else if (command == QStringLiteral("play")) {
        QString itemId = args.value(QStringLiteral("id")).toString();
        const auto fromStart = args.value(QStringLiteral("fromStart"));
        const auto muted = args.value(QStringLiteral("muted"));
        if (itemId.trimmed().isEmpty() || (!fromStart.isUndefined() && !fromStart.isBool())
            || (!muted.isUndefined() && !muted.isBool())) {
            invalid(QStringLiteral("Play requires an item ID and optional boolean flags"));
            return;
        }
        if (m_sources->accountOf(itemId).isEmpty()) {
            static const QRegularExpression scopedPrefix(QStringLiteral("^[0-9a-fA-F]{8}:"));
            if (scopedPrefix.match(itemId).hasMatch()) {
                invalid(QStringLiteral("The qualified ID's source is unavailable"));
                return;
            }
            const auto ids = m_sources->signedInSourceIds();
            if (ids.size() != 1) {
                invalid(ids.isEmpty() ? QStringLiteral("A bare item ID requires one signed-in account")
                                      : QStringLiteral("Qualify the item ID with one of these source IDs: %1")
                                            .arg(ids.join(QStringLiteral(", "))));
                return;
            }
            itemId.prepend(ids.first() + QLatin1Char(':'));
        }
        if (!m_app->handleLocalControl({ { QStringLiteral("command"), command }, { QStringLiteral("itemId"), itemId },
                { QStringLiteral("fromStart"), fromStart.toBool() }, { QStringLiteral("muted"), muted.toBool() } })) {
            invalid(
                QStringLiteral("Select an account-qualified item ID and leave Watch together before using --muted"));
            return;
        }
        done({ { QStringLiteral("accepted"), true }, { QStringLiteral("id"), itemId },
            { QStringLiteral("completion"), QStringLiteral("Playback starts asynchronously; poll status") } });
    } else if (command == QStringLiteral("play-url") || command == QStringLiteral("play-file")) {
        const bool file = command == QStringLiteral("play-file");
        const QString input = args.value(file ? QStringLiteral("path") : QStringLiteral("url")).toString();
        const auto muted = args.value(QStringLiteral("muted"));
        const auto start = args.value(QStringLiteral("seconds"));
        const double seconds = start.isUndefined() ? 0 : start.toDouble(-1);
        const QUrl url = file ? QUrl::fromLocalFile(input) : QUrl(input, QUrl::StrictMode);
        const QString scheme = url.scheme();
        if (input.isEmpty() || (file && (!QDir::isAbsolutePath(input) || !start.isUndefined()))
            || (scheme != QLatin1String("http") && scheme != QLatin1String("https") && scheme != QLatin1String("file"))
            || (url.isLocalFile() && !QDir::isAbsolutePath(url.toLocalFile())) || !std::isfinite(seconds) || seconds < 0
            || seconds >= double(LLONG_MAX) / 10'000'000.0 || (!muted.isUndefined() && !muted.isBool())) {
            invalid(QStringLiteral("Use an HTTP(S) URL or absolute file path and a nonnegative start time"));
            return;
        }
        if (!m_app->playExternalFiles({ url }, false, qint64(seconds * 10'000'000.0), muted.toBool())) {
            reject(socket, id, QStringLiteral("playback_unavailable"),
                QStringLiteral("The address could not be opened for local playback"));
            return;
        }
        done({ { QStringLiteral("accepted"), true } });
    } else if (command == QStringLiteral("mute")) {
        const auto muted = args.value(QStringLiteral("muted"));
        if (!muted.isBool()) {
            invalid(QStringLiteral("Muted must be a boolean"));
            return;
        }
        if (!m_app->player()->sessionActive()) {
            reject(socket, id, QStringLiteral("no_playback"), QStringLiteral("No active local playback session"));
            return;
        }
        m_app->player()->setMuted(muted.toBool());
        done(state());
    } else if (command == QStringLiteral("pause") || command == QStringLiteral("resume")
        || command == QStringLiteral("stop") || command == QStringLiteral("seek")
        || command == QStringLiteral("click")) {
        // Stop also retires asynchronous item lookup/negotiation. Requiring an
        // adopted player here could let a timed-out control request start later.
        if (command != QStringLiteral("stop") && !m_app->player()->sessionActive()) {
            reject(socket, id, QStringLiteral("no_playback"), QStringLiteral("No active local playback session"));
            return;
        }
        QVariantMap control { { QStringLiteral("command"),
            command == QStringLiteral("resume") ? QStringLiteral("unpause") : command } };
        if (command == QStringLiteral("seek") || command == QStringLiteral("click")) {
            const double seconds = args.value(QStringLiteral("seconds")).toDouble(-1);
            const double ticks = seconds * 10'000'000.0;
            if (!(ticks >= 0 && ticks < 0x1p63) || seconds > m_app->player()->durationSeconds()) {
                invalid(QStringLiteral("Seek seconds must be within the active timeline"));
                return;
            }
            control.insert(QStringLiteral("positionTicks"), qint64(ticks));
        }
        m_app->handleLocalControl(control);
        done(state());
    } else {
        reject(
            socket, id, QStringLiteral("unknown_command"), QStringLiteral("Unknown local command; see spoolet help"));
    }
}
}
