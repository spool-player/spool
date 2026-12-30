// What was watched while its server could not be told, against a scripted
// provider and a server that can be away, is slow to clock or refuses.
#include "app/PlayOutbox.h"
#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "../providers/ProviderFixture.h"
#include "AppTest.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "app/DownloadManager.h"
#include "app/UserItemStateController.h"
#include "cache/DatabaseManager.h"
#include "models/MovieGridModel.h"
#include "platform/CredentialStore.h"
#include "platform/NativeAppWindow.h"
#include "player/PlaybackReporter.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"

#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrlQuery>

#include <functional>
#include <iostream>
#include <optional>
#include <random>

using namespace Spool;

namespace Spool {
struct PlayOutboxTestAccess {
    static constexpr double kSecond = 1e7;
    static void clock(PlayOutbox& box, qint64& ms)
    {
        box.m_now = [&ms] { return ms; };
    }
    static void wallClock(PlayOutbox& box, qint64 ms)
    {
        box.m_wallNow = [ms] { return ms; };
    }
    static bool sending(const PlayOutbox& box)
    {
        return box.m_sending;
    }
    static bool empty(const PlayOutbox& box)
    {
        return box.m_entries.empty() && box.m_saved.empty();
    }
    static bool paused(const PlaybackReporter& reporter)
    {
        return reporter.m_report && reporter.m_report->pausedAtMs;
    }
    // As after a long pause.
    static void oldCheck(PlaybackReporter& reporter)
    {
        reporter.m_report->checked.invalidate();
        reporter.m_report->elsewhere.reset();
    }
    // A heartbeat has not come for so long that it says nothing about now.
    static void forgetCheck(PlaybackReporter& reporter)
    {
        if (reporter.m_report)
            reporter.m_report->checked.invalidate();
    }
    // The answer has taken too long.
    static void giveUpLook(PlaybackReporter& reporter)
    {
        reporter.findNothing();
    }
    static bool recentlyChecked(const PlaybackReporter& reporter)
    {
        return reporter.m_report && reporter.m_report->recentlyChecked();
    }
    static QTimer& lookTimer(PlaybackReporter& reporter)
    {
        return reporter.m_lookTimer;
    }
    static QTimer& placeTimer(PlayerController& player)
    {
        return player.m_placeTimer;
    }
    static bool jumping(const PlayerController& player)
    {
        return player.jumping();
    }
    // A jump that landed as the film paused, or in a new stream that is still
    // paused, is told once the film plays or is left.
    static bool jumpUntold(const PlayerController& player)
    {
        const auto& at = player.m_positionTracker;
        return player.m_seekReportPending || qAbs(at.confirmedPosition() - at.position()) > 1;
    }
    // mpv has done all it was asked, and what it said has arrived.
    static void catchUp(PlayerController& player)
    {
        for (int turn = 0; turn < 3; ++turn) {
            player.catchUp(5000);
            QCoreApplication::sendPostedEvents();
        }
    }
    // An intro begins here, and is skipped by itself.
    static void introHere(PlayerController& player)
    {
        MediaSegment intro;
        intro.id = "intro";
        intro.type = "Intro";
        intro.startTicks = qMax<qint64>(0, playbackPositionTicks(player.positionSeconds() - 2));
        intro.endTicks = intro.startTicks + playbackPositionTicks(20);
        player.m_segmentTracker.reset();
        player.m_segmentTracker.setSegments({ intro });
        player.m_segmentTracker.setAutoSkip(true, false);
    }
    static bool landed(const PlayerController& player)
    {
        return player.m_positionTracker.hasPlaybackPosition();
    }
    // The stream that plays is open, and its reports have begun.
    static bool opened(const PlayerController& player)
    {
        return player.m_progressTimer.isActive() && !player.m_conversionEnded;
    }
    // mpv reports where the film is.
    static void sample(PlayerController& player)
    {
        player.updateMediaSegment();
    }
    static void tick(PlayerController& player)
    {
        player.sendProgressReport(player.m_paused, QStringLiteral("tick"));
    }
    // Whether the pause and all before it are told, so that what comes now is newer.
    static bool told(const PlayerController& player)
    {
        const auto& reporter = player.m_reporter;
        const auto& report = reporter.m_report;
        return report && report->begun && !reporter.stopInFlight() && !player.m_pauseReportPending
            && !(player.m_seekReportPending && player.m_positionTracker.hasConfirmedPosition()) && report->pausedAtMs
            && !report->newPause && !report->progressInFlight && !report->startInFlight && !reporter.m_progressPending;
    }
    static double known(const PlaybackReporter& reporter)
    {
        return reporter.m_report ? double(reporter.m_report->known.resumeTicks.value_or(0)) / kSecond : 0;
    }
    static QString state(PlayerController& player)
    {
        const auto& reporter = *player.reporter();
        const auto& r = reporter.m_report;
        QStringList on;
        const auto add = [&](bool is, const char *name) {
            if (is)
                on += name;
        };
        add(!player.placeQuestion().isEmpty(), "asks");
        add(player.m_paused, "paused");
        add(player.pauseRequested(), "pause-wanted");
        add(player.m_seekReportPending, "jump-untold");
        add(player.jumping(), "jumping");
        add(player.m_positionTracker.hasConfirmedPosition(), "confirmed");
        add(player.m_progressTimer.isActive(), "timer");
        add(player.sessionActive(), "active");
        add(player.conversionEnded(), "conversion-ended");
        add(reporter.holding(), "held");
        add(reporter.looking(), "looking");
        add(reporter.m_progressPending, "pending");
        if (r) {
            add(r->gaveWay, "gave-way");
            add(r->startReported, "started");
            add(r->startInFlight, "starting");
            add(r->progressInFlight, "telling");
            on += QString::number(r->movedToTicks / 1e7);
            on += "known " + QString::number(r->known.resumeTicks.value_or(-1) / 1e7);
        }
        on += "at " + QString::number(player.positionSeconds());
        return on.join(' ');
    }
    static void retryReports(PlaybackReporter& reporter)
    {
        if (reporter.m_startRetryTimer.isActive()) {
            reporter.m_startRetryTimer.stop();
            reporter.sendStart();
        }
        if (reporter.m_progressRetryTimer.isActive()) {
            reporter.m_progressRetryTimer.stop();
            reporter.sendProgress();
        }
    }
    static QTimer& retry(PlayOutbox& box)
    {
        return box.m_retry;
    }
};
}

namespace {
using SpoolTests::require;
using SpoolTests::waitUntil;

constexpr qint64 kSecond = 10'000'000;
constexpr qint64 kMinuteMs = 60'000;
constexpr qint64 kDayMs = 24 * 60 * kMinuteMs;

qint64 now()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString dateOf(qint64 ms)
{
    return QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC).toString(Qt::ISODateWithMs);
}

// The media server: what it holds of each item, by its own clock.
class Server {
public:
    struct Item {
        qint64 position = 0;
        bool played = false;
        qint64 playedAtMs = 0;
        bool favorite = false;
        bool dated = true; // Stremio says no date for an episode
    };
    QTcpServer listener;
    QMap<QString, Item> items;
    std::function<QJsonArray(const QJsonArray&)> pastPlays;
    QString batchError;
    QList<qint64> releases;
    QList<qint64> restarts;
    QStringList writes; // "played:m1", "position:m1", "stop:m1"
    QHash<QString, QList<QString>> dates;
    bool away = false;
    qint64 clockMs = 0; // ahead of this device
    QHash<QString, int> refuses; // status by what is asked: "item", or "item:m1"
    QString hangs; // what is never answered
    QString holds; // what is answered only on release()
    QList<std::pair<QPointer<QTcpSocket>, QUrl>> held;
    QString leftOut; // the item its answers leave out
    QString renamed; // the ID its answers give to every item
    std::function<void(const QString&)> onRequest; // before the answer: "item:m1"
    qint64 runtime = 60 * kSecond;

    Server()
    {
        require(listener.listen(QHostAddress::LocalHost), "the server listens");
        QObject::connect(&listener, &QTcpServer::newConnection, &listener, [this] {
            while (QTcpSocket *socket = listener.nextPendingConnection()) {
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                    const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                    socket->setProperty("request", request);
                    if (!request.contains("\r\n\r\n"))
                        return;
                    if (away)
                        socket->abort();
                    else
                        answer(socket, QUrl(QString::fromLatin1(request.split(' ').value(1))));
                });
            }
        });
    }

    QString origin() const
    {
        return QStringLiteral("http://127.0.0.1:%1").arg(listener.serverPort());
    }

    void releaseFirst()
    {
        const QString held = std::exchange(holds, {});
        const auto [socket, url] = this->held.takeFirst();
        answer(socket, url);
        holds = held;
    }

    void release()
    {
        holds.clear();
        for (const auto& [socket, url] : std::exchange(held, {})) {
            if (socket && socket->state() == QAbstractSocket::ConnectedState)
                answer(socket, url);
        }
    }

private:
    void answer(QTcpSocket *socket, const QUrl& url)
    {
        const QString what = url.path().mid(1);
        if (what == holds)
            return held.append({ socket, url });
        const QUrlQuery query(url);
        const QString id = query.queryItemValue(QStringLiteral("id"), QUrl::FullyDecoded);
        QByteArray body = "{}";
        const int status = refuses.value(what + ':' + id, refuses.value(what, 200));
        if (const auto act = onRequest)
            act(what + ':' + id);
        if (what == hangs)
            return;
        if (what == "pastPlays") {
            const auto plays = QJsonDocument::fromJson(id.toUtf8()).array();
            body = QJsonDocument(QJsonObject { { "results", pastPlays(plays) }, { "error", batchError } })
                       .toJson(QJsonDocument::Compact);
        } else if (what == "item" && id != leftOut) {
            const Item item = items.value(id);
            QJsonObject row { { "id", renamed.isEmpty() ? id : renamed }, { "title", "Film " + id },
                { "type",
                    id == "song"       ? "Audio"
                        : id == "book" ? "AudioBook"
                                       : "Movie" },
                { "runtimeTicks", QString::number(runtime) }, { "played", item.played }, { "favorite", item.favorite },
                { "resumeTicks", QString::number(item.position) } };
            if (item.playedAtMs && item.dated)
                row.insert("datePlayed", dateOf(item.playedAtMs));
            body = QJsonDocument(row).toJson(QJsonDocument::Compact);
        } else if (what == "release" || what == "restart") {
            (what == "release" ? releases : restarts).append(query.queryItemValue("ticks").toLongLong());
        } else if (what != "libraries" && what != "item") {
            // The reports of a play that goes on are not listed.
            if (what != "start" && what != "progress")
                writes.append(what + ':' + id);
            dates[what + ':' + id].append(query.queryItemValue("at"));
            if (status == 200 && what == "favorite")
                items[id].favorite = query.queryItemValue("value") == "true";
            else if (status == 200 && what != "start" && what != "signOut") {
                Item& item = items[id];
                item.position = query.queryItemValue(QStringLiteral("ticks")).toLongLong();
                // As Stremio does: a stop near the end clears the position and
                // leaves the watched mark to a call of its own.
                if (what == "played")
                    item.played = query.queryItemValue(QStringLiteral("value")) == "true";
                else if (what == "stop" && item.position >= runtime * 9 / 10)
                    item.position = 0;
                else
                    item.played = false;
                item.playedAtMs = now() + clockMs;
            }
        }
        const QByteArray date
            = QLocale::c()
                  .toString(QDateTime::currentDateTimeUtc().addMSecs(clockMs), "ddd, dd MMM yyyy hh:mm:ss 'GMT'")
                  .toLatin1();
        if (what == "item" && id == "slow-clock") {
            socket->write("HTTP/1.1 200 OK\r\nDate: " + date
                + "\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n");
            QTimer::singleShot(2500, socket, [socket, body] {
                socket->write(body);
                socket->disconnectFromHost();
            });
            return;
        }
        socket->write("HTTP/1.1 " + QByteArray::number(status) + " Answer\r\nDate: " + date
            + "\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
        socket->disconnectFromHost();
    }
};

// Spool as it runs from one start to the next, over one folder.
class Run {
public:
    QString root;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    std::unique_ptr<DownloadManager> downloads;
    std::unique_ptr<LocalProvider> offline;
    std::unique_ptr<NativeAppWindow> window;
    std::unique_ptr<PlayerController> player;
    std::unique_ptr<AppController> app;
    QString account;
    int errorToasts = 0;
    int notices = 0;

    Run(const QTemporaryDir& directory, const Server& server, bool startOffline = false)
        : root(directory.path())
    {
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath("credentials").toUtf8());
        require(database.initialize(directory.filePath("cache.sqlite")), "the database opens");
        auto package = ProviderFixture::withManifest(ProviderFixture::package("fixture.outbox"),
            { { "capabilities", QJsonArray { "reporting", "userState" } },
                { "origins", QJsonArray { server.origin() } } });
        package.files["logic/provider.mjs"] = R"JS(
export function createSource(config) {
    function ask(host, what, args) {
        const query = Object.keys(args).map(key => key + '=' + encodeURIComponent(args[key])).join('&');
        return host.http(config.origin + '/' + what + '?' + query).then(reply => {
            if (reply.status !== 200) throw new Error('http_' + reply.status);
            return JSON.parse(reply.body);
        });
    }
    return {
        describe() { return {capabilities: {reporting: true, userState: true}}; },
        libraries(args, host) { return ask(host, 'libraries', {}).then(() => ({items: []})); },
        items(args, host) {
            return Promise.all(args.ids.map(id => ask(host, 'item', {id})))
                .then(items => ({items: items.filter(item => item.id), exhausted: true}));
        },
        details(args, host) { return ask(host, 'item', {id: args.itemId}).then(item => ({item})); },
        resolve(args, host) { return ask(host, 'resolve', {id: args.itemId}); },
        report(args, host) {
            const event = args.event === 'stop' && args.failed && args.playSessionId ? 'release'
                : args.event === 'start' && args.transition === 'restart' ? 'restart' : args.event;
            return ask(host, event, {id: args.itemId, ticks: args.positionTicks, at: args.deviceAt}).then(() => ({}));
        },
        favorite(args, host) { return ask(host, 'favorite', {id: args.itemId, value: args.value}); },
        played(args, host) { return ask(host, 'played', {id: args.itemId, value: args.value,
            at: 'deviceAt' in args ? args.deviceAt : 'manual'}); },
        progress(args, host) { return ask(host, 'position', {id: args.itemId, ticks: args.positionTicks}); },
        signOut(args, host) { return ask(host, 'signOut', {}); },
        resume() { return {items: [], exhausted: true}; },
        nextUp() { return {items: [], exhausted: true}; },
        latest() { return {items: [], exhausted: true}; }
    };
}
)JS";
        if (server.pastPlays)
            package.files["logic/provider.mjs"].replace("describe()",
                "pastPlays(args, host) { return ask(host, 'pastPlays', {id: JSON.stringify(args.plays)}).then(reply => "
                "{"
                "if (reply.error) throw new Error(reply.error); return {results: reply.results}; }); }, "
                "describe()");
        const QString installs = directory.filePath("providers");
        require(ProviderPackage::install(package, installs).has_value(), "the provider installs");
        registry = std::make_unique<ProviderRegistry>(&database);
        registry->setInstallDirectory(installs);
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        if (startOffline)
            registry->networkChanged(false);
        QCoro::waitFor(registry->restore());
        if (registry->accounts().isEmpty())
            account = signIn(server);
        else
            account = registry->accounts().front().toMap().value("id").toString();
        if (!startOffline) {
            registry->useAccount(account);
            waitUntil([&] { return hub->source(account); }, "the account starts");
        }
        downloads
            = std::make_unique<DownloadManager>(hub.get(), root, nullptr, nullptr, DownloadManager::localStorage());
        offline = std::make_unique<LocalProvider>("spool-downloads", QStringList {}, nullptr, downloads->libraryFiles(),
            QDir(root).filePath("offline-state"));
        offline->scan();
        hub->addSource(offline.get());
        QObject::connect(downloads.get(), &DownloadManager::libraryChanged, offline.get(),
            [this] { offline->setDownloadedFiles(downloads->libraryFiles()); });
        window = std::make_unique<NativeAppWindow>("play-outbox-test");
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        QFile config(QDir(root).filePath("mpv.conf"));
        require(config.open(QIODevice::WriteOnly) && config.write("ao=null\n") == 8, "silent playback config");
        config.close();
        player->setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, root });
        app = std::make_unique<AppController>(&database, hub.get(), nullptr, player.get());
        app->attachDownloads(downloads.get());
        QObject::connect(
            downloads.get(), &DownloadManager::downloadStateRead, offline.get(), &LocalProvider::setDownloadState);
        QObject::connect(app.get(), &AppController::toastMessage, [this](const QString&, bool isError) {
            errorToasts += isError;
            notices += !isError;
        });
        QObject::connect(app.get(), &AppController::errorTextChanged,
            [this] { errorToasts += !app->property("errorText").toString().isEmpty(); });
        // The saved plays are read by now.
        QCoro::waitFor(database.loadSettingAsync(PlayOutboxKey));
        QCoreApplication::processEvents();
    }

    ~Run()
    {
        hub->removeSource("spool-downloads");
    }

    QString signIn(const Server& server, const QString& name = "a", const QString& group = {})
    {
        return registry->finishSetup({},
            { { "module", "fixture.outbox" }, { "account", name }, { "group", group.isEmpty() ? name : group },
                { "label", name }, { "configuration", QVariantMap { { "origin", server.origin() } } } });
    }

    // A library read at startup can clear a refusal or start an outbox send.
    void waitForStartup() const
    {
        waitUntil([&] { return !hub->inFlightRequests(); }, "the app has started");
    }

    void waitForSavedSignIn() const
    {
        // The account list commits before the background credential write.
        waitUntil([&] { return !CredentialStore::load(account).isEmpty(); }, "the first window saves the sign-in");
    }

    PlayOutbox& outbox()
    {
        return *app->findChild<PlayOutbox *>();
    }

    QString id(const QString& raw) const
    {
        return SourceHub::scoped(account, raw);
    }

    PastPlay at(const QString& raw, qint64 position, qint64 deviceAtMs, bool played = false) const
    {
        return { id(raw), deviceAtMs, position * kSecond, 60 * kSecond, played };
    }

    // The items still waiting, as saved.
    QStringList waiting()
    {
        QStringList ids;
        const auto saved = QCoro::waitFor(database.loadSettingAsync(PlayOutboxKey));
        const auto accounts = QJsonDocument::fromJson(saved.toUtf8()).object();
        for (const auto& rows : accounts) {
            for (const auto& row : rows.toArray())
                ids.append(row.toObject().value("itemId").toString(
                    row.toObject().value("playedId").toString(row.toObject().value("favoriteId").toString())));
        }
        return ids;
    }

    void watch(const QString& itemId, double from)
    {
        auto session = SpoolTests::silentAudio<60>();
        session.itemId = itemId;
        session.itemType = "Movie";
        // Sound alone needs no surface to play on.
        MediaStreamInfo sound;
        sound.type = "Audio";
        session.mediaStreams = { sound };
        session.startTimeTicks = playbackPositionTicks(from);
        player->play(session);
        waitUntil([&] { return player->sampledPositionSeconds().value_or(0) >= from - 1; }, "playback starts");
    }

    // Watched from 10 s to 30 s.
    void watchSome(const QString& itemId)
    {
        watch(itemId, 10);
        player->seek(30);
        waitUntil([&] { return player->sampledPositionSeconds().value_or(0) >= 29; }, "the film moves on");
    }

    // Its account can be reached. One that is being told already is not asked twice.
    template <typename Predicate> void backUntil(Predicate predicate, const char *message)
    {
        waitUntil(
            [&] {
                emit hub->sourceAvailable(account);
                return predicate();
            },
            message);
    }

    void quit()
    {
        app->shutdown();
        app->finishReports(50);
    }
};

// One finished download for each list: the items its file holds.
void download(const QTemporaryDir& directory, const std::vector<QStringList>& files, const QString& type = "Movie",
    bool converted = false)
{
    QJsonArray jobs;
    for (const QStringList& ids : files) {
        const QString name = "film" + QString::number(jobs.size());
        // A download can be removed independently of the other copies.
        require(QFile::copy(QUrl(SpoolTests::silentAudio<60>().url).toLocalFile(), directory.filePath(name + ".wav")),
            "download fixture copies");
        jobs.append(QJsonObject { { "id", QUuid::createUuid().toString(QUuid::WithoutBraces) },
            { "option", QJsonObject { { "mode", converted ? "transcoded" : "original" } } }, { "itemId", ids.front() },
            { "title", "Film" }, { "destination", directory.path() }, { "path", directory.filePath(name + ".wav") },
            { "state", "complete" }, { "batch", "season" },
            { "metadata",
                QJsonObject { { "title", "Film" }, { "type", type }, { "runtimeTicks", "600000000" },
                    { "coveredItemIds", QJsonArray::fromStringList(ids) } } } });
    }
    QFile list(directory.filePath("downloads.json"));
    require(list.open(QIODevice::WriteOnly), "the download list opens");
    list.write(QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", jobs } }).toJson());
}

void progressAcrossTransferHandoff()
{
    for (const QString type : { "AudioBook", "Movie" }) {
        QTemporaryDir directory;
        Server server;
        const QString origin = SourceHub::scoped("fixture", "m1");
        download(directory, { { origin }, { SourceHub::scoped("fixture", "m2") } }, type);
        auto owner = std::make_unique<Run>(directory, server);
        owner->waitForSavedSignIn();
        Run run(directory, server);
        require(run.downloads->elsewhere(), "the other window owns transfers");
        const auto job = [&](const QString& id) { return run.downloads->statusFor(id).value("id").toString(); };
        const QString id = run.downloads->offlineItemId(job(origin));
        const auto details = [&] { return QCoro::waitFor(run.hub->fetchItemDetails(id)); };
        const auto session = QCoro::waitFor(run.hub->playback()->resolvePlayback(details(), false));
        require(session.itemType == type, "the download opens with its own media type");
        PlaybackReporter reporter(run.hub->playback());
        reporter.start(session, 1, 100, false);
        reporter.reportProgress(10 * kSecond, false, 1, 100, false);
        require(details().resumeTicks == 10 * kSecond, "the first position reaches the library");
        owner.reset();
        run.downloads->setEnabled(true);
        run.downloads->start(origin, {}); // Take the lock now, without waiting for the retry timer.
        require(!run.downloads->elsewhere(), "the playing window takes over");
        run.offline->scan();
        reporter.reportProgress(20 * kSecond, false, 1, 100, false);
        require(details().resumeTicks == 20 * kSecond, "the same play keeps reporting after transfer handoff");
        const QString other = job(SourceHub::scoped("fixture", "m2"));
        const QString removed = run.downloads->offlineItemId(other);
        PlaybackReporter deleted(run.hub->playback());
        auto second = session;
        second.itemId = removed;
        deleted.start(second, 1, 100, false);
        run.downloads->remove(other);
        run.offline->scan();
        require(QCoro::waitFor(run.offline->fetchLatestItems()).size() == 1, "the deleted file leaves the library");
        deleted.stop(15 * kSecond, false);
        reporter.stop(30 * kSecond, false);
        run.quit();
        run.offline->shutdown();
        LocalProvider reopened(
            "spool-downloads", {}, nullptr, run.downloads->libraryFiles(), directory.filePath("offline-state"));
        reopened.scan();
        require(!QFileInfo::exists(directory.filePath("offline-state/" + SourceHub::rawId(removed) + ".json")),
            "a late stop cannot save progress for a removed download");
        require(QCoro::waitFor(reopened.fetchItemDetails(SourceHub::rawId(id))).resumeTicks == 30 * kSecond,
            "the last position survives a changed file list and shutdown");
    }
}

void startsOffline()
{
    QTemporaryDir directory;
    Server server;
    QString origin;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        origin = run.id("m1");
    }
    download(directory, { { origin } }, "Movie", true);
    Run run(directory, server, true);
    const QString film = run.downloads->offlineItemId(run.downloads->statusFor(origin).value("id").toString());
    require(run.hub->offline() && run.app->playsFromDevice(origin), "offline mode prefers a converted file");
    run.app->playItemId(origin);
    waitUntil([&] { return run.player->playbackItemId() == film; }, "the source need not start to play its download");
    run.player->stop();
}

