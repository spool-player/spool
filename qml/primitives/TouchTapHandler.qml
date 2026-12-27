import QtQuick

// A tap on something that may sit in a scrolling view, judged the way a native
// list judges a finger: a touch that only stopped a coasting view is not a tap,
// and the pressed look waits just long enough not to flash on every row a
// swipe starts from. A tap shorter than that wait still shows its press.
TapHandler {
    id: root

    // What the control should draw. Outside a scrolling view, and under a
    // mouse, a press shows at once.
    readonly property bool showPressed: pressed ? settled && !scrolling : flash.running
    property bool scrolling: false
    property bool settled: false
    property var pressedKey
    function sameActivation() {
        return pressedKey === InputKeys.keyFor(parent)
    }

    signal activated(var eventPoint, int button)

    gesturePolicy: TapHandler.DragThreshold

    // The nearest scrolling view, or null.
    function scrollView() {
        for (let item = parent; item; item = item.parent)
            if (item instanceof Flickable)
                return item
        return null
    }

    onPressedChanged: {
        if (pressed) {
            pressedKey = InputKeys.keyFor(parent)
            const finger = Boolean(point.device && point.device.type === PointerDevice.TouchScreen)
            const view = finger ? scrollView() : null
            flash.stop()
            scrolling = Boolean(view && view.moving)
            settled = view === null
            if (!settled)
                settle.restart()
        } else {
            settle.stop()
        }
    }

    onTapped: (eventPoint, button) => {
        if (scrolling || !sameActivation())
            return
        if (!settled)
            flash.restart()
        activated(eventPoint, button)
    }

    readonly property Timer settle: Timer {
        interval: 60
        onTriggered: root.settled = true
    }
    readonly property Timer flash: Timer {
        interval: 90
    }
}
