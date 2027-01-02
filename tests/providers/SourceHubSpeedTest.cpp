#include "ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "cache/DatabaseManager.h"
#include "provider/PlaybackSource.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QNetworkInformation>
#include <QTemporaryDir>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>

using namespace Spool;

namespace {
using SpoolTests::require;
void waitUntil(const std::function<bool()>& condition, const char *message)
{
    require(SpoolTests::waitForEvent(condition), message);
}
QVariantMap transportSample(
    double rate, int requests = 1, int http = 11, qint64 range = 512 * 1024, quint64 samples = 1)
{
    return { { "requests", requests }, { "http-version", http }, { "range-bytes", range }, { "demand-bps", 20'000'000 },
        { "winner", 0 }, { "ordered-bytes-per-second", rate }, { "ttfb-ms", 120.0 },
        { "updated-at-ms", QDateTime::currentMSecsSinceEpoch() }, { "source", 2 }, { "samples", samples } };
}
QVariantMap feedback(quint64 stream, double rate, int requests = 1)
{
    return { { "stream-id", stream }, { "capacity-samples", 1 }, { "selected-requests", requests },
        { "observed-at-ms", QDateTime::currentMSecsSinceEpoch() }, { "primary-origin-match", true },
        { "transport-samples", QVariantList { transportSample(rate, requests) } } };
}
// What a film tells of the line while it plays: bits per second that arrived,
// and bits per second while it waited for data.
QVariantMap film(qint64 delivered, qint64 starved = 0)
{
    QVariantMap reading { { "observed-at-ms", QDateTime::currentMSecsSinceEpoch() }, { "primary-origin-match", true },
        { "delivered-bits-per-second", delivered } };
    if (starved > 0)
        reading.insert("starved-bits-per-second", starved);
    return reading;
}
QVariantMap sampleFor(const QVariantMap& profile, int requests, int http, qint64 range)
{
    for (const QVariant& value : profile.value("transport-samples").toList()) {
        const auto sample = value.toMap();
        if (sample.value("requests").toInt() == requests && sample.value("http-version").toInt() == http
            && sample.value("range-bytes").toLongLong() == range)
            return sample;
    }
    return {};
}
}

SPOOL_TEST_MAIN("source-hub-speed-test")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "temporary directory");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath("credentials").toUtf8());
    auto package = ProviderFixture::package();
    auto manifest = QJsonDocument::fromJson(package.files.value("manifest.json")).object();
    manifest.insert("capabilities", QJsonArray { "speedTest", "streamQuality" });
    manifest.insert("origins",
        QJsonArray { "https://melbourne.invalid", "https://nj.invalid", "https://perth.invalid",
            "https://adelaide.invalid", "https://darwin.invalid", "https://hobart.invalid" });
    package.files["manifest.json"] = QJsonDocument(manifest).toJson();
    package.manifest = *ProviderManifest::parse(package.files.value("manifest.json"));
    // Melbourne's line is seen at its limit, 126 Mbit/s. New Jersey's test
    // ends before its rate settles. The third account has no server to measure.
    package.files["logic/provider.mjs"] = R"JS(
