#include "app/SettingsController.h"
#include "app/AudioChainFile.h"
#include "app/FilterCatalog.h"

#include "app/ArtworkService.h"
#include "app/LocalizationManager.h"
#include "cache/DatabaseManager.h"
#include "diagnostics/InputLatencyMonitor.h"
#include "platform/PlatformCapabilities.h"
#include "platform/PlatformPaths.h"
#include "platform/PlatformSettingsPolicy.h"

#include "RecordingArtworkSource.h"
#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QCoroTask>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <algorithm>
#include <cstdlib>
#include <iostream>

using Spool::ArtworkService;
using Spool::DatabaseManager;
using Spool::MovieItem;
using Spool::SettingsController;

namespace {

using SpoolTests::require;

void migratesLegacyNightMode(DatabaseManager& database)
{
    namespace Filters = Spool::AudioFilters;
    const QString key = QString::fromLatin1(Filters::ProfileKey);
    const QString legacy = QStringLiteral("settings/nightMode");
    QCoro::waitFor(database.saveSettings({ { legacy, QStringLiteral(" YES ") } }));
    SettingsController settings(&database, nullptr, nullptr);
    QCoro::waitFor(settings.loadLocalAsync());
    QString error;
    auto profile = Filters::decodeProfile(settings.value(key).toString(), error);
    require(profile && profile->defaultStack.entries.size() == 2 && settings.nightModeEnabled(),
        "legacy night mode migrates separate dynamics and speaker EQ entries");
    const auto eqId = QString::fromLatin1(Filters::SpeakerEqId);
    require(profile->defaultStack.entries.last().id == eqId && profile->defaultStack.entries.last().enabled,
        "migration preserves the speaker EQ on the default output");
    require(QCoro::waitFor(database.loadSettingAsync(key)) == settings.value(key).toString(),
        "the migrated profile must persist");
    settings.setNightModeEnabled(false);
    QCoro::waitFor(settings.loadLocalAsync());
    profile = Filters::decodeProfile(settings.value(key).toString(), error);
    require(
        profile && Filters::activeChain(*profile).contains(profile->find(eqId)->chain) && !settings.nightModeEnabled(),
        "switching Night mode off preserves the independent speaker EQ after reload");
    settings.setNightModeEnabled(true);
    require(
        settings.activeAudioFilterNames().size() == 2, "switching Night mode back on restores dynamics alongside EQ");
    settings.setNightModeEnabled(false);
    require(settings.setAudioFilterEnabled(eqId, false).isEmpty(), "disable EQ independently");

    auto definition = profile->filters.first().definition().toVariantMap();
    definition.insert(QStringLiteral("name"), QStringLiteral("Quieter"));
    definition.insert(QStringLiteral("chain"), QStringLiteral("volume=0.5"));
    require(settings.saveAudioFilter({}, definition).isEmpty(), "create a user filter through the editor API");
    const auto created = settings.audioFilters().last().toMap();
    const QString id = created.value(QStringLiteral("id")).toString();
    require(!id.isEmpty() && !created.value(QStringLiteral("enabled")).toBool(), "new filters start disabled");
    require(settings.setAudioFilterEnabled(id, true).isEmpty() && settings.setAudioFilterStarred(id, true).isEmpty()
            && settings.moveAudioFilter(id, -1).isEmpty(),
        "the editor can enable, star and reorder a user filter");
    definition.insert(QStringLiteral("chain"), QStringLiteral("volume=1,amovie=secret"));
    require(!settings.saveAudioFilter(id, definition).isEmpty(), "an invalid edit must retain its previous definition");
    QCoro::waitFor(settings.loadLocalAsync());
    const auto edited = settings.audioFilterStack({}).at(1).toMap();
    require(edited.value(QStringLiteral("id")) == id && edited.value(QStringLiteral("starred")).toBool()
            && edited.value(QStringLiteral("chain")) == QStringLiteral("volume=0.5")
            && settings.activeAudioFilterNames().first() == QStringLiteral("Quieter"),
        "the edited profile reloads with its active order, flags, and valid chain");
    require(settings.removeAudioFilter(id).isEmpty() && settings.audioFilters().size() == 6,
        "the editor can remove a user filter");
    const QString share = settings.audioFilterShareCode(QLatin1String(Filters::SpeakerEqId));
    const auto preview = settings.previewAudioFilterCode(share);
    require(!share.isEmpty() && !preview.contains(QStringLiteral("error")) && settings.audioFilters().size() == 6
            && settings.saveAudioFilter({}, preview).isEmpty(),
        "share code preview leaves the profile untouched until import");
    const auto copy = settings.audioFilters().last().toMap();
    require(copy.value(QStringLiteral("id")) != QLatin1String(Filters::SpeakerEqId)
            && !copy.value(QStringLiteral("enabled")).toBool() && !copy.value(QStringLiteral("starred")).toBool(),
        "an imported filter has a new ID and starts disabled and unstarred");

    // Share to catalog: local checks, then a file that the catalog checker accepts.
    const auto speaker = QString::fromLatin1(Filters::SpeakerEqId);
    require(settings.prepareAudioFilterSubmission(speaker, QStringLiteral("party"), {})
                .value(QStringLiteral("error"))
                .toString()
                .contains(QStringLiteral("for")),
        "a submission needs a known use");
    require(!settings.prepareAudioFilterSubmission(QStringLiteral("missing"), QStringLiteral("night"), {})
                .value(QStringLiteral("error"))
                .toString()
                .isEmpty(),
        "a removed chain cannot be submitted");
    const auto submission
        = settings.prepareAudioFilterSubmission(speaker, QStringLiteral("speaker-eq"), QStringLiteral("  Sam  "));
    QString submissionError;
    const auto submitted
        = Spool::AudioChainFile::parse(submission.value(QStringLiteral("file")).toString().toUtf8(), submissionError);
    require(!submission.contains(QStringLiteral("error")) && submitted
            && submitted->slug == QStringLiteral("living-room-speaker-eq")
            && submitted->filter.author == QStringLiteral("Sam")
            && submission.value(QStringLiteral("url"))
                .toString()
                .startsWith(QLatin1String(Spool::AudioChainFile::SubmitPage))
            && submission.value(QStringLiteral("qr"))
                .toString()
                .startsWith(QStringLiteral("data:image/svg+xml;base64,")),
        "a valid chain becomes a catalog file, a submission link and a QR code");
    require(!submission.value(QStringLiteral("file")).toString().contains(speaker),
        "the submitted file carries no library id");
    definition.insert(QStringLiteral("name"), QStringLiteral("No description"));
    definition.insert(QStringLiteral("description"), QString());
    definition.insert(QStringLiteral("chain"), QStringLiteral("volume=0.5"));
    require(settings.saveAudioFilter({}, definition).isEmpty(), "create a chain without a description");
    const auto bare = settings.audioFilters().last().toMap().value(QStringLiteral("id")).toString();
    require(settings.prepareAudioFilterSubmission(bare, QStringLiteral("other"), {})
                .value(QStringLiteral("error"))
                .toString()
                .contains(QStringLiteral("description")),
        "a submission needs a description");

    // The catalog, from a fresh cached index so no network is needed.
    QStandardPaths::setTestModeEnabled(true);
    const QTemporaryDir cacheRoot;
    qputenv("SPOOL_CACHE_HOME", QFile::encodeName(cacheRoot.path()));
    QDir cache(QDir(Spool::startupCacheRoot({})).filePath(QStringLiteral("audio-chains")));
    require(QDir().mkpath(cache.path()), "catalog cache directory");
    auto shared = profile->filters.first();
    shared.name = QStringLiteral("Shared night");
    shared.description = QStringLiteral("A gentle night chain.");
    const Spool::AudioChainFile::ChainFile published { QStringLiteral("shared-night"), QStringLiteral("night"),
        shared };
    const auto catalogEntry = [](const Spool::AudioChainFile::ChainFile& file) {
        auto entry = QJsonDocument::fromJson(Spool::AudioChainFile::canonical(file)).object();
        entry.insert(QStringLiteral("sha256"),
            QString::fromLatin1(
                QCryptographicHash::hash(Spool::AudioChainFile::canonical(file), QCryptographicHash::Sha256).toHex()));
        return entry;
    };
    const QString maximumId = QStringLiteral("c532e7a9-3872-4179-8522-e392efcf5eb5");
    auto loud = *std::find_if(
        profile->filters.begin(), profile->filters.end(), [&](const auto& filter) { return filter.id == maximumId; });
    loud.name = QStringLiteral("Loud night");
    QFile index(cache.filePath(QStringLiteral("index.json")));
    require(index.open(QIODevice::WriteOnly)
            && index.write(QJsonDocument(
                   QJsonObject { { QStringLiteral("format"), 1 },
                       { QStringLiteral("chains"),
                           QJsonArray { catalogEntry(published),
                               catalogEntry({ QStringLiteral("loud-night"), QStringLiteral("night"), loud }) } } })
                       .toJson())
                > 0,
        "write the cached catalog index");
    index.close();
    QFile meta(cache.filePath(QStringLiteral("index.meta")));
    require(meta.open(QIODevice::WriteOnly)
            && meta.write(QJsonDocument(QJsonObject { { QStringLiteral("fetchedAt"),
                                            static_cast<double>(QDateTime::currentMSecsSinceEpoch()) } })
                       .toJson())
                > 0,
        "record when the cached index was fetched");
    meta.close();
    settings.browseAudioFilterCatalog();
    const auto stateOf = [&] {
        return settings.audioFilterCatalog().first().toMap().value(QStringLiteral("libraryState")).toString();
    };
    require(settings.audioFilterCatalog().size() == 2 && stateOf().isEmpty(), "a fresh cached index is listed");

    // The reviewer's case: Night · Maximum already plays, and the catalog's
    // copy of it would double the boost past the 30 dB budget.
    require(settings.setAudioFilterEnabled(maximumId, true).isEmpty(), "enable Night · Maximum");
    const auto loudActive = settings.activeAudioFilterNames();
    const auto refused = settings.tryAudioFilterFromCatalog(QStringLiteral("loud-night"));
    require(refused.contains(QStringLiteral("30 dB")) && settings.audioFilterTrial().isEmpty()
            && settings.activeAudioFilterNames() == loudActive,
        ("a trial past the stack budget does not start: " + refused).toStdString().c_str());
    require(settings.setAudioFilterEnabled(maximumId, false).isEmpty(), "disable Night · Maximum");

    const auto library = settings.audioFilters();
    const auto active = settings.activeAudioFilterNames();
    require(settings.tryAudioFilterFromCatalog(QStringLiteral("shared-night")).isEmpty()
            && settings.audioFilterTrial() == QStringLiteral("shared-night")
            && settings.activeAudioFilterNames() == active + QStringList { QStringLiteral("Shared night") }
            && settings.audioFilters() == library,
        "trying a catalog chain plays it after the current stack without adding it");
    settings.endAudioFilterTrial();
    QCoro::waitFor(settings.loadLocalAsync());
    require(settings.audioFilterTrial().isEmpty() && settings.activeAudioFilterNames() == active
            && settings.audioFilters() == library,
        "ending a trial restores the stack, and nothing of it was saved");

    require(settings.addAudioFilterFromCatalog(QStringLiteral("shared-night")).isEmpty() && stateOf() == "installed",
        "an added catalog chain is marked as in the library");
    const auto added = Spool::FilterCatalog::libraryId(QStringLiteral("shared-night"));
    auto local = settings.audioFilters().last().toMap();
    require(local.value(QStringLiteral("id")) == added, "the added chain keeps its catalog library id");
    local.insert(QStringLiteral("chain"), QStringLiteral("volume=0.7"));
    require(settings.saveAudioFilter(added, local).isEmpty() && stateOf() == "differs",
        "a local edit is marked as differing from the catalog");
    require(settings.prepareAudioFilterSubmission(added, QStringLiteral("night"), {})
                .value(QStringLiteral("error"))
                .toString()
                .contains(QStringLiteral("catalog")),
        "a chain from the catalog is not offered back to it");
    cache.removeRecursively();
    qunsetenv("SPOOL_CACHE_HOME");
}

void subtitleAppearancePersistsAndPreviews(DatabaseManager& database)
{
    SettingsController settings(&database, nullptr, nullptr);
    QCoro::waitFor(settings.loadLocalAsync());
    require(settings.subtitleAppearancePreset() == QStringLiteral("classic"), "fresh appearance is Classic");
    settings.setValue(QStringLiteral("subtitles/language"), QStringLiteral("eng"));
    settings.setValue(QStringLiteral("subtitles/styling"), QStringLiteral("Strip"));
    settings.applySubtitleAppearancePreset(QStringLiteral("high-contrast"));
    require(
        settings.subtitleAppearancePreset() == QStringLiteral("high-contrast"), "preset applied as a complete batch");
    require(settings.value(QStringLiteral("subtitles/styling")) == QStringLiteral("Strip"),
        "preset preserved authored formatting settings");
    require(settings.subtitlePreview().value(QStringLiteral("backColor")) == QStringLiteral("#E6000000")
            && settings.subtitlePreview().value(QStringLiteral("bold")).toBool(),
        "preview reflects the selected preset");
    require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("subtitles/backgroundOpacityPercent")))
            == QStringLiteral("90"),
        "preset persists the concrete appearance");
    require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("action/subtitleAppearancePreset"))).isEmpty(),
        "computed preset should have no separate persisted identity");

    settings.previewValue(QStringLiteral("subtitles/backgroundOpacityPercent"), 40);
    require(settings.subtitlePreview().value(QStringLiteral("backColor")) == QStringLiteral("#66000000")
            && settings.subtitleAppearancePreset() == QStringLiteral("high-contrast")
            && settings.value(QStringLiteral("subtitles/backgroundOpacityPercent")).toInt() == 90,
        "draft preview should update rendering without committing settings");
    settings.clearSubtitlePreview();
    require(settings.subtitlePreview().value(QStringLiteral("backColor")) == QStringLiteral("#E6000000"),
        "cancelling a draft should restore the selected preset");
    settings.setValue(QStringLiteral("subtitles/backgroundColor"), QStringLiteral(" #172439 "));
    settings.setValue(QStringLiteral("subtitles/textItalic"), true);
    settings.setValue(QStringLiteral("subtitles/textMargin"), 900);
    require(settings.subtitleAppearancePreset() == QStringLiteral("custom"), "a saved tweak should select Custom");

    SettingsController restored(&database, nullptr, nullptr);
    QCoro::waitFor(restored.loadLocalAsync());
    require(restored.subtitleAppearancePreset() == QStringLiteral("custom")
            && restored.subtitlePreview().value(QStringLiteral("italic")).toBool()
            && restored.subtitlePreview().value(QStringLiteral("backColor")) == QStringLiteral("#E6172439")
            && restored.subtitlePreview().value(QStringLiteral("textMargin")).toInt() == 80,
        "custom text style and clamped margin should survive restart");
    const QVariantMap snapshot = restored.values();
    restored.resetSubtitleAppearance();
    require(restored.subtitleAppearancePreset() == QStringLiteral("classic")
            && !restored.subtitlePreview().value(QStringLiteral("backgroundBox")).toBool()
            && !restored.subtitlePreview().value(QStringLiteral("italic")).toBool()
            && restored.subtitlePreview().value(QStringLiteral("textMargin")).toInt() == 0
            && restored.value(QStringLiteral("subtitles/language")) == QStringLiteral("eng"),
        "reset should restore the full text style and keep the preferred language");
    restored.restoreSubtitleAppearance(snapshot);
    require(restored.subtitleAppearancePreset() == QStringLiteral("custom")
            && restored.subtitlePreview().value(QStringLiteral("backColor")) == QStringLiteral("#E6172439"),
        "undo should restore the prior style as a batch");
    restored.resetSubtitleAppearance();
    QCoro::waitFor(database.loadSettingAsync(QStringLiteral("subtitles/textItalic")));
}

} // namespace

