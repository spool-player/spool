#include "provider/PortableProvider.h"
#include "ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "cache/DatabaseManager.h"
#include "provider/PlaybackSource.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QPointer>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>

using namespace Spool;

namespace {
using SpoolTests::require;

template <typename T> void rejects(QCoro::Task<T> task, const char *code)
{
    try {
        QCoro::waitFor(std::move(task));
    } catch (const std::exception& error) {
        if (QByteArray(error.what()) == code)
            return;
        std::cerr << "expected " << code << ", got " << error.what() << '\n';
        std::exit(1);
    }
    require(false, "operation must reject");
}

PortableProvider *addAccount(ProviderRegistry& registry, const QString& key, const QVariantMap& capabilities)
{
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    PortableProvider *provider = nullptr;
    const auto connection
        = QObject::connect(&registry, &ProviderRegistry::sourceStarted, &loop, [&](Provider *started) {
              provider = qobject_cast<PortableProvider *>(started);
              loop.quit();
          });
    timeout.start(5000);
    const QString id = registry.finishSetup({},
        { { "module", "fixture.test" }, { "account", key }, { "label", key },
            { "configuration", QVariantMap { { "capabilities", capabilities } } } });
    require(!id.isEmpty(), "fixture account admitted");
    if (!provider)
        loop.exec();
    QObject::disconnect(connection);
    require(provider && provider->id() == id, "fixture account starts through registry");
    return provider;
}

QVariantMap page(QVariantList items, bool exhausted = true)
{
    QVariantMap result { { "items", items }, { "exhausted", exhausted } };
    if (!exhausted)
        result.insert("cursor", "next");
    return result;
}
}

