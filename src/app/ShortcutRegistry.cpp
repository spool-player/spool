#include "ShortcutRegistry.h"
#include "common/MediaKeys.h"

#include <QCoreApplication>
#include <QKeySequence>
#include <QStringList>
#include <QVariantMap>

namespace Spool {
namespace {

    using Registry = ShortcutRegistry;
    using Group = Registry::Group;
    using Modifiers = Registry::Modifiers;

    template <std::size_t N>
    consteval Registry::Definition define(Group group, Registry::Scope scope, Registry::Action action,
        const char *label, const Registry::Binding (&list)[N])
    {
        static_assert(N > 0 && N <= Registry::Definition::maxBindings);
        std::array<Registry::Binding, Registry::Definition::maxBindings> storage {};
        for (std::size_t i = 0; i < N; ++i)
            storage[i] = list[i];
        return { group, scope, action, label, storage, N };
    }

    // These are the app's built-in bindings. Platform event normalization,
    // context-specific actions and keys forwarded to mpv live in their routers.
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    // XKB reports both Play and Play/Pause as XF86AudioPlay.
    constexpr Registry::Binding toggleKeys[] { { Qt::Key_MediaTogglePlayPause }, { Qt::Key_MediaPlay } };
    constexpr Registry::Binding playKeys[] { { Qt::Key_Play } };
#else
    constexpr Registry::Binding toggleKeys[] { { Qt::Key_MediaTogglePlayPause } };
    constexpr Registry::Binding playKeys[] { { Qt::Key_MediaPlay }, { Qt::Key_Play } };
#endif
    constexpr Registry::Definition shortcuts[] {
        define(Group::Navigation, Registry::Shell, Registry::ShowHelp,
            QT_TRANSLATE_NOOP("Shortcuts", "Keyboard shortcuts"),
            { { Qt::Key_Question, Modifiers::Plain }, { Qt::Key_F1, Modifiers::Plain, true } }),
        define(Group::Navigation, Registry::Navigation, Registry::Navigate,
            QT_TRANSLATE_NOOP("Shortcuts", "Move focus"),
            { { Qt::Key_Up }, { Qt::Key_Down }, { Qt::Key_Left }, { Qt::Key_Right } }),
        define(Group::Navigation, Registry::Navigation, Registry::Activate,
            QT_TRANSLATE_NOOP("Shortcuts", "Activate the focused control or play/pause when controls are hidden"),
            { { Qt::Key_Return }, { Qt::Key_Enter }, { Qt::Key_Space }, { Qt::Key_Select } }),
        define(Group::Navigation, Registry::Navigation, Registry::GoBack,
            QT_TRANSLATE_NOOP("Shortcuts", "Go back or dismiss"),
            { { Qt::Key_Escape }, { Qt::Key_Back }, { Qt::Key_Backspace } }),
        define(Group::Navigation, Registry::Shell, Registry::Search,
            QT_TRANSLATE_NOOP("Shortcuts", "Open or focus search"), { { Qt::Key_F, Modifiers::Primary } }),
        define(Group::Navigation, Registry::Shell, Registry::OpenSearch, QT_TRANSLATE_NOOP("Shortcuts", "Open search"),
            { { Qt::Key_Slash } }),
        define(Group::Navigation, Registry::InSettings, Registry::SearchSettings,
            QT_TRANSLATE_NOOP("Shortcuts", "Find a setting"), { { Qt::Key_F, Modifiers::Control } }),
        define(Group::Navigation, Registry::Shell, Registry::OpenSettings,
            QT_TRANSLATE_NOOP("Shortcuts", "Open settings"), { { Qt::Key_Comma, Modifiers::Primary } }),
        define(Group::Navigation, Registry::Shell, Registry::OpenFiles,
            QT_TRANSLATE_NOOP("Shortcuts", "Open local files"), { { Qt::Key_O, Modifiers::Primary } }),
        define(Group::Navigation, Registry::Shell, Registry::ZoomIn,
            QT_TRANSLATE_NOOP("Shortcuts", "Increase interface scale"),
            { { Qt::Key_Plus, Modifiers::Control }, { Qt::Key_Equal, Modifiers::Control } }),
        define(Group::Navigation, Registry::Shell, Registry::ZoomOut,
            QT_TRANSLATE_NOOP("Shortcuts", "Decrease interface scale"),
            { { Qt::Key_Minus, Modifiers::Control }, { Qt::Key_Underscore, Modifiers::Control } }),
        define(Group::Navigation, Registry::Shell, Registry::ResetZoom,
            QT_TRANSLATE_NOOP("Shortcuts", "Reset interface scale"), { { Qt::Key_0, Modifiers::Control } }),
        define(Group::Navigation, Registry::Shell, Registry::Diagnostics,
            QT_TRANSLATE_NOOP("Shortcuts", "Toggle diagnostics"), { { Qt::Key_D, Modifiers::Control } }),
        define(Group::Navigation, Registry::Shell, Registry::MediaInfo,
            QT_TRANSLATE_NOOP("Shortcuts", "Show selected media information"), { { Qt::Key_I } }),
        define(Group::Navigation, Registry::Shell, Registry::ContextMenu,
            QT_TRANSLATE_NOOP("Shortcuts", "Open the context menu"), { { Qt::Key_M }, { Qt::Key_Menu } }),
        define(Group::Navigation, Registry::Shell, Registry::MoveLeft,
            QT_TRANSLATE_NOOP("Shortcuts", "Move focus left"), { { Qt::Key_H } }),
        define(Group::Navigation, Registry::Shell, Registry::MoveRight,
            QT_TRANSLATE_NOOP("Shortcuts", "Move focus right"), { { Qt::Key_L } }),

        define(Group::Playback, Registry::Playback, Registry::TogglePlayback,
            QT_TRANSLATE_NOOP("Shortcuts", "Play or pause"), toggleKeys),
        define(Group::Playback, Registry::Playback, Registry::Play, QT_TRANSLATE_NOOP("Shortcuts", "Play"), playKeys),
        define(Group::Playback, Registry::Playback, Registry::Pause, QT_TRANSLATE_NOOP("Shortcuts", "Pause"),
            { { Qt::Key_MediaPause }, { Qt::Key_Pause } }),
        define(Group::Playback, Registry::Playback, Registry::SeekBackward,
            QT_TRANSLATE_NOOP("Shortcuts", "Seek backward on the timeline"),
            { { Qt::Key_Left }, { Qt::Key_AudioRewind } }),
        define(Group::Playback, Registry::Playback, Registry::SeekForward,
            QT_TRANSLATE_NOOP("Shortcuts", "Seek forward on the timeline"),
            { { Qt::Key_Right }, { Qt::Key_AudioForward } }),
        define(Group::Playback, Registry::Playback, Registry::ShowControls,
            QT_TRANSLATE_NOOP("Shortcuts", "Show or navigate playback controls"), { { Qt::Key_Up }, { Qt::Key_Down } }),
        define(Group::Playback, Registry::Playback, Registry::Fullscreen,
            QT_TRANSLATE_NOOP("Shortcuts", "Toggle full screen"), { { Qt::Key_F } }),
        define(Group::Playback, Registry::Playback, Registry::PlaybackStats,
            QT_TRANSLATE_NOOP("Shortcuts", "Toggle playback statistics"), { { Qt::Key_I }, { Qt::Key_Info } }),
        define(Group::Playback, Registry::Playback, Registry::Stop, QT_TRANSLATE_NOOP("Shortcuts", "Stop playback"),
            { { Qt::Key_Q }, { Qt::Key_MediaStop } }),
        define(Group::Playback, Registry::Playback, Registry::ColorActions,
            QT_TRANSLATE_NOOP("Shortcuts", "Run the configured remote button action"),
            { { Qt::Key_Red }, { Qt::Key_Green }, { Qt::Key_Yellow }, { Qt::Key_Blue } }),
        define(Group::Playback, Registry::PlaybackSpeed, Registry::DecreaseSpeed,
            QT_TRANSLATE_NOOP("Shortcuts", "Decrease playback speed"),
            { { Qt::Key_BracketLeft, Modifiers::Unmodified } }),
        define(Group::Playback, Registry::PlaybackSpeed, Registry::IncreaseSpeed,
            QT_TRANSLATE_NOOP("Shortcuts", "Increase playback speed"),
            { { Qt::Key_BracketRight, Modifiers::Unmodified } }),
        define(Group::Playback, Registry::PlaybackSpeed, Registry::ResetSpeed,
            QT_TRANSLATE_NOOP("Shortcuts", "Reset playback speed when no playback menu is open"),
            { { Qt::Key_Backspace, Modifiers::Unmodified } }),

        define(Group::Tracks, Registry::Playback, Registry::AudioMenu,
            QT_TRANSLATE_NOOP("Shortcuts", "Choose an audio track"), { { Qt::Key_A } }),
        define(Group::Tracks, Registry::Playback, Registry::SubtitleMenu,
            QT_TRANSLATE_NOOP("Shortcuts", "Choose subtitles"), { { Qt::Key_S } }),
        define(Group::Tracks, Registry::PlaybackHold, Registry::CycleSubtitles,
            QT_TRANSLATE_NOOP("Shortcuts", "Cycle subtitles"), { { Qt::Key_Down } }),

        define(Group::Queue, Registry::Playback, Registry::PreviousItem,
            QT_TRANSLATE_NOOP("Shortcuts", "Play the previous queue item"), { { Qt::Key_MediaPrevious } }),
        define(Group::Queue, Registry::Playback, Registry::NextItem,
            QT_TRANSLATE_NOOP("Shortcuts", "Play the next queue item"), { { Qt::Key_MediaNext } }),
        define(Group::Queue, Registry::Playback, Registry::SkipSegment,
            QT_TRANSLATE_NOOP("Shortcuts", "Skip the current intro or credits"), { { Qt::Key_T } }),
    };

