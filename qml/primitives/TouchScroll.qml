import QtQuick
import "../theme"

// What a finger expects of a scrolling view. Declare one inside any Flickable;
// it does nothing until the app is being driven by touch.
//
// A fling: Flickable brakes at one constant rate, so no constant matches
// Android at both ends, and the speed it starts from is a filtered one that
// has not caught up with a short swipe. So the finger is timed here, and each
// throw is given the braking that carries it as far as Android would. Qt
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
    // Where the finger had the content, and when, over its last moments.
    property var trail: []

    readonly property Scale stretch: Scale {
        readonly property real pulledX: root.active ? root.view.horizontalOvershoot : 0
        readonly property real pulledY: !root.active || (root.pullable && root.view.verticalOvershoot < 0) ? 0 :
                                                                                                             root.view.verticalOvershoot

        // The edge being pulled stays where it is: negative overshoot is the
        // beginning of the view, positive the end.
        origin.x: root.view.contentX + (pulledX > 0 ? root.view.width : 0)
        origin.y: root.view.contentY + (pulledY > 0 ? root.view.height : 0)
        xScale: root.stretchFor(pulledX, root.view.width)
        yScale: root.stretchFor(pulledY, root.view.height)
    }

    function stretchFor(pulled, extent) {
        if (pulled === 0 || extent <= 0 || Theme.reducedMotion)
            return 1
        return 1 + 0.05 * (1 - Math.exp(-3 * Math.abs(pulled) / extent))
    }

    function mark() {
        const now = Date.now()
        while (trail.length > 1 && now - trail[0].at > 80)
            trail.shift()
        trail.push({
                       "at": now,
                       "x": view.contentX,
                       "y": view.contentY
                   })
    }

    // The finger's own speed as it lifted. One that has rested has none, as
    // Android sees it; too few moves to tell leaves it to Qt. Moves arrive once
    // a frame and never quite evenly, so all of them have a say, except the
    // last: it is handed over early along with the lift, and its time would
    // make every throw look faster than it was.
    function fingerSpeed(reported) {
        if (Date.now() - trail[trail.length - 1].at > 50)
            return 0
        const moves = trail.length > 2 ? trail.slice(0, -1) : trail
        return Math.max(slope(moves, "x"), slope(moves, "y")) * 1000 || reported
    }

    // The steepness of the straight line that fits the moves best, per ms.
    function slope(moves, axis) {
        const mean = key => moves.reduce((sum, move) => sum + move[key], 0) / moves.length
        const at = mean("at"), place = mean(axis)
        let along = 0, spread = 0
        for (const move of moves) {
            along += (move.at - at) * (move[axis] - place)
            spread += (move.at - at) * (move.at - at)
        }
        return spread > 0 ? Math.abs(along / spread) : 0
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
            root.trail = []
            root.mark()
            root.topSpeed = Metrics.maximumFlickVelocityPx
        }
        function onContentXChanged() {
            if (root.view.dragging)
                root.mark()
        }
        function onContentYChanged() {
            if (root.view.dragging)
                root.mark()
        }
        function onVerticalVelocityChanged() {
            // Only a finger just lifted leaves a trail. A view caught in mid
            // throw still calls itself flicking, so that says nothing.
            if (root.view.dragging || root.trail.length === 0)
                return
            const reported = Math.max(Math.abs(root.view.verticalVelocity), Math.abs(root.view.horizontalVelocity))
            if (reported <= 0)
                return
            const speed = Math.max(50, Math.min(Metrics.maximumFlickVelocityPx, root.fingerSpeed(reported)))
            root.trail = []
            // Qt speeds up repeated throws; Android does not.
            root.topSpeed = speed
            root.braking = Math.pow(Math.min(reported, speed), 2) / (2 * Metrics.flingDistancePx(speed))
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

    Component.onCompleted: view.contentItem.transform = [stretch]
}
