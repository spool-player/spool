import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/shell" as Shell

TestCase {
    id: root

    name: "PlayerSkipSegment"
    when: windowShown
    visible: true
    width: 500
    height: 200

    QtObject {
        id: playerStub
        property string activeSegmentType: ""
        property real durationSeconds: 120
    }

    QtObject {
        id: overlayStub

        readonly property var player: playerStub
        readonly property bool hasPlayer: true
        readonly property bool directionRelease: true
        readonly property bool skipPromptVisible: player.activeSegmentType !== "" && !scrubbing
        readonly property bool sourcePromptVisible: String(appStub.bufferingPrompt.itemId || "") !== "" &&
                                                    !skipPromptVisible && !scrubbing
        readonly property bool segmentPromptVisible: skipPromptVisible || sourcePromptVisible
        readonly property string sourcePromptMessage: String(appStub.bufferingPrompt.message || "")
        property bool scrubbing: false
        property int switches: 0
        property int sourceDismissals: 0
        property bool controlsVisible: false
        property string focusZone: "timeline"
        property int skips: 0
        property int dismissals: 0

        function dp(value) {
            return value
        }
        function canPreviewSeek() {
            return true
        }
        function isControlsActive() {
            return controlsVisible
        }
        function showControls(zone) {
            controlsVisible = true
            focusZone = zone
        }
        function routeKey(key, phase, repeat) {
            return input.routeKey(key, phase, repeat)
        }
        function activate() {
            input.activateSegment()
        }
        function acceptPrompt() {
            if (skipPromptVisible)
                return skipActiveSegment()
            if (!sourcePromptVisible)
                return false
            ++switches
            appStub.bufferingPrompt = {}
            return true
        }
        function skipActiveSegment() {
            if (!skipPromptVisible)
                return false
            ++skips
            player.activeSegmentType = ""
            return true
        }
        function dismissActiveSegment() {
            if (sourcePromptVisible) {
                ++sourceDismissals
                appStub.bufferingPrompt = {}
                return true
            }
            if (!skipPromptVisible)
                return false
            ++dismissals
            player.activeSegmentType = ""
            return true
        }
    }

    QtObject {
        id: appStub
        property var bufferingPrompt: ({})
    }

    Pages.PlayerOverlayInput {
        id: input
        overlay: overlayStub
    }

    Pages.PlayerSkipSegmentCard {
        id: pill
        overlay: overlayStub
    }

    Shell.KeyRouter {
        id: router
        activeTarget: overlayStub
    }

    function init() {
        failOnWarning(/.*/)
        appStub.bufferingPrompt = {}
        overlayStub.switches = 0
        overlayStub.sourceDismissals = 0
        overlayStub.controlsVisible = false
        overlayStub.focusZone = "timeline"
        overlayStub.skips = 0
        overlayStub.dismissals = 0
        overlayStub.scrubbing = false
        playerStub.activeSegmentType = ""
        router.forceActiveFocus()
    }

    function test_hiddenUnlessSegmentIsAvailable() {
        verify(!pill.visible)
        keyClick(Qt.Key_Return)
        keyClick(Qt.Key_T)
        compare(overlayStub.skips, 0)
        playerStub.activeSegmentType = "Outro"
        verify(pill.visible)
        compare(pill.label, "Skip credits")
        verify(!overlayStub.controlsVisible)
        overlayStub.scrubbing = true
        verify(!pill.visible)
    }

    function test_upFocusesPillAndEnterSkipsOnce() {
        playerStub.activeSegmentType = "Intro"
        keyClick(Qt.Key_Up)
        compare(overlayStub.focusZone, "skip")
        verify(findChild(pill, "skipSegmentButton").selected)
        keyClick(Qt.Key_Return)
        compare(overlayStub.skips, 1)
        verify(!pill.visible)
        keyClick(Qt.Key_Return)
        compare(overlayStub.skips, 1)
    }

    function test_rightFocusesDismiss() {
        overlayStub.controlsVisible = true
        playerStub.activeSegmentType = "Recap"
        keyClick(Qt.Key_Up)
        keyClick(Qt.Key_Right)
        compare(overlayStub.focusZone, "skipDismiss")
        verify(findChild(pill, "dismissSegmentButton").selected)
        keyClick(Qt.Key_Enter)
        compare(overlayStub.dismissals, 1)
        compare(overlayStub.skips, 0)
        verify(!pill.visible)
    }

    function tap(item) {
        const touch = touchEvent(item)
        touch.press(0, item, item.width / 2, item.height / 2).commit()
        touch.release(0, item, item.width / 2, item.height / 2).commit()
    }

    function test_touchSkipAndDismissWithControlsHidden() {
        playerStub.activeSegmentType = "Commercial"
        const skip = findChild(pill, "skipSegmentButton")
        tap(skip)
        compare(overlayStub.skips, 1)
        verify(!pill.visible)
        playerStub.activeSegmentType = "Preview"
        const dismiss = findChild(pill, "dismissSegmentButton")
        tap(dismiss)
        compare(overlayStub.dismissals, 1)
        verify(!pill.visible)
    }

    function offerSource() {
        appStub.bufferingPrompt = {
            "itemId": "b:1",
            "name": "Den",
            "quality": "1080p",
            "message": "Buffering a lot. Switch to Den (1080p)?"
        }
    }

    function test_sourceOfferSharesTheCardWithoutTakingFocus() {
        offerSource()
        verify(pill.visible)
        compare(pill.label, "Switch")
        compare(findChild(pill, "sourcePromptText").text, "Buffering a lot. Switch to Den (1080p)?")
        verify(!overlayStub.controlsVisible)
        compare(overlayStub.focusZone, "timeline")
        verify(!findChild(pill, "skipSegmentButton").selected)
        // A skip prompt takes the card back while it lasts.
        playerStub.activeSegmentType = "Intro"
        compare(pill.label, "Skip intro")
        keyClick(Qt.Key_Up)
        keyClick(Qt.Key_Return)
        compare(overlayStub.skips, 1)
        compare(overlayStub.switches, 0)
        verify(pill.visible)
        compare(pill.label, "Switch")
    }

    function test_remoteSwitchesOrDismissesSourceOffer() {
        offerSource()
        keyClick(Qt.Key_Up)
        compare(overlayStub.focusZone, "skip")
        verify(findChild(pill, "skipSegmentButton").selected)
        keyClick(Qt.Key_Return)
        compare(overlayStub.switches, 1)
        verify(!pill.visible)

        overlayStub.controlsVisible = false
        overlayStub.focusZone = "timeline"
        offerSource()
        keyClick(Qt.Key_Up)
        keyClick(Qt.Key_Right)
        compare(overlayStub.focusZone, "skipDismiss")
        keyClick(Qt.Key_Return)
        compare(overlayStub.sourceDismissals, 1)
        compare(overlayStub.switches, 1)
        verify(!pill.visible)
    }

    function test_touchSwitchesSourceOffer() {
        offerSource()
        tap(findChild(pill, "skipSegmentButton"))
        compare(overlayStub.switches, 1)
        verify(!pill.visible)
    }
}
