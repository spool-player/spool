#include "LiveJellyfinSession.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "app/LiveSessionOpener.h"
#include "cache/DatabaseManager.h"
#include "common/RequestGeneration.h"
#include "player/PlaybackReporter.h"
#include "provider/LiveTvSource.h"
#include "provider/PlaybackSource.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSet>
#include <QTemporaryDir>

#include <QCoroNetworkReply>

#include <algorithm>
#include <iostream>

using namespace Spool;
using LiveJellyfin::signIn;
using LiveJellyfin::waitUntil;
using SpoolTests::require;

namespace {

// The fixture's stream server: per channel number, the upstream tuner
// connections open now ("open") and asked for so far ("requested"). A
// `path` other than /status changes the fixture first, then reports.
QJsonObject tunerStatus(QNetworkAccessManager& network, const QString& statusUrl, const QString& path = {})
{
    QString url = statusUrl;
    if (!path.isEmpty())
        url.replace(QStringLiteral("/status"), path);
    QNetworkReply *reply = network.get(QNetworkRequest { QUrl(url) });
    QCoro::waitFor(qCoro(reply).waitForFinished());
    reply->deleteLater();
    return QJsonDocument::fromJson(reply->readAll()).object();
}

// Reads a live stream for a moment the way mpv's first reads would, and
// returns how many whole MPEG-TS packets arrived.
qint64 readLiveStream(QNetworkAccessManager& network, PlaybackSource *playback, const QString& url)
{
    QNetworkRequest request { QUrl(url) };
    for (const QByteArray& line : playback->mediaRequestHeaders().split('\n')) {
        const qsizetype colon = line.indexOf(':');
        if (colon > 0)
            request.setRawHeader(line.left(colon).trimmed(), line.mid(colon + 1).trimmed());
    }
    QNetworkReply *reply = network.get(request);
    QByteArray bytes;
    QElapsedTimer reading;
    reading.start();
    // A transcode that restarts on a cached probe analyses a few seconds
    // of the channel before its first bytes.
    while (reading.elapsed() < 10000 && bytes.size() < 256 * 1024 && !reply->isFinished()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        bytes += reply->readAll();
    }
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    reply->abort();
    reply->deleteLater();
    require(status == 200, "the live stream is served with the session's credentials");
    const qsizetype first = bytes.indexOf(char(0x47));
    qint64 packets = 0;
    for (qsizetype at = first; at >= 0 && at + 188 <= bytes.size() && bytes.at(at) == char(0x47); at += 188)
        ++packets;
    return packets;
}

} // namespace

