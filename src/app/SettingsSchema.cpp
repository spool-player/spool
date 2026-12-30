#include "SettingsSchema.h"
#include "../platform/PlatformSystemProbes.h"
#include "../player/AudioFilters.h"
#include "../player/MpvOptionProfile.h"

#include "../media/MediaTypes.h"
#include "../platform/PlatformCapabilities.h"
#include "../platform/PlatformSettingsPolicy.h"

#include <QCoreApplication>
#include <QLocale>
#include <QSet>
#include <QVariantMap>
#include <QtGlobal>

#include <algorithm>
#include <cmath>

namespace Spool {
namespace {

    // Enhanced puts every frame through libplacebo, which is where the
    // scaling, tone mapping and debanding live. Direct hands the decoder its
    // own surface and lets the display pipeline do that work instead: far
    // cheaper, and the only thing a weak television box can sustain at 4K.
    constexpr SettingChoice kLocaleChoices[] = {
        { "system", "System" },
        { "en-AU", "English (Australia)" },
        { "en-GB", "English (United Kingdom)" },
        { "en-US", "English (United States)" },
    };
    constexpr SettingChoice kMpvLogLevels[] = {
        { "default", "Platform default" },
        { "no", "Off" },
        { "fatal", "Fatal" },
        { "error", "Error" },
        { "warn", "Warning" },
        { "info", "Info" },
        { "v", "Verbose" },
        { "debug", "Debug" },
        { "trace", "Trace" },
    };
    constexpr SettingChoice kVideoOutputChoices[] = {
        { "enhanced", "Enhanced" },
        { "direct", "Direct" },
    };
    // Named for what is traded, not for a number: each rung down gives up
    // scaler taps, linear-light resampling and measured tone curves, in that
    // order.
    constexpr SettingChoice kRenderQualityChoices[] = {
        { "maximum", "Maximum" },
        { "high", "High" },
        { "balanced", "Balanced" },
        { "fast", "Fast" },
    };
    constexpr SettingChoice kSoftwareRendererChoices[] = {
        { "auto", "Automatic" },
        { "gpu", "OpenGL (gpu)" },
        { "gpu-next", "OpenGL (gpu-next, experimental)" },
    };
    constexpr SettingChoice kHdrOutputChoices[] = {
        { "auto", "Automatic" },
        { "always", "Always" },
        { "never", "Never" },
    };
    // Only the backends this platform's build can actually create. The scene
    // graph runs on one of these, and it decides what the swapchain can
    // present: OpenGL has no HDR format to offer on any of them, so choosing it
    // is choosing SDR.
    constexpr SettingChoice kGraphicsApiChoices[] = {
        { "auto", "Automatic" },
#if defined(Q_OS_WIN)
        { "d3d11", "Direct3D 11" },
#endif
    // Asked the way MpvVideoItem.cpp asks it, and for the same reason:
    // QT_CONFIG reads a feature macro this translation unit has no answer
    // for, and Qt owning QVulkanInstance says nothing about whether the
    // Vulkan headers the player's own path needs are here.
#if __has_include(<QVulkanInstance>) && __has_include(<vulkan/vulkan.h>)
        { "vulkan", "Vulkan" },
#endif
        { "opengl", "OpenGL" },
    };
    constexpr SettingChoice kAccentChoices[] = { { "0", "Blue" }, { "1", "Purple" }, { "2", "Indigo" } };
    constexpr SettingChoice kTextRenderModeChoices[] = { { "0", "Standard" }, { "1", "Curve" } };
    constexpr SettingChoice kProviderUpdateChoices[]
        = { { "auto", "Automatic" }, { "ask", "Ask first" }, { "manual", "Only when I check" } };
    constexpr SettingChoice kArtworkFormatChoices[]
        = { { "auto", "Automatic" }, { "webp", "WebP (smaller downloads)" }, { "jpeg", "JPEG (faster to decode)" } };
    constexpr SettingChoice kArtworkDownloadChoices[] = { { "auto", "Automatic" }, { "2", "2 at a time" },
        { "4", "4 at a time" }, { "6", "6 at a time" }, { "8", "8 at a time" }, { "12", "12 at a time" },
        { "16", "16 at a time" }, { "24", "24 at a time" }, { "32", "32 at a time" } };
    constexpr SettingChoice kTechnicalMetadataChoices[]
        = { { "Always", "Always" }, { "On details only", "Details page only" }, { "Hidden", "Never" } };
    // "%1" is replaced with the user's preferred-language name when shown.
    constexpr SettingChoice kAudioTrackModeChoices[]
        = { { "Default", "Default (the file’s own default)" }, { "Smart", "Smart (%1 when available)" } };
    constexpr SettingChoice kSubtitleModeChoices[] = { { "Default", "Default (whatever the file marks)" },
        { "Smart", "Smart (%1 when the audio is another language)" }, { "OnlyForced", "Only forced" },
        { "Always", "Always (%1 when available)" }, { "None", "Off" } };
    // Resolution is offered on its own so it can be answered on its own: the
    // bitrate ceiling below caps how many bits arrive, this caps how large a
    // picture the server may send, and neither implies the other.
    constexpr SettingChoice kMaxStreamingHeightChoices[] = {
        { "0", "Source resolution" },
        { "2160", "4K" },
        { "1080", "1080p" },
        { "720", "720p" },
        { "480", "480p" },
        { "360", "360p" },
    };
    constexpr SettingChoice kStreamingHttpChoices[] = { { "auto", "Automatic" },
        { "http3", "Prefer HTTP/3, with fallback" }, { "tcp", "TCP only (no HTTP/3)" }, { "http1", "HTTP/1.1 only" } };
    constexpr SettingChoice kReceiveWindowChoices[]
        = { { "measured", "Measured" }, { "os-auto", "Let the system decide" }, { "4m", "4 MB (expert)" },
              { "8m", "8 MB (expert)" }, { "16m", "16 MB (expert)" } };
    // mpv's audio-spdif codec lists. DTS-HD covers plain DTS cores too.
    constexpr SettingChoice kAudioPassthroughChoices[] = { { "off", "Off" },
        { "dolby", "Dolby Digital and Dolby Digital Plus" }, { "all", "Dolby, DTS and Dolby TrueHD" } };
    constexpr SettingChoice kMpvConfigModeChoices[]
        = { { "disabled", "Off" }, { "standard", "Standard mpv directory" }, { "custom", "Custom directory" } };
    constexpr SettingChoice kSubtitlePresetChoices[] = { { "classic", "Classic" }, { "cinema", "Cinema" },
        { "high-contrast", "High Contrast" }, { "minimal", "Minimal" } };
    constexpr SettingChoice kSubtitleStylingChoices[]
        = { { "Auto", "Automatic" }, { "Native", "Keep the subtitle’s own style" }, { "Scale", "Scale authored text" },
              { "Custom", "Apply my style to dialogue" }, { "Strip", "Remove all authored formatting" } };
    constexpr SettingChoice kSubtitleTextWeightChoices[] = { { "normal", "Normal" }, { "bold", "Bold" } };
    constexpr SettingChoice kSubtitleFontChoices[]
        = { { "", "Atkinson Hyperlegible" }, { "interface", "IBM Plex Sans" } };
    constexpr SettingChoice kSubtitleTextColorChoices[]
        = { { "#ffffff", "White" }, { "#d3d3d3", "Light grey" }, { "#808080", "Grey" }, { "#ffff00", "Yellow" },
              { "#008000", "Green" }, { "#00ffff", "Cyan" }, { "#0000ff", "Blue" }, { "#ff00ff", "Magenta" },
              { "#ff0000", "Red" }, { "#000000", "Black" }, { "#fff1d6", "Warm white" } };
    constexpr SettingChoice kSubtitleEdgeColorChoices[] = { { "#000000", "Black" }, { "#202020", "Charcoal" },
        { "#172439", "Midnight blue" }, { "#4a2338", "Plum" }, { "#808080", "Grey" }, { "#ffffff", "White" } };
    constexpr SettingChoice kSubtitleDropShadowChoices[] = { { "none", "None" }, { "raised", "Raised" },
        { "depressed", "Depressed" }, { "uniform", "Uniform outline" }, { "", "Drop shadow" } };
    constexpr SettingChoice kSubtitleBackgroundChoices[] = { { "transparent", "None" },
        { "translucent", "Translucent black" }, { "opaque", "Solid black" }, { "custom", "Custom box" } };