SPOOL_TEST_MAIN("portable-provider")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "isolated fixture directory");
    const QByteArray previousCredentials = qgetenv("SPOOL_CREDENTIAL_STORE_DIR");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath("credentials").toUtf8());
    const auto restoreCredentials = qScopeGuard([&] {
        if (previousCredentials.isNull())
            qunsetenv("SPOOL_CREDENTIAL_STORE_DIR");
        else
            qputenv("SPOOL_CREDENTIAL_STORE_DIR", previousCredentials);
    });
    auto package = ProviderFixture::package();
    QFile script(SpoolTests::fixturePath("tests/providers/fixtures/portable-provider.mjs"));
    require(script.open(QIODevice::ReadOnly), "adapter fixture opens");
    package.files["logic/provider.mjs"] = script.readAll();
    QJsonObject manifest = QJsonDocument::fromJson(package.files.value("manifest.json")).object();
    manifest["capabilities"]
        = QJsonArray { "search", "userState", "reporting", "downloads", "suggestions", "segments" };
    // Spool plays only approved origins: the fixture's media host is its own.
    manifest["origins"] = QJsonArray { "https://fixture.invalid" };
    package.files["manifest.json"] = QJsonDocument(manifest).toJson();
    package.manifest = *ProviderManifest::parse(package.files.value("manifest.json"));
    const QString installs = directory.filePath("providers");
    require(ProviderPackage::install(package, installs).has_value(), "adapter fixture installs");
    DatabaseManager database;
    require(database.initialize(directory.filePath("cache.sqlite")), "isolated registry database opens");
    QCoro::waitFor(database.schemaVersionAsync());
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(installs);
    registry.loadModules();
    QCoro::waitFor(registry.restore());
    auto *disabled = addAccount(registry, "disabled", {});
    require(!disabled->search() && !disabled->downloads(), "unsupported optional interfaces are absent");
    require(QCoro::waitFor(disabled->fetchSearchSuggestions()).empty(), "unsupported suggestions return empty");
    QCoro::waitFor(disabled->playback()->reportPlaybackStart({}, 1, 100, false));
    rejects(disabled->searchItems("query"), "unsupported_capability");
    rejects(disabled->setItemFavorite("film", true), "unsupported_capability");
    rejects(disabled->setItemPlayed("film", true), "unsupported_capability");
    rejects(disabled->setItemPlaybackPosition("film", 42), "unsupported_capability");
    rejects(disabled->call("pastPlays"), "unsupported_capability");
    rejects(disabled->negotiateDownload({ "film" }, "download"), "unsupported_capability");
    rejects(disabled->playback()->fetchMediaSegments("film"), "unsupported_capability");
    require(QCoro::waitFor(disabled->call("state")).value("calls").toList().isEmpty(),
        "capability gates and no-op reports never enter JS operations");

    auto *provider = addAccount(registry, "enabled",
        { { "search", true }, { "userState", true }, { "reporting", true }, { "downloads", true },
            { "suggestions", true }, { "segments", true } });
    require(provider->search() && provider->downloads(), "offered capabilities expose interfaces");
    require(provider->capabilities().testFlag(Provider::PastPlays)
            && !disabled->capabilities().testFlag(Provider::PastPlays),
        "the optional dated write needs userState");
    int changes = 0;
    QObject::connect(provider, &Provider::capabilitiesChanged, &app, [&] { ++changes; });
    const auto capabilities = provider->capabilities();
    provider->setCapabilities(capabilities);
    provider->setCapabilities({});
    require(changes == 1 && !provider->search() && !provider->downloads(), "capability updates notify only on change");
    provider->setCapabilities(capabilities);
    const auto configure = [&](const QString& operation, const QVariantMap& rule) {
        QCoro::waitFor(provider->call("configure", { { operation, rule } }));
    };
    require(QCoro::waitFor(provider->fetchSimilarItems("film")).empty(), "missing optional list returns empty");
    require(QCoro::waitFor(provider->fetchLibraryFilterOptions("library")).isEmpty(),
        "missing optional object operation returns empty");
    require(QCoro::waitFor(provider->fetchLatestItems({}, 0)).empty(), "zero limit skips JS");

    configure("relatedMedia",
        { { "result",
            page({ QVariantMap { { "id", "main" }, { "type", "Movie" } },
                QVariantMap { { "id", "trailer" }, { "type", "Video" } },
                QVariantMap { { "id", "trailer" }, { "type", "Video" } },
                QVariantMap { { "id", "folder" }, { "type", "Folder" } },
                QVariantMap { { "id", "placeholder" } } }) } });
    const auto related = QCoro::waitFor(provider->fetchRelatedMedia("main", "trailers"));
    require(related.size() == 1 && related.front().id == "trailer",
        "related media removes self, duplicates and placeholders");
    require(QCoro::waitFor(provider->fetchRelatedMedia("main", "featurettes")).empty(),
        "a kind outside the contract is never asked for");
    configure("seasons",
        { { "result",
            page({ QVariantMap { { "id", "season" } },
                QVariantMap { { "id", "other" }, { "seriesId", "explicit" } } }) } });
    const auto seasons = QCoro::waitFor(provider->fetchSeasons("series"));
    require(seasons.size() == 2 && seasons[0].seriesId == "series" && seasons[1].seriesId == "explicit",
        "partial season metadata inherits only missing series identity");
    for (const QVariantMap& bad : QList<QVariantMap> { { { "items", QVariantMap {} }, { "exhausted", true } },
             page({ QVariantMap { { "title", "missing-id" } } }),
             page({ QVariantMap { { "id", "film" }, { "title", 42 } } }) }) {
        configure("latest", { { "result", bad } });
        rejects(provider->fetchLatestItems(), "invalid_result");
    }
    configure("details", { { "result", QVariantMap {} } });
    rejects(provider->fetchItemDetails("film"), "invalid_result");
    configure("details", { { "result", QVariantMap { { "item", QVariantMap { { "id", "film" } } } } } });
    require(
        QCoro::waitFor(provider->fetchItemDetails("film")).id == "film", "sparse valid details survive prior errors");
    configure("browseIndex",
        { { "result",
            QVariantMap { { "entries",
                QVariantList { 7, QVariantMap { { "label", "ABCDEFGHIJK" }, { "count", 3 } },
                    QVariantMap { { "label", "empty" }, { "count", 0 } }, QVariantMap { { "count", 4 } } } } } } });
    BrowseDescriptor browse;
    browse.kind = BrowseKind::Library;
    const auto index = QCoro::waitFor(provider->fetchBrowseIndex(browse, {}));
    require(index.size() == 1 && index[0].label == "ABCDEFGH" && index[0].count == 3,
        "browse index ignores partial entries and bounds labels");
    const auto window = [](QString id, QString next) {
        return QVariantMap { { "items", QVariantList { QVariantMap { { "id", id } } } }, { "total", 1000 },
            { "seekable", true }, { "exhausted", false }, { "cursor", next } };
    };
    configure("browse",
        { { "windows",
            QVariantMap { { "first", window("100", "opaque") }, { "opaque", window("101", "later") },
                { "later", window("102", "more") } } } });
    const auto block = QCoro::waitFor(provider->fetchBrowsePage(browse, 100, 3, {}, {}));
    require(block.items.size() == 3 && block.items[0].id == "100" && block.items[1].id == "101"
            && block.items[2].id == "102" && block.nextCursor == "more" && block.seekable,
        "a jump follows short pages to fill exactly the requested positions");
    const auto lastArguments = [&] {
        return QCoro::waitFor(provider->call("state")).value("calls").toList().last().toMap().value("args").toMap();
    };
    QVariantMap drawn = window("1", "opaque");
    const QVariantMap random { { "sortBy", "Random" }, { "seed", "visit" }, { "genres", QStringList { "Drama" } } };
    configure("browse", { { "result", drawn } });
    require(!QCoro::waitFor(provider->fetchBrowsePage(browse, 0, 1, random, {})).seekable,
        "random rows have no numbers while the source does not say which order they are in");
    require(lastArguments().value("seed") == "visit" && !lastArguments().value("filters").toMap().contains("seed"),
        "the order is named beside the sort, not among the filters");
    drawn.insert("seed", "visit");
    configure("browse", { { "result", drawn } });
    require(QCoro::waitFor(provider->fetchBrowsePage(browse, 0, 1, random, {})).seekable,
        "a source that keeps the order named can be asked for any row of it");
    QCoro::waitFor(provider->fetchBrowsePage(BrowseDescriptor::boxSet("box"), 0, 1, {}, {}));
    require(lastArguments().value("parentType") == "BoxSet" && lastArguments().value("parentId") == "box"
            && !lastArguments().contains("sortBy"),
        "a collection is asked for as one, in no order of ours");
    configure("browse", { { "result", page({}, false) } });
    rejects(provider->fetchBrowsePage(browse, 100, 3, {}, {}), "invalid_pagination");
    rejects(provider->fetchBrowsePage(browse, 0, 3, {}, {}), "invalid_pagination");
    configure("latest", { { "error", "fixture_failure" } });
    rejects(provider->fetchLatestItems(), "fixture_failure");
    configure("latest", { { "reject", "rejected_result" } });
    rejects(provider->fetchLatestItems(), "rejected_result");
    configure("latest", { { "error", "private credential: fixture-only" } });
    rejects(provider->fetchLatestItems(), "provider_error");
    configure("seasons", { { "result", page({}, false) } });
    rejects(provider->fetchSeasons("series"), "invalid_pagination");

    configure("items", { { "result", page({ QVariantMap { { "id", "b" } }, QVariantMap { { "id", "a" } } }) } });
    const auto ordered = QCoro::waitFor(provider->fetchItemsByIds({ "a", "missing", "b", "a" }));
    require(ordered.size() == 3 && ordered[0].id == "a" && ordered[1].id == "b" && ordered[2].id == "a",
        "batch results restore caller order and duplicate occurrences while omitting missing IDs");
    configure("libraries", { { "result", QVariantMap { { "items", true } } } });
    require(QCoro::waitFor(provider->fetchLibraries()).empty(), "unexpected library container returns empty cleanly");
    configure("libraries",
        { { "result",
            QVariantMap { { "items",
                QVariantList { QVariantMap { { "id", "shelf" }, { "title", "Popular" }, { "placement", "home" } },
                    QVariantMap { { "id", "films" }, { "title", "Films" }, { "placement", "library" } },
                    QVariantMap { { "id", "plain" }, { "title", "Plain" } },
                    QVariantMap { { "id", "odd" }, { "title", "Odd" }, { "placement", "Home" } },
                    QVariantMap { { "id", "number" }, { "title", "Number" }, { "placement", 1 } } } } } } });
    const auto placed = QCoro::waitFor(provider->fetchLibraries());
    require(placed.size() == 5 && placed[0].homeOnly && placed[0].name == "Popular",
        "placement home marks a Home-only library");
    require(std::none_of(placed.begin() + 1, placed.end(), [](const LibraryItem& library) { return library.homeOnly; }),
        "library, missing and unrecognised placements are libraries");
    QCoro::waitFor(provider->call("configure",
        { { "latest", QVariantMap { { "result", page({ QVariantMap { { "id", "new" } } }) } } },
            { "browse",
                QVariantMap { { "windows",
                    QVariantMap { { "first", page({ QVariantMap { { "id", "catalogued" } } }, false) },
                        { "next", page({ QVariantMap { { "id", "second" } } }) } } } } } }));
    const auto latestShelf = QCoro::waitFor(provider->fetchLatestItems("shelf", 20));
    require(latestShelf.size() == 1 && latestShelf[0].id == "new", "a Home-only row prefers the source's latest");
    QCoro::waitFor(provider->call("remove", { { "operations", QVariantList { "latest" } } }));
    const int callsBeforeFallback = QCoro::waitFor(provider->call("state")).value("calls").toList().size();
    const auto browsedShelf = QCoro::waitFor(provider->fetchLatestItems("shelf", 120));
    require(browsedShelf.size() == 2 && browsedShelf[0].id == "catalogued" && browsedShelf[1].id == "second",
        "without latest a Home-only row lists its library");
    const QVariantList shelfCalls = QCoro::waitFor(provider->call("state")).value("calls").toList();
    require(shelfCalls.size() == callsBeforeFallback + 2, "the shelf follows short pages until exhaustion");
    const QVariantMap shelfBrowse = shelfCalls.last().toMap();
    require(shelfBrowse.value("operation") == "browse" && shelfBrowse.value("args").toMap().value("parentId") == "shelf"
            && !shelfBrowse.value("args").toMap().contains("sortBy"),
        "the fallback browses the library in the source's own order");
    require(QCoro::waitFor(provider->fetchLatestItems("films", 20)).empty()
            && QCoro::waitFor(provider->call("state")).value("calls").toList().size() == shelfCalls.size(),
        "an ordinary library without latest keeps no row and is not browsed");
    configure("resolve", { { "result", QVariantMap {} } });
    MovieItem film;
    film.id = "film";
    film.resumeTicks = 100;
    rejects(provider->playback()->resolvePlayback(film, false), "playback_unavailable");
    for (const QString& invalid : QStringList { "-1", "101", "not-a-tick" }) {
        configure("resolve",
            { { "result",
                QVariantMap { { "url", "https://fixture.invalid/file" }, { "timelineOriginTicks", invalid } } } });
        rejects(provider->playback()->resolvePlayback(film, false), "invalid_playback_timeline");
    }
    configure("resolve",
        { { "result",
            QVariantMap { { "url", "https://fixture.invalid/file" },
                { "headers",
                    QVariantMap { { "Authorization", "fixture-only" }, { "bad header", "x" },
                        { "X-Injected", "x\r\nInjected: y" } } },
                { "streams",
                    QVariantList { QVariantMap { { "type", "Subtitle" }, { "external", true },
                                       { "url", "https://other.invalid/sub" } },
                        QVariantMap {
                            { "type", "Subtitle" }, { "external", true }, { "url", "https://fixture.invalid/sub" } },
                        QVariantMap { { "type", "Video" }, { "codec", "h264" } } } } } } });
    const auto session = QCoro::waitFor(provider->playback()->resolvePlayback(film, false));
    require(session.timelineOriginTicks == 0 && session.playMethod == "DirectPlay" && session.mediaStreams.size() == 2
            && session.mediaStreams[0].type == "Video" && session.mediaStreams[1].isExternal
            && provider->playback()->mediaRequestHeaders() == "Authorization: fixture-only\n",
        "partial resolve defaults safely, filters injected headers and excludes cross-origin credential-bearing "
        "subtitles");

    require(
        !session.loudness.trackGainDb && !session.loudness.albumGainDb, "absent loudness leaves file tags available");
    require(session.conversionReasons.isEmpty(), "absent reasons add nothing");
    const auto resolveRate = [&](QVariantMap fields, qint64 ticks = 1'205'000'000) {
        MovieItem item = film;
        item.runtimeTicks = ticks;
        fields.insert("url", "https://fixture.invalid/film.mkv");
        configure("resolve", { { "result", fields } });
        return QCoro::waitFor(provider->playback()->resolvePlayback(item, false));
    };
    const auto rate
        = [&](QVariantMap fields, qint64 ticks = 1'205'000'000) { return resolveRate(fields, ticks).openingBitrate; };
    const QVariantMap length { { "sizeBytes", "903750000" } };
    const QVariantMap direct { { "delivery", length } };
    require(!resolveRate(direct).deliveryBitrate, "a catalogue estimate must not become a permanent delivery rate");
    require(rate(direct) == 60'000'000 && rate({ { "source", length } }) == 60'000'000,
        "a direct file can use the catalogue runtime and either file length, including fractional seconds");
    require(resolveRate({ { "delivery", QVariantMap { { "sizeBytes", "903750000" }, { "bitrate", 50'000'000 } } } })
                    .deliveryBitrate
                == 50'000'000
            && !rate({ { "delivery", length }, { "source", QVariantMap { { "bitrate", 40'000'000 } } } })
            && !rate({ { "delivery", length }, { "source", QVariantMap { { "runtimeTicks", "1200000000" } } } }),
        "the item estimate never outranks explicit rates or edition timing");
    require(!rate(direct, 0) && !rate(direct, 1) && !rate({}) && !rate({ { "delivery", length }, { "live", true } })
            && !rate({ { "delivery", length }, { "playMethod", "Transcode" } })
            && !rate({ { "delivery", length }, { "playMethod", "DirectStream" } })
            && !rate({ { "delivery", length }, { "timelineOriginTicks", "50" } }),
        "only a finite direct file covering the item supplies an in-range estimate");

    const auto reasons = [&](const QVariant& value, const QString& method = "Transcode") {
        configure("resolve",
            { { "result",
                QVariantMap { { "url", "https://fixture.invalid/file" }, { "playMethod", method },
                    { "conversionReasons", value } } } });
        return QCoro::waitFor(provider->playback()->resolvePlayback(film, false)).conversionReasons;
    };
    require(reasons("audioCodec").isEmpty(), "a single string is not a reason list");
    require(reasons(QVariantList { "audioCodec" }, "DirectPlay").isEmpty(), "direct playback has no conversion");
    require(reasons(QVariantList { "future", 3, "audioCodec", "other", "audioCodec", "hdrFormat" }, "DirectStream")
            == QStringList { "future", "audioCodec", "other", "hdrFormat" },
        "keep distinct names in order and skip non-strings");

    const auto resolveGain = [&](const QVariantMap& fields) {
        configure("resolve",
            { { "result",
                QVariantMap { { "url", "https://fixture.invalid/file" }, { "loudness", fields },
                    { "unknownFutureField", 42 } } } });
        return QCoro::waitFor(provider->playback()->resolvePlayback(film, false)).loudness;
    };
    const auto measured = resolveGain({ { "trackGainDb", -9.5 }, { "trackPeak", 0.5 }, { "albumGainDb", -3 },
        { "albumPeak", 1.2 }, { "referenceLufs", -23 } });
    require(measured.trackGainDb == -4.5 && measured.albumGainDb == 2 && measured.trackPeak == 0.5
            && measured.albumPeak == 1.2,
        "normalize both gains to -18 LUFS and preserve linear peaks");
    configure("resolve", { { "nonFiniteGain", true } });
    rejects(provider->playback()->resolvePlayback(film, false), "invalid_result");
    const auto invalid
        = resolveGain({ { "trackGainDb", 61 }, { "albumGainDb", -61 }, { "trackPeak", -1 }, { "albumPeak", 0 } });
    require(!invalid.trackGainDb && !invalid.albumGainDb && !invalid.trackPeak && !invalid.albumPeak,
        "ignore invalid loudness without rejecting playback");
    require(!resolveGain({ { "trackGainDb", "3" }, { "albumGainDb", true } }).trackGainDb, "gains must be numbers");

    // The arguments the source was last given, as it saw them.
    const auto lastArgs = [&] {
        return QCoro::waitFor(provider->call("state")).value("calls").toList().last().toMap().value("args").toMap();
    };
    require(lastArgs() == QVariantMap { { "itemId", "film" }, { "positionTicks", "100" }, { "forceTranscode", false } },
        "a play the viewer opened resolves with exactly the arguments it had before autoAdvance");
    QCoro::waitFor(provider->playback()->resolvePlayback(film, false, true));
    require(lastArgs().value("autoAdvance") == true, "a play Spool moved on to says so");
    const auto chosen = QCoro::waitFor(provider->playback()->resolvePlayback(film, false, false, { 2, -1 }));
    require(lastArgs().value("audioStreamIndex") == 2 && lastArgs().value("subtitleStreamIndex") == -1
            && chosen.requestedStreams == StreamChoice { 2, -1 },
        "the chosen tracks reach the source by their numbers, Off included");

    // Reports: what a source without the new fields is sent, and what `{}` does.
    configure("report", { { "result", QVariantMap {} } });
    PlaybackSession reported;
    reported.itemId = "film";
    reported.mediaSourceId = "edition";
    reported.playSessionId = "play";
    const QVariantMap before { { "event", "progress" }, { "itemId", "film" }, { "variantId", "edition" },
        { "playSessionId", "play" }, { "playMethod", "DirectPlay" }, { "positionTicks", "500" }, { "paused", false },
        { "rate", 1 }, { "volume", 100 }, { "muted", false }, { "audioStreamIndex", -1 }, { "subtitleStreamIndex", -1 },
        { "repeatMode", "RepeatNone" }, { "shuffled", false } };
    auto *playback = provider->playback();
    auto reply = QCoro::waitFor(playback->reportPlaybackProgress(reported, 500, false, 1, 100, false));
    require(lastArgs() == before && !reply.ended && !reply.userState,
        "without the new facts a report is what it was, and {} asks for nothing");
    reported.report = { "seek", true, 9'007'199'254'740'993, 1'700'000'000'123, "restart" };
    QCoro::waitFor(playback->reportPlaybackProgress(reported, 500, false, 1, 100, false));
    QVariantMap detailed = before;
    detailed.insert({ { "reason", "seek" }, { "buffering", true }, { "runtimeTicks", "9007199254740993" },
        { "deviceAt", 1'700'000'000'123.0 } });
    require(lastArgs() == detailed, "progress adds why, when and how long, with exact ticks and no transition");
    reported.live = true;
    QCoro::waitFor(playback->reportPlaybackStopped(reported, 500, false, 1));
    const QVariantMap stop = lastArgs();
    require(stop.value("transition") == "restart" && stop.contains("deviceAt") && !stop.contains("reason")
            && !stop.contains("buffering") && !stop.contains("runtimeTicks"),
        "a stop says what follows; a live stream has no length");
    reported.live = false;

    const auto answer = [&](const QVariantMap& result) {
        configure("report", { { "result", result } });
        return QCoro::waitFor(playback->reportPlaybackProgress(reported, 500, false, 1, 100, false));
    };
    reply = answer({ { "ended",
                         QVariantMap { { "code", "stream_limit" }, { "severity", "error" },
                             { "summary", "Too many streams are playing." } } },
        { "userState", QVariantMap { { "played", false }, { "resumeTicks", "9007199254740993" }, { "later", 1 } } } });
    require(reply.ended && reply.ended->value("code") == "stream_limit" && reply.userState
            && reply.userState->resumeTicks == 9'007'199'254'740'993 && reply.userState->played == false
            && !reply.userState->favorite,
        "an answer ends the play and says what the server holds, unknown fields aside");
    reply = answer({ { "ended", QVariantMap { { "summary", "https://private.invalid/reason" } } } });
    require(reply.ended && reply.ended->value("code") == "playback_ended"
            && !reply.ended->value("summary").toString().contains("private"),
        "a play whose reason cannot be shown has still ended");
    require(answer({ { "ended", true } }).ended.has_value(), "so has one that gives none");
    for (const QVariant& no : QVariantList { false, 0, "", QVariant::fromValue(nullptr) })
        require(!answer({ { "ended", no } }).ended, "`ended: over && {...}` says nothing while the play goes on");
    for (const QVariant& bad : QVariantList { "played", QVariantMap { { "played", "yes" } },
             QVariantMap { { "resumeTicks", -1 } }, QVariantMap { { "favorite", true }, { "resumeTicks", 1.5 } },
             QVariantMap { { "datePlayed", "2026-01-01T00:00:00Z" } } })
        require(!answer({ { "userState", bad } }).userState, "a malformed or empty state is dropped whole");

    // Pickers chain: a stream, then consent for the origin it redirects to.
    QStringList shown;
    QString dismiss;
    const auto picker = QObject::connect(&registry, &ProviderRegistry::componentRequested, &app, [&](QObject *object) {
        auto *screen = qobject_cast<ProviderUiContext *>(object);
        require(screen && screen->role() == "picker", "a pick opens the provider picker");
        const QString kind = screen->arguments().value("kind").toString();
        shown.append(kind);
        if (kind == dismiss)
            screen->close();
        else
            screen->complete({ { kind, kind + "-answer" } });
    });
    const QVariantList chain { QVariantMap { { "kind", "stream" } }, QVariantMap { { "kind", "consent" } } };
    configure(
        "resolve", { { "chain", chain }, { "result", QVariantMap { { "url", "https://fixture.invalid/cdn" } } } });
    const auto chained = QCoro::waitFor(provider->playback()->resolvePlayback(film, false));
    const QVariantMap lastResolve
        = QCoro::waitFor(provider->call("state")).value("calls").toList().last().toMap().value("args").toMap();
    require(chained.url == "https://fixture.invalid/cdn" && shown == QStringList { "stream", "consent" }
            && lastResolve.value("stream") == "stream-answer" && lastResolve.value("consent") == "consent-answer"
            && lastResolve.value("itemId") == "film",
        "chained picks resolve again with every answer until the provider returns a stream");
    shown.clear();
    dismiss = "consent";
    rejects(provider->playback()->resolvePlayback(film, false), "playback_cancelled");
    require(shown == QStringList { "stream", "consent" }, "dismissing a later picker cancels playback");
    shown.clear();
    dismiss.clear();
    configure("resolve", { { "result", QVariantMap { { "pick", QVariantMap { { "kind", "again" } } } } } });
    rejects(provider->playback()->resolvePlayback(film, false), "pick_limit");
    require(shown.size() == 4, "a provider that keeps asking stops after four pickers");
    shown.clear();
    configure(
        "download", { { "chain", chain }, { "result", QVariantMap { { "url", "https://fixture.invalid/cdn" } } } });
    require(
        QCoro::waitFor(provider->negotiateDownload({ "film" }, "download")).url == QUrl("https://fixture.invalid/cdn")
            && shown == QStringList { "stream", "consent" },
        "downloads follow chained picks too");
    shown.clear();
    configure("download", { { "result", QVariantMap { { "pick", QVariantMap { { "kind", "again" } } } } } });
    rejects(provider->negotiateDownload({ "film" }, "download"), "pick_limit");
    require(shown.size() == 4, "a download that keeps asking stops after four pickers");
    QObject::disconnect(picker);

    ArtworkSource::ImageRequest image;
    image.tag = "file:///private";
    require(provider->imageUrl(image).isEmpty(), "artwork without a template rejects non-HTTP tags");
    image.tag = "https://fixture.invalid/image";
    require(provider->imageUrl(image) == image.tag, "absolute HTTP artwork remains usable");
    for (const char *loose : { "https://fixture.invalid/My Poster.jpg", "https://fixture.invalid/a|b.jpg",
             "https://fixture.invalid/100%.jpg" }) {
        image.tag = QString::fromLatin1(loose);
        require(provider->imageUrl(image) == image.tag, "artwork URLs a provider left unescaped remain usable");
    }
    image.tag = "HTTPS://fixture.invalid/Poster.jpg";
    require(provider->imageUrl(image) == QStringLiteral("https://fixture.invalid/Poster.jpg"),
        "artwork keeps a lower-case scheme, which the image loader matches");
    {
        for (const char *badTemplate : { "file://evil.invalid/share/{tag}.jpg",
                 "spool-thumbnail://evil.invalid/share/{tag}.mkv", "file:///{tag}.jpg" }) {
            PortableProvider templated(&registry, provider->id(), "templated", capabilities,
                QVariantMap { { QStringLiteral("artwork"), QString::fromLatin1(badTemplate) } });
            ArtworkSource::ImageRequest badRequest;
            badRequest.itemId = QStringLiteral("film");
            badRequest.tag = QStringLiteral("poster");
            badRequest.imageType = QStringLiteral("Primary");
            badRequest.maxWidth = 300;
            require(
                templated.imageUrl(badRequest).isEmpty(), "templated provider artwork must reject non-HTTP schemes");
        }
    }

    // Worker round-trips are barriers: the pending promise is installed before
    // cancellation/destruction, and release completes it without a timed wait.
    configure("browse", { { "block", true }, { "result", page({}) } });
    auto jump = provider->fetchBrowsePage(browse, 100, 20, {}, {});
    require(QCoro::waitFor(provider->call("state")).value("pending").toInt() == 1, "browse is suspended in JS");
    provider->cancelBrowseJump(browse, 100);
    rejects(std::move(jump), "action_cancelled");
    QCoro::waitFor(provider->call("release"));

    configure("seasons", { { "block", true }, { "result", page({}, false) } });
    auto alias = std::make_unique<PortableProvider>(&registry, provider->id(), "alias", capabilities, QVariantMap {});
    auto listing = alias->fetchSeasons("series");
    require(QCoro::waitFor(provider->call("state")).value("pending").toInt() == 1, "listing is suspended in JS");
    alias.reset();
    QCoro::waitFor(provider->call("release"));
    rejects(std::move(listing), "source_unavailable");
    configure(
        "download", { { "block", true }, { "result", QVariantMap { { "url", "https://fixture.invalid/file" } } } });
    alias = std::make_unique<PortableProvider>(&registry, provider->id(), "alias", capabilities, QVariantMap {});
    auto download = alias->negotiateDownload({ "film" }, "download");
    require(QCoro::waitFor(provider->call("state")).value("pending").toInt() == 1, "download is suspended in JS");
    alias.reset();
    QCoro::waitFor(provider->call("release"));
    rejects(std::move(download), "source_unavailable");
    require(QCoro::waitFor(provider->call("state")).value("pending").toInt() == 0, "all fixture promises released");

    configure("episodes", { { "block", true }, { "result", page({}) } });
    auto episodes = provider->fetchEpisodes("series");
    require(QCoro::waitFor(provider->call("state")).value("pending").toInt() == 1,
        "account removal starts with an active JS operation");
    QPointer<PortableProvider> stopped(provider);
    const QString accountId = provider->id();
    registry.setAccountEnabled(accountId, false);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    require(!stopped && !registry.sourceRunning(accountId), "disabling account destroys its native provider");
    rejects(std::move(episodes), "source_removed");
    return 0;
}
