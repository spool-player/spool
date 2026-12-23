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
    // Brightness and volume of the device; absent where there are none to set.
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
    // against the window, since a pull carries this surface along.
    property real pressX: 0
    property real startX: 0
    property real startY: 0
    property real lastX: 0
    property real lastY: 0
    property bool edgeTouch: false
    property real pinchStart: 0
    property real level: 0
    property real soughtSeconds: 0
    property real fallSpeed: 0
    // How far the player has been pulled down towards the mini-player.
    property real pullOffset: 0
    property int skipSide: 0
    property int skipped: 0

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

    function skip(side) {
        singleTap.stop()
        if (skipSide !== side)
            skipped = 0
        skipSide = side
        skipped += skipSeconds
        skipRun.restart()
        overlay.touchSkip(side * skipSeconds)
        feedback.show(side < 0 ? "replay_10" : "forward_10", qsTr("%1 seconds").arg(skipped), -1, side)
    }

    // The middle answers at once. The sides wait to see whether a second tap
    // makes it a skip; once skipping, every further tap adds to it.
    function tapped(x) {
        const side = sideOf(x)
        if (side !== 0 && skipRun.running && skipSide === side)
            return skip(side)
        if (side !== 0 && singleTap.running && singleTap.side === side)
            return skip(side)
        singleTap.stop()
        if (side === 0)
            return toggleControls()
        singleTap.side = side
        singleTap.restart()
    }

    function decide(dx, dy) {
        const across = Math.abs(dx)
        const along = Math.abs(dy)
        if (Math.max(across, along) < slop)
            return
        singleTap.stop()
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
            else if (levelsAvailable && pressX > width * 2 / 3)
                begin("volume")
            else
                gesture = "none"
        } else if (Math.max(across, along) > slop * 4) {
            gesture = "none"
        }
    }

    function begin(next) {
        gesture = next
        startX = lastX
        startY = lastY
        soughtSeconds = 0
        if (next === "brightness")
            level = levels.screenBrightness()
        else if (next === "volume")
            level = levels.mediaVolume()
    }

    function setLevel(value) {
        level = Math.max(0, Math.min(1, value))
        if (gesture === "brightness")
            levels.setScreenBrightness(level)
        else
            levels.setMediaVolume(level)
        feedback.show(gesture === "brightness" ? "brightness_6" : level > 0 ? "volume_up" : "volume_off", "", level, 0)
    }

    function moved(x, y) {
        const dx = x - lastX
        const dy = y - lastY
        lastX = x
        lastY = y
        if (gesture === "touch") {
            decide(x - startX, y - startY)
        } else if (gesture === "seek") {
            soughtSeconds += dx * secondsPerPixel
            overlay.seekPreviewBy(dx * secondsPerPixel)
        } else if (gesture === "brightness" || gesture === "volume") {
            setLevel(level - dy / Math.max(1, height * 0.7))
        } else if (gesture === "pull") {
            pullOffset = Math.max(0, pullOffset + dy)
            fallSpeed = first.velocity.y
        }
    }

    function finish(keep) {
        const ended = gesture
        gesture = ""
        if (ended === "seek") {
            // Dragged out and back again means never mind.
            if (keep && Math.abs(soughtSeconds) >= 1)
                overlay.commitSeekPreview()
            else
                overlay.cancelSeekPreview()
        } else if (ended === "pull") {
            const leave = keep && (pullOffset > height * 0.25 || (fallSpeed > 500 && pullOffset > slop))
            if (leave)
                overlay.leavePlayback()
            settle.start()
        } else if (ended === "touch" && keep) {
            tapped(pressX)
        }
    }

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
            // Both fingers can land in the same event.
            if (gesture === "none" || blockedAt(first.x, first.y) || blockedAt(second.x, second.y))
                return
            finish(false)
            gesture = "pinch"
            pinchStart = spread()
            return
        }
        const point = first.pressed ? first : second
        settle.stop()
        pressX = point.x
        startX = lastX = point.sceneX
        startY = lastY = point.sceneY
        fallSpeed = 0
        edgeTouch = point.x < systemEdge || point.x > width - systemEdge || point.y < systemEdge || point.y > height
                - systemEdge
        gesture = blockedAt(point.x, point.y) ? "none" : "touch"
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
        moved(point.sceneX, point.sceneY)
    }

    onReleased: {
        if (first.pressed || second.pressed) {
            gesture = "none"
            return
        }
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
        onTriggered: {
            root.skipSide = 0
            root.skipped = 0
        }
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

        function show(nextIcon, nextLabel, nextAmount, nextSide) {
            icon = nextIcon
            label = nextLabel
            amount = nextAmount
            side = nextSide
            fade.restart()
        }

        x: Math.round((root.width - width) / 2 + side * root.width * 0.3)
        y: side === 0 ? Math.round(root.height * 0.14) : Math.round((root.height - height) / 2)
        width: feedbackRow.implicitWidth + Metrics.scaled(32)
        height: Metrics.scaled(48)
        radius: height / 2
        color: Theme.overlayFeedback
        visible: fade.running

        Timer {
            id: fade
            interval: 800
        }

        Row {
            id: feedbackRow
            anchors.centerIn: parent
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
    }
}
