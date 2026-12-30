import QtQuick
import "../theme"
import "ModelAccess.js" as ModelAccess

Item {
    id: root

    // Both the vertical grid and a horizontal shelf use a single handler.
    required property var view
    property string scope: ""
    function indexAtPoint() {
        return view.indexAt(tap.point.position.x + view.contentX, tap.point.position.y + view.contentY)
    }
    function activationKey() {
        const index = indexAtPoint()
        return InputKeys.actionKey(ModelAccess.at(view.model, index), index, index >= 0, scope)
    }
    // The cell under a resting finger, for it to show its press; -1 for none.
    readonly property int pressedIndex: tap.showPressed ? tap.pressedIndex : -1
    readonly property bool pressed: tap.pressed
    signal activated(int index, int button)
    signal contextRequested(int index)
    signal contextGestureEnded

    // Keep hit testing on the stationary viewport, not its moving delegates.
    parent: view
    width: view.width
    height: view.height
    z: 3

    // A model move can take the current item off screen. Following its
    // highlight would scroll another card under the finger before release.
    Binding {
        target: root.view
        property: "highlightFollowsCurrentItem"
        value: false
        when: root.pressed
    }

    TouchTapHandler {
        id: tap
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        longPressThreshold: Metrics.longPressSeconds
        property int pressedIndex: -1
        property bool pressedWhileMoving: false
        property bool held: false

        onPressedChanged: {
            if (pressed) {
                held = false
                pressedWhileMoving = root.view.moving
                pressedIndex = root.indexAtPoint()
            } else if (held) {
                root.contextGestureEnded()
            }
        }
        onActivated: (eventPoint, button) => {
            if (!held && !pressedWhileMoving && !root.view.moving && pressedIndex >= 0)
                root.activated(pressedIndex, button)
        }
        onLongPressed: {
            if (pressedWhileMoving || root.view.moving || pressedIndex < 0 || !sameActivation())
                return
            held = true
            root.contextRequested(pressedIndex)
        }
    }
}
