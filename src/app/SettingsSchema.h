#pragma once

#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVector>

namespace Spool {

inline constexpr auto kAutoAdvanceEpisodesKey = "playback/autoAdvanceEpisodes";

enum class SettingType {
    Action,
    ReadOnly,
    Text,
    Toggle,
    Select,
    Slider,
};

enum class SettingLevel {
    Essential,
    Advanced,
    Expert,
};

enum class SettingPlatform {
    All,
    Desktop,
    WebOS,
    ColourKeys,
    Android,
    MacOS,
    Apple,
};

enum class SettingSyncPolicy { Never, PortableDefault, DeviceOptIn };

enum class SettingTarget {
    External,
    Locale,
    LatencyGuard,
    LatencyOverlay,
    AudioLanguage,
    AudioFilters,
    RemoteControlTargetEnabled,
    ToneMappingVisualization,
    MaxStreamingHeight,
    ManualStreamingBitrate,
    MaxStreamingBitrate,
    UnlimitedLocalBitrate,
    PreferRemux,
    ForwardCacheSize,
    ThreadedStreaming,
    MaxStreamingThreads,
    ForceStreamingThreads,
    LogStreamingPerformance,
    MpvLogLevel,
    LogPlayerStats,
    StreamingExplore,
    ManualStreamingMemory,
    MaxExtraStreamingMemory,
    StreamingReceiveWindowMode,
    StreamingHttpVersion,
    PlayerVolumeSlider,
    AudioDelay,
    AudioOutput,
    AlsaBuffer,
    AudioPassthrough,
    VolumeLevelling,
    UiScale,
    ArtworkFormat,
    ArtworkWebpQuality,
    ArtworkJpegQuality,
    ArtworkDownloads,
    AudioTrackMode,
    RememberSeriesAudioTrack,
    AutoSkipIntro,
    AutoSkipCredits,
    SubtitleLanguage,
    SubtitleMode,
    SubtitleStyling,
    SubtitleTextWeight,
    SubtitleTextItalic,
    SubtitleFont,
    SubtitleTextColor,
    SubtitleTextColorOverride,
    SubtitleDropShadow,
    SubtitleOutlineColor,
    SubtitleOutlineSize,
    SubtitleTextBackground,
    SubtitleBackgroundColor,
    SubtitleBackgroundOpacity,
    SubtitleVerticalPosition,
    SubtitleTextMargin,
    SubtitleScale,
    SubtitlePositionAndSizeOverride,
    SubtitleBitmapSharpness,
    SubtitleRecolorImages,
    SubtitleReleaseBitmapMemory,
    SubtitleBitmapShadowEnabled,
    SubtitleBitmapShadowCoreSize,
    SubtitleBitmapShadowCoreGrow,
    SubtitleBitmapShadowCoreOpacity,
    SubtitleBitmapShadowSpreadEnabled,
    SubtitleBitmapShadowSpreadSize,
    SubtitleBitmapShadowSpreadGrow,
    SubtitleBitmapShadowSpreadX,
    SubtitleBitmapShadowSpreadY,
    SubtitleBitmapShadowSpreadOpacity,
    SubtitleBitmapShadowDither,
    SubtitleAllowInBlackBars,
    SubtitleHdrBrightness,
    RedButton,
    GreenButton,
    YellowButton,
    BlueButton,
    MpvConfigMode,
    MpvConfigDirectory,
    AutomaticUpdates,
    RenderQuality,
    AutoAdjustRenderQuality,
    HardwareDecoding,
    HdrOutputMode,
    GraphicsApi,
    HdrPeakBrightness,
    VideoOutputMode,
    SoftwareRenderer,
};

enum class SettingNormalizer {
    Bool,
    IntRange,
    PowerOfTwoRange,
    String,
    // Snaps to the spec's choices, or passes the value through when the choices
    // are filled in at runtime rather than declared here.
    Choice,
    AudioOutput,

    SubtitleFont,
    SubtitleColor,
};

struct SettingChoice {
    const char *value;
    const char *label;
};

struct SettingSpec {
    const char *key;
    const char *group;
    const char *title;
    const char *description;
    SettingType type;
    const char *defaultValue;
    SettingTarget target;
    SettingNormalizer normalizer;
    const SettingChoice *choices = nullptr;
    qsizetype choiceCount = 0;
    int minimum = 0;
    int maximum = 0;
    int step = 1;
    const char *unit = "";
    SettingLevel level = SettingLevel::Essential;
    SettingPlatform platform = SettingPlatform::All;
    const char *dependsOnKey = "";
    const char *dependsOnValue = "";
    bool persisted = true;
    bool requiresHdrPlayback = false;
    SettingSyncPolicy syncPolicy = SettingSyncPolicy::Never;
    const char *nativePreference = "";
    const char *categoryId = "";
    const char *searchKeywords = "";
    const char *destinationKey = "";
    const char *destination = "category";

    bool serverOverridable = false;
    bool sensitive = false;

    // Declaration modifiers. Each returns a copy so specs read as one
    // expression: slider(...).advanced().onDesktop().
    SettingSpec perServer() const;
    SettingSpec advanced() const;
    SettingSpec expert() const;
    SettingSpec onDesktop() const;
    SettingSpec onWebOS() const;
    SettingSpec withColourKeys() const;
    SettingSpec onAndroid() const;
    SettingSpec onMacOS() const;
    SettingSpec onApple() const;
    SettingSpec whenSetTo(const char *otherKey, const char *otherValue) const;
    SettingSpec duringHdrPlayback() const;
};

const QVector<SettingSpec>& settingSpecs();
const SettingSpec *findSettingSpec(const QString& key);
QVariant settingDefaultValue(const SettingSpec& spec);
QVariant normalizedSettingValue(const SettingSpec& spec, const QVariant& value);
bool deviceOutputOrConsent(const QString& key);
SettingSyncPolicy settingSyncPolicy(const SettingSpec& spec, const QVariant& value);
// Persisted settings missing a sync class, holding more than one, or classified
// without existing. All three are empty in a correct schema.
struct SettingSyncClassReport {
    QStringList unclassified;
    QStringList conflicting;
    QStringList unknown;
};
SettingSyncClassReport settingSyncClassReport();
bool settingSupportedOnPlatform(const SettingSpec& spec);
// Reject unsupported types and values rather than silently normalizing them to
// a clamped value or fallback. Transport admission is a separate policy.
bool settingAcceptsValue(const SettingSpec& spec, const QVariant& value);
// Cross-device writes additionally require persisted, syncable platform settings.
bool settingAcceptsRemoteValue(const SettingSpec& spec, const QVariant& value);
QString serializedSettingValue(const SettingSpec& spec, const QVariant& value);
// A title, description or choice label as this build spells it.
[[nodiscard]] QString settingText(const char *source);
QVariantList settingSchemaModel();
QVariantMap subtitleAppearancePresetValues(const QString& preset);
QString subtitleAppearancePreset(const QVariantMap& values);

} // namespace Spool
