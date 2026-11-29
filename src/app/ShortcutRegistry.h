#pragma once

#include <QObject>
#include <QVariantList>

#include <initializer_list>
#include <span>

namespace Spool {

class ShortcutRegistry final : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    enum Scope { Navigation, Shell, InSettings, Playback, PlaybackHold };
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
        PreviousItem,
        NextItem,
    };
    Q_ENUM(Action)

    enum class Group { Navigation, Playback, Tracks, Queue };
    enum class Modifiers { Any, Plain, Control, Primary };

    struct Binding {
        Qt::Key key;
        Modifiers modifiers = Modifiers::Any;
        bool inTextInput = false;

        bool matches(Qt::KeyboardModifiers heldModifiers) const;
    };

    struct Definition {
        Group group;
        Scope scope;
        Action action;
        const char *label;
        std::initializer_list<Binding> bindings;
    };

    static std::span<const Definition> definitions();

    Q_INVOKABLE Action action(Scope scope, int key, int modifiers = 0, bool textInput = false) const;
    Q_INVOKABLE QVariantList groups() const;
};

} // namespace Spool