    constexpr SettingChoice kStreamingMemoryChoices[] = { { "0", "None" }, { "16", "16 MB" }, { "32", "32 MB" },
        { "64", "64 MB" }, { "128", "128 MB (about 1 min at 18 Mbps)" }, { "256", "256 MB (about 2 min at 18 Mbps)" },
        { "512", "512 MB (about 4 min at 18 Mbps)" }, { "1024", "1024 MB (about 8 min at 18 Mbps)" } };

    constexpr SettingChoice kButtonActionChoices[] = { { "none", "No action" }, { "togglePause", "Play / Pause" },
        { "toggleSubs", "Toggle subtitles" }, { "cycleSubs", "Cycle subtitles" }, { "cycleAudio", "Cycle audio track" },
        { "queuePrevious", "Previous queue item" }, { "queueNext", "Next queue item" },
        { "skipBack10", "Skip back 10 s" }, { "skipForward10", "Skip forward 10 s" },
        { "skipBack30", "Skip back 30 s" }, { "skipForward30", "Skip forward 30 s" },
        { "skipBack90", "Skip back 90 s" }, { "skipForward90", "Skip forward 90 s" },
        { "skipBackAndEnableSubs", "Skip back 10 s + enable subs" }, { "skipSegment", "Skip intro / outro" },
        { "mute", "Mute" }, { "subtitleSettings", "Subtitle settings" }, { "sleep", "Sleep timer" },
        { "guide", "Open guide" }, { "showInfo", "Playback info" }, { "stop", "Stop playback" } };

    SettingSpec toggleSpec(const char *key, const char *group, const char *title, const char *description,
        bool defaultOn, SettingTarget target)
    {
        return { key, group, title, description, SettingType::Toggle, defaultOn ? "true" : "false", target,
            SettingNormalizer::Bool };
    }

    SettingSpec selectSpec(const char *key, const char *group, const char *title, const char *description,
        const char *defaultValue, const SettingChoice *choices, qsizetype choiceCount, SettingTarget target,
        SettingNormalizer normalizer = SettingNormalizer::Choice)
    {
        SettingSpec spec { key, group, title, description, SettingType::Select, defaultValue, target, normalizer };
        spec.choices = choices;
        spec.choiceCount = choiceCount;
        return spec;
    }

    template <size_t N>
    SettingSpec selectSpec(const char *key, const char *group, const char *title, const char *description,
        const char *defaultValue, const SettingChoice (&choices)[N], SettingTarget target,
        SettingNormalizer normalizer = SettingNormalizer::Choice)
    {
        return selectSpec(
            key, group, title, description, defaultValue, choices, static_cast<qsizetype>(N), target, normalizer);
    }

    SettingSpec sliderSpec(const char *key, const char *group, const char *title, const char *description,
        const char *defaultValue, int minimum, int maximum, int step, const char *unit, SettingTarget target,
        SettingNormalizer normalizer = SettingNormalizer::IntRange)
    {
        SettingSpec spec { key, group, title, description, SettingType::Slider, defaultValue, target, normalizer };
        spec.minimum = minimum;
        spec.maximum = maximum;
        spec.step = step;
        spec.unit = unit;
        return spec;
    }

    SettingSpec textSpec(
        const char *key, const char *group, const char *title, const char *description, SettingTarget target)
    {
        return { key, group, title, description, SettingType::Text, "", target, SettingNormalizer::String };
    }

    // Rows the settings page owns end to end: the schema only describes how to
    // draw them, and SettingsController never stores their value.
    SettingSpec pageSpec(
        const char *key, const char *group, const char *title, const char *description, SettingType type)
    {
        SettingSpec spec { key, group, title, description, type, "", SettingTarget::External,
            SettingNormalizer::String };
        spec.persisted = false;
        return spec;
    }

    QString typeName(SettingType type)
    {
        switch (type) {
        case SettingType::Action:
            return QStringLiteral("action");
        case SettingType::ReadOnly:
            return QStringLiteral("readonly");
        case SettingType::Text:
            return QStringLiteral("text");
        case SettingType::Toggle:
            return QStringLiteral("toggle");
        case SettingType::Select:
            return QStringLiteral("select");
        case SettingType::Slider:
            return QStringLiteral("slider");
        }
        return QStringLiteral("readonly");
    }

    QString platformName(SettingPlatform platform)
    {
        switch (platform) {
        case SettingPlatform::All:
            return QStringLiteral("all");
        case SettingPlatform::Desktop:
            return QStringLiteral("desktop");
        case SettingPlatform::WebOS:
            return QStringLiteral("webos");
        case SettingPlatform::ColourKeys:
            return QStringLiteral("colourKeys");
        case SettingPlatform::Android:
            return QStringLiteral("android");
        case SettingPlatform::MacOS:
            return QStringLiteral("macOS");
        case SettingPlatform::Apple:
            return QStringLiteral("Apple");
        }
        return QStringLiteral("all");
    }

    bool boolValue(const QVariant& value)
    {
        if (value.typeId() == QMetaType::Bool)
            return value.toBool();
        const QString text = value.toString().trimmed().toLower();
        return text == QStringLiteral("true") || text == QStringLiteral("1") || text == QStringLiteral("yes");
    }

    // Choices left empty here are filled in at runtime (server languages, for
    // example), so there is nothing to snap an incoming value to.
    QString choiceOrDefault(const SettingSpec& spec, const QString& value)
    {
        if (spec.choiceCount == 0)
            return value;
        for (qsizetype i = 0; i < spec.choiceCount; ++i) {
            if (value == QLatin1String(spec.choices[i].value))
                return value;
        }
        return QLatin1String(spec.defaultValue);
    }

    QString normalizedSubtitleColor(QString color, const char *fallback)
    {
        color = color.trimmed().toLower();
        if (!color.startsWith(QLatin1Char('#')) || color.size() != 7)
            return QString::fromLatin1(fallback);
        for (int i = 1; i < color.size(); ++i) {
            const QChar ch = color.at(i);
            if ((ch < QLatin1Char('0') || ch > QLatin1Char('9')) && (ch < QLatin1Char('a') || ch > QLatin1Char('f')))
                return QString::fromLatin1(fallback);
        }
        return color;
    }

} // namespace

SettingSpec SettingSpec::perServer() const
{
    auto spec = *this;
    spec.serverOverridable = true;
    return spec;
}

SettingSpec SettingSpec::advanced() const
{
    SettingSpec spec = *this;
    spec.level = SettingLevel::Advanced;
    return spec;
}

SettingSpec SettingSpec::expert() const
{
    SettingSpec spec = *this;
    spec.level = SettingLevel::Expert;
    return spec;
}

SettingSpec SettingSpec::onDesktop() const
{
    SettingSpec spec = *this;
    spec.platform = SettingPlatform::Desktop;
    return spec;
}

SettingSpec SettingSpec::onWebOS() const
{
    SettingSpec spec = *this;
    spec.platform = SettingPlatform::WebOS;
    return spec;
}

SettingSpec SettingSpec::withColourKeys() const
{
    auto spec = *this;
    spec.platform = SettingPlatform::ColourKeys;
    return spec;
}

SettingSpec SettingSpec::onAndroid() const
{
    SettingSpec spec = *this;
    spec.platform = SettingPlatform::Android;
    return spec;
}

SettingSpec SettingSpec::onMacOS() const
{
    auto spec = *this;
    spec.platform = SettingPlatform::MacOS;
    return spec;
}

SettingSpec SettingSpec::onApple() const
{
    auto spec = *this;
    spec.platform = SettingPlatform::Apple;
    return spec;
}

SettingSpec SettingSpec::whenSetTo(const char *otherKey, const char *otherValue) const
{
    SettingSpec spec = *this;
    spec.dependsOnKey = otherKey;
    spec.dependsOnValue = otherValue;
    return spec;
}

SettingSpec SettingSpec::duringHdrPlayback() const
{
    SettingSpec spec = *this;
    spec.requiresHdrPlayback = true;
    return spec;
}

// Declaration order determines row order within each stable category; common
// controls precede the Advanced disclosure in the category consumer.
namespace {
    // Every persisted setting has exactly one sync class, chosen here on
    // purpose: platform visibility does not confer consent, and a new row that
    // is in none of these lists fails the settings-schema test.
    const QStringList& portableSyncKeys()
    {
        static const QStringList keys { QStringLiteral("i18n/locale"), QStringLiteral("theme/accent"),
            QStringLiteral("theme/reducedMotion"), QStringLiteral("theme/technicalMetadata"),
            QStringLiteral("audio/language"), QStringLiteral("audio/trackMode"),
            QStringLiteral("playback/volumeLevelling"), QStringLiteral("playback/rememberSeriesAudioTrack"),
            QString::fromLatin1(kAutoAdvanceEpisodesKey), QString::fromLatin1(AudioFilters::ProfileKey),
            QStringLiteral("playback/autoSkipIntro"), QStringLiteral("playback/autoSkipCredits"),
            QStringLiteral("playback/preferRemux"), QStringLiteral("subtitles/language"),
            QStringLiteral("subtitles/mode"), QStringLiteral("subtitles/styling"),
            QStringLiteral("subtitles/scalePercent"), QStringLiteral("subtitles/verticalPositionPercent"),
            QStringLiteral("subtitles/alwaysOverridePositionAndSize"), QStringLiteral("subtitles/allowInBlackBars"),
            QStringLiteral("subtitles/overrideTextColor"), QStringLiteral("subtitles/textColor"),
            QStringLiteral("subtitles/textWeight"), QStringLiteral("subtitles/textItalic"),
            QStringLiteral("subtitles/font"), QStringLiteral("subtitles/dropShadow"),
            QStringLiteral("subtitles/outlineColor"), QStringLiteral("subtitles/outlineSizePercent"),
            QStringLiteral("subtitles/textBackground"), QStringLiteral("subtitles/backgroundColor"),
            QStringLiteral("subtitles/backgroundOpacityPercent"), QStringLiteral("subtitles/textMargin"),
            QStringLiteral("subtitles/recolorImageSubtitles"), QStringLiteral("subtitles/bitmapSharpnessPercent"),
            QStringLiteral("subtitles/bitmapShadowEnabled"), QStringLiteral("subtitles/bitmapShadowCoreSize"),
            QStringLiteral("subtitles/bitmapShadowCoreGrow"),
            QStringLiteral("subtitles/bitmapShadowCoreOpacityPercent"),
            QStringLiteral("subtitles/bitmapShadowSpreadEnabled"), QStringLiteral("subtitles/bitmapShadowSpreadSize"),
            QStringLiteral("subtitles/bitmapShadowSpreadGrow"), QStringLiteral("subtitles/bitmapShadowSpreadX"),
            QStringLiteral("subtitles/bitmapShadowSpreadY"),
            QStringLiteral("subtitles/bitmapShadowSpreadOpacityPercent"),
            QStringLiteral("subtitles/bitmapShadowDither"), QStringLiteral("home/hiddenProviderIds") };
        return keys;
    }

