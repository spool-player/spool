import QtQuick
import QtTest
import "../../qml/pages" as Pages

TestCase {
    id: testCase
    name: "PlayerOverlayInput"

    property var seekDeltas: []
    property var previewDeltas: []
    property int previewCommits: 0
    property int previewCancels: 0
    property double fakeNow: 1000
    property int subtitleCycles: 0
    property int controlsShown: 0
    property int fullscreenToggles: 0
    property int playbackToggles: 0
    property var speedSteps: []

    QtObject {
        id: playerStub
        property string activeSegmentType: ""
        property double durationSeconds: 2400
        property real playbackSpeed: 1
        property bool paused: false
        property int stops: 0
        function setPaused(value) {
            paused = value
        }
        function stopWithReason(reason, requested) {
            ++stops
        }
        function cycleSubtitles() {
            ++testCase.subtitleCycles
        }
        function stepPlaybackSpeed(direction) {
            testCase.speedSteps.push(direction)
            playbackSpeed = direction === 0 ? 1 : playbackSpeed + direction * 0.25
            return playbackSpeed
        }
    }

    QtObject {
        id: overlayStub
        property bool hasPlayer: true
        property bool canSeek: true
        property bool controlsVisible: true
        property bool segmentPromptVisible: false
        property bool playbackSpeedShortcutsEnabled: true
        property bool playbackSpeedLocked: false
        property string focusZone: "timeline"
        property int actionIndex: 1
        property var actions: ["back", "pause", "forward"]
        property var player: playerStub

        function canPreviewSeek() {
            return true
        }
        function seekRelative(delta) {
            testCase.seekDeltas.push(delta)
        }
        function seekBy(delta) {
            testCase.seekDeltas.push(delta)
        }
        function seekPreviewBy(delta) {
            testCase.previewDeltas.push(delta)
        }
        function commitSeekPreview() {
            ++testCase.previewCommits
        }
        function cancelSeekPreview() {
            ++testCase.previewCancels
        }
        function showControls(zone) {
            focusZone = zone;
            ++testCase.controlsShown
        }
        function toggleFullScreen() {
            ++testCase.fullscreenToggles
        }
        function togglePlayback() {
            ++testCase.playbackToggles
        }
        function maybeRestartAutohide() {
        }
        function formatPlaybackSpeed(speed) {
            return speed.toFixed(2) + "×"
        }
    }

    Pages.PlayerOverlayInput {
        id: input
        overlay: overlayStub
    }

    function advance(milliseconds) {
        const end = fakeNow + milliseconds
        while (fakeNow < end) {
            fakeNow = Math.min(end, fakeNow + 16)
            input.seekHold.tick()
        }
    }

    function previewTotal() {
        let total = 0
        for (let index = 0; index < previewDeltas.length; ++index)
            total += previewDeltas[index]
        return total
    }

    function init() {
        seekDeltas = []
        previewDeltas = []
        previewCommits = 0
        previewCancels = 0
        fakeNow = 1000
        input.seekHold.tickInterval = 3600000
        input.seekHold.nowProvider = function () {
            return testCase.fakeNow
        }
        subtitleCycles = 0
        controlsShown = 0
        fullscreenToggles = 0
        playbackToggles = 0
        speedSteps = []
        playerStub.playbackSpeed = 1
        input.reset()
        overlayStub.controlsVisible = true
        overlayStub.focusZone = "timeline"
        overlayStub.actionIndex = 1
        overlayStub.playbackSpeedShortcutsEnabled = true
        overlayStub.playbackSpeedLocked = false
    }

    function test_shortSeekPreviewsTenSecondsAndCommitsOnRelease() {
        verify(input.pressed(Qt.Key_Left, false))
        compare(previewDeltas, [-10])
        verify(input.previewing)
        verify(input.released(Qt.Key_Left, false))
        compare(previewCommits, 1)
        verify(!input.previewing)
    }

    function test_actionRowNavigatesWithoutSeeking() {
        overlayStub.focusZone = "actions"
        verify(input.pressed(Qt.Key_Right, false))
        compare(seekDeltas, [])
        verify(input.released(Qt.Key_Right, false))
        compare(overlayStub.actionIndex, 2)
    }

    function test_leftFromFirstActionFocusesBackButton() {
        overlayStub.focusZone = "actions"
        overlayStub.actionIndex = 0
        verify(input.pressed(Qt.Key_Left, false))
        verify(input.released(Qt.Key_Left, false))
        compare(overlayStub.focusZone, "back")
        compare(overlayStub.actionIndex, 0)
    }

    function test_heldSeekRampsWithoutTouchingThePlayer() {
        verify(input.pressed(Qt.Key_Right, false))
        compare(previewDeltas, [10])

        // The nudge stands alone for a moment before the ramp picks it up.
        advance(200)
        compare(previewDeltas.length, 1)

        verify(input.pressed(Qt.Key_Right, true))
        advance(500)
        const cruised = previewTotal()
        verify(cruised > 10)
        verify(cruised < 45)

        advance(2500)
        const early = previewTotal() - cruised
        // The first seconds of the ramp stay steerable rather than bolting.
        verify(early > 100)
        verify(early < 600)

        advance(2500)
        const settled = previewTotal()
        advance(1000)
        // Past five seconds the rate is the running time's, near enough a third
        // of the file every second.
        verify(previewTotal() - settled > 700)
        compare(seekDeltas, [])
        compare(previewCommits, 0)

        verify(input.released(Qt.Key_Right, false))
        compare(previewCommits, 1)
    }

    function test_syntheticReleaseKeepsTheHoldAlive() {
        verify(input.pressed(Qt.Key_Right, false))
        verify(input.pressed(Qt.Key_Right, true))
        verify(input.released(Qt.Key_Right, true))
        compare(previewCommits, 0)
        verify(input.previewing)

        advance(1000)
        verify(previewTotal() > 10)
        verify(input.released(Qt.Key_Right, false))
        compare(previewCommits, 1)
    }

    function test_reversingDirectionKeepsThePreviewGoing() {
        verify(input.pressed(Qt.Key_Right, false))
        verify(input.pressed(Qt.Key_Right, true))
        advance(1000)
        verify(input.pressed(Qt.Key_Left, false))
        compare(previewCommits, 0)
        compare(previewDeltas[previewDeltas.length - 1], -10)
        verify(input.released(Qt.Key_Left, false))
        compare(previewCommits, 1)
    }

    function test_downRepeatCyclesAtBoundedRate() {
        for (let repeat = 0; repeat < 4; ++repeat)
            verify(input.pressed(Qt.Key_Down, true))
        compare(subtitleCycles, 2)
        compare(controlsShown, 2)
        verify(input.released(Qt.Key_Down, false))
        compare(input.downRepeats, 0)
    }

    function test_repeatedUpRaisesHiddenControls() {
        overlayStub.controlsVisible = false
        verify(!input.pressed(Qt.Key_Up, false))
        compare(controlsShown, 0)
        verify(input.pressed(Qt.Key_Up, true))
        compare(controlsShown, 1)
        compare(overlayStub.focusZone, "timeline")
    }

    function test_heldDownStillCyclesSubtitlesWhileControlsAreHidden() {
        overlayStub.controlsVisible = false
        verify(input.pressed(Qt.Key_Down, true))
        compare(subtitleCycles, 1)
    }

    function test_reservedKeyPressCannotReachMpv() {
        verify(input.pressed(Qt.Key_F, false))
        compare(fullscreenToggles, 0)
        verify(input.released(Qt.Key_F, false))
        compare(fullscreenToggles, 1)
    }

    function test_transportKeysWhileActionsHaveFocus() {
        overlayStub.focusZone = "actions"
        function press(key) {
            verify(input.pressed(key, false))
            verify(input.released(key, true))
            verify(input.released(key, false))
        }
        press(Qt.Key_MediaPause)
        press(Qt.Key_MediaPause)
        compare(playerStub.paused, true)
        press(Qt.Key_Play)
        press(Qt.Key_Play)
        compare(playerStub.paused, false)
        compare(playbackToggles, 0)
        press(Qt.Key_MediaPlay)
        press(Qt.Key_MediaPlay)
        compare(playbackToggles, Qt.platform.os === "linux" ? 2 : 0)
        press(Qt.Key_AudioRewind)
        press(Qt.Key_AudioForward)
        compare(seekDeltas, [-10, 10])
        press(Qt.Key_MediaStop)
        compare(playerStub.stops, 1)
    }

    function test_heldKeyPairsWithSystemAtPress() {
        const key = Qt.Key_MediaTogglePlayPause
        verify(input.pressed(key, false))
        verify(!SurfaceFixture.systemMediaKey(key))
        verify(input.pressed(key, true))
        compare(playbackToggles, 0)
        verify(input.released(key, false))
        compare(playbackToggles, 1)
        verify(SurfaceFixture.systemMediaKey(key))
        verify(input.pressed(key, false))
        verify(input.released(key, false))
        compare(playbackToggles, 1)
    }

    function test_siriRemotePlayPauseTogglesOnceOnRelease() {
        overlayStub.controlsVisible = false
        verify(input.pressed(Qt.Key_MediaTogglePlayPause, false))
        compare(playbackToggles, 0)
        verify(input.released(Qt.Key_MediaTogglePlayPause, true))
        compare(playbackToggles, 0)
        verify(input.released(Qt.Key_MediaTogglePlayPause, false))
        compare(playbackToggles, 1)
        compare(controlsShown, 1)
        compare(overlayStub.focusZone, "actions")
    }

    function test_speedShortcutsStepAndResetWithoutShowingControls() {
        overlayStub.controlsVisible = false
        verify(input.routeKey(Qt.Key_BracketLeft, "press", false))
        compare(input.speedFeedback, "Playback speed 0.75×")
        verify(!input.routeKey(Qt.Key_BracketLeft, "release", true))
        verify(input.routeKey(Qt.Key_BracketLeft, "press", true))
        verify(!input.routeKey(Qt.Key_BracketLeft, "release", false))
        compare(speedSteps, [-1])

        verify(input.routeKey(Qt.Key_BracketRight, "press", false))
        verify(!input.routeKey(Qt.Key_BracketRight, "release", false))
        verify(input.routeKey(Qt.Key_BracketRight, "press", false))
        verify(!input.routeKey(Qt.Key_BracketRight, "release", false))
        compare(input.speedFeedback, "Playback speed 1.25×")
        verify(input.routeKey(Qt.Key_Backspace, "press", false))
        verify(!input.routeKey(Qt.Key_Backspace, "release", false))
        compare(speedSteps, [-1, 1, 1, 0])
        compare(input.speedFeedback, "Playback speed 1.00×")
        compare(controlsShown, 0)
        input.reset(false)
        compare(input.speedFeedback, "Playback speed 1.00×")
        input.reset()
        compare(input.speedFeedback, "")
    }

    function test_speedShortcutsLeaveModifiedKeysAndOpenMenusAlone() {
        verify(!input.routeKey(Qt.Key_BracketLeft, "press", false, Qt.ControlModifier))
        verify(!input.routeKey(Qt.Key_BracketLeft, "release", false))
        overlayStub.playbackSpeedShortcutsEnabled = false
        verify(!input.routeKey(Qt.Key_Backspace, "press", false))
        verify(!input.routeKey(Qt.Key_BracketRight, "press", false))
        compare(speedSteps, [])
        compare(input.speedFeedback, "")
    }

    function test_speedShortcutsRespectSyncPlay() {
        overlayStub.playbackSpeedLocked = true
        verify(input.routeKey(Qt.Key_BracketRight, "press", false))
        verify(input.routeKey(Qt.Key_Backspace, "press", false))
        compare(speedSteps, [])
        compare(input.speedFeedback, "Watch together controls playback speed")
    }

    function test_unusedKeyFallsThroughWithoutRevealingControls() {
        overlayStub.controlsVisible = false
        verify(!input.pressed(Qt.Key_J, false))
        verify(!input.released(Qt.Key_J, false))
        compare(controlsShown, 0)
    }

    function test_fTogglesFullscreen() {
        verify(input.released(Qt.Key_F, false))
        compare(fullscreenToggles, 1)
    }

    function test_modifierDoesNotRevealControls() {
        overlayStub.controlsVisible = false
        verify(!input.released(Qt.Key_Meta, false))
        compare(controlsShown, 0)
    }

    function test_verticalNavigationRevealsControls() {
        overlayStub.controlsVisible = false
        verify(input.released(Qt.Key_Up, false))
        compare(controlsShown, 1)
    }
}
