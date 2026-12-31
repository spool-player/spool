import QtQuick
import QtTest
import Spool
import "../../qml/pages" as Pages
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule
import "SurfaceTestUtils.js" as Utils
import "ViewIncubation.js" as Incubation

TestCase {
    id: testCase
    name: "PlayerQueuePanel"
    width: 960
    height: 640
    visible: true
    when: windowShown
    property var panel
    property var list

    Item {
        id: returnFocus
    }
    TestScreenshot {
        id: screenshot
    }
    Component {
        id: framedPanelComponent
        Rectangle {
            property alias queuePanel: innerPanel
            color: "#141820"
            Pages.PlayerQueuePanel {
                id: innerPanel
                anchors.fill: parent
                overlay: overlayFixture
            }
        }
    }
    QtObject {
        id: overlayFixture
        property bool syncPlayActive: false
        readonly property bool shuffleAvailable: PlayQueue.count > 1 && !syncPlayActive
        function dp(value) {
            return value
        }
        function formatTime(value) {
            return String(value)
        }
    }
    QtObject {
        id: app
        signal jumped(int row)
        signal removed(int row)
        signal committed(int origin, int count, int target)
        function playQueueItem(row) {
            PlayQueue.playAt(row)
            jumped(row)
        }
        function removeQueueItem(row) {
            if (!overlayFixture.syncPlayActive)
                PlayQueue.removeItem(row)
            removed(row)
        }
        function previewQueueMoveRange(from, count, to) {
            return PlayQueue.moveRange(from, count, to)
        }
        function commitQueueMoveRange(from, count, to) {
            committed(from, count, to)
        }
    }
    Component {
        id: panelComponent
        Pages.PlayerQueuePanel {
            width: testCase.width
            height: testCase.height
            overlay: overlayFixture
            onDismissed: {
                visible = false
                returnFocus.forceActiveFocus()
            }
        }
    }
    SignalSpy {
        id: jumpSpy
        target: app
        signalName: "jumped"
    }
    SignalSpy {
        id: removeSpy
        target: app
        signalName: "removed"
    }
    SignalSpy {
        id: commitSpy
        target: app
        signalName: "committed"
    }
    SignalSpy {
        id: dismissSpy
        signalName: "dismissed"
    }

    function initTestCase() {
        SurfaceFixture.install("App", app)
    }
    function init() {
        overlayFixture.syncPlayActive = false
        ThemeModule.Metrics.keyboardFocusActive = true
        ThemeModule.Theme.reducedMotion = true
        SurfaceFixture.resetQueue()
        jumpSpy.clear()
        removeSpy.clear()
        commitSpy.clear()
        dismissSpy.clear()
        panel = createTemporaryObject(panelComponent, testCase)
        verify(panel)
        list = Utils.list(panel)
        verify(list)
        tryCompare(list, "count", 4)
        panel.focusRow(0)
        tryVerify(() => list.currentItem !== null && list.activeFocus)
        dismissSpy.target = panel
    }

    // Clearing the queue while an outline row is still incubating must not
    // make the panel cancel a row that no longer exists.
    function test_clearWhileRowsIncubate() {
        failOnWarning(/DelegateModel/)
        SurfaceFixture.resetQueue(false, 40)
        tryCompare(list, "count", 40)
        Incubation.startBufferIncubation(testCase, list)
        PlayQueue.clear()
        list.forceLayout()
        compare(list.count, 0)
    }

    Component {
        id: keyComponent
        Shell.KeyRouter {}
    }

    function test_heldOkCannotJumpToReplacement() {
        const keys = createTemporaryObject(keyComponent, testCase, {
                                               activeTarget: panel
                                           })
        panel.focusRow(1)
        keys.pressAccept(Qt.Key_Return, false)
        PlayQueue.removeItem(1)
        tryCompare(list, "count", 3)
        keys.releaseAccept(Qt.Key_Return, false)
        compare(jumpSpy.count, 0)
    }

    function test_renderJumpAndRemove() {
        compare(list.currentItem.title, "Queue item 1")
        verify(list.currentItem.current)
        verify(Utils.text(list.currentItem, "Queue item 1"))
        verify(panel.routeKey(Qt.Key_Down, "press", false))
        compare(list.currentIndex, 1)
        panel.activate()
        compare(jumpSpy.signalArguments[0][0], 1)
        compare(PlayQueue.currentIndex, 1)
        tryVerify(() => list.currentItem.current)
        const row = list.currentItem
        list.forceLayout()
        verify(waitForPolish(panel.Window.window))
        mouseMove(row, row.width / 2, row.height / 2)
        const remove = Utils.find(row, item => item.accessibleName === "Remove from queue")
        verify(remove)
        tryVerify(() => remove.visible)
        mouseClick(remove, remove.width / 2, remove.height / 2)
        compare(removeSpy.signalArguments[0][0], 1)
        tryCompare(list, "count", 3)
        compare(PlayQueue.get(1).movieId, "fixture-2")
        verify(list.activeFocus)
    }

    function test_reorderCommitPreservesItemAndFocus() {
        panel.focusRow(1)
        verify(panel.longPress())
        compare(panel.grabbedCount, 1)
        verify(panel.routeKey(Qt.Key_Down, "press", false))
        compare(PlayQueue.get(2).movieId, "fixture-1")
        compare(list.currentIndex, 2)
        panel.activate()
        compare(Array.from(commitSpy.signalArguments[0]), [1, 1, 2])
        verify(!panel.reordering)
        compare(list.currentIndex, 2)
        verify(list.activeFocus)
        compare(jumpSpy.count, 0)
    }

    function test_backCancelsPreviewBeforeDismissing() {
        panel.focusRow(1)
        verify(panel.longPress())
        panel.routeKey(Qt.Key_Down, "press", false)
        verify(panel.back())
        compare(PlayQueue.get(1).movieId, "fixture-1")
        compare(list.currentIndex, 1)
        verify(list.activeFocus)
        compare(dismissSpy.count, 0)
        compare(commitSpy.count, 0)
        verify(panel.back())
        compare(dismissSpy.count, 1)
        verify(returnFocus.activeFocus)
    }

    function test_escapeAndRemoteBack_data() {
        return [
                    {
                        tag: "escape",
                        key: Qt.Key_Escape
                    },
                    {
                        tag: "remote",
                        key: Qt.Key_Back
                    }
                ]
    }
    function test_escapeAndRemoteBack(data) {
        // A repeated Back must not close a sheet opened by the same hold.
        panel.routeKey(data.key, "press", true)
        compare(dismissSpy.count, 0)
        verify(panel.routeKey(data.key, "press", false))
        compare(dismissSpy.count, 1)
        verify(returnFocus.activeFocus)
    }

    function test_addButtonAndUpRestoreLastRow() {
        panel.focusRow(3)
        panel.routeKey(Qt.Key_Down, "press", false)
        const add = Utils.find(panel, item => item.text === "Add to queue" && item.clicked !== undefined)
        verify(add)
        verify(add.activeFocus)
        keyClick(Qt.Key_Up)
        tryVerify(() => list.activeFocus)
        compare(list.currentIndex, 3)
    }

    function test_episodeSecondLineShowsSeries() {
        SurfaceFixture.resetQueue(true, 1)
        tryCompare(list, "count", 1)
        panel.focusRow(0)
        tryVerify(() => list.currentItem && Utils.text(list.currentItem, "S01E01 · Queue item 1") !== null)
        verify(Utils.text(list.currentItem, "Fixture series"))
    }

    function test_foldedGroupUsesSourceIndices() {
        SurfaceFixture.resetQueue(true)
        tryVerify(() => list.count < PlayQueue.count)
        const group = PlayQueue.outline.rowForSourceRow(8)
        list.currentIndex = group
        tryVerify(() => list.currentItem && list.currentItem.folded)
        panel.activate()
        compare(jumpSpy.count, 0)
        tryCompare(list, "count", 9)
        compare(list.currentIndex, group)
        verify(list.activeFocus)
        panel.focusRow(8)
        panel.activate()
        compare(jumpSpy.signalArguments[0][0], 8)
    }

    function test_foldedGroupReorderMovesWholeBlockAndCancels() {
        SurfaceFixture.resetQueue(true)
        tryVerify(() => list.count < PlayQueue.count)
        const group = PlayQueue.outline.rowForSourceRow(8)
        list.currentIndex = group
        tryVerify(() => list.currentItem && list.currentItem.folded)
        const span = panel.spanAt(group)
        verify(Number(span.count) > 1)
        verify(panel.longPress())
        compare(panel.grabbedCount, Number(span.count))
        panel.routeKey(Qt.Key_Up, "press", false)
        compare(PlayQueue.get(panel.grabbedRow).movieId, "fixture-" + span.first)
        verify(panel.back())
        for (let i = 0; i < PlayQueue.count; ++i)
            compare(PlayQueue.get(i).movieId, "fixture-" + i)
        compare(list.currentIndex, group)
        verify(list.activeFocus)
        compare(dismissSpy.count, 0)
        compare(commitSpy.count, 0)
    }

    function test_emptyQueueStillAllowsAddAndDismiss() {
        PlayQueue.clear()
        tryCompare(list, "count", 0)
        verify(!panel.longPress())
        panel.activate()
        compare(jumpSpy.count, 0)
        verify(Utils.text(panel, "Add to queue"))
        panel.back()
        compare(dismissSpy.count, 1)
    }

    function test_repeatAndShuffleKeepCurrentMarker_data() {
        return [
                    {
                        tag: "off",
                        mode: "RepeatNone",
                        shuffled: false
                    },
                    {
                        tag: "all-shuffled",
                        mode: "RepeatAll",
                        shuffled: true
                    },
                    {
                        tag: "one",
                        mode: "RepeatOne",
                        shuffled: false
                    }
                ]
    }
    function test_repeatAndShuffleKeepCurrentMarker(data) {
        // The sheet displays source order and the current marker; repeat is
        // selected in playback settings, not in this sheet.
        PlayQueue.repeatMode = data.mode
        PlayQueue.shuffled = data.shuffled
        panel.focusRow(PlayQueue.currentIndex)
        tryVerify(() => list.currentItem && list.currentItem.current)
        compare(list.currentItem.title, "Queue item 1")
        compare(PlayQueue.repeatMode, data.mode)
        compare(PlayQueue.shuffled, data.shuffled)
        verify(list.activeFocus)
    }

    function test_remoteRightThenOkRemovesWithoutPointer() {
        const previousTv = Platform.isTV
        Platform.isTV = true
        try {
            panel.focusRow(1)
            tryVerify(() => list.currentItem !== null && !list.currentItem.pointerEnabled)
            const row = list.currentItem
            PlayQueue.shuffled = true
            const shuffle = findChild(panel, "queueShuffleButton")
            const remove = Utils.find(row, item => item.accessibleName === "Remove from queue")
            verify(remove)
            verify(remove.visible)
            verify(panel.routeKey(Qt.Key_Right, "press", false))
            verify(row.removeFocused)
            compare(shuffle.background.border.width, 0, "shuffle state must not look like focus")
            compare(remove.background.border.width, ThemeModule.Theme.focusBorderWidth)
            verify(panel.routeKey(Qt.Key_Left, "press", false))
            verify(!row.removeFocused)
            compare(dismissSpy.count, 0)
            verify(panel.routeKey(Qt.Key_Right, "press", false))
            verify(row.removeFocused)
            panel.activate()
            compare(removeSpy.count, 1)
            compare(removeSpy.signalArguments[0][0], 1)
            tryCompare(list, "count", 3)
            compare(list.currentIndex, 1)
            verify(list.activeFocus)
            verify(!list.currentItem.removeFocused)
        } finally {
            Platform.isTV = previousTv
        }
    }

    function test_rowRingFitsTheList() {
        const row = list.currentItem
        verify(waitForPolish(row.Window.window))
        const ring = Utils.find(row, item => item.border && item.border.width > 0 && item.visible && item.width
                                             >= row.width)
        verify(ring)
        const left = ring.mapToItem(list, 0, 0).x
        verify(left >= 0 && left + ring.width <= list.width, "the list must not clip either side of the ring")
    }

    function test_touchRowsExposeRemoveWithoutHover() {
        const previousTouch = Platform.touchscreen
        Platform.touchscreen = true
        try {
            panel.focusRow(2)
            tryVerify(() => list.currentItem !== null && list.currentIndex === 2)
            const row = list.currentItem
            const remove = Utils.find(row, item => item.accessibleName === "Remove from queue")
            verify(remove)
            verify(remove.visible)
            // A stationary hold still selects the row without playing it.
            const otherRow = list.itemAtIndex(0)
            verify(otherRow)
            const otherRemove = Utils.find(otherRow, item => item.accessibleName === "Remove from queue")
            verify(otherRemove && otherRemove.visible, "touch users see Remove before selecting the row")
            mousePress(otherRow, otherRow.width / 2, otherRow.height / 2)
            tryCompare(list, "currentIndex", 0)
            mouseRelease(otherRow, otherRow.width / 2, otherRow.height / 2)
            compare(list.currentIndex, 0)
            compare(jumpSpy.count, 0)

            // Remove a different row directly without first jumping to it.
            mouseClick(remove, remove.width / 2, remove.height / 2)
            compare(jumpSpy.count, 0)
            compare(removeSpy.count, 1)
            compare(removeSpy.signalArguments[0][0], 2)
            tryCompare(list, "count", 3)
            compare(list.currentIndex, 2)
            verify(list.activeFocus)
        } finally {
            Platform.touchscreen = previousTouch
        }
    }

    function test_removeLastAndOnlyItemSettlesFocus() {
        panel.focusRow(3)
        tryVerify(() => list.currentIndex === 3)
        verify(panel.routeKey(Qt.Key_Right, "press", false))
        panel.activate()
        tryCompare(list, "count", 3)
        compare(list.currentIndex, 2)
        verify(list.activeFocus)

        // Remove down to empty: focus lands on Add to queue rather than getting lost.
        while (list.count > 0) {
            verify(panel.routeKey(Qt.Key_Right, "press", false))
            panel.activate()
        }
        tryCompare(list, "count", 0)
        const add = Utils.find(panel, item => item.text === "Add to queue" && item.clicked !== undefined)
        verify(add)
        verify(add.activeFocus)
    }

    function test_groupRefusalCannotMoveFocusAfterClosing() {
        overlayFixture.syncPlayActive = true
        panel.focusRow(2)
        panel.removeAtOutlineRow(2)
        panel.dismissed()
        tryVerify(() => returnFocus.activeFocus)
        compare(panel.pendingRemoval, null)
        panel.visible = true
        panel.focusRow(0)
        PlayQueue.removeItem(2)
        tryCompare(list, "count", 3)
        compare(list.currentIndex, 0)
    }

    function test_unrelatedGroupChangeCancelsRemovalFocus() {
        overlayFixture.syncPlayActive = true
        panel.focusRow(2)
        panel.removeAtOutlineRow(2)
        panel.focusRow(0)
        returnFocus.forceActiveFocus()
        PlayQueue.removeItem(3)
        tryCompare(list, "count", 3)
        waitForRendering(panel)
        verify(returnFocus.activeFocus)
        compare(list.currentIndex, 0)
    }

    function test_removePlayingAndGroupSessionUsesSamePath() {
        // Playing item (row 0) uses App.removeQueueItem and keeps focus on row 0.
        panel.focusRow(0)
        tryVerify(() => list.currentItem && list.currentItem.current)
        verify(panel.routeKey(Qt.Key_Right, "press", false))
        panel.activate()
        compare(removeSpy.count, 1)
        compare(removeSpy.signalArguments[0][0], 0)
        tryCompare(list, "count", 3)
        compare(list.currentIndex, 0)
        verify(list.activeFocus)

        // Group session delegates removal to App.removeQueueItem; when the group
        // broadcast removes the last row asynchronously, focus lands on the new last row.
        overlayFixture.syncPlayActive = true
        try {
            panel.focusRow(2)
            tryVerify(() => list.currentIndex === 2)
            verify(panel.routeKey(Qt.Key_Right, "press", false))
            panel.activate()
            compare(removeSpy.count, 2)
            compare(removeSpy.signalArguments[1][0], 2)
            compare(list.count, 3)
            PlayQueue.removeItem(2)
            tryCompare(list, "count", 2)
            compare(list.currentIndex, 1)
            verify(list.activeFocus)
        } finally {
            overlayFixture.syncPlayActive = false
        }
    }

    function test_shuffleHeaderButtonTogglesAndHidesForSingleOrGroup() {
        const shuffleBtn = Utils.find(panel, item => item.objectName === "queueShuffleButton")
        verify(shuffleBtn, "queue panel header exposes shuffle IconButton")
        verify(shuffleBtn.visible)
        verify(!shuffleBtn.selected)
        verify(!PlayQueue.shuffled)

        // Pointer/touch click toggles PlayQueue.shuffled.
        mouseClick(shuffleBtn, shuffleBtn.width / 2, shuffleBtn.height / 2)
        verify(PlayQueue.shuffled)
        verify(shuffleBtn.selected)

        // Remote: Up from row 0 focuses shuffle button, OK toggles, Down returns to list.
        panel.focusRow(0)
        tryVerify(() => list.activeFocus && list.currentIndex === 0)
        verify(panel.routeKey(Qt.Key_Up, "press", false))
        verify(shuffleBtn.activeFocus)
        panel.activate()
        verify(!PlayQueue.shuffled)
        verify(!shuffleBtn.selected)
        verify(panel.routeKey(Qt.Key_Down, "press", false))
        verify(list.activeFocus)
        compare(list.currentIndex, 0)

        // Hidden while a group session owns the queue.
        overlayFixture.syncPlayActive = true
        verify(!shuffleBtn.visible)
        overlayFixture.syncPlayActive = false
        verify(shuffleBtn.visible)

        // Hidden for a single-item queue.
        while (PlayQueue.count > 1)
            PlayQueue.removeItem(PlayQueue.count - 1)
        tryCompare(list, "count", 1)
        verify(!shuffleBtn.visible)
    }

    function test_captureQueueScreenshots() {
        if (!TestScreenshots.directory)
            return
        const previousTv = Platform.isTV
        const previousTouch = Platform.touchscreen
        const previousZoom = ThemeModule.Metrics.zoomPercent
        const previousW = ThemeModule.Metrics.viewportWidth
        const previousH = ThemeModule.Metrics.viewportHeight

        function capture(name, w, h, zoom, isTv, isTouch, focusRemove) {
            Platform.isTV = isTv
            Platform.touchscreen = isTouch
            ThemeModule.Metrics.viewportWidth = w
            ThemeModule.Metrics.viewportHeight = h
            ThemeModule.Metrics.zoomPercent = zoom
            ThemeModule.Metrics.coarsePointer = isTouch
            SurfaceFixture.resetQueue()
            PlayQueue.shuffled = true
            const frame = createTemporaryObject(framedPanelComponent, testCase, {
                                                    "width": w,
                                                    "height": h
                                                })
            verify(frame)
            const qp = frame.queuePanel
            const lv = Utils.list(qp)
            tryCompare(lv, "count", 4)
            qp.focusRow(1)
            tryVerify(() => lv.currentItem !== null && lv.activeFocus)
            if (focusRemove)
                qp.routeKey(Qt.Key_Right, "press", false)
            waitForRendering(frame)
            screenshot.save(testCase, frame, name)
            frame.destroy()
        }

        try {
            capture("queue-touch-412x915", 412, 915, 100, false, true, false)
            capture("queue-touch-412x915-150", 412, 915, 150, false, true, false)
            capture("queue-desktop-1440x900", 1440, 900, 100, false, false, false)
            capture("queue-tv-1920x1080", 1920, 1080, 100, true, false, true)
            capture("queue-tv-1920x1080-150", 1920, 1080, 150, true, false, true)
        } finally {
            Platform.isTV = previousTv
            Platform.touchscreen = previousTouch
            ThemeModule.Metrics.zoomPercent = previousZoom
            ThemeModule.Metrics.viewportWidth = previousW
            ThemeModule.Metrics.viewportHeight = previousH
            ThemeModule.Metrics.coarsePointer = false
        }
    }
}
