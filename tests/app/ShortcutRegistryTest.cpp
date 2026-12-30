#include "app/ShortcutRegistry.h"
#include "common/MediaKeys.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QStringList>
#include <QVariantMap>

#include <cstdlib>
#include <set>
#include <tuple>

namespace {

using Registry = Spool::ShortcutRegistry;
using SpoolTests::require;

} // namespace

SPOOL_TEST_MAIN("shortcut-registry")
{
    QCoreApplication app(argc, argv);
    Registry registry;
    std::set<std::tuple<Registry::Scope, Qt::Key, int>> combinations;
    std::set<Registry::Action> actions;
    for (const auto& definition : registry.definitions()) {
        require(definition.action != Registry::NoAction && actions.insert(definition.action).second,
            "shortcut actions are unique");
        require(!definition.bindings().empty(), "every shortcut has a binding");
        for (const auto& binding : definition.bindings()) {
            // Shift, Ctrl, Alt and Meta are the modifier bits used by the registry.
            for (int mask = 0; mask < 16; ++mask) {
                const auto modifiers = Qt::KeyboardModifiers::fromInt(mask * Qt::ShiftModifier);
                if (!binding.matches(modifiers))
                    continue;
                require(combinations.emplace(definition.scope, binding.key, modifiers.toInt()).second,
                    "no overlapping bindings within an input scope");
                require(registry.action(definition.scope, binding.key, modifiers.toInt()) == definition.action,
                    "every binding resolves to its action");
            }
        }
    }

    require(registry.action(Registry::Shell, Qt::Key_F1) == Registry::ShowHelp, "F1 opens help");
    require(registry.action(Registry::Shell, Qt::Key_Question, Qt::ShiftModifier) == Registry::ShowHelp,
        "the question-mark shortcut accepts a shifted key");
    require(registry.action(Registry::Shell, Qt::Key_F1, Qt::NoModifier, true) == Registry::ShowHelp,
        "F1 is available while editing text");
    require(registry.action(Registry::Shell, Qt::Key_Question, Qt::NoModifier, true) == Registry::NoAction,
        "a question mark is text while editing");
    require(registry.action(Registry::Shell, Qt::Key_F1, Qt::ControlModifier) == Registry::NoAction,
        "Ctrl+F1 is available to the existing input target");
    require(registry.action(Registry::Shell, Qt::Key_F, Qt::ControlModifier) == Registry::Search
            && registry.action(Registry::Shell, Qt::Key_F, Qt::MetaModifier) == Registry::Search,
        "primary modifier plus F opens search");
    require(registry.action(Registry::InSettings, Qt::Key_F, Qt::ControlModifier) == Registry::SearchSettings,
        "Ctrl+F finds settings when the settings page handles input");
    require(registry.action(Registry::Navigation, Qt::Key_Escape) == Registry::GoBack
            && registry.action(Registry::Navigation, Qt::Key_Back) == Registry::GoBack,
        "Escape and remote Back dismiss");
    require(registry.action(Registry::Navigation, Qt::Key_Space) == Registry::Activate, "Space activates");
    require(registry.action(Registry::Playback, Qt::Key_F) == Registry::Fullscreen, "F toggles full screen");
    require(registry.action(Registry::Playback, Qt::Key_MediaTogglePlayPause) == Registry::TogglePlayback,
        "remote play/pause toggles playback");
    const auto play = registry.action(Registry::Playback, Qt::Key_MediaPlay);
    const auto pause = registry.action(Registry::Playback, Qt::Key_MediaPause);
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    require(play == Registry::TogglePlayback, "XKB maps Play/Pause to MediaPlay");
#else
    require(play == Registry::Play, "dedicated play key");
#endif
    require(pause == Registry::Pause && registry.action(Registry::Playback, Qt::Key_Play) == Registry::Play
            && registry.action(Registry::Playback, Qt::Key_Pause) == pause,
        "dedicated play and pause keys are distinct from the toggle");
    require(registry.action(Registry::Playback, Qt::Key_MediaStop) == Registry::Stop
            && registry.action(Registry::Playback, Qt::Key_AudioRewind) == Registry::SeekBackward
            && registry.action(Registry::Playback, Qt::Key_AudioForward) == Registry::SeekForward,
        "transport keys stop and seek");
    require(registry.action(Registry::Playback, Qt::Key_A) == Registry::AudioMenu
            && registry.action(Registry::Playback, Qt::Key_S) == Registry::SubtitleMenu,
        "A and S open the audio and subtitle track menus");
    require(registry.action(Registry::PlaybackHold, Qt::Key_Down) == Registry::CycleSubtitles,
        "holding Down cycles subtitles");
    require(registry.action(Registry::Playback, Qt::Key_MediaPrevious) == Registry::PreviousItem
            && registry.action(Registry::Playback, Qt::Key_MediaNext) == Registry::NextItem
            && registry.action(Registry::Playback, Qt::Key_T) == Registry::SkipSegment,
        "queue transport and segment skip are registered");
    require(registry.action(Registry::PlaybackSpeed, Qt::Key_BracketLeft) == Registry::DecreaseSpeed
            && registry.action(Registry::PlaybackSpeed, Qt::Key_BracketRight) == Registry::IncreaseSpeed
            && registry.action(Registry::PlaybackSpeed, Qt::Key_Backspace) == Registry::ResetSpeed
            && registry.action(Registry::Navigation, Qt::Key_Backspace) == Registry::GoBack,
        "speed bindings and contextual Backspace resolve to their respective actions");
    require(registry.action(Registry::PlaybackSpeed, Qt::Key_BracketLeft, Qt::ShiftModifier) == Registry::NoAction
            && registry.action(Registry::PlaybackSpeed, Qt::Key_Backspace, Qt::ControlModifier) == Registry::NoAction,
        "modified key presses are not playback speed shortcuts");

    for (const bool system : { true, false }) {
        Spool::MediaKeys keys;
        require(keys.accept(Qt::Key_MediaPlay, system, 1000)
                && !keys.accept(Qt::Key_MediaTogglePlayPause, !system, 1050)
                && keys.accept(Qt::Key_AudioForward, system, 1100) && !keys.accept(Qt::Key_AudioForward, !system, 1150)
                && keys.accept(Qt::Key_AudioForward, system, 1200) && keys.accept(Qt::Key_AudioForward, system, 1250)
                && keys.accept(Qt::Key_AudioForward, !system, 2000),
            "only the second route for the same press is ignored");
    }
    const auto groups = registry.groups();
    const QStringList titles { QStringLiteral("Global / Navigation"), QStringLiteral("Playback"),
        QStringLiteral("Audio / Subtitles"), QStringLiteral("Queue / Chapters") };
    require(groups.size() == titles.size(), "all help groups are exposed");
    size_t rowCount = 0;
    for (qsizetype index = 0; index < groups.size(); ++index) {
        const auto group = groups.at(index).toMap();
        require(group.value(QStringLiteral("title")).toString() == titles.at(index), "group title and order");
        const auto rows = group.value(QStringLiteral("rows")).toList();
        require(!rows.isEmpty(), "every group has rows");
        for (const auto& row : rows) {
            const auto data = row.toMap();
            require(!data.value(QStringLiteral("label")).toString().isEmpty(), "every row has a title");
            require(!data.value(QStringLiteral("keys")).toString().isEmpty(), "every row has key labels");
            ++rowCount;
        }
    }
    require(rowCount == actions.size(), "every routed shortcut has a help row");
    return EXIT_SUCCESS;
}