    constexpr struct {
        Group group;
        const char *title;
    } groupNames[] {
        { Group::Navigation, QT_TRANSLATE_NOOP("Shortcuts", "Global / Navigation") },
        { Group::Playback, QT_TRANSLATE_NOOP("Shortcuts", "Playback") },
        { Group::Tracks, QT_TRANSLATE_NOOP("Shortcuts", "Audio / Subtitles") },
        { Group::Queue, QT_TRANSLATE_NOOP("Shortcuts", "Queue / Chapters") },
    };

    QString keyLabel(const Registry::Binding& binding)
    {
        const auto modifiers = binding.modifiers == Modifiers::Control || binding.modifiers == Modifiers::Primary
            ? Qt::ControlModifier
            : Qt::NoModifier;
        return QKeySequence(QKeyCombination(modifiers, binding.key)).toString(QKeySequence::NativeText);
    }

} // namespace

std::span<const ShortcutRegistry::Definition> ShortcutRegistry::definitions()
{
    return shortcuts;
}

bool ShortcutRegistry::acceptMediaKey(int key) const
{
    if (action(Playback, key) == TogglePlayback)
        key = Qt::Key_MediaTogglePlayPause;
    return Spool::acceptMediaKey(key, false);
}

bool ShortcutRegistry::Binding::matches(Qt::KeyboardModifiers heldModifiers) const
{
    switch (modifiers) {
    case Modifiers::Any:
        return true;
    case Modifiers::Plain:
        return !(heldModifiers & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier));
    case Modifiers::Unmodified:
        return heldModifiers == Qt::NoModifier;
    case Modifiers::Control:
        return heldModifiers.testFlag(Qt::ControlModifier);
    case Modifiers::Primary:
        return bool(heldModifiers & (Qt::ControlModifier | Qt::MetaModifier));
    }
    return false;
}