void markDownload(bool played, bool startOffline = false)
{
    QTemporaryDir directory;
    Server server;
    QString origin;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        origin = run.id("m1");
    }
    download(directory, { { origin } });
    QString copy;
    {
        Run run(directory, server, startOffline);
        run.waitForStartup();
        run.outbox().setHeld(true);
        copy = run.downloads->offlineItemId(run.downloads->statusFor(origin).value("id").toString());
        auto *state = run.app->itemState();
        if (!played) {
            QCoro::waitFor(run.hub->setItemPlayed(copy, true));
            QCoro::waitFor(run.hub->setItemFavorite(copy, true));
        }
        server.away = true;
        state->setPlayed(copy, played);
        state->setFavorite(copy, played);
        waitUntil([&] { return !state->writesPending(); }, "the offline marks settle locally");
        const auto local = QCoro::waitFor(run.hub->fetchItemDetails(copy));
        require(local.played == played && local.favorite == played, "the copy keeps both edits");
        require(run.waiting() == QStringList { "m1", "m1" }, "both marks wait for the original title");
        server.away = false;
        server.items["m1"] = { 20 * kSecond, !played, 0, !played };
        if (!startOffline)
            QCoro::waitFor(run.hub->fetchItemDetails(origin));
    }
    Run next(directory, server, true);
    next.outbox().setHeld(true);
    const auto local = [&] { return QCoro::waitFor(next.hub->fetchItemDetails(copy)); };
    const auto saved = local();
    require(saved.played == played && saved.favorite == played && !saved.resumeTicks,
        "an old source read cannot undo the edits on disk");
    next.registry->networkChanged(true);
    next.registry->useAccount(next.account);
    waitUntil([&] { return next.hub->source(next.account); }, "the source returns");
    QCoro::waitFor(next.hub->fetchItemDetails(origin));
    const auto waiting = local();
    require(waiting.played == played && waiting.favorite == played && !waiting.resumeTicks,
        "the copy keeps the edits while they wait after restart");
    next.outbox().setHeld(false);
    next.backUntil([&] { return next.waiting().isEmpty(); }, "the marks arrive after restart");
    const auto& item = server.items["m1"];
    require(item.played == played && item.favorite == played && !item.position, "both edits reach the original title");
    next.app->itemState()->setPlayed(copy, !played);
    next.app->itemState()->setFavorite(copy, !played);
    waitUntil([&] { return !next.app->itemState()->writesPending(); }, "the online edits settle");
    require(item.played != played && item.favorite != played && next.waiting().isEmpty(),
        "online marks on a copy go straight to its source");
}

void markOrphanDownload()
{
    QTemporaryDir directory;
    Server server;
    const auto origin = SourceHub::scoped("gone", "m1");
    download(directory, { { origin } });
    Run run(directory, server);
    const auto copy = run.downloads->offlineItemId(run.downloads->statusFor(origin).value("id").toString());
    run.app->itemState()->setPlayed(copy, true);
    run.app->itemState()->setFavorite(copy, true);
    waitUntil([&] { return !run.app->itemState()->writesPending(); }, "the local marks settle");
    const auto item = QCoro::waitFor(run.hub->fetchItemDetails(copy));
    require(item.played && item.favorite && run.waiting().isEmpty() && server.writes.isEmpty() && !run.errorToasts,
        "a download without its account keeps the marks here alone");
}

void downloadedState()
{
    QTemporaryDir directory;
    Server server;
    QString origin;
    {
        Run run(directory, server);
        origin = run.id("m1");
    }
    download(directory, { { origin } });
    Run run(directory, server);
    const QString film = run.downloads->offlineItemId(run.downloads->statusFor(origin).value("id").toString());
    const auto local = [&] { return QCoro::waitFor(run.hub->fetchItemDetails(film)); };
    server.items["m1"].position = 20 * kSecond;
    QCoro::waitFor(run.hub->fetchItemDetails(origin));
    require(local().resumeTicks == 20 * kSecond, "the finished download takes the server position");
    run.outbox().setHeld(true);
    QCoro::waitFor(run.hub->setItemPlayed(film, true));
    run.outbox().add({ origin, QDateTime::currentMSecsSinceEpoch(), 0, 60 * kSecond, true });
    QCoro::waitFor(run.hub->fetchItemDetails(origin));
    require(local().played && !local().resumeTicks, "an older answer cannot undo the waiting offline tick");
    run.outbox().remove(origin);
    QCoro::waitFor(run.hub->fetchItemDetails(origin));
    require(!local().played && local().resumeTicks == 20 * kSecond, "the source takes over after delivery");
    PlayAttempt attempt;
    require(attempt.allowsDownload(false) && !attempt.allowsDownload(true), "watch together keeps its source");
    attempt.destination = RemoteTargetsController::Selection { "elsewhere", "source", 1 };
    require(!attempt.allowsDownload(false), "another device uses its own source");
    attempt.destination.reset();
    attempt.explicitSource = true;
    require(!attempt.allowsDownload(false), "a source picked on the page wins");
    attempt = { .asker = PlayAttempt::Asker::Queue };
    require(attempt.allowsDownload(false), "the next episode chooses again");
    attempt.asker = PlayAttempt::Asker::Device;
    require(!attempt.allowsDownload(false), "a remote command plays what it named");
    run.hub->loadVersionChoices(
        QJsonDocument(QJsonObject { { run.account, QJsonObject { { origin, "other" } } } }).toJson());
    require(!run.app->playsFromDevice(origin), "an explicit version wins");
    run.hub->loadVersionChoices({});
    require(run.app->playsFromDevice(origin), "an original plays locally at home");
    run.app->playItemId(origin);
    waitUntil([&] { return run.player->playbackItemId() == film; }, "Play uses the original download");
    run.player->stop();
    require(!run.app->playsFromDevice(run.id("another")), "the next title needs its own copy");
    int resolves = 0;
    server.onRequest = [&](const QString& what) { resolves += what == "resolve:m1"; };
    require(QFile::remove(directory.filePath("film0.wav")), "the downloaded file disappears");
    run.app->playItemId(origin);
    waitUntil([&] { return resolves > 0; }, "an unreadable download falls through to its source");
    require(resolves == 1, "the source is tried once");
    server.onRequest = {};
}

// What the server holds is worth one request as a download opens, not more: it
// may well be away, and the film plays without it.
void opensOffline()
{
    QTemporaryDir directory;
    Server server;
    QString item;
    {
        Run run(directory, server);
        item = run.id("m1");
    }
    download(directory, { { item } });
    Run run(directory, server);
    const QString film = run.downloads->offlineItemId(run.downloads->statusFor(item).value("id").toString());
    server.refuses = { { "item", 503 } };
    qint64 ms = 0;
    PlayOutboxTestAccess::clock(run.outbox(), ms);
    int asked = 0;
    server.onRequest = [&](const QString& what) { asked += what == "item:m1"; };
    run.app->playItemId(film);
    waitUntil([&] { return asked > 0; }, "the server is asked as the download opens");
    run.watch(film, 10);
    const auto paused = [&] { return run.player->paused() && PlayOutboxTestAccess::paused(*run.player->reporter()); };
    run.player->setPaused(true);
    waitUntil(paused, "the copy is paused");
    run.player->seek(30);
    waitUntil(
        [&] {
            return paused() && run.player->sampledPositionSeconds().value_or(0) >= 29 && !run.player->seeking()
                && !run.hub->inFlightRequests();
        },
        "the saved film pauses after the seek");
    run.player->setPaused(false);
    waitUntil([&] { return !run.player->paused() && !run.hub->inFlightRequests(); }, "the saved film resumes");
    require(asked == 1 && run.player->sessionActive(), "once, and not again while it plays");

    run.player->setPaused(true);
    waitUntil(paused, "the saved film pauses again");
    ms += kMinuteMs;
    server.refuses.clear();
    run.player->setPaused(false);
    waitUntil([&] { return asked > 1 && !run.hub->inFlightRequests(); }, "a later Play checks the source again");
}

void connectionDuringFilm(bool overrideLoss)
{
    QTemporaryDir directory;
    Server server;
    QString origin;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        origin = run.id("film");
    }
    download(directory, { { origin } });
    Run run(directory, server);
    const QString film = run.downloads->offlineItemId(run.downloads->statusFor(origin).value("id").toString());
    run.watchSome(film);
    run.registry->networkChanged(true);
    run.registry->networkChanged(false);
    waitUntil([&] { return run.registry->offline(); }, "connection lost");
    require(run.player->sessionActive(), "loss leaves the download playing");
    run.player->stop();
    run.outbox().send();
    waitUntil([&] { return !PlayOutboxTestAccess::sending(run.outbox()); }, "offline send settles");
    require(run.waiting() == QStringList { "film" } && server.writes.isEmpty(), "plays wait offline");
    if (overrideLoss)
        run.registry->tryToConnect();
    else
        run.registry->networkChanged(true);
    waitUntil([&] { return run.waiting().isEmpty(); }, "rejoining sends the waiting play");
    require(server.items["film"].position >= 29 * kSecond, "server receives the saved position");
}

// The film comes from the server itself, which cannot be reached for a while.
void connectionDuringStream()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.registry->networkChanged(true);
    int told = 0, reloads = 0;
    server.onRequest = [&](const QString& what) { told += what == "progress:film"; };
    run.watchSome(run.id("film"));
    waitUntil([&] { return told > 0; }, "the server follows the film");
    const Provider *source = run.hub->source(run.account);
    run.registry->networkChanged(false);
    waitUntil([&] { return run.registry->offline(); }, "connection lost");
    require(run.player->sessionActive() && run.hub->source(run.account) == source, "a gap leaves the film its source");
    QObject::connect(
        run.hub.get(), &Provider::contentChanged, run.app.get(), [&](const QString& id) { reloads += id.isEmpty(); });
    run.registry->networkChanged(true);
    waitUntil([&] { return reloads > 0; }, "the pages load again");
    told = 0;
    run.player->seek(40);
    waitUntil([&] { return told > 0; }, "the server follows the same film afterwards");
    run.player->stop();
    waitUntil([&] { return server.writes == QStringList { "stop:film" }; }, "and hears of its end once");
    waitUntil([&] { return run.waiting().isEmpty(); }, "nothing is left to report");
    require(server.writes.size() == 1, "not twice");
    // With nothing playing the source is paused as any other.
    run.registry->networkChanged(false);
    waitUntil([&] { return run.registry->offline(); }, "connection lost again");
    require(!run.hub->source(run.account), "an idle source stops");
}

// A season is several files, and one of them may hold two episodes.
void season()
{
    QTemporaryDir directory;
    Server server;
    QString account;
    {
        Run run(directory, server);
        account = run.account;
    }
    const auto id = [&](const char *raw) { return SourceHub::scoped(account, raw); };
    download(directory, { { id("e1") }, { id("e2") }, { id("e3"), id("e4") } });
    server.away = true;
    Run run(directory, server);
    const auto file = [&](const char *raw) {
        return run.downloads->offlineItemId(run.downloads->statusFor(id(raw)).value("id").toString());
    };
    require(run.downloads->jobs().size() == 3 && file("e1") != file("e2") && file("e3") == file("e4"),
        "the season is three files");
    run.watchSome(file("e1"));
    run.player->stop();
    run.watchSome(file("e3"));
    run.player->stop();
    require(run.waiting() == QStringList { "e1", "e3" }, "each file is kept as its own first episode");
    int ended = 0;
    QObject::connect(run.player.get(), &PlayerController::playbackStopped,
        [&](const QString&, qint64, bool watched) { ended += watched; });
    run.watch(file("e3"), 56);
    waitUntil([&] { return ended == 1; }, "the double episode ends");
    require(run.waiting() == QStringList { "e1", "e3", "e4" }, "and counts for both once it is watched");
    server.away = false;
    run.backUntil([&] { return run.waiting().isEmpty(); }, "the server hears of them");
    require(server.items["e1"].position >= 29 * kSecond && !server.items["e1"].played && server.items["e3"].played
            && server.items["e4"].played && !server.writes.contains("played:e2")
            && !server.writes.contains("position:e2"),
        "each episode as it was watched, and nothing of the one that was not");
}

// A download is watched on a plane, Spool is closed, and opened again at home.
void plane()
{
    QTemporaryDir directory;
    Server server;
    QString item;
    {
        Run run(directory, server);
        item = run.id("m1");
    }
    download(directory, { { item } });
    server.away = true;
    {
        Run run(directory, server);
        const QString film = run.downloads->offlineItemId(run.downloads->statusFor(item).value("id").toString());
        // Opens as any title does. A test has no surface for the film itself.
        bool opened = false;
        QObject::connect(run.player.get(), &PlayerController::playbackStopped, [&] { opened = true; });
        run.app->playItemId(film);
        waitUntil([&] { return opened; }, "the app opens the download");
        run.watch(film, 30);
        waitUntil([&] { return !run.waiting().isEmpty(); }, "a film that just plays on is kept too");
        require(run.player->sessionActive(), "while it plays");
        run.player->stop();
        require(run.waiting() == QStringList { "m1" }, "the play waits for its server");
        run.quit();
    }
    {
        Run run(directory, server);
        run.quit();
        require(run.waiting() == QStringList { "m1" }, "a start without a connection loses nothing");
    }
    server.away = false;
    Run run(directory, server);
    // What the server holds as a download opens is what its play began from.
    waitUntil([&] { return server.items.value("m1").position >= 29 * kSecond; }, "the server hears of it at home");
    waitUntil([&] { return run.waiting().isEmpty(); }, "and only once");
    require(server.writes == QStringList { "position:m1" } && !server.items["m1"].played && !run.errorToasts,
        "as a position, without a notice");

    // Watched on at home. Only what the server held as the download opened tells
    // this from a change made by hand.
    server.items["m1"].dated = false;
    int asked = 0;
    server.onRequest = [&](const QString& what) { asked += what == "item:m1"; };
    run.app->playItemId(run.downloads->offlineItemId(run.downloads->statusFor(item).value("id").toString()));
    waitUntil([&] { return asked > 0; }, "the server is asked as the download opens");
    run.watch(run.downloads->offlineItemId(run.downloads->statusFor(item).value("id").toString()), 30);
    run.player->seek(45);
    waitUntil([&] { return run.player->sampledPositionSeconds().value_or(0) >= 44; }, "the film moves on");
    run.player->stop();
    waitUntil([&] { return run.waiting().isEmpty(); }, "the play is settled");
    require(server.items["m1"].position >= 44 * kSecond, "and the server has it");

    // Paused in the credits here, watched again on a TV, and only then closed.
    const QString film = run.downloads->offlineItemId(run.downloads->statusFor(item).value("id").toString());
    run.watch(film, 30);
    run.player->seek(57);
    waitUntil([&] { return run.player->sampledPositionSeconds().value_or(0) >= 56; }, "the credits are reached");
    run.player->setPaused(true);
    SpoolTests::waitForEvent([] { return false; }, 2500);
    server.items["m1"] = { 24 * kSecond, false, now() };
    server.writes.clear();
    bool ended = false;
    QObject::connect(run.player.get(), &PlayerController::playbackStopped,
        [&](const QString&, qint64, bool watched) { ended = watched; });
    run.player->stop();
    require(ended, "closing it counts as watched");
    waitUntil([&] { return run.waiting().isEmpty(); }, "the play is settled");
    require(server.writes.isEmpty() && server.items["m1"].position == 24 * kSecond, "by the TV, which came later");
}

void datedPlays()
{
    QTemporaryDir directory;
    Server server;
    QList<QJsonArray> batches;
    server.pastPlays = [&](const QJsonArray& plays) {
        batches.append(plays);
        QJsonArray results;
        if (batches.size() == 2) {
            server.refuses["pastPlays"] = 403; // from the next call on, whoever causes it
            return QJsonArray { "applied", "superseded", "rejected" }; // last answer lost
        }
        for (qsizetype i = 0; i < plays.size(); ++i)
            results.append("applied");
        return results;
    };
    Run run(directory, server);
    run.waitForStartup();
    MovieGridModel page(run.hub->itemStates());
    page.setMovies(QCoro::waitFor(run.hub->fetchItemsByIds({ run.id("51") })));
    server.items["51"] = { 40 * kSecond };
    const qint64 start = now() - kMinuteMs;
    for (int i = 53; i >= 0; --i)
        run.outbox().add(run.at(QString::number(i), i == 50 ? 59 : 30, start + i, i == 50));
    run.outbox().send();
    waitUntil([&] { return !batches.empty() || !server.writes.empty(); }, "the source is asked");
    require(server.writes.empty(), "a source with pastPlays gets no undated write");
    waitUntil([&] { return run.waiting() == QStringList { "53" }; }, "only the play without an answer waits");
    require(batches.size() == 2 && batches.first().size() == 50 && batches.last().size() == 4, "at most 50 per call");
    for (int i = 0; i < 54; ++i) {
        const auto play = batches[i / 50][i % 50].toObject();
        require(play["itemId"] == QString::number(i) && play["deviceAt"].toInteger() == start + i
                && play["positionTicks"] == QString::number((i == 50 ? 59 : 30) * kSecond)
                && play["runtimeTicks"] == QString::number(60 * kSecond) && play["played"].toBool() == (i == 50),
            "raw ids, original dates, ticks as strings and watched marks, oldest first");
    }
    waitUntil(
        [&] { return page.movies().front().resumeTicks == 40 * kSecond; }, "superseded shows the server position");
    run.outbox().send();
    waitUntil([&] { return batches.size() == 3 && !run.hub->inFlightRequests(); }, "the next call failed");
    require(run.waiting() == QStringList { "53" } && server.writes.empty(), "even a permanent error is not a verdict");
    server.refuses.clear();
    server.onRequest = [&](const QString& what) {
        if (what.startsWith("pastPlays:")) {
            require(!run.app->itemState()->mayWritePlay(run.id("53")), "the batch holds the item's write queue");
            run.app->itemState()->setPlayed(run.id("53"), true);
        }
    };
    run.outbox().send();
    waitUntil([&] { return run.waiting().isEmpty() && !run.app->itemState()->writesPending(); },
        "the next attempt and the edit following it succeed");
    require(server.writes == QStringList { "played:53" }, "the edit made during the write follows it once");
    require(batches.size() == 4 && batches[2] == QJsonArray { batches[1].last() } && batches[3] == batches[2],
        "only the unanswered play is retried, with exactly the same identity");
}

