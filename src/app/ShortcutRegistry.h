#pragma once

#include <QObject>
#include <QVariantList>

#include <array>
#include <cstddef>
#include <span>

namespace Spool {

class ShortcutRegistry final : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    enum Scope { Navigation, Shell, InSettings, Playback, PlaybackHold, PlaybackSpeed };
    Q_ENUM(Scope)

    enum Action {
        NoAction,
        ShowHelp,
        Navigate,
        Activate,
        GoBack,
        Search,
        OpenSearch,
        SearchSettings,
        OpenSettings,
        OpenFiles,
        ZoomIn,
        ZoomOut,
        ResetZoom,
        Diagnostics,
        MediaInfo,
        ContextMenu,
        MoveLeft,
        MoveRight,
        TogglePlayback,
        Play,
        Pause,
        SeekBackward,
        SeekForward,
        ShowControls,
        Fullscreen,
        PlaybackStats,
        Stop,
        ColorActions,
        AudioMenu,
        SubtitleMenu,
        CycleSubtitles,
        SkipSegment,
        DecreaseSpeed,
        IncreaseSpeed,
        ResetSpeed,
        PreviousItem,
        NextItem,
    };
    Q_ENUM(Action)

    enum class Group { Navigation, Playback, Tracks, Queue };
    enum class Modifiers { Any, Plain, Unmodified, Control, Primary };

    struct Binding {
        Qt::Key key;
        Modifiers modifiers = Modifiers::Any;
        bool inTextInput = false;

        bool matches(Qt::KeyboardModifiers heldModifiers) const;
    };

    struct Definition {
        static constexpr std::size_t maxBindings = 4;

        Group group;
        Scope scope;
        Action action;
        const char *label;
        std::array<Binding, maxBindings> bindingStorage {};
        std::size_t bindingCount = 0;

        constexpr std::span<const Binding> bindings() const noexcept
        {
            return { bindingStorage.data(), bindingCount };
        }
    };

    static std::span<const Definition> definitions();

    Q_INVOKABLE Action action(Scope scope, int key, int modifiers = 0, bool textInput = false) const;
    Q_INVOKABLE bool acceptMediaKey(int key) const;
    Q_INVOKABLE QVariantList groups() const;
};

} // namespace Spool
