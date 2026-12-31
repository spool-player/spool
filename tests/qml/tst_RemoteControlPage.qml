import QtQuick
import QtTest
import Spool
import "../../qml/pages" as Pages
import "../../qml/shell" as Shell
import "SurfaceTestUtils.js" as Utils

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
        property int pageRequests: 0
        property bool busy: false
        property bool commandBusy: false
        property bool seekBlocked: false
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
            if (!reset)
                ++pageRequests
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
            // The Mac Dock can leave less room than the page requests. Keep
            // the transport buttons inside the window without changing layout.
            transformOrigin: Item.TopLeft
            scale: Math.min(1, Window.width / width, Window.height / height)
            remote: testCase.remoteController
            app: testCase.appController
            localPlayer: player
            // RouteStack offers a long press, so KeyRouter defers OK until release.
            function longPress() {
                return false
            }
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
        remote.queueHasMore = false
        remote.pageRequests = 0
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
    function test_oneLocalChoice() {
        remote.selectTarget("account/target")
        const item = page()
        tryVerify(() => item.rows.some(row => row.key === "target:"))
        verify(!item.rows.some(row => row.key === "disconnect"))
        activate(item, "target:")
        compare(remote.selectedTargetId, "")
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
    function test_seekDoesNotFollowTheNextItem() {
        remote.selectTarget("account/target")
        remote.state = Object.assign({}, remote.state, {
                                         itemId: "A",
                                         currentEntryId: "first"
                                     })
        const item = page()
        item.focusedKey = "seek"
        item.activate()
        item.routeKey(Qt.Key_Right, "press", false)
        compare(item.editedValue, 20)
        remote.state = Object.assign({}, remote.state, {
                                         itemId: "B",
                                         currentEntryId: "second"
                                     })
        item.routeKey(Qt.Key_Down, "press", false)
        compare(remote.sent.length, 0)
    }

    function test_nextOccurrenceCancelsOnlySeek() {
        remote.selectTarget("account/target")
        const item = page()
        item.adjust("seek", 1)
        remote.state = Object.assign({}, remote.state, {
                                         currentEntryId: "second"
                                     })
        compare(item.editingKey, "")
        item.adjust("volume", 1)
        remote.state = Object.assign({}, remote.state, {
                                         itemId: "next"
                                     })
        compare(item.editingKey, "volume")
    }

    function test_sameDeviceDiscoveryKeepsSeek() {
        remote.selectTarget("account/target")
        const item = page()
        item.focusedKey = "seek"
        item.activate()
        item.routeKey(Qt.Key_Right, "press", false)
        remote.selectionChanged()
        item.activate()
        compare(remote.sent.length, 1)
        compare(remote.sent[0].positionTicks, "200000000")
    }

    function test_deviceMenuDoesNotStopVisibleQueue() {
        remote.selectTarget("account/target")
        const full = page()
        activate(full, "queue")
        verify(remote.queueVisible)
        const menu = createTemporaryObject(pageComponent, testCase, {
                                               compact: true
                                           })
        verify(menu)
        menu.visible = false
        verify(full.visible && full.queueOpen)
        verify(remote.queueVisible)
        verify(remote.chooserVisible)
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
    function test_unavailableQueue() {
        remote.selectTarget("account/target")
        const item = page()
        activate(item, "queue")
        remote.state = Object.assign({}, remote.state, {
                                         commands: ["play", "pause"]
                                     })
        verify(!item.rows.some(row => row.key === "queue" || row.entry))
        verify(!remote.queueVisible)
    }
    function test_duplicateOccurrenceAndSubtitleOff() {
        remote.selectTarget("account/target")
        const item = page()
        activate(item, "queue")
        verify(remote.queueVisible)
        item.focusedKey = "entry:second"
        direction(item, Qt.Key_Right)
        direction(item, Qt.Key_Right)
        item.activate()
        compare(remote.sent[0].action, "queueRemove")
        compare(remote.sent[0].entryId, "second")
        direction(item, Qt.Key_Left)
        item.activate()
        compare(remote.sent[1].action, "queueMove")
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
        item.choosing = false
        remote.busy = true
        activate(item, "disconnect")
        compare(remote.selectedTargetId, "")
        compare(remote.sent.length, 0)
    }
    function direction(item, key) {
        verify(item.routeKey(key, "press", false))
        verify(item.routeKey(key, "release", false))
    }

    function openQueue(count) {
        preparePlayback()
        const entries = []
        for (let i = 0; i < count; ++i)
            entries.push({
                             itemId: "account/film" + i,
                             entryId: String(i),
                             title: i === 1 ? "Northern Lights" : "Occurrence " + i,
                             subtitle: "Series · S2E5",
                             runtimeTicks: 27000000000
                         })
        remote.queue = entries
        remote.state = Object.assign({}, remote.state, {
                                         currentEntryId: "1"
                                     })
        const item = page()
        item.queueOpen = true
        item.focusedKey = "queue"
        direction(item, Qt.Key_Down)
        compare(item.focusedKey, "entry:0")
        compare(item.rows.filter(row => row.entry).length, count)
        return item
    }

    function test_queueOrder_data() {
        return [
                    {
                        tag: "one",
                        count: 1
                    },
                    {
                        tag: "two",
                        count: 2
                    },
                    {
                        tag: "five",
                        count: 5
                    }
                ]
    }

    function test_queueOrder(data) {
        const item = openQueue(data.count)
        for (let i = 0; i < data.count; ++i) {
            compare(item.focusedKey, "entry:" + i)
            compare(item.queueAction, "")
            const actions = []
            if (i > 0)
                actions.push("up")
            if (i + 1 < data.count)
                actions.push("down")
            actions.push("remove")
            for (const action of actions) {
                direction(item, Qt.Key_Right)
                compare(item.queueAction, action)
            }
            direction(item, Qt.Key_Right)
            compare(item.queueAction, "remove")
            while (actions.length) {
                actions.pop()
                direction(item, Qt.Key_Left)
                compare(item.queueAction, actions[actions.length - 1] || "")
            }
            direction(item, Qt.Key_Right)
            direction(item, Qt.Key_Down)
        }
        compare(item.focusedKey, "queueRefresh")
        direction(item, Qt.Key_Up)
        direction(item, Qt.Key_Right)
        direction(item, Qt.Key_Up)
        compare(item.queueAction, "")
        compare(item.focusedKey, data.count === 1 ? "queue" : "entry:" + (data.count - 2))
        item.focusedKey = "entry:0"
        direction(item, Qt.Key_Left)
        compare(item.focusedKey, "toggle")
        for (const key of ["forward", "next", "entry:0"]) {
            direction(item, Qt.Key_Right)
            compare(item.focusedKey, key)
        }
        verify(item.back())
        verify(!item.queueOpen)
        compare(item.focusedKey, "queue")
    }

    function test_moveAndRemoveFocus() {
        const item = openQueue(5)
        direction(item, Qt.Key_Right)
        item.activate()
        compare(remote.sent[0].afterEntryId, "1")
        const entries = remote.queue.slice()
        entries.splice(1, 0, entries.shift())
        remote.queue = entries.slice()
        compare(item.focusedKey, "entry:0")
        compare(item.queueAction, "down")
        direction(item, Qt.Key_Left)
        item.activate()
        compare(remote.sent[1].afterEntryId, null)
        entries.unshift(entries.splice(1, 1)[0])
        remote.queue = entries.slice()
        compare(item.focusedKey, "entry:0")
        compare(item.queueAction, "down")
        item.focusedKey = "entry:4"
        direction(item, Qt.Key_Right)
        direction(item, Qt.Key_Right)
        item.activate()
        remote.queue = entries.slice(0, 4)
        compare(item.focusedKey, "entry:3")
        compare(item.queueAction, "")
        remote.queue = entries.slice(0, 1)
        item.focusedKey = "entry:0"
        direction(item, Qt.Key_Right)
        item.activate()
        remote.queue = []
        compare(item.focusedKey, "queue")
        compare(item.queueAction, "")
    }

    function replaceIds(entries) {
        return entries.map((entry, i) => Object.assign({}, entry, {
                                                           entryId: "new" + i
                                                       }))
    }

    function test_moveReplacesAllEntryIds() {
        const item = openQueue(5)
        const entries = remote.queue.slice()
        direction(item, Qt.Key_Right)
        item.activate()
        remote.commandBusy = true
        remote.commandBusy = false
        remote.state = Object.assign({}, remote.state, {
                                         currentEntryId: "new1"
                                     })
        remote.queueBusy = true
        entries.splice(1, 0, entries.shift())
        remote.queue = replaceIds(entries)
        remote.queueBusy = false
        compare(item.focusedKey, "entry:new1")
        compare(item.queueAction, "down")
        item.activate()
        compare(remote.sent[1].action, "queueMove")
        compare(remote.sent[1].entryId, "new1")
        compare(remote.sent[1].index, 2)
    }

    function test_changeButtonDuringMove_data() {
        return [
                    {
                        tag: "left",
                        key: Qt.Key_Left,
                        button: "up",
                        command: "queueMove"
                    },
                    {
                        tag: "right",
                        key: Qt.Key_Right,
                        button: "remove",
                        command: "queueRemove"
                    }
                ]
    }

    function test_changeButtonDuringMove(data) {
        const item = openQueue(5)
        direction(item, Qt.Key_Down)
        direction(item, Qt.Key_Right)
        direction(item, Qt.Key_Right)
        item.activate()
        remote.commandBusy = true
        direction(item, data.key)
        compare(item.queueAction, data.button)
        const entries = remote.queue.slice()
        entries.splice(2, 0, entries.splice(1, 1)[0])
        remote.commandBusy = false
        remote.queue = replaceIds(entries)
        compare(item.focusedKey, "entry:new2")
        compare(item.queueAction, data.button)
        item.activate()
        compare(remote.sent[1].action, data.command)
        compare(remote.sent[1].entryId, "new2")
    }

    function test_failedPollDuringMove() {
        const item = openQueue(5)
        const entries = remote.queue.slice()
        direction(item, Qt.Key_Right)
        item.activate()
        remote.commandBusy = true
        remote.queueBusy = true
        remote.queueBusy = false
        remote.queue = []
        wait(0)
        remote.commandBusy = false
        remote.queueBusy = true
        remote.state = Object.assign({}, remote.state, {
                                         currentEntryId: "new0"
                                     })
        entries.splice(1, 0, entries.shift())
        remote.queue = replaceIds(entries)
        remote.queueBusy = false
        compare(item.focusedKey, "entry:new1")
        compare(item.queueAction, "down")
    }

    function test_uncertainMoveUsesDestinationWithoutButton() {
        const item = openQueue(5)
        direction(item, Qt.Key_Right)
        item.activate()
        remote.queue = replaceIds(remote.queue)
        compare(item.focusedKey, "entry:new1")
        compare(item.queueAction, "")
    }

    function test_moveAtBoundaryWithNewIds() {
        const item = openQueue(2)
        direction(item, Qt.Key_Right)
        item.activate()
        remote.queue = replaceIds(remote.queue.slice().reverse())
        compare(item.focusedKey, "entry:new1")
        compare(item.queueAction, "up")
    }

    Component {
        id: routerComponent
        Shell.KeyRouter {}
    }

    function test_heldOkCannotActivateReplacement() {
        const item = openQueue(2)
        const router = createTemporaryObject(routerComponent, testCase, {
                                                 activeTarget: item
                                             })
        direction(item, Qt.Key_Right)
        direction(item, Qt.Key_Right)
        router.pressAccept(Qt.Key_Return, false)
        router.releaseAccept(Qt.Key_Return, false)
        compare(remote.sent[0].action, "queueRemove")
        remote.commandBusy = true
        router.pressAccept(Qt.Key_Return, false)
        remote.commandBusy = false
        remote.queue = replaceIds(remote.queue.slice(1))
        compare(item.focusedKey, "entry:new0")
        compare(item.queueAction, "")
        router.releaseAccept(Qt.Key_Return, true)
        router.pressAccept(Qt.Key_Return, true)
        router.pressAccept(Qt.Key_Return, false)
        router.releaseAccept(Qt.Key_Return, false)
        compare(remote.sent.length, 1)
        router.pressAccept(Qt.Key_Return, false)
        router.releaseAccept(Qt.Key_Return, false)
        compare(remote.sent[1].action, "queuePlay")
        compare(remote.sent[1].entryId, "new0")
    }

    function test_navigationDuringPoll() {
        const item = openQueue(5)
        const view = findChild(item, "remoteControlsList")
        tryVerify(() => view.currentItem && view.currentItem.position === 1)
        const row = view.currentItem
        remote.queueBusy = true
        verify(row.enabled)
        direction(item, Qt.Key_Right)
        compare(item.queueAction, "down")
        direction(item, Qt.Key_Left)
        compare(item.queueAction, "")
        remote.queueBusy = false
    }

    function test_editBusyMark() {
        const item = openQueue(5)
        const view = findChild(item, "remoteControlsList")
        tryVerify(() => view.currentItem && view.currentItem.position === 1)
        const row = view.currentItem
        direction(item, Qt.Key_Right)
        item.activate()
        remote.commandBusy = true
        verify(!row.enabled && row.opacity < 1)
        tryVerify(() => findChild(row, "queueEditSpinner")?.visible)
        direction(item, Qt.Key_Down)
        direction(item, Qt.Key_Right)
        item.activate()
        compare(remote.sent.length, 1)
        verify(!findChild(view.currentItem, "queueEditSpinner"))
        remote.commandBusy = false
        remote.queueBusy = true
        verify(!row.enabled)
        remote.queueBusy = false
        tryVerify(() => row.enabled && row.opacity === 1 && !findChild(row, "queueEditSpinner"))
    }

    function test_mixedQueueAlignsTitles() {
        const item = openQueue(2)
        remote.queue = [remote.queue[0], Object.assign({}, remote.queue[1], {
                                                           itemType: "Audio"
                                                       })]
        const view = findChild(item, "remoteControlsList")
        direction(item, Qt.Key_Down)
        verify(waitForPolish(item.Window.window))
        const film = Utils.text(view.itemAtIndex(item.focusedIndex - 1), "Occurrence 0")
        const music = Utils.text(view.currentItem, "Northern Lights")
        verify(film && music)
        compare(film.mapToItem(view, 0, 0).x, music.mapToItem(view, 0, 0).x)
    }

    function test_queueMutationKeepsFocusedRowInView() {
        const item = openQueue(25)
        verify(waitForPolish(item.Window.window))
        item.focusedKey = "entry:20"
        item.revealFocusedRow()
        const view = findChild(item, "remoteControlsList")
        verify(view !== null)
        tryVerify(() => view.currentItem && view.contentY > 0 && !view.moving)
        const y = view.currentItem.y
        const scroll = view.contentY
        const top = view.mapToItem(item, 0, 0).y
        Metrics.pointerActive = true
        item.pressTransport("next")
        compare(remote.sent[0].action, "next")
        remote.state = Object.assign({}, remote.state, {
                                         currentEntryId: "20"
                                     })
        verify(waitForPolish(item.Window.window))
        const afterSkip = view.mapToItem(item, 0, 0).y
        Metrics.pointerActive = false
        compare(afterSkip, top)
        compare(item.focusedKey, "entry:20")
        verify(view.currentItem.current)
        compare(view.currentItem.y, y)
        compare(view.contentY, scroll)
        for (let i = 0; i < 3; ++i)
            direction(item, Qt.Key_Right)
        item.activate()
        compare(remote.sent[1].action, "queueRemove")
        remote.busy = true
        remote.queue = remote.queue.filter(entry => entry.entryId !== "20")
        remote.busy = false
        tryVerify(() => item.focusedIndex >= 0 && view.currentItem && view.currentItem.y >= view.contentY - 1
                        && view.currentItem.y + view.currentItem.height <= view.contentY + view.height + 1)
        verify(waitForPolish(item.Window.window))
        compare(item.focusedKey, "entry:21")
        compare(item.queueAction, "")
        compare(view.currentItem.y, y)
        compare(view.contentY, scroll)
    }

    function test_readOnlyAndHint() {
        const item = openQueue(2)
        const hint = () => item.rows.find(row => row.key === "queueHint")
        compare(hint().label, "Moving or removing a title briefly interrupts playback.")
        compare(item.rows.indexOf(hint()), item.rows.findIndex(row => row.key === "queue") + 1)
        item.queueOpen = false
        verify(!hint())
        item.queueOpen = true
        remote.state = Object.assign({}, remote.state, {
                                         currentEntryId: ""
                                     })
        verify(!hint())
        remote.state = {
            commands: ["queuePlay"],
            currentEntryId: "1"
        }
        verify(!hint())
        remote.state = {
            commands: ["queueRemove"],
            currentEntryId: "1"
        }
        verify(hint())
        remote.selectedTarget = {
            queueEditing: "in-place"
        }
        verify(!hint())
        remote.selectedTarget = {
            queueEditing: "none"
        }
        remote.state = {
            commands: ["queueMove", "queueRemove"],
            currentEntryId: "1"
        }
        verify(!hint())
        item.focusedKey = "entry:1"
        const view = findChild(item, "remoteControlsList")
        item.revealFocusedRow()
        tryVerify(() => view.currentItem && view.currentItem.current)
        const row = view.currentItem
        verify(row.playable && !row.activatable && !row.actionsVisible)
        verify(Utils.text(row, "45:00"))
        direction(item, Qt.Key_Right)
        compare(item.queueAction, "")
        item.activate()
        mouseClick(row)
        compare(remote.sent.length, 0)
    }

    function test_queueNamesAndPagination() {
        const item = openQueue(5)
        direction(item, Qt.Key_Down)
        const view = findChild(item, "remoteControlsList")
        tryVerify(() => view.currentItem && view.currentItem.current)
        const row = view.currentItem
        compare(row.Accessible.role, Accessible.Button)
        compare(row.Accessible.name, "Northern Lights, 2 of 5, playing")
        compare(row.Accessible.description, "Series · S2E5")
        for (const name of ["Move Northern Lights up", "Move Northern Lights down",
                            "Remove Northern Lights from queue"])
            verify(Utils.find(row, child => child.visible && child.Accessible.name === name), name)
        remote.queueHasMore = true
        compare(row.Accessible.name, "Northern Lights, 2, playing")
        item.focusedKey = "entry:4"
        item.revealFocusedRow()
        remote.queueBusy = true
        direction(item, Qt.Key_Right)
        compare(item.queueAction, "up")
        direction(item, Qt.Key_Right)
        compare(item.queueAction, "down")
        remote.queueBusy = false
        tryVerify(() => Utils.find(view.currentItem, child => child.visible && child.Accessible.name
                                                              === "Load more of the queue"))
        item.activate()
        compare(remote.pageRequests, 1)
        compare(remote.sent.length, 0)
        remote.queue = remote.queue.concat([
                                               {
                                                   entryId: "5",
                                                   title: "Next"
                                               }
                                           ])
        item.activate()
        compare(remote.sent[0].afterEntryId, "5")
    }

    function test_queuePageDuringPress_data() {
        const cases = []
        for (const action of ["play", "remove", "load", "remove duplicate", "play duplicate"])
            cases.push({
                           tag: action
                       })
        return cases
    }

    function test_queuePageDuringPress(data) {
        const item = openQueue(2)
        Utils.fitToWindow(item)
        remote.queueHasMore = true
        direction(item, Qt.Key_Down)
        const view = findChild(item, "remoteControlsList")
        tryVerify(() => view.currentItem && view.currentItem.loadAdjacent)
        verify(waitForPolish(item.Window.window))
        const row = view.currentItem
        const play = data.tag.startsWith("play")
        const duplicate = data.tag.endsWith("duplicate")
        const target = play ? row : data.tag.startsWith("remove") ? findChild(row, "queueRowRemoveButton") : Utils.find(
                                                                        row, child => child.visible
                                                                                      && child.accessibleName
                                                                                      === "Load more of the queue")
        verify(target && target.visible)
        const x = play ? 30 : target.width / 2
        mousePress(target, x, target.height / 2)
        if (!play)
            verify(target.Accessible.pressed, "the queue button received the press")
        remote.queue = remote.queue.concat([
                                               {
                                                   entryId: "2",
                                                   title: "Next",
                                                   itemId: duplicate ? remote.queue[0].itemId : "next"
                                               }
                                           ])
        // A device can still remove by occurrence when it cannot play a duplicate.
        if (duplicate)
            remote.state = Object.assign({}, remote.state, {
                                             commands: remote.state.commands.filter(command => command !== "queuePlay")
                                         })
        tryCompare(row, "loadAdjacent", false)
        mouseRelease(target, x, target.height / 2)
        compare(remote.pageRequests, 0)
        compare(remote.sent.map(c => c.action), data.tag === "load" || (play && duplicate) ? [] : [play ? "queuePlay" :
                                                                                                          "queueRemove"])
    }

    function test_heldRemoveDoesNotDependOnPlay() {
        const item = openQueue(2)
        const router = createTemporaryObject(routerComponent, testCase, {
                                                 activeTarget: item
                                             })
        direction(item, Qt.Key_Right)
        direction(item, Qt.Key_Right)
        compare(item.queueAction, "remove")
        router.pressAccept(Qt.Key_Return, false)
        remote.state = Object.assign({}, remote.state, {
                                         commands: remote.state.commands.filter(command => command !== "queuePlay")
                                     })
        router.releaseAccept(Qt.Key_Return, false)
        compare(remote.sent.map(c => c.action), ["queueRemove"])
        compare(remote.sent[0].entryId, "0")
    }

    function test_compactQueueActions() {
        const item = openQueue(2)
        item.width = 384
        Metrics.keyboardFocusActive = false
        const view = findChild(item, "remoteControlsList")
        view.positionViewAtIndex(item.focusedIndex, ListView.Beginning)
        verify(waitForPolish(item.Window.window))
        const row = view.itemAtIndex(item.focusedIndex)
        verify(row && !row.showArt && row.showMore)
        verify(!Utils.find(row, child => child.visible && child.name === "drag_indicator"))
        const more = Utils.find(row, child => child.iconName === "more_vert")
        verify(more.visible && more.width >= 48 && more.height >= 48)
        mouseClick(more)
        verify(item.moveMenuOpen)
        const down = Utils.find(item, child => child.visible && child.label === "Move down")
        verify(down)
        verify(Utils.find(down.parent, child => child.visible && child.text === row.title && child.maximumLineCount
                                                === 1))
        Metrics.keyboardFocusActive = true
        verify(down.Accessible.focused)
        Metrics.keyboardFocusActive = false
        mouseClick(down)
        verify(!item.moveMenuOpen)
        compare(remote.sent.length, 1)
        compare(remote.sent[0].action, "queueMove")
        remote.queue = remote.queue.slice(0, 1)
        verify(!row.showMore)
        mouseClick(findChild(row, "queueRowRemoveButton"))
        compare(remote.sent.length, 2)
        compare(remote.sent[1].action, "queueRemove")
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

    function test_removeAboveViewport() {
        const item = openQueue(60)
        Metrics.keyboardFocusActive = false
        const view = findChild(item, "remoteControlsList")
        tryVerify(() => view.contentHeight > 2000)
        view.positionViewAtIndex(37, ListView.Beginning)
        verify(waitForPolish(item.Window.window))
        const at = () => {
            const i = view.indexAt(5, view.contentY + 20)
            return item.rows[i].label
        }
        const label = at()
        remote.queue = remote.queue.slice(1)
        verify(waitForPolish(item.Window.window))
        compare(at(), label)
    }

    function test_transportDuringTrackChange() {
        preparePlayback()
        const item = page()
        item.width = 360
        remote.positionTicks = ""
        verify(waitForPolish(item.Window.window))
        compare(item.transport, ["previous", "back", "toggle", "forward", "next"])
        verify(!findChild(item, "remote-forward").enabled)
        remote.positionTicks = "0"
        item.focusedKey = "forward"
        remote.state = Object.assign({}, remote.state, {
                                         item: {
                                             type: "Audio"
                                         }
                                     })
        compare(item.transport, ["previous", "toggle", "next"])
        compare(item.focusedKey, "toggle")
        remote.runtimeTicks = "18000000000"
        compare(item.transport, ["previous", "back", "toggle", "forward", "next"])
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

    function test_transportAndPollKeepViewport_data() {
        return [
                    {
                        tag: "touch",
                        keyboard: false
                    },
                    {
                        tag: "keys",
                        keyboard: true
                    }
                ]
    }

    function test_transportAndPollKeepViewport(data) {
        const item = openQueue(60)
        Metrics.keyboardFocusActive = data.keyboard
        const view = findChild(item, "remoteControlsList")
        tryVerify(() => view.contentHeight > 2000)
        view.positionViewAtIndex(37, ListView.Beginning)
        verify(waitForPolish(item.Window.window))
        const top = view.contentY
        const index = view.indexAt(5, top + 20)
        tryVerify(() => top > 0 && view.itemAtIndex(index) !== null)
        const row = view.itemAtIndex(index)
        mouseClick(row)
        for (const key of ["toggle", "forward", "back"]) {
            if (data.keyboard) {
                item.focusedKey = key
                item.activate()
            } else {
                mouseClick(findChild(item, "remote-" + key))
            }
            remote.state = Object.assign({}, remote.state, {
                                             volume: 45,
                                             currentEntryId: "new2"
                                         })
            remote.queue = replaceIds(remote.queue)
            verify(waitForPolish(item.Window.window))
            compare(view.contentY, top)
            compare(view.itemAtIndex(index), row)
        }
        compare(remote.sent.length, 4)
    }

    function test_audioAndSubtitlePollKeepViewport_data() {
        return test_transportAndPollKeepViewport_data()
    }

    function test_audioAndSubtitlePollKeepViewport(data) {
        preparePlayback()
        Metrics.keyboardFocusActive = data.keyboard
        const tracks = Array.from({
                                      length: 30
                                  }, (_, i) => ({
                                      id: String(i),
                                      label: "Track " + i
                                  }))
        remote.state = Object.assign({}, remote.state, {
                                         commands: remote.state.commands.concat(["audioTrack", "mute"]),
                                         audioTracks: tracks,
                                         subtitleTracks: tracks,
                                         muted: false
                                     })
        const item = page()
        const view = findChild(item, "remoteControlsList")
        tryVerify(() => view.contentHeight > 2000)
        for (const kind of ["audio", "subtitle"]) {
            const index = item.rows.findIndex(row => row.key === kind + ":16")
            view.positionViewAtIndex(index, ListView.Center)
            tryVerify(() => Boolean(view.itemAtIndex(index)))
            verify(waitForPolish(item.Window.window))
            const top = view.contentY
            const row = view.itemAtIndex(index)
            if (data.keyboard) {
                item.focusedKey = kind + ":16"
                item.activate()
            } else {
                mouseClick(row)
            }
            compare(remote.sent[remote.sent.length - 1].action, kind + "Track")
            const update = {}
            update[kind + "Tracks"] = tracks.map((track, i) => Object.assign({}, track, {
                                                                                 id: "new" + i,
                                                                                 selected: i === 16
                                                                             }))
            remote.state = Object.assign({}, remote.state, update)
            verify(waitForPolish(item.Window.window))
            compare(view.contentY, top)
            compare(view.itemAtIndex(index), row)
        }
    }

    function test_numberedSkips() {
        preparePlayback()
        const item = page()
        compare(findChild(item, "remote-back").iconName, "replay_10")
        compare(findChild(item, "remote-forward").iconName, "forward_10")
        verify(waitForPolish(item.Window.window))
        const title = findChild(item, "remoteTitle")
        const back = findChild(item, "remote-back")
        verify(title.mapToItem(item, 0, 0).y > item.height / 2)
        verify(back.mapToItem(title, 0, 0).y < Metrics.scaled(200))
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
        verify(waitForPolish(item.Window.window))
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
        verify(waitForPolish(item.Window.window))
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
            verify(waitForPolish(item.Window.window))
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
        verify(forward.visible && !forward.enabled)
        remote.runtimeTicks = "1000000000"
        verify(findChild(item, "remoteSeekBar").visible)
    }

    function test_sectionsAndRepeat() {
        preparePlayback()
        remote.state = Object.assign({}, remote.state, {
                                         commands: remote.state.commands.concat(["audioTrack", "shuffle"]),
                                         shuffled: false,
                                         audioTracks: [
                                             {
                                                 id: "1",
                                                 label: "English 5.1"
                                             }
                                         ]
                                     })
        const item = page()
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
        for (const enabled of [false, true]) {
            remote.state = Object.assign({}, remote.state, {
                                             shuffled: enabled
                                         })
            const shuffle = item.rows.find(row => row.key === "shuffle")
            compare(shuffle.label, enabled ? "Shuffle: On" : "Shuffle: Off")
            verify(!shuffle.checked)
            activate(item, "shuffle")
            compare(remote.sent[remote.sent.length - 1].value, !enabled)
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
        verify(waitForPolish(item.Window.window))
        const list = findChild(item, "remoteControlsList")
        const chooser = item.rows.findIndex(row => row.key === "chooser")
        verify(chooser > 0)
        tryVerify(() => list.itemAtIndex(chooser) !== null)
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
        verify(!findChild(item, "remote-next").enabled)
        item.pressTransport("next")
        compare(remote.sent.length, 3)
        verify(findChild(item, "remote-toggle").enabled)
        item.pressTransport("toggle")
        compare(remote.sent[3].action, "pause")
        activate(item, "stop")
        compare(remote.sent[4].action, "stop")
    }

    function test_volumeDragDuringCommand() {
        preparePlayback()
        const item = page()
        // The list creates the volume delegate on demand.
        tryVerify(() => findChild(item, "remoteVolume")?.width > 100)
        const slider = findChild(item, "remoteVolume")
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
        // A frame can finish while the controls layout still has a zero-width seek bar.
        verify(waitForPolish(item.Window.window))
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
