import QtQuick
import QtTest
import Spool

TestCase {
    id: testCase
    name: "OptionPickerInput"
    width: 1280
    height: 720
    visible: true
    when: windowShown
    property int underlayClicks: 0

    KeyRouter {
        id: stage
        anchors.fill: parent
        trackDesktopPointer: true
        activeTarget: picker
    }

    MouseArea {
        parent: stage
        anchors.fill: parent
        onClicked: testCase.underlayClicks++
    }

    Rectangle {
        id: pickerAnchor
        parent: stage
        x: 200
        y: 120
        width: 360
        height: 60
    }

    OptionPickerDialog {
        id: picker
        parent: stage
        visible: true
        options: ["First", "Second", "Third"]
        currentIndex: 0
        anchorItem: pickerAnchor
    }

    SignalSpy {
        id: selectedSpy
        target: picker
        signalName: "selected"
    }

    function init() {
        selectedSpy.clear()
        underlayClicks = 0
        picker.visible = false
        picker.options = ["First", "Second", "Third"]
        picker.currentIndex = 0
        picker.anchorItem = pickerAnchor
        pickerAnchor.width = 360
        stage.anchors.rightMargin = 0
        picker.visible = true
        tryVerify(() => picker.placementReady && findChild(picker, "optionPickerList").itemAtIndex(2))
    }

    function test_directionMovesOnPressOnly() {
        verify(picker.routeKey(Qt.Key_Down, "press", false))
        compare(picker.currentIndex, 0)
        compare(selectedSpy.count, 0)
        verify(picker.routeKey(Qt.Key_Down, "release", false))
        compare(picker.currentIndex, 0)
        compare(selectedSpy.count, 0)
        verify(picker.routeKey(Qt.Key_Select, "press", false))
        compare(selectedSpy.count, 0)
        verify(picker.routeKey(Qt.Key_Select, "release", false))
        compare(selectedSpy.count, 0)
        picker.activate()
        compare(selectedSpy.count, 1)
        compare(selectedSpy.signalArguments[0][0], 1)
    }

    // A window that is resized, an entry that comes or goes: the menu that is
    // open keeps the row the keys went to. Only opening it starts anew.
    function test_openMenuKeepsItsRow() {
        const list = findChild(picker, "optionPickerList")
        const settled = row => {
            tryVerify(() => picker.placementReady && list.activeFocus)
            compare(list.currentIndex, row)
        }
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        settled(2)
        stage.anchors.rightMargin = 300
        settled(2)
        picker.anchorItem = stage
        settled(2)
        picker.options = ["New", "First", "Second", "Third"]
        settled(3)
        keyClick(Qt.Key_Return)
        compare(selectedSpy.signalArguments[0][0], 3)
        picker.options = ["First", "Second"]
        settled(1)
        picker.visible = false
        picker.visible = true
        settled(0)
    }

    function test_emptyMenuCannotActivate() {
        const list = findChild(picker, "optionPickerList")
        picker.options = []
        compare(list.currentIndex, -1)
        picker.activate()
        compare(selectedSpy.count, 0)
        picker.options = ["Again"]
        compare(list.currentIndex, 0)
    }

    function test_wideAnchorMakesLongOptionsReadable() {
        pickerAnchor.width = 680
        verify(picker.panelWidth >= 520)
    }

    // A mouse lies wherever it was left, and a menu may open right under it. The
    // row there is hovered with the next frame, so between any two key presses.
    function test_restingPointerLeavesTheKeysTheirRow() {
        const list = findChild(picker, "optionPickerList")
        const under = list.itemAtIndex(1)
        const background = findChild(under, "menuRowBackground")
        const spot = under.mapToItem(testCase, under.width / 2, under.height / 2)
        // Leave the second row selected. Its background already has colour
        // before the next opening has chosen a row.
        list.currentIndex = 1
        picker.visible = false
        stage.forceActiveFocus()
        mouseMove(testCase, 20, 20)
        mouseMove(testCase, spot.x, spot.y)
        tryCompare(picker.metrics, "pointerActive", true)
        keyClick(Qt.Key_Menu)
        compare(picker.metrics.pointerActive, false)
        picker.visible = true
        tryVerify(() => picker.placementReady && list.activeFocus)
        tryVerify(() => background.color.a > 0, 5000, "the row that opened under the mouse is hovered")
        // The window can lose and regain hover without the mouse moving.
        mouseMove(testCase, -10, -10)
        mouseMove(testCase, spot.x, spot.y)
        compare(list.currentIndex, 0, "a mouse at rest takes no row from the keys")
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Return)
        compare(selectedSpy.count, 1)
        compare(selectedSpy.signalArguments[0][0], 2)
        mouseMove(testCase, -10, -10)
        mouseMove(testCase, spot.x + 8, spot.y)
        tryCompare(list, "currentIndex", 1, 5000, "a mouse that moves takes the row it is on")
    }

    function test_pointerSelectionDoesNotClickThrough() {
        const list = findChild(picker, "optionPickerList")
        verify(list)
        const point = list.mapToItem(testCase, list.width / 2, picker.rowHeight / 2)
        mouseClick(testCase, point.x, point.y, Qt.LeftButton)
        compare(selectedSpy.count, 1)
        compare(selectedSpy.signalArguments[0][0], 0)
        compare(underlayClicks, 0)
    }
}