// The source answers, but takes no writes: nothing tells when it does again.
void refusedWrites(bool dated, bool readBetween = false)
{
    QTemporaryDir directory;
    Server server;
    qint64 ms = 0;
    QList<qint64> calls;
    if (dated) {
        server.pastPlays = [&](const QJsonArray& plays) {
            QJsonArray results;
            for (qsizetype i = 0; i < plays.size(); ++i)
                results.append("applied");
            return results;
        };
    }
    server.onRequest = [&](const QString& request) {
        // One write is a few requests: a 503 is tried again at once.
        if (request.startsWith(dated ? "pastPlays" : "position") && !calls.contains(ms))
            calls.append(ms);
    };
    const auto refuse = [&](bool refused) {
        server.batchError = refused ? "http_503" : "";
        server.refuses = { { "position", refused ? 503 : 200 } };
    };
    refuse(true);
    Run run(directory, server);
    run.waitForStartup();
    auto& box = run.outbox();
    PlayOutboxTestAccess::clock(box, ms);
    auto& timer = PlayOutboxTestAccess::retry(box);
    const auto idle = [&] { waitUntil([&] { return !PlayOutboxTestAccess::sending(box); }, "the send finishes"); };
    const auto tick = [&](qint64 at) {
        idle(); // A library read may just have started another pass.
        ms = at;
        require(QMetaObject::invokeMethod(&timer, "timeout"), "the retry timer fires");
        idle();
    };
    const auto read = [&] {
        idle();
        QCoro::waitFor(run.hub->call(run.account, "libraries"));
        QCoreApplication::processEvents();
        idle();
    };
    // Home is read meanwhile, which says nothing about writes. Then too early
    // by a moment, then in time.
    const auto due = [&](qint64 at) {
        read();
        tick(at - 1);
        tick(at);
    };
    for (const auto& item : { "a", "b", "c" })
        box.add(run.at(item, 30, now()));
    box.send();
    idle();
    for (const qint64 at : { 10'000, 30'000, 70'000 })
        due(at);
    server.writes.removeDuplicates();
    require(calls == QList<qint64> { 0, 10'000, 30'000, 70'000 } && run.waiting().size() == 3
            && server.writes.size() == (dated ? 0 : 1),
        "one write at a time finds out whether they are taken again, after 10, 20 and 40 seconds");
    refuse(false);
    due(150'000);
    require(calls.last() == 150'000 && run.waiting().isEmpty(), "then all of them go");
    refuse(true);
    calls.clear();
    box.add(run.at("d", 30, now()));
    box.send();
    idle();
    due(160'000);
    due(180'000);
    require(
        calls == QList<qint64> { 150'000, 160'000, 180'000 }, "after a success the pause starts again at 10 seconds");
    emit run.hub->sourceAvailable(run.account);
    due(190'000);
    require(calls.last() == 190'000 && !calls.contains(189'999), "and also when the source comes back");
    if (dated) {
        run.app->itemState()->holdPlayWrite(run.id("d"), true);
        due(200'000);
        run.app->itemState()->holdPlayWrite(run.id("d"), false);
        box.send();
        idle();
        require(calls.last() == 200'000, "it is told as soon as it may be");
        read();
        tick(210'000);
        due(220'000);
        require(calls.last() == 220'000 && !calls.contains(210'000) && !calls.contains(219'999),
            "a try with nothing to tell is no success");
    } else {
        due(200'000);
        due(220'000);
    }
    require(run.registry->accounts().front().toMap()["connectionState"] == "active",
        "a source that only refuses writes is not shown as out of reach");
    // Reads that fail too are a lost connection. Its end is worth a try, 40 seconds or not.
    ms = 225'000;
    const auto refusedRead = [&] {
        server.refuses["libraries"] = 503;
        try {
            read();
            require(false, "the library request should fail");
        } catch (const std::exception& error) {
            require(QByteArray(error.what()) == "http_503", "the server refuses the library read");
        }
    };
    if (readBetween) {
        read(); // A good answer breaks the run of refusals.
        refusedRead();
        require(run.registry->phase(run.account) == AccountPhase::Running, "one failed read leaves the source active");
    }
    refusedRead();
    require(run.registry->phase(run.account) == AccountPhase::Failed, "the next read will recover the account");
    // The ten seconds start when the outbox hears that this account is
    // back. The library reply can arrive before that signal.
    bool recovered = false;
    QObject listener;
    QObject::connect(run.hub.get(), &SourceHub::sourceAvailable, &listener, [&](const QString& id) {
        if (id == run.account)
            recovered = true;
    });
    refuse(false);
    read();
    waitUntil([&] { return recovered; }, "the source announces that it is back");
    tick(234'999);
    tick(235'000);
    require(calls.last() == 235'000 && !calls.contains(234'999) && run.waiting().isEmpty(),
        "back from a lost connection the plays go within 10 seconds");
}

void cannotCreateLock()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    // No file can be created here, even when the test runs as root.
    require(QDir(directory.path()).mkdir("play-outbox.lock"), "the lock path is unavailable");
    run.outbox().add(run.at("film", 30, now()));
    run.outbox().send();
    require(SpoolTests::waitForEvent([&] { return !server.writes.empty(); }, 3000),
        "a lock file that cannot be made does not stop delivery");
    waitUntil([&] { return run.waiting().isEmpty(); }, "the play was settled");
}

void batchRetry(bool throws)
{
    QTemporaryDir directory;
    Server server;
    QList<qsizetype> sizes;
    if (throws)
        server.refuses["pastPlays"] = 403;
    server.pastPlays = [&](const QJsonArray& plays) {
        sizes.append(plays.size());
        server.refuses.clear();
        QJsonArray results;
        for (const auto& play : plays)
            results.append(play.toObject()["itemId"] == "7" ? "later" : "applied");
        return results;
    };
    Run run(directory, server);
    const auto start = now() - kMinuteMs;
    QStringList first;
    for (int i = 0; i < 60; ++i) {
        run.outbox().add(run.at(QString::number(i), 30, start + i));
        if (i < 50)
            first.append(QString::number(i));
    }
    run.outbox().send();
    waitUntil([&] { return !PlayOutboxTestAccess::sending(run.outbox()); }, "the send finishes");
    if (throws)
        require(sizes == QList<qsizetype> { 50, 10 } && run.waiting() == first,
            "a failed batch does not prevent offering the next one");
    else
        require(sizes == QList<qsizetype> { 50 } && run.waiting().size() == 11 && run.waiting().front() == "7",
            "after one later the rest of the plays wait with it");
}

void silentAccount()
{
    QTemporaryDir directory;
    Server server;
    int timeouts = 0;
    qint64 ms = 0;
    server.pastPlays = [&](const QJsonArray& plays) {
        const auto first = plays.first().toObject()["itemId"].toString();
        if (first == "other" || first.toInt() >= 50) {
            server.batchError.clear();
            QJsonArray results;
            for (qsizetype i = 0; i < plays.size(); ++i)
                results.append("applied");
            return results;
        }
        ++timeouts;
        server.batchError = "operation_timeout";
        return QJsonArray {};
    };
    Run run(directory, server);
    PlayOutboxTestAccess::clock(run.outbox(), ms);
    const QString second = run.signIn(server, "b");
    run.registry->useAccount(second);
    waitUntil([&] { return run.hub->source(second) && run.hub->accountEnabled(second); }, "both accounts start");
    const auto start = now() - kMinuteMs;
    for (int i = 0; i < 200; ++i)
        run.outbox().add(run.at(QString::number(i), 30, start + i));
    run.outbox().add({ SourceHub::scoped(second, "other"), now(), 30 * kSecond, 60 * kSecond });
    run.outbox().send();
    waitUntil([&] { return !PlayOutboxTestAccess::sending(run.outbox()); }, "both accounts have had their turn");
    require(timeouts == 1 && run.waiting().size() == 200 && !run.waiting().contains("other"),
        "the other account's play goes after one timeout, even with 200 plays ahead");
    for (int i = 200; i < 210; ++i)
        run.outbox().add(run.at(QString::number(i), 30, start + i));
    ms += 11000;
    run.outbox().send();
    waitUntil([&] { return !PlayOutboxTestAccess::sending(run.outbox()); }, "the next turn finishes");
    require(timeouts == 2 && run.waiting().size() == 50 && run.waiting().contains("0") && run.waiting().contains("49"),
        "a timeout in the first batch leaves a turn for a later batch on that account");
}

void serverRetry(bool recovers)
{
    QTemporaryDir directory;
    Server server;
    qint64 ms = 0;
    QList<qint64> calls;
    server.pastPlays = [&](const QJsonArray&) {
        calls.append(ms);
        return QJsonArray { "applied" };
    };
    // A local catalogue can answer even when no request reaches the server.
    server.batchError = recovers ? "timeout" : "http_503";
    Run run(directory, server);
    PlayOutboxTestAccess::clock(run.outbox(), ms);
    const auto start = now() - kMinuteMs;
    for (int i = 0; i < (recovers ? 1 : 300); ++i)
        run.outbox().add(run.at(QString::number(i), 30, start + i));
    const auto read = [&] {
        QCoro::waitFor(run.hub->call(run.account, "libraries"));
        QCoreApplication::processEvents();
        waitUntil([&] { return !PlayOutboxTestAccess::sending(run.outbox()); }, "the library read and send finish");
    };
    read();
    require(!calls.empty(), "the initial read tries the waiting plays");
    if (recovers) {
        server.batchError.clear();
        for (ms = 5000; ms <= 15000 && !run.waiting().isEmpty(); ms += 5000)
            read();
        require(run.waiting().isEmpty() && calls.size() == 2 && calls.last() >= 10000 && calls.last() <= 15000,
            "after five seconds offline the play goes within fifteen seconds");
    } else {
        for (ms = 2000; ms <= 20000; ms += 2000)
            read();
        require(calls.size() >= 2 && calls.size() <= 3 && calls[1] >= 10000 && run.waiting().size() == 300,
            "ten reads in twenty seconds cannot keep retrying 300 plays against a 503");
    }
}

enum class RetryCase { StaysAway, Timeout, Later };

void retryTimer(RetryCase reason)
{
    QTemporaryDir directory;
    Server server;
    qint64 ms = 0;
    QList<qint64> calls;
    server.pastPlays = [&](const QJsonArray&) {
        calls.append(ms);
        return QJsonArray { reason == RetryCase::Later && ms == 0 ? "later" : "applied" };
    };
    if (reason != RetryCase::Later)
        server.batchError = "timeout";
    Run run(directory, server);
    auto& box = run.outbox();
    PlayOutboxTestAccess::clock(box, ms);
    auto& timer = PlayOutboxTestAccess::retry(box);
    const auto idle = [&] { waitUntil([&] { return !PlayOutboxTestAccess::sending(box); }, "the send finishes"); };
    const auto tick = [&] {
        idle(); // A library read may just have started another pass.
        require(timer.isActive(), "a retry is scheduled");
        ms += timer.interval();
        require(QMetaObject::invokeMethod(&timer, "timeout"), "the retry timer fires");
        idle();
    };
    box.add(run.at("film", 30, now()));
    box.send();
    idle();
    require(calls == QList<qint64> { 0 } && run.waiting() == QStringList { "film" }, "the first attempt waits");
    if (reason == RetryCase::StaysAway) {
        for (int i = 0; i < 9; ++i)
            tick();
        require(calls
                    == QList<qint64> { 0, 10'000, 30'000, 70'000, 150'000, 310'000, 630'000, 1'270'000, 2'170'000,
                        3'070'000 }
                && !run.waiting().isEmpty(),
            "an account that stays away is asked ever less often, down to every 15 minutes");
        return;
    }
    ms = 5000;
    server.batchError.clear();
    emit run.hub->sourceAvailable(run.account);
    idle();
    require(calls.size() == 1 && timer.interval() == 5000, "a single early request plans the remaining five seconds");
    tick();
    require(calls == QList<qint64> { 0, 10000 } && run.waiting().isEmpty() && timer.interval() == 15 * kMinuteMs,
        "the play goes without another read and the usual timer resumes");
}

void catalogueRetry(bool recovering)
{
    QTemporaryDir directory;
    Server server;
    int calls = 0;
    server.pastPlays = [&](const QJsonArray&) {
        ++calls;
        return QJsonArray { "later" };
    };
    Run run(directory, server);
    run.waitForStartup();
    if (recovering) {
        // A successful library read also announces that a failed account is available again.
        server.refuses["libraries"] = 500;
        for (int attempt = 0; attempt < 2; ++attempt) {
            try {
                QCoro::waitFor(run.hub->call(run.account, "libraries"));
                require(false, "the library request should fail");
            } catch (const std::exception& error) {
                require(QByteArray(error.what()) == "http_500", "the account went away");
            }
        }
        require(run.registry->phase(run.account) == AccountPhase::Failed, "the next read will recover the account");
        server.refuses.clear();
    }
    run.outbox().add(run.at("film", 30, now()));
    QCoro::waitFor(run.hub->call(run.account, "libraries"));
    require(SpoolTests::waitForEvent([&] { return calls == 1; }, 3000), "a library read starts a send for its account");
    waitUntil([&] { return !run.hub->inFlightRequests(); }, "the first send finishes");
    QCoro::waitFor(run.hub->call(run.account, "libraries"));
    require(!SpoolTests::waitForEvent([&] { return calls > 1; }, 250), "another read does not retry immediately");
}

void sharedPlay()
{
    QTemporaryDir directory;
    Server server;
    QStringList sent;
    server.pastPlays = [&](const QJsonArray& plays) {
        QJsonArray results;
        for (const auto& play : plays) {
            sent.append(play.toObject()["itemId"].toString());
            results.append("applied");
        }
        return results;
    };
    Run first(directory, server);
    first.waitForSavedSignIn();
    QStringList settled;
    QObject::connect(&first.outbox(), &PlayOutbox::settled, [&](const QString& id) { settled.append(id); });
    first.outbox().add(first.at("shared", 30, now()));
    require(first.waiting() == QStringList { "shared" }, "the play is saved before the second window opens");
    server.onRequest = [&](const QString& what) {
        if (what.startsWith("pastPlays:")) {
            server.onRequest = {};
            first.outbox().add(first.at("next", 40, now()));
            first.outbox().send();
        }
    };
    Run second(directory, server);
    waitUntil([&] { return !second.waiting().contains("shared"); }, "the second window settles the play");
    require(SpoolTests::waitForEvent([&] { return sent.contains("next"); }, 7000),
        "the first window retries its own play within seconds without another trigger");
    waitUntil([&] { return first.waiting().isEmpty(); }, "the first window can still send a new play");
    require(sent == QStringList { "shared", "next" } && server.writes.empty(),
        "the other window sends it neither during the call nor afterwards");
    require(settled == QStringList { first.id("shared"), first.id("next") },
        "the first window releases both plays for a library refresh");
}

void anotherListen()
{
    QTemporaryDir directory;
    Server server;
    QString origin;
    {
        Run first(directory, server);
        first.waitForSavedSignIn();
        origin = first.id("song");
    }
    download(directory, { { origin } }, "Audio");
    Run run(directory, server);
    const QString id = run.downloads->offlineItemId(run.downloads->statusFor(origin).value("id").toString());
    const auto song = QCoro::waitFor(run.hub->fetchItemDetails(id));
    const auto session = QCoro::waitFor(run.hub->playback()->resolvePlayback(song, false));
    server.items["song"] = { 0, true, now() - kMinuteMs };
    auto *reporter = run.player->reporter();
    qint64 played = 0;
    QObject::connect(
        reporter, &PlaybackReporter::reached, reporter, [&](const PastPlay& play) { played = play.deviceAtMs; });
    run.outbox().setHeld(true);
    reporter->start(session, 1, 100, false);
    reporter->reportProgress(30 * kSecond, false, 1, 100, false);
    require(run.waiting().isEmpty(), "a song leaves no checkpoint");
    reporter->stop(60 * kSecond, false, 1, true);
    waitUntil(
        [&] { return run.waiting() == QStringList { "song" }; }, "a finished downloaded song waits for its source");
    require(played > 0, "the listen has a date");
    run.outbox().setHeld(false);
    run.backUntil([&] { return run.waiting().isEmpty(); }, "the song settles");
    require(server.dates["played:song"] == QList<QString> { QString::number(played) }
            && server.writes == QStringList { "played:song" },
        "a song heard before gets another dated play with no position");
}

void newerStays()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    MovieGridModel page(run.hub->itemStates());
    page.setMovies(QCoro::waitFor(run.hub->fetchItemsByIds({ run.id("newer") })));
    const qint64 played = now() - 60 * kMinuteMs;
    server.items["newer"] = { 50 * kSecond, false, played + kMinuteMs };
    server.items["older"] = { 5 * kSecond, false, played - kMinuteMs };
    run.outbox().add(run.at("newer", 30, played));
    run.outbox().add(run.at("older", 30, played));
    run.outbox().add(run.at("watched", 59, played, true));
    // The later play of an item is the one that counts.
    run.outbox().add(run.at("twice", 40, played, true));
    run.outbox().add(run.at("twice", 20, played + kMinuteMs));
    run.backUntil([&] { return run.waiting().isEmpty(); }, "all of them are settled");
    require(server.dates["played:watched"] == QList<QString> { QString::number(played) },
        "a queued automatic mark keeps the original play date");
    require(server.writes == QStringList { "position:older", "played:watched", "position:twice" },
        "oldest first, and nothing for the film watched further elsewhere");
    require(server.items["newer"].position == 50 * kSecond && server.items["older"].position == 30 * kSecond
            && server.items["watched"].played && server.items["twice"].position == 20 * kSecond,
        "the server holds the newest of both");
    waitUntil([&] { return page.movies().front().resumeTicks == 50 * kSecond; }, "a page shows what the server holds");
}

// This device's clock is a day ahead or behind: the server's Date says so.
void wrongClocks()
{
    {
        QTemporaryDir directory;
        Server server;
        Run run(directory, server);
        const auto played = now() - kMinuteMs;
        server.items["slow-clock"] = { 5 * kSecond, false, played - 1000 };
        run.outbox().add(run.at("slow-clock", 30, played));
        run.backUntil([&] { return run.waiting().isEmpty(); }, "the offline play settles");
        require(server.writes == QStringList { "position:slow-clock" },
            "a delayed body does not make an older server position win");
    }
    for (const qint64 server_ahead : { -kDayMs, kDayMs }) {
        QTemporaryDir directory;
        Server server;
        server.clockMs = server_ahead;
        Run run(directory, server);
        try {
            QCoro::waitFor(run.hub->fetchSourceItems({ run.id("any") }));
        } catch (const std::exception&) {
            require(false, "the server answers");
        }
        const qint64 played = now() - 60 * kMinuteMs;
        server.items["newer"] = { 50 * kSecond, false, played + server_ahead + 5 * kMinuteMs };
        server.items["older"] = { 5 * kSecond, false, played + server_ahead - 5 * kMinuteMs };
        run.outbox().add(run.at("newer", 30, played));
        run.outbox().add(run.at("older", 30, played));
        run.backUntil([&] { return run.waiting().isEmpty(); }, "both are settled");
        require(server.writes == QStringList { "position:older" }, "times are compared by the server's clock");
    }
    // A time that cannot be right gives way to anything the server holds.
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    server.items["held"] = { 50 * kSecond, false, now() - 300 * kDayMs };
    run.outbox().add(run.at("held", 30, 1000));
    run.outbox().add(run.at("free", 30, 1000));
    run.backUntil([&] { return run.waiting().isEmpty(); }, "both are settled");
    require(server.writes == QStringList { "position:free" }, "only the film nobody has played is told");
}

void refusedReads(bool dated)
{
    for (const QString scenario : { "deleted", "several", "forbidden", "bad", "invalid", "proxy", "login", "changed",
             "alone", "deniedAgain", "healthy" }) {
        QTemporaryDir directory;
        Server server;
        QStringList reads, sent;
        if (dated) {
            server.pastPlays = [&](const QJsonArray& plays) {
                QJsonArray answers;
                for (const auto& play : plays) {
                    sent.append(play.toObject()["itemId"].toString());
                    answers.append("applied");
                }
                return answers;
            };
        }
        qint64 ms = 0;
        Run run(directory, server);
        run.waitForStartup();
        auto& box = run.outbox();
        PlayOutboxTestAccess::clock(box, ms);
        QStringList titles { "a", "b", "c", "d", "e" };
        if (scenario == "deleted" || scenario == "forbidden" || scenario == "bad" || scenario == "invalid"
            || scenario == "deniedAgain") {
            titles = { "a", "b", "c" };
            server.refuses["item:a"] = scenario == "bad" ? 400
                : scenario == "invalid"                  ? 422
                : scenario == "forbidden"                ? 403
                                                         : 404;
        } else if (scenario == "several") {
            for (const auto id : { "a", "b", "c", "d" })
                server.refuses[QString("item:") + id] = 410;
        } else if (scenario == "alone") {
            titles = { "a" };
            server.refuses["item"] = 404;
        } else if (scenario != "changed" && scenario != "healthy") {
            server.refuses["item"] = scenario == "login" ? 403 : 404;
        }
        server.onRequest = [&](const QString& what) {
            if (what.startsWith("item:")) {
                reads.append(what.mid(5));
                if (scenario == "deniedAgain" && reads.size() == 1)
                    server.refuses["item:a"] = 403;
                if (scenario == "changed" && reads.size() == 1)
                    server.refuses["item"] = 404;
            } else if (what.startsWith("position:"))
                sent.append(what.mid(9));
        };
        const auto send = [&] {
            box.send();
            waitUntil([&] { return !PlayOutboxTestAccess::sending(box); }, "the round finishes");
        };
        const auto at = now() - kMinuteMs;
        for (const auto& id : titles)
            box.add(run.at(id, 30, at + titles.indexOf(id)), 0, dated);
        box.setHeld(false); // release the last checkpoint's lock
        send();
        if (scenario == "healthy") {
            require(reads == titles && sent == titles && run.waiting().isEmpty(), "healthy reads need no probes");
            continue;
        }
        if (scenario == "deleted") {
            require(reads == QStringList { "a", "b", "a", "c" } && sent == QStringList { "b", "c" }
                    && run.waiting().isEmpty(),
                "a missing title is checked again immediately after another answers");
            continue;
        }
        if (scenario == "forbidden" || scenario == "bad" || scenario == "invalid" || scenario == "deniedAgain") {
            require(sent == QStringList { "b", "c" } && run.waiting() == QStringList { "a" },
                "a forbidden title stays without blocking the rest");
        } else if (scenario == "alone") {
            ms += 10'000;
            send();
            ms += 10'000;
            send();
            require(reads.size() == 2 && run.waiting() == titles, "a lone refusal waits with growing pauses");
        } else {
            const bool changed = scenario == "changed";
            send();
            require(reads.size() == (changed ? 4 : 3) && (changed || sent.isEmpty()),
                "three consecutive refusals pause the account");
            require(run.waiting().size() + sent.size() == titles.size(), "no play is lost when a proxy takes over");
            if (scenario == "several") {
                ms += kMinuteMs;
                send();
                require(sent == QStringList { "e" } && reads.at(3) == "d" && reads.at(4) == "e"
                        && run.waiting() == QStringList { "a", "b", "c" },
                    "refused titles move behind untried ones");
                continue;
            }
        }
        server.refuses.clear();
        ms += kMinuteMs;
        send();
        sent.sort();
        require(sent == titles && run.waiting().isEmpty(), "every saved play arrives once the server is back");
    }
}

void errorKinds()
{
    QTemporaryDir directory;
    Server server;
    qint64 ms = 0;
    Run run(directory, server);
    PlayOutboxTestAccess::clock(run.outbox(), ms);
    for (const int status : { 403, 404, 410 }) {
        server.refuses = { { "item", status } };
        int reads = 0;
        server.onRequest = [&](const QString& what) { reads += what.startsWith("item:"); };
        for (const auto id : { "one", "two" })
            run.outbox().add(run.at(id, 30, now() - kMinuteMs));
        const auto send = [&] {
            run.outbox().send();
            waitUntil([&] { return !PlayOutboxTestAccess::sending(run.outbox()); }, "the send finishes");
        };
        send();
        send();
        require(reads == 2 && run.waiting().size() == 2, "unconfirmed refusals wait for the next round");
        server.onRequest = {};
        server.refuses = { { "position", status } };
        server.writes.clear();
        ms += kMinuteMs;
        send();
        require(server.writes.size() == 2 && run.waiting().isEmpty(), "only a refused write ends each play");
    }
    for (const int status : { 500, 503, 429 }) {
        ms += kMinuteMs;
        server.refuses = { { "position", status } };
        const auto before = server.writes.size();
        run.outbox().add(run.at("m1", 30, now() - kMinuteMs));
        run.backUntil([&] { return server.writes.size() > before; }, "the server is asked");
        SpoolTests::waitForEvent([] { return false; }, 100);
        require(run.waiting() == QStringList { "m1" }, "what may pass is kept");
    }
    server.refuses = {};
    ms += kMinuteMs;
    run.backUntil([&] { return run.waiting().isEmpty(); }, "and is told later");
    require(server.items["m1"].position == 30 * kSecond && !run.errorToasts, "without a notice in between");
}

PastPlay::Known known(qint64 position, std::optional<bool> played = false, qint64 playedAtMs = 0)
{
    return { played, position * kSecond, playedAtMs ? dateOf(playedAtMs) : QString() };
}

// What a play began from decides, and in doubt the server is right.
void handWins()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    const qint64 played = now() - 60 * kMinuteMs;
    const qint64 before = played - kDayMs;
    const auto add
        = [&](const QString& id, const Server::Item& holds, const PastPlay::Known& began, bool ended = false) {
              server.items[id] = holds;
              PastPlay play = run.at(id, ended ? 58 : 30, played, ended);
              play.known = began;
              run.outbox().add(play);
          };
    // Marks and cleared positions leave the date as it was, or there is none.
    add("unwatched", { 0, false, before }, known(10, false, before));
    add("watched", { 0, true, before }, known(10, false, before));
    add("unmarked", { 0, false, before }, known(0, true, before), true);
    add("episode", { 45 * kSecond }, known(15));
    add("unknown", { 45 * kSecond }, {});
    add("unknownWatched", { 0, true }, {});
    // Nothing happened there, or an older play on another device.
    add("same", { 15 * kSecond }, known(15));
    add("sameDate", { 10 * kSecond, false, before }, known(10, false, before));
    add("rewatched", { 0, true, before }, known(0, true, before));
    add("between", { 20 * kSecond, false, played - kMinuteMs }, known(10, false, before));
    add("untouched", {}, {});
    // A source may save the last reports of a play late. Without one, as for a
    // download, somebody went back there.
    add("late", { 12 * kSecond }, known(25, std::nullopt));
    add("rewound", { 12 * kSecond }, known(25));
    server.runtime = 6000 * kSecond;
    server.items["back"] = { 1000 * kSecond };
    run.outbox().add({ run.id("back"), played, 3000 * kSecond, server.runtime, false, known(2000, std::nullopt) });
    run.backUntil([&] { return run.waiting().isEmpty(); }, "all of them are settled");
    require(server.writes
            == QStringList { "position:same", "position:sameDate", "position:rewatched", "position:between",
                "position:untouched", "position:late" },
        "only what nobody changed since is told");
}

// What is done here while the server is being asked comes last.
void editsMeanwhile()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    const auto once = [&](const QString& request, const std::function<void()>& act) {
        server.onRequest = [&server, request, act](const QString& what) {
            if (what == request) {
                server.onRequest = {};
                act();
            }
        };
    };
    const auto idle
        = [&] { waitUntil([&] { return !PlayOutboxTestAccess::sending(run.outbox()); }, "the pass is over"); };
    once("item:m1", [&] { run.app->itemState()->setPlayed(run.id("m1"), true); });
    run.outbox().add(run.at("m1", 30, now()));
    run.outbox().send();
    waitUntil([&] { return run.waiting().isEmpty() && !run.app->itemState()->writesPending(); }, "both are settled");
    require(server.writes == QStringList { "played:m1" }, "a mark made during the look at the item replaces the play");

    once("position:m2", [&] { run.app->itemState()->setPlayed(run.id("m2"), true); });
    run.outbox().add(run.at("m2", 30, now()));
    run.outbox().send();
    waitUntil([&] { return run.waiting().isEmpty() && !run.app->itemState()->writesPending(); }, "both are settled");
    require(server.items["m2"].played, "one made during the write follows it");

    server.writes.clear();
    once("item:m3", [&] { run.outbox().setHeld(true); });
    run.outbox().add(run.at("m3", 30, now()));
    run.outbox().add(run.at("m4", 30, now()));
    run.outbox().send();
    idle();
    require(
        server.writes.isEmpty() && run.waiting() == QStringList { "m3", "m4" }, "a play that starts ends the round");
    // The account goes as the write is out: nobody knows whether it arrived.
    once("position:m3", [&] { run.app->itemState()->holdAccount(run.account); });
    run.outbox().setHeld(false);
    waitUntil([&] { return server.writes.contains("position:m3"); }, "the next round starts");
    idle();
    require(run.waiting().contains("m3"), "a write that was dropped keeps its play");

    // Another device plays on before the source is back.
    const auto comesBack = [&](const QString& item) {
        server.items[item] = { 45 * kSecond, false, now() + 5000 };
        server.writes.clear();
        emit run.hub->sourceAvailable(run.account);
        waitUntil([&] { return run.waiting().isEmpty() && !run.app->itemState()->writesPending(); },
            "what waits is looked at at once, not only with the timer");
        require(!server.writes.contains("position:" + item), "and the other device's position stays");
    };
    comesBack("m3");
    once("item:m5", [&] { run.app->itemState()->holdAccount(run.account); });
    run.outbox().add(run.at("m5", 30, now()));
    run.outbox().send();
    idle();
    require(run.waiting() == QStringList { "m5" }, "an answer that comes while it is away is too old to act on");
    comesBack("m5");
}

// The mark of a film that ended is refused, and so is the edit made meanwhile.
void editAfterTheEnd()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    server.refuses = { { "played", 503 } };
    server.onRequest = [&](const QString& what) {
        if (what == "played:m1") {
            server.onRequest = {};
            server.refuses["played"] = 403;
            run.app->itemState()->setPlayed(run.id("m1"), false);
        }
    };
    run.watch(run.id("m1"), 57);
    waitUntil([&] { return server.writes.count("played:m1") == 2; }, "both marks are sent");
    waitUntil([&] { return !run.app->itemState()->writesPending(); }, "and answered");
    require(run.waiting().isEmpty(), "a mark that was taken back is not kept");
}

void askedMeanwhile()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    server.onRequest = [&](const QString&) {
        server.onRequest = {};
        run.outbox().add(run.at("m2", 30, now()));
        run.outbox().send();
    };
    run.outbox().add(run.at("m1", 30, now()));
    run.outbox().send();
    waitUntil([&] { return run.waiting().isEmpty(); }, "what is asked for during a round follows it at once");
}

void signedOut()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    server.refuses = { { "item", 401 } };
    run.outbox().add(run.at("m1", 30, now()));
    run.backUntil([&] { return run.hub->signInExpired(run.account); }, "the sign-in has expired");
    server.refuses = {};
    int asked = 0;
    server.onRequest = [&](const QString& what) { asked += what.startsWith("item"); };
    const qint64 until = now() + 200;
    waitUntil(
        [&] {
            emit run.hub->sourceAvailable(run.account);
            return now() > until;
        },
        "time passes");
    require(asked == 0 && run.waiting() == QStringList { "m1" }, "its server is left alone");
    server.onRequest = {};
    require(run.signIn(server) == run.account, "the same account signs in again");
    waitUntil([&] { return run.waiting().isEmpty(); }, "and is told");
    require(server.items["m1"].position == 30 * kSecond, "what waited");

    // A play grows too old while Spool stays open.
    run.outbox().setHeld(true);
    run.outbox().add(run.at("old", 30, now() - 30 * kDayMs + 300));
    require(run.waiting() == QStringList { "old" }, "a play of nearly a month ago waits");
    SpoolTests::waitForEvent([] { return false; }, 400);
    server.onRequest = [&](const QString& what) { asked += what.startsWith("item:old"); };
    run.outbox().setHeld(false);
    SpoolTests::waitForEvent([] { return false; }, 100);
    require(asked == 0, "and is dropped before the next round");
    require(run.waiting().isEmpty(), "an expired play is also removed from disk");
}

void bounds()
{
    QTemporaryDir directory;
    Server server;
    server.away = true;
    Run run(directory, server);
    run.outbox().add(run.at("old", 30, now() - 31 * kDayMs));
    run.outbox().add(run.at("start", 2, now()));
    for (int i = 0; i < 501; ++i)
        run.outbox().add(run.at("m" + QString::number(i), 30, now() - 1000 + i));
    const auto waiting = run.waiting();
    require(waiting.size() == 500 && !waiting.contains("old") && !waiting.contains("start") && !waiting.contains("m0"),
        "the newest five hundred of a month are kept");
    for (int i = 0; i < 40; ++i) {
        auto song = run.at("song" + QString::number(i), 0, now() + i - 500, true);
        song.song = true;
        run.outbox().add(song);
    }
    require(run.waiting() == waiting, "songs never push out a film");
}

// A podcast that its source calls Audio is played on a plane.
void podcast()
{
    QTemporaryDir directory;
    Server server;
    server.runtime = 3 * 3600 * kSecond;
    Run run(directory, server);
    server.away = true;
    auto play = run.at("song", 6000, now() - kMinuteMs);
    play.runtimeTicks = server.runtime;
    run.outbox().add(play);
    require(run.waiting() == QStringList { "song" }, "its place waits for the server");
    server.away = false;
    run.backUntil([&] { return run.waiting().isEmpty(); }, "the server is back");
    require(server.items["song"].position == 6000 * kSecond && !server.items["song"].played,
        "and gets the place of a long podcast");
}

// The viewer watched the longer cut, whose end the server's length does not reach.
void longerCut()
{
    QTemporaryDir directory;
    Server server;
    server.away = true;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        const auto add = [&](const QString& id, const Server::Item& holds, qint64 known, bool checkpoint) {
            server.items[id] = holds;
            auto play = run.at(id, 75, now() - kMinuteMs);
            play.runtimeTicks = 90 * kSecond;
            if (known)
                play.known.resumeTicks = known * kSecond;
            run.outbox().add(play, 1, checkpoint);
        };
        add("further", { 80 * kSecond }, 0, false);
        add("behind", { 70 * kSecond }, 70, false);
        add("ahead", { 80 * kSecond }, 5, true);
        require(run.waiting().size() == 3, "all three places reached disk");
    }
    server.away = false;
    Run next(directory, server);
    next.backUntil([&] { return next.waiting().isEmpty(); }, "the places settle");
    require(server.writes == QStringList { "position:behind" } && server.items["behind"].position == 75 * kSecond,
        "a place further into the longer cut stays, an earlier one moves on");
}

// The connection ends in the middle of a chapter.
void audiobook()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    PlaybackSession book;
    book.itemId = run.id("book");
    book.itemType = "AudioBook";
    book.runtimeTicks = 60 * kSecond;
    auto *reporter = run.player->reporter();
    reporter->start(book, 1, 100, false);
    reporter->reportProgress(20 * kSecond, false, 1, 100, false);
    waitUntil([&] { return server.items["book"].position == 20 * kSecond; }, "the server has the first place");
    server.away = true;
    reporter->reportProgress(40 * kSecond, false, 1, 100, false, "seek");
    reporter->stop(45 * kSecond, false);
    require(run.waiting() == QStringList { "book" }, "the place in an audiobook waits for the server");
    waitUntil([&] { return !reporter->holdsStop(book.itemId); }, "the stop is given up");
    server.away = false;
    run.backUntil([&] { return run.waiting().isEmpty(); }, "the server is back");
    require(server.items["book"].position == 45 * kSecond && !server.items["book"].played, "and gets it");
}

// Two episodes in one file, whose start only names the first.
void doubleEpisode()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    auto *state = run.app->findChild<UserItemStateController *>();
    MovieItem item;
    item.id = run.id("e1");
    item.itemType = "Movie";
    item.coveredItemIds = { run.id("e1"), run.id("e2") };
    const auto at = now() - kMinuteMs;
    state->recordPlaybackStopped(item, item.id, 60 * kSecond, true, {}, 1);
    state->persistPlaybackWatched(item.id, 1, at, true);
    waitUntil([&] { return server.items["e1"].played && server.items["e2"].played; }, "both are marked");
    require(server.dates["played:e1"] == QList<QString> { "manual" }
            && server.dates["played:e2"] == QList<QString> { QString::number(at) },
        "the second is a dated play, since its start was never told");
}

void accountLeaves()
{
    QTemporaryDir directory;
    Server server;
    server.away = true;
    Run run(directory, server);
    run.outbox().add(run.at("m1", 30, now()));
    require(run.waiting() == QStringList { "m1" }, "a play waits");
    run.app->itemState()->setFavorite(run.id("m1"), true);
    waitUntil([&] { return run.waiting() == QStringList { "m1", "m1" }; }, "a heart waits alongside the play");
    // The accounts and the plays are one commit: no reader sees one without the other.
    auto db = QSqlDatabase::addDatabase("QSQLITE", "witness");
    db.setDatabaseName(directory.filePath("state.sqlite"));
    require(db.open(), "the state database opens");
    require(QSqlQuery(db).exec("CREATE TABLE witness (plays TEXT)")
            && QSqlQuery(db).exec("CREATE TRIGGER seen AFTER UPDATE ON kv WHEN new.key = 'providers/accounts/2' "
                                  "BEGIN INSERT INTO witness SELECT 'accounts'; END")
            && QSqlQuery(db).exec("CREATE TRIGGER refuse BEFORE UPDATE ON kv WHEN new.key = 'playback/outbox/1' "
                                  "BEGIN SELECT RAISE(ABORT, 'refused'); END"),
        "the plays cannot be changed");
    run.registry->removeAccount(run.account);
    waitUntil([&] { return !run.registry->removingAccount(run.account); }, "the removal is answered");
    {
        QSqlQuery count(db);
        require(count.exec("SELECT COUNT(*) FROM witness") && count.next() && count.value(0).toInt() == 0
                && run.registry->accountSaved(run.account) && run.waiting() == QStringList { "m1", "m1" },
            "without its plays and marks going, the account stays");
    }
    require(QSqlQuery(db).exec("DROP TRIGGER refuse"), "they can be again");
    int removed = 0;
    QObject::connect(run.registry.get(), &ProviderRegistry::accountRemoved, [&] { ++removed; });
    run.registry->removeAccount(run.account);
    waitUntil([&] { return removed == 1; }, "the account is removed");
    require(run.waiting().isEmpty(), "with its plays");
    run.account = run.signIn(server);
    run.outbox().add(run.at("m2", 30, now()));
    require(run.waiting() == QStringList { "m2" }, "and the next play does not bring them back");
    db = {};
    QSqlDatabase::removeDatabase("witness");
}

void removedInAnotherWindow()
{
    QTemporaryDir directory;
    Server server;
    server.away = true;
    Run first(directory, server);
    first.waitForSavedSignIn();
    Run second(directory, server);
    second.outbox().setHeld(true);
    QPointer<ProviderUiContext> login
        = qobject_cast<ProviderUiContext *>(second.registry->beginSetup("fixture.outbox", second.account, "reconnect"));
    require(login && !login->closed(), "the second window is signing back in");
    second.outbox().add(second.at("film", 30, now()));
    require(!PlayOutboxTestAccess::empty(second.outbox()) && second.waiting() == QStringList { "film" },
        "the other window holds a saved play");
    first.registry->removeAccount(first.account);
    waitUntil([&] { return !first.registry->accountSaved(first.account); }, "the removal commits");
    require(first.waiting().isEmpty(), "the removal clears the saved play");
    waitUntil([&] { return PlayOutboxTestAccess::empty(second.outbox()); },
        "the waiting play leaves the other window without a send");
    require((!login || login->closed()) && !second.registry->beginSetup("fixture.outbox", second.account, "reconnect"),
        "a removed account cannot be offered for sign-in again");
}

// A second window saves its list of accounts over this one's.
void unknownAccount()
{
    QTemporaryDir directory;
    Server server;
    server.away = true;
    {
        Run run(directory, server);
        run.outbox().add(run.at("m1", 30, now()));
        auto saved
            = QJsonDocument::fromJson(QCoro::waitFor(run.database.loadSettingAsync(PlayOutboxKey)).toUtf8()).object();
        auto row = saved.value(run.account).toArray()[0].toObject();
        row.insert("itemId", "theirs");
        saved.insert(QUuid::createUuid().toString(QUuid::WithoutBraces), QJsonArray { row });
        run.database.saveSetting(PlayOutboxKey, QString::fromUtf8(QJsonDocument(saved).toJson()));
    }
    Run run(directory, server);
    run.outbox().add(run.at("m2", 30, now()));
    const auto waiting = run.waiting();
    require(waiting.size() == 3 && waiting.contains("theirs"),
        "the plays of an account that is only missing from the list stay");
    int removed = 0;
    QObject::connect(run.registry.get(), &ProviderRegistry::accountRemoved, [&] { ++removed; });
    run.registry->removeAccount(run.account);
    waitUntil([&] { return removed == 1; }, "the other account is removed");
    // Whatever is saved next, it is with what is held here.
    run.account = run.signIn(server);
    run.outbox().add(run.at("m3", 30, now()));
    const auto left = run.waiting();
    require(left.size() == 2 && left.contains("theirs") && left.contains("m3"), "only that one takes its plays along");
}

// Two open windows over one folder, each with plays of its own.
void twoWindows()
{
    QTemporaryDir directory;
    Server server;
    server.away = true;
    const qint64 start = now() - kMinuteMs;
    {
        Run first(directory, server);
        first.outbox().add(first.at("known", 30, start));
        first.outbox().add(first.at("again", 10, start));
        first.waitForSavedSignIn();
        Run second(directory, server);
        second.outbox().setHeld(true);
        first.outbox().add(first.at("m1", 30, start));
        second.outbox().add(second.at("m2", 30, start));
        const auto waiting = [&] {
            second.database.flush();
            QStringList ids = first.waiting();
            ids.sort(); // each window saves in its own time
            return ids;
        };
        require(waiting() == QStringList { "again", "known", "m1", "m2" }, "both windows' plays are saved");

        const auto savedAt = [&](const QString& raw) {
            second.database.flush();
            const auto saved = QCoro::waitFor(first.database.loadSettingAsync(PlayOutboxKey));
            for (const auto& row : QJsonDocument::fromJson(saved.toUtf8()).object().value(first.account).toArray()) {
                if (row.toObject().value("itemId") == raw)
                    return row.toObject().value("deviceAt").toInteger();
            }
            return qint64(0);
        };
        first.outbox().add(first.at("both", 40, start + 2));
        second.outbox().add(second.at("both", 20, start + 1));
        require(savedAt("both") == start + 2, "the newer play of a film stays, though the older is saved later");
        first.outbox().add(first.at("again", 20, start + 1));
        second.outbox().remove(second.id("again"));
        require(savedAt("again") == start + 1, "a window that is done with an older play leaves the newer one");

        server.onRequest = [&](const QString& what) {
            if (what == "position:known")
                second.outbox().add(second.at("m3", 30, start));
        };
        server.away = false;
        first.backUntil([&] { return server.items.contains("m1") && server.items.contains("again"); }, "one sends");
        waitUntil([&] { return waiting() == QStringList { "m2", "m3" }; },
            "what it sent goes, and what the other saved meanwhile stays");
        second.outbox().add(second.at("m4", 30, start));
        require(waiting() == QStringList { "m2", "m3", "m4" }, "nor does the other bring back what was sent");
        server.onRequest = {};
    }
    Run run(directory, server);
    waitUntil([&] { return run.waiting().isEmpty(); }, "the next start sends the rest");
    require(server.items["m2"].position == 30 * kSecond && server.items["m3"].position == 30 * kSecond
            && server.items["m4"].position == 30 * kSecond && server.items["both"].position == 40 * kSecond,
        "and the server holds each");
}

void marksByHand()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    server.refuses["played"] = 403;
    run.app->itemState()->setPlayed(run.id("m1"), true);
    waitUntil([&] { return !run.app->itemState()->writesPending(); }, "the server refuses the mark");
    server.refuses.clear();
    server.writes.clear();
    require(run.waiting().isEmpty() && run.errorToasts == 1, "with a message, and is not kept");
    run.outbox().setHeld(true);
    run.outbox().add(run.at("m1", 30, now()));
    run.app->itemState()->setPlayed(run.id("m1"), true);
    waitUntil([&] { return run.waiting().isEmpty(); }, "a mark that lands is newer than a play that waits");
    run.outbox().setHeld(false);
    SpoolTests::waitForEvent([] { return false; }, 100);
    require(server.dates["played:m1"].last() == "manual", "a mark made by hand has no date");
    require(server.items["m1"].played && server.writes == QStringList { "played:m1" }, "which is not told any more");
}

// Spool is closed while the last report is still out.
void quitting(QGuiApplication& application)
{
    QTemporaryDir directory;
    Server server;
    {
        Run run(directory, server);
        server.items["m1"] = { 10 * kSecond };
        run.watchSome(run.id("m1"));
        server.away = true;
        run.player->stop();
        require(run.waiting() == QStringList { "m1" }, "a report that is still out is kept");
        run.quit();
    }
    server.away = false;
    {
        Run run(directory, server);
        waitUntil([&] { return run.waiting().isEmpty(); }, "the next start tells it");
        require(server.items["m1"].position >= 29 * kSecond, "at the right place");
        run.watchSome(run.id("m2"));
        run.player->stop();
        waitUntil([&] { return server.writes.contains("stop:m2"); }, "a report gets through after all");
        waitUntil([&] { return run.waiting().isEmpty(); }, "and is not told twice");
        // While the reporter tries again, nobody else tells the server.
        server.refuses = { { "stop", 503 } };
        server.items["m3"] = { 10 * kSecond }; // The position watchSome starts from.
        run.watchSome(run.id("m3"));
        run.player->stop();
        emit application.applicationStateChanged(Qt::ApplicationHidden);
        waitUntil([&] { return server.writes.contains("stop:m3"); }, "a stop is refused");
        const qint64 until = now() + 300;
        waitUntil(
            [&] {
                emit run.hub->sourceAvailable(run.account);
                return now() > until;
            },
            "time passes");
        require(!server.writes.contains("position:m3") && run.waiting() == QStringList { "m3" },
            "a play the reporter still has is only kept");
        server.refuses = {};
        run.backUntil([&] { return run.waiting().isEmpty(); }, "until it is told");
        require(server.items["m3"].position >= 29 * kSecond, "once");
        run.watch(run.id("online"), 57);
        waitUntil([&] { return server.writes.contains("played:online"); }, "the online film ends");
        require(server.dates.contains("start:online") && server.dates["played:online"].first() == "manual",
            "a delivered start already counted the play");
        // Watched to its end, and the server refuses only for now. It has the
        // stop already, which is older than the mark.
        server.refuses = { { "played", 503 } };
        server.items["m5"].dated = false;
        server.onRequest = [&](const QString& what) {
            if (what == "stop:m4")
                SpoolTests::waitForEvent([] { return false; }, 2500);
        };
        for (const QString film : { "m4", "m5", "m6" }) {
            if (film == "m6")
                server.refuses.insert("start", 503);
            run.watch(run.id(film), 57);
            waitUntil([&] { return server.writes.contains("played:" + film); }, "a film ends");
            waitUntil([&] { return run.waiting().contains(film); }, "its watched mark waits");
            require(
                server.writes.contains("stop:" + film) && !server.items[film].played, "the server has the stop alone");
        }
        server.refuses.remove("start");
        server.items["song"].dated = false;
        PlaybackSession song;
        song.itemId = run.id("song");
        song.itemType = "Audio";
        song.runtimeTicks = 60 * kSecond;
        auto *reporter = run.player->reporter();
        reporter->start(song, 1, 100, false);
        reporter->reportProgress(10 * kSecond, false, 1, 100, false);
        waitUntil([&] { return server.dates.contains("progress:song"); }, "the server accepted the song start");
        server.away = true;
        reporter->stop(song.runtimeTicks, false, 1, true);
        waitUntil([&] { return run.waiting().contains("song"); }, "the song ends offline");
        require(!run.errorToasts, "without a notice");
        run.quit();
    }
    server.away = false;
    server.refuses = {};
    Run run(directory, server);
    waitUntil([&] { return run.waiting().isEmpty(); }, "the next start settles it");
    require(server.dates["played:song"] == QList<QString> { "manual" } && !server.writes.contains("position:song"),
        "the song already counted at its start has neither a dated mark nor a place after restarting");
    for (const QString film : { "m4", "m5", "m6" }) {
        const auto stops = server.dates.value("stop:" + film);
        const auto marks = server.dates.value("played:" + film);
        require(!stops.isEmpty() && stops.first().toLongLong() > 0 && marks.size() >= 2
                && std::ranges::all_of(marks,
                    [&](const auto& date) {
                        return date == (film == "m6" ? stops.first() : QStringLiteral("manual"));
                    }),
            "only a missing start needs the same dated mark through refusal and restart");
    }
    require(server.items["m4"].played && server.items["m5"].played, "and the server holds both as watched");
}

// A running report has no stop. Only what reached disk can survive.
void interruptedStream()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.outbox().setHeld(true);
    PlaybackSession film;
    film.itemId = run.id("m1");
    film.itemType = "Movie";
    film.runtimeTicks = 60 * kSecond;
    auto *reporter = run.player->reporter();
    reporter->start(film, 1, 100, false);
    reporter->reportProgress(20 * kSecond, false, 1, 100, false);
    waitUntil([&] { return server.items["m1"].position == 20 * kSecond; }, "the server has the first tick");
    require(run.waiting() == QStringList { "m1" }, "a playing stream has a checkpoint even after a reply");
    server.refuses["progress"] = 503;
    reporter->reportProgress(40 * kSecond, false, 1, 100, false, "seek");
    const auto saved = [&] {
        const auto value = QCoro::waitFor(run.database.loadSettingAsync(PlayOutboxKey));
        const auto rows = QJsonDocument::fromJson(value.toUtf8()).object().value(run.account).toArray();
        return rows.size() == 1 ? rows[0].toObject().value("positionTicks").toInteger() : 0;
    };
    require(saved() == 40 * kSecond, "a seek replaces the tick");
    reporter->reportProgress(45 * kSecond, true, 1, 100, false, "pause");
    require(saved() == 45 * kSecond, "a pause replaces the seek");
    reporter->reportProgress(0, false, 1, 100, false, "seek");
    require(run.waiting().isEmpty(), "going back to the start gives the place up");
}

// What someone did at the server after Spool was killed stays.
void interruptedGivesWay()
{
    QTemporaryDir directory;
    Server server;
    server.away = true;
    const qint64 played = now() - kMinuteMs;
    const qint64 start = played - kMinuteMs;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        const auto add = [&](const QString& id, const Server::Item& holds, const PastPlay::Known& told) {
            server.items[id] = holds;
            PastPlay play = run.at(id, 30, played);
            play.known = told;
            run.outbox().add(play, 1, true);
        };
        const auto known = [&](qint64 seconds, qint64 dateMs = 0) {
            return PastPlay::Known { std::nullopt, seconds * kSecond, dateMs ? dateOf(dateMs) : QString() };
        };
        add("rewound", { 10 * kSecond }, known(20));
        add("cleared", { 0, false, start }, known(20));
        add("unwatched", { 0 }, known(5, start - kDayMs));
        // A server keeps no place from the first minutes, and Plex leaves a
        // film watched while it is watched again.
        add("opening", { 0, false, start }, known(5));
        add("again", { 20 * kSecond, true, start }, known(20));
        // Begun from a place that was only saved here: killed twice in a row.
        add("twice", { 0, false, start }, { false, 20 * kSecond, dateOf(start) });
        require(run.waiting().size() == 6, "all six places reached disk");
    }
    server.away = false;
    Run next(directory, server);
    next.backUntil([&] { return next.waiting().isEmpty(); }, "the interrupted places settle");
    require(server.writes == QStringList { "position:opening", "position:again", "position:twice" },
        "a place cleared since stays cleared, and the others are told");
}

// A failed checkpoint lookup can be a proxy refusing every request.
void interruptedRefused()
{
    QTemporaryDir directory;
    Server server;
    QStringList sent;
    server.pastPlays = [&](const QJsonArray& plays) {
        QJsonArray results;
        for (const auto& play : plays) {
            sent.append(play.toObject()["itemId"].toString());
            results.append("applied");
        }
        return results;
    };
    server.away = true;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        for (const QString id : { "gone", "odd", "film" })
            run.outbox().add(run.at(id, 30, now()), 1, true);
        require(run.waiting().size() == 3, "all three places reached disk");
    }
    server.refuses = { { "item:gone", 404 }, { "item:odd", 402 } };
    server.away = false;
    Run next(directory, server);
    qint64 ms = 0;
    PlayOutboxTestAccess::clock(next.outbox(), ms);
    next.outbox().send();
    waitUntil([&] { return !PlayOutboxTestAccess::sending(next.outbox()); }, "checkpoint read finishes");
    require(sent == QStringList { "film" } && next.waiting() == QStringList { "odd" },
        "a successful read lets the server confirm the missing checkpoint, an unclassified error waits alone");
    ms += kMinuteMs;
    server.refuses.clear();
    next.backUntil([&] { return next.waiting().isEmpty(); }, "and is told later");
    sent.sort();
    require(sent == QStringList { "film", "odd" }, "the deleted title is never sent");
}

// Each streamed or marked title leaves a lock file.
void lockFiles()
{
    QTemporaryDir directory;
    Server server;
    const auto files = [&] { return QDir(directory.path()).entryList({ "playing-*" }, QDir::Files).size(); };
    const auto marks = [&] { return QDir(directory.path()).entryList({ "marking-*" }, QDir::Files).size(); };
    Run first(directory, server);
    first.waitForSavedSignIn();
    first.outbox().setHeld(true);
    std::shared_ptr<FileLock> mark;
    for (const QString id : { "m1", "m2", "m3" }) {
        mark = first.outbox().lockMark(first.id(id));
        first.outbox().add(first.at(id, 30, now()), 1, true);
        if (id != "m3")
            first.outbox().remove(first.id(id));
    }
    require(files() == 3 && first.waiting() == QStringList { "m3" }, "three titles were played, one still is");
    require(mark && marks() == 3, "three titles were marked, one still is");
    Run second(directory, server);
    waitUntil([&] { return files() == 1; }, "the next start keeps only the lock in use");
    require(marks() == 1 && !second.outbox().lockMark(first.id("m3")), "only the busy mark lock survives startup");
    require(first.waiting() == QStringList { "m3" } && server.writes.isEmpty(), "and leaves that play alone");
}

// A disk that does not answer must not keep the window open, nor the stop here.
void hangingDisk()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForSavedSignIn();
    server.items["m1"] = { 10 * kSecond };
    run.watchSome(run.id("m1"));
    run.database.flush();
    server.away = true;
    {
        auto db = QSqlDatabase::addDatabase("QSQLITE", "hog");
        db.setDatabaseName(directory.filePath("state.sqlite"));
        require(db.open() && QSqlQuery(db).exec("BEGIN IMMEDIATE"), "another program holds the state database");
        run.app->shutdown(true);
        require(QSqlQuery(db).exec("ROLLBACK"), "and lets go");
    }
    QSqlDatabase::removeDatabase("hog");
    // SQLite gives up on a write after five seconds.
    require(run.waiting() == QStringList { "m1" }, "the end did not wait until the write was given up");
}

void interruptedOffline(bool paused)
{
    QTemporaryDir directory;
    Server server;
    QString owner, other;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        owner = run.account;
        other = run.signIn(server, "b");
        waitUntil([&] { return !CredentialStore::load(other).isEmpty(); }, "the second sign-in is saved");
        run.hub->setInUse([&] { return QStringList { owner }; });
        run.outbox().setHeld(true);
        PlaybackSession film;
        film.itemId = run.id("film");
        film.itemType = "Movie";
        film.runtimeTicks = server.runtime;
        auto *reporter = run.player->reporter();
        reporter->start(film, 1, 100, false);
        waitUntil([&] { return server.dates.contains("start:film"); }, "the stream starts online");
        server.away = true;
        run.registry->networkChanged(false);
        require(run.registry->offline() && run.hub->source(owner), "the active source stays offline");
        reporter->reportProgress(30 * kSecond, false, 1, 100, false);
        if (paused)
            reporter->reportProgress(35 * kSecond, true, 1, 100, false, "pause");
        run.outbox().setHeld(false);
        run.outbox().send();
        waitUntil([&] { return !PlayOutboxTestAccess::sending(run.outbox()); }, "offline send finishes");
        waitUntil([&] { return run.waiting() == QStringList { "film" }; }, "the interrupted play waits");
        require(server.writes.isEmpty(), "no writes while offline");
        // No Stop and no opportunity for an in-memory retry.
    }
    Run next(directory, server, true);
    require(next.registry->offline() && !next.hub->source(owner), "restart without a network");
    require(next.waiting() == QStringList { "film" } && server.writes.isEmpty(), "the checkpoint survives restart");
    next.registry->setAccountEnabled(owner, false);
    server.away = false;
    next.registry->networkChanged(true);
    next.registry->useAccount(other);
    waitUntil([&] { return next.hub->source(other) && !PlayOutboxTestAccess::sending(next.outbox()); },
        "only the other account is available");
    require(next.waiting() == QStringList { "film" } && server.writes.isEmpty(), "the place waits for its owner");
    next.registry->useAccount(owner);
    waitUntil([&] { return next.waiting().isEmpty(); }, "the recovered play reaches the server");
    require(server.items["film"].position == (paused ? 35 : 30) * kSecond
            && server.writes == QStringList { "position:film" } && server.dates["start:film"].size() == 1,
        "only the last position arrives, without another play");
}