ShortcutRegistry::Action ShortcutRegistry::action(Scope scope, int key, int modifiers, bool textInput) const
{
    const auto heldModifiers = Qt::KeyboardModifiers::fromInt(modifiers);
    for (const auto& shortcut : shortcuts) {
        if (shortcut.scope != scope)
            continue;
        for (const auto& binding : shortcut.bindings()) {
            if (binding.key == key && (!textInput || binding.inTextInput) && binding.matches(heldModifiers))
                return shortcut.action;
        }
    }
    return NoAction;
}

QVariantList ShortcutRegistry::groups() const
{
    QVariantList groups;
    for (const auto& [group, title] : groupNames) {
        QVariantList rows;
        for (const auto& shortcut : shortcuts) {
            if (shortcut.group != group)
                continue;
            QStringList labels;
            for (const auto& binding : shortcut.bindings())
                labels.append(keyLabel(binding));
            labels.removeDuplicates();
            QString keys = labels.join(QStringLiteral(" / "));
            if (shortcut.scope == PlaybackHold)
                keys = QCoreApplication::translate("Shortcuts", "Hold %1").arg(keys);
            rows.append(QVariantMap {
                { QStringLiteral("label"), QCoreApplication::translate("Shortcuts", shortcut.label) },
                { QStringLiteral("keys"), keys },
            });
        }
        groups.append(QVariantMap {
            { QStringLiteral("title"), QCoreApplication::translate("Shortcuts", title) },
            { QStringLiteral("rows"), rows },
        });
    }
    return groups;
}

} // namespace Spool