SPOOL_TEST_MAIN("settings-controller")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "temporary settings directory was not created");
    QCoreApplication::setOrganizationName(QStringLiteral("SpoolTests"));
    QCoreApplication::setApplicationName(QStringLiteral("SettingsController"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());

    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("settings.sqlite"))),
        "settings database did not initialize");
    subtitleAppearancePersistsAndPreviews(database);
    migratesLegacyNightMode(database);

    Spool::Testing::RecordingArtworkSource artworkSource;
    ArtworkService artwork(QString(), 0, 1024, 1, nullptr);
    artwork.setSource(&artworkSource);
    MovieItem poster;
    poster.id = QStringLiteral("item1");
    poster.posterTag = QStringLiteral("tag1");
    const QVariant posterValue = QVariant::fromValue(poster);
    const auto posterUrl = [&] { return artwork.url(posterValue, QStringLiteral("poster")); };

    SettingsController settings(&database, nullptr, &artwork);
    // Before saved values load, the switch and the value shown agree, so
    // turning it on is never mistaken for "no change" on a phone.
    require(settings.value(QStringLiteral("remote/acceptCommands")).toBool() == settings.remoteControlTargetEnabled(),
        "remote control reads the same before settings load");
    QCoro::waitFor(settings.loadLocalAsync());
    {
        settings.setAudioLanguageIndex(1);
        require(settings.audioLanguageIndex() == 1 && settings.value("audio/trackMode") == "Smart",
            "choosing an audio language also selects Smart in settings");
        settings.setAudioLanguageIndex(0);
        settings.setValue("audio/trackMode", "Default");
        auto discarded = std::make_unique<SettingsController>(&database, nullptr, nullptr);
        auto loading = discarded->loadLocalAsync();
        discarded.reset();
        QCoro::waitFor(std::move(loading));
    }

    const QString systemDialogs = QStringLiteral("appearance/systemFileDialogs");
    const QString systemMediaControls = QStringLiteral("appearance/appleMediaControls");
    const QString navigateMenu = QStringLiteral("appearance/macOSNavigateMenu");