void clockBehind()
{
    QTemporaryDir directory;
    Server server;
    const auto played = now() - kMinuteMs;
    server.items["film"] = { 10 * kSecond, false, played - kDayMs };
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        run.outbox().setHeld(true);
        emit run.player->reporter()->reached(run.at("film", 30, played), 1, 0);
        emit run.player->reporter()->reached(run.at("far", 30, played + 365 * kDayMs), 2, 0);
        waitUntil([&] { return run.waiting().size() == 2; }, "both checkpoints reach disk");
    }
    Run next(directory, server, true);
    auto& box = next.outbox();
    PlayOutboxTestAccess::wallClock(box, played - kDayMs);
    next.registry->networkChanged(true);
    waitUntil([&] { return next.hub->source(next.account); }, "the source starts");
    box.send();
    waitUntil([&] { return !PlayOutboxTestAccess::sending(box); }, "the first attempt finishes");
    require(next.waiting().size() == 2 && server.writes.isEmpty(), "future checkpoints wait");
    PlayOutboxTestAccess::wallClock(box, played + kMinuteMs);
    box.send();
    waitUntil([&] { return next.waiting() == QStringList { "far" }; }, "only the far future still waits");
    require(server.writes == QStringList { "position:film" }, "the corrected clock allows the newer place");
    PlayOutboxTestAccess::wallClock(box, played + 31 * kDayMs);
    box.send();
    waitUntil([&] { return next.waiting().isEmpty(); }, "a month of waiting expires the remaining place");
    require(server.writes.size() == 1, "an impossible date never reaches the server");
}