export function createSource(configuration) {
    return {
        describe() { return {capabilities: {speedTest:true, streamQuality:true}}; },
        speedTest(args, host) {
            host.emit('probeStarted', {});
            const far = configuration.origin.indexOf('nj') >= 0;
            return host.delay(far || configuration.slow ? 1500 : 40).then(function() {
                host.emit('probeFinished', {});
                // One account's server has moved: it is measured at an address no film came from yet.
                return {'about-bitrate': far ? 0 : 126000000, 'at-least-bitrate': far ? 80000000 : 130000000,
                    bitrate: far ? 0 : 94500000, parallelRequests:1, origin:configuration.tested || configuration.origin};
            });
        },
        resolve(args, host) {
            host.emit('resolvedPreferences', {
                bitrate: args.preferredMaxBitrate, height: args.preferredMaxHeight,
                local: args.unlimitedLocalNetwork, remux: args.preferRemux, measured: args.measuredBitrate
            });
            // One file is served from a host the account was never approved for.
            return {url:(args.itemId === 'elsewhere' ? 'https://elsewhere.invalid' : configuration.origin)
                + '/movie?token=private-token', variantId:'v',
                source: args.itemId === 'big' ? {bitrate: 60000000} : {}};
        }
    };
}
)JS";
    const QString installs = directory.filePath("providers");
    const QString databasePath = directory.filePath("cache.sqlite");
    require(ProviderPackage::install(package, installs).has_value(), "fixture installs");
    QString melbourne;
    QString nj;
    QString local;
    QVariantMap learnedMelbourne;
    QString melbourneEndpoint;
    const auto status = [](const SourceHub& hub, const QString& account) {
        for (const QVariant& value : hub.speedTestStatus().value("accounts").toList()) {
            if (value.toMap().value("accountId").toString() == account)
                return value.toMap();
        }
        return QVariantMap();
    };
    {
        DatabaseManager database;
        require(database.initialize(databasePath), "database opens");
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        SourceHub hub(&registry);
        QCoro::waitFor(registry.restore());
        hub.setPlaybackActive(true);
        const auto add = [&](const QString& key, const QString& origin) {
            const QString id = registry.finishSetup({},
                { { "module", "fixture.test" }, { "account", key }, { "label", key },
                    { "configuration", QVariantMap { { "origin", origin } } } });
            registry.useAccount(id);
            return id;
        };
        melbourne = add("Melbourne", "https://melbourne.invalid");
        nj = add("NJ", "https://nj.invalid");
        local = add("Local", "file:");
        waitUntil([&] { return hub.sources().size() == 3; }, "accounts start");
        int started = 0;
        int finished = 0;
        int active = 0;
        QHash<QString, QVariantMap> resolvedPreferences;
        QObject::connect(&hub, &SourceHub::accountEvent,
            [&](const QString& account, const QString& type, const QVariantMap& payload) {
                if (type == "probeStarted") {
                    ++started;
                    require(++active == 1, "no server is measured while another is");
                } else if (type == "probeFinished") {
                    ++finished;
                    --active;
                } else if (type == "resolvedPreferences") {
                    resolvedPreferences.insert(account, payload);
                }
            });
        // The probe event is queued before its result reaches the registry.
        const auto settled = [&] {
            const auto accounts = hub.speedTestStatus().value("accounts").toList();
            return finished == 3 && accounts.size() == 3
                && std::none_of(accounts.cbegin(), accounts.cend(),
                    [](const QVariant& value) { return value.toMap().value("running").toBool(); })
                && registry.linkEstimate(melbourne).about > 0 && registry.linkEstimate(nj).atLeast > 0;
        };
        const auto resolve = [&](const QString& account, const char *id = "movie") {
            MovieItem item;
            item.id = hub.scoped(account, QString::fromLatin1(id));
            return QCoro::waitFor(hub.playback()->resolvePlayback(item, false));
        };
        const auto heldTo = [&](const QString& account, const char *id = "movie") {
            resolvedPreferences.remove(account);
            resolve(account, id);
            waitUntil([&] { return resolvedPreferences.contains(account); }, "the source is asked for the film");
            return resolvedPreferences.value(account).value("measured").toLongLong();
        };

        // Right after the start a Home loads its lists and pictures. A test
        // beside them would measure what they leave over, as the television
        // did on 30 Dec: 1.6 Mbit/s on a line that carries fifty times that.
        hub.setPicturesLoading(true);
        hub.setPlaybackActive(false);
        require(!SpoolTests::waitForEvent([&] { return started > 0; }, 13000),
            "no test starts while pictures load, however long they do");
        require(
            hub.speedTestDescription().contains("Not measured yet"), "Settings says plainly that nothing is measured");
        require(heldTo(melbourne) == 0, "a line nobody measured holds no film back");
        hub.setPlaybackActive(false);

        // The viewer's own Measure again does not wait for a quiet moment.
        hub.setMetered(true);
        hub.refreshSpeedTests();
        require(
            !SpoolTests::waitForEvent([&] { return started > 0; }, 500), "not even Measure again spends metered data");
        require(hub.speedTestDescription().contains("save data"), "Settings explains the skipped measurement");
        hub.setMetered(false);
        hub.setMetered(false);
        waitUntil(settled, "Measure again tests every server, one after the other, beside loading pictures");
        require(started == 3, "each server is measured once");
        require(status(hub, melbourne).value("aboutMbps").toDouble() == 126
                && hub.speedTestDescription().contains("Connection speed: 126 Mbps"),
            "a line seen at its limit is shown as its speed");
        require(status(hub, nj).value("aboutMbps").toDouble() == 0
                && status(hub, nj).value("atLeastMbps").toDouble() == 80
                && hub.speedTestDescription().contains("At least 80 Mbps"),
            "a test that ended before the rate settled says at least");
        require(status(hub, local).value("failed").toBool(), "a test without a usable answer failed");
        hub.setPicturesLoading(false);

        started = finished = 0;
        hub.setPlaybackActive(true);
        hub.refreshSpeedTests();
        QCoreApplication::processEvents();
        require(started == 0, "Measure again does not compete with a film");
        hub.setPlaybackActive(false);
        auto *transfer = new QObject(&hub);
        hub.holdSpeedTests(transfer);
        hub.refreshSpeedTests();
        require(!SpoolTests::waitForEvent([&] { return started > 0; }, 500), "no test runs beside a download");
        delete transfer;
        waitUntil(settled, "the tests run when the download is gone");
        require(active == 0 && started == 3, "Measure again tests every server once");

        // The Wi-Fi drops and comes back, or the cable goes in. That alone
        // measures nothing again: what was measured a moment ago still counts
        // on its own kind of network, and another kind asks by itself.
        hub.networkKindChanged();
        require(!status(hub, melbourne).value("pending").toBool() && !status(hub, nj).value("pending").toBool()
                && !status(hub, local).value("pending").toBool()
                && !SpoolTests::waitForEvent([&] { return started > 3; }, 500),
            "a change of network is not Measure again");
        require(!status(hub, local).value("failed").toBool(),
            "a test that failed on the other network may be tried on this one when its hour is over");

        hub.setPlaybackActive(true);
        hub.setPlaybackPreferences(90'000'000, false, true, 2160);
        bool custom = true;
        hub.setPlaybackPreferenceResolver([&](const QString& account) {
            return account == melbourne && custom ? QVariantMap { { "preferredMaxBitrate", qint64(20'000'000) },
                { "preferredMaxHeight", 1080 }, { "unlimitedLocalNetwork", true }, { "preferRemux", false } }
                                                  : QVariantMap {};
        });
        resolvedPreferences.clear();
        resolve(melbourne);
        resolve(nj);
        waitUntil([&] { return resolvedPreferences.contains(melbourne) && resolvedPreferences.contains(nj); },
            "resolved preference events arrive");
        require(resolvedPreferences.value(melbourne).value("bitrate").toLongLong() == 20'000'000
                && resolvedPreferences.value(melbourne).value("height").toInt() == 1080
                && resolvedPreferences.value(melbourne).value("local").toBool()
                && !resolvedPreferences.value(melbourne).value("remux").toBool()
                && resolvedPreferences.value(nj).value("bitrate").toLongLong() == 90'000'000
                && resolvedPreferences.value(nj).value("height").toInt() == 2160
                && !resolvedPreferences.value(nj).value("local").toBool()
                && resolvedPreferences.value(nj).value("remux").toBool(),
            "actual script resolve calls receive only their account's quality preferences");
        require(resolvedPreferences.value(melbourne).value("measured").toLongLong() == 94'500'000
                && resolvedPreferences.value(nj).value("measured").toLongLong() == 0,
            "only a line seen at its limit holds a film back, to three quarters of it");
        custom = false;
        hub.refreshPlaybackPreferences();
        resolvedPreferences.remove(melbourne);
        resolve(melbourne);
        waitUntil(
            [&] { return resolvedPreferences.contains(melbourne); }, "refreshed resolved preference event arrives");
        require(resolvedPreferences.value(melbourne).value("bitrate").toLongLong() == 90'000'000
                && resolvedPreferences.value(melbourne).value("height").toInt() == 2160,
            "clearing a server override restores the global quality preferences at resolve");
        hub.setPlaybackPreferenceResolver({});
        const auto initial = hub.playback()->playbackNetworkProfile();
        require(initial.value("format").toInt() == 3 && initial.value("transport-samples").toList().isEmpty()
                && initial.value("last-selected-requests").toInt() == 1,
            "a speed test teaches the transport nothing about its own requests");
        const QUrl melbourneOrigin = hub.playback()->mediaOrigin();
        const QString movie = hub.scoped(melbourne, "movie");
        hub.noteDownloadSpeed(movie, QUrl(QStringLiteral("https://unrelated.invalid/film")), 300'000'000);
        require(
            !hub.speedTestDescription().contains("At least 300"), "unrelated downloads teach nothing about a server");

        // The film is a measurement too. One that waits for data although it
        // takes all the line gives has seen the line at its limit: the test
        // used four connections on a server that limits each, the film got less.
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, film(30'000'000));
        require(heldTo(melbourne) == 94'500'000, "a film that needs less than the line says nothing against the test");
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, film(8'000'000, 8'000'000));
        require(hub.linkCeiling(melbourne) == 6'000'000 && heldTo(melbourne, "big") == 6'000'000
                && hub.speedTestDescription().contains("Connection speed: 8.0 Mbps"),
            "a film that starved corrects a test that promised more than the film got");
        require(
            registry.linkEstimate(melbourne).wanted == 60'000'000 && !status(hub, melbourne).value("pending").toBool(),
            "a line measured within the hour is not measured again, even if a film wants more");
        // A faster transfer shows the line was not the limit after all, or got better.
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, film(40'000'000));
        require(heldTo(melbourne, "big") == 0 && hub.speedTestDescription().contains("At least 40 Mbps"),
            "what arrived faster than the limit refutes it at once");
        hub.noteDownloadSpeed(movie, melbourneOrigin, 300'000'000);
        require(hub.speedTestDescription().contains("At least 300 Mbps")
                && hub.playback()->playbackNetworkProfile() == initial,
            "a download proves what the line carries without inventing transport measurements");
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, film(4'500'000, 4'500'000));
        require(hub.linkCeiling(melbourne) == 3'375'000, "a line that got worse is believed when a film starves on it");
        // Downloads do not stop for a film. One that runs takes its share of the line.
        auto *download = new QObject(&hub);
        hub.holdSpeedTests(download);
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, film(2'000'000, 2'000'000));
        require(hub.linkCeiling(melbourne) == 3'375'000,
            "a film that waits beside Spool's own download has not seen the line at its limit");
        delete download;
        auto measured = feedback(1, 20'000'000, 2);
        auto privatePoint = transportSample(20'000'000, 2);
        privatePoint["unexpected-private-field"] = "must-not-persist";
        measured["transport-samples"] = QVariantList { privatePoint };
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, measured);
        require(!sampleFor(hub.playback()->playbackNetworkProfile(), 2, 11, 512 * 1024)
                    .contains("unexpected-private-field"),
            "learning retains only the numeric transport profile contract");
        auto partitioned = feedback(1, 21'000'000, 2);
        partitioned["capacity-samples"] = 2;
        partitioned["transport-samples"]
            = QVariantList { transportSample(21'000'000, 2, 20), transportSample(22'000'000, 2, 30),
                  transportSample(25'000'000, 2, 11, 1024 * 1024), transportSample(26'000'000, 16) };
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, partitioned);
        auto repeated = feedback(1, 30'000'000, 2);
        repeated["capacity-samples"] = 3;
        auto winner = transportSample(30'000'000, 2, 11, 512 * 1024, 2);
        winner["winner"] = 1;
        repeated["transport-samples"] = QVariantList { winner };
        const LinkEstimate line = registry.linkEstimate(melbourne);
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, repeated);
        learnedMelbourne = hub.playback()->playbackNetworkProfile();
        require(learnedMelbourne.value("transport-samples").toList().size() == 5
                && learnedMelbourne.value("last-selected-requests").toInt() == 2,
            "equal sample counters on distinct profiles remain independent");
        const auto tcp = sampleFor(learnedMelbourne, 2, 11, 512 * 1024);
        require(tcp.value("ordered-bytes-per-second").toDouble() == 30'000'000 && tcp.value("samples").toInt() == 2
                && tcp.value("source").toInt() == 2 && tcp.value("ttfb-ms").toDouble() == 120
                && tcp.value("updated-at-ms").toLongLong() > 0 && tcp.size() == 10
                && tcp.value("demand-bps").toInt() == 20'000'000 && tcp.value("winner").toInt() == 1,
            "the last playback observation keeps its demand and outcome without a second average");
        const auto sameLine = [&] {
            const LinkEstimate now = registry.linkEstimate(melbourne);
            return now.about == line.about && now.atLeast == line.atLeast && line.about > 0;
        };
        require(sameLine(), "even a fast playback observation cannot raise the measured speed of the line");
        require(
            sampleFor(learnedMelbourne, 2, 20, 512 * 1024).value("ordered-bytes-per-second").toDouble() == 21'000'000
                && sampleFor(learnedMelbourne, 2, 30, 512 * 1024).value("ordered-bytes-per-second").toDouble()
                    == 22'000'000
                && sampleFor(learnedMelbourne, 2, 11, 1024 * 1024).value("ordered-bytes-per-second").toDouble()
                    == 25'000'000
                && sampleFor(learnedMelbourne, 16, 11, 512 * 1024).value("ordered-bytes-per-second").toDouble()
                    == 26'000'000,
            "protocol, range size and request count never contaminate each other");
        for (int invalid = 0; invalid < 16; ++invalid) {
            auto rejected = feedback(2, 90'000'000, 4);
            if (invalid == 0)
                rejected["observed-at-ms"] = QDateTime::currentMSecsSinceEpoch() - 600'000;
            if (invalid == 1)
                rejected["observed-at-ms"] = QDateTime::currentMSecsSinceEpoch() + 60'000;
            if (invalid == 2)
                rejected["capacity-samples"] = 0;
            if (invalid == 3)
                rejected = repeated;
            if (invalid == 4)
                rejected = feedback(2, std::numeric_limits<double>::quiet_NaN(), 4);
            if (invalid == 5)
                rejected["primary-origin-match"] = false;
            if (invalid == 6) {
                rejected = repeated;
                rejected["capacity-samples"] = 4;
            }
            if (invalid >= 7) {
                auto malformed = transportSample(90'000'000, 8);
                if (invalid == 7)
                    malformed["http-version"] = 21;
                if (invalid == 8)
                    malformed["range-bytes"] = -1;
                if (invalid == 9)
                    malformed["requests"] = 2.5;
                if (invalid == 10)
                    malformed["source"] = 1;
                if (invalid == 12)
                    malformed["winner"] = 2;
                if (invalid == 13)
                    malformed["demand-bps"] = -1;
                if (invalid == 14) {
                    malformed["winner"] = 1;
                    malformed["demand-bps"] = 0;
                }
                if (invalid == 15) {
                    malformed["winner"] = 1;
                    malformed["updated-at-ms"] = QDateTime::currentMSecsSinceEpoch() - 8LL * 86400000;
                }
                rejected["transport-samples"] = QVariantList { transportSample(90'000'000, 4), malformed };
            }
            rejected["average-bytes-per-second"] = 100.0;
            if (invalid == 11)
                rejected["transport-samples"] = QVariantList { transportSample(90'000'000, 4, 0, 0) };
            hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, rejected);
            require(hub.playback()->playbackNetworkProfile() == learnedMelbourne,
                "stale, replayed, nonprimary and malformed observations cannot partially mutate learning");
        }
        // A choice that won is believed for a week, an ordinary sample for a day.
        auto low = feedback(2, 337'500, 2);
        auto audio = transportSample(337'500, 2);
        audio["demand-bps"] = 2'000'000;
        audio["winner"] = 1;
        audio["updated-at-ms"] = QDateTime::currentMSecsSinceEpoch() - 2LL * 86400000;
        low["transport-samples"] = QVariantList { audio };
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, low);
        learnedMelbourne = hub.playback()->playbackNetworkProfile();
        require(learnedMelbourne.value("transport-samples").toList().size() == 6 && sameLine(),
            "2.7 Mbit/s playback keeps a separate first guess for another demand without limiting the line");
        auto change = feedback(3, 7'000'000, 3);
        auto replacement = transportSample(7'000'000, 3);
        replacement["winner"] = 1;
        auto otherProtocol = transportSample(7'000'000, 2, 20);
        otherProtocol["winner"] = 1;
        change["transport-samples"] = QVariantList { replacement, otherProtocol };
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, change);
        learnedMelbourne = hub.playback()->playbackNetworkProfile();
        int votes = 0;
        for (const auto& value : learnedMelbourne.value("transport-samples").toList())
            votes += value.toMap().value("winner").toInt();
        require(votes == 3 && sampleFor(learnedMelbourne, 3, 11, 512 * 1024).value("winner").toInt() == 1,
            "a new winner retires the previous one only at matching demand and protocol");
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, feedback(4, 337'500, 3));
        learnedMelbourne = hub.playback()->playbackNetworkProfile();
        require(sampleFor(learnedMelbourne, 3, 11, 512 * 1024).value("winner").toInt() == 0,
            "contrary playback retires the saved choice immediately");
        resolve(nj);
        const QUrl njOrigin = hub.playback()->mediaOrigin();
        hub.playback()->updatePlaybackNetworkProfile(njOrigin, feedback(3, 8'000'000, 4));
        require(hub.playback()->playbackNetworkProfile().value("last-selected-requests").toInt() == 4,
            "the profile reports the count the transport last used");
        auto actualSingle = feedback(4, 6'000'000);
        actualSingle["transport-samples"] = QVariantList { transportSample(6'000'000, 1) };
        hub.playback()->updatePlaybackNetworkProfile(njOrigin, actualSingle);
        const auto actual = sampleFor(hub.playback()->playbackNetworkProfile(), 1, 11, 512 * 1024);
        require(actual.value("source").toInt() == 2 && actual.value("ordered-bytes-per-second").toDouble() == 6'000'000,
            "the transport's samples are kept as it gave them");
        require(registry.recordSpeedTest(nj,
                    { { "origin", njOrigin.toString() }, { "about-bitrate", 0 }, { "at-least-bitrate", 90'000'000 } })
                && sampleFor(hub.playback()->playbackNetworkProfile(), 1, 11, 512 * 1024) == actual
                && sampleFor(hub.playback()->playbackNetworkProfile(), 4, 11, 512 * 1024)
                        .value("ordered-bytes-per-second")
                        .toDouble()
                    == 8'000'000,
            "a later test leaves the transport's samples alone");
        require(!registry.recordSpeedTest(nj, { { "origin", njOrigin.toString() }, { "about-bitrate", 5'000'000 } })
                && !registry.recordSpeedTest(
                    nj, { { "origin", njOrigin.toString() }, { "about-bitrate", 9e6 }, { "at-least-bitrate", 5e6 } })
                && !registry.recordSpeedTest(nj,
                    { { "origin", "https://elsewhere.invalid" }, { "about-bitrate", 0 }, { "at-least-bitrate", 5e6 } })
                && registry.linkEstimate(nj).atLeast == 90'000'000,
            "a result without its numbers, or for a host the account may not reach, changes nothing");
        hub.playback()->updatePlaybackNetworkProfile(njOrigin, feedback(5, 30'000'000, 16));
        require(hub.playback()->playbackNetworkProfile().value("last-selected-requests").toInt() == 16
                && sampleFor(hub.playback()->playbackNetworkProfile(), 16, 11, 512 * 1024)
                        .value("ordered-bytes-per-second")
                        .toDouble()
                    == 30'000'000,
            "sixteen-request playback supplies learning and the last observed count");
        auto distant = feedback(5, 40'000'000, 32);
        distant["capacity-samples"] = 2;
        auto point = transportSample(40'000'000, 32);
        point["path-rtt-ms"] = 285.5;
        distant["transport-samples"] = QVariantList { point };
        hub.playback()->updatePlaybackNetworkProfile(njOrigin, distant);
        const auto profile = hub.playback()->playbackNetworkProfile();
        require(profile.value("last-selected-requests").toInt() == 32
                && sampleFor(profile, 32, 11, 512 * 1024).value("path-rtt-ms").toDouble() == 285.5,
            "a 32-request sample keeps the measured path delay even without a winner");
        QVariantList full;
        for (int index = 0; index < 64; ++index)
            full.append(transportSample(10'000'000 + index * 1000, 1, 30, 256 * 1024 + index * 64 * 1024));
        auto bounded = feedback(6, 10'000'000);
        bounded["transport-samples"] = full;
        hub.playback()->updatePlaybackNetworkProfile(njOrigin, bounded);
        const auto learnedNj = hub.playback()->playbackNetworkProfile();
        require(learnedNj.value("transport-samples").toList().size() == 64,
            "an origin retains at most 64 effective profiles after merging new evidence");
        require(registry.linkEstimate(nj).atLeast == 90'000'000,
            "the transport's samples never push out what is known of the line");
        full.append(transportSample(11'000'000, 2, 30));
        bounded["stream-id"] = 7;
        bounded["transport-samples"] = full;
        hub.playback()->updatePlaybackNetworkProfile(njOrigin, bounded);
        require(hub.playback()->playbackNetworkProfile() == learnedNj,
            "oversized feedback is rejected atomically instead of truncating its meaning");
        hub.playback()->updatePlaybackNetworkProfile(melbourneOrigin, feedback(8, 99'000'000));
        require(hub.playback()->playbackNetworkProfile() == learnedNj,
            "delayed feedback from another media origin is not attributed to the current server");
        resolve(local);
        require(hub.playback()->playbackNetworkProfile().value("transport-samples").toList().isEmpty()
                && hub.linkCeiling(local) == 0,
            "local media never inherits a remote line");
        resolve(melbourne);
        require(hub.playback()->playbackNetworkProfile() == learnedMelbourne,
            "switching back restores the owning endpoint profile");
    }
    {
        DatabaseManager database;
        require(database.initialize(databasePath), "database reopens");
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        SourceHub hub(&registry);
        QCoro::waitFor(registry.restore());
        hub.setPlaybackActive(true);
        waitUntil([&] { return hub.sources().size() == 3; }, "accounts restore after process lifetime");
        // What the starved film found lasts for the next film, and the next start.
        require(hub.linkCeiling(melbourne) == 3'375'000 && registry.linkEstimate(nj).atLeast == 90'000'000,
            "what is known of a line survives a restart");
        hub.setMetered(true);
        require(
            hub.speedTestDescription().contains("Connection speed: 4.5 Mbps"), "metered startup keeps what is known");
        int automatic = 0;
        QObject::connect(&hub, &SourceHub::accountEvent, &hub, [&](const QString& account, const QString& type) {
            if (type == "probeStarted") {
                require(account == local, "a server whose line is known is not measured at every start");
                ++automatic;
            }
        });
        hub.setPlaybackActive(false);
        hub.setMetered(false);
        waitUntil([&] { return automatic == 1; }, "only the account without a number gets a test");
        hub.setMetered(true);
        hub.setPlaybackActive(true);
        MovieItem item;
        item.id = hub.scoped(melbourne, "movie");
        item.itemType = QStringLiteral("Audio");
        QList<QUrl> wanted;
        QStringList wantedTypes;
        QObject::connect(
            hub.playback(), &PlaybackSource::mediaOriginWanted, &hub, [&](const QUrl& origin, const QString& type) {
                wanted.append(origin);
                wantedTypes.append(type);
            });
        QCoro::waitFor(hub.playback()->resolvePlayback(item, false));
        require(wanted.size() == 1 && !wanted.first().isEmpty() && wanted.first() == hub.playback()->mediaOrigin(),
            "a restarted app names the origin of an account's last play before its first play resolves");
        require(wantedTypes == QStringList { QStringLiteral("Audio") },
            "the player is told what kind of item the play is for");
        // Files on hosts the account was never approved for are refused once
        // resolved (the fixture cannot be granted origins), after the play has
        // named its origin.
        const auto wantedFor = [&](const QString& account, const char *id, bool refused = false) {
            MovieItem next;
            next.id = hub.scoped(account, QString::fromLatin1(id));
            wanted.clear();
            QString error;
            try {
                QCoro::waitFor(hub.playback()->resolvePlayback(next, false));
            } catch (const std::exception& failure) {
                error = QString::fromLatin1(failure.what());
            }
            require(error == (refused ? "origin_denied" : ""), "only an unapproved media host is refused");
            require(wanted.size() == 1, "every play names its origin once, known or not");
            return wanted.first();
        };
        require(wantedFor(local, "movie").isEmpty(), "an account that has played from no approved origin names none");
        require(wantedFor(melbourne, "elsewhere", true) == QUrl(QStringLiteral("https://melbourne.invalid")),
            "an account names the origin its last play came from");
        require(wantedFor(melbourne, "movie") == QUrl(QStringLiteral("https://melbourne.invalid")),
            "a refused host never becomes the origin an account names");
        require(hub.playback()->playbackNetworkProfile() == learnedMelbourne,
            "actual playback learning survives registry and database restart");
        auto root = QJsonDocument::fromJson(QCoro::waitFor(database.loadSettingAsync("providers/accounts/2")).toUtf8())
                        .object();
        const QByteArray learning = QJsonDocument(QJsonObject { { "profiles", root.value("networkProfiles") },
                                                      { "endpoints", root.value("networkEndpoints") } })
                                        .toJson();
        require(!learning.contains("melbourne") && !learning.contains("nj.invalid")
                && !learning.contains("private-token") && !learning.contains("https://")
                && !learning.contains("must-not-persist"),
            "learning storage contains only endpoint hashes and numeric data, not addresses or credentials");
        auto profiles = root.value("networkProfiles").toObject();
        melbourneEndpoint = root.value("networkEndpoints").toObject().value(melbourne).toString();
        require(profiles.value(melbourneEndpoint).toObject().value("format").toInt() == 6,
            "the learned payload format is stored on each origin, independent of the account envelope");
        const QString njEndpoint = root.value("networkEndpoints").toObject().value(nj).toString();
        require(profiles.value(njEndpoint).toObject().value("transport-samples").toArray().size() == 64,
            "the persistent origin history itself is bounded, not only the playback view");
        // An earlier build's profile for one server, and for the other a line
        // measured slow two hours ago that a film has since wanted more of.
        const int medium
            = QNetworkInformation::instance() ? int(QNetworkInformation::instance()->transportMedium()) : 0;
        const qint64 earlier = QDateTime::currentMSecsSinceEpoch() - 2LL * 60 * 60 * 1000;
        const auto stored = [](int requests, int days, int won) {
            auto sample = transportSample(9'000'000, requests);
            sample["winner"] = won;
            sample["updated-at-ms"] = QDateTime::currentMSecsSinceEpoch() - days * 86400000LL;
            return QJsonObject::fromVariantMap(sample);
        };
        profiles.insert(njEndpoint,
            QJsonObject { { "format", 5 }, { "medium", medium }, { "last-selected-requests", 8 },
                { "updated-at-ms", earlier },
                { "transport-samples",
                    QJsonArray { QJsonObject { { "requests", 1 }, { "http-version", 20 }, { "receive-profile", 0 },
                        { "receive-bytes", 0 }, { "range-bytes", 512 * 1024 },
                        { "ordered-bytes-per-second", 200'000.0 }, { "ttfb-ms", 544.0 }, { "updated-at-ms", earlier },
                        { "source", 2 }, { "samples", 1 }, { "winner", 1 }, { "demand-bps", 1'000'000 } } } },
                { "link",
                    QJsonObject { { "about", 2'600'000 }, { "about-at-ms", earlier }, { "at-least", 2'600'000 },
                        { "at-least-at-ms", earlier }, { "tested-at-ms", earlier } } } });
        profiles.insert(melbourneEndpoint,
            QJsonObject { { "format", 6 }, { "medium", medium }, { "last-selected-requests", 1 },
                { "updated-at-ms", earlier },
                { "transport-samples", QJsonArray { stored(1, 6, 1), stored(2, 8, 1), stored(3, 2, 0) } },
                { "link",
                    QJsonObject { { "about", 2'600'000 }, { "about-at-ms", earlier }, { "at-least", 2'600'000 },
                        { "at-least-at-ms", earlier }, { "tested-at-ms", earlier }, { "wanted", 60'000'000 },
                        { "wanted-at-ms", earlier } } } });
        root.insert("networkProfiles", profiles);
        QVariantMap settings { { "providers/accounts/2",
            QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)) } };
        QCoro::waitFor(database.saveSettings(std::move(settings)));
    }
    {
        DatabaseManager database;
        require(database.initialize(databasePath), "database reopens with an earlier evening's speed");
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        SourceHub hub(&registry);
        QCoro::waitFor(registry.restore());
        hub.setPlaybackActive(true);
        waitUntil([&] { return hub.sources().size() == 3; }, "all accounts survive what an earlier build stored");
        require(registry.linkEstimate(nj).atLeast == 0 && registry.linkEstimate(nj).about == 0
                && registry.playbackNetworkProfile(nj).value("transport-samples").toList().isEmpty()
                && registry.playbackNetworkProfile(nj).value("last-selected-requests").toInt() == 1,
            "an earlier build's curve counts for nothing: not as a speed, not as a number of connections");
        const auto kept = registry.playbackNetworkProfile(melbourne).value("transport-samples").toList();
        require(kept.size() == 1 && kept.first().toMap().value("requests").toInt() == 1,
            "a choice that won counts for a week, another sample for a day");
        require(hub.speedTestDescription().contains("Connection speed: 2.6 Mbps")
                && hub.linkCeiling(melbourne) == 1'950'000,
            "a slow line of two hours ago still counts until it is measured again");
        QStringList again;
        QObject::connect(&hub, &SourceHub::accountEvent, &hub, [&](const QString& account, const QString& type) {
            if (type == "probeFinished")
                again.append(account);
        });
        // Nothing asked for it: the line corrects itself.
        hub.setPlaybackActive(false);
        waitUntil(
            [&] {
                return again.contains(melbourne) && hub.speedTestDescription().contains("Connection speed: 126 Mbps");
            },
            "a low number that held a film back is measured again by itself after an hour");
        waitUntil([&] { return again.contains(nj) && registry.linkEstimate(nj).atLeast == 80'000'000; },
            "a server left without a number is measured by itself");
    }
    {
        // However things fall out, Spool starts a test of one server by
        // itself once an hour at most.
        DatabaseManager database;
        require(database.initialize(databasePath), "database reopens for a third evening");
        ProviderRegistry registry(&database);
        registry.setInstallDirectory(installs);
        registry.loadModules();
        SourceHub hub(&registry);
        QCoro::waitFor(registry.restore());
        hub.setPlaybackActive(true);
        waitUntil([&] { return hub.sources().size() == 3; }, "the accounts are back");
        QHash<QString, int> started;
        QVariant heldTo;
        QObject::connect(&hub, &SourceHub::accountEvent, &hub,
            [&](const QString& account, const QString& type, const QVariantMap& payload) {
                if (type == "probeStarted")
                    ++started[account];
                else if (type == "resolvedPreferences")
                    heldTo = payload.value("measured");
            });
        const auto add = [&](const QString& key, const QVariantMap& configuration) {
            const QString id = registry.finishSetup({},
                { { "module", "fixture.test" }, { "account", key }, { "label", key },
                    { "configuration", configuration } });
            registry.useAccount(id);
            return id;
        };

        // A server moves to another address and keeps its account. Its last
        // film came from the old one, its test measures the new one.
        const QString moved
            = add("Moved", { { "origin", "https://perth.invalid" }, { "tested", "https://darwin.invalid" } });
        waitUntil([&] { return hub.sources().size() == 4; }, "the moved server's account starts");
        MovieItem big;
        big.id = hub.scoped(moved, "big");
        QCoro::waitFor(hub.playback()->resolvePlayback(big, false));
        hub.playback()->updatePlaybackNetworkProfile(hub.playback()->mediaOrigin(), film(20'000'000));
        require(registry.linkEstimate(moved).atLeast == 20'000'000 && status(hub, moved).value("pending").toBool(),
            "a film that got less than films here want asks for a test");
        hub.setPlaybackActive(false);
        waitUntil([&] { return registry.linkEstimate(moved).about == 126'000'000; },
            "what was measured at the new address is the account's number, though its last film came from the old");
        require(!SpoolTests::waitForEvent([&] { return started.value(moved) > 1; }, 3000)
                && hub.linkCeiling(moved) == 94'500'000 && !status(hub, moved).value("pending").toBool(),
            "and its test is made once, not again and again");

        // Pictures start loading beside a test that Spool started by itself.
        hub.setPlaybackActive(true);
        const QString fresh = add("Fresh", { { "origin", "https://adelaide.invalid" }, { "slow", true } });
        waitUntil([&] { return hub.sources().size() == 5; }, "a new server's account starts");
        hub.setPlaybackActive(false);
        waitUntil([&] { return started.value(fresh) == 1; },
            "a server without a number is measured by itself when it is quiet");
        hub.setPicturesLoading(true);
        require(!status(hub, fresh).value("running").toBool(), "a test that pictures load beside is given up");
        hub.setPicturesLoading(false);
        require(!SpoolTests::waitForEvent([&] { return started.value(fresh) > 1; }, 14000)
                && registry.linkEstimate(fresh).atLeast == 0,
            "what it saw is not kept, and Spool does not start it again when it is quiet: that hour has had its test");
        require(hub.speedTestDescription().contains("Fresh: Not measured yet"),
            "Settings says that this server is not measured yet");
        hub.refreshSpeedTests();
        waitUntil([&] { return registry.linkEstimate(fresh).about == 126'000'000; },
            "Measure again measures it at once all the same");

        // The moved server's account is set up again at a third address.
        // What was measured to the old one says nothing of the new.
        hub.setPlaybackActive(true);
        int setUp = 0;
        QObject::connect(&registry, &ProviderRegistry::accountSelectionFinished, &hub, [&] { ++setUp; });
        const QVariantMap hobart { { "origin", "https://hobart.invalid" }, { "server", "https://hobart.invalid" } };
        require(hub.linkCeiling(moved) == 94'500'000 && add("Moved", hobart) == moved,
            "signing in again finds the account, which has a number from its old address");
        waitUntil([&] { return hub.linkCeiling(moved) == 0; },
            "an account set up again at another address has no number from the old one");
        heldTo = -1;
        QCoro::waitFor(hub.playback()->resolvePlayback(big, false));
        waitUntil([&] { return heldTo.toLongLong() == 0; }, "and its first film from there is not held to it");
        // The same address with a new sign-in is the same line.
        require(registry.updateLinkEstimate(
                    moved, {}, [](LinkEstimate& link, qint64 now) { return link.limited(8'000'000, now); })
                && hub.linkCeiling(moved) == 6'000'000,
            "the new address is measured");
        setUp = 0;
        QVariantMap renewed = hobart;
        renewed.insert("token", "renewed");
        require(add("Moved", renewed) == moved, "signing in again at the same address");
        waitUntil([&] { return setUp > 0; }, "the account starts again");
        require(hub.linkCeiling(moved) == 6'000'000, "keeps what was measured there");

        // What changes while an account still opens is replaced by what opens.
        const auto opened = [&] {
            return std::ranges::none_of(
                registry.accounts(), [](const QVariant& entry) { return entry.toMap().value("pending").toBool(); });
        };
        waitUntil(opened, "the new sign-in has opened");

        // Hobart was a relay. The direct address works again, and its number
        // is known: the next film must not be made small for the relay.
        int told = 0;
        QObject::connect(&hub, &SourceHub::streamingQualityChanged, &hub, [&] { ++told; });
        registry.updateConfiguration(moved, { { "server", "https://darwin.invalid" } });
        require(hub.linkCeiling(moved) == 94'500'000 && told > 0,
            "an account whose server answers at another address goes by what is known of that one");
        heldTo = -1;
        QCoro::waitFor(hub.playback()->resolvePlayback(big, false));
        waitUntil([&] { return heldTo.toLongLong() == 94'500'000; }, "and so does its first film from there");
        registry.updateConfiguration(moved, { { "server", "https://hobart.invalid" } });
        require(hub.linkCeiling(moved) == 6'000'000, "back behind the relay, the relay's number counts again");
        // The direct address returns while that film still plays. What it goes
        // on to tell of the relay does not take the account back there.
        registry.updateConfiguration(moved, { { "server", "https://darwin.invalid" } });
        hub.playback()->updatePlaybackNetworkProfile(hub.playback()->mediaOrigin(), feedback(1, 600'000));
        require(!registry.playbackNetworkProfile(moved, QUrl("https://hobart.invalid"))
                    .value("transport-samples")
                    .toList()
                    .isEmpty(),
            "what the film tells is kept for its own address");
        require(hub.linkCeiling(moved) == 94'500'000, "and the next film goes by the direct one");
        registry.updateConfiguration(moved, { { "server", "https://hobart.invalid" } });
        require(hub.linkCeiling(moved) == 6'000'000, "the relay counts once more");
        registry.restartAccount(moved, { { "server", "https://darwin.invalid" } });
        waitUntil([&] { return hub.linkCeiling(moved) == 94'500'000; },
            "a server found at another address while its account starts counts the same");
        waitUntil([&] { return opened() && registry.sourceRunning(moved); }, "the account runs again");
        QCoro::waitFor(hub.playback()->resolvePlayback(big, false));
        hub.playback()->updatePlaybackNetworkProfile(hub.playback()->mediaOrigin(), feedback(1, 700'000));
        require(hub.linkCeiling(moved) == 6'000'000, "its films come from a host of their own");
        registry.updateConfiguration(moved, { { "server", "https://perth.invalid" } });
        require(hub.linkCeiling(moved) == 6'000'000, "whose number stays when only the server's address changes");

        // Removing an account wipes what was learned of its server, unless
        // another account plays from the same one.
        const QString housemate = add("Housemate", { { "origin", "https://melbourne.invalid" } });
        waitUntil([&] { return hub.sources().size() == 6; }, "a second account at Melbourne starts");
        MovieItem shared;
        shared.id = hub.scoped(housemate, "movie");
        QCoro::waitFor(hub.playback()->resolvePlayback(shared, false));
        hub.playback()->updatePlaybackNetworkProfile(hub.playback()->mediaOrigin(), feedback(1, 9'000'000));
        const auto learned = [&] {
            return QJsonDocument::fromJson(QCoro::waitFor(database.loadSettingAsync("providers/accounts/2")).toUtf8())
                .object();
        };
        const auto remove = [&](const QString& account) {
            registry.removeAccount(account);
            waitUntil(
                [&] {
                    return std::ranges::none_of(
                        registry.accountList(), [&](const auto& entry) { return entry.id == account; });
                },
                "the account is removed");
            return learned().value("networkProfiles").toObject();
        };
        require(remove(melbourne).contains(melbourneEndpoint) && registry.linkEstimate(housemate).about > 0,
            "what is known of a server stays while another account uses it");
        require(!remove(housemate).contains(melbourneEndpoint), "and goes with the last account there");
        for (const QString& account : { nj, local, moved, fresh })
            remove(account);
        require(learned().value("networkProfiles").toObject().isEmpty()
                && learned().value("networkEndpoints").toObject().isEmpty(),
            "nothing learned outlives the accounts");
    }
    return 0;
}