#if defined(Q_OS_MACOS)
    constexpr bool mediaControlsDefault = false;
#else
    constexpr bool mediaControlsDefault = true;
#endif
    require(settings.value(systemDialogs).toBool(), "system file dialogs must start enabled");
    require(settings.value(systemMediaControls).toBool() == mediaControlsDefault,
        "system playback controls must use the platform-preserving default");
    require(!settings.value(navigateMenu).toBool(), "the macOS menu must be opt-in");
    QCoro::waitFor(settings.applyValues({ { systemDialogs, false } }, Spool::ChangeOrigin::User));
    SettingsController restoredDialogs(&database, nullptr, &artwork);
    QCoro::waitFor(restoredDialogs.loadLocalAsync());
    require(!restoredDialogs.value(systemDialogs).toBool(), "file dialog preference must survive profile reload");
    require(restoredDialogs.value(systemMediaControls).toBool() == mediaControlsDefault,
        "file dialog mode must leave the playback controls preference alone");
    QCoro::waitFor(settings.applyValues(
        { { systemDialogs, true }, { systemMediaControls, !mediaControlsDefault }, { navigateMenu, true } },
        Spool::ChangeOrigin::User));
    QCoro::waitFor(restoredDialogs.loadLocalAsync());
    require(restoredDialogs.value(systemDialogs).toBool()
            && restoredDialogs.value(systemMediaControls).toBool() != mediaControlsDefault,
        "Apple file dialogs and system playback controls must persist independently");
    require(restoredDialogs.value(navigateMenu).toBool(), "the optional macOS menu must survive profile reload");

    // Automatic encoding is part of the device contract, not an expected value
    // obtained from the policy being tested. Native Apple TV keeps WebP; only
    // webOS and Android televisions choose JPEG.
    const auto& capabilities = Spool::platformCapabilities();
    const bool defaultJpeg = capabilities.isWebOS || (capabilities.isAndroid && capabilities.isTV);
    require(posterUrl().contains(defaultJpeg ? QStringLiteral("format=jpeg") : QStringLiteral("format=webp")),
        "artwork did not start on the device's default format");
    require(posterUrl().contains(defaultJpeg ? QStringLiteral("quality=82") : QStringLiteral("quality=75")),
        "artwork did not start at the default quality for its format");

    settings.setValue(QStringLiteral("artwork/format"), QStringLiteral("jpeg"));
    require(posterUrl().contains(QStringLiteral("format=jpeg")), "changing the artwork format did not reach artwork");
    require(posterUrl().contains(QStringLiteral("quality=82")),
        "switching to jpeg did not pick up the jpeg quality default");
    settings.setValue(QStringLiteral("artwork/jpegQuality"), QStringLiteral("90"));
    require(posterUrl().contains(QStringLiteral("quality=90")), "changing the jpeg quality did not reach artwork");
    settings.setValue(QStringLiteral("artwork/format"), QStringLiteral("webp"));
    require(
        posterUrl().contains(QStringLiteral("quality=75")), "switching back to webp did not restore the webp quality");
