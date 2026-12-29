import QtQuick
import QtTest
import "../../qml/pages" as Pages

TestCase {
    id: testCase

    name: "PlayerSeekBarHover"
    when: windowShown
    visible: true
    width: 800
    height: 300

    QtObject {
        id: playerDouble

        property real durationSeconds: 120
        property bool bufferingShown: false
        property real effectivePlaybackSpeed: 1
        property bool trickplayAvailable: true
        property string activeSegmentType: ""
        property real activeSegmentEndSeconds: 0
        property var chapters: []

        function trickplayForSeconds(seconds) {
            return {
                available: true,
                width: 160,
                height: 90,
                sheetWidth: 160,
                sheetHeight: 90,
                offsetX: 0,
                offsetY: 0,
                url: "data:image/svg+xml," + encodeURIComponent(
                         '<svg xmlns="http://www.w3.org/2000/svg" width="160" height="90"><path fill="green" d="M0 0h160v90H0z"/></svg>')
            }
        }
    }

    QtObject {
        id: overlayDouble

        property var player: playerDouble
        property bool hasPlayer: true
        property real chosenSpeed: 1
        property bool audioOnly: false
        property real uiScale: 1
        property bool controlsVisible: true
        property string focusZone: "timeline"
        property bool scrubbing: false
        property bool remoteScrubbing: false
        property bool previewing: false
        property string controlsReason: "local"
        property real scrubSeconds: 0
        property bool timelineHovering: false
        property real timelineHoverSeconds: 0
        property real committedSeconds: -1

        function dp(value) {
            return value
        }
        function formatClock(seconds) {
            return String(seconds)
        }
        function positionSeconds() {
            return 30
        }
        function isControlsActive() {
            return controlsVisible
        }
        function clampSeconds(seconds) {
            return Math.max(0, Math.min(player.durationSeconds, seconds))
        }
        function showControls(zone) {
            controlsVisible = true
            focusZone = zone
            controlsReason = "local"
            remoteScrubbing = false
        }
        function commitScrub() {
            committedSeconds = scrubSeconds
            scrubbing = false
            return true
        }
    }

    Pages.PlayerSeekBar {
        id: seekBar
        hoverPreview: preview

        anchors.centerIn: parent
        width: 600
        height: 100
        overlay: overlayDouble
    }

    Pages.PlayerTrickplayPreview {
        id: preview
        timeline: seekBar
        width: 800
        overlay: overlayDouble
    }

    function init() {
        seekBar.height = 100
        mouseMove(testCase, 0, 0)
        overlayDouble.controlsReason = "local"
        overlayDouble.remoteScrubbing = false
        overlayDouble.timelineHovering = false
        overlayDouble.timelineHoverSeconds = 0
        overlayDouble.committedSeconds = -1
        overlayDouble.scrubbing = false
        playerDouble.chapters = []
        playerDouble.trickplayAvailable = true
    }

    function test_endTimeUsesShortSystemClock() {
        verify(/^Ends at [0-9]{2}:[0-9]{2}$/.test(seekBar.endsAtText()))
    }

    function test_timeBubbleAtTrackEnds() {
        seekBar.height = 76
        playerDouble.trickplayAvailable = false
        const pill = findChild(preview, "trickplayCaptionPill")
        const track = findChild(seekBar, "seekTrack")
        verify(track)
        for (const x of [0, seekBar.width - 1]) {
            mouseMove(seekBar, x, 5)
            tryVerify(() => pill.visible)
            const corner = pill.mapToItem(testCase, 0, pill.height)
            verify(corner.x >= 0 && corner.x + pill.width <= testCase.width)
            verify(corner.y >= pill.height && corner.y <= testCase.height)
            const gap = track.mapToItem(testCase, 0, 0).y - corner.y
            verify(gap > 0 && gap <= seekBar.dp(7))
            compare(findChild(seekBar, "seekPositionLabel").opacity, x === 0 ? 0.3 : 1)
            compare(findChild(seekBar, "seekDurationLabel").opacity, x === 0 ? 1 : 0.3)
        }
    }

    function test_hoverAboveAndBelowTrackPreviewsPosition() {
        mouseMove(seekBar, 150, 5)
        verify(overlayDouble.timelineHovering)
        // Hover previews a position without committing a seek.
        compare(overlayDouble.committedSeconds, -1)
        compare(Math.round(overlayDouble.timelineHoverSeconds), 30)

        mouseMove(seekBar, 450, 95)
        verify(overlayDouble.timelineHovering)
        compare(Math.round(overlayDouble.timelineHoverSeconds), 90)
        verify(!overlayDouble.scrubbing)
    }

    function test_hoverCannotMoveKeyboardScrub() {
        overlayDouble.scrubbing = true
        overlayDouble.scrubSeconds = 70
        mouseMove(seekBar, 150, 5)
        mouseMove(seekBar, 450, 95)
        compare(overlayDouble.scrubSeconds, 70)
        compare(preview.previewSeconds, 70)
        compare(overlayDouble.committedSeconds, -1)
    }

    function test_remotePreviewIgnoresParkedPointerAfterTeardown() {
        mouseMove(seekBar, 150, 5)
        overlayDouble.controlsReason = "remote"
        overlayDouble.remoteScrubbing = true
        overlayDouble.scrubSeconds = 80
        tryCompare(preview, "visible", true)
        compare(preview.previewSeconds, 80)

        overlayDouble.remoteScrubbing = false
        verify(!preview.visible, "remote teardown must not reveal the parked pointer's thumbnail")
        compare(overlayDouble.committedSeconds, -1)
    }

    function test_pressTakesOverRemotePreviewAndReleaseSeeks() {
        overlayDouble.controlsReason = "remote"
        overlayDouble.remoteScrubbing = true
        overlayDouble.scrubSeconds = 80
        mousePress(seekBar, 150, 50)
        verify(overlayDouble.scrubbing)
        mouseMove(seekBar, 450, 50)
        compare(Math.round(preview.previewSeconds), 90)
        mouseRelease(seekBar, 450, 50)
        compare(Math.round(overlayDouble.committedSeconds), 90)
        verify(!overlayDouble.scrubbing)
    }

    function test_hoverLeavesPlaybackTimeAndChapterAlone() {
        playerDouble.chapters = [
                    {
                        title: "Opening",
                        start: 0
                    },
                    {
                        title: "Act II",
                        start: 60
                    }
                ]
        const title = findChild(seekBar, "seekChapterTitle")
        const timestamp = findChild(seekBar, "seekPositionLabel")
        const previewLabel = findChild(preview, "trickplayPositionLabel")
        verify(title)
        verify(timestamp)
        verify(previewLabel)
        compare(title.text, "Opening")

        mouseMove(seekBar, 300, 5)
        compare(timestamp.text, "30")
        compare(title.text, "Opening")
        verify(title.visible)
        compare(previewLabel.text, "60")
        compare(overlayDouble.committedSeconds, -1)

        mouseMove(seekBar, 299, 5)
        compare(title.text, "Opening")
        mouseMove(testCase, 0, 0)
        compare(timestamp.text, "30")
        compare(title.text, "Opening")
    }

    function test_scrubTitleWinsOverHoverAndRemoteIgnoresPointer() {
        playerDouble.chapters = [
                    {
                        title: "Opening",
                        start: 0
                    },
                    {
                        title: "Act II",
                        start: 60
                    }
                ]
        mouseMove(seekBar, 150, 5)
        overlayDouble.scrubbing = true
        overlayDouble.scrubSeconds = 90
        compare(findChild(seekBar, "seekChapterTitle").text, "Act II")
        compare(findChild(preview, "trickplayPositionLabel").text, "90")

        overlayDouble.scrubbing = false
        overlayDouble.controlsReason = "remote"
        overlayDouble.remoteScrubbing = true
        compare(findChild(seekBar, "seekChapterTitle").text, "Act II")
        overlayDouble.remoteScrubbing = false
        compare(findChild(seekBar, "seekChapterTitle").text, "Opening")
    }

    function test_titlesWithoutThumbnailsAndNoChapterBeforeFirstStart() {
        playerDouble.trickplayAvailable = false
        playerDouble.chapters = [
                    {
                        title: "Act II",
                        start: 60
                    }
                ]
        const title = findChild(seekBar, "seekChapterTitle")
        verify(!title.visible)
        mouseMove(seekBar, 450, 5)
        verify(!title.visible)
        const bubble = findChild(preview, "trickplayCaptionPill")
        tryVerify(() => bubble.visible)
        verify(bubble.mapToItem(preview, 0, 0).x > preview.width / 2)

        playerDouble.chapters = []
        verify(!title.visible)
        compare(findChild(preview, "trickplayPositionLabel").text, "90")
        mouseMove(testCase, 0, 0)
        verify(!bubble.visible)
    }
}
