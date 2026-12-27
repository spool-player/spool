pragma ComponentBehavior: Bound

import QtQuick
import QtTest
import Spool
import "ViewIncubation.js" as Incubation

TestCase {
    id: testCase
    name: "WatchHistoryPage"
    width: 960
    height: 640
    visible: true
    when: windowShown

    property var played: []
    property int navigationRequests: 0
    property var nav: ({
                           focusNavBar: () => testCase.navigationRequests++
                       })

    readonly property var page: routeHost.activeItem

    KeyRouter {
        id: keys
        anchors.fill: parent
        activeTarget: testCase.page

        RouteStack {
            id: routeHost
            anchors.fill: parent
            route: "watchHistory"
            shell: testCase.nav
        }
    }

    Connections {
        target: App
        function onHistoryPlayRequested(accountId, itemId) {
            testCase.played.push([accountId, itemId])
        }
    }

    function control(name) {
        const item = findChild(page, name)
        verify(item !== null, name)
        return item
    }

    function init() {
        failOnWarning(/.*/)
        App.seed()
        tryCompare(routeHost, "activeRoute", "watchHistory")
        played = []
        navigationRequests = 0
        keys.width = 1100
        page.forceActiveFocus()
        page.focusEntry()
        tryCompare(control("historyList"), "count", 2)
        tryVerify(() => control("historyList").currentItem !== null)
    }

    function openFirstOptions() {
        keyClick(Qt.Key_Down)
        tryCompare(control("historyList"), "activeFocus", true)
        keyClick(Qt.Key_Right)
        tryCompare(control("historyActions0"), "activeFocus", true)
        keyClick(Qt.Key_Select)
        tryCompare(page, "modalVisible", true)
        tryVerify(() => {
            const list = findChild(page, "optionPickerList")
            return list && list.activeFocus
        })
    }

    function test_arrowsFilterAndResumeWithBothOpaqueIds() {
        tryCompare(control("historyFilter0"), "activeFocus", true)
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Return)
        compare(page.historyModel.filter, 1)
        tryCompare(control("historyList"), "count", 1)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Select)
        compare(played, [["profile:a", "f00dbeef:episode:1"]])
        keyClick(Qt.Key_Up)
        tryCompare(control("historyFilter1"), "activeFocus", true)
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Space)
        compare(page.historyModel.filter, 2)
        tryCompare(control("historyList"), "count", 1)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Return)
        compare(played, [["profile:a", "f00dbeef:episode:1"], ["profile:b", "c0ffee00:电影:2"]])
    }

    function test_optionsBackAndRemove() {
        openFirstOptions()
        compare(page.optionActions.slice(0, 2).map(o => o.label), ["Mark watched", "Clear progress"])
        keyClick(Qt.Key_Back)
        tryCompare(page, "modalVisible", false)
        tryCompare(control("historyList"), "activeFocus", true)
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Select)
        tryVerify(() => findChild(page, "optionPickerList")?.activeFocus === true)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Return)
        tryCompare(page, "modalVisible", false)
        tryCompare(control("historyList"), "count", 1)
        tryCompare(control("historyList"), "activeFocus", true)
        keyClick(Qt.Key_Return)
        compare(played, [["profile:b", "c0ffee00:电影:2"]])
    }

    function test_markCompletedThenUnwatched() {
        openFirstOptions()
        keyClick(Qt.Key_Select)
        tryCompare(page, "modalVisible", false)
        tryVerify(() => control("historyList").currentItem?.historyCompleted === true)
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Select)
        tryVerify(() => findChild(page, "optionPickerList")?.activeFocus === true)
        keyClick(Qt.Key_Select)
        tryVerify(() => control("historyList").currentItem?.historyCompleted === false)
        compare(control("historyList").currentItem.historyResume, 0)
    }

    function test_clearOnlyCurrentAccount() {
        openFirstOptions()
        for (let i = 0; i < 3; ++i)
            keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Return)
        tryVerify(() => page.clearTarget?.accountId === "profile:a")
        // Confirmations start on Cancel and never delete on the opening key.
        tryCompare(control("historyList"), "count", 2)
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Return)
        tryCompare(page, "modalVisible", false)
        tryCompare(control("historyList"), "count", 1)
        keyClick(Qt.Key_Return)
        compare(played, [["profile:b", "c0ffee00:电影:2"]])
    }

    function test_clearAllAndRecoverFromEmpty() {
        keyClick(Qt.Key_Up)
        tryCompare(control("clearHistory"), "activeFocus", true)
        keyClick(Qt.Key_Return)
        tryCompare(page, "modalVisible", true)
        keyClick(Qt.Key_Return)
        tryCompare(page, "modalVisible", false)
        tryCompare(control("historyList"), "count", 2)
        keyClick(Qt.Key_Return)
        tryCompare(page, "modalVisible", true)
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Return)
        tryCompare(control("historyList"), "count", 0)
        tryCompare(control("historyEmpty"), "visible", true)
        tryCompare(control("historyFilter0"), "activeFocus", true)
        // Nothing is left to clear, so the button is dimmed and passed over.
        verify(!control("clearHistory").enabled)
        compare(control("clearHistory").iconColor, Theme.textDisabled)
        keyClick(Qt.Key_Up)
        tryCompare(control("pageBack"), "activeFocus", true)
        keyClick(Qt.Key_Up)
        compare(navigationRequests, 1)
        compare(played.length, 0)
    }

    function test_routeAndTabTraversal() {
        compare(routeHost.pageKey("watchHistory"), "watchHistory")
        verify(String(routeHost.pageSource("watchHistory")).endsWith("/pages/WatchHistoryPage.qml"))
        tryCompare(control("historyFilter0"), "activeFocus", true)
        keyClick(Qt.Key_Tab)
        tryCompare(control("historyFilter1"), "activeFocus", true)
        keyClick(Qt.Key_Tab)
        tryCompare(control("historyFilter2"), "activeFocus", true)
        keyClick(Qt.Key_Backtab, Qt.ShiftModifier)
        tryCompare(control("historyFilter1"), "activeFocus", true)
    }

    function test_modelChangeDismissesStaleMenu() {
        openFirstOptions()
        App.watchHistory.clearAccount("profile:a")
        tryCompare(page, "modalVisible", false)
        verify(page.optionTarget === null)
        tryCompare(control("historyList"), "activeFocus", true)
        tryCompare(control("historyList"), "count", 1)
    }

    // Filtering or clearing the list while a buffer row is still incubating
    // must not make the view cancel a row that no longer exists.
    function test_filterWhileRowsIncubate() {
        App.seedMany(40, 2)
        const list = control("historyList")
        tryCompare(list, "count", 40)
        Incubation.startBufferIncubation(testCase, list)
        page.historyModel.filter = 1
        // In progress
        list.forceLayout()
        compare(list.count, 2)
    }

    function test_clearAllWhileRowsIncubate() {
        App.seedMany(40, 2)
        const list = control("historyList")
        tryCompare(list, "count", 40)
        Incubation.startBufferIncubation(testCase, list)
        page.historyModel.clearAll()
        list.forceLayout()
        compare(list.count, 0)
        tryCompare(control("historyEmpty"), "visible", true)
    }

    function test_smallViewportAndPointer() {
        keys.width = 360
        const list = control("historyList")
        verify(list.width > 0)
        list.forceLayout()
        verify(waitForPolish(page.Window.window))
        const first = list.currentItem
        mouseClick(first, 60, first.height / 2)
        compare(played, [["profile:a", "f00dbeef:episode:1"]])
        const button = control("historyActions0")
        tryVerify(() => button.width > 0 && button.height > 0)
        verify(waitForPolish(page.Window.window))
        mouseClick(button, button.width / 2, button.height / 2)
        tryCompare(page, "modalVisible", true)
        keyClick(Qt.Key_Escape)
        tryCompare(page, "modalVisible", false)
    }
}
