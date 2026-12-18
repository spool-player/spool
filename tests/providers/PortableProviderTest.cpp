#include "provider/PortableProvider.h"
#include "ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "cache/DatabaseManager.h"
#include "provider/PlaybackSource.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"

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
    manifest["optionalCapabilities"] = QJsonArray { "subtitleSearch" };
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
    registry.approveCapabilities("fixture.test", { "subtitleSearch" });
    SourceHub hub(&registry);
    auto *disabled = addAccount(registry, "disabled", {});
    require(!disabled->search() && !disabled->downloads(), "unsupported optional interfaces are absent");
    require(QCoro::waitFor(disabled->fetchSearchSuggestions()).empty(), "unsupported suggestions return empty");
    QCoro::waitFor(disabled->playback()->reportPlaybackStart({}, 1, 100, false));
    rejects(disabled->searchItems("query"), "unsupported_capability");
    rejects(disabled->setItemFavorite("film", true), "unsupported_capability");
    rejects(disabled->setItemPlayed("film", true), "unsupported_capability");
    rejects(disabled->setItemPlaybackPosition("film", 42), "unsupported_capability");
    rejects(disabled->searchSubtitles({ "film", {}, { "eng" } }, "sub"), "unsupported_capability");
    rejects(disabled->downloadSubtitle({ "film", {}, "id" }, "sub"), "unsupported_capability");
    rejects(disabled->negotiateDownload({ "film" }, "download"), "unsupported_capability");
    rejects(disabled->playback()->fetchMediaSegments("film"), "unsupported_capability");
    require(QCoro::waitFor(disabled->call("state")).value("calls").toList().isEmpty(),
        "capability gates and no-op reports never enter JS operations");

    auto *provider = addAccount(registry, "enabled",
        { { "search", true }, { "userState", true }, { "reporting", true }, { "downloads", true },
            { "subtitleSearch", true }, { "suggestions", true }, { "segments", true } });
    require(provider->search() && provider->downloads(), "offered capabilities expose interfaces");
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
    {
        const auto film = hub.scoped(provider->id(), "film");
        require(hub.subtitleSearchAvailable(film) && !hub.subtitleSearchAvailable(hub.scoped(disabled->id(), "film")),
            "subtitle availability follows the owning account");
        require(subtitleLanguage("en") == "eng" && subtitleLanguage("eng") == "eng" && subtitleLanguage("ger") == "ger"
                && subtitleLanguage("deu") == "ger" && subtitleLanguage("pt-BR") == "por"
                && subtitleLanguage("pob") == "por",
            "normalise subtitle language aliases");
        rejects(hub.searchSubtitles({ film, {}, {} }, "sub"), "invalid_languages");
        rejects(hub.searchSubtitles({ film, {}, { "eng", "ger", "por", "spa" } }, "sub"), "invalid_languages");
        require(QCoro::waitFor(provider->call("state")).value("calls").toList().isEmpty(),
            "invalid queries stay out of JS");
        QVariantList rows { QVariantMap { { "id", 42 }, { "title", "bad" }, { "language", "eng" } } };
        for (int i = 0; i < 205; ++i)
            rows.append(QVariantMap { { "id", QString::number(i) }, { "language", "en" },
                { "title", "a\nb" + QString(220, 'x') }, { "comment", QString(130, 'y') },
                { "uploadedAt", "0001-01-01" }, { "unknown", true } });
        configure("subtitleSearch", { { "result", QVariantMap { { "candidates", rows }, { "incomplete", true } } } });
        const auto results = QCoro::waitFor(hub.searchSubtitles({ film, {}, { "en" } }, "sub"));
        require(results.incomplete && results.candidates.size() == 200, "cap valid candidates");
        const auto first = results.candidates.first().toMap();
        require(first.value("id") == "0" && first.value("language") == "eng"
                && first.value("title").toString().startsWith("a b") && first.value("title").toString().size() == 200
                && first.value("comment").toString().size() == 120 && !first.contains("uploadedAt")
                && !first.contains("unknown"),
            "sanitize result rows");
        SubtitleChoice choice { film, "variant", "12345678:id", "abcdef01:pending" };
        configure("subtitleDownload", { { "result", QVariantMap { { "pending", "next" }, { "retryAfterMs", 100 } } } });
        const auto pending = QCoro::waitFor(hub.downloadSubtitle(choice, "sub"));
        require(pending.pending == "next" && pending.retryAfterMs == 500, "bound pending delay");
        const auto sent
            = QCoro::waitFor(provider->call("state")).value("calls").toList().last().toMap().value("args").toMap();
        require(sent.value("itemId") == "film" && sent.value("candidateId") == choice.candidateId
                && sent.value("pending") == choice.pending,
            "only item IDs are unscoped");
        QVariantMap track { { "type", "Subtitle" }, { "index", -1 }, { "external", true },
            { "url", "https://fixture.invalid/sub" } };
        configure("subtitleDownload", { { "result", QVariantMap {} } });
        rejects(hub.downloadSubtitle(choice, "sub"), "subtitle_invalid");
        configure("subtitleDownload", { { "result", QVariantMap { { "track", track } } } });
        rejects(hub.downloadSubtitle(choice, "sub"), "subtitle_invalid");
        track.insert("fetch", QVariantMap {});
        configure("subtitleDownload", { { "result", QVariantMap { { "track", track }, { "saved", true } } } });
        const auto ready = QCoro::waitFor(hub.downloadSubtitle(choice, "sub"));
        require(ready.saved && ready.track.nativeFetch, "ready track opts into native fetching");
        track.insert("url", "/relative");
        configure("subtitleDownload", { { "result", QVariantMap { { "track", track } } } });
        rejects(hub.downloadSubtitle(choice, "sub"), "subtitle_invalid");
    }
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
            { "browse", QVariantMap { { "result", page({ QVariantMap { { "id", "catalogued" } } }, false) } } } }));
    const auto latestShelf = QCoro::waitFor(provider->fetchLatestItems("shelf", 20));
    require(latestShelf.size() == 1 && latestShelf[0].id == "new", "a Home-only row prefers the source's latest");
    QCoro::waitFor(provider->call("remove", { { "operations", QVariantList { "latest" } } }));
    const int callsBeforeFallback = QCoro::waitFor(provider->call("state")).value("calls").toList().size();
    const auto browsedShelf = QCoro::waitFor(provider->fetchLatestItems("shelf", 120));
    require(browsedShelf.size() == 1 && browsedShelf[0].id == "catalogued",
        "without latest a Home-only row lists its library");
    const QVariantList shelfCalls = QCoro::waitFor(provider->call("state")).value("calls").toList();
    require(shelfCalls.size() == callsBeforeFallback + 1, "the fallback asks for the first page only");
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

    configure("resolve",
        { { "result",
            QVariantMap { { "url", "https://fixture.invalid/video" },
                { "streams",
                    QVariantList { QVariantMap { { "type", "Subtitle" }, { "external", true },
                                       { "url", "https://other.invalid/sub" }, { "fetch", QVariantMap {} } },
                        QVariantMap { { "type", "Subtitle" }, { "external", true },
                            { "url", "https://fixture.invalid/unsafe" }, { "fetch", true } } } } } } });
    auto deferred = QCoro::waitFor(provider->playback()->resolvePlayback(film, false));
    require(deferred.mediaStreams.size() == 1 && deferred.mediaStreams.front().nativeFetch,
        "foreign subtitle allowed only through native fetch");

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
