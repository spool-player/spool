#include "LiveJellyfinSession.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "cache/DatabaseManager.h"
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

#include <iostream>

using namespace Spool;
using LiveJellyfin::signIn;
using LiveJellyfin::waitUntil;
using SpoolTests::require;

namespace {

// Open upstream tuner connections per channel number, as the fixture's
// stream server counts them.
QJsonObject tunerConnections(QNetworkAccessManager& network, const QString& statusUrl)
{
    QNetworkReply *reply = network.get(QNetworkRequest { QUrl(statusUrl) });
    QCoro::waitFor(qCoro(reply).waitForFinished());
    reply->deleteLater();
    return QJsonDocument::fromJson(reply->readAll()).object().value(QStringLiteral("open")).toObject();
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
    while (reading.elapsed() < 3000 && bytes.size() < 256 * 1024 && !reply->isFinished()) {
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
    require(tunerConnections(network, statusUrl).value(QStringLiteral("1")).toInt() == 0, "no tuner is open yet");
    PlaybackSource *playback = hub.playback();
    const PlaybackSession first = QCoro::waitFor(playback->resolvePlayback(lineup.items.at(0), false));
    require(first.live && first.runtimeTicks == 0 && first.startTimeTicks == 0 && !first.url.isEmpty(),
        "tuning a channel resolves a live stream with no duration");
    require(readLiveStream(network, playback, first.url) >= 100, "the live stream carries MPEG-TS");
    QCoro::waitFor(playback->reportPlaybackStart(first, 1.0, 100, false));
    QCoro::waitFor(playback->reportPlaybackProgress(first, 20'000'000, false, 1.0, 100, false));
    require(tunerConnections(network, statusUrl).value(QStringLiteral("1")).toInt() == 1,
        "one tuner connection serves the channel");
    step("tuned");

    // Zap: stop the first channel, then tune the second.
    QCoro::waitFor(playback->reportPlaybackStopped(first, 40'000'000, false, 1.0));
    const PlaybackSession second = QCoro::waitFor(playback->resolvePlayback(lineup.items.at(1), false));
    require(second.live && readLiveStream(network, playback, second.url) >= 100, "the next channel plays");
    waitUntil([&] { return tunerConnections(network, statusUrl).value(QStringLiteral("1")).toInt() == 0; },
        "stopping a channel releases its tuner");
    QCoro::waitFor(playback->reportPlaybackStart(second, 1.0, 100, false));
    QCoro::waitFor(playback->reportPlaybackStopped(second, 20'000'000, false, 1.0));
    waitUntil([&] { return tunerConnections(network, statusUrl).value(QStringLiteral("2")).toInt() == 0; },
        "stopping the last channel releases every tuner");
    step("zapped and released");
    std::cout << "live jellyfin tv ok\n";
    return 0;
}
