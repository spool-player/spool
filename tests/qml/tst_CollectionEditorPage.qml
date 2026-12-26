pragma ComponentBehavior: Bound

import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/theme" as Theme
import "SurfaceTestUtils.js" as Utils

TestCase {
    id: testCase
    name: "CollectionEditorPage"
    width: 320
    height: 540
    visible: true
    when: windowShown

    property var page
    Item {
        id: focusTarget
    }
    QtObject {
        id: router
        property string route: "collectionEditor"
        property var args: ({
                                containerId: "fixture",
                                title: "Fixture playlist"
                            })
        property int pops: 0
        function pop(fallback) {
            ++pops
            route = "itemDetails"
            return true
        }
    }
    QtObject {
        id: editor
        property string containerId: ""
        property string title: ""
        property string problem: ""
        property bool busy: false
        property bool movable: true
        property bool removable: true
        property bool hasMore: true
        property var entries: []
        property string selectedEntryId: ""
        readonly property int selectedIndex: entries.findIndex(entry => entry.entryId === selectedEntryId)
        property var removed: []
        property int pageRequests: 0
        signal entriesUpdated(bool reset)
        signal changed

        function open(id, name) {
            containerId = id
            title = name
            entries = Array.from({
                                     length: 24
                                 }, (_, index) => ({
                                     entryId: String(index),
                                     title: "Entry " + (index + 1)
                                 }))
            entriesUpdated(true)
            selectEntry(entries[0].entryId)
        }
        function close() {
            containerId = ""
            selectedEntryId = ""
            entries = []
            entriesUpdated(true)
            changed()
        }
        function selectEntry(id) {
            selectedEntryId = id
            changed()
        }
        function removeEntry(id) {
            removed = removed.concat(id)
            busy = true
            changed()
        }
        function requestNextPage() {
            ++pageRequests
            busy = true
            changed()
        }
    }
    Component {
        id: pageComponent
        Pages.CollectionEditorPage {
            anchors.fill: parent
            visible: router.route === "collectionEditor"
        }
    }

    function initTestCase() {
        SurfaceFixture.install("Router", router)
        SurfaceFixture.install("CollectionEditing", editor)
        Theme.Metrics.viewportWidth = width
        Theme.Metrics.viewportHeight = height
        Theme.Metrics.baselinePx = 720
        Theme.Metrics.mobileLayout = true
        Theme.Metrics.coarsePointer = true
        Theme.Metrics.keyboardFocusActive = false
    }
    function init() {
        failOnWarning(/.*/)
        editor.containerId = ""
        editor.busy = false
        editor.removed = []
        editor.pageRequests = 0
        router.route = "collectionEditor"
        router.pops = 0
        page = createTemporaryObject(pageComponent, testCase)
        verify(page)
        tryVerify(() => Utils.list(page).itemAtIndex(1) !== null)
        focusTarget.forceActiveFocus()
    }
    function tap(item) {
        verify(item && item.visible)
        const x = Math.round(item.width / 2)
        const y = Math.round(item.height / 2)
        const touch = touchEvent(item)
        touch.press(0, item, x, y).commit()
        touch.release(0, item, x, y).commit()
    }
    function test_touchSelectRemoveAndBack() {
        const list = Utils.list(page)
        tap(list.itemAtIndex(1))
        compare(editor.selectedEntryId, "1")
        compare(list.itemAtIndex(1).selectionShown, true, "a finger sees what the buttons act on")
        compare(list.itemAtIndex(0).selectionShown, false)
        compare(focusTarget.activeFocus, true)
        verify(!Utils.find(page, item => item.text && item.text.includes("Use Up and Down")))

        const remove = Utils.find(page, item => item.label === "Remove")
        tap(remove)
        compare(editor.removed, ["1"])
        tap(remove)
        compare(editor.removed, ["1"], "a second tap during a mutation is ignored")
        compare(focusTarget.activeFocus, true)

        const back = Utils.find(page, item => item.accessibleName === "Back")
        verify(back, "the phone layout provides a Back button")
        tap(back)
        compare(router.pops, 1)
        compare(editor.containerId, "")
    }
    function test_emptyingWhileRowsIncubate() {
        // Rows entering the cache buffer are incubated asynchronously. Emptying
        // the list (Back, or a failed reload) and leaving the page before that
        // finishes must not make the view cancel a row that no longer exists.
        // The page is destroyed with this test, before any incubation can run.
        const list = Utils.list(page)
        verify(waitForPolish(page.Window.window))
        const row = list.itemAtIndex(0).height
        const pending = Math.floor((list.height + list.cacheBuffer) / row) + 1
        tryVerify(() => list.itemAtIndex(pending - 1) !== null, 5000, "the cache buffer is filled")
        verify(list.itemAtIndex(pending) === null)
        // Less than a row: nothing new comes into view, one row enters the buffer.
        const step = pending * row - list.height - list.cacheBuffer + 1
        verify(step > 0 && step < row)
        list.contentY = list.originY + step
        verify(list.itemAtIndex(pending) === null, "row " + pending + " is still incubating")
        editor.close()
        list.forceLayout()
        compare(list.count, 0)
    }
    function test_actionsAreReadableAtPhoneWidth() {
        for (const name of ["Move up", "Move down", "Remove", "Refresh"]) {
            const action = Utils.find(page, item => item.label === name)
            verify(action)
            verify(action.width >= Theme.Metrics.touchTargetPx && action.height >= Theme.Metrics.touchTargetPx, name)
            const label = Utils.text(action, name)
            verify(label && !label.truncated, name + " fits without truncation")
        }
    }
    function test_touchPaginationKeepsScrollPosition() {
        const list = Utils.list(page)
        verify(waitForPolish(page.Window.window))
        list.positionViewAtEnd()
        verify(waitForPolish(page.Window.window))
        const footer = list.footerItem
        const offset = list.contentY - list.originY
        tap(footer)
        compare(editor.pageRequests, 1)
        compare(editor.selectedEntryId, "0")
        verify(waitForPolish(page.Window.window))
        const top = footer.mapToItem(list, 0, 0).y
        verify(top >= 0 && top + footer.height <= list.height + 1, "loading keeps the tapped footer in view")
        tap(footer)
        compare(editor.pageRequests, 1)

        editor.entries = editor.entries.concat({
                                                   entryId: "24",
                                                   title: "Entry 25"
                                               })
        editor.entriesUpdated(false)
        editor.busy = false
        editor.changed()
        tryCompare(list, "count", 25)
        verify(waitForPolish(page.Window.window))
        verify(list.contentY - list.originY >= offset - 1, "loading more rows preserves the user's scroll position ("
               + offset + " → " + (list.contentY - list.originY) + ")")
        compare(editor.selectedEntryId, "0")
    }
}