void recoveredStream(bool dated, bool resume)
{
    QTemporaryDir directory;
    Server server;
    int batches = 0;
    if (dated)
        server.pastPlays = [&](const QJsonArray& plays) {
            ++batches;
            require(plays.size() == 1 && plays[0].toObject()["itemId"] == "behind", "only our later position is sent");
            return QJsonArray { "applied" };
        };
    server.away = true;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        for (const QString id : { "ahead", "behind", "same", "watched", "later" }) {
            auto play = run.at(id, 30, now());
            play.known = { false, 10 * kSecond };
            emit run.player->reporter()->reached(play, 1, 0);
        }
        require(run.waiting().size() == 5, "all five places reached disk");
    }
    server.items["ahead"] = { 40 * kSecond };
    server.items["same"] = { 30 * kSecond };
    server.items["watched"] = { 0, true };
    server.items["later"] = { 10 * kSecond, false, now() + kMinuteMs };
    server.items["behind"] = { 10 * kSecond };
    Run next(directory, server);
    if (resume) {
        next.outbox().setHeld(true);
        server.away = false;
        const auto items = QCoro::waitFor(next.hub->fetchItemsByIds({ next.id("behind") }));
        require(items.size() == 1 && items.front().resumeTicks == 30 * kSecond, "resume before delivery");
        const auto details
            = [&](const QString& id) { return QCoro::waitFor(next.hub->fetchItemDetails(next.id(id), {})); };
        require(details("behind").resumeTicks == 30 * kSecond, "the details page offers the same position");
        require(details("ahead").resumeTicks == 40 * kSecond && details("later").resumeTicks == 10 * kSecond
                && details("watched").played && !details("watched").resumeTicks,
            "a local checkpoint never hides a further, later or watched position");
        return;
    }
    server.away = false;
    next.backUntil([&] { return next.waiting().isEmpty(); }, "the interrupted places settle");
    require(dated ? batches == 1 && server.writes.isEmpty() : server.writes == QStringList { "position:behind" },
        "the server keeps its further, equal, later and watched places");
}

// A phone may end Spool in the background without another word.
void endedInBackground(QGuiApplication& application)
{
    QTemporaryDir directory;
    Server server;
    auto first = std::make_unique<Run>(directory, server);
    Run& run = *first;
    run.waitForSavedSignIn();
    const auto leave = [&](const QString& film) {
        server.items[film] = { 10 * kSecond };
        server.refuses = { { "progress", 503 } };
        run.watchSome(run.id(film));
        // A jump counts once the film plays on from it.
        waitUntil([&] { return run.player->sampledPositionSeconds().value_or(0) >= 31; }, "it plays on");
        run.player->setPaused(true);
        emit application.applicationStateChanged(Qt::ApplicationSuspended);
        waitUntil([&] { return run.waiting() == QStringList { film }; }, "a place nobody has heard of is kept");
        require(run.player->sessionActive(), "without a stop");
    };
    leave("m1");
    server.refuses = {};
    waitUntil([&] { return run.waiting().isEmpty(); }, "the server hears of it after all");
    require(server.items["m1"].position >= 30 * kSecond && server.writes.isEmpty(), "from its own report");
    run.player->stop();
    waitUntil([&] { return server.writes == QStringList { "stop:m1" }; }, "the film is closed");
    server.writes.clear();
    leave("m2");
    {
        Run other(directory, server);
        waitUntil([&] { return !other.hub->inFlightRequests() && !PlayOutboxTestAccess::sending(other.outbox()); },
            "the other window finishes starting");
        require(other.waiting() == QStringList { "m2" } && server.writes.isEmpty(),
            "a second window leaves a running play alone");
    }
    // The next start finds only what was saved: the first never says that it stopped.
    first.reset();
    Run next(directory, server);
    waitUntil([&] { return next.waiting().isEmpty(); }, "the next start tells the server");
    require(server.items["m2"].position >= 30 * kSecond && server.writes == QStringList { "position:m2" },
        "where the film was left");
}

void playOutboxReconnect(QGuiApplication&)
{
    refusedReads(true);
    clockBehind();
    interruptedOffline(false);
    interruptedOffline(true);
    interruptedStream();
    audiobook();
    recoveredStream(false, false);
    recoveredStream(true, false);
    recoveredStream(false, true);
    interruptedGivesWay();
    interruptedRefused();
    lockFiles();
    hangingDisk();
    connectionDuringFilm(false);
    connectionDuringFilm(true);
    connectionDuringStream();
    progressAcrossTransferHandoff();
    removedInAnotherWindow();
    retryTimer(RetryCase::StaysAway);
    retryTimer(RetryCase::Timeout);
    retryTimer(RetryCase::Later);
    refusedWrites(true);
    refusedWrites(false);
    refusedWrites(true, true);
    silentAccount();
    serverRetry(false);
    serverRetry(true);
    cannotCreateLock();
    batchRetry(false);
    batchRetry(true);
    catalogueRetry(false);
    catalogueRetry(true);
    plane();
}

void disconnectedMarks()
{
    QTemporaryDir directory;
    Server server;
    server.items["a"].played = true;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        run.outbox().setHeld(true);
        server.away = true;
        auto *state = run.app->itemState();
        const auto id = run.id("a");
        state->setPlayed(id, true);
        state->setFavorite(id, true);
        state->setPlayed(id, false);
        state->setPlayed(run.id("b"), true);
        state->setPlayed(run.id("refused"), true);
        waitUntil([&] { return !state->writesPending(); }, "the disconnected writes finish");
        require(!run.errorToasts && run.notices && run.waiting().size() == 4,
            "each kind of mark waits once with a quiet notice");
        MovieItem copy;
        copy.id = id;
        copy.played = true;
        run.hub->itemStates()->overlay(copy);
        require(!copy.played && copy.favorite, "the last tick and heart stay as set");
    }
    Run next(directory, server, true);
    next.outbox().setHeld(true);
    auto *state = next.app->itemState();
    state->setFavorite(next.id("b"), true);
    state->setPlayed(next.id("c"), true);
    require(next.waiting().size() == 6, "a stopped account also keeps new marks");
    server.away = false;
    server.items["b"].playedAtMs = now() + kMinuteMs;
    server.refuses["played:refused"] = 404;
    next.registry->networkChanged(true);
    next.registry->useAccount(next.account);
    waitUntil([&] { return next.hub->source(next.account); }, "the source returns");
    const auto a = QCoro::waitFor(next.hub->fetchItemDetails(next.id("a")));
    require(!a.played && a.favorite, "even a fresh page shows both pending marks after restart");
    next.outbox().setHeld(false);
    next.backUntil([&] { return next.waiting().isEmpty(); }, "all marks settle");
    require(!server.items["a"].played && server.items["a"].favorite && server.writes.count("played:a") == 1
            && server.writes.count("favorite:a") == 1 && server.items["c"].played,
        "only the latest mark of each kind reaches the source");
    require(!server.writes.contains("played:b") && server.items["b"].favorite,
        "a newer dated play wins over the tick alone");
    require(server.writes.count("played:refused") == 1 && next.errorToasts == 1, "the refusal is final and reported");
}

// One mark its server always fails on, before others.
void failingMark(int status)
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForStartup();
    run.outbox().setHeld(true);
    server.away = true;
    auto *state = run.app->itemState();
    state->setPlayed(run.id("bad"), true);
    state->setPlayed(run.id("good"), true);
    waitUntil([&] { return !state->writesPending(); }, "both marks wait");
    run.outbox().add(run.at("m1", 30, now()));
    server.away = false;
    server.refuses["played:bad"] = status;
    run.outbox().setHeld(false);
    if (status == 500) {
        run.backUntil([&] { return run.waiting() == QStringList { "bad" }; }, "the others do not wait for it");
        require(server.items["good"].played && server.items["m1"].position == 30 * kSecond, "and arrive");
        return;
    }
    waitUntil([&] { return !server.writes.isEmpty() && !PlayOutboxTestAccess::sending(run.outbox()); },
        "the server asks for a pause");
    require(server.writes == QStringList { "played:bad" } && run.waiting().size() == 3, "and gets one");
}

// Spool ends before the server answers.
void markUnanswered(bool quits)
{
    QTemporaryDir directory;
    Server server;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        run.waitForStartup();
        run.outbox().setHeld(true);
        run.outbox().add(run.at("film", 30, now() - kMinuteMs));
        server.hangs = "played";
        run.app->itemState()->setPlayed(run.id("film"), true);
        waitUntil([&] { return run.waiting() == QStringList { "film", "film" }; }, "the mark is on disk at once");
        require(!run.notices, "without a notice");
        if (quits)
            run.quit();
    }
    server.hangs.clear();
    server.writes.clear();
    Run run(directory, server);
    waitUntil([&] { return run.waiting().isEmpty(); }, "the next start sends it");
    require(server.items["film"].played && server.writes == QStringList { "played:film" },
        "and not the play that was waiting before it");

    auto *state = run.app->itemState();
    state->setPlayed(run.id("film"), false);
    state->setPlayed(run.id("film"), true);
    state->setPlayed(run.id("film"), false);
    waitUntil([&] { return !state->writesPending(); }, "a mark is taken back");
    require(run.waiting().isEmpty() && !server.items["film"].played, "which leaves nothing behind");

    server.refuses["favorite"] = 403;
    state->setFavorite(run.id("film"), true);
    waitUntil([&] { return !state->writesPending(); }, "a heart is refused");
    require(run.waiting().isEmpty() && run.errorToasts == 1, "for good");

    // A play ends while the mark before it is on its way.
    MovieItem film;
    film.id = run.id("film");
    film.runtimeTicks = server.runtime;
    server.onRequest = [&](const QString& what) {
        if (what == "played:film")
            state->recordPlaybackStopped(film, film.id, 0, false, {}, 0);
    };
    state->setPlayed(film.id, true);
    waitUntil([&] { return !state->writesPending(); }, "the older mark arrives");
    require(run.waiting().isEmpty(), "and is not sent again");
}

void markBeforeTheClock()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    server.items["film"] = { .played = true, .playedAtMs = now() - 30 * kDayMs };
    run.outbox().setHeld(true);
    const auto unset = QDateTime(QDate(2010, 1, 1), QTime(), QTimeZone::UTC).toMSecsSinceEpoch();
    run.outbox().keepMark(run.id("film"), PlayOutbox::Mark::Played, false, unset);
    run.outbox().setHeld(false);
    run.backUntil([&] { return run.waiting().isEmpty(); }, "a mark from before the clock was set settles");
    require(!server.items["film"].played && server.writes == QStringList { "played:film" }, "as the viewer set it");
}

