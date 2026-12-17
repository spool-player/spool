#include "platform/PlatformSettingsPolicy.h"

#include "app/SettingsSchema.h"

#include <QFontDatabase>

#include <iterator>

namespace Spool {
namespace {
    // The desktops share every policy but the names of their native audio APIs.
#if defined(Q_OS_MACOS)
    constexpr SettingChoice kChoices[] = { { "auto", "Automatic" }, { "coreaudio", "CoreAudio" } };
#elif defined(Q_OS_WIN)
    constexpr SettingChoice kChoices[] = { { "auto", "Automatic" }, { "wasapi", "WASAPI" } };
#else
    constexpr SettingChoice kChoices[]
        = { { "auto", "Automatic" }, { "pipewire", "PipeWire" }, { "pulse", "PulseAudio" }, { "alsa", "ALSA" } };
#endif
}

const PlatformAudioOutputPolicy& platformAudioOutputPolicy()
{
    static const PlatformAudioOutputPolicy policy { kChoices, qsizetype(std::size(kChoices)), "auto" };
    return policy;
}

QString normalizedPlatformAudioOutputMode(const QString& mode)
{
    for (const SettingChoice& choice : kChoices) {
        if (mode == QLatin1StringView(choice.value))
            return mode;
    }
    return QStringLiteral("auto");
}

QStringList platformSystemSubtitleFonts()
{
    QStringList families = QFontDatabase::families();
    families.sort(Qt::CaseInsensitive);
    families.removeDuplicates();
    return families;
}

int platformDefaultUiScalePercent()
{
    return 100;
}

const char *platformDefaultArtworkFormat()
{
    return "webp";
}

const char *platformDefaultRenderQuality()
{
    return "high";
}

bool platformSupportsDirectVideoOutput()
{
    return false;
}

const char *platformDefaultVideoOutput()
{
    return "enhanced";
}

bool platformUsesPerOutputAudioDelay()
{
    return false;
}
bool platformDefaultRemoteControlTargetEnabled()
{
    return true;
}
QString normalizedPlatformAudioRoute(const QString& output)
{
    return output;
}
QString platformAudioRouteDisplayName(const QString&)
{
    return QStringLiteral("Global");
}
QString platformAudioDelayStorageKey(const QString&)
{
    return QStringLiteral("settings/audioDelayMs");
}
int platformAutomaticAudioDelayMs(const QString&, int, int)
{
    return 0;
}

} // namespace Spool
