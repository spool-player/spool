import QtQuick
import Spool
import "../theme"

// What a finger expects of a scrolling view. Declare one inside any Flickable;
// it does nothing until the app is being driven by touch.
//
// A fling: Flickable brakes at one constant rate, so no constant matches
// Android at both ends, and it starts from well below the finger's speed. So
// each throw is given the braking that carries it as far as Android would. Qt
// publishes a throw's speed just before it reads the braking, which is when.
//
// An edge: the content stretches from the edge it was pulled against instead
// of stopping dead. contentY never leaves its bounds, so paging, restoring a
// position and the scroll bars see an ordinary view.
QtObject {
    id: root

    required property Flickable view
    // The view is pulled down to refresh it, however short it is, so its top
    // gives to that instead of stretching.
    property bool pullable: false
    // A list that fits gives nothing to pull on: the drag belongs to whatever
    // holds it, a sheet for instance.
    readonly property bool active: Metrics.coarsePointer && (pullable || view.contentHeight > view.height
                                                             || view.contentWidth > view.width)
    property real topSpeed: Metrics.maximumFlickVelocityPx
    property real braking: Metrics.flickDecelerationPx
    // How far past an edge a throw may run before it is turned back.
    readonly property real edgeGive: Metrics.scaled(48)
    property bool turnedBack: false
    // A finger has the view, or has only just let go of it.
    property bool held: false

    readonly property TouchSpeed finger: TouchSpeed {
        window: root.active ? root.view.Window.window : null
    }

    readonly property Scale stretch: Scale {
        readonly property real pulledX: root.active ? root.view.horizontalOvershoot : 0
        readonly property real pulledY: !root.active || (root.pullable && root.view.verticalOvershoot < 0) ? 0 :
                                                                                                             root.view.verticalOvershoot

        // The edge being pulled stays where it is: negative overshoot is the
        // beginning of the view, positive the end. Nothing here follows the
        // scrolling itself, which would cost every frame of it.
        origin.x: pulledX === 0 ? 0 : root.view.contentX + (pulledX > 0 ? root.view.width : 0)
        origin.y: pulledY === 0 ? 0 : root.view.contentY + (pulledY > 0 ? root.view.height : 0)
        xScale: root.stretchFor(pulledX, root.view.width)
        yScale: root.stretchFor(pulledY, root.view.height)
    }

    function stretchFor(pulled, extent) {
        if (pulled === 0 || extent <= 0 || Theme.reducedMotion)
            return 1
        return 1 + 0.05 * (1 - Math.exp(-3 * Math.abs(pulled) / extent))
    }

    // Called as the speed of a throw is published. A view caught in mid throw
    // still calls itself flicking, so only the finger says whether this is one.
    function brakeThrow(reported, axis) {
        if (view.dragging || !held || reported === 0)
            return
        held = false
        const lifted = Math.abs(finger.lifted()[axis])
        const speed = Math.max(50, Math.min(Metrics.maximumFlickVelocityPx, isNaN(lifted) ? Math.abs(reported) :
                                                                                            lifted))
        // Qt speeds up repeated throws; Android does not.
        topSpeed = speed
        braking = Math.pow(Math.min(Math.abs(reported), speed), 2) / (2 * Metrics.flingDistancePx(speed))
    }

    // The content stops at the edge, so Qt never sees a throw arrive there and
    // lets it run on, out of sight. The next swipe would be spent undoing that.
    function turnBackAtEdge() {
        if (turnedBack || view.dragging || !view.flicking)
            return
        if (Math.max(Math.abs(view.verticalOvershoot), Math.abs(view.horizontalOvershoot)) <= edgeGive)
            return
        turnedBack = true
        view.returnToBounds()
    }

    readonly property Connections release: Connections {
        target: root.view
        enabled: root.active

        function onVerticalOvershootChanged() {
            root.turnBackAtEdge()
        }
        function onHorizontalOvershootChanged() {
            root.turnBackAtEdge()
        }
        function onFlickStarted() {
            root.turnedBack = false
        }
        function onDraggingChanged() {
            if (!root.view.dragging)
                return
            root.turnedBack = false
            root.held = true
            root.topSpeed = Metrics.maximumFlickVelocityPx
        }
        function onVerticalVelocityChanged() {
            root.brakeThrow(root.view.verticalVelocity, "y")
        }
        function onHorizontalVelocityChanged() {
            root.brakeThrow(root.view.horizontalVelocity, "x")
        }
    }

    readonly property Binding deceleration: Binding {
        target: root.view
        property: "flickDeceleration"
        value: root.braking
        when: root.active
    }
    readonly property Binding maximumVelocity: Binding {
        target: root.view
        property: "maximumFlickVelocity"
        value: root.topSpeed
        when: root.active
    }
    readonly property Binding boundsBehavior: Binding {
        target: root.view
        property: "boundsBehavior"
        value: Flickable.DragAndOvershootBounds
        when: root.active
    }
    readonly property Binding boundsMovement: Binding {
        target: root.view
        property: "boundsMovement"
        value: Flickable.StopAtBounds
        when: root.active
    }

    onActiveChanged: attach()
    Component.onCompleted: attach()

    function attach() {
        view.contentItem.transform = active ? [stretch] : []
    }
}