#ifdef Q_OS_LINUX
void unresponsiveDownload()
{
    QTemporaryDir directory;
    Server server;
    QString origin;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        origin = run.id("m1");
    }
    download(directory, { { origin } });
    const auto path = QFile::encodeName(directory.filePath("film0.wav"));
    require(QFile::remove(path) && mkfifo(path.constData(), 0600) == 0, "the download blocks on open");
    Run run(directory, server);
    run.waitForStartup();
    const auto film = run.downloads->offlineItemId(run.downloads->statusFor(origin).value("id").toString());
    require(!run.downloads->fileAvailable(film), "the local copy is still being checked");
    int resolves = 0;
    server.onRequest = [&](const QString& what) { resolves += what == "resolve:m1"; };
    run.app->playItemId(origin);
    require(SpoolTests::waitForEvent([&] { return resolves > 0; }, 15000), "Play falls back to the server");
    run.app->stopPlayback();
    server.onRequest = {};
    run.app->playItemId(film);
    require(SpoolTests::waitForEvent(
                [&] {
                    return run.app->playProblem().value("issue").toMap().value("summary").toString().contains("drive")
                        && !run.app->property("busy").toBool();
                },
                25000),
        "offline Play ends with a drive error");
    run.app->playLocalItemId(film, false, true);
    require(SpoolTests::waitForEvent([&] { return !run.app->playbackRetryMessage().isEmpty(); }, 25000)
            && run.app->playbackRetryMessage().contains("drive"),
        "a device opening the offline file gets the same drive error");
    const int fd = ::open(path.constData(), O_WRONLY | O_NONBLOCK);
    require(fd >= 0, "release the blocked download");
    ::close(fd);
    require(SpoolTests::waitForEvent([&] { return run.downloads->fileAvailable(film).has_value(); }, 5000),
        "the late answer arrives");
}
#endif

void playOutboxHistory(QGuiApplication&)
{
    markDownload(true);
    markDownload(false);
    markDownload(true, true);
    markOrphanDownload();
    disconnectedMarks();
    failingMark(500);
    failingMark(429);
    markUnanswered(false);
    markUnanswered(true);
    markBeforeTheClock();
#ifdef Q_OS_LINUX
    unresponsiveDownload();
#endif
    startsOffline();
    downloadedState();
    refusedReads(false);
    datedPlays();
    sharedPlay();
    anotherListen();
    newerStays();
    wrongClocks();
    errorKinds();
    handWins();
    editsMeanwhile();
    editAfterTheEnd();
    askedMeanwhile();
    signedOut();
    bounds();
    podcast();
    longerCut();
    doubleEpisode();
    accountLeaves();
    unknownAccount();
    twoWindows();
    marksByHand();
    season();
}

void pausedOnAnotherDevice()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    auto *reporter = run.player->reporter();
    PlaybackSession film;
    film.itemId = run.id("film");
    film.itemType = "Movie";
    film.runtimeTicks = server.runtime;
    for (const QString action : { "tick", "stop", "seek", "unpause" }) {
        server.items["film"] = {};
        reporter->start(film, 1, 100, false);
        reporter->reportProgress(12 * kSecond, true, 1, 100, false, "pause");
        waitUntil([&] { return server.items["film"].position == 12 * kSecond; }, "the pause reaches the source");
        server.items["film"] = { 45 * kSecond };
        const bool moved = action == "seek" || action == "unpause";
        const auto position = (moved ? 8 : 12) * kSecond;
        if (action != "stop")
            reporter->reportProgress(position, action != "unpause", 1, 100, false, action);
        if (moved)
            waitUntil([&] { return server.items["film"].position == position; }, "playing or seeking here counts");
        reporter->stop(position, false);
        waitUntil([&] { return !reporter->holdsStop(film.itemId); }, "the paused stop settles");
        require(server.items["film"].position == (moved ? position : 45 * kSecond),
            "a paused heartbeat or stop cannot replace a more recent place");
    }
}

void giveUpSession()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    auto *reporter = run.player->reporter();
    PlaybackSession film;
    film.itemId = run.id("film");
    film.itemType = "Movie";
    film.playSessionId = "session";
    film.runtimeTicks = server.runtime;
    for (const QString action : { "stop", "tick", "seek", "unpause" }) {
        server.items["film"] = {};
        server.releases.clear();
        server.restarts.clear();
        reporter->start(film, 1, 100, false);
        reporter->reportProgress(12 * kSecond, true, 1, 100, false, "pause");
        waitUntil([&] { return server.items["film"].position == 12 * kSecond; }, "the paused session is open");
        server.items["film"] = { 45 * kSecond };
        const bool resume = action == "seek" || action == "unpause";
        if (action != "stop") {
            reporter->reportProgress(12 * kSecond, true, 1, 100, false);
            waitUntil([&] { return !server.releases.empty() && !run.hub->inFlightRequests(); },
                "a stale heartbeat closes the old session before its idle timeout");
            int reads = 0;
            server.onRequest = [&](const QString& request) { reads += request == "item:film"; };
            for (int i = 0; i < 360; ++i)
                reporter->reportProgress(12 * kSecond, true, 1, 100, false);
            if (resume) {
                reporter->reportProgress(8 * kSecond, action == "seek", 1, 100, false, action);
                waitUntil([&] { return server.items["film"].position == 8 * kSecond; }, "the new local place counts");
            }
            reporter->stop((resume ? 8 : 12) * kSecond, false);
            waitUntil([&] { return !reporter->holdsStop(film.itemId); }, "the local stop settles");
            server.onRequest = {};
            require(resume || reads == 0, "a closed session needs no more heartbeat reads");
        } else {
            reporter->stop(12 * kSecond, false);
            waitUntil([&] { return !reporter->holdsStop(film.itemId); }, "the stale stop settles");
        }
        require(server.releases == QList<qint64> { 45 * kSecond }, "one failed stop carries only the source position");
        require(server.restarts == (resume ? QList<qint64> { 8 * kSecond } : QList<qint64> {}),
            "only a local seek or unpause reopens the same play without another counted start");
        require(server.items["film"].position == (resume ? 8 : 45) * kSecond, "the latest place survives");
    }
}

void retryAfterAnotherPlay()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    auto *reporter = run.player->reporter();
    PlaybackSession film;
    film.itemId = run.id("film");
    film.itemType = "Movie";
    film.runtimeTicks = server.runtime;
    film.playSessionId = "session";
    server.refuses["stop"] = 503;
    reporter->start(film, 1, 100, false);
    reporter->stop(12 * kSecond, false);
    waitUntil([&] { return !reporter->stopInFlight(); }, "the stop is waiting to retry");
    server.refuses.clear();
    server.items["film"] = { 45 * kSecond };
    waitUntil([&] { return !reporter->holdsStop(film.itemId); }, "the retry settles");
    require(server.items["film"].position == 45 * kSecond && server.writes == QStringList { "stop:film" },
        "retrying a refused stop cannot rewind a second device");
    require(server.releases == QList<qint64> { 45 * kSecond }, "the retry closes the stale session");
    waitUntil([&] { return run.waiting().isEmpty(); }, "the superseded stop also leaves the outbox");
}

PlaybackSession openFilm(const Run& run, const Server& server)
{
    PlaybackSession film;
    film.itemId = run.id("film");
    film.itemType = "Movie";
    film.playSessionId = "session";
    film.runtimeTicks = server.runtime;
    return film;
}

// Stopped in the credits, as the player says it.
void stopWatched(Run& run, const Server& server)
{
    const auto id = run.player->reporter()->stop(52 * kSecond, false, 1, true);
    MovieItem film;
    film.id = run.id("film");
    film.itemType = "Movie";
    film.runtimeTicks = server.runtime;
    run.app->itemState()->recordPlaybackStopped(film, film.id, 52 * kSecond, true, {}, id);
}

const QStringList kStoppedAndMarked { "stop:film", "played:film" };

// The viewer pauses in the credits and leaves. Nobody else plays.
void pausedInTheCredits()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForStartup();
    auto *reporter = run.player->reporter();
    const auto film = openFilm(run, server);
    for (const bool rewatch : { false, true }) {
        for (const bool dated : { false, true }) {
            // On the way out the phone pauses and Spool stops at once.
            for (const bool leaving : { false, true }) {
                server.items["film"] = { .played = rewatch, .dated = dated };
                server.writes.clear();
                // A report of the place leaves the mark alone, as with Stremio.
                server.onRequest = [&](const QString&) { server.items["film"].played |= rewatch; };
                reporter->start(film, 1, 100, false);
                reporter->reportProgress(48 * kSecond, false, 1, 100, false);
                waitUntil([&] { return server.items["film"].position == 48 * kSecond; }, "the film plays");
                waitUntil([&] { return !run.hub->inFlightRequests(); }, "and its source knows");
                reporter->reportProgress(52 * kSecond, true, 1, 100, false, "pause");
                if (!leaving) {
                    waitUntil([&] { return server.items["film"].position == 52 * kSecond; }, "the pause arrives");
                    waitUntil([&] { return !run.hub->inFlightRequests(); }, "and is answered");
                    // Later heartbeats moved the date.
                    server.items["film"].playedAtMs += kMinuteMs;
                }
                stopWatched(run, server);
                waitUntil([&] { return server.writes.size() >= 2 || !reporter->holdsStop(film.itemId); }, "it stops");
                waitUntil([&] { return !run.app->itemState()->writesPending(); }, "the mark settles");
                require(server.writes == kStoppedAndMarked && server.releases.isEmpty(),
                    "our own pause is not another play");
                require(server.items["film"].played && !server.items["film"].position, "the film is watched");
            }
        }
    }
}

// The same place, but the first stop fails.
void rewatchedThroughARefusal()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    auto *reporter = run.player->reporter();
    server.onRequest = [&](const QString&) { server.items["film"].played = true; };
    server.refuses["stop"] = 503;
    reporter->start(openFilm(run, server), 1, 100, false);
    reporter->reportProgress(48 * kSecond, false, 1, 100, false);
    waitUntil([&] { return server.items["film"].position == 48 * kSecond; }, "the film plays");
    stopWatched(run, server);
    waitUntil([&] { return !reporter->stopInFlight(); }, "the stop waits to be sent again");
    server.refuses.clear();
    waitUntil([&] { return !run.app->itemState()->writesPending(); }, "the retry settles");
    require(server.writes == QStringList { "stop:film" } + kStoppedAndMarked, "and marks the film");
}

enum class Leaves { Switched, Off, Removed };

void leave(Run& run, const Server& server, Leaves how)
{
    if (how == Leaves::Switched)
        run.signIn(server, "b", "a");
    else if (how == Leaves::Off)
        run.registry->setAccountEnabled(run.account, false);
    else
        run.registry->removeAccount(run.account);
}

void startFilm(Run& run, const Server& server)
{
    run.waitForSavedSignIn();
    run.watch(run.id("film"), 10);
    waitUntil([&] { return !server.dates["start:film"].isEmpty() && !run.hub->inFlightRequests(); },
        "the server knows the play");
}

void pauseFilm(Run& run, Server& server)
{
    run.player->setPaused(true);
    waitUntil([&] { return server.items["film"].position > 0; }, "the pause arrives");
    waitUntil([&] { return !run.hub->inFlightRequests(); }, "and is answered");
}

// The server takes its time with the last report of an account that leaves.
void lastReportOfAnAccount(Leaves how, bool paused)
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    startFilm(run, server);
    if (paused)
        pauseFilm(run, server);
    int reads = 0;
    server.onRequest = [&](const QString& what) { reads += what == "item:film"; };
    server.holds = "stop";
    leave(run, server, how);
    waitUntil([&] { return server.held.size() == 1; }, "the stop is on its way");
    const auto accounts = [&] { return run.registry->accounts(); };
    if (how == Leaves::Switched)
        waitUntil([&] { return accounts().size() == 2 && run.hub->source(accounts().back().toMap()["id"].toString()); },
            "the next viewer does not wait for it");
    else if (how == Leaves::Removed)
        waitUntil([&] { return accounts().isEmpty(); }, "nor does the removal");
    SpoolTests::waitForEvent([] { return false; }, 200);
    require(server.writes.isEmpty(), "the sign-out waits for the stop");
    server.release();
    const auto told = how == Leaves::Removed ? QStringList { "stop:film", "signOut:" } : QStringList { "stop:film" };
    waitUntil([&] { return server.writes == told; }, "the server takes the stop");
    waitUntil([&] { return !run.hub->inFlightRequests(); }, "and the source is gone");
    require(reads == int(paused) && server.writes == told, "only a paused film checks the place");
    require(how != Leaves::Removed || run.waiting().isEmpty(), "a removed account leaves nothing behind");
}

// Its stop would wait for something that no longer gets an answer.
void lastReportBehind(const QString& what, bool stopped)
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    if (what == "start") {
        run.waitForSavedSignIn();
        server.holds = what;
        run.watch(run.id("film"), 10);
    } else {
        startFilm(run, server);
        if (stopped)
            pauseFilm(run, server);
        server.holds = what;
        if (stopped)
            run.player->stop();
        else if (what == "item")
            run.player->setPaused(true);
        else
            run.player->seek(20);
    }
    waitUntil([&] { return server.held.size() == 1; }, "the server is asked");
    int reads = 0;
    server.onRequest = [&](const QString& request) { reads += request == "item:film"; };
    leave(run, server, Leaves::Off);
    waitUntil([&] { return !run.hub->source(run.account); }, "leaving does not wait for the report");
    require(server.writes.isEmpty(), "the stop follows the report before it");
    server.release();
    waitUntil([&] { return server.writes == QStringList { "stop:film" }; }, "the stop arrives");
    require(what != "item" || reads == 1, "without another question");
}

void lastReportUnanswered(bool quit)
{
    QTemporaryDir directory;
    Server server;
    server.holds = "stop";
    {
        Run run(directory, server);
        startFilm(run, server);
        leave(run, server, Leaves::Removed);
        waitUntil([&] { return server.held.size() == 1; }, "the stop is on its way");
        if (!quit) {
            waitUntil([&] { return server.writes == QStringList { "signOut:" }; }, "the sign-out waits only so long");
            waitUntil([&] { return !run.hub->inFlightRequests(); }, "nothing hangs");
        }
    }
    waitUntil([&] { return !server.held.front().first; }, "the stop is given up");
    require(server.writes == (quit ? QStringList {} : QStringList { "signOut:" }), "Spool ends without waiting");
}

// The same viewer is back before the server took the last report.
void backBeforeTheLastReport(bool reading)
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    startFilm(run, server);
    if (reading) {
        pauseFilm(run, server);
        server.holds = "item";
        run.player->stop();
        waitUntil([&] { return server.held.size() == 1; }, "the stop looks at the server first");
    }
    server.holds = "stop";
    leave(run, server, Leaves::Off);
    if (reading) {
        waitUntil([&] { return !run.hub->source(run.account); }, "the old instance has left");
        server.release();
        server.holds = "stop";
    }
    waitUntil([&] { return server.held.size() == 1; }, "the stop is on its way");
    run.registry->useAccount(run.account);
    waitUntil([&] { return run.hub->source(run.account); }, "the account starts at once");
    run.watch(run.id("film"), 20);
    SpoolTests::waitForEvent([] { return false; }, 200);
    require(server.dates["start:film"].size() == 1, "the new play waits for the old stop");
    server.release();
    waitUntil([&] { return server.dates["start:film"].size() == 2; }, "and then begins");
    require(server.writes == QStringList { "stop:film" }, "the old stop came first");
}

// Something newer waits while a stop after a pause looks at its source.
void newerDuringTheStop()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForStartup();
    auto *reporter = run.player->reporter();
    const auto film = openFilm(run, server);
    for (const bool restart : { false, true }) {
        server.items["film"] = {};
        server.writes.clear();
        reporter->start(film, 1, 100, false);
        reporter->reportProgress(52 * kSecond, true, 1, 100, false, "pause");
        waitUntil([&] { return server.items["film"].position == 52 * kSecond; }, "the pause arrives");
        waitUntil([&] { return !run.hub->inFlightRequests(); }, "and is answered");
        const auto starts = server.dates["start:film"].size();
        if (restart) {
            stopWatched(run, server);
            reporter->start(film, 1, 100, false);
        } else {
            reporter->stop(52 * kSecond, false);
            run.app->itemState()->setPlayed(film.itemId, true);
        }
        waitUntil([&] { return !reporter->holdsStop(film.itemId) && !run.app->itemState()->writesPending(); },
            "the stop and the mark settle");
        require(server.writes == kStoppedAndMarked, "the session is closed before the mark");
        if (restart)
            waitUntil([&] { return server.dates["start:film"].size() == starts + 1; }, "the film starts again");
        reporter->stop(0, true);
        waitUntil([&] { return !reporter->holdsStop(film.itemId); }, "the film is closed");
    }
}

// B took over. A goes on while Spool finds out, and leaves before it is done.
void movedWhileGivingWay()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForStartup();
    auto *reporter = run.player->reporter();
    const auto film = openFilm(run, server);
    for (const QString moment : { "item:film", "release:film" }) {
        for (const bool pausedAgain : { false, true }) {
            server.items["film"] = {};
            server.writes.clear();
            server.onRequest = {};
            reporter->start(film, 1, 100, false);
            reporter->reportProgress(12 * kSecond, true, 1, 100, false, "pause");
            waitUntil([&] { return server.items["film"].position == 12 * kSecond; }, "the pause arrives");
            waitUntil([&] { return !run.hub->inFlightRequests(); }, "and is answered");
            server.items["film"] = { 45 * kSecond };
            bool moved = false, left = false;
            server.onRequest = [&](const QString& what) {
                if (what != moment || std::exchange(moved, true))
                    return;
                reporter->reportProgress(12 * kSecond, false, 1, 100, false, "unpause");
                reporter->reportProgress(20 * kSecond, false, 1, 100, false);
                if (pausedAgain) {
                    SpoolTests::waitForEvent([] { return false; }, 5); // a pause of its own
                    reporter->reportProgress(20 * kSecond, true, 1, 100, false, "pause");
                }
                reporter->stop(20 * kSecond, false);
                left = true;
            };
            reporter->reportProgress(12 * kSecond, true, 1, 100, false);
            waitUntil([&] { return left && !reporter->holdsStop(film.itemId); }, "the stop settles");
            require(server.items["film"].position == 20 * kSecond && server.writes == QStringList { "stop:film" },
                "who plays on last has the place");
        }
    }
}

// The account leaves while its session closes at the place of the other play.
void leavingWhileGivingWay()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForSavedSignIn();
    auto *reporter = run.player->reporter();
    const auto film = openFilm(run, server);
    reporter->start(film, 1, 100, false);
    reporter->reportProgress(12 * kSecond, true, 1, 100, false, "pause");
    waitUntil([&] { return server.items["film"].position == 12 * kSecond; }, "the pause arrives");
    waitUntil([&] { return !run.hub->inFlightRequests(); }, "and is answered");
    server.items["film"] = { 45 * kSecond };
    server.holds = "release";
    reporter->reportProgress(12 * kSecond, true, 1, 100, false);
    waitUntil([&] { return server.held.size() == 1; }, "the session closes");
    reporter->stop(12 * kSecond, false);
    leave(run, server, Leaves::Off);
    server.release();
    waitUntil([&] { return !run.hub->inFlightRequests(); }, "the source is gone");
    require(
        server.releases == QList<qint64> { 45 * kSecond } && server.writes.isEmpty(), "the other play has the place");
}

// Its add-on is gone, but the source still keeps the place.
void leftOutOfTheAnswer()
{
    QTemporaryDir directory;
    Server server;
    server.leftOut = "film";
    Run run(directory, server);
    auto *reporter = run.player->reporter();
    const auto film = openFilm(run, server);
    reporter->start(film, 1, 100, false);
    reporter->reportProgress(5 * kSecond, false, 1, 100, false);
    waitUntil([&] { return server.items["film"].position == 5 * kSecond; }, "the film plays");
    reporter->reportProgress(20 * kSecond, true, 1, 100, false, "pause");
    waitUntil([&] { return server.items["film"].position == 20 * kSecond; }, "the pause arrives all the same");
    reporter->stop(20 * kSecond, false);
    waitUntil([&] { return !reporter->holdsStop(film.itemId); }, "the stop settles");
    require(server.writes == QStringList { "stop:film" } && server.releases.isEmpty(), "and so does the stop");
}

void closeRefused(bool heartbeat)
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForStartup();
    const auto film = openFilm(run, server);
    auto *reporter = run.player->reporter();
    reporter->start(film, 1, 100, false);
    reporter->reportProgress(12 * kSecond, true, 1, 100, false, "pause");
    waitUntil([&] { return server.items["film"].position == 12 * kSecond && !run.hub->inFlightRequests(); },
        "the source knows the pause");
    server.items["film"] = { 45 * kSecond };
    server.refuses["release"] = 500;
    if (heartbeat)
        reporter->reportProgress(12 * kSecond, true, 1, 100, false);
    else
        reporter->stop(12 * kSecond, false);
    waitUntil([&] { return !server.releases.empty() && !run.hub->inFlightRequests(); }, "the close was refused");
    server.refuses.clear();
    if (heartbeat)
        reporter->stop(12 * kSecond, false);
    waitUntil([&] { return !reporter->holdsStop(film.itemId); }, "the stop settles");
    require(server.items["film"].position == 45 * kSecond && server.writes.isEmpty()
            && server.releases == QList<qint64> { 45 * kSecond, 45 * kSecond },
        "a failed close retries only the close at the other place");
}

void markInAnotherWindow()
{
    QTemporaryDir directory;
    Server server;
    Run first(directory, server);
    first.waitForSavedSignIn();
    first.waitForStartup();
    server.holds = "played";
    auto *state = first.app->itemState();
    state->setPlayed(first.id("film"), true);
    waitUntil([&] { return server.held.size() == 1; }, "the first window is marking the film");
    first.database.flush();
    Run second(directory, server);
    second.outbox().send();
    waitUntil([&] { return server.held.size() > 1 || !PlayOutboxTestAccess::sending(second.outbox()); },
        "the second window checks the saved mark");
    require(server.held.size() == 1, "the other window cannot repeat an unfinished mark");
    server.release();
    waitUntil([&] { return !state->writesPending(); }, "the first mark is accepted");
    state->setPlayed(first.id("film"), false);
    waitUntil([&] { return !state->writesPending(); }, "the later mark is accepted");
    first.database.flush();
    second.outbox().send();
    waitUntil([&] { return !PlayOutboxTestAccess::sending(second.outbox()); }, "the other window checks again");
    require(!server.items["film"].played && server.writes.count("played:film") == 2,
        "only the two requested marks reach the server");
}