// Live TV against a real server with a hermetic M3U tuner and XMLTV guide:
// lineup, guide, On Now, then tuning, zapping and releasing the tuner.
// Opt-in, as live-jellyfin, plus SPOOL_LIVE_TV_STATUS: the fixture stream
// server's count of open tuner connections. Steps print as they pass.
SPOOL_TEST_MAIN("live-jellyfin-tv")
{
    QCoreApplication app(argc, argv);
    const QString server = qEnvironmentVariable("SPOOL_LIVE_JELLYFIN");
    const QString user = qEnvironmentVariable("SPOOL_LIVE_USER");
    const QString password = qEnvironmentVariable("SPOOL_LIVE_PASSWORD");
    const QString statusUrl = qEnvironmentVariable("SPOOL_LIVE_TV_STATUS");
    if (server.isEmpty() || user.isEmpty() || statusUrl.isEmpty()) {
        std::cout << "SKIP: live Jellyfin TV requires SPOOL_LIVE_JELLYFIN, SPOOL_LIVE_USER, SPOOL_LIVE_PASSWORD "
                     "and SPOOL_LIVE_TV_STATUS\n";
        return 77;
    }
    const auto step = [](const char *name) { std::cout << "live-tv step: " << name << std::endl; };

    QTemporaryDir directory;
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "database opens");
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(directory.filePath(QStringLiteral("providers")));
    registry.setRuntimeEnvironment(
        { { "id", "spool-live-tv-test" }, { "name", "Spool live TV test" }, { "app", "Spool" }, { "version", "0.0.0" },
            { "platform", "linux" }, { "locale", "en" } },
        {});
    registry.loadModules();
    SourceHub hub(&registry);
    QCoro::waitFor(registry.restore());
    const QString accountId = signIn(registry, hub, server, user, password);
    step("signed in");

    waitUntil(
        [&] { return hub.capabilities().testFlag(Provider::LiveTv); }, "a server with channels offers Live TV", 20000);
    const QVariantList accounts = hub.liveTvAccounts();
    require(accounts.size() == 1 && accounts.front().toMap().value(QStringLiteral("id")) == accountId,
        "the account is listed as a Live TV source");
    LiveTvSource *live = hub.liveTv();
    step("live tv offered");

    const PagedMovieItems lineup = QCoro::waitFor(live->fetchChannels(accountId, 0, 100, {}));
    require(lineup.items.size() == 3 && lineup.exhausted, "the tuner's three channels make the lineup");
    QStringList numbers;
    QStringList channelIds;
    for (const MovieItem& channel : lineup.items) {
        require(channel.itemType == QStringLiteral("TvChannel") && hub.accountOf(channel.id) == accountId,
            "channels are scoped to their account");
        numbers.append(channel.channelNumber);
        channelIds.append(channel.id);
    }
    require(numbers == QStringList { QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("3") },
        "the lineup is in channel-number order");
    require(!lineup.items.front().airingTitle.isEmpty(), "a channel says what is airing on it");
    step("lineup");

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Jellyfin's guide range starts at the moment it is asked.
    const LiveGuideRange range = QCoro::waitFor(live->fetchGuideRange(accountId));
    require(range.startMs <= QDateTime::currentMSecsSinceEpoch() && range.endMs > now + 24 * 3600000LL,
        "the guide range covers now and the days ahead");
    const auto programmes = QCoro::waitFor(live->fetchGuide(channelIds, now, now + 3 * 3600000));
    QSet<QString> guided;
    qint64 previousStart = 0;
    for (const LiveProgramme& programme : programmes) {
        require(channelIds.contains(programme.channelId) && hub.accountOf(programme.id) == accountId,
            "guide cells belong to the asked-for, scoped channels");
        require(programme.endMs > now && programme.startMs < now + 3 * 3600000, "guide cells overlap the window");
        require(programme.startMs >= previousStart, "guide cells come in start order");
        previousStart = programme.startMs;
        guided.insert(programme.channelId);
    }
    require(guided.size() == 3 && programmes.size() >= 3 * 6, "three hours of half-hour programmes on every channel");
    step("guide");

    const auto onNow = QCoro::waitFor(live->fetchOnNow(10));
    require(onNow.size() == 3, "one programme is on now on each channel");
    for (const MovieItem& airing : onNow)
        require(isAiringProgramme(airing, QDateTime::currentMSecsSinceEpoch()) && channelIds.contains(airing.channelId),
            "On Now holds airing programmes on known channels");
    step("on now");

    QNetworkAccessManager network;
    const auto connections = [&](const char *kind, const QString& number) {
        return tunerStatus(network, statusUrl).value(QLatin1String(kind)).toObject().value(number).toInt();
    };
    const auto open = [&](const QString& number) { return connections("open", number); };
    const auto requested = [&](const QString& number) { return connections("requested", number); };
    require(open(QStringLiteral("1")) == 0, "no tuner is open yet");
    PlaybackSource *playback = hub.playback();

    // Channels change the way the app changes them: the playing channel is
    // let go through its reporter, whose stop closes the stream, and then
    // the next one opens. The server has a single tuner.
    PlaybackReporter reporter(playback);
    LiveSessionOpener opener(playback);
    RequestGeneration generation;
    bool playing = false;
    const auto release = [&]() -> std::function<QCoro::Task<void>()> {
        if (!playing)
            return {};
        return [&] {
            playing = false;
            return stopSettled(&reporter, &PlaybackReporter::stopSettled, reporter.stop(20'000'000, false));
        };
    };
    const auto tune = [&](int row, const char *what) {
        const RequestGeneration::Token token = generation.next();
        std::optional<PlaybackSession> session;
        try {
            session = QCoro::waitFor(opener.open(
                lineup.items.at(size_t(row)), false, release(), [&, token] { return generation.isCurrent(token); }));
        } catch (const std::exception& error) {
            std::cout << "live-tv tune failed: " << error.what() << '\n';
        }
        require(session.has_value() && session->live && readLiveStream(network, playback, session->url) >= 100, what);
        reporter.start(*session, 1.0, 100, false);
        playing = true;
        return *session;
    };

    const PlaybackSession first = tune(0, "tuning a channel plays its live stream");
    require(first.runtimeTicks == 0 && first.startTimeTicks == 0, "a live stream has no duration or start point");
    require(open(QStringLiteral("1")) == 1, "one tuner connection serves the channel");
    step("tuned");

    tune(1, "with one tuner, the next channel opens once the playing one has closed");
    waitUntil([&] { return open(QStringLiteral("1")) == 0; }, "zapping away closes the channel's upstream");
    require(open(QStringLiteral("2")) == 1, "the new channel holds the tuner");
    tune(0, "and zapping back opens the first channel again");
    waitUntil([&] { return open(QStringLiteral("2")) == 0; }, "zapping back closes the second channel's upstream");
    require(open(QStringLiteral("1")) == 1, "the first channel holds the tuner again");
    step("zapped 1-2-1 on one tuner");

    // A channel that a newer play supersedes while it opens is closed, so it
    // does not keep the only tuner until the server times it out.
    int asked = 0;
    const std::optional<PlaybackSession> superseded
        = QCoro::waitFor(opener.open(lineup.items.at(1), false, release(), [&] { return asked++ == 0; }));
    require(!superseded, "a superseded channel is not played");
    waitUntil([&] { return open(QStringLiteral("1")) == 0 && open(QStringLiteral("2")) == 0; },
        "the superseded channel's upstream is closed");
    tune(2, "the tuner it took is free for the next channel");
    QCoro::waitFor(stopSettled(&reporter, &PlaybackReporter::stopSettled, reporter.stop(20'000'000, false)));
    waitUntil(
        [&] {
            return open(QStringLiteral("1")) == 0 && open(QStringLiteral("2")) == 0 && open(QStringLiteral("3")) == 0;
        },
        "stopping the last channel releases every tuner");
    step("superseded and released");

    // Channel 2's tuner now answers 8 s late, so opening it outlasts the
    // release bound. Zapping on from it waits for it rather than cutting it
    // off, closes it once it answers, and the next channel still gets the
    // only tuner.
    tunerStatus(network, statusUrl, QStringLiteral("/delay/2/8000"));
    tune(0, "a channel plays before the slow one");
    const auto openLater = [&](int row) {
        const RequestGeneration::Token token = generation.next();
        return opener.open(
            lineup.items.at(size_t(row)), false, release(), [&, token] { return generation.isCurrent(token); });
    };
    const auto played = [](QCoro::Task<std::optional<PlaybackSession>>& task) {
        try {
            return QCoro::waitFor(std::move(task)).has_value();
        } catch (const std::exception&) {
            return false;
        }
    };
    int tunerAsks = requested(QStringLiteral("2"));
    QCoro::Task<std::optional<PlaybackSession>> slow = openLater(1);
    waitUntil([&] { return requested(QStringLiteral("2")) > tunerAsks; }, "the slow channel's tuner is asked for");
    tune(2, "zapping on from a channel slow to open still opens the next one");
    require(!played(slow), "the slow channel is not played");
    waitUntil([&] { return open(QStringLiteral("2")) == 0; }, "the slow channel's upstream is closed");
    require(open(QStringLiteral("1")) == 0 && open(QStringLiteral("3")) == 1, "the next channel holds the tuner");
    step("a slow channel is waited for, then closed");

    // A movie resolved while a channel opens supersedes the channel where the
    // provider resolves it, before the opener sees it. The stream the
    // channel opened is closed all the same.
    const std::vector<LibraryItem> libraries = QCoro::waitFor(hub.fetchLibraries());
    const auto movies = std::find_if(libraries.begin(), libraries.end(),
        [](const LibraryItem& library) { return library.collectionType == QStringLiteral("movies"); });
    require(movies != libraries.end(), "the server has a movie library");
    const PagedMovieItems films = QCoro::waitFor(
        hub.fetchBrowsePage(BrowseDescriptor::library(movies->id, movies->collectionType), 0, 1, {}, std::nullopt));
    require(!films.items.empty(), "the movie library has a movie");
    const MovieItem film = QCoro::waitFor(hub.fetchItemDetails(films.items.front().id));
    tunerAsks = requested(QStringLiteral("2"));
    QCoro::Task<std::optional<PlaybackSession>> channel = openLater(1);
    waitUntil([&] { return requested(QStringLiteral("2")) > tunerAsks; }, "the channel's tuner is asked for");
    require(!QCoro::waitFor(playback->resolvePlayback(film, false)).live, "a movie resolves while the channel opens");
    require(!played(channel), "the channel the movie superseded is not played");
    waitUntil(
        [&] {
            return open(QStringLiteral("1")) == 0 && open(QStringLiteral("2")) == 0 && open(QStringLiteral("3")) == 0;
        },
        "the superseded channel's upstream is closed");
    step("a movie picked while a channel opens closes it");
    std::cout << "live jellyfin tv ok\n";
    return 0;
}