    const QStringList& deviceSyncKeys()
    {
        static const QStringList keys { QStringLiteral("artwork/format"), QStringLiteral("artwork/webpQuality"),
            QStringLiteral("artwork/downloads"), QStringLiteral("playback/maxStreamingHeight"),
            QStringLiteral("playback/manualStreamingBitrate"), QStringLiteral("playback/maxStreamingBitrateMbps"),
            QStringLiteral("playback/unlimitedLocalBitrate"), QStringLiteral("artwork/jpegQuality"),
            QStringLiteral("playback/watchedThresholdPercent"), QStringLiteral("playback/showVolumeSlider"),
            QStringLiteral("playback/controlFadeDelaySeconds"), QStringLiteral("playback/seekPreviews"),
            QStringLiteral("playback/accurateTrickplay"), QStringLiteral("playback/trickplayPreviewScalePercent"),
            QStringLiteral("playback/hardwareDecoding"), QStringLiteral("playback/renderQuality"),
            QStringLiteral("playback/autoAdjustQuality"), QStringLiteral("playback/forwardCacheSizeMiB"),
            QStringLiteral("playback/threadedStreaming"), QStringLiteral("playback/maxStreamingThreads"),
            QStringLiteral("playback/forceStreamingThreads"), QStringLiteral("input/redButton"),
            QStringLiteral("input/greenButton"), QStringLiteral("input/yellowButton"),
            QStringLiteral("input/blueButton"), QStringLiteral("updates/automatic"),
            QStringLiteral("providers/updates"), QStringLiteral("shell/diagnostics"),
            QStringLiteral("settings/toneMappingVisualization"), QStringLiteral("shell/latencyGuard"),
            QStringLiteral("shell/latencyOverlay"), QStringLiteral("theme/antialiasedText"),
            QStringLiteral("theme/renderMode"), QStringLiteral("playback/streamingExplore"),
            QStringLiteral("playback/manualStreamingMemory"), QStringLiteral("playback/streamingHttpVersion"),
            QStringLiteral("playback/streamingReceiveWindowMode"),
            QStringLiteral("playback/maxExtraStreamingMemoryMiB"), QStringLiteral("downloads/enabled"),
            QStringLiteral("subtitles/releaseBitmapMemory") };
        return keys;
    }

    bool deviceSyncKey(const QString& key)
    {
        return deviceSyncKeys().contains(key);
    }

    const QStringList& deviceOutputAndConsentKeys()
    {
        static const QStringList keys { QStringLiteral("settings/audioDelayMs"), QStringLiteral("playback/videoOutput"),
            QStringLiteral("playback/softwareRenderer"), QStringLiteral("playback/graphicsApi"),
            QStringLiteral("playback/hdrOutput"), QStringLiteral("playback/hdrPeakNits"),
            QStringLiteral("settings/audioOutputMode"), QStringLiteral("playback/alsaBufferMs"),
            QStringLiteral("subtitles/hdrBrightnessPercent"), QStringLiteral("playback/audioPassthrough"),
            QStringLiteral("downloads/onMobileData") };
        return keys;
    }

