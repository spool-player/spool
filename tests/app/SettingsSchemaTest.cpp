#include "app/SettingsSchema.h"
#include "app/LocalizationManager.h"
#include "player/AudioFilters.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QHash>
#include <QLocale>
#include <QSet>
#include <QVariantList>
#include <QVariantMap>

#include <cstdlib>

using namespace Spool;

namespace {

QString keyString(const SettingSpec& spec)
{
    return QString::fromLatin1(spec.key);
}

void require(bool condition, const QString& message)
{
    if (!condition)
        SpoolTests::require(false, message.toUtf8().constData());
}

const SettingSpec& requiredSpec(const QString& key)
{
    const SettingSpec *spec = findSettingSpec(key);
    require(spec != nullptr, QStringLiteral("missing setting spec for %1").arg(key));
    return *spec;
}

QSet<QString> stringSet(const QStringList& values)
{
    QSet<QString> result;
    result.reserve(values.size());
    for (const QString& value : values)
        result.insert(value);
    return result;
}

QStringList choiceValues(const SettingSpec& spec)
{
    QStringList values;
    values.reserve(spec.choiceCount);
    for (qsizetype i = 0; i < spec.choiceCount; ++i)
        values.push_back(QString::fromLatin1(spec.choices[i].value));
    return values;
}

QString choiceLabel(const SettingSpec& spec, const QString& value)
{
    for (qsizetype i = 0; i < spec.choiceCount; ++i) {
        if (value == QString::fromLatin1(spec.choices[i].value))
            return QString::fromLatin1(spec.choices[i].label);
    }
    return {};
}

QVariantMap schemaRow(const QString& key)
{
    for (const QVariant& item : settingSchemaModel()) {
        const QVariantMap row = item.toMap();
        if (row.value(QStringLiteral("key")).toString() == key)
            return row;
    }
    return {};
}

QHash<QString, QString> choicesByLabelFromRow(const QVariantMap& row)
{
    const QVariantList values = row.value(QStringLiteral("choiceValues")).toList();
    const QVariantList labels = row.value(QStringLiteral("choiceLabels")).toList();
    require(values.size() == labels.size(), QStringLiteral("schema row choice values and labels diverged"));

    QHash<QString, QString> result;
    result.reserve(values.size());
    for (qsizetype i = 0; i < values.size(); ++i)
        result.insert(values.at(i).toString(), labels.at(i).toString());
    return result;
}

void requiredPersistedKeysArePresentExactlyOnce()
{
    const QStringList expectedKeys {
        QStringLiteral("appearance/uiScalePercent"),
        QStringLiteral("remote/acceptCommands"),
        QStringLiteral("artwork/format"),
        QStringLiteral("artwork/webpQuality"),
        QStringLiteral("artwork/jpegQuality"),
        QStringLiteral("audio/trackMode"),
        QStringLiteral("playback/rememberSeriesAudioTrack"),
        QString::fromLatin1(kAutoAdvanceEpisodesKey),
        QString::fromLatin1(AudioFilters::ProfileKey),
        QStringLiteral("playback/maxStreamingHeight"),
        QStringLiteral("playback/manualStreamingBitrate"),
        QStringLiteral("playback/maxStreamingBitrateMbps"),
        QStringLiteral("playback/unlimitedLocalBitrate"),
        QStringLiteral("playback/preferRemux"),
        QStringLiteral("playback/forwardCacheSizeMiB"),
        QStringLiteral("playback/showVolumeSlider"),
        QStringLiteral("playback/controlFadeDelaySeconds"),
        QStringLiteral("settings/audioDelayMs"),
        QStringLiteral("settings/audioOutputMode"),
        QStringLiteral("subtitles/language"),
        QStringLiteral("playback/mpvConfigMode"),
        QStringLiteral("playback/mpvConfigDirectory"),
        QStringLiteral("subtitles/mode"),
        QStringLiteral("subtitles/styling"),
        QStringLiteral("subtitles/scalePercent"),
        QStringLiteral("subtitles/overrideTextColor"),
        QStringLiteral("subtitles/alwaysOverridePositionAndSize"),
        QStringLiteral("subtitles/bitmapSharpnessPercent"),
        QStringLiteral("subtitles/recolorImageSubtitles"),
        QStringLiteral("subtitles/releaseBitmapMemory"),
        QStringLiteral("subtitles/bitmapShadowEnabled"),
        QStringLiteral("subtitles/bitmapShadowCoreSize"),
        QStringLiteral("subtitles/bitmapShadowCoreGrow"),
        QStringLiteral("subtitles/bitmapShadowCoreOpacityPercent"),
        QStringLiteral("subtitles/bitmapShadowSpreadEnabled"),
        QStringLiteral("subtitles/bitmapShadowSpreadSize"),
        QStringLiteral("subtitles/bitmapShadowSpreadGrow"),
        QStringLiteral("subtitles/bitmapShadowSpreadX"),
        QStringLiteral("subtitles/bitmapShadowSpreadY"),
        QStringLiteral("subtitles/bitmapShadowSpreadOpacityPercent"),
        QStringLiteral("subtitles/bitmapShadowDither"),
        QStringLiteral("subtitles/allowInBlackBars"),
        QStringLiteral("subtitles/textWeight"),
        QStringLiteral("subtitles/font"),
        QStringLiteral("subtitles/textColor"),
        QStringLiteral("subtitles/dropShadow"),
        QStringLiteral("subtitles/textBackground"),
        QStringLiteral("subtitles/verticalPositionPercent"),
        QStringLiteral("subtitles/hdrBrightnessPercent"),
        QStringLiteral("settings/toneMappingVisualization"),
        QStringLiteral("input/redButton"),
        QStringLiteral("input/greenButton"),
        QStringLiteral("input/yellowButton"),
        QStringLiteral("input/blueButton"),
        QStringLiteral("updates/automatic"),
        QStringLiteral("providers/updates"),
        QStringLiteral("playback/videoOutput"),
        QStringLiteral("playback/renderQuality"),
        QStringLiteral("playback/autoAdjustQuality"),
        QStringLiteral("playback/hdrOutput"),
        QStringLiteral("playback/graphicsApi"),
        QStringLiteral("playback/hdrPeakNits"),
    };

    QHash<QString, int> counts;
    counts.reserve(expectedKeys.size());
    for (const SettingSpec& spec : settingSpecs()) {
        if (!spec.persisted)
            continue;
        const QString key = keyString(spec);
        counts[key] += 1;
    }

    for (const QString& key : expectedKeys) {
        require(counts.value(key) == 1,
            QStringLiteral("persisted setting key %1 appeared %2 times").arg(key).arg(counts.value(key)));
    }
    const SettingSpec& autoAdvance = requiredSpec(QString::fromLatin1(kAutoAdvanceEpisodesKey));
    require(autoAdvance.type == SettingType::Toggle && settingDefaultValue(autoAdvance).toBool(),
        QStringLiteral("auto-advance is an enabled-by-default Playback toggle"));
}

void audioFiltersAreAnOptInPlaybackSetting()
{
    const QString key = QString::fromLatin1(AudioFilters::ProfileKey);
    const SettingSpec& spec = requiredSpec(key);
    require(spec.persisted && spec.type == SettingType::Action && spec.target == SettingTarget::AudioFilters,
        QStringLiteral("audio filters must open a dedicated editor and persist as one setting"));
    QString error;
    const auto profile = AudioFilters::decodeProfile(settingDefaultValue(spec).toString(), error);
    require(profile && AudioFilters::activeChain(*profile).isEmpty(), QStringLiteral("audio filters default to off"));
    require(!settingAcceptsValue(spec, QStringLiteral("amovie=/tmp/test")),
        QStringLiteral("schema must reject invalid audio filter data"));
    const QVariantMap row = schemaRow(key);
    require(row.value(QStringLiteral("group")).toString() == QStringLiteral("Playback"),
        QStringLiteral("audio filters must appear in Playback settings"));
}

void audioOutputChoicesMatchPlatform()
{
    const SettingSpec& levelling = requiredSpec(QStringLiteral("playback/volumeLevelling"));
    require(levelling.type == SettingType::Toggle && levelling.persisted && settingDefaultValue(levelling).toBool()
            && levelling.platform == SettingPlatform::All,
        QStringLiteral("music levelling defaults on for every PCM output"));
    const SettingSpec& audioOutput = requiredSpec(QStringLiteral("settings/audioOutputMode"));
#ifdef SPOOL_WEBOS
    const QStringList expectedChoices { QStringLiteral("pulse"), QStringLiteral("alsa"),
        QStringLiteral("starfish-pcm") };
    const QString expectedDefault = QStringLiteral("pulse");
    const QString unknownFallback = QStringLiteral("pulse");
    require(normalizedSettingValue(audioOutput, QStringLiteral("alsa")).toString() == QStringLiteral("alsa"),
        QStringLiteral("saved ALSA output should be preserved"));
    require(
        normalizedSettingValue(audioOutput, QStringLiteral("starfish")).toString() == QStringLiteral("starfish-pcm"),
        QStringLiteral("legacy Starfish output did not normalize to starfish-pcm"));
#elif defined(Q_OS_ANDROID) || defined(SPOOL_APPLE_MOBILE)
    // Mobile media stacks expose system-managed output, not Linux/macOS
    // desktop audio backends, even when Qt also defines their OS-family macro.
    const QStringList expectedChoices { QStringLiteral("auto") };
    const QString expectedDefault = QStringLiteral("auto");
    const QString unknownFallback = QStringLiteral("auto");
#elif defined(Q_OS_LINUX)
    const QStringList expectedChoices { QStringLiteral("auto"), QStringLiteral("pipewire"), QStringLiteral("pulse"),
        QStringLiteral("alsa") };
    const QString expectedDefault = QStringLiteral("auto");
    const QString unknownFallback = QStringLiteral("auto");
#elif defined(Q_OS_WIN)
    const QStringList expectedChoices { QStringLiteral("auto"), QStringLiteral("wasapi") };
    const QString expectedDefault = QStringLiteral("auto");
    const QString unknownFallback = QStringLiteral("auto");
#elif defined(Q_OS_MACOS)
    const QStringList expectedChoices { QStringLiteral("auto"), QStringLiteral("coreaudio") };
    const QString expectedDefault = QStringLiteral("auto");
    const QString unknownFallback = QStringLiteral("auto");
#else
    const QStringList expectedChoices { QStringLiteral("auto") };
    const QString expectedDefault = QStringLiteral("auto");
    const QString unknownFallback = QStringLiteral("auto");
#endif

    require(choiceValues(audioOutput) == expectedChoices,
        QStringLiteral("audio output choices do not match this platform"));
    require(settingDefaultValue(audioOutput).toString() == expectedDefault,
        QStringLiteral("audio output default does not match this platform"));
    for (const QString& choice : expectedChoices) {
        require(normalizedSettingValue(audioOutput, choice).toString() == choice,
            QStringLiteral("audio output choice %1 was not preserved").arg(choice));
    }
    require(normalizedSettingValue(audioOutput, QStringLiteral("unexpected")).toString() == unknownFallback,
        QStringLiteral("unknown audio output did not use the platform default"));
#if defined(Q_OS_ANDROID) || defined(SPOOL_APPLE_MOBILE)
    for (const QString& desktopBackend : { QStringLiteral("pipewire"), QStringLiteral("pulse"), QStringLiteral("alsa"),
             QStringLiteral("wasapi"), QStringLiteral("coreaudio") }) {
        require(normalizedSettingValue(audioOutput, desktopBackend).toString() == QStringLiteral("auto"),
            QStringLiteral("mobile audio retained unsupported desktop backend %1").arg(desktopBackend));
    }
#endif
#ifndef SPOOL_WEBOS
    require(!expectedChoices.contains(QStringLiteral("starfish-pcm")),
        QStringLiteral("non-webOS audio choices must not expose Starfish"));
#endif
}

void resolutionAndBitrateAreSettledSeparately()
{
    // Two ceilings, two questions. A viewer sparing a slow decoder wants a
    // smaller picture at the bitrate they have; a viewer on a metered
    // connection wants fewer bits at the size they have. Neither answer
    // should be buried in the other, and the resolution limit must not be
    // conditioned on the manual-bitrate toggle the way the slider is.
    const SettingSpec& height = requiredSpec(QStringLiteral("playback/maxStreamingHeight"));
    const SettingSpec& bitrateLimit = requiredSpec(QStringLiteral("playback/maxStreamingBitrateMbps"));
    require(
        height.type == SettingType::Select, QStringLiteral("the resolution limit should be a choice, not megabits"));
    require(
        height.group == bitrateLimit.group, QStringLiteral("both ceilings belong beside each other under Streaming"));
    require(settingDefaultValue(height).toInt() == 0,
        QStringLiteral("the resolution limit should default to leaving the source alone"));
    require(height.target == SettingTarget::MaxStreamingHeight,
        QStringLiteral("the resolution limit must reach the device profile, not the bitrate ceiling"));
    require(height.dependsOnKey == nullptr || QString::fromLatin1(height.dependsOnKey).isEmpty(),
        QStringLiteral("capping resolution must not require opting into a manual bitrate first"));
    require(bitrateLimit.target == SettingTarget::MaxStreamingBitrate,
        QStringLiteral("the bitrate ceiling should be unchanged by the resolution one"));

    bool sawSource = false;
    bool saw480 = false;
    for (qsizetype index = 0; index < height.choiceCount; ++index) {
        const QString value = QString::fromLatin1(height.choices[index].value);
        sawSource |= value == QStringLiteral("0");
        saw480 |= value == QStringLiteral("480");
    }
    require(sawSource, QStringLiteral("the resolution limit should offer leaving the source alone"));
    require(saw480, QStringLiteral("the resolution limit should offer the rungs the overlay offers"));
}

void normalizersPreservePersistedValueSemantics()
{
    const SettingSpec& bitrate = requiredSpec(QStringLiteral("playback/maxStreamingBitrateMbps"));
    require(normalizedSettingValue(bitrate, QStringLiteral("4")).toInt() == 5,
        QStringLiteral("streaming bitrate below the floor was not clamped"));
    require(normalizedSettingValue(bitrate, QStringLiteral("1001")).toInt() == 1000,
        QStringLiteral("streaming bitrate above the ceiling was not clamped"));
    require(serializedSettingValue(bitrate, QStringLiteral("42")) == QStringLiteral("42"),
        QStringLiteral("in-range streaming bitrate was not serialized unchanged"));
    const auto& manualMemory = requiredSpec(QStringLiteral("playback/manualStreamingMemory"));
    const auto& memoryLimit = requiredSpec(QStringLiteral("playback/maxExtraStreamingMemoryMiB"));
    require(manualMemory.type == SettingType::Toggle && !settingDefaultValue(manualMemory).toBool(),
        QStringLiteral("streaming memory defaults to automatic"));
    require(memoryLimit.type == SettingType::Select && QLatin1String(memoryLimit.dependsOnKey) == manualMemory.key
            && QLatin1String(memoryLimit.dependsOnValue) == QLatin1String("true")
            && choiceValues(memoryLimit).contains(QStringLiteral("0")) && settingDefaultValue(memoryLimit).toInt() > 0,
        QStringLiteral("a manual choice can disable borrowing or set a positive limit"));
    require(normalizedSettingValue(memoryLimit, 24) == settingDefaultValue(memoryLimit),
        QStringLiteral("an old slider value outside the choices uses the default"));
    const SettingSpec& forwardCache = requiredSpec(QStringLiteral("playback/forwardCacheSizeMiB"));
    require(forwardCache.type == SettingType::Slider && forwardCache.minimum == 16 && forwardCache.maximum == 2048,
        QStringLiteral("forward cache should span 16-2048 MB"));
    require(settingDefaultValue(forwardCache).toInt() == 32, QStringLiteral("forward cache should default to 32 MB"));
    require(normalizedSettingValue(forwardCache, QStringLiteral("256")).toInt() == 256,
        QStringLiteral("valid forward cache size was not preserved"));
    require(normalizedSettingValue(forwardCache, QStringLiteral("300")).toInt() == 256,
        QStringLiteral("forward cache did not snap to the nearest power of two"));
    require(normalizedSettingValue(forwardCache, QStringLiteral("1")).toInt() == 16,
        QStringLiteral("forward cache below 16 MB was not clamped"));
    require(normalizedSettingValue(forwardCache, QStringLiteral("5000")).toInt() == 2048,
        QStringLiteral("forward cache above 2048 MB was not clamped"));
    const SettingSpec& controlFade = requiredSpec(QStringLiteral("playback/controlFadeDelaySeconds"));
    require(controlFade.type == SettingType::Slider && controlFade.minimum == 1 && controlFade.maximum == 10
            && controlFade.step == 1,
        QStringLiteral("playback control fade delay should span 1-10 seconds in one-second steps"));
    require(settingDefaultValue(controlFade).toInt() == 4,
        QStringLiteral("playback controls should keep the existing four-second fade delay by default"));
    require(normalizedSettingValue(controlFade, QStringLiteral("11")).toInt() == 10,
        QStringLiteral("playback control fade delay above 10 seconds was not clamped"));
    const SettingSpec& uiScale = requiredSpec(QStringLiteral("appearance/uiScalePercent"));
    require(normalizedSettingValue(uiScale, QStringLiteral("45")).toInt() == 50,
        QStringLiteral("UI scale below the floor was not clamped"));
    require(normalizedSettingValue(uiScale, QStringLiteral("65")).toInt() == 65,
        QStringLiteral("UI scale above the floor was clamped"));
    require(normalizedSettingValue(uiScale, QStringLiteral("181")).toInt() == 180,
        QStringLiteral("UI scale above the ceiling was not clamped"));
    require(serializedSettingValue(uiScale, QStringLiteral("115")) == QStringLiteral("115"),
        QStringLiteral("in-range UI scale was not serialized as a percentage"));

    const SettingSpec& toggle = requiredSpec(QString::fromLatin1(kAutoAdvanceEpisodesKey));
    require(normalizedSettingValue(toggle, true).toBool(),
        QStringLiteral("boolean QVariant true did not normalize to true"));
    require(normalizedSettingValue(toggle, QStringLiteral(" YES ")).toBool(),
        QStringLiteral("yes boolean text did not normalize to true"));
    require(normalizedSettingValue(toggle, QStringLiteral("1")).toBool(),
        QStringLiteral("1 boolean text did not normalize to true"));
    require(!normalizedSettingValue(toggle, QStringLiteral("0")).toBool(),
        QStringLiteral("0 boolean text did not normalize to false"));
    require(serializedSettingValue(toggle, QStringLiteral("yes")) == QStringLiteral("true"),
        QStringLiteral("truthy boolean text did not serialize to true"));

    const SettingSpec& textColor = requiredSpec(QStringLiteral("subtitles/textColor"));
    require(normalizedSettingValue(textColor, QStringLiteral(" #A0b1C2 ")).toString() == QStringLiteral("#a0b1c2"),
        QStringLiteral("valid subtitle colour was not trimmed and lower-cased"));
    require(normalizedSettingValue(textColor, QStringLiteral("blue")).toString() == QStringLiteral("#ffffff"),
        QStringLiteral("invalid subtitle colour did not fall back to white"));

    const SettingSpec& dropShadow = requiredSpec(QStringLiteral("subtitles/dropShadow"));
    require(normalizedSettingValue(dropShadow, QStringLiteral("uniform")).toString() == QStringLiteral("uniform"),
        QStringLiteral("valid subtitle drop-shadow choice was not preserved"));
    require(normalizedSettingValue(dropShadow, QStringLiteral("outer-glow")).toString().isEmpty(),
        QStringLiteral("invalid subtitle drop-shadow choice did not fall back to the default choice"));
}

void schemaModelExposesEverySpecOnce()
{
    const QVariantList model = settingSchemaModel();
    require(
        model.size() == settingSpecs().size(), QStringLiteral("schema model did not expose one row per setting spec"));

    QSet<QString> modelKeys;
    for (const QVariant& item : model) {
        const QVariantMap row = item.toMap();
        const QString key = row.value(QStringLiteral("key")).toString();
        require(!key.isEmpty(), QStringLiteral("schema row had no key"));
        require(!modelKeys.contains(key), QStringLiteral("schema model exposed duplicate row for %1").arg(key));
        modelKeys.insert(key);

        const SettingSpec& spec = requiredSpec(key);
        require(row.value(QStringLiteral("source")).toString()
                == (spec.persisted ? QStringLiteral("settings") : QStringLiteral("page")),
            QStringLiteral("schema row source diverged for %1").arg(key));
    }

    require(
        modelKeys.size() == settingSpecs().size(), QStringLiteral("schema model key set did not match setting specs"));
    for (const SettingSpec& spec : settingSpecs()) {
        const QString key = keyString(spec);
        require(modelKeys.contains(key), QStringLiteral("schema model missed setting row %1").arg(key));
    }
}

// The page renders rows in declaration order, so a group's rows have to stay
// together or its header would repeat further down the list.
void groupsAreDeclaredContiguously()
{
    QSet<QString> closedGroups;
    QString currentGroup;
    for (const SettingSpec& spec : settingSpecs()) {
        const QString group = QString::fromLatin1(spec.group);
        if (group == currentGroup)
            continue;
        require(!closedGroups.contains(group), QStringLiteral("settings group %1 was declared in two runs").arg(group));
        if (!currentGroup.isEmpty())
            closedGroups.insert(currentGroup);
        currentGroup = group;
    }
}
void everyPersistedSettingHasOneSyncClass()
{
    const auto report = settingSyncClassReport();
    require(report.unclassified.isEmpty(),
        qPrintable(QStringLiteral("give these persisted settings a sync class (portable, device or local) in "
                                  "SettingsSchema.cpp: ")
            + report.unclassified.join(QStringLiteral(", "))));
    require(report.conflicting.isEmpty(),
        qPrintable(QStringLiteral("these settings have more than one sync class: ")
            + report.conflicting.join(QStringLiteral(", "))));
    require(report.unknown.isEmpty(),
        qPrintable(QStringLiteral("these sync classes name no persisted setting: ")
            + report.unknown.join(QStringLiteral(", "))));
    for (const SettingSpec& spec : settingSpecs()) {
        if (QLatin1String(spec.key) == QLatin1String("appearance/uiScalePercent") || !spec.persisted)
            require(spec.syncPolicy == SettingSyncPolicy::Never, "interface scale and pages never sync");
    }
}

void syncPolicyRejectsUnsafeAndUnsupportedValues()
{
    require(QString::fromUtf8(requiredSpec("playback/rememberSeriesAudioTrack").description).contains("this device"),
        QStringLiteral("the track switch explains where the selection stays"));
    require(
        requiredSpec(QStringLiteral("playback/watchedThresholdPercent")).syncPolicy == SettingSyncPolicy::DeviceOptIn,
        QStringLiteral("each device decides when to mark watched unless the viewer opts in"));
    const auto& font = requiredSpec(QStringLiteral("subtitles/font"));
    require(settingSyncPolicy(font, QStringLiteral("system:Example")) == SettingSyncPolicy::DeviceOptIn,
        QStringLiteral("installed font values must require explicit consent"));
    require(settingSyncPolicy(font, QStringLiteral("interface")) == SettingSyncPolicy::PortableDefault,
        QStringLiteral("bundled font values should be portable"));
    for (const QString& key : { QStringLiteral("playback/volume"), QStringLiteral("playback/muted") })
        require(requiredSpec(key).platform == SettingPlatform::Desktop,
            QStringLiteral("only computers remember %1").arg(key));
    for (const QString& key : { QStringLiteral("playback/volume"), QStringLiteral("playback/muted"),
             QStringLiteral("appearance/uiScalePercent"), QStringLiteral("remote/acceptCommands"),
             QStringLiteral("playback/mpvConfigMode"), QStringLiteral("playback/mpvConfigDirectory"),
             QStringLiteral("appearance/systemFileDialogs"), QStringLiteral("appearance/macOSNavigateMenu"),
             QStringLiteral("appearance/appleMediaControls"), QStringLiteral("action/accounts"),
             QStringLiteral("settings/audioDelayMs"), QStringLiteral("playback/audioPassthrough"),
             QStringLiteral("playback/hdrOutput"), QStringLiteral("playback/hdrPeakNits"),
             QStringLiteral("playback/videoOutput"), QStringLiteral("settings/audioOutputMode"),
             QStringLiteral("playback/alsaBufferMs"), QStringLiteral("subtitles/hdrBrightnessPercent"),
             QStringLiteral("downloads/onMobileData") }) {
        const auto& spec = requiredSpec(key);
        require(
            spec.syncPolicy == SettingSyncPolicy::Never && !settingAcceptsRemoteValue(spec, settingDefaultValue(spec)),
            QStringLiteral("device authority/security setting became remotely writable: %1").arg(key));
    }
    const auto& uiScale = requiredSpec(QStringLiteral("appearance/uiScalePercent"));
    for (const int value : { 50, 125, 180 }) {
        require(settingAcceptsValue(uiScale, value), QStringLiteral("valid local UI scale %1 was rejected").arg(value));
        require(!settingAcceptsRemoteValue(uiScale, value),
            QStringLiteral("local UI scale %1 became remotely writable").arg(value));
    }
    for (const QVariant& value :
        { QVariant(45), QVariant(185), QVariant(125.5), QVariant(true), QVariant(QStringLiteral("125")), QVariant() }) {
        require(!settingAcceptsValue(uiScale, value),
            QStringLiteral("invalid local UI scale was accepted: %1").arg(value.toString()));
    }
    const auto& bitrate = requiredSpec(QStringLiteral("playback/maxStreamingBitrateMbps"));
    require(!settingAcceptsRemoteValue(bitrate, 1001) && settingAcceptsRemoteValue(bitrate, 55),
        QStringLiteral("incoming bitrate must not silently clamp an unsupported value"));
    const auto& mode = requiredSpec(QStringLiteral("audio/trackMode"));
    require(!settingAcceptsRemoteValue(mode, QStringLiteral("FutureMode")),
        QStringLiteral("unknown remote enum must remain unmodified"));
    const auto& language = requiredSpec(QStringLiteral("audio/language"));
    require(normalizedSettingValue(language, QStringLiteral("en")) == QStringLiteral("eng"),
        QStringLiteral("language normalization did not use ISO639-2"));
    require(!settingAcceptsRemoteValue(language, QStringLiteral("invalid-language")),
        QStringLiteral("unknown language must not become no-preference"));
    SettingSpec unclassified = language;
    unclassified.syncPolicy = SettingSyncPolicy::Never;
    require(!settingAcceptsRemoteValue(unclassified, QStringLiteral("eng")),
        QStringLiteral("unclassified values must never accept remote writes"));
}

void accountRowsAreProviderNeutral()
{
    for (const QString& key : { QStringLiteral("action/accounts"), QStringLiteral("action/providers"),
             QStringLiteral("providers/updates"), QStringLiteral("action/manageCertificates") })
        requiredSpec(key);
    QSet<QString> keys;
    for (const QVariant& item : settingSchemaModel())
        keys.insert(item.toMap().value(QStringLiteral("key")).toString());
    for (const QString& gone :
        { QStringLiteral("session/account"), QStringLiteral("action/logout"), QStringLiteral("remote/showCastButton") })
        require(!keys.contains(gone), QStringLiteral("%1 belonged to the native Jellyfin client").arg(gone));
}

void subtitleChoicesExplainTheirBehavior()
{
    const SettingSpec& subtitleMode = requiredSpec(QStringLiteral("subtitles/mode"));
    const QString smartLabel = choiceLabel(subtitleMode, QStringLiteral("Smart"));
    require(smartLabel.contains(QStringLiteral("another language")),
        QStringLiteral("Smart subtitle mode should explain the audio-language condition"));
    require(smartLabel.contains(QStringLiteral("%1")),
        QStringLiteral("Smart subtitle mode should carry the preferred-language placeholder"));

    const SettingSpec& audioTrackMode = requiredSpec(QStringLiteral("audio/trackMode"));
    require(choiceLabel(audioTrackMode, QStringLiteral("Smart")).contains(QStringLiteral("%1")),
        QStringLiteral("Smart audio mode should carry the preferred-language placeholder"));

    for (const QString& value : choiceValues(subtitleMode)) {
        require(!choiceLabel(subtitleMode, value).isEmpty(),
            QStringLiteral("subtitle mode %1 should have a label").arg(value));
    }
    const QVariantMap hdrBrightness = schemaRow(QStringLiteral("subtitles/hdrBrightnessPercent"));
    require(hdrBrightness.value(QStringLiteral("requiresHdrPlayback")).toBool()
            && hdrBrightness.value(QStringLiteral("dependsOnKey")).toString().isEmpty(),
        QStringLiteral("HDR brightness should be available without a separate enable toggle"));
    require(hdrBrightness.value(QStringLiteral("defaultValue")).toInt() == 50
            && hdrBrightness.value(QStringLiteral("from")).toInt() == 5,
        QStringLiteral("HDR brightness should default to 50% and allow 5%"));
    const QVariantMap hdrPeak = schemaRow(QStringLiteral("playback/hdrPeakNits"));
    require(hdrPeak.value(QStringLiteral("dependsOnKey")).toString().isEmpty(),
        QStringLiteral("display peak brightness should be reachable whenever HDR output can be forced on, "
                       "not only when it is left on automatic"));
    require(hdrPeak.value(QStringLiteral("defaultValue")).toInt() == 0,
        QStringLiteral("display peak brightness should default to asking the display"));
    require(!settingDefaultValue(requiredSpec(QStringLiteral("subtitles/alwaysOverridePositionAndSize"))).toBool(),
        QStringLiteral("subtitles should follow the file's own placement unless the viewer overrides it"));
    const QVariantMap verticalPosition = schemaRow(QStringLiteral("subtitles/verticalPositionPercent"));
    require(verticalPosition.value(QStringLiteral("defaultValue")).toInt() == 95,
        QStringLiteral("vertical subtitle position should default to 95%"));
    const QVariantMap bitmapSharpness = schemaRow(QStringLiteral("subtitles/bitmapSharpnessPercent"));
    require(bitmapSharpness.value(QStringLiteral("type")).toString() == QStringLiteral("slider")
            && bitmapSharpness.value(QStringLiteral("defaultValue")).toInt() == 45
            && bitmapSharpness.value(QStringLiteral("from")).toInt() == 0
            && bitmapSharpness.value(QStringLiteral("to")).toInt() == 100,
        QStringLiteral("bitmap sharpness should be a slightly-softened percentage slider"));
    const QVariantMap recolorImages = schemaRow(QStringLiteral("subtitles/recolorImageSubtitles"));
    require(recolorImages.value(QStringLiteral("type")).toString() == QStringLiteral("toggle")
            && recolorImages.value(QStringLiteral("choiceValues")).toList().isEmpty(),
        QStringLiteral("image subtitle recolouring should be a simple toggle"));
    const SettingSpec& release = requiredSpec(QStringLiteral("subtitles/releaseBitmapMemory"));
    require(release.type == SettingType::Toggle && release.level == SettingLevel::Advanced
            && release.syncPolicy == SettingSyncPolicy::DeviceOptIn,
        QStringLiteral("bitmap memory should be an advanced device setting"));
    const QVariantMap bitmapShadow = schemaRow(QStringLiteral("subtitles/bitmapShadowEnabled"));
    require(bitmapShadow.value(QStringLiteral("type")).toString() == QStringLiteral("toggle")
            && bitmapShadow.value(QStringLiteral("defaultValue")).toBool()
            && bitmapShadow.value(QStringLiteral("level")).toInt() == static_cast<int>(SettingLevel::Advanced),
        QStringLiteral("image subtitle shadow should be enabled by default and advanced"));
    const QVariantMap bitmapShadowSpread = schemaRow(QStringLiteral("subtitles/bitmapShadowSpreadSize"));
    require(bitmapShadowSpread.value(QStringLiteral("defaultValue")).toInt() == 6
            && bitmapShadowSpread.value(QStringLiteral("from")).toInt() == 1
            && bitmapShadowSpread.value(QStringLiteral("to")).toInt() == 16
            && bitmapShadowSpread.value(QStringLiteral("dependsOnKey")).toString()
                == QStringLiteral("subtitles/bitmapShadowEnabled"),
        QStringLiteral("wide image shadow should default to a mild six-pixel advanced layer"));
    const QVariantMap blackBars = schemaRow(QStringLiteral("subtitles/allowInBlackBars"));
    require(blackBars.value(QStringLiteral("type")).toString() == QStringLiteral("toggle")
            && blackBars.value(QStringLiteral("defaultValue")).toBool(),
        QStringLiteral("black-bar subtitle placement should be an enabled-by-default toggle"));
}

void subtitlePresetsUseValidatedSettings()
{
    const auto& row = requiredSpec(QStringLiteral("action/subtitleAppearancePreset"));
    const QStringList presets { QStringLiteral("classic"), QStringLiteral("cinema"), QStringLiteral("high-contrast"),
        QStringLiteral("minimal") };
    require(!row.persisted && choiceValues(row) == presets, QStringLiteral("preset selector must be derived"));
    require(subtitleAppearancePreset({}) == presets.first(), QStringLiteral("old profiles must default to Classic"));
    for (const auto& name : presets) {
        const auto values = subtitleAppearancePresetValues(name);
        require(!values.isEmpty() && subtitleAppearancePreset(values) == name,
            QStringLiteral("preset %1 did not round-trip").arg(name));
        for (auto it = values.cbegin(); it != values.cend(); ++it) {
            const auto& spec = requiredSpec(it.key());
            require(settingAcceptsRemoteValue(spec, it.value()),
                QStringLiteral("invalid preset value for %1").arg(it.key()));
            require(normalizedSettingValue(spec, serializedSettingValue(spec, it.value())) == it.value(),
                QStringLiteral("preset setting %1 did not serialize").arg(it.key()));
        }
    }
    auto edited = subtitleAppearancePresetValues(QStringLiteral("cinema"));
    edited.insert(QStringLiteral("subtitles/textItalic"), true);
    require(subtitleAppearancePreset(edited) == QStringLiteral("custom"), QStringLiteral("tweaks must select Custom"));
    require(subtitleAppearancePresetValues(QStringLiteral("custom")).isEmpty()
            && subtitleAppearancePresetValues(QStringLiteral("unknown")).isEmpty(),
        QStringLiteral("only listed presets can be applied"));

    for (const QString& key :
        { QStringLiteral("subtitles/outlineColor"), QStringLiteral("subtitles/backgroundColor") }) {
        const auto& spec = requiredSpec(key);
        require(serializedSettingValue(spec, QStringLiteral(" #AB12cD ")) == QStringLiteral("#ab12cd"),
            QStringLiteral("RGB must be normalized for %1").arg(key));
        for (const auto& invalid : { QStringLiteral("#12"), QStringLiteral("#ff002233"),
                 QStringLiteral("#１２３４５６"), QStringLiteral("black"), QStringLiteral("#00XX22") }) {
            require(serializedSettingValue(spec, invalid) == QStringLiteral("#000000")
                    && !settingAcceptsRemoteValue(spec, invalid),
                QStringLiteral("invalid RGB was accepted for %1").arg(key));
        }
    }
    for (const QString& key : { QStringLiteral("subtitles/outlineSizePercent"),
             QStringLiteral("subtitles/backgroundOpacityPercent"), QStringLiteral("subtitles/textMargin") }) {
        const auto& spec = requiredSpec(key);
        require(normalizedSettingValue(spec, -100).toInt() == spec.minimum
                && serializedSettingValue(spec, 1000) == QString::number(spec.maximum)
                && !settingAcceptsRemoteValue(spec, 1000),
            QStringLiteral("range validation failed for %1").arg(key));
    }
    const auto& ass = requiredSpec(QStringLiteral("subtitles/styling"));
    require(serializedSettingValue(ass, QStringLiteral("Strip")) == QStringLiteral("Strip")
            && serializedSettingValue(ass, QStringLiteral("Scale")) == QStringLiteral("Scale")
            && serializedSettingValue(ass, QStringLiteral("unknown")) == QStringLiteral("Auto"),
        QStringLiteral("authored formatting choices must be validated"));
    const auto& font = requiredSpec(QStringLiteral("subtitles/font"));
    require(
        serializedSettingValue(font, QStringLiteral("system: Example Font ")) == QStringLiteral("system:Example Font")
            && serializedSettingValue(font, QStringLiteral("system:\n")).isEmpty()
            && serializedSettingValue(font, QStringLiteral("system:A\nB")).isEmpty(),
        QStringLiteral("custom font family was not sanitized"));
}

void systemLanguageLabelNamesResolvedLanguage()
{
    LocalizationManager localization;
    const QLocale::Language language = QLocale::system().language();
    const QString expected = language == QLocale::C || language == QLocale::AnyLanguage
        ? QStringLiteral("System default")
        : QStringLiteral("System (%1)").arg(QLocale::languageToString(language));
    require(localization.displayNameFor(QStringLiteral("system")) == expected,
        QStringLiteral("system language choice should name the resolved language, if it has one"));
}

void buttonChoicesAndLabelsExposePlayerActions()
{
    const QStringList buttonKeys {
        QStringLiteral("input/redButton"),
        QStringLiteral("input/greenButton"),
        QStringLiteral("input/yellowButton"),
        QStringLiteral("input/blueButton"),
    };
    const QStringList expectedActions {
        QStringLiteral("none"),
        QStringLiteral("togglePause"),
        QStringLiteral("toggleSubs"),
        QStringLiteral("cycleSubs"),
        QStringLiteral("cycleAudio"),
        QStringLiteral("queuePrevious"),
        QStringLiteral("queueNext"),
        QStringLiteral("skipBack10"),
        QStringLiteral("skipForward10"),
        QStringLiteral("skipBack30"),
        QStringLiteral("skipForward30"),
        QStringLiteral("skipBack90"),
        QStringLiteral("skipForward90"),
        QStringLiteral("skipBackAndEnableSubs"),
        QStringLiteral("skipSegment"),
        QStringLiteral("mute"),
        QStringLiteral("subtitleSettings"),
        QStringLiteral("sleep"),
        QStringLiteral("guide"),
        QStringLiteral("showInfo"),
        QStringLiteral("stop"),
    };
    const QSet<QString> expectedActionSet = stringSet(expectedActions);

    for (const QString& key : buttonKeys) {
        const SettingSpec& spec = requiredSpec(key);
        require(spec.choiceCount == expectedActions.size(),
            QStringLiteral("button setting %1 exposed an unexpected action count").arg(key));
        require(stringSet(choiceValues(spec)) == expectedActionSet,
            QStringLiteral("button setting %1 did not expose the expected actions").arg(key));

        const QVariantMap row = schemaRow(key);
        require(!row.isEmpty(), QStringLiteral("schema model missed button row %1").arg(key));
        require(row.value("platform") == "colourKeys", "remote actions need a TV with colour keys");
        const QHash<QString, QString> modelLabels = choicesByLabelFromRow(row);
        require(modelLabels.size() == expectedActions.size(),
            QStringLiteral("schema model button labels changed for %1").arg(key));
    }
}

void segmentSettingsDefaultToPromptAndCanBeSynced()
{
    for (const QString& key :
        { QStringLiteral("playback/autoSkipIntro"), QStringLiteral("playback/autoSkipCredits") }) {
        const auto& spec = requiredSpec(key);
        const auto row = schemaRow(key);
        require(spec.persisted && row.value(QStringLiteral("type")).toString() == QStringLiteral("toggle")
                && row.value(QStringLiteral("categoryId")).toString() == QStringLiteral("playback")
                && settingDefaultValue(spec) == QVariant(false) && settingAcceptsRemoteValue(spec, true),
            QStringLiteral("segment auto-skip must be an opt-in playback preference"));
    }
}

// It named the labels of a side rail that is gone, and nothing read it.
void navigationLabelsAreNotOffered()
{
    require(!findSettingSpec(QStringLiteral("theme/railLabels")),
        QStringLiteral("a setting that changes nothing is offered"));
}

} // namespace

SPOOL_TEST_MAIN("settings-schema")
{
    QCoreApplication app(argc, argv);
    requiredPersistedKeysArePresentExactlyOnce();
    audioFiltersAreAnOptInPlaybackSetting();
    audioOutputChoicesMatchPlatform();
    resolutionAndBitrateAreSettledSeparately();
    normalizersPreservePersistedValueSemantics();
    schemaModelExposesEverySpecOnce();
    groupsAreDeclaredContiguously();
    everyPersistedSettingHasOneSyncClass();
    syncPolicyRejectsUnsafeAndUnsupportedValues();
    accountRowsAreProviderNeutral();
    subtitleChoicesExplainTheirBehavior();
    subtitlePresetsUseValidatedSettings();
    systemLanguageLabelNamesResolvedLanguage();
    buttonChoicesAndLabelsExposePlayerActions();
    segmentSettingsDefaultToPromptAndCanBeSynced();
    navigationLabelsAreNotOffered();
    return EXIT_SUCCESS;
}
