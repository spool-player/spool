import QtQuick
import "../theme"
import "../primitives"

// Everything a finger does to the picture itself. One place decides what a
// touch is, so a tap, a skip, a scrub, a level and a pinch can never both
// happen. Controls and panels lie above and take their own touches.
MultiPointTouchArea {
    id: root
    objectName: "playerTouchSurface"

    required property var overlay
    // The brightness of the device; absent where a finger cannot set it. The
    // volume is the player's own, so that nothing outlives the film.
    property var levels: null
    property var blockedAt: function (x, y) {
        return false
    }
    // A touch this close to the edge may be the system's: Back from the sides,
    // the shade from the top, Home from the bottom. It can still be a tap.
    property real systemEdge: 32
    readonly property real slop: Math.max(12, Qt.styleHints.startDragDistance)
    readonly property int skipSeconds: 10
    readonly property real secondsPerPixel: 0.25

    property string gesture: ""
    // Which part of the picture was touched. Everything after that is measured
    // against the window, since a pull carries this surface along. A gesture
    // keeps this start: going back to it takes a drag back.
    property real pressX: 0
    property real startX: 0
    property real startY: 0
    property real lastX: 0
    property real lastY: 0
    property bool edgeTouch: false
    property real pinchStart: 0
    property real level: 0
    // What to put back if the gesture turns out not to have been one.
    property var levelBefore: null
    property real soughtSeconds: 0
    property real fallSpeed: 0
    // How far the player has been pulled down towards the mini-player.
    property real pullOffset: 0
    property int skipSide: 0
    property int skipped: 0
    // This touch landed soon enough after a tap to be its second, however long
    // it then takes to lift.
    property bool secondTap: false
    // The level the player has from here, as opposed to one set elsewhere.
    property bool settingLevel: false

    readonly property bool canSkip: overlay.canSeek && overlay.hasPlayer
    readonly property bool levelsAvailable: Boolean(levels && levels.touchLevelsAvailable) && !overlay.audioOnly

    mouseEnabled: false
    minimumTouchPoints: 1
    maximumTouchPoints: 2
    enabled: overlay.touchscreenControls

    function sideOf(x) {
        return !canSkip ? 0 : x < width / 3 ? -1 : x > width * 2 / 3 ? 1 : 0
    }

    function spread() {
        return Math.hypot(first.x - second.x, first.y - second.y)
    }

    function toggleControls() {
        if (overlay.controlsVisible)
            overlay.hideControls()
        else
            overlay.showControlsFromPointer()
    }

    function nearEdge(x, y) {
        return x < systemEdge || x > width - systemEdge || y < systemEdge || y > height - systemEdge
    }

    function endSkips() {
        skipRun.stop()
        skipSide = 0
        skipped = 0
    }

    function skip(side) {
        if (skipSide !== side)
            skipped = 0
        skipSide = side
        skipped += skipSeconds
        skipRun.restart()
        // Less than that is left near either end of the film.
        const moved = overlay.touchSkip(side * skipSeconds, side * skipped)
        const label = moved === 1 ? qsTr("1 second") : qsTr("%1 seconds").arg(moved)
        feedback.show(side < 0 ? "replay_10" : "forward_10", label, -1, side)
    }

    // The middle answers at once. The sides wait to see whether a second tap
    // makes it a skip; once skipping, every further tap adds to it.
    function tapped(x) {
        const side = sideOf(x)
        if (secondTap)
            return skip(side)
        if (side === 0)
            return toggleControls()
        singleTap.side = side
        singleTap.restart()
    }

    function tapPending(side) {
        return side !== 0 && ((singleTap.running && singleTap.side === side) || (skipRun.running && skipSide === side))
    }

    function forgetTaps() {
        singleTap.stop()
        secondTap = false
        endSkips()
    }

    function decide(dx, dy) {
        const across = Math.abs(dx)
        const along = Math.abs(dy)
        if (Math.max(across, along) < slop)
            return
        forgetTaps()
        if (edgeTouch) {
            gesture = "none"
        } else if (across > along * 1.5) {
            // Twice the slop: a seek is the one thing here that loses a place.
            if (!canSkip)
                gesture = "none"
            else if (across >= slop * 2)
                begin("seek")
        } else if (along > across * 1.5) {
            if (overlay.canMinimize)
                gesture = dy > 0 ? "pull" : "none"
            else if (levelsAvailable && pressX < width / 3)
                begin("brightness")
            else if (levelsAvailable && overlay.appVolumeAvailable && pressX > width * 2 / 3)
                begin("volume")
            else
                gesture = "none"
        } else if (Math.max(across, along) > slop * 4) {
            gesture = "none"
        }
    }

    function begin(next) {
        gesture = next
        soughtSeconds = 0
        if (next === "brightness") {
            levelBefore = levels.ownScreenBrightness
            level = levels.screenBrightness()
        } else if (next === "volume") {
            const player = overlay.player
            levelBefore = {
                volume: player.volume,
                muted: player.muted
            }
            level = player.muted ? 0 : player.volume / 100
        }
    }

    // A quick finger is reported a little further on than it is, and then put
    // right: a little past either end counts, or full would never stay full.
    function setLevel(value) {
        level = Math.max(-0.05, Math.min(1.05, value))
        const shown = Math.max(0, Math.min(1, level))
        if (gesture === "brightness") {
            levels.setScreenBrightness(shown)
            feedback.show("brightness_6", "", shown, 0)
            return
        }
        setPlayerLevels(Math.round(shown * 100), false)
        const hint = shown >= 1 ? qsTr("Use the volume keys to go louder") : ""
        feedback.show(shown > 0 ? "volume_up" : "volume_off", qsTr("Player volume"), shown, 0, hint)
    }

    function setPlayerLevels(volume, muted) {
        settingLevel = true
        overlay.player.setLevelsForNow(volume, muted)
        settingLevel = false
    }

    // The stretch that made it a drag counts for nothing, on either side of
    // where the finger went down.
    function past(distance, stretch) {
        return Math.sign(distance) * Math.max(0, Math.abs(distance) - stretch)
    }

    function moved(x, y) {
        if (x === lastX && y === lastY)
            return
        const before = gesture === "touch" ? 0 : past(lastY - startY, slop)
        lastX = x
        lastY = y
        // A quick finger gets far in the very move that decides what it does.
        if (gesture === "touch")
            decide(x - startX, y - startY)
        const dy = past(y - startY, slop) - before
        if (gesture === "seek") {
            soughtSeconds = past(x - startX, slop * 2) * secondsPerPixel
            overlay.dragSeekTo(soughtSeconds)
        } else if (gesture === "brightness" || gesture === "volume") {
            setLevel(level - dy / Math.max(1, height * 0.7))
        } else if (gesture === "pull") {
            pullOffset = Math.max(0, pullOffset + dy)
        }
    }

    // Ends the gesture: with what the finger showed, or with the levels put
    // back to what they were, or as things are now.
    function finish(keep, restore = !keep) {
        const ended = gesture
        gesture = ""
        if (ended === "seek") {
            // Dragged out and back again means never mind.
            if (keep && Math.abs(soughtSeconds) >= 1)
                overlay.commitSeekPreview()
            else
                overlay.cancelSeekPreview()
        } else if (restore && ended === "brightness") {
            levels.setScreenBrightness(levelBefore)
        } else if (restore && ended === "volume") {
            setPlayerLevels(levelBefore.volume, levelBefore.muted)
        } else if (ended === "pull") {
            const leave = keep && (pullOffset > height * 0.25 || (fallSpeed > 500 && pullOffset > slop))
            if (leave)
                overlay.leavePlayback()
            settle.start()
        } else if (ended === "touch" && keep) {
            tapped(pressX)
        }
    }

    // Folded, hidden or left for another window in the middle of a touch: what
    // it was measured against is gone, so the rest of it means nothing.
    function interrupt(restore = true) {
        finish(false, restore)
        forgetTaps()
        settle.complete()
        gesture = first.pressed || second.pressed ? "none" : ""
    }

    // Back, a dialog, another title or a change from elsewhere came while the
    // finger was down. That is newer than the gesture, so nothing is put back,
    // and what the finger still does means nothing. Nor does a tap before it.
    function letGo() {
        if (gesture !== "" && gesture !== "none")
            interrupt(false)
        else
            forgetTaps()
    }

    readonly property bool covered: Boolean(overlay.modalOpen || overlay.dialogOpen)
    onCoveredChanged: if (covered)
                          letGo()

    Connections {
        target: root.overlay.player
        ignoreUnknownSignals: true
        function onTitleReplaced() {
            root.letGo()
        }
        // It may ask for just what the swipe has reached.
        function onVolumeRequested() {
            if (root.gesture === "volume")
                root.letGo()
        }
        function onVolumeChanged() {
            if (root.gesture === "volume" && !root.settingLevel)
                root.letGo()
        }
        function onSeekRequested() {
            if (root.gesture === "seek")
                root.letGo()
        }
    }

    onWidthChanged: interrupt()
    onHeightChanged: interrupt()
    onVisibleChanged: interrupt()
    onEnabledChanged: interrupt()
    Window.onActiveChanged: if (!Window.active)
                                interrupt()

    touchPoints: [
        TouchPoint {
            id: first
        },
        TouchPoint {
            id: second
        }
    ]

    onPressed: {
        if (first.pressed && second.pressed) {
            // Both fingers can land in the same event. Whatever the first was
            // doing ends here, over the controls it brought up included.
            const pinch = gesture !== "none" && !blockedAt(first.x, first.y) && !blockedAt(second.x, second.y) &&
                  !nearEdge(first.startX, first.startY) && !nearEdge(second.startX, second.startY)
            finish(false)
            forgetTaps()
            gesture = pinch ? "pinch" : "none"
            pinchStart = spread()
            return
        }
        const point = first.pressed ? first : second
        // A player still on its way back up arrives first.
        settle.complete()
        pressX = point.x
        startX = lastX = point.sceneX
        startY = lastY = point.sceneY
        fallSpeed = 0
        edgeTouch = nearEdge(point.x, point.y)
        gesture = blockedAt(point.x, point.y) ? "none" : "touch"
        if (gesture === "touch") {
            secondTap = tapPending(sideOf(pressX))
            singleTap.stop()
            // Held where it is until the finger lifts.
            skipRun.stop()
            if (!secondTap)
                endSkips()
        }
    }

    onUpdated: {
        if (gesture === "pinch") {
            const ratio = spread() / Math.max(1, pinchStart)
            if (ratio > 1.15 || ratio < 0.87) {
                gesture = "none"
                if (overlay.setPictureFilled(ratio > 1))
                    feedback.show("fit_screen", ratio > 1 ? qsTr("Fill") : qsTr("Fit"), -1, 0)
            }
            return
        }
        const point = first.pressed ? first : second
        fallSpeed = point.velocity.y
        moved(point.sceneX, point.sceneY)
    }

    onReleased: touchPoints => {
        if (first.pressed || second.pressed) {
            gesture = "none"
            return
        }
        // It can lift somewhere no move has told of.
        if (gesture !== "pinch")
            moved(touchPoints[0].sceneX, touchPoints[0].sceneY)
        finish(true)
    }

    // The system took the touch for a gesture of its own: nothing it did here
    // was meant.
    onCanceled: finish(false)

    Timer {
        id: singleTap
        property int side: 0
        interval: 250
        onTriggered: root.toggleControls()
    }

    Timer {
        id: skipRun
        interval: 650
        onTriggered: root.endSkips()
    }

    NumberAnimation {
        id: settle
        target: root
        property: "pullOffset"
        to: 0
        duration: Theme.reducedMotion ? 0 : 160
        easing.type: Easing.OutCubic
    }

    Rectangle {
        id: feedback
        objectName: "playerTouchFeedback"
        property string icon: ""
        property string label: ""
        property real amount: -1
        property int side: 0
        property string hint: ""

        function show(nextIcon, nextLabel, nextAmount, nextSide, nextHint = "") {
            hint = nextHint
            icon = nextIcon
            label = nextLabel
            amount = nextAmount
            side = nextSide
            fade.restart()
        }

        x: Math.round((root.width - width) / 2 + side * root.width * 0.3)
        y: side === 0 ? Math.round(root.height * 0.14) : Math.round((root.height - height) / 2)
        width: feedbackColumn.implicitWidth + Metrics.scaled(32)
        height: Math.max(Metrics.scaled(48), feedbackColumn.implicitHeight + Metrics.scaled(24))
        radius: Metrics.scaled(24)
        color: Theme.overlayFeedback
        visible: fade.running

        Timer {
            id: fade
            interval: 800
        }

        Column {
            id: feedbackColumn
            anchors.centerIn: parent
            spacing: Metrics.scaled(4)

            Row {
                id: feedbackRow
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: Metrics.scaled(10)

                MaterialIcon {
                    anchors.verticalCenter: parent.verticalCenter
                    name: feedback.icon
                    iconSize: Metrics.scaled(24)
                    iconColor: Theme.textPrimary
                }
                AppText {
                    anchors.verticalCenter: parent.verticalCenter
                    visible: text.length > 0
                    text: feedback.label
                    font.pixelSize: Metrics.bodySizePx
                    font.weight: Font.DemiBold
                }
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    visible: feedback.amount >= 0
                    width: Metrics.scaled(120)
                    height: Metrics.scaled(4)
                    radius: height / 2
                    color: Theme.overlayPillBorder

                    Rectangle {
                        width: parent.width * Math.max(0, feedback.amount)
                        height: parent.height
                        radius: height / 2
                        color: Theme.accent
                    }
                }
            }

            SecondaryText {
                objectName: "playerTouchHint"
                anchors.horizontalCenter: parent.horizontalCenter
                visible: text.length > 0
                text: feedback.hint
                font.pixelSize: Metrics.metaSizePx
            }
        }
    }
}