#if defined(Q_OS_TVOS) || defined(SPOOL_WEBOS)
    constexpr int defaultUiScale = 130;
#else
    constexpr int defaultUiScale = 100;
#endif
    require(settings.uiScalePercent() == defaultUiScale, "fresh profile UI scale did not match the platform default");
    settings.setUiScalePercent(155);
    require(QMetaObject::invokeMethod(&settings, "resetUiScale"), "the shell can reset zoom");
    require(settings.uiScalePercent() == defaultUiScale, "reset zoom restores this device's scale");
    require(!settings.value(QStringLiteral("playback/manualStreamingBitrate")).toBool(),
        "fresh profile unexpectedly enabled the manual streaming limit");
    require(!settings.value(QStringLiteral("playback/unlimitedLocalBitrate")).toBool(),
        "fresh profile unexpectedly enabled unlimited local-network playback");
    require(settings.value(QStringLiteral("playback/forwardCacheSizeMiB")).toInt() == 32,
        "fresh profile did not use the 32 MB forward cache default");
    require(settings.value(QStringLiteral("playback/threadedStreaming")).toBool()
            && settings.value(QStringLiteral("playback/maxStreamingThreads")).toInt() == 8
            && !settings.value(QStringLiteral("playback/forceStreamingThreads")).toBool(),
        "fresh profile did not preserve adaptive streaming with a four-request maximum");
    // Per-account overrides cross the real persistence boundary, remain local,
    // and keep the bitrate toggle/value together when reverting to defaults.
    {
        const QString first = QStringLiteral("12345678-aaaa-bbbb-cccc-dddddddddddd");
        const QString second = QStringLiteral("12345678-ffff-bbbb-cccc-dddddddddddd");
        const QString http = QStringLiteral("playback/streamingHttpVersion");
        database.saveSetting(QStringLiteral("playback/serverOverrides-v1"),
            QStringLiteral(R"({"12345678":{"playback/streamingHttpVersion":"tcp"}})"));
        QCoro::waitFor(settings.loadLocalAsync());
        require(settings.serverOverrides().isEmpty(), "ambiguous prefix-keyed overrides are reset");
        settings.setServerValue(http, QStringLiteral("http1"), first);
        require(settings.effectiveValue(http, first).toString() == QLatin1String("http1")
                && settings.effectiveValue(http, second).toString() == QLatin1String("auto")
                && settings.value(http).toString() == QLatin1String("auto"),
            "a server HTTP restriction must not affect global defaults or another server");
        require(settings.effectiveValue(http, QStringLiteral("12345678:item")).toString() == QLatin1String("auto"),
            "settings must not resolve scoped media IDs");
        QCoro::waitFor(settings.applyValues({ { http, QStringLiteral("tcp") } }, Spool::ChangeOrigin::User));
        require(settings.effectiveValue(http, first).toString() == QLatin1String("http1")
                && settings.effectiveValue(http, second).toString() == QLatin1String("tcp"),
            "following defaults must update live while a custom server remains unchanged");
        QCoro::waitFor(settings.applyValues({ { http, QStringLiteral("auto") } }, Spool::ChangeOrigin::User));
        settings.setServerValue(http, QStringLiteral("invalid"), first);
        settings.setServerValue(QStringLiteral("appearance/uiScalePercent"), 180, first);
        require(settings.effectiveValue(http, first).toString() == QLatin1String("http1")
                && !settings.hasServerOverride(QStringLiteral("appearance/uiScalePercent"), first),
            "invalid or non-playback server edits must be rejected atomically");
        const QString manualMemory = QStringLiteral("playback/manualStreamingMemory");
        const QString extraMemory = QStringLiteral("playback/maxExtraStreamingMemoryMiB");
        settings.setServerValue(manualMemory, true, first);
        require(settings.hasServerOverride(extraMemory, first), "a server memory limit includes the amount");
        settings.resetServerValue(extraMemory, first);
        require(!settings.hasServerOverride(manualMemory, first), "resetting the amount restores the switch too");
        settings.setServerValue(QStringLiteral("playback/manualStreamingBitrate"), true, first);
        require(settings.hasServerOverride(QStringLiteral("playback/maxStreamingBitrateMbps"), first),
            "manual bitrate and its value must become one server override");
        settings.setServerValue(QStringLiteral("playback/maxStreamingBitrateMbps"), 200, first);
        settings.setServerValue(http, QStringLiteral("tcp"), second);
        SettingsController restored(&database, nullptr, &artwork);
        QCoro::waitFor(restored.loadLocalAsync());
        require(restored.effectiveValue(http, first).toString() == QLatin1String("http1")
                && restored.effectiveValue(http, second).toString() == QLatin1String("tcp")
                && restored.effectiveValue(QStringLiteral("playback/maxStreamingBitrateMbps"), first).toInt() == 200,
            "accounts sharing a prefix must reload their own playback overrides");
        require(!restored.values().contains(QStringLiteral("playback/serverOverrides-v2")),
            "device account overrides must never enter the global syncable value map");
        require(restored.serverOverrides().keys() == QStringList { first, second },
            "override keys must contain the full account IDs");
        settings.resetServerValue(QStringLiteral("playback/maxStreamingBitrateMbps"), first);
        require(!settings.hasServerOverride(QStringLiteral("playback/manualStreamingBitrate"), first)
                && !settings.hasServerOverride(QStringLiteral("playback/maxStreamingBitrateMbps"), first),
            "Use default must reset the entire manual bitrate override");
        settings.resetServerValue(http, first);
        require(!settings.hasServerOverride(http, first)
                && settings.effectiveValue(http, second).toString() == QLatin1String("tcp"),
            "resetting an account must delete only that account's playback overrides");
        settings.resetServerValue(http, second);
        require(settings.serverOverrides().isEmpty()
                && settings.serverPlaybackSummary(first) == QLatin1String("Using your defaults"),
            "an account without overrides must return to following defaults");
    }
    require(settings.value(QStringLiteral("playback/rememberSeriesAudioTrack")).toBool(),
        "fresh profile did not remember per-series audio tracks by default");
    require(settings.playerControlTooltipsEnabled(), "fresh profile unexpectedly hid player control tooltips");
    require(settings.remoteControlTargetEnabled() == !capabilities.isMobile,
        "remote control must default off on handsets and on for desktop/TV targets");

    settings.setValue(QStringLiteral("playback/forwardCacheSizeMiB"), QStringLiteral("256"));
    require(settings.value(QStringLiteral("playback/forwardCacheSizeMiB")).toString() == QStringLiteral("256"),
        "forward cache size was not updated");
    require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("playback/forwardCacheSizeMiB")))
            == QStringLiteral("256"),
        "forward cache size was not persisted");
    // Hiding dependent controls must not discard their next-playback preferences.
    QCoro::waitFor(settings.applyValues({ { QStringLiteral("playback/threadedStreaming"), false },
                                            { QStringLiteral("playback/maxStreamingThreads"), 99 },
                                            { QStringLiteral("playback/forceStreamingThreads"), true } },
        Spool::ChangeOrigin::User));
    require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("playback/maxStreamingThreads")))
            == QStringLiteral("16"),
        "streaming request count was not clamped and persisted");
    settings.setValue(QStringLiteral("playback/rememberSeriesAudioTrack"), false);
    require(!settings.value(QStringLiteral("playback/rememberSeriesAudioTrack")).toBool(),
        "series audio-track retention toggle was not updated");
    // Exercise both transitions even on a handset, where false is the default.
    // Defaults are resolved without materializing a persisted override. First
    // establish false, then true is a real transition on every device kind.
    settings.setValue(QStringLiteral("remote/acceptCommands"), false);
    require(!settings.remoteControlTargetEnabled(), "remote target baseline could not be disabled");
    settings.setValue(QStringLiteral("remote/acceptCommands"), true);
    require(settings.remoteControlTargetEnabled(), "remote target could not be enabled");
    require(
        QCoro::waitFor(database.loadSettingAsync(QStringLiteral("remote/acceptCommands"))) == QStringLiteral("true"),
        "enabled remote target toggle was not persisted");
    settings.setValue(QStringLiteral("remote/acceptCommands"), false);
    require(!settings.remoteControlTargetEnabled(), "remote target toggle was not applied");
    require(
        QCoro::waitFor(database.loadSettingAsync(QStringLiteral("remote/acceptCommands"))) == QStringLiteral("false"),
        "disabled remote target toggle was not persisted");

    settings.setAudioDelayMs(120);
    require(settings.audioDelayMs() == 120, "audio delay setter did not update the global desktop value");
    require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("settings/audioDelayMs"))) == QStringLiteral("120"),
        "global desktop audio delay was not persisted");

    settings.setUiScalePercent(40);
    require(settings.uiScalePercent() == 50, "UI scale setter did not clamp to its lower bound");
    settings.setUiScalePercent(135);
    require(settings.uiScalePercent() == 135, "UI scale setter did not apply the selected scale");

    require(
        QCoro::waitFor(database.loadSettingAsync(QStringLiteral("appearance/uiScalePercent"))) == QStringLiteral("135"),
        "selected UI scale was not persisted");

    require(!settings.value(QStringLiteral("subtitles/alwaysOverridePositionAndSize")).toBool(),
        "fresh profile unexpectedly enabled subtitle geometry override");
    settings.setValue(QStringLiteral("subtitles/alwaysOverridePositionAndSize"), true);
    require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("subtitles/alwaysOverridePositionAndSize")))
            == QStringLiteral("true"),
        "subtitle geometry override was not persisted");
    SettingsController restoredSubtitleSettings(&database, nullptr, nullptr, nullptr);
    QCoro::waitFor(restoredSubtitleSettings.loadLocalAsync());
    require(restoredSubtitleSettings.value(QStringLiteral("subtitles/alwaysOverridePositionAndSize")).toBool(),
        "persisted subtitle geometry override was not restored");

    settings.setValue(QStringLiteral("subtitles/styling"), QStringLiteral("Custom"));
    settings.setValue(QStringLiteral("subtitles/scalePercent"), 150);
    settings.setValue(QStringLiteral("subtitles/textColor"), QStringLiteral("#00ff00"));
    settings.setValue(QStringLiteral("subtitles/overrideTextColor"), true);
    settings.setValue(QStringLiteral("subtitles/hdrBrightnessPercent"), 100);
    settings.setValue(QStringLiteral("subtitles/bitmapSharpnessPercent"), 100);
    settings.setValue(QStringLiteral("subtitles/recolorImageSubtitles"), true);
    settings.setValue(QStringLiteral("subtitles/bitmapShadowEnabled"), false);
    settings.setValue(QStringLiteral("subtitles/bitmapShadowSpreadSize"), 16);
    settings.setValue(QStringLiteral("subtitles/allowInBlackBars"), false);
    settings.resetSubtitleAppearance();
    require(settings.value(QStringLiteral("subtitles/styling")).toString() == QStringLiteral("Auto"),
        "subtitle appearance reset did not restore automatic styling");
    require(settings.value(QStringLiteral("subtitles/scalePercent")).toInt() == 100,
        "subtitle appearance reset did not restore normal text size");
    require(settings.value(QStringLiteral("subtitles/textColor")).toString() == QStringLiteral("#ffffff"),
        "subtitle appearance reset did not restore white text");
    require(!settings.value(QStringLiteral("subtitles/overrideTextColor")).toBool(),
        "subtitle appearance reset did not restore authored text colours");
    require(settings.value(QStringLiteral("subtitles/bitmapSharpnessPercent")).toInt() == 45,
        "subtitle appearance reset did not restore slightly smooth image subtitle edges");
    require(settings.value(QStringLiteral("subtitles/hdrBrightnessPercent")).toInt() == 50,
        "subtitle appearance reset did not restore HDR subtitle brightness");
    require(!settings.value(QStringLiteral("subtitles/recolorImageSubtitles")).toBool(),
        "subtitle appearance reset did not restore original image colours");
    require(settings.value(QStringLiteral("subtitles/bitmapShadowEnabled")).toBool(),
        "subtitle appearance reset did not restore the image subtitle shadow");
    require(settings.value(QStringLiteral("subtitles/bitmapShadowSpreadSize")).toInt() == 6,
        "subtitle appearance reset did not restore the mild wide-shadow size");
    require(settings.value(QStringLiteral("subtitles/allowInBlackBars")).toBool(),
        "subtitle appearance reset did not restore black-bar placement");
    require(!settings.value(QStringLiteral("subtitles/alwaysOverridePositionAndSize")).toBool(),
        "subtitle appearance reset did not disable geometry override");
    require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("subtitles/alwaysOverridePositionAndSize")))
            == QStringLiteral("false"),
        "subtitle appearance reset did not persist disabled geometry override");

    settings.completePlayerControlTooltipSession();
    settings.completePlayerControlTooltipSession();
    settings.completePlayerControlTooltipSession();
    require(
        !settings.playerControlTooltipsEnabled(), "control tooltips remained enabled after three playback sessions");
    require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("player/controlTooltipSessions")))
            == QStringLiteral("3"),
        "completed control-tooltip sessions were not persisted");

    SettingsController restored(&database, nullptr, nullptr);
    QCoro::waitFor(restored.loadLocalAsync());
    require(restored.uiScalePercent() == 135, "persisted UI scale was not restored");
    require(restored.audioDelayMs() == 120, "persisted global desktop audio delay was not restored");
    require(restored.value(QStringLiteral("playback/forwardCacheSizeMiB")).toString() == QStringLiteral("256"),
        "persisted forward cache size was not restored");
    require(!restored.value(QStringLiteral("playback/threadedStreaming")).toBool()
            && restored.value(QStringLiteral("playback/maxStreamingThreads")).toInt() == 16
            && restored.value(QStringLiteral("playback/forceStreamingThreads")).toBool(),
        "disabled threaded streaming lost its persisted request preferences");
    QCoro::waitFor(restored.applyValues({ { QStringLiteral("playback/threadedStreaming"), true },
                                            { QStringLiteral("playback/maxStreamingThreads"), 0 } },
        Spool::ChangeOrigin::User));
    require(restored.value(QStringLiteral("playback/threadedStreaming")).toBool()
            && restored.value(QStringLiteral("playback/maxStreamingThreads")).toInt() == 1
            && restored.value(QStringLiteral("playback/forceStreamingThreads")).toBool(),
        "re-enabling threaded streaming lost force mode or failed to clamp the minimum request count");
    require(!restored.value(QStringLiteral("playback/rememberSeriesAudioTrack")).toBool(),
        "series audio-track retention toggle was not restored");
    require(!restored.remoteControlTargetEnabled(), "persisted remote target toggle was not restored");
    require(!restored.playerControlTooltipsEnabled(), "persisted control-tooltip sessions were not restored");

    int commits = 0;
    int notifications = 0;
    int subtitleNotifications = 0;
    QVariantMap committed;
    QObject::connect(&settings, &SettingsController::userValuesCommitted, &settings, [&](QVariantMap values) {
        ++commits;
        committed = std::move(values);
    });
    QObject::connect(&settings, &SettingsController::settingsValuesChanged, &settings, [&] { ++notifications; });
    QObject::connect(
        &settings, &SettingsController::subtitleSettingsChanged, &settings, [&] { ++subtitleNotifications; });
    QCoro::waitFor(settings.applyValues({ { QStringLiteral("subtitles/scalePercent"), 150 },
                                            { QStringLiteral("subtitles/verticalPositionPercent"), 75 },
                                            { QStringLiteral("appearance/uiScalePercent"), 160 },
                                            { QStringLiteral("playback/maxStreamingBitrateMbps"), 5000 } },
        Spool::ChangeOrigin::RemoteSync));
    require(notifications == 1 && subtitleNotifications == 1 && commits == 0,
        "a remote batch must notify once without echoing a user commit");
    require(settings.uiScalePercent() == 135
            && settings.value(QStringLiteral("playback/maxStreamingBitrateMbps")).toInt() == 120,
        "remote application changed a Never key or clamped an unknown remote value");
    QCoro::waitFor(settings.applyValues({ { QStringLiteral("settings/audioDelayMs"), 9000 },
                                            { QStringLiteral("audio/language"), QStringLiteral("en") } },
        Spool::ChangeOrigin::User));
    require(commits == 1 && committed.value(QStringLiteral("settings/audioDelayMs")).toInt() == 2000
            && committed.value(QStringLiteral("audio/language")).toString() == QStringLiteral("eng"),
        "user commit did not expose the exact normalized durable values");
    QCoro::waitFor(settings.applyValues(
        { { QStringLiteral("playback/renderQuality"), QStringLiteral("fast") } }, Spool::ChangeOrigin::Automatic));
    settings.previewValue(QStringLiteral("subtitles/scalePercent"), 125);
    require(commits == 1, "preview or automatic adaptation echoed an upload");
    settings.updateAudioOutputRoute(QStringLiteral("hdmi"), 20, 10);
    if (!Spool::platformUsesPerOutputAudioDelay())
        require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("settings/audioDelayMs")))
                == QStringLiteral("2000"),
            "route changes rewrote the global audio trim");
    else {
        QCoro::waitFor(
            settings.applyValues({ { QStringLiteral("settings/audioDelayMs"), 150 } }, Spool::ChangeOrigin::User));
        require(QCoro::waitFor(database.loadSettingAsync(Spool::platformAudioDelayStorageKey(QStringLiteral("hdmi"))))
                == QStringLiteral("150"),
            "per-output trim did not persist on the captured route");
    }

    Spool::LocalizationManager locale;
    Spool::InputLatencyMonitor latency;
    settings.attachLocalization(&locale);
    settings.attachInputLatency(&latency);
    QCoro::waitFor(settings.applyValues(
        { { QStringLiteral("i18n/locale"), QStringLiteral("en-GB") }, { QStringLiteral("shell/latencyGuard"), false } },
        Spool::ChangeOrigin::User));
    require(locale.currentLocale() == QStringLiteral("en-GB") && !latency.enabled(),
        "facade did not apply preferences through canonical external owners");
    require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("i18n/locale"))).isEmpty(),
        "locale was duplicated into the SQLite settings store");
    const int afterExternalCommit = commits;
    latency.setOverlayEnabled(!latency.overlayEnabled());
    require(settings.value(QStringLiteral("shell/latencyOverlay")).toBool() == latency.overlayEnabled()
            && commits == afterExternalCommit,
        "internal latency changes did not mirror without upload");

    const QString journalKey = QStringLiteral("settings/application/i18n/locale");
    const auto seedApplication = [&](const QString& value, Spool::ChangeOrigin origin) {
        const QVariantMap record { { QStringLiteral("value"), value },
            { QStringLiteral("origin"), static_cast<int>(origin) },
            { QStringLiteral("generation"), QStringLiteral("7000") },
            { QStringLiteral("accountId"), QStringLiteral("removed-account") }, { QStringLiteral("deferred"), false } };
        QCoro::waitFor(database.saveSettings(
            { { journalKey, QString::fromUtf8(QJsonDocument::fromVariant(record).toJson(QJsonDocument::Compact)) } }));
    };
    seedApplication(QStringLiteral("en-US"), Spool::ChangeOrigin::User);
    SettingsController recovery(&database, nullptr, nullptr);
    recovery.attachLocalization(&locale);
    QCoro::waitFor(recovery.loadLocalAsync());
    int recoveryCommits = 0;
    QObject::connect(
        &recovery, &SettingsController::userValuesCommitted, &recovery, [&](QVariantMap) { ++recoveryCommits; });
    QCoro::waitFor(recovery.recoverUnfinishedApplications());
    require(locale.currentLocale() == QStringLiteral("en-US") && recoveryCommits == 0
            && QCoro::waitFor(database.loadSettingAsync(journalKey)).isEmpty(),
        "interrupted external application did not recover exactly once without upload");

    seedApplication(QStringLiteral("en-GB"), Spool::ChangeOrigin::User);
    QCoro::waitFor(recovery.loadLocalAsync());
    QCoro::waitFor(recovery.applyValues(
        { { QStringLiteral("i18n/locale"), QStringLiteral("en-AU") } }, Spool::ChangeOrigin::User));
    QCoro::waitFor(recovery.recoverUnfinishedApplications());
    require(locale.currentLocale() == QStringLiteral("en-AU"),
        "unfinished application overrode a later explicit local commit");

    seedApplication(QStringLiteral("en-GB"), Spool::ChangeOrigin::RemoteSync);
    QCoro::waitFor(recovery.loadLocalAsync());
    QCoro::waitFor(recovery.recoverUnfinishedApplications());
    require(locale.currentLocale() == QStringLiteral("en-AU"),
        "invalidated source's unfinished remote locale overrode the local locale");
    const int beforeRace = recoveryCommits;
    auto remoteLocale = recovery.applyValues(
        { { QStringLiteral("i18n/locale"), QStringLiteral("en-US") } }, Spool::ChangeOrigin::RemoteSync);
    recovery.cancelRemoteApplications();
    auto localLocale = recovery.applyValues(
        { { QStringLiteral("i18n/locale"), QStringLiteral("en-GB") } }, Spool::ChangeOrigin::User);
    QCoro::waitFor(std::move(remoteLocale));
    QCoro::waitFor(std::move(localLocale));
    require(locale.currentLocale() == QStringLiteral("en-GB") && recoveryCommits == beforeRace + 1,
        "late external remote application defeated cancellation/local supersession");
    SettingsController noReplay(&database, nullptr, nullptr);
    noReplay.attachLocalization(&locale);
    QCoro::waitFor(noReplay.loadLocalAsync());
    locale.setLocale(QStringLiteral("en-AU"));
    QCoro::waitFor(noReplay.recoverUnfinishedApplications());
    require(locale.currentLocale() == QStringLiteral("en-AU"),
        "startup replayed a replica rather than only unfinished application records");
    const QString trackJournal = QStringLiteral("settings/application/audio/language");
    const QVariantMap deferredTrack { { QStringLiteral("value"), QStringLiteral("fra") },
        { QStringLiteral("origin"), static_cast<int>(Spool::ChangeOrigin::RemoteSync) },
        { QStringLiteral("generation"), QStringLiteral("8000") },
        { QStringLiteral("accountId"), QStringLiteral("account") }, { QStringLiteral("deferred"), true } };
    QCoro::waitFor(database.saveSettings({ { trackJournal,
        QString::fromUtf8(QJsonDocument::fromVariant(deferredTrack).toJson(QJsonDocument::Compact)) } }));
    QCoro::waitFor(recovery.loadLocalAsync());
    const int beforeTrackCommit = recoveryCommits;
    // Even explicitly recommitting the current local preference must discard
    // a remotely queued default for the next item.
    QCoro::waitFor(recovery.applyValues(
        { { QStringLiteral("audio/language"), QStringLiteral("eng") } }, Spool::ChangeOrigin::User));
    QCoro::waitFor(recovery.applyDeferredTrackDefaults());
    require(recovery.value(QStringLiteral("audio/language")) == QStringLiteral("eng")
            && recoveryCommits == beforeTrackCommit + 1
            && QCoro::waitFor(database.loadSettingAsync(trackJournal)).isEmpty(),
        "deferred track default defeated a later explicit local preference");

    {
        QSqlDatabase fault = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("facade-fault"));
        fault.setDatabaseName(directory.filePath(QStringLiteral("state.sqlite")));
        require(fault.open(), "facade fault connection should open");
        QSqlQuery query(fault);
        require(query.exec(QStringLiteral("CREATE TRIGGER reject_facade BEFORE INSERT ON kv "
                                          "WHEN NEW.key = 'theme/accent' BEGIN SELECT RAISE(ABORT, 'fault'); END")),
            "facade persistence fault should install");
        bool failed = false;
        try {
            QCoro::waitFor(recovery.applyValues({ { QStringLiteral("theme/accent"), QStringLiteral("1") } },
                Spool::ChangeOrigin::User,
                { { QStringLiteral("settingsSync/state/failure-test"), QStringLiteral("pending") } }));
        } catch (const std::exception&) {
            failed = true;
        }
        require(failed
                && QCoro::waitFor(database.loadSettingAsync(QStringLiteral("settingsSync/state/failure-test")))
                    .isEmpty(),
            "facade failure left durable intent without its value");
        require(query.exec(QStringLiteral("DROP TRIGGER reject_facade")), "facade persistence fault should remove");
        const int beforeRetry = recoveryCommits;
        recovery.cancelRemoteApplications({}, false);
        QCoro::waitFor(recovery.retryPendingPersistence());
        require(QCoro::waitFor(database.loadSettingAsync(QStringLiteral("theme/accent"))) == QStringLiteral("1")
                && QCoro::waitFor(database.loadSettingAsync(QStringLiteral("settingsSync/state/failure-test")))
                    == QStringLiteral("pending")
                && recoveryCommits == beforeRetry,
            "failed transaction recovery did not persist the exact value/intent without an upload echo");
        fault.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("facade-fault"));
    // The start-up snapshot: DatabaseManager::values() answers an empty map when its
    // SELECT fails (a damaged page, an I/O error), which is not "nothing was saved".
    {
        const QString key = QStringLiteral("playback/maxStreamingHeight");
        const QString overridesKey = QStringLiteral("playback/serverOverrides-v2");
        SettingsController startup(&database, nullptr, nullptr);
        QCoro::waitFor(startup.loadLocalAsync());
        startup.setServerValue(key, QStringLiteral("720"), QStringLiteral("server-a"));
        startup.setServerValue(key, QStringLiteral("480"), QStringLiteral("server-b"));
        require(QCoro::waitFor(database.loadSettingAsync(overridesKey)).contains(QStringLiteral("server-b")),
            "each server's limit was saved");
        int warnings = 0;
        QObject::connect(&startup, &SettingsController::errorOccurred, [&] { ++warnings; });
        startup.applyLocalValues({});
        startup.applyLocalValues({});
        startup.setServerValue(key, QStringLiteral("1080"), QStringLiteral("server-a"));
        require(QCoro::waitFor(database.loadSettingAsync(overridesKey)).contains(QStringLiteral("server-b")),
            "a failed start-up settings read must not drop the other servers' limits");
        require(warnings == 1, "a failed read explains once why settings cannot be saved");
    }
    {
        const QString key = QString::fromLatin1(Spool::AudioFilters::ProfileKey);
        const QString unreadable = QStringLiteral(R"({"version":999})");
        QCoro::waitFor(database.saveSettings({ { key, unreadable } }));
        SettingsController older(&database, nullptr, nullptr);
        int notices = 0;
        QObject::connect(&older, &SettingsController::errorOccurred, [&] { ++notices; });
        QCoro::waitFor(older.loadLocalAsync());
        const auto error = older.removeAudioFilter(QString::fromLatin1(Spool::AudioFilters::SpeakerEqId));
        QCoro::waitFor(
            older.applyValues({ { key, Spool::AudioFilters::encodeProfile(Spool::AudioFilters::defaults(true)) } },
                Spool::ChangeOrigin::User));
        require(QCoro::waitFor(database.loadSettingAsync(key)) == unreadable && !error.isEmpty() && notices == 1,
            "an unreadable audio profile is reported and refuses edits through the editor and settings");
        QCoro::waitFor(database.saveSettings({ { key, QString() } }));
    }
    // Only an explicit edit can replace a newer build's unreadable setting.
    {
        const QString key = QStringLiteral("playback/maxStreamingHeight");
        QCoro::waitFor(database.saveSettings({ { key, QStringLiteral("1440") } }));
        SettingsController older(&database, nullptr, nullptr);
        QCoro::waitFor(older.loadLocalAsync());
        require(older.value(key).toString() == QStringLiteral("0"), "use the default for an unknown height");
        require(QCoro::waitFor(database.loadSettingAsync(key)) == QStringLiteral("1440"),
            "a setting value this build does not know is left alone, not rewritten as the default");
        QCoro::waitFor(older.applyValues({ { key, "1080" } }, Spool::ChangeOrigin::RemoteSync));
        require(!older.settingReadable(key) && QCoro::waitFor(database.loadSettingAsync(key)) == "1440",
            "sync cannot overwrite an unreadable value");
        QCoro::waitFor(older.applyValues({ { key, "720" } }, Spool::ChangeOrigin::User));
        require(older.settingReadable(key) && older.value(key) == "720"
                && QCoro::waitFor(database.loadSettingAsync(key)) == "720",
            "the viewer can replace an unreadable setting and resume syncing it");
        QCoro::waitFor(database.saveSettings({ { key, "1440" } }));
        QCoro::waitFor(older.loadLocalAsync());
        QCoro::waitFor(older.applyValues({ { key, "0" } }, Spool::ChangeOrigin::User));
        require(older.settingReadable(key) && QCoro::waitFor(database.loadSettingAsync(key)) == "0",
            "explicitly picking the fallback value also replaces the unreadable setting");
        QCoro::waitFor(database.saveSettings({ { key, QString() } }));
    }
    // A custom mpv configuration folder that is only unavailable this launch
    // (a USB drive not mounted yet) must keep the choice it was saved with.
    {
        const QString modeKey = QStringLiteral("playback/mpvConfigMode");
        const QString dirKey = QStringLiteral("playback/mpvConfigDirectory");
        const QString folder = directory.path() + QStringLiteral("/usb-mpv-config");
        require(QDir().mkpath(folder), "custom mpv configuration folder");
        SettingsController withConfig(&database, nullptr, nullptr);
        QCoro::waitFor(withConfig.loadLocalAsync());
        const QString scaleKey = QStringLiteral("subtitles/scalePercent");
        QCoro::waitFor(withConfig.applyValues(
            { { modeKey, "custom" }, { dirKey, folder }, { scaleKey, 125 } }, Spool::ChangeOrigin::RemoteSync));
        require(withConfig.value(modeKey) == "disabled" && withConfig.value(dirKey).toString().isEmpty()
                && withConfig.value(scaleKey).toInt() == 125,
            "sync ignores device-local mpv configuration while applying other settings");
#if defined(SPOOL_APPLE_MOBILE)
        // Simulate a database containing a folder chosen on a build that allows it.
        QCoro::waitFor(database.saveSettings({ { modeKey, "custom" }, { dirKey, folder } }));
        const QString savedFolder = folder;
#else
        const QString savedFolder = QFileInfo(folder).canonicalFilePath();
        require(!savedFolder.isEmpty(), "resolve the custom mpv folder before unmounting it");
        QCoro::waitFor(withConfig.applyValues(
            { { modeKey, QStringLiteral("custom") }, { dirKey, folder } }, Spool::ChangeOrigin::User));
        require(QCoro::waitFor(database.loadSettingAsync(dirKey)) == savedFolder
                && QCoro::waitFor(database.loadSettingAsync(modeKey)) == QStringLiteral("custom"),
            "the custom mpv folder was saved");
        require(QDir(folder).removeRecursively(), "the folder is unmounted for this launch");
#endif
        SettingsController withoutFolder(&database, nullptr, nullptr);
        int notices = 0;
        QObject::connect(&withoutFolder, &SettingsController::errorOccurred, [&] { ++notices; });
        QCoro::waitFor(withoutFolder.loadLocalAsync());
        QCoro::waitFor(withoutFolder.loadLocalAsync());
        require(notices == 1 && withoutFolder.value(modeKey) == "disabled", "disable custom config and explain once");
        require(QCoro::waitFor(database.loadSettingAsync(dirKey)) == savedFolder
                && QCoro::waitFor(database.loadSettingAsync(modeKey)) == QStringLiteral("custom"),
            "an mpv folder that is only unavailable keeps its saved choice");
        require(withoutFolder.value(scaleKey).toInt() == 125, "refusing the folder preserves other settings");
#if !defined(SPOOL_APPLE_MOBILE)
        require(QDir().mkpath(folder), "the drive returns");
        SettingsController restored(&database, nullptr, nullptr);
        QCoro::waitFor(restored.loadLocalAsync());
        require(restored.value(modeKey) == "custom" && restored.value(dirKey) == savedFolder,
            "the saved folder is used on the next launch");
#endif
    }
    database.shutdown();
    return EXIT_SUCCESS;
}
