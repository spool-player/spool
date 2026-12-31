import QtQuick
import Spool
import "../theme"
import "ModelAccess.js" as ModelAccess

GridView {
    id: root

    function activationKey() {
        return InputKeys.actionKey(ModelAccess.at(model, currentIndex), "open", enabled && currentIndex >= 0)
    }

    property var shell
    property int fallbackColumns: 1

    // Shrinking the model must not leave the view a stale pending row.
    PendingRowGuard {}
    property bool pullable: false
    TouchScroll {
        view: root
        pullable: root.pullable
    }

    signal edgeUp
    signal accepted(int index)
    signal holdStarted(int key)
    readonly property bool directionRelease: true
    property int heldKey: 0
    property double holdStartedAt: 0
    property double lastHoldTickAt: 0
    property real holdAccumulator: 0
    property int holdReleaseTimeout: 220
    property int holdInitialReleaseTimeout: 800
    property bool holdRepeatSeen: false
    property double lastHoldWatchdogTickAt: 0
    property double holdSilenceMs: 0
    // Items per second a held key is moving at right now. Past a screenful
    // or two a second nothing on the way can be seen, so a view can skip the
    // artwork and loading for what it is only passing through.
    property real holdRate: 0
    readonly property bool racing: heldKey !== 0 && holdRate >= 120
    property int holdDelay: 500
    property int holdCruiseDuration: 700
    property int holdRampDuration: 1700
    property real holdTraversalSeconds: 5
    // Scales the rate axis only; hold delay, cruise and ramp timing stay put.
    property real holdSpeedMultiplier: 1
    readonly property real holdMaximumRate: Math.max(30, count / Math.max(1, holdTraversalSeconds))
                                            * holdSpeedMultiplier
    readonly property real holdInitialRate: Math.min(40 * holdSpeedMultiplier, holdMaximumRate)
    property int holdTickInterval: 16
    readonly property int holdMaxFrameMs: 50
    readonly property real focusRecoveryVisibleThreshold: 0.7
    property var nowProvider: function () {
        return Date.now()
    }

    focus: true
    keyNavigationEnabled: false
    highlightMoveDuration: 0
    // Share the touch coast and velocity limit with the home rows.
    flickDeceleration: Metrics.flickDecelerationPx
    maximumFlickVelocity: Metrics.maximumFlickVelocityPx
    flickableDirection: Flickable.VerticalFlick

    onActiveFocusChanged: if (!activeFocus)
                              stopAccelerating()
    onModelChanged: stopAccelerating()

    function columnCount() {
        return Math.max(1, Math.floor(width / Math.max(1, cellWidth || fallbackColumns)))
    }

    // The cell a change of shape keeps at the top. Folding and unfolding puts
    // a different cell first in the row each time, so until the view is
    // scrolled the answer stays the one from before the first change.
    property int heldAnchorIndex: -1
    property real heldAnchorY: 0

    function shapeAnchor() {
        return heldAnchorIndex >= 0 && Math.abs(contentY - originY - heldAnchorY) < 1 ? heldAnchorIndex : topLeftVisibleIndex(
                                                                                            )
    }

    function restoreShapeAnchor(index) {
        forceLayout()
        const anchor = count > 0 ? Math.max(0, Math.min(index, count - 1)) : -1
        if (anchor === 0)
            positionViewAtBeginning()
        else if (anchor > 0)
            positionViewAtIndex(anchor, GridView.Beginning)
        heldAnchorIndex = anchor
        // From the origin, which a view moves as it lays out other columns.
        heldAnchorY = contentY - originY
    }

    function topLeftVisibleIndex() {
        if (count <= 0 || !Number.isFinite(Number(cellHeight)) || cellHeight <= 0)
            return -1
        const columns = columnCount()
        const visibleTop = Math.max(0, Number(contentY) - Number(originY) - Number(topMargin || 0) - 0.5)
        const partialRow = Math.max(0, Math.floor(visibleTop / cellHeight))
        const visibleFraction = 1 - (visibleTop - partialRow * cellHeight) / cellHeight
        const row = visibleFraction >= focusRecoveryVisibleThreshold ? partialRow : partialRow + 1
        const candidate = row * columns
        if (candidate < count)
            return candidate
        return count - 1 - (count - 1) % columns
    }

    function moveBy(delta) {
        if (count <= 0)
            return true
        currentIndex = Math.max(0, Math.min(count - 1, currentIndex + delta))
        return true
    }

    function stopAccelerating() {
        holdTimer.stop()
        heldKey = 0
        holdSilenceMs = 0
        holdRepeatSeen = false
        holdAccumulator = 0
        holdRate = 0
    }

    function nowMs() {
        return Number(nowProvider())
    }

    function beginAccelerating(key) {
        heldKey = key
        holdStartedAt = nowMs()
        lastHoldTickAt = holdStartedAt
        holdRepeatSeen = false
        holdAccumulator = 0
        armReleaseWatchdog()
        holdTimer.start()
    }

    function armReleaseWatchdog() {
        lastHoldWatchdogTickAt = Date.now()
        holdSilenceMs = 0
    }

    function tickHold() {
        // Count silence only while the view gets a chance to process input.
        // After a blocked frame a repeat may still be queued behind this
        // timer, even if the stall ended just before the old deadline.
        const now = Date.now()
        holdSilenceMs += Math.min(holdMaxFrameMs, Math.max(0, now - lastHoldWatchdogTickAt))
        lastHoldWatchdogTickAt = now
        if (holdSilenceMs >= (holdRepeatSeen ? holdReleaseTimeout : holdInitialReleaseTimeout))
            stopAccelerating()
        else
            accelerate()
    }

    function confirmHold() {
        if (!holdRepeatSeen) {
            holdRepeatSeen = true
            lastHoldTickAt = nowMs()
            holdStarted(heldKey)
        }
        armReleaseWatchdog()
    }

    function heldDelta() {
        const columns = columnCount()
        if (heldKey === Qt.Key_Left)
            return -1
        if (heldKey === Qt.Key_Right)
            return 1
        if (heldKey === Qt.Key_Up)
            return -columns
        return columns
    }

    function accelerationRate(heldMs) {
        if (heldMs < holdDelay)
            return 0
        const rampElapsed = heldMs - holdDelay - holdCruiseDuration
        if (rampElapsed <= 0)
            return holdInitialRate
        const progress = Math.min(1, rampElapsed / holdRampDuration)
        const eased = progress * progress * (3 - 2 * progress)
        return holdInitialRate + (holdMaximumRate - holdInitialRate) * eased
    }

    function accelerate() {
        if (!heldKey || !holdRepeatSeen || count <= 0)
            return
        const now = nowMs()
        const heldMs = Math.max(0, now - holdStartedAt)
        const frameMs = Math.min(holdMaxFrameMs, Math.max(0, now - lastHoldTickAt))
        lastHoldTickAt = now
        const rate = accelerationRate(heldMs)
        holdRate = rate
        if (rate <= 0)
            return
        holdAccumulator += rate * frameMs / 1000
        const moves = Math.floor(holdAccumulator)
        holdAccumulator -= moves
        if (moves <= 0)
            return

        // One index assignment per tick keeps accelerated traversal from
        // flooding the UI thread with stale selection work ahead of release.
        const requestedIndex = currentIndex + heldDelta() * moves
        moveBy(heldDelta() * moves)
        if (currentIndex !== requestedIndex)
            holdAccumulator = 0
    }

    function routeKey(key, phase, repeat) {
        if (phase === "release") {
            // Qt Wayland represents auto-repeat as a synthetic release/press
            // pair. Only the final physical release ends the hold.
            if (repeat)
                return true
            if (key === heldKey)
                stopAccelerating()
            return true
        }
        const directional = key === Qt.Key_Left || key === Qt.Key_Right || key === Qt.Key_Up || key === Qt.Key_Down
        if (!directional)
            return false
        if (key === heldKey) {
            // Only the platform's explicit auto-repeat flag can confirm a
            // hold. Unmarked presses are always independent one-step clicks,
            // regardless of their cadence.
            if (repeat) {
                if (!holdRepeatSeen)
                    moveBy(heldDelta())
                confirmHold()
            } else {
                beginAccelerating(key)
                moveBy(heldDelta())
            }
            return true
        }
        if (heldKey)
            stopAccelerating()
        if (repeat) {
            // Preserve acceleration if the first event observed by this view
            // is already marked as an auto-repeat.
            beginAccelerating(key)
            moveBy(heldDelta())
            confirmHold()
            return true
        }
        const columns = columnCount()
        const before = currentIndex
        if (key === Qt.Key_Left) {
            if (currentIndex % columns === 0)
                return true
            moveBy(-1)
        } else if (key === Qt.Key_Right) {
            moveBy(1)
        } else if (key === Qt.Key_Up) {
            if (currentIndex < columns) {
                edgeUp()
                return true
            }
            moveBy(-columns)
        } else {
            moveBy(columns)
        }
        if (currentIndex !== before)
            beginAccelerating(key)
        return true
    }

    function activate() {
        if (currentIndex >= 0)
            accepted(currentIndex)
    }

    Connections {
        target: root.model && typeof root.model === "object" ? root.model : null
        ignoreUnknownSignals: true

        function onModelReset() {
            root.stopAccelerating()
        }
    }

    // TODO(ui): a 16 ms Timer is not tied to the display, so a held key can step twice in one frame and not at all in
    // the next; compare frame pacing with FrameAnimation, and share HoldNavigationController.
    Timer {
        id: holdTimer
        interval: root.holdTickInterval
        repeat: true
        onTriggered: root.tickHold()
    }
}
