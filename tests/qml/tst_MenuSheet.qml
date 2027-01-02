import QtQuick
import QtTest
import "../../qml/primitives" as Primitives
import "../../qml/shell" as Shell
import "../../qml/theme"

// On a phone a menu is a sheet at the bottom edge that a finger can throw
// away. Anywhere else it is the popup it always was.
TestCase {
    id: testCase
    name: "MenuSheet"
    visible: true
    when: windowShown
    width: 400
    height: 800

    property int accepted: 0
    property int dismissals: 0
    property int pickerDismissals: 0
    property int rows: 5

    property int backs: 0

    // As in the app: the key router fills the window's root item.
    FocusScope {
        id: windowRoot
        parent: testCase.Window.window ? testCase.Window.window.contentItem : null
        width: testCase.width
        height: testCase.height
        focus: true

        Shell.KeyRouter {
            id: app
            anchors.fill: parent
            backHandler: () => {
                testCase.backs++
                return true
            }

            FocusScope {
                id: page
                x: 0
                y: 0
                width: 400
                height: 600

                Primitives.LazyMenuPanel {
                    id: picker
                    anchors.right: parent.right
                    onDismissed: ++testCase.pickerDismissals
                    width: Metrics.menuPanelWidth(page.width, 320)
                    model: [
                        {
                            label: "First"
                        },
                        {
                            label: "Second"
                        }
                    ]
                }

                Primitives.PopupMenuPanel {
                    id: panel
                    x: 100
                    y: 60
                    width: 220
                    openHeight: Math.min(400, testCase.rows * 50)
                    scroller: list
                    onSheetDismissed: {
                        testCase.dismissals++
                        open = false
                    }

                    Primitives.MenuListView {
                        id: list
                        anchors.fill: parent
                        model: testCase.rows
                        delegate: Primitives.MenuRow {
                            required property int index
                            width: ListView.view.width
                            rowHeight: 50
                            label: "Row " + index
                            onActivated: testCase.accepted++
                        }
                    }
                }
            }
        }
    }

    function init() {
        Metrics.mobileLayout = true
        Metrics.coarsePointer = true
        Metrics.keyboardFocusActive = false
        Metrics.viewportWidth = 400
        Metrics.viewportHeight = 800
        rows = 5
        accepted = 0
        dismissals = 0
        pickerDismissals = 0
        panel.open = false
    }

    function cleanup() {
        picker.open = false
        panel.open = false
    }

    function cleanupTestCase() {
        Metrics.mobileLayout = false
        Metrics.coarsePointer = false
        Metrics.keyboardFocusActive = true
    }

    function show() {
        panel.open = true
        tryCompare(panel, "sheetOffset", 0, 1000)
    }

    function drag(fromY, toY, step) {
        const touch = touchEvent(testCase)
        const direction = toY > fromY ? 1 : -1
        touch.press(0, testCase, 200, fromY).commit()
        for (let y = fromY; (toY - y) * direction > 0; y += step * direction) {
            wait(16)
            touch.move(0, testCase, 200, y).commit()
        }
        touch.release(0, testCase, 200, toY).commit()
    }

    function test_holdStaysOnLastEnabledRow() {
        picker.open = true
        tryVerify(() => picker.menuList && picker.menuList.count === 2)
        const list = picker.menuList
        let edges = 0
        list.edgeDown.connect(() => ++edges)
        list.edgeUp.connect(() => ++edges)
        for (const key of [Qt.Key_Down, Qt.Key_Up]) {
            const before = edges
            list.routeKey(key, "press", true)
            list.routeKey(key, "press", true)
            compare(list.currentIndex, key === Qt.Key_Down ? 1 : 0)
            compare(edges, before)
            list.routeKey(key, "press", false)
            compare(edges, before + 1)
        }
    }

    function test_lazyMenuFillsSheetHost() {
        verify(picker.width < app.width)
        picker.open = true
        tryVerify(() => picker.item && picker.item.parent === app)
        tryCompare(picker.item, "width", app.width)
        tryCompare(picker.item, "x", 0)
        tryVerify(() => picker.menuList.width > picker.width)
        tryVerify(() => picker.menuList.currentItem && picker.menuList.currentItem.width === picker.menuList.width)
    }

    // Turned or unfolded with a menu open: a popup again, in its own place and width.
    function test_lazyMenuLeavesTheSheetHost() {
        picker.open = true
        tryVerify(() => picker.item && picker.item.parent === app)
        const wide = Metrics.viewportWidth
        try {
            Metrics.viewportWidth = 4000
            tryVerify(() => !Metrics.sheetMenus && picker.item.parent !== app)
            compare(picker.item.width, picker.width)
            compare(picker.item.mapToItem(picker, 0, 0).x, 0)
        } finally {
            Metrics.viewportWidth = wide
        }
        tryVerify(() => picker.item.parent === app)
        tryCompare(picker.item, "width", app.width)
        verify(picker.menuList.back())
        compare(pickerDismissals, 1)
    }

    function test_risesFromTheBottomEdge() {
        show()
        const top = panel.mapToItem(testCase, 0, 0)
        compare(Math.round(top.y + panel.height), testCase.height)
        compare(panel.width, testCase.width)
        verify(findChild(testCase, "menuSheetScrim").visible)
        panel.open = false
        compare(panel.parent, page)
        compare(panel.x, 100)
        compare(panel.width, 220)
    }

    // A press on a key while the sheet is up puts the focus on one of its
    // rows. Back has to reach the app then, and after the sheet has gone.
    function test_backStillReachesTheAppAfterAKey() {
        app.forceActiveFocus()
        show()
        list.itemAtIndex(2).forceActiveFocus()
        backs = 0
        keyClick(Qt.Key_Back)
        compare(backs, 1, "with the sheet up")
        panel.open = false
        keyClick(Qt.Key_Back)
        compare(backs, 2, "and once it is away")
    }

    function test_dragDownPutsItAway() {
        show()
        const top = panel.mapToItem(testCase, 0, 0).y
        drag(top + 60, 790, 14)
        tryCompare(testCase, "dismissals", 1, 1000)
        compare(accepted, 0, "the row under the finger is not chosen")
    }

    function test_shortPullSpringsBack() {
        show()
        const top = panel.mapToItem(testCase, 0, 0).y
        const touch = touchEvent(testCase)
        touch.press(0, testCase, 200, top + 60).commit()
        for (let y = top + 60; y <= top + 100; y += 4) {
            wait(16)
            touch.move(0, testCase, 200, y).commit()
        }
        verify(panel.sheetOffset > 10, "it follows the finger")
        for (let i = 0; i < 12; ++i) {
            wait(16)
            touch.move(0, testCase, 200, top + 100 - i).commit()
        }
        touch.release(0, testCase, 200, top + 89).commit()
        tryCompare(panel, "sheetOffset", 0, 1000)
        compare(dismissals, 0)
        compare(panel.open, true)
    }

    function test_longListScrollsBeforeTheSheetMoves() {
        rows = 60
        show()
        list.contentY = 500
        drag(500, 620, 12)
        verify(list.contentY < 500, "the list took the drag")
        compare(panel.sheetOffset, 0)
        compare(dismissals, 0)
    }

    function test_tapsStillChoose() {
        show()
        const top = panel.mapToItem(testCase, 0, 0).y
        const touch = touchEvent(testCase)
        touch.press(0, testCase, 200, top + 70).commit()
        wait(20)
        touch.release(0, testCase, 200, top + 70).commit()
        compare(accepted, 1)
        touch.press(0, testCase, 200, 60).commit()
        wait(20)
        touch.release(0, testCase, 200, 60).commit()
        compare(dismissals, 1, "a tap on the dimmed app closes it")
    }

    function test_scrimWaitsForTheOpeningFinger() {
        panel.dismissArmed = false
        show()
        mouseClick(testCase, 200, 60)
        compare(dismissals, 0)
        panel.dismissArmed = true
        mouseClick(testCase, 200, 60)
        compare(dismissals, 1)
    }

    function test_popupElsewhere_data() {
        return [
                    {
                        tag: "remote and mouse",
                        mobile: false,
                        width: 400
                    },
                    {
                        tag: "unfolded",
                        mobile: true,
                        width: 1047
                    }
                ]
    }

    function test_popupElsewhere(data) {
        Metrics.mobileLayout = data.mobile
        Metrics.viewportWidth = data.width
        panel.open = true
        compare(panel.parent, page)
        compare(panel.x, 100)
        compare(panel.y, 60)
        compare(panel.height, 250)
        compare(findChild(testCase, "menuSheetScrim").visible, false)
        compare(findChild(panel, "menuSheetHandle").visible, false)
    }
}
