import QtQuick
import QtTest
import "../../qml/primitives" as Primitives
import "../../qml/theme"

TestCase {
    id: testCase
    name: "TouchTap"
    visible: true
    when: windowShown
    width: 400
    height: 600

    property int activations: 0
    property int selections: 0

    Flickable {
        id: page
        width: 400
        height: 400
        contentHeight: 4000

        Primitives.MenuRow {
            id: row
            width: 400
            height: 48
            label: "Row"
            highlighted: true
            onActivated: testCase.activations++
            onHovered: testCase.selections++
        }
    }

    Item {
        id: still
        y: 420
        width: 200
        height: 60

        Primitives.TouchTapHandler {
            id: stillTap
        }
    }

    function init() {
        Metrics.coarsePointer = true
        Metrics.keyboardFocusActive = false
        page.cancelFlick()
        page.contentY = 0
        activations = 0
        selections = 0
    }

    function cleanupTestCase() {
        Metrics.coarsePointer = false
        Metrics.keyboardFocusActive = true
    }

    function fill() {
        return findChild(row, "menuRowBackground").color
    }

    function test_swipeAcrossARowNeverLightsIt() {
        const touch = touchEvent(row)
        touch.press(0, row, 100, 24).commit()
        compare(fill().a, 0, "no flash under a finger that may be about to swipe")
        for (let y = 14; y >= -90; y -= 20) {
            wait(8)
            touch.move(0, row, 100, y).commit()
        }
        compare(fill().a, 0)
        touch.release(0, row, 100, -90).commit()
        compare(activations, 0)
        compare(selections, 0, "a swipe selects nothing")
    }

    function test_restingFingerLightsTheRow() {
        const touch = touchEvent(row)
        touch.press(0, row, 100, 24).commit()
        tryVerify(() => fill().a > 0, 150)
        touch.release(0, row, 100, 24).commit()
        compare(activations, 1)
        tryVerify(() => fill().a === 0, 400)
    }

    function test_quickTapStillShowsItsPress() {
        const touch = touchEvent(row)
        touch.press(0, row, 100, 24).commit()
        touch.release(0, row, 100, 24).commit()
        compare(activations, 1)
        verify(fill().a > 0)
        tryVerify(() => fill().a === 0, 400)
    }

    function test_controlOutsideAListShowsItsPressAtOnce() {
        const touch = touchEvent(still)
        touch.press(0, still, 20, 20).commit()
        compare(stillTap.showPressed, true)
        touch.release(0, still, 20, 20).commit()
    }

    // The remote's selection is where the next key acts. A finger has none.
    function test_selectionBelongsToKeysAndMouse() {
        compare(row.selectionShown, false)
        Metrics.keyboardFocusActive = true
        compare(row.selectionShown, true)
    }
}
