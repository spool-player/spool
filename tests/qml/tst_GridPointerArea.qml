import QtQuick
import QtTest
import "../../qml/primitives" as Primitives

TestCase {
    id: testCase
    name: "GridPointerArea"
    visible: true
    when: windowShown
    width: 400
    height: 400

    Item {
        id: keyboardTarget
    }
    GridView {
        id: grid
        anchors.fill: parent
        model: 400
        highlight: Item {}
        highlightMoveDuration: 0
        cellWidth: 100
        cellHeight: 150
        flickableDirection: Flickable.VerticalFlick
        boundsBehavior: Flickable.StopAtBounds
        delegate: Rectangle {
            width: 100
            height: 150
            color: "gray"
        }
        Primitives.GridPointerArea {
            id: taps
            view: grid
            // Where the delivered touch is, for the test to follow.
            PointHandler {
                id: finger
            }
        }
    }
    SignalSpy {
        id: activation
        target: taps
        signalName: "activated"
    }
    SignalSpy {
        id: context
        target: taps
        signalName: "contextRequested"
    }
    SignalSpy {
        id: contextEnded
        target: taps
        signalName: "contextGestureEnded"
    }

    function init() {
        grid.cancelFlick()
        grid.contentY = 0
        grid.currentIndex = 0
        grid.forceLayout()
        keyboardTarget.forceActiveFocus()
        activation.clear()
        context.clear()
        contextEnded.clear()
    }

    function tapAt(x, y) {
        const touch = touchEvent(grid)
        touch.press(0, grid, x, y).commit()
        touch.release(0, grid, x, y).commit()
    }

    ListModel {
        id: entries
    }

    function test_tapWhileSelectionMoves() {
        const original = grid.model
        try {
            for (let i = 0; i < 40; ++i)
                entries.append({
                                   movieId: String(i)
                               })
            grid.model = entries
            grid.currentIndex = 1
            grid.forceLayout()
            tryVerify(() => grid.indexAt(50, 75) === 0)
            verify(waitForRendering(grid))
            const touch = touchEvent(grid)
            touch.press(0, grid, 50, 75).commit()
            verify(taps.pressed)
            entries.move(1, 35, 1)
            grid.forceLayout()
            tryCompare(grid, "currentIndex", 35)
            verify(waitForRendering(grid))
            touch.release(0, grid, 50, 75).commit()
            compare(activation.count, 1)
            compare(activation.signalArguments[0][0], 0)
        } finally {
            grid.model = original
            entries.clear()
        }
    }

    function test_refreshUnderPress() {
        const original = grid.model
        try {
            grid.model = [
                        {
                            movieId: "same",
                            playlistItemId: "one"
                        }
                    ]
            grid.forceLayout()
            mousePress(grid, 50, 75)
            grid.model = [
                        {
                            movieId: "same",
                            playlistItemId: "two"
                        }
                    ]
            grid.forceLayout()
            mouseRelease(grid, 50, 75)
            compare(activation.count, 0)
            mouseClick(grid, 50, 75)
            compare(activation.count, 1)
        } finally {
            grid.model = original
        }
    }

    function test_tapOpensWithoutSelectingOrFocusingGrid() {
        tapAt(150, 75)
        compare(activation.count, 1)
        compare(activation.signalArguments[0][0], 1)
        compare(grid.currentIndex, 0)
        compare(keyboardTarget.activeFocus, true)
    }

    function test_swipeAndCatchDoNotActivateOrSelect() {
        const touch = touchEvent(grid)
        touch.press(0, grid, 150, 350).commit()
        for (let y = 320; y >= 80; y -= 30) {
            touch.move(0, grid, 150, y).commit()
            // Qt merges the moves of one frame, and a swipe merged into a
            // single move does not scroll: go on once this one has arrived.
            tryVerify(() => finger.point.scenePosition.y === y)
        }
        touch.release(0, grid, 150, 80).commit()
        verify(grid.contentY > 100)
        compare(activation.count, 0)
        compare(grid.currentIndex, 0)
        compare(keyboardTarget.activeFocus, true)
        grid.flick(0, -2000)
        verify(grid.moving, "the grid coasts when it is touched")
        tapAt(150, 150)
        compare(activation.count, 0, "touching a coasting grid stops it, not opens a poster")
        compare(grid.currentIndex, 0)
        compare(keyboardTarget.activeFocus, true)
    }

    function test_scrolledTapUsesViewportCoordinates() {
        grid.contentY = 600
        grid.forceLayout()
        tapAt(150, 75)
        compare(activation.count, 1)
        compare(activation.signalArguments[0][0], 17)
    }

    function test_holdOpensContextWithoutActivating() {
        const touch = touchEvent(grid)
        touch.press(0, grid, 150, 75).commit()
        tryCompare(context, "count", 1)
        touch.release(0, grid, 150, 75).commit()
        compare(context.signalArguments[0][0], 1)
        compare(contextEnded.count, 1)
        compare(activation.count, 0)
        compare(grid.currentIndex, 0)
    }
}
