import QtQuick
import "../theme"

// Pulling a view down past its top asks for it to be loaded again. Declare one
// inside the view. It exists for touch only.
Item {
    id: root
    objectName: "pullToRefresh"

    required property Flickable view
    // Whether the view is loading already, for this or on its own account. A
    // pull then would only throw that load away, so it asks for nothing.
    property bool busy: false
    readonly property real triggerDistance: Metrics.scaled(72)
    readonly property real pulled: enabled && !busy && Metrics.coarsePointer && view.dragging ? Math.max(0,
                                                                                                         -view.verticalOvershoot) :
                                                                                                0
    readonly property bool armed: pulled >= triggerDistance
    property bool refreshing: false

    signal requested

    parent: view
    anchors.horizontalCenter: parent.horizontalCenter
    y: refreshing ? Metrics.scaled(16) : Math.min(1.2, pulled / triggerDistance) * Metrics.scaled(56) - height
    width: Metrics.scaled(40)
    height: width
    z: 3
    visible: refreshing || pulled > 0

    Behavior on y {
        enabled: root.refreshing && !Theme.reducedMotion
        NumberAnimation {
            duration: 160
            easing.type: Easing.OutCubic
        }
    }

    function start() {
        if (refreshing || busy)
            return
        refreshing = true
        shown.restart()
        requested()
    }

    function finish() {
        if (refreshing && !busy && !shown.running)
            refreshing = false
    }

    onBusyChanged: finish()

    // Seen for long enough to say something happened, however quick it was.
    Timer {
        id: shown
        interval: 700
        onTriggered: root.finish()
    }

    Connections {
        target: root.view
        property bool wasArmed: false

        // The overshoot is given back once the finger has gone, so it is
        // remembered while the finger is down.
        function onVerticalOvershootChanged() {
            if (root.view.dragging)
                wasArmed = root.armed
        }
        function onDraggingChanged() {
            if (root.view.dragging)
                wasArmed = false
            else if (wasArmed && Metrics.coarsePointer)
                root.start()
        }
    }

    Rectangle {
        anchors.fill: parent
        radius: width / 2
        color: Theme.bgRaised
        border.width: 1
        border.color: Theme.border
    }

    MaterialIcon {
        anchors.centerIn: parent
        name: "refresh"
        iconSize: Metrics.scaled(22)
        iconColor: root.armed || root.refreshing ? Theme.accent : Theme.textSecondary
        rotation: root.refreshing ? 0 : root.pulled / root.triggerDistance * 270

        RotationAnimation on rotation {
            running: root.refreshing
            from: 0
            to: 360
            duration: 900
            loops: Animation.Infinite
        }
    }
}