void markAfterSlowStop(bool newerPlay, bool alreadyOpen = false, bool milliseconds = false)
{
    QTemporaryDir directory;
    Server server;
    std::unique_ptr<Run> next;
    {
        Run run(directory, server);
        run.waitForSavedSignIn();
        run.waitForStartup();
        const auto film = openFilm(run, server);
        auto *reporter = run.player->reporter();
        const auto place = 12 * kSecond + (milliseconds ? 3457 : 0);
        server.onRequest = [&server, milliseconds](const QString& what) {
            if (milliseconds && what == "item:film")
                server.items["film"].position -= server.items["film"].position % 10'000;
        };
        reporter->start(film, 1, 100, false);
        reporter->reportProgress(place, true, 1, 100, false, "pause");
        waitUntil([&] { return server.items["film"].position == place && !run.hub->inFlightRequests(); },
            "the pause arrives");
        server.holds = "item";
        reporter->stop(place, false);
        waitUntil([&] { return !server.held.empty(); }, "the stop is reading");
        run.app->itemState()->setPlayed(film.itemId, true);
        if (alreadyOpen) {
            run.database.flush();
            next = std::make_unique<Run>(directory, server);
            waitUntil(
                [&] { return !PlayOutboxTestAccess::sending(next->outbox()); }, "the second window sees the mark");
        }
        // The source dates the earlier Stop after the press, even allowing for whole-second server clocks.
        SpoolTests::turn(1200);
        server.release();
        server.holds = "played";
        waitUntil([&] { return !server.held.empty(); }, "the mark follows the stop");
        run.quit();
    }
    server.holds.clear();
    server.writes.clear();
    if (newerPlay)
        server.items["film"].playedAtMs += kMinuteMs; // Another play can stop at the same place.
    if (!next)
        next = std::make_unique<Run>(directory, server);
    next->outbox().send();
    waitUntil([&] { return next->waiting().isEmpty(); }, "the outstanding mark settles");
    require(server.items["film"].played == !newerPlay && server.writes.count("played:film") == !newerPlay,
        "only the preceding stop is exempt from the newer play check");
}

void leavingDuringCheck(bool timeout, bool removed)
{
    QTemporaryDir directory;
    Server server;
    server.clockMs = -kMinuteMs;
    Run run(directory, server);
    run.waitForSavedSignIn();
    run.waitForStartup();
    const auto film = openFilm(run, server);
    auto *reporter = run.player->reporter();
    reporter->start(film, 1, 100, false);
    reporter->reportProgress(12 * kSecond, true, 1, 100, false, "pause");
    waitUntil([&] { return server.items["film"].position == 12 * kSecond && !run.hub->inFlightRequests(); },
        "the pause is known");
    server.items["film"] = { 45 * kSecond, false, now() + server.clockMs + 5000 };
    server.holds = "item";
    reporter->stop(12 * kSecond, false);
    waitUntil([&] { return !server.held.empty(); }, "the stop checks the place");
    leave(run, server, removed ? Leaves::Removed : Leaves::Off);
    waitUntil([&] { return !run.hub->source(run.account); }, "leaving does not wait for the check");
    if (!timeout)
        server.release();
    waitUntil(
        [&] { return !reporter->holdsStop(film.itemId) && !run.hub->inFlightRequests(); }, "the last report settles");
    require(server.items["film"].position == 45 * kSecond && !server.writes.contains("stop:film")
            && server.releases == QList<qint64> { timeout ? 0 : 45 * kSecond },
        "leaving cannot replace a newer place");
    if (removed) {
        waitUntil([&] { return server.writes == QStringList { "signOut:" }; }, "the source still signs out");
        require(run.waiting().isEmpty(), "a removed account leaves nothing to retry");
    } else if (timeout) {
        require(run.waiting() == QStringList { "film" }, "an unanswered check leaves the stop on disk");
        server.holds.clear();
        run.registry->useAccount(run.account);
        run.backUntil([&] { return run.waiting().isEmpty(); }, "the returning account settles the place");
        require(server.items["film"].position == 45 * kSecond, "the newer place survives the return");
    }
}

void jumpWhilePaused(bool failedRead)
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForStartup();
    auto *reporter = run.player->reporter();
    const auto film = openFilm(run, server);
    const auto began = now();
    server.onRequest = [&](const QString& what) {
        if (what == "item:film")
            server.items["film"].playedAtMs = began; // Only the start of a play is dated.
    };
    reporter->start(film, 1, 100, false);
    reporter->reportProgress(12 * kSecond, false, 1, 100, false);
    waitUntil([&] { return server.items["film"].position == 12 * kSecond && !run.hub->inFlightRequests(); },
        "the film plays");
    if (!failedRead)
        server.holds = "progress";
    reporter->reportProgress(20 * kSecond, true, 1, 100, false, "pause");
    if (failedRead) {
        waitUntil([&] { return server.items["film"].position == 20 * kSecond && !run.hub->inFlightRequests(); },
            "the pause arrives");
        server.refuses["item"] = 404;
    } else
        waitUntil([&] { return !server.held.empty(); }, "the pause is on its way");
    reporter->reportProgress(8 * kSecond, true, 1, 100, false, "seek");
    if (failedRead) {
        waitUntil([&] { return reporter->retryingProgress(); }, "the read failed");
        server.refuses.clear();
        reporter->reportProgress(8 * kSecond, true, 1, 100, false);
        waitUntil([&] { return !run.hub->inFlightRequests(); }, "the next heartbeat retries the jump");
    }
    reporter->stop(8 * kSecond, false);
    server.release();
    waitUntil([&] { return !reporter->holdsStop(film.itemId); }, "the stop settles");
    require(server.items["film"].position == 8 * kSecond && server.releases.empty(),
        "the jump supersedes our own paused report");
}

void pausedNearStart(bool jumped)
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForStartup();
    auto *reporter = run.player->reporter();
    const auto film = openFilm(run, server);
    reporter->start(film, 1, 100, false);
    if (jumped) {
        reporter->reportProgress(30 * kSecond, true, 1, 100, false, "pause");
        waitUntil([&] { return server.items["film"].position == 30 * kSecond && !run.hub->inFlightRequests(); },
            "the first pause arrives");
    }
    reporter->reportProgress(5 * kSecond, true, 1, 100, false, jumped ? "seek" : "pause");
    waitUntil([&] { return server.items["film"].position == 5 * kSecond && !run.hub->inFlightRequests(); },
        "the early pause arrives");
    auto& item = server.items["film"];
    item.position = 0; // The source drops short offsets but dates the report.
    item.playedAtMs += 2000;
    reporter->reportProgress(5 * kSecond, true, 1, 100, false);
    reporter->stop(5 * kSecond, false);
    waitUntil([&] { return !reporter->holdsStop(film.itemId); }, "the stop settles");
    require(server.releases.empty() && server.writes.contains("stop:film"),
        "dropping the first few seconds does not end the session");
}

enum class ResumeCheck { Retry, Heartbeat, Stop };

void pauseWhileAway(ResumeCheck check, bool jump, bool newerElsewhere = true)
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForStartup();
    auto *reporter = run.player->reporter();
    const auto film = openFilm(run, server);
    reporter->start(film, 1, 100, false);
    reporter->reportProgress(12 * kSecond, false, 1, 100, false);
    waitUntil([&] { return server.items["film"].position == 12 * kSecond && !run.hub->inFlightRequests(); },
        "the film plays");
    server.away = true;
    reporter->reportProgress(13 * kSecond, true, 1, 100, false, "pause");
    waitUntil([&] { return reporter->retryingProgress(); }, "the pause cannot reach the source");
    const auto position = (jump ? 8 : 13) * kSecond;
    if (jump) {
        reporter->reportProgress(position, true, 1, 100, false, "seek");
        waitUntil([&] { return reporter->retryingProgress(); }, "the jump cannot reach the source either");
    }
    server.items["film"] = { 45 * kSecond, false, newerElsewhere ? now() + 2000 : now() - kMinuteMs };
    server.away = false;
    if (check == ResumeCheck::Stop)
        reporter->stop(position, false);
    else if (check == ResumeCheck::Heartbeat)
        reporter->reportProgress(position, true, 1, 100, false);
    waitUntil(
        [&] {
            return !run.hub->inFlightRequests()
                && (!server.releases.empty() || server.items["film"].position != 45 * kSecond);
        },
        "the late report settles");
    if (newerElsewhere)
        require(server.releases == QList<qint64> { 45 * kSecond } && server.items["film"].position == 45 * kSecond,
            "a newer play elsewhere wins over a pause or jump made while away");
    else
        require(server.releases.empty() && server.items["film"].position == position,
            "the jump still wins over an older play elsewhere");
}

void clearedEarlyPause(bool restarted, bool stop)
{
    QTemporaryDir directory;
    Server server;
    server.runtime = 7200 * kSecond;
    Run run(directory, server);
    run.waitForStartup();
    auto *reporter = run.player->reporter();
    const auto film = openFilm(run, server);
    reporter->start(film, 1, 100, false);
    constexpr auto position = 600 * kSecond;
    reporter->reportProgress(position, true, 1, 100, false, "pause");
    waitUntil([&] { return server.items["film"].position == position && !run.hub->inFlightRequests(); },
        "the early pause arrives");
    reporter->reportProgress(position, true, 1, 100, false);
    waitUntil([&] { return server.dates["progress:film"].size() == 2 && !run.hub->inFlightRequests(); },
        "the source has confirmed the pause");
    server.items["film"] = { 0, false, restarted ? now() + 2000 : 0 };
    if (stop)
        reporter->stop(position, false);
    else
        reporter->reportProgress(position, true, 1, 100, false);
    waitUntil(
        [&] { return !run.hub->inFlightRequests() && (!server.releases.empty() || server.items["film"].position); },
        "the report after the other play settles");
    require(server.releases == QList<qint64> { 0 } && !server.items["film"].position,
        "a restart or clear elsewhere supersedes a confirmed early pause");
}

void quitWhilePaused()
{
    QTemporaryDir directory;
    Server server;
    Run run(directory, server);
    run.waitForStartup();
    auto *reporter = run.player->reporter();
    reporter->start(openFilm(run, server), 1, 100, false);
    reporter->reportProgress(52 * kSecond, true, 1, 100, false, "pause");
    waitUntil([&] { return server.items["film"].position == 52 * kSecond && !run.hub->inFlightRequests(); },
        "the pause arrives");
    server.holds = "item";
    stopWatched(run, server);
    run.app->shutdown();
    run.app->finishReports(1500);
    require(server.writes == kStoppedAndMarked, "quitting can use the recent check without waiting for another");
}

// A film of ten minutes, paused at 100 s on this screen.
class PausedFilm {
public:
    QTemporaryDir directory;
    Server server;
    std::optional<Run> run;
    QString id;
    QStringList told; // what the server was told, without its answers
    int questions = 0; // one that nobody sees answers itself
    bool chapters = false; // one a minute
    int intro = 0; // where one of 20 s begins
    bool converts = false; // the server ends the stream with the session
    PlaybackSession playing;

    // With a session its server hears that the pause goes on.
    void open(bool session, const QString& type = "Movie")
    {
        server.runtime = 600 * kSecond;
        run.emplace(directory, server);
        run->waitForSavedSignIn();
        id = run->id("film");
        server.onRequest = [this](const QString& what) {
            if (what != "item:film")
                told += what;
        };
        QObject::connect(run->player.get(), &PlayerController::placeQuestionChanged, [this] { questions += asked(); });
        play(session, type);
        pause();
    }
    void play(bool session, const QString& type = "Movie", qint64 from = 100)
    {
        auto film = SpoolTests::silentAudio<600>();
        film.itemId = id;
        film.itemType = type;
        film.runtimeTicks = server.runtime;
        if (chapters) {
            const QByteArray sound = QUrl(film.url).toLocalFile().toUtf8();
            QFile list(directory.filePath("film.edl"));
            require(list.open(QIODevice::WriteOnly) && list.write("# mpv EDL v0\n"), "the chapters are saved");
            // None begins in the credits, where a stop counts as watched.
            for (int minute = 0; minute < 9; ++minute)
                list.write('%' + QByteArray::number(sound.size()) + '%' + sound + ',' + QByteArray::number(minute * 60)
                    + (minute < 8 ? ",60\n" : ",120\n"));
            film.url = QUrl::fromLocalFile(list.fileName()).toString();
        }
        MediaStreamInfo sound;
        sound.type = "Audio";
        film.mediaStreams = { sound };
        film.startTimeTicks = from * kSecond;
        film.playSessionId = session ? "session" : "";
        if (converts)
            film.playMethod = "Transcode";
        if (intro) {
            MediaSegment segment;
            segment.id = "intro";
            segment.type = "Intro";
            segment.startTicks = intro * kSecond;
            segment.endTicks = (intro + 20) * kSecond;
            film.segments = { segment };
        }
        playing = film;
        run->player->play(film);
        waitUntil(
            [&] {
                return run->player->sampledPositionSeconds().value_or(0) >= from
                    && run->player->hasChapters() == chapters;
            },
            "the film plays");
    }
    void pause()
    {
        waitUntil([&] { return !run->hub->inFlightRequests(); }, "the play is known");
        told.clear();
        run->player->setPaused(true);
        waitUntil(
            [&] {
                return run->player->paused() && told.contains("progress:film") && !run->hub->inFlightRequests()
                    && PlayOutboxTestAccess::told(*run->player);
            },
            "the pause reaches the server");
        told.clear();
    }
    // Another device goes on for a minute from now.
    void elsewhere(qint64 seconds, bool played = false)
    {
        server.items["film"] = { seconds * kSecond, played, now() + kMinuteMs };
    }
    void heartbeat()
    {
        run->player->reporter()->reportProgress(100 * kSecond, true, 1, 100, false);
        waitUntil([&] { return told.contains("release:film") && !run->hub->inFlightRequests(); },
            "a heartbeat gives way to the other device");
    }
    void longAgo()
    {
        PlayOutboxTestAccess::oldCheck(*run->player->reporter());
    }
    void press()
    {
        run->player->setPaused(false);
    }
    bool asked() const
    {
        return !run->player->placeQuestion().isEmpty();
    }
    bool here() const
    {
        const auto position = server.items["film"].position;
        return position >= 99 * kSecond && position < 160 * kSecond;
    }
    void playsHere(const char *why)
    {
        waitUntil([&] { return !run->player->paused() && !run->player->reporter()->paused() && here(); }, why);
        require(!asked(), why);
    }
    void leaves()
    {
        run->player->stopWithReason("test", true);
        waitUntil([&] { return !run->player->reporter()->holdsStop(id) && !run->app->itemState()->writesPending(); },
            "the player is left");
    }
};

// What the last heartbeat of the pause saw is asked about at once.
void askedAtOnce(bool goThere)
{
    PausedFilm film;
    film.open(true);
    film.elsewhere(400);
    film.heartbeat();
    film.told.clear();
    film.press();
    const auto question = film.run->player->placeQuestion();
    require(
        question["seconds"].toInt() == 400 && question["hereSeconds"].toInt() == 100 && !question["finished"].toBool(),
        "Play asks which place to go on from");
    require(film.run->player->pauseRequested() && film.told.isEmpty(), "while the film stays paused");
    qint64 oldPlaces = 0;
    film.server.onRequest = [&](const QString& what) {
        film.told += what;
        oldPlaces += what != "item:film" && film.server.items["film"].position < 400 * kSecond;
    };
    film.run->player->answerPlaceQuestion(goThere);
    if (goThere) {
        waitUntil([&] { return film.told.contains("restart:film") && !film.run->player->paused(); },
            "the film goes on where the other device was");
        waitUntil([&] { return film.told.contains("progress:film"); }, "and says so");
        film.leaves();
        require(film.server.items["film"].position >= 400 * kSecond && !oldPlaces, "the old place is never reported");
    } else {
        film.playsHere("the film goes on here, which is the newest place from now on");
        // The next pause has nothing to ask.
        film.pause();
        film.longAgo();
        film.press();
        waitUntil([&] { return film.told.contains("progress:film") && !film.run->hub->inFlightRequests(); },
            "the second pause is over");
        film.playsHere("one choice settles one pause");
        // Until another device takes over once more.
        film.pause();
        film.elsewhere(300);
        film.longAgo();
        film.press();
        waitUntil([&] { return film.asked(); }, "another pause can ask again");
        require(film.run->player->placeQuestion()["seconds"].toInt() == 300, "about the new place");
        // Closing Spool leaves it there.
        film.run->quit();
        require(film.server.items["film"].position == 300 * kSecond, "quitting with an open question writes nothing");
    }
}

// After a long pause Play does not wait for the server.
void askedOverThePicture(bool session, bool gaveWay)
{
    PausedFilm film;
    film.open(session);
    if (gaveWay) {
        film.elsewhere(180);
        film.heartbeat();
    }
    film.elsewhere(400);
    film.longAgo();
    film.told.clear();
    film.server.holds = "item";
    film.press();
    waitUntil([&] { return !film.run->player->paused() && film.server.held.size() == 1; }, "Play starts at once");
    waitUntil([&] { return film.run->player->sampledPositionSeconds().value_or(0) > 100.2; }, "the picture moves");
    require(!film.asked() && film.told.isEmpty(), "and nothing is reported until the server has answered");
    film.server.release();
    waitUntil([&] { return film.asked() && film.run->player->paused(); }, "the answer pauses it and asks");
    film.run->player->dismissPlaceQuestion();
    waitUntil([&] { return !film.run->hub->inFlightRequests(); }, "the old session closes");
    film.run->player->reporter()->reportProgress(105 * kSecond, true, 1, 100, false);
    waitUntil([&] { return !film.run->hub->inFlightRequests(); }, "a heartbeat follows");
    require(film.run->player->paused() && film.server.items["film"].position == 400 * kSecond,
        "Back leaves the film paused and the other place alone");
    film.press();
    film.playsHere("the next Play goes on here without asking again");
    film.leaves();
    require(film.here(), "from the newest place");
}

void finishedElsewhere()
{
    PausedFilm film;
    film.open(true);
    film.elsewhere(0, true);
    film.heartbeat();
    film.press();
    require(film.run->player->placeQuestion()["finished"].toBool(), "Play says that the film was finished");
    film.told.clear();
    film.leaves();
    require(film.server.items["film"].played && !film.server.items["film"].position && film.told.isEmpty(),
        "closing the player leaves it finished");
}

// Nothing to ask, for each its own reason.
void playsOnHere()
{
    PausedFilm film;
    film.open(false);
    film.elsewhere(130);
    film.longAgo();
    film.press();
    film.playsHere("less than a minute is not worth a question");

    film.pause();
    film.longAgo();
    film.elsewhere(400);
    film.server.away = true;
    film.press();
    waitUntil([&] { return !film.run->player->paused() && !film.run->hub->inFlightRequests(); },
        "Play works without the server");
    film.server.away = false;
    film.playsHere("and counts when it is back");

    film.pause();
    film.elsewhere(400);
    film.longAgo();
    film.server.hangs = "item";
    film.press();
    waitUntil([&] { return film.told.contains("progress:film"); }, "a server that is silent is not waited for");
    film.server.hangs.clear();
    film.playsHere("nor asked about later");

    film.pause();
    film.elsewhere(400);
    film.longAgo();
    film.server.holds = "item";
    film.press();
    waitUntil([&] { return film.server.held.size() == 1; }, "the check is on its way");
    film.run->player->seek(200);
    film.server.release();
    waitUntil([&] { return qAbs(film.server.items["film"].position - 200 * kSecond) < 10 * kSecond; },
        "whoever seeks meanwhile has chosen");
    require(!film.asked(), "and is not asked");

    film.run->player->seek(100);
    film.pause();
    film.elsewhere(400);
    film.longAgo();
    film.run->player->setGroupPlaybackActive(true);
    film.press();
    film.playsHere("a group goes on together");
    require(!film.questions, "and none of this was worth a question");
    film.run->player->setGroupPlaybackActive(false);
    film.run->player->stop();
}

// The place of a downloaded copy is at the server it came from.
void downloadedCopy(bool offline, bool dated = true)
{
    PausedFilm film;
    film.server.runtime = 600 * kSecond;
    {
        Run first(film.directory, film.server);
        first.waitForSavedSignIn();
        film.id = first.id("film");
    }
    download(film.directory, { { film.id } });
    film.server.items["film"] = { 5 * kSecond, false, now() - kDayMs, false, dated };
    Run& run = film.run.emplace(film.directory, film.server);
    const auto copy = run.downloads->offlineItemId(run.downloads->statusFor(film.id).value("id").toString());
    // The home page loads at its own pace, and would have the pause told then.
    run.outbox().setHeld(true);
    run.outbox().begin({ film.id });
    waitUntil([&] { return !run.hub->inFlightRequests(); }, "its place there is known");
    run.watch(copy, 10);
    // Paused before its first frame it would have no new place to keep.
    waitUntil([&] { return run.player->sampledPositionSeconds().value_or(0) > 10; }, "the copy plays");
    run.player->setPaused(true);
    waitUntil([&] { return run.player->paused() && run.waiting() == QStringList { "film" }; }, "the copy is paused");
    film.elsewhere(90);
    film.server.items["film"].dated = dated;
    film.longAgo();
    int tries = 0; // requests to its source
    film.server.onRequest = [&](const QString&) { ++tries; };
    if (offline)
        film.server.refuses["item"] = 503;
    film.press();
    if (offline) {
        const auto plays = [&] { return !run.player->paused() && !run.hub->inFlightRequests(); };
        waitUntil(plays, "the copy plays offline");
        require(!film.asked() && tries == 1, "without a question, after a single try");
        run.player->setPaused(true);
        waitUntil([&] { return run.player->paused() && !run.hub->inFlightRequests(); }, "it is paused again");
        require(tries == 1, "a pause tries nothing");
        QCoro::waitFor(run.hub->fetchItemsByIds({ film.id }));
        require(!run.hub->accountReachable(run.account), "its source is known to be out of reach");
        tries = 0;
        film.press();
        waitUntil(plays, "the copy goes on");
        require(tries == 0, "and that source is not tried");
        run.player->stop();
        film.server.onRequest = {};
        return;
    }
    waitUntil([&] { return film.asked(); }, "the copy asks too");
    require(run.player->placeQuestion()["seconds"].toInt() == 90, "about the place at its source");
    if (!dated) {
        // Without a date only the place itself can say what the choice follows.
        run.player->answerPlaceQuestion(false);
        run.player->seek(30);
        waitUntil([&] { return run.player->sampledPositionSeconds().value_or(0) >= 30; }, "the copy goes on here");
        run.player->stop();
        run.outbox().setHeld(false);
        waitUntil([&] { return run.waiting().isEmpty(); }, "and tells its source");
        require(qAbs(film.server.items["film"].position - 30 * kSecond) < 5 * kSecond, "which takes the chosen place");
        return;
    }
    run.player->stop();
    run.outbox().setHeld(false);
    waitUntil([&] { return run.waiting().isEmpty(); }, "the copy settles with its source");
    require(film.server.items["film"].position == 90 * kSecond, "which keeps the newer place");
}

