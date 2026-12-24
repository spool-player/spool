import QtQuick
import QtTest
import Spool
import "../../qml/pages" as Pages

TestCase {
    id: testCase
    name: "RemoteControlPage"
    width: 1280
    height: 720
    visible: true
    when: windowShown
    readonly property var remoteController: remote
    readonly property var appController: app

    QtObject {
        id: remote
        property var targets: []
        property string selectedTargetId: ""
        property var selectedTarget: ({})
        property var state: ({})
        property string positionTicks: "100000000"
        property string runtimeTicks: "1000000000"
        property var queue: []
        property bool queueHasMore: false
        property bool queueBusy: false
        property bool busy: false
        property bool commandBusy: false
        property string problem: ""
        property bool chooserVisible: false
        property bool queueVisible: false
        property var sent: []
        property bool trickplayAvailable: true
        property real previewAt: -1
        function trickplayForSeconds(seconds) {
            previewAt = seconds
            return {
                available: false
            }
        }
        function seekRelativeMs(delta) {
            send({
                     action: "seek",
                     positionTicks: String(Math.max(0, Number(positionTicks) + delta * 10000))
                 })
        }
        signal selectionChanged
        function setChooserVisible(value) {
            chooserVisible = value
        }
        function setQueueVisible(value) {
            queueVisible = value
        }
        function selectTarget(id) {
            selectedTargetId = id
            selectedTarget = targets.find(target => target.id === id) || ({})
            selectionChanged()
        }
        function disconnectTarget() {
            selectTarget("")
        }
        function send(command) {
            sent = sent.concat([command])
            if (command.action === "seek")
                positionTicks = command.positionTicks
        }
        function refreshTargets() {
        }
        function requestQueuePage(reset) {
        }
        function openAdvancedControls() {
        }
    }
    QtObject {
        id: app
        property int transfers: 0
        function transferPlaybackToRemote() {
            ++transfers
        }
    }
    QtObject {
        id: player
        property bool sessionActive: true
    }
    Component {
        id: pageComponent
        Pages.RemoteControlPage {
            width: testCase.width
            height: testCase.height
            remote: testCase.remoteController
            app: testCase.appController
            localPlayer: player
        }
    }
    SignalSpy {
        id: rowsSpy
        signalName: "rowsChanged"
    }

    function test_compactChooser() {
        const page = createTemporaryObject(pageComponent, testCase, {
                                               compact: true,
                                               width: 560,
                                               height: 600
                                           })
        verify(page)
        compare(page.rows[0].key, "target:")
        verify(!page.rows.some(row => row.key === "chooser"))
        verify(remote.chooserVisible)
        page.routeKey(Qt.Key_Down, "press", false)
        verify(page.focusedIndex > 0)
    }

    function init() {
        failOnWarning(/.*/)
        Metrics.viewportWidth = 1280
        Metrics.viewportHeight = 720
        Metrics.mobileLayout = false
        Metrics.coarsePointer = false
        Metrics.keyboardFocusActive = true
        Metrics.baselinePx = 1440
        Metrics.pixelsPerMm = 3.8
        player.sessionActive = true
        remote.previewAt = -1
        remote.selectedTargetId = ""
        remote.selectedTarget = ({})
        remote.targets = [
                    {
                        id: "account/target",
                        name: "Living room",
                        queueEditing: "replace"
                    }
                ]
        remote.state = {
            state: "playing",
            title: "Film",
            commands: ["play", "pause", "seek", "volume", "subtitleTrack", "queuePlay", "queueRemove", "queueMove"],
            subtitleTracks: [
                {
                    id: "7",
                    label: "English",
                    selected: true
                }
            ]
        }
        remote.positionTicks = "100000000"
        remote.runtimeTicks = "1000000000"
        remote.queue = [
                    {
                        itemId: "account/film",
                        entryId: "first",
                        title: "Film"
                    },
                    {
                        itemId: "account/film",
                        entryId: "second",
                        title: "Film"
                    }
                ]
        remote.sent = []
        remote.busy = false
        remote.commandBusy = false
        remote.queueBusy = false
        app.transfers = 0
    }
    function page() {
        const item = createTemporaryObject(pageComponent, testCase)
        verify(item !== null)
        return item
    }
    function activate(item, key) {
        item.focusedKey = key
        verify(item.focusedIndex >= 0, "Missing row: " + key)
        item.activate()
    }
    function test_selectionNeverTransfers() {
        const item = page()
        compare(item.rows[1].targetId, "")
        activate(item, "target:account/target")
        compare(remote.selectedTargetId, "account/target")
        compare(app.transfers, 0)
        compare(remote.sent.length, 0)
        activate(item, "transfer")
        compare(app.transfers, 1)
    }
    function test_seekEditingAndPollKeepsRowsStable() {
        remote.selectTarget("account/target")
        const item = page()
        rowsSpy.target = item
        rowsSpy.clear()
        item.focusedKey = "seek"
        verify(findChild(item, "remoteSeekBar").visible)
        item.activate()
        item.routeKey(Qt.Key_Right, "press", false)
        compare(item.editedValue, 20)
        remote.positionTicks = "120000000"
        remote.busy = true
        remote.busy = false
        compare(rowsSpy.count, 0)
        compare(item.editedValue, 20)
        item.activate()
        compare(remote.sent[0].positionTicks, "200000000")
        item.focusedKey = "seek"
        verify(findChild(item, "remoteSeekBar").visible)
        item.activate()
        item.routeKey(Qt.Key_Right, "press", false)
        verify(item.back())
        compare(remote.sent.length, 1)
        rowsSpy.target = null
    }
    function test_duplicateOccurrenceAndSubtitleOff() {
        remote.selectTarget("account/target")
        const item = page()
        activate(item, "queue")
        verify(remote.queueVisible)
        activate(item, "entry:second:remove")
        compare(remote.sent[0].entryId, "second")
        activate(item, "entry:second:up")
        compare(remote.sent[1].index, 0)
        compare(remote.sent[1].afterEntryId, null)
        activate(item, "subtitle:off")
        compare(remote.sent[2].action, "subtitleTrack")
        compare(remote.sent[2].trackId, null)
        item.visible = false
        verify(!remote.queueVisible)
        verify(!remote.chooserVisible)
    }
    function test_unknownValuesAndLostCapabilities() {
        remote.selectTarget("account/target")
        const item = page()
        verify(!item.rows.some(row => row.key === "volume"))
        item.focusedKey = "seek"
        remote.state = {
            state: "playing",
            commands: ["pause"]
        }
        verify(!findChild(item, "remoteSeekBar").visible)
        verify(item.focusedIndex >= 0)
        remote.busy = true
        activate(item, "disconnect")
        compare(remote.selectedTargetId, "")
        compare(remote.sent.length, 0)
    }
    function test_queueMutationKeepsFocusedRowInView() {
        Metrics.keyboardFocusActive = true
        remote.selectTarget("account/target")
        const entries = []
        for (let index = 0; index < 25; ++index)
            entries.push({
                             itemId: "account/film",
                             entryId: "entry" + index,
                             title: "Occurrence " + index
                         })
        remote.queue = entries
        const item = page()
        item.queueOpen = true
        item.focusedKey = "entry:entry20:remove"
        item.revealFocusedRow()
        const view = findChild(item, "remoteControlsList")
        verify(view !== null)
        tryVerify(function () {
            return view.currentItem && view.contentY > 0
        })
        remote.busy = true
        remote.queue = entries.filter(entry => entry.entryId !== "entry20")
        remote.busy = false
        tryVerify(function () {
            return item.focusedIndex >= 0 && view.currentItem && view.currentItem.y >= view.contentY - 1
                    && view.currentItem.y + view.currentItem.height <= view.contentY + view.height + 1
        })
    }

    function preparePlayback() {
        remote.selectTarget("account/target")
        remote.state = Object.assign({}, remote.state, {
                                         volume: 60,
                                         preview: {
                                             width: 160
                                         },
                                         commands: remote.state.commands.concat(["next", "previous", "stop", "repeat"])
                                     })
    }

    function test_seekDragIgnoresPositionAndCommitsOnce() {
        preparePlayback()
        const item = page()
        const seek = findChild(item, "remoteSeekBar")
        verify(seek)
        tryVerify(() => seek.width > 100)
        mousePress(seek, Math.floor(seek.width / 4), seek.height / 2)
        mouseMove(seek, Math.floor(seek.width * 0.75), seek.height / 2)
        const dragged = item.editedValue
        fuzzyCompare(dragged, 75, 1)
        remote.positionTicks = "30000000"
        remote.state = Object.assign({}, remote.state, {
                                         volume: 42
                                     })
        fuzzyCompare(seek.ratio, 0.75, 0.01)
        tryCompare(remote, "previewAt", dragged)
        compare(remote.sent.length, 0)
        mouseRelease(seek, Math.floor(seek.width * 0.75), seek.height / 2)
        compare(remote.sent.length, 1)
        compare(remote.sent[0].action, "seek")
        compare(remote.sent[0].positionTicks, String(Math.round(dragged * 10000000)))
        compare(item.editingKey, "")
        remote.busy = true
        fuzzyCompare(seek.ratio, 0.75, 0.01)
        remote.busy = false
        const volume = findChild(item, "remoteVolume")
        verify(volume)
        mouseClick(volume, volume.width / 2, volume.height / 2)
        compare(remote.sent[1].action, "volume")
        compare(remote.sent[1].value, 50)
    }

    function test_touchPreservesQueueDuringCommandsAndFold() {
        preparePlayback()
        Metrics.keyboardFocusActive = false
        Metrics.mobileLayout = Metrics.coarsePointer = true
        Metrics.baselinePx = 720
        Metrics.pixelsPerMm = 6.3
        Metrics.viewportWidth = 384
        Metrics.viewportHeight = 900
        const entries = []
        for (let i = 0; i < 50; ++i)
            entries.push({
                             entryId: String(i),
                             title: "Queued film " + i
                         })
        remote.queue = entries
        const item = createTemporaryObject(pageComponent, testCase, {
                                               width: 384,
                                               height: 900
                                           })
        item.queueOpen = true
        const view = findChild(item, "remoteControlsList")
        tryVerify(() => view.contentHeight > 2000)
        view.positionViewAtIndex(36, ListView.Beginning)
        waitForPolish(view)
        const y = view.contentY
        verify(y > 0)
        const index = view.indexAt(5, y + 20)
        const delegate = view.itemAtIndex(index)
        verify(delegate)
        mouseClick(delegate)
        verify(remote.sent.length === 1)
        remote.busy = true
        remote.state = Object.assign({}, remote.state, {
                                         volume: 45
                                     })
        remote.queue = entries.slice()
        waitForPolish(view)
        compare(view.contentY, y)
        compare(view.itemAtIndex(index), delegate)
        const forward = findChild(item, "remote-forward")
        verify(forward)
        mouseClick(forward)
        mouseClick(forward)
        compare(remote.sent[2].positionTicks, "300000000")
        remote.busy = false
        for (const size of [[1047, 790], [790, 1047], [915, 412], [384, 900]]) {
            Metrics.viewportWidth = item.width = size[0]
            Metrics.viewportHeight = item.height = size[1]
            verify(waitForRendering(item))
            compare(view.contentY, y)
            verify(item.queueOpen && remote.queueVisible)
            compare(remote.selectedTargetId, "account/target")
        }
    }

    function test_skipWithoutRuntime() {
        preparePlayback()
        remote.runtimeTicks = ""
        const item = page()
        verify(!findChild(item, "remoteSeekBar").visible)
        const forward = findChild(item, "remote-forward")
        verify(forward.visible)
        item.focusedKey = "forward"
        item.activate()
        compare(remote.sent[0].positionTicks, "200000000")
        remote.positionTicks = ""
        verify(!forward.visible)
        remote.runtimeTicks = "1000000000"
        verify(findChild(item, "remoteSeekBar").visible)
    }

    function test_sectionsAndRepeat() {
        preparePlayback()
        remote.state = Object.assign({}, remote.state, {
                                         commands: remote.state.commands.concat(["audioTrack"]),
                                         audioTracks: [
                                             {
                                                 id: "1",
                                                 label: "English 5.1"
                                             }
                                         ]
                                     })
        const item = page()
        verify(waitForRendering(item))
        const headings = item.rows.filter(row => row.section)
        compare(headings.map(row => row.label), ["Sound", "Audio", "Subtitles", "Playback", "Queue", "Devices"])
        verify(headings.every(row => !item.actionable(row)))
        compare(item.rows.find(row => row.key === "audio:1").label, "English 5.1")
        compare(item.rows.find(row => row.key === "subtitle:7").label, "English")
        const modes = ["RepeatNone", "RepeatAll", "RepeatOne"]
        const labels = ["Off", "All", "One"]
        for (let i = 0; i < modes.length; ++i) {
            remote.state = Object.assign({}, remote.state, {
                                             repeatMode: modes[i]
                                         })
            const repeat = item.rows.filter(row => row.command?.action === "repeat")
            compare(repeat.length, 1)
            compare(repeat[0].label, "Repeat: " + labels[i])
            activate(item, "repeat")
            compare(remote.sent[i].mode, modes[(i + 1) % modes.length])
        }
        item.focusMenu(0)
        compare(item.focusedKey, "volume")
        remote.state = Object.assign({}, remote.state, {
                                         volume: undefined
                                     })
        verify(item.focusedIndex >= 0 && !item.rows[item.lastFocusedIndex].section)
    }

    function test_unfoldedSectionsFit() {
        preparePlayback()
        player.sessionActive = false
        Metrics.mobileLayout = Metrics.coarsePointer = true
        Metrics.keyboardFocusActive = false
        Metrics.baselinePx = 720
        Metrics.pixelsPerMm = 6.3
        Metrics.viewportWidth = 1047
        Metrics.viewportHeight = 790
        remote.state = Object.assign({}, remote.state, {
                                         commands: remote.state.commands.concat(["audioTrack", "shuffle", "mute"]),
                                         audioTracks: [
                                             {
                                                 id: "1",
                                                 label: "English 5.1"
                                             }
                                         ],
                                         shuffled: false,
                                         muted: false
                                     })
        const item = createTemporaryObject(pageComponent, testCase, {
                                               width: 1047,
                                               height: 790
                                           })
        verify(waitForRendering(item))
        const list = findChild(item, "remoteControlsList")
        const chooser = item.rows.findIndex(row => row.key === "chooser")
        verify(chooser > 0)
        for (let i = 0; i <= chooser; ++i) {
            const delegate = list.itemAtIndex(i)
            verify(delegate && delegate.y + delegate.height <= list.height, item.rows[i].key)
            if (!item.rows[i].section)
                verify(delegate.height >= Metrics.touchTargetPx)
        }
    }

    function test_transportDuringDiscovery() {
        preparePlayback()
        const item = page()
        remote.busy = true
        const buttons = ["previous", "toggle", "next"]
        for (const key of buttons) {
            const button = findChild(item, "remote-" + key)
            verify(button.enabled)
            item.pressTransport(key)
        }
        compare(remote.sent.map(command => command.action), ["previous", "pause", "next"])
        remote.commandBusy = true
        verify(!findChild(item, "remote-toggle").enabled)
        item.pressTransport("toggle")
        compare(remote.sent.length, 3)
    }

    function test_volumeDragDuringCommand() {
        preparePlayback()
        const item = page()
        verify(waitForRendering(item))
        const slider = findChild(item, "remoteVolume")
        verify(slider && slider.width > 100)
        mousePress(slider, slider.width / 4, slider.height / 2)
        verify(slider.dragging)
        remote.busy = remote.commandBusy = true
        const stillDragging = slider.enabled && slider.dragging
        mouseMove(slider, slider.width * 0.75, slider.height / 2)
        mouseRelease(slider, slider.width * 0.75, slider.height / 2)
        verify(stillDragging)
        compare(remote.sent.length, 1)
        compare(remote.sent[0].action, "volume")
        fuzzyCompare(remote.sent[0].value, 75, 2)
        item.activate()
        compare(item.editingKey, "volume")
    }

    function test_transportOutlineFollowsFocus() {
        preparePlayback()
        Metrics.keyboardFocusActive = false
        const item = page()
        const toggle = findChild(item, "remote-toggle")
        compare(toggle.background.border.width, 0)
        Metrics.keyboardFocusActive = true
        verify(toggle.background.border.width > 0)
        item.routeKey(Qt.Key_Right, "press", false)
        compare(toggle.background.border.width, 0)
        verify(findChild(item, "remote-forward").background.border.width > 0)
    }

    function test_transportTraversal() {
        preparePlayback()
        const item = page()
        compare(item.focusedKey, "toggle")
        item.routeKey(Qt.Key_Left, "press", false)
        compare(item.focusedKey, "back")
        item.routeKey(Qt.Key_Left, "press", false)
        item.activate()
        compare(remote.sent[0].action, "previous")
        for (const key of ["back", "toggle", "forward", "next"]) {
            item.routeKey(Qt.Key_Right, "press", false)
            compare(item.focusedKey, key)
        }
        item.activate()
        compare(remote.sent[1].action, "next")
        item.routeKey(Qt.Key_Up, "press", false)
        compare(item.focusedKey, "seek")
        item.activate()
        item.routeKey(Qt.Key_Right, "press", false)
        verify(item.back())
        compare(remote.sent.length, 2)
        item.routeKey(Qt.Key_Down, "press", false)
        item.routeKey(Qt.Key_Down, "press", false)
        for (let i = 0; i < item.rows.length; ++i) {
            if (item.rows[i].section)
                continue
            compare(item.focusedIndex, i)
            item.routeKey(Qt.Key_Down, "press", false)
        }
        for (let i = item.rows.length - 1; i >= 0; --i) {
            if (item.rows[i].section)
                continue
            compare(item.focusedIndex, i)
            item.routeKey(Qt.Key_Up, "press", false)
        }
        compare(item.focusedKey, "toggle")
        item.routeKey(Qt.Key_Down, "press", false)
        compare(item.focusedKey, "volume")
        item.routeKey(Qt.Key_Left, "press", false)
        compare(item.focusedKey, "toggle")
        verify(!item.back())
    }

    function test_longPositionReadoutAndTouchTargets_data() {
        const sizes = [[384, 900], [412, 915], [915, 412], [1047, 790], [790, 1047], [1280, 800], [1920, 1080], [384,
                                                                                                                 480, true]]
        const cases = []
        for (const size of sizes)
            cases.push({
                           tag: size.join("x"),
                           width: size[0],
                           height: size[1],
                           compact: Boolean(size[2])
                       })
        return cases
    }

    function test_longPositionReadoutAndTouchTargets(data) {
        preparePlayback()
        Metrics.viewportWidth = data.width
        Metrics.viewportHeight = data.height
        Metrics.mobileLayout = Metrics.coarsePointer = data.width !== 1920
        Metrics.baselinePx = Metrics.mobileLayout ? 720 : 1440
        Metrics.pixelsPerMm = 6.3
        Metrics.keyboardFocusActive = !Metrics.mobileLayout
        remote.positionTicks = String((1 * 3600 + 24 * 60 + 32) * 10000000)
        remote.runtimeTicks = String((2 * 3600 + 18 * 60 + 45) * 10000000)
        remote.state = Object.assign({}, remote.state, {
                                         artwork: "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVQI12PocFkFAALOAXd9ePsRAAAAAElFTkSuQmCC"
                                     })
        const item = createTemporaryObject(pageComponent, testCase, {
                                               width: data.width,
                                               height: data.height,
                                               compact: data.compact
                                           })
        verify(item)
        verify(waitForRendering(item))
        const seek = findChild(item, "remoteSeekBar")
        const view = findChild(item, "remoteControlsList")
        verify(seek && view)
        const elapsed = findChild(seek, "seekPositionLabel")
        const duration = findChild(seek, "seekDurationLabel")
        compare(elapsed.text, "1:24:32")
        compare(duration.text, "2:18:45")
        verify(!elapsed.truncated && !duration.truncated)
        verify(elapsed.mapToItem(seek, elapsed.width, 0).x <= duration.x)
        verify(duration.x + duration.width <= seek.width + 0.5)
        verify(seek.height >= Metrics.touchTargetPx)
        compare(item.twoPanes, data.width >= 790)
        const menu = view.mapToItem(item, 0, 0)
        const timeline = seek.mapToItem(item, 0, 0)
        verify(timeline.x >= 0 && timeline.x + seek.width <= item.width)
        verify(menu.y + view.height <= item.height + 1 && view.height >= Metrics.touchTargetPx)
        if (data.width === 790 || data.width === 1047)
            verify(findChild(item, "remote-toggle").mapToItem(item, 0, 0).y > item.height * 0.8)
        let right = 0
        for (const name of ["previous", "back", "toggle", "forward", "next"]) {
            const button = findChild(item, "remote-" + name)
            verify(button && button.visible)
            const point = button.mapToItem(item, 0, 0)
            verify(button.width >= Metrics.touchTargetPx && button.height >= Metrics.touchTargetPx)
            verify(point.x >= right && point.x + button.width <= item.width)
            verify(point.y >= timeline.y + seek.height - 1 && point.y + button.height <= item.height)
            verify(item.twoPanes ? point.x + button.width <= menu.x : point.y + button.height <= menu.y)
            right = point.x + button.width
        }
        for (const name of ["remoteTitle", "remoteDevice"]) {
            const label = findChild(item, name)
            verify(!label.truncated && label.height >= label.contentHeight)
            verify(label.mapToItem(item, 0, label.height).y <= timeline.y)
        }
    }

    function test_keyHintHiddenWhenPointerOrTouchActive() {
        const prevKeyboard = Metrics.keyboardFocusActive
        const prevPointer = Metrics.pointerActive
        const prevCoarse = Metrics.coarsePointer
        try {
            const item = page()
            const hint = findChild(item, "remoteControlHint")
            verify(hint)
            Metrics.keyboardFocusActive = true
            Metrics.pointerActive = false
            Metrics.coarsePointer = false
            compare(hint.visible, !Platform.touchscreen)
            Metrics.pointerActive = true
            compare(hint.visible, false)
            Metrics.pointerActive = false
            Metrics.coarsePointer = true
            compare(hint.visible, false)
        } finally {
            Metrics.keyboardFocusActive = prevKeyboard
            Metrics.pointerActive = prevPointer
            Metrics.coarsePointer = prevCoarse
        }
    }
}