    // Persisted settings that never leave this device.
    const QStringList& localSyncKeys()
    {
        static const QStringList keys = deviceOutputAndConsentKeys()
            + QStringList { // Interface scale depends on this screen and viewing distance.
                  QStringLiteral("appearance/uiScalePercent"),
                  // Apple media keys, the macOS menu and native file dialogs integrate with this OS.
                  QStringLiteral("appearance/appleMediaControls"), QStringLiteral("appearance/macOSNavigateMenu"),
                  QStringLiteral("appearance/systemFileDialogs"),
                  // Diagnostics and stats logging are for debugging this install.
                  QStringLiteral("diagnostics/logPlayerStats"), QStringLiteral("diagnostics/mpvLogLevel"),
                  QStringLiteral("playback/logStreamingPerformance"),
                  // mpv config paths name this filesystem.
                  QStringLiteral("playback/mpvConfigDirectory"), QStringLiteral("playback/mpvConfigMode"),
                  QStringLiteral("playback/volume"), QStringLiteral("playback/muted"),
                  // Security: accepting remote commands must never be switched on remotely.
                  QStringLiteral("remote/acceptCommands")
              };
        return keys;
    }
}

const QVector<SettingSpec>& settingSpecs()
{
    const PlatformAudioOutputPolicy& audioOutput = platformAudioOutputPolicy();
#if defined(Q_OS_MACOS)
    constexpr bool systemMediaControlsDefault = false;
#else
    constexpr bool systemMediaControlsDefault = true;
#endif
    static const QVector<SettingSpec> specs = [&] {
        const auto memory = platformMemoryPolicy();
        const auto total = memory.totalBytes > 0 ? memory.totalBytes : memory.fallbackBytes;
        QVector<SettingSpec> rows {

            sliderSpec("appearance/uiScalePercent", "Appearance", "Interface scale", "", "100", 50, 180, 5, "%",
                SettingTarget::UiScale),
            selectSpec("i18n/locale", "Appearance", "Language", "Some text only changes after a restart", "system",
                kLocaleChoices, SettingTarget::Locale),
            selectSpec("theme/accent", "Appearance", "Accent colour", "", "0", kAccentChoices, SettingTarget::External),
            toggleSpec("theme/reducedMotion", "Appearance", "Reduced motion", "", false, SettingTarget::External),
            toggleSpec("appearance/systemFileDialogs", "Appearance", "macOS file and folder dialogs",
                "Turn off to use Spool’s file and folder dialogs", true, SettingTarget::External)
                .onMacOS(),
            toggleSpec("appearance/macOSNavigateMenu", "Appearance", "macOS Navigate menu",
                "Add Open Files, Search, and Settings to the system menu bar", false, SettingTarget::External)
                .onMacOS(),
            toggleSpec("appearance/appleMediaControls", "Appearance", "System playback controls",
                "Show what is playing and allow playback control through the system", systemMediaControlsDefault,
                SettingTarget::External)
                .onApple(),
            selectSpec("theme/technicalMetadata", "Appearance", "Technical details",
                "Codec, resolution, and audio format", "Always", kTechnicalMetadataChoices, SettingTarget::External)
                .advanced(),
            toggleSpec("theme/antialiasedText", "Appearance", "Smooth text", "", true, SettingTarget::External)
                .advanced(),
            selectSpec("theme/renderMode", "Appearance", "Text rendering", "", "0", kTextRenderModeChoices,
                SettingTarget::External)
                .advanced(),
            selectSpec("artwork/format", "Appearance", "Artwork format",
                "Automatic picks JPEG on TVs, where decoding costs more than downloading", "auto",
                kArtworkFormatChoices, SettingTarget::ArtworkFormat)
                .advanced(),
            sliderSpec("artwork/webpQuality", "Appearance", "WebP quality", "", "75", 40, 100, 1, "",
                SettingTarget::ArtworkWebpQuality)
                .advanced(),
            sliderSpec("artwork/jpegQuality", "Appearance", "JPEG quality",
                "JPEG needs a higher number than WebP to look the same", "82", 40, 100, 1, "",
                SettingTarget::ArtworkJpegQuality)
                .advanced(),
            selectSpec("artwork/downloads", "Appearance", "Artwork downloads",
                "Automatic measures the server and opens more downloads at once while that keeps posters "
                "arriving faster",
                "auto", kArtworkDownloadChoices, SettingTarget::ArtworkDownloads)
                .advanced(),
            toggleSpec("remote/acceptCommands", "Remote Control", "Allow remote control",
                "Other devices signed in to the same server can play, pause, change volume and tracks, navigate and "
                "type here",
                true, SettingTarget::RemoteControlTargetEnabled),
            selectSpec("audio/language", "Playback", "Preferred audio language", "", "", nullptr, 0,
                SettingTarget::AudioLanguage),
            selectSpec("audio/trackMode", "Playback", "Audio track", "", "Default", kAudioTrackModeChoices,
                SettingTarget::AudioTrackMode),
            toggleSpec("playback/rememberSeriesAudioTrack", "Playback", "Remember audio track per series",
                "The selected track stays on this device.", true, SettingTarget::RememberSeriesAudioTrack),
            toggleSpec(kAutoAdvanceEpisodesKey, "Playback", "Auto-play next episode",
                "Show Next Up near the end of an episode", true, SettingTarget::External),
            toggleSpec("playback/autoSkipIntro", "Playback", "Automatically skip intros",
                "With this turned off, show a Skip intro button", false, SettingTarget::AutoSkipIntro),
            toggleSpec("playback/autoSkipCredits", "Playback", "Automatically skip credits",
                "With this turned off, show a Skip credits button", false, SettingTarget::AutoSkipCredits),
            { AudioFilters::ProfileKey, "Playback", "Audio filters", "Edit and arrange your playback filters",
                SettingType::Action, "", SettingTarget::AudioFilters, SettingNormalizer::String },
            pageSpec("action/watchHistory", "Playback", "Watch history",
                "Manage playback and resume points on this device", SettingType::Action),
            sliderSpec("playback/watchedThresholdPercent", "Playback", "Mark watched at",
                "Spool marks watched when playback stops at this percentage. Your server may mark it sooner. "
                "Applies only on this device; does not change the server’s resume policy",
                "90", 50, 100, 1, "%", SettingTarget::External),
            sliderSpec("settings/audioDelayMs", "Playback", "Audio sync", "", "0", -2000, 2000, 10, "ms",
                SettingTarget::AudioDelay),
            sliderSpec("playback/volume", "Playback", "App volume", "", "100", 0, 100, 1, "%", SettingTarget::External)
                .onDesktop(),
            toggleSpec("playback/muted", "Playback", "Mute", "", false, SettingTarget::External).onDesktop(),
            toggleSpec("playback/showVolumeSlider", "Playback", "Volume slider in the player", "", true,
                SettingTarget::PlayerVolumeSlider)
                .onDesktop(),
            sliderSpec("playback/controlFadeDelaySeconds", "Playback", "Hide player controls after", "", "4", 1, 10, 1,
                "s", SettingTarget::External),
            toggleSpec("playback/accurateTrickplay", "Playback", "Accurate seek previews",
                "Uses a slower, accurate JPEG transform. Off uses the faster transform; both preserve encoded "
                "resolution",
                false, SettingTarget::External)
                .advanced()
                .whenSetTo("playback/seekPreviews", "true"),
            sliderSpec("playback/trickplayPreviewScalePercent", "Playback", "Seek preview size",
                "Relative to the interface scale, independent of the server’s thumbnail resolution", "100", 25, 200, 5,
                "%", SettingTarget::External)
                .advanced()
                .whenSetTo("playback/seekPreviews", "true"),
            selectSpec("playback/videoOutput", "Playback", "Video output",
                "Enhanced processes each frame on the GPU. Direct sends it straight to the display", "enhanced",
                kVideoOutputChoices, SettingTarget::VideoOutputMode)
                .onAndroid()
                .advanced(),
            selectSpec("playback/softwareRenderer", "Playback", "Software video renderer",
                "For codecs Starfish cannot decode. Automatic uses gpu; gpu-next is experimental. "
                "Keeps lightweight rendering settings. Applies to the next playback",
                "auto", kSoftwareRendererChoices, SettingTarget::SoftwareRenderer)
                .onWebOS()
                .advanced(),
            toggleSpec("playback/hardwareDecoding", "Playback", "Hardware decoding",
                "Use the GPU to decode video when supported. Turn off to use the CPU. Applies to the next playback",
                true, SettingTarget::HardwareDecoding)
                .onDesktop(),
            selectSpec("playback/renderQuality", "Playback", "Picture quality",
                "How much work the GPU does on each frame. Lowered automatically if playback drops frames", "balanced",
                kRenderQualityChoices, SettingTarget::RenderQuality)
                .advanced(),
            toggleSpec("playback/autoAdjustQuality", "Playback", "Adjust quality automatically",
                "Step down a rung when playback drops frames on this device", true,
                SettingTarget::AutoAdjustRenderQuality)
                .advanced(),
            selectSpec("playback/graphicsApi", "Playback", "Graphics backend",
                "Applies when Spool next starts. Automatic picks the backend this platform presents HDR through. "
                "OpenGL is the SDR compatibility choice",
                "auto", kGraphicsApiChoices, SettingTarget::GraphicsApi)
                .onDesktop()
                .advanced(),
            selectSpec("playback/hdrOutput", "Playback", "HDR output",
                "Applies when Spool next starts. Automatic enables HDR on supported Linux Wayland Vulkan and Windows "
                "Direct3D 11 displays with OS HDR enabled. Unsupported outputs stay SDR",
                "auto", kHdrOutputChoices, SettingTarget::HdrOutputMode)
                .onDesktop()
                .expert(),
            sliderSpec("playback/hdrPeakNits", "Playback", "Display peak brightness",
                "What the display can actually reach. Zero uses OS or compositor-reported luminance when available",
                "0", 0, 4000, 50, " nits", SettingTarget::HdrPeakBrightness)
                .onDesktop()
                .expert(),
            selectSpec("settings/audioOutputMode", "Playback", "Audio output", "Applies the next time something plays",
                audioOutput.defaultValue, audioOutput.choices, audioOutput.choiceCount, SettingTarget::AudioOutput,
                SettingNormalizer::AudioOutput)
                .advanced(),
            sliderSpec("playback/alsaBufferMs", "Playback", "ALSA buffer",
                "A larger buffer can reduce audio dropouts. Applies the next time something plays", "40", 20, 250, 10,
                " ms", SettingTarget::AlsaBuffer)
                .onWebOS()
                .advanced()
                .whenSetTo("settings/audioOutputMode", "alsa"),
            toggleSpec("playback/volumeLevelling", "Playback", "Volume levelling",
                "Plays music at an even volume using loudness data from the server or the file.", true,
                SettingTarget::VolumeLevelling),
            selectSpec("playback/audioPassthrough", "Playback", "Audio passthrough",
                "Sends surround soundtracks to an AV receiver or soundbar undecoded. Leave off unless one is "
                "connected over HDMI or optical",
                "off", kAudioPassthroughChoices, SettingTarget::AudioPassthrough)
                .advanced()
                .onAndroid(),
            selectSpec("playback/mpvConfigMode", "Playback", "mpv configuration",
                "Your own mpv config can change or break playback", "disabled", kMpvConfigModeChoices,
                SettingTarget::MpvConfigMode)
                .expert()
                .onDesktop(),
            textSpec("playback/mpvConfigDirectory", "Playback", "mpv directory",
                "Must hold mpv.conf and any scripts you want", SettingTarget::MpvConfigDirectory)
                .expert()
                .onDesktop()
                .whenSetTo("playback/mpvConfigMode", "custom"),

            selectSpec("playback/maxStreamingHeight", "Streaming", "Resolution limit",
                "Anything larger is scaled down by the server", "0", kMaxStreamingHeightChoices,
                SettingTarget::MaxStreamingHeight)
                .perServer(),
            toggleSpec("playback/manualStreamingBitrate", "Streaming", "Set my own bitrate limit",
                "Otherwise the limit is measured for you", false, SettingTarget::ManualStreamingBitrate)
                .perServer(),
            pageSpec("action/connectionSpeed", "Streaming", "Connection speed", "", SettingType::Action),
            sliderSpec("playback/maxStreamingBitrateMbps", "Streaming", "Bitrate limit",
                "Anything higher is transcoded by the server", "120", 5, 1000, 5, "Mbps",
                SettingTarget::MaxStreamingBitrate)
                .perServer()
                .whenSetTo("playback/manualStreamingBitrate", "true"),
            toggleSpec("playback/unlimitedLocalBitrate", "Streaming", "No limit on the local network",
                "Applies when the server sees you as local", false, SettingTarget::UnlimitedLocalBitrate)
                .perServer()
                .advanced(),
            toggleSpec("playback/preferRemux", "Streaming", "Prefer remuxing",
                "Repackages instead of re-encoding where it can", true, SettingTarget::PreferRemux)
                .perServer()
                .advanced(),
            sliderSpec("playback/forwardCacheSizeMiB", "Streaming", "Read-ahead buffer",
                "Applies the next time something plays", "32", 16, 2048, 1, "MB", SettingTarget::ForwardCacheSize,
                SettingNormalizer::PowerOfTwoRange)
                .perServer()
                .advanced(),
            toggleSpec("playback/seekPreviews", "Streaming", "Seek previews",
                "Thumbnails while seeking. Off hides them and stops downloading them", true, SettingTarget::External),
            toggleSpec("playback/threadedStreaming", "Streaming", "Optimized streaming",
                "Downloads with parallel range requests and adapts to the connection. Off uses standard mpv "
                "networking. Applies to the next playback",
                true, SettingTarget::ThreadedStreaming)
                .perServer()
                .advanced(),
            sliderSpec("playback/maxStreamingThreads", "Streaming", "Maximum concurrent requests",
                "Most network requests in flight at once; not decoding threads or sockets. Adapts up to this "
                "limit. Applies to the next playback",
                "8", 1, 16, 1, "", SettingTarget::MaxStreamingThreads)
                .perServer()
                .advanced()
                .whenSetTo("playback/threadedStreaming", "true"),
            toggleSpec("playback/forceStreamingThreads", "Streaming", "Use fixed request count",
                "Always uses the maximum instead of adapting the count. Other safety and optimization still "
                "apply. Applies to the next playback",
                false, SettingTarget::ForceStreamingThreads)
                .perServer()
                .advanced()
                .whenSetTo("playback/threadedStreaming", "true"),
            toggleSpec("playback/streamingExplore", "Streaming", "Keep learning the connection",
                "Try measured request counts and ranges when playback has enough buffer", true,
                SettingTarget::StreamingExplore)
                .perServer()
                .advanced()
                .whenSetTo("playback/threadedStreaming", "true"),
            toggleSpec("playback/manualStreamingMemory", "Streaming", "Set my own memory limit",
                "Otherwise Spool chooses how much spare memory to use", false, SettingTarget::ManualStreamingMemory)
                .perServer()
                .advanced(),
            selectSpec("playback/maxExtraStreamingMemoryMiB", "Streaming", "Extra streaming memory",
                "Used for buffering. Spool uses less when memory is low.", "128", kStreamingMemoryChoices,
                SettingTarget::MaxExtraStreamingMemory)
                .perServer()
                .advanced()
                .whenSetTo("playback/manualStreamingMemory", "true"),
            selectSpec("playback/streamingHttpVersion", "Streaming", "HTTP version",
                "Uses a supported lower version if the server or this build cannot use your preference", "auto",
                kStreamingHttpChoices, SettingTarget::StreamingHttpVersion)
                .perServer()
                .advanced()
                .whenSetTo("playback/threadedStreaming", "true"),
            selectSpec("playback/streamingReceiveWindowMode", "Streaming", "Receive window",
                "Measured starts with system tuning. Fixed sizes are expert overrides and remain subject to system "
                "limits",
                "measured", kReceiveWindowChoices, SettingTarget::StreamingReceiveWindowMode)
                .perServer()
                .advanced()
                .whenSetTo("playback/threadedStreaming", "true"),
            toggleSpec("playback/logStreamingPerformance", "Streaming", "Log streaming performance",
                "Log actual playback download speed, buffering and CPU usage once per second. "
                "Off by default; does not log media URLs or credentials",
                false, SettingTarget::LogStreamingPerformance)
                .advanced(),

            selectSpec("subtitles/language", "Subtitles", "Preferred language",
                "Used when subtitles are picked for you", "", nullptr, 0, SettingTarget::SubtitleLanguage),
            selectSpec("subtitles/mode", "Subtitles", "When to show subtitles", "", "Default", kSubtitleModeChoices,
                SettingTarget::SubtitleMode),
            pageSpec("action/subtitleSettings", "Subtitles", "Subtitle appearance", "", SettingType::Action),

            // Shown by the subtitle appearance panel, which can sit over live video.
            selectSpec("action/subtitleAppearancePreset", "Subtitle Appearance", "Text preset",
                "Choose a starting style for text subtitles", "classic", kSubtitlePresetChoices,
                SettingTarget::External),
            selectSpec("subtitles/styling", "Subtitle Appearance", "Authored formatting",
                "Choose how to apply your style to formatted subtitles", "Auto", kSubtitleStylingChoices,
                SettingTarget::SubtitleStyling)
                .advanced(),
            sliderSpec("subtitles/scalePercent", "Subtitle Appearance", "Subtitle size",
                "Matches text and image subtitle size", "100", 50, 200, 5, "%", SettingTarget::SubtitleScale),
            sliderSpec("subtitles/verticalPositionPercent", "Subtitle Appearance", "Vertical position",
                "Lower values move subtitles up the screen", "95", 0, 100, 1, "%",
                SettingTarget::SubtitleVerticalPosition),
            sliderSpec("subtitles/textMargin", "Subtitle Appearance", "Text margin",
                "Add space below plain text subtitles", "0", 0, 80, 2, "px", SettingTarget::SubtitleTextMargin)
                .advanced(),
            toggleSpec("subtitles/alwaysOverridePositionAndSize", "Subtitle Appearance",
                "Always override size and position", "Also moves subtitles that place themselves", false,
                SettingTarget::SubtitlePositionAndSizeOverride),
            toggleSpec("subtitles/allowInBlackBars", "Subtitle Appearance", "Allow in black bars", "", true,
                SettingTarget::SubtitleAllowInBlackBars)
                .advanced(),
            toggleSpec("subtitles/overrideTextColor", "Subtitle Appearance", "Override text colour",
                "Use the selected colour instead of authored text colours", false,
                SettingTarget::SubtitleTextColorOverride),
            selectSpec("subtitles/textColor", "Subtitle Appearance", "Text colour", "", "#ffffff",
                kSubtitleTextColorChoices, SettingTarget::SubtitleTextColor, SettingNormalizer::SubtitleColor)
                .advanced(),
            selectSpec("subtitles/textWeight", "Subtitle Appearance", "Text weight", "Bold reads better on busy scenes",
                "normal", kSubtitleTextWeightChoices, SettingTarget::SubtitleTextWeight)
                .advanced(),
            toggleSpec("subtitles/textItalic", "Subtitle Appearance", "Italic text", "", false,
                SettingTarget::SubtitleTextItalic)
                .advanced(),
            selectSpec("subtitles/font", "Subtitle Appearance", "Font", "", "", kSubtitleFontChoices,
                SettingTarget::SubtitleFont, SettingNormalizer::SubtitleFont)
                .advanced(),
            selectSpec("subtitles/dropShadow", "Subtitle Appearance", "Text shadow", "", "", kSubtitleDropShadowChoices,
                SettingTarget::SubtitleDropShadow)
                .advanced(),
            selectSpec("subtitles/outlineColor", "Subtitle Appearance", "Outline colour", "", "#000000",
                kSubtitleEdgeColorChoices, SettingTarget::SubtitleOutlineColor, SettingNormalizer::SubtitleColor)
                .advanced(),
            sliderSpec("subtitles/outlineSizePercent", "Subtitle Appearance", "Outline thickness",
                "Relative to the standard outline", "100", 0, 200, 5, "%", SettingTarget::SubtitleOutlineSize)
                .advanced(),
            selectSpec("subtitles/textBackground", "Subtitle Appearance", "Background box", "", "transparent",
                kSubtitleBackgroundChoices, SettingTarget::SubtitleTextBackground)
                .advanced(),
            selectSpec("subtitles/backgroundColor", "Subtitle Appearance", "Box colour", "", "#000000",
                kSubtitleEdgeColorChoices, SettingTarget::SubtitleBackgroundColor, SettingNormalizer::SubtitleColor)
                .advanced()
                .whenSetTo("subtitles/textBackground", "custom"),
            sliderSpec("subtitles/backgroundOpacityPercent", "Subtitle Appearance", "Box opacity", "", "65", 0, 100, 5,
                "%", SettingTarget::SubtitleBackgroundOpacity)
                .advanced()
                .whenSetTo("subtitles/textBackground", "custom"),
            toggleSpec("subtitles/recolorImageSubtitles", "Subtitle Appearance", "Use text colour for images", "",
                false, SettingTarget::SubtitleRecolorImages)
                .advanced(),
            sliderSpec("subtitles/bitmapSharpnessPercent", "Subtitle Appearance", "Sharpness",
                "0% smoother · 100% sharper", "45", 0, 100, 5, "%", SettingTarget::SubtitleBitmapSharpness)
                .advanced(),
            toggleSpec("subtitles/releaseBitmapMemory", "Subtitle Appearance", "Free memory after each subtitle",
                "Image subtitles may take longer to redraw when stepping back", total < memory.lowMemoryBytes,
                SettingTarget::SubtitleReleaseBitmapMemory)
                .advanced(),
            toggleSpec("subtitles/bitmapShadowEnabled", "Subtitle Appearance", "Image shadow",
                "Add a two-layer contrast shadow to image subtitles", true, SettingTarget::SubtitleBitmapShadowEnabled)
                .advanced(),
            sliderSpec("subtitles/bitmapShadowCoreSize", "Subtitle Appearance", "Edge shadow softness",
                "Softness of the tight edge-protection layer", "1", 1, 4, 1, "px",
                SettingTarget::SubtitleBitmapShadowCoreSize)
                .advanced()
                .whenSetTo("subtitles/bitmapShadowEnabled", "true"),
            sliderSpec("subtitles/bitmapShadowCoreGrow", "Subtitle Appearance", "Edge shadow grow",
                "Expand the tight shadow beyond the subtitle edge", "1", 0, 4, 1, "px",
                SettingTarget::SubtitleBitmapShadowCoreGrow)
                .advanced()
                .whenSetTo("subtitles/bitmapShadowEnabled", "true"),
            sliderSpec("subtitles/bitmapShadowCoreOpacityPercent", "Subtitle Appearance", "Edge shadow strength", "",
                "70", 0, 100, 5, "%", SettingTarget::SubtitleBitmapShadowCoreOpacity)
                .advanced()
                .whenSetTo("subtitles/bitmapShadowEnabled", "true"),
            toggleSpec("subtitles/bitmapShadowSpreadEnabled", "Subtitle Appearance", "Wide shadow",
                "Add a soft offset layer behind the edge shadow", true,
                SettingTarget::SubtitleBitmapShadowSpreadEnabled)
                .advanced()
                .whenSetTo("subtitles/bitmapShadowEnabled", "true"),
            sliderSpec("subtitles/bitmapShadowSpreadSize", "Subtitle Appearance", "Wide shadow softness", "", "6", 1,
                16, 1, "px", SettingTarget::SubtitleBitmapShadowSpreadSize)
                .advanced()
                .whenSetTo("subtitles/bitmapShadowEnabled", "true"),
            sliderSpec("subtitles/bitmapShadowSpreadGrow", "Subtitle Appearance", "Wide shadow grow", "", "0", 0, 8, 1,
                "px", SettingTarget::SubtitleBitmapShadowSpreadGrow)
                .advanced()
                .whenSetTo("subtitles/bitmapShadowEnabled", "true"),
            sliderSpec("subtitles/bitmapShadowSpreadX", "Subtitle Appearance", "Wide shadow horizontal offset", "", "2",
                -16, 16, 1, "px", SettingTarget::SubtitleBitmapShadowSpreadX)
                .advanced()
                .whenSetTo("subtitles/bitmapShadowEnabled", "true"),
            sliderSpec("subtitles/bitmapShadowSpreadY", "Subtitle Appearance", "Wide shadow vertical offset", "", "3",
                -16, 16, 1, "px", SettingTarget::SubtitleBitmapShadowSpreadY)
                .advanced()
                .whenSetTo("subtitles/bitmapShadowEnabled", "true"),
            sliderSpec("subtitles/bitmapShadowSpreadOpacityPercent", "Subtitle Appearance", "Wide shadow strength", "",
                "30", 0, 100, 5, "%", SettingTarget::SubtitleBitmapShadowSpreadOpacity)
                .advanced()
                .whenSetTo("subtitles/bitmapShadowEnabled", "true"),
            toggleSpec("subtitles/bitmapShadowDither", "Subtitle Appearance", "Shadow dithering",
                "Reduce banding in wide shadow gradients", true, SettingTarget::SubtitleBitmapShadowDither)
                .advanced()
                .whenSetTo("subtitles/bitmapShadowEnabled", "true"),
            sliderSpec("subtitles/hdrBrightnessPercent", "Subtitle Appearance", "HDR Subtitle Brightness",
                "100% keeps the original brightness", "50", 5, 100, 5, "%", SettingTarget::SubtitleHdrBrightness)
                .advanced()
                .duringHdrPlayback(),
            pageSpec(
                "action/resetSubtitleAppearance", "Subtitle Appearance", "Reset appearance", "", SettingType::Action)
                .advanced(),

            selectSpec(
                "input/redButton", "Remote buttons", "Red", "", "none", kButtonActionChoices, SettingTarget::RedButton)
                .expert()
                .withColourKeys(),
            selectSpec("input/greenButton", "Remote buttons", "Green", "", "skipBackAndEnableSubs",
                kButtonActionChoices, SettingTarget::GreenButton)
                .expert()
                .withColourKeys(),
            selectSpec("input/yellowButton", "Remote buttons", "Yellow", "", "none", kButtonActionChoices,
                SettingTarget::YellowButton)
                .expert()
                .withColourKeys(),
            selectSpec("input/blueButton", "Remote buttons", "Blue", "", "none", kButtonActionChoices,
                SettingTarget::BlueButton)
                .expert()
                .withColourKeys(),

            // Only platforms with an in-app installer expose this preference.
            toggleSpec("updates/automatic", "Updates", "Tell me about updates",
                "Spool checks when it opens and asks before installing an update.", true,
                SettingTarget::AutomaticUpdates),
            pageSpec("action/checkUpdates", "Updates", "Check now", "", SettingType::Action),

            toggleSpec("downloads/enabled", "Downloads", "Allow downloads",
                "For a USB drive plugged into this TV. Off by default because the TV’s own storage is small", false,
                SettingTarget::External)
                .onWebOS(),
            toggleSpec("downloads/onMobileData", "Downloads", "Download on mobile data",
                "Also on a hotspot or other Wi-Fi with a data limit. When off, downloads wait", false,
                SettingTarget::External),
            pageSpec("action/downloads", "Downloads", "Downloads", "Manage downloads and play them offline",
                SettingType::Action),
            pageSpec("action/downloadDestination", "Downloads", "Download folder", "Applies only to new downloads",
                SettingType::Action),
            pageSpec("action/mobileDownloadDestination", "Downloads", "Download folder",
                "Applies only to new downloads", SettingType::Action)
                .advanced(),

            pageSpec("action/accounts", "Accounts", "Accounts", "", SettingType::Action),
            pageSpec("action/providers", "Accounts", "Add an account", "", SettingType::Action),
            // Providers keep themselves current; asking first is for people
            // who want to know.
            selectSpec("providers/updates", "Accounts", "Provider updates", "", "auto", kProviderUpdateChoices,
                SettingTarget::External)
                .advanced(),
            pageSpec("action/manageCertificates", "Accounts", "Remembered certificates", "", SettingType::Action),
            // Comma-separated provider ids turned off for Home. The settings
            // page opens the Home provider picker rather than editing text.
            SettingSpec { "home/hiddenProviderIds", "Accounts", "Providers on Home", "", SettingType::Action, "",
                SettingTarget::External, SettingNormalizer::String },

#ifdef Q_OS_TVOS
            pageSpec("action/exportDiagnostics", "Diagnostics", "View diagnostics", "", SettingType::Action),
#else
            pageSpec("action/exportDiagnostics", "Diagnostics", "Export diagnostics", "", SettingType::Action),
#endif
            pageSpec("action/clearLogs", "Diagnostics", "Clear logs", "", SettingType::Action),
            selectSpec("diagnostics/mpvLogLevel", "Diagnostics", "mpv log level",
                "Changes mpv logging immediately. Trace enables curl request tracing for newly opened transfers",
                "default", kMpvLogLevels, SettingTarget::MpvLogLevel)
                .expert(),
            toggleSpec("diagnostics/logPlayerStats", "Diagnostics", "Log player and memory statistics",
                "Logs position, buffering, frame and process memory statistics every five seconds during playback",
                false, SettingTarget::LogPlayerStats)
                .expert(),
            toggleSpec("shell/diagnostics", "Diagnostics", "Diagnostics overlay", "", false, SettingTarget::External)
                .expert(),
            toggleSpec("settings/toneMappingVisualization", "Diagnostics", "Tone mapping overlay",
                "False-colour view of how HDR is mapped", false, SettingTarget::ToneMappingVisualization)
                .expert()
                .onDesktop(),
            toggleSpec(
                "shell/latencyGuard", "Diagnostics", "Record input latency", "", true, SettingTarget::LatencyGuard)
                .expert(),
            toggleSpec("shell/latencyOverlay", "Diagnostics", "Warn about slow input", "", false,
                SettingTarget::LatencyOverlay)
                .expert(),
            pageSpec("action/clearLatencyStatistics", "Diagnostics", "Clear latency samples", "", SettingType::Action)
                .expert(),

            pageSpec("about/version", "About", "Spool", "", SettingType::ReadOnly),
            pageSpec("about/locale", "About", "Active language", "", SettingType::ReadOnly),
            pageSpec("action/openSourceNotices", "About", "Open-source notices", "", SettingType::Action),
        };
        for (SettingSpec& spec : rows) {
            const QString key = QString::fromLatin1(spec.key);
            const QLatin1String group(spec.group);
            if (group == QLatin1String("Appearance"))
                spec.categoryId = "appearance";
            else if (group == QLatin1String("Playback") || group == QLatin1String("Remote Control")
                || group == QLatin1String("Remote buttons"))
                spec.categoryId = "playback";
            else if (group == QLatin1String("Subtitles") || group == QLatin1String("Subtitle Appearance"))
                spec.categoryId = "subtitles";
            else if (group == QLatin1String("Streaming"))
                spec.categoryId = "streaming";
            else if (group == QLatin1String("Accounts"))
                spec.categoryId = "sources";
            else if (group == QLatin1String("Downloads"))
                spec.categoryId = "downloads";
            else
                spec.categoryId = "diagnostics";
            spec.destinationKey = spec.key;
            if (group == QLatin1String("Updates")) {
#if defined(SPOOL_WEBOS)
                spec = spec.onWebOS();
#else
                spec = spec.onAndroid();
#endif
            }
            if (key == QLatin1String("action/subtitleAppearancePreset"))
                spec.persisted = false;
            if (group == QLatin1String("Subtitle Appearance"))
                spec.destination = "subtitleSettings";
            else if (key == QLatin1String("settings/audioDelayMs"))
                spec.destination = "player";
            if (key == QLatin1String("appearance/uiScalePercent"))
                spec.searchKeywords = "zoom size interface UI scale accessibility";
            else if (key == QLatin1String("playback/watchedThresholdPercent"))
                spec.searchKeywords = "completion resume watched percentage progress";
            else if (key == QLatin1String("action/accounts") || key == QLatin1String("action/providers"))
                spec.searchKeywords = "sources server login account provider";
            if (portableSyncKeys().contains(key))
                spec.syncPolicy = SettingSyncPolicy::PortableDefault;
            else if (deviceSyncKey(key))
                spec.syncPolicy = SettingSyncPolicy::DeviceOptIn;
            else if (spec.persisted && !localSyncKeys().contains(key))
                qWarning("Setting %s has no sync class; it stays on this device", spec.key);
            switch (spec.target) {
            case SettingTarget::AudioLanguage:
                spec.nativePreference = "audioLanguage";
                break;
            case SettingTarget::AudioTrackMode:
                spec.nativePreference = "audioMode";
                break;
            case SettingTarget::SubtitleLanguage:
                spec.nativePreference = "subtitleLanguage";
                break;
            case SettingTarget::SubtitleMode:
                spec.nativePreference = "subtitleMode";
                break;
            default:
                break;
            }
        }
        return rows;
    }();
    return specs;
}

const SettingSpec *findSettingSpec(const QString& key)
{
    const auto& specs = settingSpecs();
    const auto it = std::find_if(
        specs.cbegin(), specs.cend(), [&key](const SettingSpec& spec) { return key == QLatin1String(spec.key); });
    return it == specs.cend() ? nullptr : &(*it);
}

QVariant settingDefaultValue(const SettingSpec& spec)
{
    if (spec.target == SettingTarget::UiScale)
        return platformDefaultUiScalePercent();
    if (spec.target == SettingTarget::AudioFilters)
        return AudioFilters::encodeProfile(AudioFilters::defaults());

    switch (spec.type) {
    case SettingType::Toggle:
        return boolValue(QLatin1String(spec.defaultValue));
    case SettingType::Slider:
        return std::clamp(QString::fromLatin1(spec.defaultValue).toInt(), spec.minimum, spec.maximum);
    case SettingType::Action:
    case SettingType::ReadOnly:
    case SettingType::Text:
    case SettingType::Select:
        break;
    }
    return QString::fromLatin1(spec.defaultValue);
}

QVariant normalizedSettingValue(const SettingSpec& spec, const QVariant& value)
{
    if (spec.target == SettingTarget::AudioFilters) {
        QString error;
        if (const auto profile = AudioFilters::decodeProfile(value.toString(), error))
            return AudioFilters::encodeProfile(*profile);
    }
    if (spec.target == SettingTarget::AudioLanguage || spec.target == SettingTarget::SubtitleLanguage) {
        const QString code = value.toString().trimmed().toLower();
        if (code.isEmpty())
            return QString();
        const auto language = QLocale::codeToLanguage(code);
        return language == QLocale::AnyLanguage ? QString() : QLocale::languageToCode(language, QLocale::ISO639Part2);
    }
    switch (spec.normalizer) {
    case SettingNormalizer::Bool:
        return boolValue(value);
    case SettingNormalizer::IntRange:
        return std::clamp(value.toString().toInt(), spec.minimum, spec.maximum);
    case SettingNormalizer::PowerOfTwoRange: {
        const int clamped = std::clamp(value.toString().toInt(), spec.minimum, spec.maximum);
        return 1 << std::lround(std::log2(clamped));
    }
    case SettingNormalizer::AudioOutput:
        return normalizedAudioOutputMode(value.toString());
    case SettingNormalizer::Choice:
        return choiceOrDefault(spec, value.toString());

    case SettingNormalizer::SubtitleFont: {
        // Desktop offers installed families on top of the bundled ones, so a
        // "system:" family is valid even though it is not a declared choice.
        const QString font = value.toString();
        if (font.startsWith(QLatin1String("system:"))) {
            const QString family = font.sliced(7).trimmed();
            if (!family.isEmpty() && std::none_of(family.cbegin(), family.cend(), [](QChar ch) {
                    return ch.category() == QChar::Other_Control;
                }))
                return QStringLiteral("system:") + family;
        }
        return choiceOrDefault(spec, font);
    }
    case SettingNormalizer::SubtitleColor:
        return normalizedSubtitleColor(value.toString(), spec.defaultValue);
    case SettingNormalizer::String:
        break;
    }
    return value.toString();
}

QVariantMap subtitleAppearancePresetValues(const QString& preset)
{
    // The concrete style settings are the source of truth on disk and in sync.
    // Apply every preset key, including defaults, when switching between looks.
    static const QVariantMap classic = [] {
        QVariantMap defaults;
        for (const char *key :
            { "subtitles/font", "subtitles/textWeight", "subtitles/textItalic", "subtitles/textColor",
                "subtitles/dropShadow", "subtitles/outlineColor", "subtitles/outlineSizePercent",
                "subtitles/textBackground", "subtitles/backgroundColor", "subtitles/backgroundOpacityPercent",
                "subtitles/verticalPositionPercent", "subtitles/textMargin", "subtitles/scalePercent" }) {
            const QString name = QString::fromLatin1(key);
            defaults.insert(name, settingDefaultValue(*findSettingSpec(name)));
        }
        return defaults;
    }();

    QVariantMap values = classic;
    if (preset == QLatin1String("classic"))
        return values;
    if (preset == QLatin1String("cinema")) {
        values[QStringLiteral("subtitles/font")] = QStringLiteral("interface");
        values[QStringLiteral("subtitles/textColor")] = QStringLiteral("#fff1d6");
        values[QStringLiteral("subtitles/dropShadow")] = QStringLiteral("raised");
        values[QStringLiteral("subtitles/outlineSizePercent")] = 85;
        values[QStringLiteral("subtitles/verticalPositionPercent")] = 91;
    } else if (preset == QLatin1String("high-contrast")) {
        values[QStringLiteral("subtitles/textWeight")] = QStringLiteral("bold");
        values[QStringLiteral("subtitles/textColor")] = QStringLiteral("#ffff00");
        values[QStringLiteral("subtitles/scalePercent")] = 115;
        values[QStringLiteral("subtitles/outlineSizePercent")] = 125;
        values[QStringLiteral("subtitles/textBackground")] = QStringLiteral("custom");
        values[QStringLiteral("subtitles/backgroundOpacityPercent")] = 90;
    } else if (preset == QLatin1String("minimal")) {
        values[QStringLiteral("subtitles/dropShadow")] = QStringLiteral("none");
        values[QStringLiteral("subtitles/outlineSizePercent")] = 40;
        values[QStringLiteral("subtitles/scalePercent")] = 90;
    } else {
        return {};
    }
    return values;
}

QString subtitleAppearancePreset(const QVariantMap& values)
{
    const auto classic = subtitleAppearancePresetValues(QStringLiteral("classic"));
    for (const auto& choice : kSubtitlePresetChoices) {
        const QString name = QString::fromLatin1(choice.value);
        const auto preset = subtitleAppearancePresetValues(name);
        const bool matches = std::all_of(preset.keyValueBegin(), preset.keyValueEnd(),
            [&](const auto& entry) { return values.value(entry.first, classic.value(entry.first)) == entry.second; });
        if (matches)
            return name;
    }
    return QStringLiteral("custom");
}

QString serializedSettingValue(const SettingSpec& spec, const QVariant& value)
{
    const QVariant normalized = normalizedSettingValue(spec, value);
    if (spec.type == SettingType::Toggle)
        return normalized.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    if (spec.type == SettingType::Slider)
        return QString::number(normalized.toInt());
    return normalized.toString();
}

SettingSyncClassReport settingSyncClassReport()
{
    SettingSyncClassReport report;
    QSet<QString> persisted;
    for (const SettingSpec& spec : settingSpecs()) {
        const QString key = QString::fromLatin1(spec.key);
        if (!spec.persisted)
            continue;
        persisted.insert(key);
        const int classes
            = int(portableSyncKeys().contains(key)) + int(deviceSyncKey(key)) + int(localSyncKeys().contains(key));
        if (classes == 0)
            report.unclassified.append(key);
        else if (classes > 1)
            report.conflicting.append(key);
    }
    for (const auto *list : { &portableSyncKeys(), &deviceSyncKeys(), &localSyncKeys() }) {
        for (const QString& key : *list) {
            if (!persisted.contains(key))
                report.unknown.append(key);
        }
    }
    return report;
}

bool deviceOutputOrConsent(const QString& key)
{
    return deviceOutputAndConsentKeys().contains(key);
}

SettingSyncPolicy settingSyncPolicy(const SettingSpec& spec, const QVariant& value)
{
    if (spec.target == SettingTarget::SubtitleFont && value.toString().startsWith(QStringLiteral("system:")))
        return SettingSyncPolicy::DeviceOptIn;
    return spec.syncPolicy;
}

bool settingSupportedOnPlatform(const SettingSpec& spec)
{
    if (spec.target == SettingTarget::SubtitleReleaseBitmapMemory)
        return MpvOptionProfile::supportsBitmapRelease();
    if (spec.platform == SettingPlatform::All)
        return true;
    if (spec.platform == SettingPlatform::ColourKeys) {
        const auto& platform = platformCapabilities();
        return platform.isWebOS || (platform.isAndroid && platform.isTV);
    }
#ifdef Q_OS_MACOS
    if (spec.platform == SettingPlatform::MacOS)
        return true;
#endif
#if defined(Q_OS_MACOS) || defined(Q_OS_IOS) || defined(Q_OS_TVOS)
    if (spec.platform == SettingPlatform::Apple)
        return true;
#endif
#if defined(SPOOL_WEBOS)
    return spec.platform == SettingPlatform::WebOS;
#elif defined(Q_OS_ANDROID)
    return spec.platform == SettingPlatform::Android;
#else
    return spec.platform == SettingPlatform::Desktop;
#endif
}

bool settingAcceptsValue(const SettingSpec& spec, const QVariant& value)
{
    if (spec.target == SettingTarget::AudioFilters) {
        QString error;
        return value.metaType().id() == QMetaType::QString && AudioFilters::decodeProfile(value.toString(), error);
    }
    if (spec.type == SettingType::Toggle)
        return value.metaType().id() == QMetaType::Bool;
    if (spec.type == SettingType::Slider) {
        if (value.metaType().id() == QMetaType::Bool || value.metaType().id() == QMetaType::QString)
            return false;
        bool ok = false;
        const double number = value.toDouble(&ok);
        return ok && std::isfinite(number) && number == normalizedSettingValue(spec, value).toInt();
    }
    if (value.metaType().id() != QMetaType::QString)
        return false;
    return normalizedSettingValue(spec, value).toString() == value.toString();
}

bool settingAcceptsRemoteValue(const SettingSpec& spec, const QVariant& value)
{
    return spec.persisted && spec.syncPolicy != SettingSyncPolicy::Never && settingSupportedOnPlatform(spec)
        && settingAcceptsValue(spec, value);
}

QString settingText(const char *source)
{
    return QCoreApplication::translate("SettingsSchema", source);
}

QVariantList settingSchemaModel()
{
    QVariantList model;
    model.reserve(settingSpecs().size());
    for (const SettingSpec& spec : settingSpecs()) {
        QVariantMap row { { QStringLiteral("key"), QLatin1String(spec.key) },
            { QStringLiteral("source"), spec.persisted ? QStringLiteral("settings") : QStringLiteral("page") },
            { QStringLiteral("group"), QLatin1String(spec.group) },
            { QStringLiteral("groupLabel"), settingText(spec.group) },
            { QStringLiteral("categoryId"), QLatin1String(spec.categoryId) },
            { QStringLiteral("searchKeywords"), QLatin1String(spec.searchKeywords) },
            { QStringLiteral("destinationKey"), QLatin1String(spec.destinationKey) },
            { QStringLiteral("destination"), QLatin1String(spec.destination) },
            { QStringLiteral("title"), settingText(spec.title) },
            { QStringLiteral("description"), settingText(spec.description) },
            { QStringLiteral("type"), typeName(spec.type) },
            { QStringLiteral("defaultValue"), settingDefaultValue(spec) },
            { QStringLiteral("level"), static_cast<int>(spec.level) },
            { QStringLiteral("platform"), platformName(spec.platform) },
            { QStringLiteral("dependsOnKey"), QLatin1String(spec.dependsOnKey) },
            { QStringLiteral("dependsOnValue"), QLatin1String(spec.dependsOnValue) },
            { QStringLiteral("requiresHdrPlayback"), spec.requiresHdrPlayback },
            { QStringLiteral("perServer"), spec.serverOverridable },
            { QStringLiteral("syncPolicy"),
                spec.syncPolicy == SettingSyncPolicy::PortableDefault   ? QStringLiteral("portable")
                    : spec.syncPolicy == SettingSyncPolicy::DeviceOptIn ? QStringLiteral("device")
                                                                        : QStringLiteral("never") },
            { QStringLiteral("nativePreference"), QLatin1String(spec.nativePreference) },
            { QStringLiteral("from"), spec.minimum }, { QStringLiteral("to"), spec.maximum },
            { QStringLiteral("step"), spec.step }, { QStringLiteral("unitText"), QLatin1String(spec.unit) } };
        QVariantList values;
        QVariantList labels;
        values.reserve(spec.choiceCount);
        labels.reserve(spec.choiceCount);
        for (qsizetype i = 0; i < spec.choiceCount; ++i) {
            values.push_back(QLatin1String(spec.choices[i].value));
            labels.push_back(settingText(spec.choices[i].label));
        }
        row.insert(QStringLiteral("choiceValues"), values);
        row.insert(QStringLiteral("choiceLabels"), labels);
        model.push_back(row);
    }
    return model;
}

} // namespace Spool