// The question was put away. Whichever way the film moves on, its reports do too.
void chapterAfterBack(bool plays)
{
    PausedFilm film;
    film.chapters = true;
    film.open(true);
    film.elsewhere(400);
    film.heartbeat();
    film.press();
    require(film.asked(), "Play asks");
    film.run->player->dismissPlaceQuestion();
    film.run->player->nextChapter();
    if (plays)
        film.press();
    waitUntil([&] { return qAbs(film.server.items["film"].position - 120 * kSecond) < 5 * kSecond; },
        "the chapter the viewer went to is the newest place");
    require(!film.asked(), "and no longer a question");
    film.leaves();
    require(qAbs(film.server.items["film"].position - 120 * kSecond) < 5 * kSecond, "also when the player is left");
}

// The server is slow to take the pause, and Play comes first.
void pauseOvertakenByPlay()
{
    PausedFilm film;
    film.open(true);
    film.press();
    film.playsHere("the film goes on");
    waitUntil([&] { return !film.run->hub->inFlightRequests(); }, "and all of it is told");
    film.server.holds = "item";
    film.run->player->setPaused(true);
    waitUntil([&] { return film.server.held.size() == 1; }, "the pause asks the server first");
    film.elsewhere(400);
    film.press();
    waitUntil([&] { return film.server.held.size() == 2; }, "and Play has a look of its own");
    film.told.clear();
    film.server.releaseFirst();
    waitUntil([&] { return film.run->hub->inFlightRequests() == 1; }, "the pause has its answer");
    film.server.release();
    waitUntil([&] { return film.asked(); }, "Play still finds the other place");
    require(!film.told.contains("progress:film") && film.server.items["film"].position == 400 * kSecond,
        "which the late pause has not overwritten");
}

// Whoever pauses again before the answer has not played.
void playTakenBack(bool toggles)
{
    PausedFilm film;
    film.open(true);
    film.elsewhere(400);
    film.longAgo();
    film.server.holds = "item";
    auto& player = *film.run->player;
    toggles ? player.togglePause(false) : player.setPaused(false, false);
    waitUntil([&] { return !player.paused() && film.server.held.size() == 1; }, "a remote Play starts at once");
    toggles ? player.togglePause(false) : player.setPaused(true, false);
    film.server.release();
    waitUntil([&] { return player.paused() && !film.run->hub->inFlightRequests(); }, "it pauses again");
    require(!film.asked() && !PlayOutboxTestAccess::placeTimer(player).isActive(), "and does not go on by itself");
    require(film.server.items["film"].position == 400 * kSecond, "nor count as the newer play");
    film.press();
    waitUntil([&] { return film.asked(); }, "the next Play asks");
    film.leaves();
    require(film.server.items["film"].position == 400 * kSecond, "and the other place is still there");
}

// The pause itself found nothing, a moment before the other device went on.
void watchedSinceTheLastCheck()
{
    PausedFilm film;
    film.open(true);
    film.elsewhere(400);
    film.press();
    waitUntil([&] { return film.asked(); }, "an earlier check says nothing about now");
    require(!film.told.contains("progress:film") && film.server.items["film"].position == 400 * kSecond,
        "and nothing was reported before the look");
}

// The pause found nothing, then another device went on, and Spool is closed
// while Play is still looking.
void quitWhileLooking()
{
    PausedFilm film;
    film.open(true);
    film.elsewhere(400);
    film.server.holds = "item";
    film.press();
    waitUntil([&] { return film.server.held.size() == 1; }, "Play is looking");
    film.server.release();
    film.run->quit();
    film.run.emplace(film.directory, film.server);
    film.run->backUntil([&] { return film.run->waiting().isEmpty(); }, "nothing is left to tell");
    require(film.server.items["film"].position == 400 * kSecond, "the check before that Play says nothing about now");
}

// The quality changes again before the first new stream has begun.
void changedTwiceWhilePaused()
{
    PausedFilm film;
    film.converts = true;
    film.open(false);
    film.elsewhere(400);
    film.longAgo();
    film.run->player->play(film.playing, false, true);
    film.run->player->play(film.playing, false, true);
    waitUntil([&] { return PlayOutboxTestAccess::opened(*film.run->player) && !film.run->hub->inFlightRequests(); },
        "the second one opens");
    require(film.run->player->paused() && film.server.items["film"].position == 400 * kSecond,
        "and neither says that the pause is newer");
    film.press();
    waitUntil([&] { return film.asked(); }, "Play asks");
    film.leaves();
    require(film.server.items["film"].position == 400 * kSecond, "and the newer place is still there");
}

// Some sources have their answer before Play is even done.
void answeredWithinPlay()
{
    PausedFilm film;
    film.open(true);
    film.elsewhere(400);
    film.run->player->reporter()->setLookElsewhere([](PastPlay) -> QCoro::Task<PlaybackPlace> {
        co_return PlaybackPlace { { false, 400 * kSecond, {} }, false };
    });
    film.press();
    waitUntil([&] { return film.asked(); }, "Play asks all the same");
    film.leaves();
    require(film.server.items["film"].position == 400 * kSecond, "and the newer place is still there");
}

// The film takes a moment to stop behind the question. No skip may answer it.
void skipBehindTheQuestion()
{
    PausedFilm film;
    film.intro = 100;
    film.open(true);
    film.elsewhere(400);
    film.longAgo();
    film.server.holds = "item";
    film.press();
    waitUntil([&] { return film.server.held.size() == 1 && film.run->player->sampledPositionSeconds() > 101; },
        "the film plays into the intro while Play is looking");
    film.run->player->setAutoSkipSegments(true, false);
    QObject::connect(film.run->player.get(), &PlayerController::placeQuestionChanged, film.run->player.get(),
        [&] { PlayOutboxTestAccess::sample(*film.run->player); });
    film.server.release();
    waitUntil([&] { return film.questions > 0; }, "Play asks");
    SpoolTests::turn(100);
    require(film.asked(), "and goes on asking");
    film.leaves();
    require(film.server.items["film"].position == 400 * kSecond, "the newer place is still there");
}

void neverAsked()
{
    for (const QString type : { "MusicVideo", "Audio", "Trailer" }) {
        PausedFilm film;
        film.open(true, type);
        film.elsewhere(400);
        film.longAgo();
        film.press();
        film.playsHere("music and trailers go on");
        require(!film.questions, "without a question");
    }
    PausedFilm film;
    film.open(true);
    film.elsewhere(400);
    film.longAgo();
    film.server.renamed = "another";
    film.press();
    film.playsHere("the place of another title");
    require(!film.questions, "is no answer");
}

// Whatever the viewer, a remote, the other device and the server do, and in
// whatever order: the server never ends up with an older place than the last
// one chosen, and a film that plays is never silent.
void placeOrders(int orders, quint32 seed)
{
    std::mt19937 random(seed);
    const auto below = [&](int limit) { return int(random() % quint32(limit)); };
    QStringList steps;
    QStringList before; // the order before this one
    PausedFilm film;
    const auto check = [&](bool holds, const char *what) {
        if (!holds)
            std::cerr << "seed " << seed << ": after " << before.join(' ').toStdString() << " -- "
                      << steps.join(' ').toStdString() << "; the server holds "
                      << film.server.items["film"].position / double(kSecond) << "; "
                      << (film.run ? PlayOutboxTestAccess::state(*film.run->player).toStdString() : "") << '\n';
        require(holds, what);
    };
    const auto wait = [&](auto predicate, const char *what) { check(SpoolTests::waitForEvent(predicate), what); };
    using Access = PlayOutboxTestAccess;
    film.chapters = true;
    film.server.items["film"] = { 100 * kSecond, false, now() - kDayMs };
    film.open(true);
    Server& server = film.server;
    server.onRequest = [&](const QString& what) { steps += '<' + what.section(':', 0, 0) + '>'; };
    qint64 other = 0; // where the other device is, once it has moved
    bool there = false; // that is the newest place
    bool unsure = false; // a jump has not landed yet
    bool unplayed = false; // Play found nothing, but no frame has played since
    bool mayMiss = false; // the look cannot have found it
    bool justChecked = false; // quitting then has no time to check again
    std::optional<qint64> opening; // where a new stream is to begin, or -1 for wherever the film is by then
    int questions = 0;
    int moves = 0;
    const auto position = [&] { return server.items["film"].position; };
    const auto player = [&]() -> PlayerController& { return *film.run->player; };
    const auto reporter = [&]() -> PlaybackReporter& { return *film.run->player->reporter(); };
    const auto isHere = [&](double seconds) { return qAbs(position() / double(kSecond) - seconds) < 4; };
    // Here is newest from now on.
    const auto chosen = [&] {
        there = unplayed = false;
        // The other device was given the time it takes to be the newer one.
        auto& at = server.items["film"].playedAtMs;
        at = qMin(at, now() - 5000);
    };
    const auto watchLooks = [&] {
        Access::lookTimer(reporter()).setInterval(600'000);
        Access::placeTimer(player()).setInterval(600'000);
        QObject::connect(&player(), &PlayerController::placeQuestionChanged, [&] {
            steps += film.asked() ? "asks" : "closes";
            Access::sample(player());
        });
        QObject::connect(&player(), &PlayerController::playbackSeekOutsideStream,
            [&](const QString&, qint64 ticks) { opening = ticks; });
        QObject::connect(&reporter(), &PlaybackReporter::nothingElsewhere, [&] {
            check(!there || mayMiss, "the look finds the other place");
            steps += "nothing";
            if (!player().pauseRequested())
                chosen();
            // Paused again before its first frame, the film has not gone on.
            unplayed = player().paused();
            unsure |= unplayed;
        });
    };
    watchLooks();
    // As the app does once the server has a new stream.
    const auto opens = [&] {
        if (!opening)
            return;
        steps += "opens";
        const auto from = std::exchange(opening, std::nullopt);
        film.playing.startTimeTicks = *from < 0 ? playbackPositionTicks(player().positionSeconds()) : *from;
        player().play(film.playing, false, true, *from >= 0 && player().pauseRequested());
    };
    const auto idle = [&] {
        server.away = false;
        server.release();
        wait(
            [&] {
                opens();
                Access::retryReports(reporter());
                Access::catchUp(player());
                return !opening && (Access::opened(player()) || (player().paused() && player().conversionEnded()))
                    && !film.run->hub->inFlightRequests() && !reporter().looking() && !Access::jumping(player())
                    && player().paused() == player().pauseRequested();
            },
            "everything is answered");
        unsure = false;
        mayMiss = false;
    };
    const auto pressed = [&](bool toggles, bool attended) {
        const bool plays = player().pauseRequested();
        justChecked &= !plays;
        const bool putAway
            = plays && !film.asked() && reporter().holding() && !reporter().looking() && !Access::jumping(player());
        toggles ? player().togglePause(attended) : player().setPaused(false, attended);
        if (putAway)
            chosen();
    };
    for (int order = 0; order < orders; ++order) {
        before = std::exchange(steps, {});
        for (int step = 3 + below(8); step > 0; --step) {
            int what = below(20);
            // Most of what can go wrong needs a question, and an answer.
            if (film.asked() && below(2))
                what = 8 + below(3);
            else if (there && player().pauseRequested() && below(2))
                what = 2 + below(4);
            else if (!there && player().paused() && below(2))
                what = 15;
            else if (reporter().looking() && below(2))
                what = below(2) ? 13 : below(20);
            switch (what) {
            case 0:
            case 1:
                steps += "pause";
                player().setPaused(true);
                break;
            case 2:
            case 3:
            case 4:
                steps += "play";
                pressed(false, true);
                break;
            case 5:
                steps += "remote";
                pressed(below(2), false);
                break;
            case 6:
                steps += "jump";
                chosen();
                unsure = true;
                player().seek(20 + below(500));
                break;
            case 7:
                steps += "chapter";
                chosen();
                unsure = true;
                // The one after the last ends the film.
                below(2) && !Access::jumping(player()) && player().positionSeconds() < 470 ? player().nextChapter()
                                                                                           : player().previousChapter();
                break;
            case 8:
                steps += "back";
                Access::catchUp(player());
                player().dismissPlaceQuestion();
                break;
            case 9:
            case 10:
                if (!film.asked())
                    break;
                ++questions;
                steps += what == 9 ? "stay" : "continue";
                chosen();
                unsure = what == 10;
                player().answerPlaceQuestion(what == 10);
                break;
            case 11:
                steps += "late";
                if (reporter().looking()) {
                    mayMiss = true;
                    Access::giveUpLook(reporter());
                } else if (Access::placeTimer(player()).isActive()) {
                    chosen();
                    player().answerPlaceQuestion(false);
                }
                break;
            case 12:
                steps += "hold";
                server.holds = "item";
                break;
            case 13:
                steps += "answer";
                server.release();
                break;
            case 14:
                // Without the server a look finds nothing. A source without dates
                // can then never tell a change it has not been seen with from a later one.
                if ((server.items["film"].dated || isHere(Access::known(reporter()))) && !reporter().looking()
                    && Access::told(player()) && !film.run->hub->inFlightRequests()) {
                    steps += "away";
                    mayMiss = true;
                    server.away = true;
                    pressed(false, true);
                    waitUntil([&] { return !film.run->hub->inFlightRequests(); }, "the server is away");
                    server.away = false;
                }
                break;
            case 15:
                Access::catchUp(player());
                // Two devices that both play are no question of order.
                if (player().paused() && player().pauseRequested() && !Access::jumping(player())
                    && opening.value_or(-1) < 0 && Access::told(player()) && !reporter().looking()) {
                    do {
                        other = 20 + below(480);
                    } while (qAbs(other - player().positionSeconds()) < 65 || qAbs(other - position() / kSecond) < 65
                        || qAbs(other - Access::known(reporter())) < 65);
                    steps += "other=" + QString::number(other);
                    server.items["film"] = { other * kSecond, false, now() + kMinuteMs, false, bool(below(2)) };
                    there = true;
                    ++moves;
                    // Without a heartbeat since, the pause may just have been checked.
                    justChecked = below(2);
                    if (!justChecked)
                        Access::forgetCheck(reporter());
                    if (below(2))
                        Access::tick(player());
                }
                break;
            case 16:
                steps += "quality";
                if (!opening)
                    opening = -1;
                break;
            case 17:
                opens();
                break;
            case 18:
            case 19:
                // One that does skip is a jump, though nobody chose it.
                if (player().positionSeconds() > 460)
                    break;
                steps += "intro";
                Access::introHere(player());
                Access::sample(player());
                unsure |= Access::jumping(player());
                break;
            }
            for (int turns = below(4); turns > 0; --turns)
                QCoreApplication::processEvents(QEventLoop::AllEvents, below(4));
            if (!below(4))
                SpoolTests::waitForEvent([] { return false; }, 1 + below(12));
        }

        const int end = below(8);
        steps += end == 0 ? "quit" : end < 3 ? "stop" : "look";
        if (end >= 3) {
            idle();
            if (!player().paused()) {
                check(!film.asked(), "a film that plays has no question open");
                check(!there, "a film that plays on has been chosen");
                wait(
                    [&] {
                        opens();
                        if (!film.run->hub->inFlightRequests())
                            Access::tick(player());
                        return player().paused() || isHere(player().positionSeconds());
                    },
                    "a film that plays is never silent");
            } else if (there) {
                check(position() == other * kSecond, "the newer place is still there");
            } else if (!Access::jumpUntold(player()) && !player().conversionEnded()) {
                // To a session that is closed it is told only on leaving.
                wait(
                    [&] {
                        return isHere(player().positionSeconds()) || player().conversionEnded()
                            || (unplayed && position() == other * kSecond);
                    },
                    "the place that was chosen is told");
            }
            continue;
        }
        const bool tooLate
            = end == 0 && justChecked && (Access::recentlyChecked(reporter()) || reporter().stopInFlight());
        unsure |= tooLate || Access::jumping(player()) || (Access::jumpUntold(player()) && !Access::landed(player()));
        if (there && reporter().looking())
            steps += "looking";
        const double left = player().positionSeconds();
        steps += QStringLiteral("at %1").arg(left);
        // Closing the app leaves out a jump that was not seen to play.
        unsure |= end == 0 && Access::jumpUntold(player());
        opening.reset();
        server.away = false;
        server.release();
        if (end == 0) {
            film.run->quit();
            film.run.emplace(film.directory, server);
            watchLooks();
            film.id = film.run->id("film");
            film.run->backUntil([&] { return film.run->waiting().isEmpty(); }, "what was cut off is told later");
            film.run->waitForStartup();
        } else {
            player().stopWithReason("test", true);
            wait(
                [&] {
                    return !reporter().holdsStop(film.id) && !film.run->app->itemState()->writesPending()
                        && !film.run->hub->inFlightRequests();
                },
                "the player is left");
        }
        if (there && !tooLate)
            check(position() == other * kSecond, "leaving keeps the newer place");
        else if (!unsure)
            check(isHere(left) || (unplayed && position() == other * kSecond), "leaving keeps the chosen place");
        there = unsure = unplayed = mayMiss = justChecked = false;
        server.items["film"].dated = true;
        film.converts = below(2);
        film.play(below(4), "Movie", qMax<qint64>(position() / kSecond, 1));
        waitUntil([&] { return !film.run->hub->inFlightRequests(); }, "the next play is known");
    }
    std::cout << "place orders: " << orders << " with seed " << seed << ", the other device moved " << moves
              << " times, " << questions << " questions answered\n";
    player().stop();
}

void playOutboxPlaceOrders(QGuiApplication&)
{
    const int orders = qEnvironmentVariableIntValue("SPOOL_PLACE_ORDERS");
    bool chosen = false;
    const quint32 seed = qEnvironmentVariableIntValue("SPOOL_PLACE_SEED", &chosen);
    for (quint32 round = 0; round < (chosen ? 1 : 4); ++round)
        placeOrders(orders ? orders : 50, chosen ? seed : round);
}

void playOutboxPlaceQuestion(QGuiApplication&)
{
    opensOffline();
    quitWhileLooking();
    changedTwiceWhilePaused();
    answeredWithinPlay();
    skipBehindTheQuestion();
    chapterAfterBack(false);
    chapterAfterBack(true);
    pauseOvertakenByPlay();
    playTakenBack(false);
    playTakenBack(true);
    watchedSinceTheLastCheck();
    neverAsked();
    downloadedCopy(false, false);
    askedAtOnce(true);
    askedAtOnce(false);
    askedOverThePicture(true, false);
    askedOverThePicture(true, true);
    askedOverThePicture(false, false);
    finishedElsewhere();
    playsOnHere();
    downloadedCopy(false);
    downloadedCopy(true);
}

void playOutboxShutdown(QGuiApplication& application)
{
    for (auto check : { ResumeCheck::Retry, ResumeCheck::Heartbeat, ResumeCheck::Stop }) {
        pauseWhileAway(check, false);
        pauseWhileAway(check, true);
    }
    pauseWhileAway(ResumeCheck::Stop, true, false);
    for (bool stop : { false, true }) {
        clearedEarlyPause(true, stop);
        clearedEarlyPause(false, stop);
    }
    jumpWhilePaused(true);
    jumpWhilePaused(false);
    pausedNearStart(false);
    pausedNearStart(true);
    quitWhilePaused();
    leavingDuringCheck(false, false);
    leavingDuringCheck(true, false);
    leavingDuringCheck(true, true);
    markAfterSlowStop(false, false, true);
    markAfterSlowStop(false, true);
    markAfterSlowStop(false);
    markAfterSlowStop(true);
    markInAnotherWindow();
    closeRefused(true);
    closeRefused(false);
    {
        QTemporaryDir directory;
        Server server;
        Run run(directory, server);
        run.watch(run.id("inactive"), 10);
        int checkpoints = 0;
        QObject::connect(run.player.get(), &PlayerController::playbackCheckpoint, [&] { ++checkpoints; });
        emit application.applicationStateChanged(Qt::ApplicationInactive);
        require(checkpoints > 0, "going inactive saves the playing position before the app is hidden");
        run.player->stop();
    }
    giveUpSession();
    pausedOnAnotherDevice();
    retryAfterAnotherPlay();
    pausedInTheCredits();
    rewatchedThroughARefusal();
    for (const auto how : { Leaves::Switched, Leaves::Off, Leaves::Removed }) {
        lastReportOfAnAccount(how, false);
        lastReportOfAnAccount(how, true);
    }
    lastReportBehind("item", false);
    lastReportBehind("item", true);
    lastReportBehind("start", false);
    lastReportBehind("progress", false);
    lastReportUnanswered(false);
    lastReportUnanswered(true);
    backBeforeTheLastReport(false);
    newerDuringTheStop();
    movedWhileGivingWay();
    leavingWhileGivingWay();
    backBeforeTheLastReport(true);
    leftOutOfTheAnswer();
    quitting(application);
    endedInBackground(application);
}

[[maybe_unused]] const bool playOutboxReconnectRegistered
    = SpoolTests::registerTest("play-outbox-reconnect", SpoolTests::runAppTest<playOutboxReconnect>);
[[maybe_unused]] const bool playOutboxHistoryRegistered
    = SpoolTests::registerTest("play-outbox-history", SpoolTests::runAppTest<playOutboxHistory>);
[[maybe_unused]] const bool playOutboxPlaceQuestionRegistered
    = SpoolTests::registerTest("play-outbox-place-question", SpoolTests::runAppTest<playOutboxPlaceQuestion>);
[[maybe_unused]] const bool playOutboxPlaceOrdersRegistered
    = SpoolTests::registerTest("play-outbox-place-orders", SpoolTests::runAppTest<playOutboxPlaceOrders>);
[[maybe_unused]] const bool playOutboxShutdownRegistered
    = SpoolTests::registerTest("play-outbox-shutdown", SpoolTests::runAppTest<playOutboxShutdown>);
} // namespace
