pragma ComponentBehavior: Bound

import QtQuick
import QtQml.Models
import Spool
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "../primitives/Artwork.js" as Artwork
import "../shell"
import "RemoteVisibility.js" as RemoteVisibility

FocusScope {
    id: root
    property bool compact: false
    readonly property real preferredMenuHeight: customContext ? Metrics.scaled(600) : Math.min(Metrics.scaled(720), panel.implicitHeight
                                                                                               + list.contentHeight + 2
                                                                                               * inset + Metrics.gapPx)
    readonly property int inset: compact || height < Metrics.scaled(520) ? Metrics.scaled(12) : Metrics.pageMarginPx
    readonly property bool twoPanes: !compact && attached && Metrics.lane(width) !== "compact" && width - 2 * inset
                                     - Metrics.gapPx >= 2 * (5 * buttonSize + Metrics.scaled(48))
    readonly property int buttonSize: Math.max(Metrics.touchTargetPx, Metrics.scaled(54))
    property var customContext: null
    property var shell
    property var remote: RemoteTargets
    property var app: App
    property var localPlayer: Player
    readonly property bool contentReady: true
    property bool choosing: true
    property bool queueOpen: false
    property string queueAction: ""
    property var pendingEdit: null
    readonly property bool editingQueue: pendingEdit !== null && (remote.commandBusy || remote.queueBusy)
    // OK may go down on one occurrence and come up on its replacement.
    function activationKey() {
        if (focusedKey === "seek" || transport.includes(focusedKey))
            return InputKeys.actionKey(snapshot, [focusedKey === "toggle" ? toggleAction : focusedKey, editingKey,
                                                  playingEntryId], focusedKey === "seek" ? seekKnown &&
                                                                                           !remote.seekBlocked :
                                                                                           transportEnabled(focusedKey),
                                       targetId)
        const allowed = queueAction ? hasAction(focusedRow, queueAction) && !remote.queueBusy && !remote.commandBusy : actionable(
                                          focusedRow)
        const command = queueAction ? focusedRow?.[queueAction] : focusedRow?.command
        return InputKeys.actionKey(focusedRow?.entry, [focusedKey, queueAction, command, editingKey], allowed, targetId)
    }
    property bool moveMenuOpen: false
    readonly property var focusedRow: rows[focusedIndex]
    onFocusedKeyChanged: {
        queueAction = ""
        moveMenuOpen = false
    }
    property string focusedKey: compact ? "target:" : "chooser"
    property string editingKey: ""
    property real editedValue: 0
    readonly property var snapshot: remote.state || ({})
    readonly property var selected: remote.selectedTarget || ({})
    readonly property string playingItemId: snapshot.itemId || ""
    readonly property string playingEntryId: snapshot.currentEntryId || ""
    onPlayingItemIdChanged: cancelSeek()
    onPlayingEntryIdChanged: cancelSeek()
    function cancelSeek() {
        if (editingKey === "seek")
            editingKey = ""
    }
    readonly property string targetId: remote.selectedTargetId
    readonly property bool attached: targetId.length > 0
    onTargetIdChanged: {
        pendingEdit = null
        editingKey = ""
        if (customContext)
            customContext.close()
        customContext = null
    }
    readonly property var commands: snapshot.commands || []
    readonly property bool queueAvailable: supports("queuePlay") || supports("queueMove") || supports("queueRemove") || Boolean(
                                               snapshot.queueRevision)
    onQueueAvailableChanged: if (!queueAvailable)
                                 queueOpen = false
    readonly property bool canSkip: supports("seek") && Boolean(remote.positionTicks)
    readonly property bool seekKnown: supports("seek") && Number(remote.runtimeTicks) > 0
    readonly property string toggleAction: snapshot.state === "paused" || snapshot.state === "stopped" ? "unpause" :
                                                                                                         "pause"

    readonly property var transport: {
        const result = []
        if (supports("previous"))
            result.push("previous")
        if (canSkip)
            result.push("back")
        if (supports(toggleAction))
            result.push("toggle")
        if (canSkip)
            result.push("forward")
        if (supports("next"))
            result.push("next")
        return result
    }
    readonly property bool headerFocused: (focusedKey === "seek" && seekKnown) || transport.includes(focusedKey)
    readonly property var rows: buildRows()
    readonly property int focusedIndex: rows.findIndex(row => row.key === focusedKey)
    property int menuAnchor: 0
    readonly property int lastFocusedIndex: menuIndex(Math.min(menuAnchor, rows.length - 1), 1)
    onFocusedIndexChanged: if (focusedIndex >= 0 && !rows[focusedIndex].section && rows[focusedIndex].key
                                   !== "queueHint")
                               menuAnchor = focusedIndex
    readonly property var preview: snapshot.preview || null
    readonly property bool previewActive: visible && !customContext && editingKey === "seek" && preview !== null
                                          && remote.trickplayAvailable
    property var previewFrame: ({})
    property bool previewSelectionPending: previewActive
    onPreviewActiveChanged: {
        previewSelectionPending = previewActive
        if (!previewActive)
            previewFrame = ({})
    }
    onEditedValueChanged: if (previewActive)
                              previewSelectionPending = true
    onRemoteChanged: {
        previewFrame = ({})
        previewSelectionPending = previewActive
    }

    // Selection belongs to the page, not the image-ready item below.
    FrameAnimation {
        running: root.previewActive && root.previewSelectionPending
        onTriggered: {
            root.previewSelectionPending = false
            root.previewFrame = root.remote.trickplayForSeconds(root.editedValue)
        }
    }

    function supports(action) {
        return attached && commands.indexOf(action) >= 0
    }
    function row(key, label, icon, extra) {
        return Object.assign({
                                 key: key,
                                 label: label,
                                 icon: icon || "",
                                 enabled: true
                             }, extra || {})
    }
    function section(key, label) {
        return row("section:" + key, label, "", {
                       section: true,
                       enabled: false
                   })
    }
    function deviceRows() {
        const result = compact ? [] : [row("chooser", choosing ? qsTr("Hide device chooser") : qsTr(
                                                                     "Choose playback device"), "devices")]
        if (choosing) {
            // Local is always first, independent of progressive discovery order.
            result.push(row("target:", qsTr("This device"), "tv", {
                                targetId: "",
                                checked: !attached
                            }))
            for (const target of remote.targets || []) {
                if (!target.id)
                    continue
                result.push(row("target:" + target.id, target.name, "cast", {
                                    targetId: target.id,
                                    detail: target.detail || "",
                                    checked: target.id === remote.selectedTargetId
                                }))
            }
            result.push(row("refresh", qsTr("Refresh devices"), "refresh"))
        }
        if (attached) {
            result.unshift(section("devices", qsTr("Devices")))
            if (selected.customControls)
                result.push(row("advanced", qsTr("Advanced device controls"), "settings_remote"))
            if (!choosing)
                result.push(row("disconnect", qsTr("Control this device instead"), "tv"))
        }
        return result
    }
    function buildRows() {
        const result = compact || !attached ? deviceRows() : []
        if (!attached) {
            result.push(row("local", qsTr("Browse and play on this device"), "home"))
            return result
        }
        const volume = supports("volume") && snapshot.volume !== undefined
        const mute = supports("mute") && snapshot.muted !== undefined
        if (volume || mute)
            result.push(section("sound", qsTr("Sound")))
        if (volume)
            result.push(row("volume", qsTr("Volume"), "volume_up", {
                                adjustable: true
                            }))
        if (mute)
            result.push(row("mute", snapshot.muted ? qsTr("Unmute") : qsTr("Mute"), "volume_off", {
                                command: {
                                    action: "mute",
                                    value: !snapshot.muted
                                }
                            }))
        for (const kind of ["audio", "subtitle"]) {
            if (!supports(kind + "Track"))
                continue
            const tracks = snapshot[kind + "Tracks"] || []
            if (kind === "audio" && !tracks.length)
                continue
            result.push(section(kind, kind === "audio" ? qsTr("Audio") : qsTr("Subtitles")))
            if (kind === "subtitle")
                result.push(row("subtitle:off", qsTr("Off"), "subtitles", {
                                    checked: tracks.length > 0 && !tracks.some(track => track.selected),
                                    command: {
                                        action: "subtitleTrack",
                                        trackId: null
                                    }
                                }))
            for (const track of tracks)
                result.push(row(kind + ":" + track.id, track.label, kind === "audio" ? "audiotrack" : "subtitles", {
                                    checked: track.selected,
                                    command: {
                                        action: kind + "Track",
                                        trackId: track.id
                                    }
                                }))
        }
        const transfer = localPlayer.sessionActive && supports("play")
        const shuffle = supports("shuffle") && snapshot.shuffled !== undefined
        if (transfer || supports("stop") || supports("repeat") || shuffle)
            result.push(section("playback", qsTr("Playback")))
        if (transfer)
            result.push(row("transfer", qsTr("Transfer this device’s playback here"), "cast"))
        if (supports("stop"))
            result.push(row("stop", qsTr("Stop"), "stop", {
                                command: {
                                    action: "stop"
                                }
                            }))
        if (supports("repeat")) {
            const modes = ["RepeatNone", "RepeatAll", "RepeatOne"]
            const labels = [qsTr("Repeat: Off"), qsTr("Repeat: All"), qsTr("Repeat: One")]
            const current = Math.max(0, modes.indexOf(snapshot.repeatMode))
            result.push(row("repeat", labels[current], "repeat", {
                                command: {
                                    action: "repeat",
                                    mode: modes[(current + 1) % modes.length]
                                }
                            }))
        }
        if (shuffle)
            result.push(row("shuffle", snapshot.shuffled ? qsTr("Shuffle: On") : qsTr("Shuffle: Off"), "shuffle", {
                                command: {
                                    action: "shuffle",
                                    value: !snapshot.shuffled
                                }
                            }))
        if (queueAvailable) {
            result.push(section("queue", qsTr("Queue")))
            result.push(row("queue", queueOpen ? qsTr("Hide queue") : qsTr("Show queue"), "queue_music"))
        }
        if (queueAvailable && queueOpen) {
            const entries = remote.queue || []
            const remove = selected.queueEditing !== "none" && supports("queueRemove")
            const move = selected.queueEditing !== "none" && supports("queueMove")
            if (selected.queueEditing === "replace" && (remove || move) && snapshot.currentEntryId)
                result.push(row("queueHint", qsTr("Moving or removing a title briefly interrupts playback."), "", {
                                    enabled: false
                                }))
            for (let i = 0; i < entries.length; ++i) {
                const entry = entries[i]
                const entryId = entry.entryId
                const loadAdjacent = move && i + 1 === entries.length && remote.queueHasMore
                result.push(row("entry:" + entryId, entry.title, "", {
                                    entry: entry,
                                    position: i + 1,
                                    loadAdjacent: loadAdjacent,
                                    command: supports("queuePlay") ? {
                                                                         action: "queuePlay",
                                                                         entryId: entryId
                                                                     } : null,
                                    remove: remove ? {
                                                         action: "queueRemove",
                                                         entryId: entryId
                                                     } : null,
                                    up: move && i > 0 ? {
                                                            action: "queueMove",
                                                            entryId: entryId,
                                                            index: i - 1,
                                                            afterEntryId: i > 1 ? entries[i - 2].entryId : null
                                                        } : null,
                                    down: move && i + 1 < entries.length ? {
                                                                               action: "queueMove",
                                                                               entryId: entryId,
                                                                               index: i + 1,
                                                                               afterEntryId: entries[i + 1].entryId
                                                                           } : null
                                }))
            }
            if (remote.queueHasMore)
                result.push(row("more", qsTr("Load more"), "expand_more", {
                                    enabled: !remote.queueBusy
                                }))
            result.push(row("queueRefresh", qsTr("Refresh queue"), "refresh", {
                                enabled: !remote.queueBusy
                            }))
        }
        if (!compact)
            result.push(...deviceRows())
        return result
    }
    function syncVisibility() {
        RemoteVisibility.update(root, visible)
    }
    onVisibleChanged: syncVisibility()
    onChoosingChanged: syncVisibility()
    onQueueOpenChanged: {
        if (!queueOpen)
            pendingEdit = null
        syncVisibility()
    }
    onAttachedChanged: {
        editingKey = ""
        if (!attached) {
            choosing = true
            queueOpen = false
        }
        syncVisibility()
    }
    Connections {
        target: root.remote
        ignoreUnknownSignals: true
        function onTrickplayChanged() {
            if (!root.previewActive)
                root.previewFrame = ({})
            root.previewSelectionPending = root.previewActive
        }
        function onQueueChanged() {
            // A state poll can arrive between command completion and the
            // replacement queue. Retire the edit only after the rows update.
            const edit = root.pendingEdit
            if (edit)
                Qt.callLater(() => {
                    if (root.pendingEdit === edit && !root.editingQueue)
                        root.pendingEdit = null
                })
        }
    }
    Component.onCompleted: {
        syncVisibility()
        if (transport.length && !compact)
            focusTransport()
    }
    Component.onDestruction: {
        if (customContext)
            customContext.close()
        RemoteVisibility.update(root, false)
    }
    // ListView owns the same model throughout discovery, polls and button
    // presses. Only structural changes touch it. Delegates read live data by
    // index, so changed labels and checked states never reset the viewport.
    ListModel {
        id: menu
    }
    onRowsChanged: {
        let first = 0
        while (first < menu.count && first < rows.length && menu.get(first).key === rows[first].key)
            ++first
        let tail = 0
        while (tail < menu.count - first && tail < rows.length - first && menu.get(menu.count - tail - 1).key
               === rows[rows.length - tail - 1].key)
            ++tail
        if (first + tail < menu.count)
            menu.remove(first, menu.count - first - tail)
        for (let i = first; i < rows.length - tail; ++i)
            menu.insert(i, {
                            key: rows[i].key,
                            kind: rows[i].entry ? "entry" : rows[i].key
                        })
        const edit = pendingEdit
        let focused = rows.find(entry => entry.key === focusedKey)
        if (!focused && !headerFocused) {
            if (attached && edit?.key === focusedKey) {
                // Replacing a queue can give every occurrence a new ID.
                const destination = remote.queue[Math.min(edit.index, remote.queue.length - 1)]
                // A failed poll can empty the list until the edit reloads it.
                if (!destination && (remote.commandBusy || remote.queueBusy))
                    return
                const selectedAction = queueAction
                const moved = edit.action !== "remove" && edit.itemId && remote.queue[edit.index]?.itemId
                      === edit.itemId
                focusedKey = destination ? "entry:" + destination.entryId : "queue"
                if (moved)
                    queueAction = selectedAction
            } else if (attached && focusedKey.startsWith("entry:")) {
                const next = rows[menuAnchor]?.entry ? rows[menuAnchor] : rows[menuAnchor - 1]
                focusedKey = next?.entry ? next.key : "queue"
            } else
                focusedKey = rows[lastFocusedIndex]?.key || ""
            focused = rows.find(entry => entry.key === focusedKey)
            editingKey = ""
            Qt.callLater(revealFocusedRow)
        }
        if (queueAction && !hasAction(focused, queueAction)) {
            const other = queueAction === "up" ? "down" : "up"
            queueAction = queueAction !== "remove" && hasAction(focused, other) ? other : ""
            if (!queueAction)
                moveMenuOpen = false
        }
    }
    onSeekKnownChanged: if (!seekKnown && focusedKey === "seek") {
                            editingKey = ""
                            focusMenu(lastFocusedIndex)
                        }
    onTransportChanged: if (!headerFocused && focusedIndex < 0 && rows.length && pendingEdit?.key !== focusedKey)
                            focusMenu(lastFocusedIndex)
    function revealFocusedRow() {
        if (visible && Metrics.keyboardFocusActive && focusedIndex >= 0) {
            list.forceLayout()
            list.positionViewAtIndex(focusedIndex, ListView.Contain)
        }
    }
    function actionable(entry) {
        if (!entry || !entry.enabled)
            return false
        if (entry.entry)
            return Boolean(entry.command) && !remote.queueBusy && !remote.commandBusy
        if (entry.command?.action === "stop")
            return true
        if (entry.command || entry.key === "transfer")
            return !remote.commandBusy
        return !remote.busy || (entry.key !== "refresh" && !entry.targetId)
    }
    function timeLabel(seconds) {
        if (!isFinite(seconds))
            return qsTr("Unknown")
        const whole = Math.max(0, Math.floor(seconds))
        const hours = Math.floor(whole / 3600)
        const minutes = Math.floor((whole % 3600) / 60)
        const secs = whole % 60
        const pad = value => (value < 10 ? "0" : "") + value
        return hours > 0 ? hours + ":" + pad(minutes) + ":" + pad(secs) : minutes + ":" + pad(secs)
    }
    function adjustmentValue(key) {
        return key === editingKey ? editedValue : key === "seek" ? Number(remote.positionTicks) / 10000000 : Number(
                                                                       snapshot.volume)
    }
    function beginEditing(key) {
        if (editingKey === key)
            return
        editingKey = ""
        editedValue = adjustmentValue(key)
        editingKey = key
    }
    function adjust(key, direction) {
        beginEditing(key)
        const maximum = key === "seek" ? Math.floor(Number(remote.runtimeTicks) / 10000000) : 100
        editedValue = Math.max(0, Math.min(maximum, editedValue + direction * (key === "seek" ? 10 : 5)))
    }
    function commitEditing() {
        if (!editingKey)
            return
        if (editingKey === "seek")
            remote.send({
                            action: "seek",
                            positionTicks: String(Math.round(editedValue * 10000000))
                        })
        else
            remote.send({
                            action: "volume",
                            value: Math.round(editedValue)
                        })
        editingKey = ""
    }
    function changeByStep(key, direction) {
        adjust(key, direction)
        commitEditing()
    }
    function focusTransport() {
        focusedKey = transport.includes("toggle") ? "toggle" : transport[0] || (seekKnown ? "seek" :
                                                                                            rows[lastFocusedIndex]?.key
                                                                                            || "")
    }
    function transportEnabled(key) {
        if (key === "back" || key === "forward")
            return !remote.seekBlocked
        return key === "toggle" || !remote.commandBusy
    }
    function pressTransport(key) {
        if (!transportEnabled(key))
            return
        editingKey = ""
        // A skip from the transport must leave the queue selection in place.
        if (!focusedRow?.entry || key === "toggle")
            focusedKey = key
        InputKeys.focus(root)
        if (key === "back" || key === "forward")
            remote.seekRelativeMs(key === "back" ? -10000 : 10000)
        else
            remote.send({
                            action: key === "toggle" ? toggleAction : key
                        })
    }
    function hasAction(row, action) {
        return Boolean(row?.entry && (row[action] || (action === "down" && row.loadAdjacent)))
    }
    function stepAction(step) {
        const actions = ["", "up", "down", "remove"].filter(action => !action || hasAction(focusedRow, action))
        const next = actions[actions.indexOf(queueAction) + step]
        if (next !== undefined)
            queueAction = next
    }
    function queueCommand(row, action) {
        if (!hasAction(row, action) || remote.queueBusy || remote.commandBusy)
            return
        editingKey = ""
        focusedKey = row.key
        queueAction = action
        moveMenuOpen = false
        if (action === "down" && row.loadAdjacent) {
            remote.requestQueuePage(false)
            return
        }
        pendingEdit = {
            key: row.key,
            itemId: row.entry.itemId,
            action: action,
            index: action === "remove" ? row.position - 1 : row[action].index
        }
        remote.send(row[action])
    }
    function perform(entry) {
        if (!actionable(entry))
            return
        if (editingKey !== entry.key)
            editingKey = ""
        focusedKey = entry.key
        queueAction = ""
        if (entry.adjustable) {
            if (editingKey === entry.key)
                commitEditing()
            else
                beginEditing(entry.key)
        } else if (entry.targetId !== undefined) {
            remote.selectTarget(entry.targetId)
        } else if (entry.command)
            remote.send(entry.command)
        else if (entry.key === "chooser")
            choosing = !choosing
        else if (entry.key === "refresh")
            remote.refreshTargets()
        else if (entry.key === "transfer")
            app.transferPlaybackToRemote()
        else if (entry.key === "queue")
            queueOpen = !queueOpen
        else if (entry.key === "more")
            remote.requestQueuePage(false)
        else if (entry.key === "queueRefresh")
            remote.requestQueuePage(true)
        else if (entry.key === "advanced") {
            if (compact && remote.createAdvancedControls)
                customContext = remote.createAdvancedControls()
            else
                remote.openAdvancedControls()
        } else if (entry.key === "disconnect" || entry.key === "local") {
            remote.disconnectTarget()
            if (entry.key === "local" && shell)
                shell.goHome()
        }
    }
    function activate() {
        if (customContext)
            customSurface.activate()
        else if (focusedKey === "seek" && seekKnown && !remote.seekBlocked) {
            if (editingKey === "seek")
                commitEditing()
            else
                beginEditing("seek")
        } else if (transport.includes(focusedKey))
            pressTransport(focusedKey)
        else if (queueAction)
            queueCommand(focusedRow, queueAction)
        else
            perform(focusedRow)
    }
    function back() {
        if (customContext) {
            customContext.close()
            customContext = null
            return true
        }
        if (editingKey) {
            editingKey = ""
            return true
        }
        if (moveMenuOpen) {
            moveMenuOpen = false
            queueAction = ""
            return true
        }
        if (queueOpen) {
            queueOpen = false
            focusedKey = "queue"
            return true
        }
        return false
    }
    function routeKey(key, phase, repeat) {
        if (customContext)
            return customSurface.routeKey(key, phase, repeat)
        if (!InputKeys.isDirection(key))
            return false
        if (phase === "release")
            return true
        if (moveMenuOpen) {
            const action = key === Qt.Key_Up ? "up" : key === Qt.Key_Down ? "down" : ""
            if (action && hasAction(focusedRow, action))
                queueAction = action
            return true
        }
        const control = transport.indexOf(focusedKey)
        if (InputKeys.isHorizontal(key)) {
            const step = key === Qt.Key_Right ? 1 : -1
            if (editingKey)
                adjust(editingKey, step)
            else if (control >= 0 && transport[control + step])
                focusedKey = transport[control + step]
            else if (focusedRow?.entry && (step > 0 || queueAction))
                stepAction(step)
            else if (twoPanes && !headerFocused && step < 0)
                focusTransport()
            else if (twoPanes && headerFocused && step > 0)
                focusMenu(lastFocusedIndex)
            return true
        }
        if (editingKey)
            commitEditing()
        const down = key === Qt.Key_Down
        const step = down ? 1 : -1
        const next = menuIndex(focusedIndex + step, step)
        if (down && focusedKey === "seek" && transport.length)
            focusTransport()
        else if (next >= 0)
            focusMenu(next)
        else if (!down && focusedIndex >= 0 && transport.length)
            focusTransport()
        else if (!down && focusedKey !== "seek" && seekKnown)
            focusedKey = "seek"
        else if (!down && shell)
            shell.focusNavBar()
        return true
    }
    function menuIndex(index, step) {
        while (rows[index]?.section || rows[index]?.key === "queueHint")
            index += step
        return rows[index] ? index : -1
    }
    function focusMenu(index) {
        const next = menuIndex(Math.min(rows.length - 1, Math.max(0, index)), 1)
        if (next >= 0) {
            focusedKey = rows[next].key
            revealFocusedRow()
        }
    }

    Rectangle {
        anchors.fill: parent
        color: root.compact ? Theme.bgRaised : Theme.bg
        radius: root.compact ? Theme.radiusPanel : 0
        border.width: root.compact ? Theme.hoverBorderWidth : 0
        border.color: Theme.borderStrong
        MouseArea {
            anchors.fill: parent
            enabled: root.compact
            acceptedButtons: Qt.AllButtons
            onWheel: wheel => wheel.accepted = true
        }
    }
    component TransportButton: IconButton {
        required property string control
        objectName: "remote-" + control
        visible: root.transport.includes(control)
        enabled: root.transportEnabled(control)
        Layout.preferredWidth: root.buttonSize
        Layout.preferredHeight: root.buttonSize
        selected: control === "toggle"
        chromeless: selected
        iconRatio: selected ? 0.86 : 0.66
        focused: Metrics.keyboardFocusActive && root.focusedKey === control
        focusOnClick: false
        Accessible.focused: focused
        onClicked: root.pressTransport(control)
    }

    GridLayout {
        id: layout
        anchors.fill: parent
        anchors.margins: root.inset
        visible: !root.customContext
        columns: root.twoPanes ? 2 : 1
        rowSpacing: columnSpacing
        columnSpacing: root.compact ? Metrics.scaled(8) : Metrics.gapPx
        Surface {
            id: panel
            readonly property int padding: root.compact ? Metrics.scaled(6) : Metrics.scaled(14)
            readonly property bool stacked: root.twoPanes && layout.height > Metrics.scaled(540)
            Layout.fillWidth: true
            Layout.preferredWidth: root.twoPanes ? layout.width * 0.46 : layout.width
            Layout.fillHeight: root.twoPanes
            implicitHeight: controls.implicitHeight + padding * 2
            baseColor: root.compact ? Theme.bgRaised : Theme.bgPanel
            ColumnLayout {
                id: controls
                anchors.verticalCenter: parent.verticalCenter
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.margins: panel.padding
                height: panel.stacked ? panel.height - 2 * panel.padding : implicitHeight
                spacing: root.compact ? 0 : Metrics.scaled(8)
                GridLayout {
                    Layout.fillWidth: true
                    Layout.fillHeight: panel.stacked
                    columns: panel.stacked ? 1 : 2
                    rowSpacing: Metrics.scaled(18)
                    columnSpacing: Metrics.scaled(16)
                    ArtworkImage {
                        objectName: "remoteArtwork"
                        visible: source.toString().length > 0
                        picture: Artwork.source(root.snapshot.artwork || "")
                        Layout.alignment: Qt.AlignHCenter
                        Layout.fillHeight: panel.stacked
                        Layout.preferredHeight: panel.stacked ? Math.min(layout.height * 0.42, controls.width * 0.86) :
                                                                Metrics.scaled(root.compact || root.twoPanes ? 72 : 120)
                        Layout.preferredWidth: panel.stacked ? controls.width : Layout.preferredHeight * 2 / 3
                        fillMode: Image.PreserveAspectFit
                        asynchronous: true
                        Accessible.ignored: true
                    }
                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.fillHeight: false
                        Layout.alignment: panel.stacked ? Qt.AlignBottom : Qt.AlignVCenter
                        spacing: Metrics.scaled(4)
                        AppText {
                            objectName: "remoteTitle"
                            Layout.fillWidth: true
                            text: root.attached ? root.snapshot.title || (root.snapshot.state === "stopped" ? qsTr(
                                                                                                                  "Nothing playing") :
                                                                                                              qsTr("Remote media")) :
                                                  qsTr("Playback devices")
                            horizontalAlignment: panel.stacked ? Text.AlignHCenter : Text.AlignLeft
                            font.pixelSize: Metrics.scaled(root.compact ? 21 : 28)
                            font.weight: Font.DemiBold
                            elide: Text.ElideRight
                        }
                        AppText {
                            objectName: "remoteDevice"
                            Layout.fillWidth: true
                            text: root.attached ? [root.selected.name || qsTr("Remote playback"), root.snapshot.state || qsTr(
                                                       "Connecting")].join(" · ") : qsTr(
                                                      "Choosing a device does not start or transfer playback.")
                            horizontalAlignment: panel.stacked ? Text.AlignHCenter : Text.AlignLeft
                            wrapMode: root.attached ? Text.NoWrap : Text.WordWrap
                            font.pixelSize: Metrics.bodySizePx
                            color: Theme.textSecondary
                            elide: Text.ElideRight
                        }
                    }
                }
                PlayerSeekBar {
                    id: timeline
                    objectName: "remoteSeekBar"
                    visible: root.seekKnown
                    enabled: !root.remote.seekBlocked
                    opacity: enabled ? 1 : 0.6
                    Layout.preferredHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(76))
                    duration: Number(root.remote.runtimeTicks) / 10000000
                    position: root.adjustmentValue("seek")
                    formatClock: root.timeLabel
                    focused: root.editingKey === "seek" || (Metrics.keyboardFocusActive && root.focusedKey === "seek")
                    Accessible.role: Accessible.Slider
                    Accessible.name: qsTr("Position")
                    Accessible.description: root.timeLabel(position) + " / " + root.timeLabel(duration)
                    Accessible.focusable: true
                    Accessible.focused: focused
                    Accessible.onIncreaseAction: root.changeByStep("seek", 1)
                    Accessible.onDecreaseAction: root.changeByStep("seek", -1)
                    MouseArea {
                        anchors.fill: parent
                        preventStealing: true
                        function scrub(x) {
                            root.editedValue = timeline.duration * Math.max(0, Math.min(1, x / width))
                        }
                        onPressed: mouse => {
                            root.focusedKey = "seek"
                            root.beginEditing("seek")
                            scrub(mouse.x)
                        }
                        onPositionChanged: mouse => {
                            if (pressed && root.editingKey === "seek")
                                scrub(mouse.x)
                        }
                        onReleased: mouse => {
                            if (root.editingKey === "seek") {
                                scrub(mouse.x)
                                root.commitEditing()
                            }
                        }
                        onCanceled: root.editingKey = ""
                    }
                    Item {
                        id: seekPreview
                        readonly property bool ready: root.previewFrame.available === true
                        readonly property real previewScale: typeof Settings !== "undefined" ? Math.max(25, Math.min(200,
                                                                                                                     Number(Settings.values["playback/trickplayPreviewScalePercent"])
                                                                                                                     || 100))
                                                                                               / 100 : 1
                        readonly property real aspect: ready && root.previewFrame.height > 0 ? root.previewFrame.width
                                                                                               / root.previewFrame.height :
                                                                                               16 / 9
                        visible: ready && seekPreviewImage.ready
                        anchors.bottom: parent.top
                        anchors.horizontalCenter: parent.horizontalCenter
                        width: Math.min(Metrics.scaled(320) * previewScale, parent.width, Math.max(0, timeline.y)
                                        * aspect)
                        height: ready ? width / aspect : 0
                        clip: true
                        TrickplayPreviewItem {
                            id: seekPreviewImage
                            objectName: "remoteTrickplayTexture"
                            anchors.fill: parent
                            source: seekPreview.ready ? root.previewFrame.url : ""
                            crop: seekPreview.ready ? Qt.rect(-root.previewFrame.offsetX, -root.previewFrame.offsetY,
                                                              root.previewFrame.width, root.previewFrame.height) :
                                                      Qt.rect(0, 0, 0, 0)
                        }
                    }
                }
                RowLayout {
                    visible: root.transport.length > 0
                    Layout.fillHeight: false
                    Layout.alignment: Qt.AlignHCenter
                    spacing: Math.max(0, Math.min(Metrics.scaled(16), (controls.width - 5 * root.buttonSize) / 4))
                    TransportButton {
                        control: "previous"
                        iconName: "skip_previous"
                        accessibleName: qsTr("Previous")
                    }
                    TransportButton {
                        control: "back"
                        iconName: "fast_rewind"
                        accessibleName: qsTr("Back 10 seconds")
                    }
                    TransportButton {
                        control: "toggle"
                        iconName: root.toggleAction === "unpause" ? "play_arrow" : "pause"
                        accessibleName: root.toggleAction === "unpause" ? qsTr("Play") : qsTr("Pause")
                    }
                    TransportButton {
                        control: "forward"
                        iconName: "fast_forward"
                        accessibleName: qsTr("Forward 10 seconds")
                    }
                    TransportButton {
                        control: "next"
                        iconName: "skip_next"
                        accessibleName: qsTr("Next")
                    }
                }
            }
        }
        ColumnLayout {
            Layout.fillWidth: true
            Layout.preferredWidth: root.twoPanes ? layout.width * 0.54 : layout.width
            Layout.fillHeight: true
            spacing: Metrics.scaled(8)
            AppText {
                objectName: "remoteControlHint"
                Layout.fillWidth: true
                visible: root.remote.problem.length > 0 || (!root.compact && (!root.queueOpen || root.editingKey)
                                                            && Metrics.keyboardFocusActive && !Metrics.pointerActive &&
                                                            !Metrics.coarsePointer && !Platform.touchscreen)
                text: root.remote.problem || (root.editingKey ? qsTr("Left and Right adjust. OK saves. Back cancels.") :
                                                                qsTr("Use the arrows to choose a control. OK activates or edits."))
                color: root.remote.problem ? Theme.errorText : Theme.textSecondary
                font.pixelSize: Metrics.bodySizePx
                wrapMode: Text.WordWrap
            }
            ListView {
                id: list
                ReaderView {
                    id: reader
                    content: list.contentItem
                }
                objectName: "remoteControlsList"
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                // A poll can remove a row while ListView is creating it in
                // the background. Keep only visible rows so no pending
                // delegate refers to an index the menu has already dropped.
                cacheBuffer: 0
                model: menu
                currentIndex: Metrics.keyboardFocusActive ? root.focusedIndex : -1
                boundsBehavior: Flickable.StopAtBounds
                delegate: DelegateChooser {
                    role: "kind"
                    DelegateChoice {
                        roleValue: "queueHint"
                        AppText {
                            required property int index
                            width: list.width
                            bottomPadding: Metrics.scaled(6)
                            text: root.rows[index]?.label || ""
                            color: Theme.textMuted
                            font.pixelSize: Metrics.metaSizePx
                            wrapMode: Text.WordWrap
                        }
                    }
                    DelegateChoice {
                        roleValue: "entry"
                        PlayerQueueRow {
                            readerActive: reader.active
                            required property int index
                            readonly property var dataRow: root.rows[index] || ({})
                            readonly property var media: dataRow.entry || ({})
                            activationItem: media
                            width: list.width
                            dp: Metrics.scaled
                            actionSize: Math.max(48, Metrics.controlHeightPx)
                            entryHeight: Math.max(actionSize, dp(Platform.isTV ? 78 : 62))
                            title: dataRow.label || ""
                            subtitle: media.subtitle || ""
                            entryType: media.itemType || ""
                            artworkUrl: media.artwork || ""
                            artShape: audio ? "square" : "poster"
                            artHeight: entryHeight - dp(4)
                            artSlotWidth: artHeight
                            showArt: width >= 420
                            compactActions: !showArt
                            runtimeTicks: media.runtimeTicks || 0
                            position: dataRow.position || 0
                            current: Boolean(media.entryId) && root.snapshot.currentEntryId === media.entryId
                            highlighted: Metrics.keyboardFocusActive && root.focusedKey === dataRow.key
                            actionFocus: highlighted && !root.moveMenuOpen ? root.queueAction : ""
                            pointerEnabled: !Platform.isTV && Metrics.pointerActive
                            playable: true
                            enabled: !root.remote.commandBusy && !root.editingQueue
                            busy: root.editingQueue && root.pendingEdit?.key === dataRow.key
                            opacity: enabled ? 1 : 0.6
                            activatable: root.actionable(dataRow)
                            editsEnabled: !root.remote.queueBusy
                            selectOnHold: false
                            canMoveUp: Boolean(dataRow.up)
                            canMoveDown: Boolean(dataRow.down || dataRow.loadAdjacent)
                            canRemove: Boolean(dataRow.remove)
                            loadAdjacent: Boolean(dataRow.loadAdjacent)
                            onActivated: root.perform(dataRow)
                            onMoveUpRequested: root.queueCommand(dataRow, "up")
                            onMoveDownRequested: root.queueCommand(dataRow, "down")
                            onRemoveRequested: root.queueCommand(dataRow, "remove")
                            onMoreRequested: {
                                root.editingKey = ""
                                root.focusedKey = dataRow.key
                                root.queueAction = canMoveUp ? "up" : "down"
                                root.moveMenuOpen = true
                            }
                            Accessible.role: Accessible.Button
                            Accessible.name: {
                                if (!readerActive)
                                    return ""
                                if (root.remote.queueHasMore)
                                    return (current ? qsTr("%1, %2, playing") : qsTr("%1, %2")).arg(title).arg(position)
                                return (current ? qsTr("%1, %2 of %3, playing") : qsTr("%1, %2 of %3")).arg(title).arg(
                                            position).arg(root.remote.queue.length)
                            }
                            Accessible.description: subtitle
                            Accessible.focusable: true
                            Accessible.focused: highlighted && !actionFocus && !root.moveMenuOpen
                            Accessible.onPressAction: root.perform(dataRow)
                        }
                    }
                    DelegateChoice {
                        roleValue: "volume"
                        RowLayout {
                            width: list.width
                            height: Math.max(Metrics.controlHeightPx, Metrics.scaled(54))
                            spacing: Metrics.scaled(12)
                            MaterialIcon {
                                name: "volume_up"
                                iconSize: Metrics.scaled(22)
                                iconColor: Theme.textSecondary
                                Accessible.ignored: true
                                Layout.leftMargin: Metrics.scaled(12)
                            }
                            AppText {
                                text: qsTr("Volume")
                                font.pixelSize: Metrics.bodySizePx
                            }
                            InlineSlider {
                                id: volume
                                objectName: "remoteVolume"
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                minimumInteractionHeight: 0
                                accented: true
                                to: 100
                                value: root.adjustmentValue("volume")
                                stepSize: 1
                                highlighted: Metrics.keyboardFocusActive && root.focusedKey === "volume"
                                onCommitted: value => {
                                    root.focusedKey = "volume"
                                    root.editingKey = "volume"
                                    root.editedValue = value
                                    root.commitEditing()
                                }
                                Accessible.role: Accessible.Slider
                                Accessible.name: qsTr("Volume")
                                Accessible.description: Math.round(effectiveValue) + "%"
                                Accessible.focusable: true
                                Accessible.focused: highlighted
                                Accessible.onIncreaseAction: root.changeByStep("volume", 1)
                                Accessible.onDecreaseAction: root.changeByStep("volume", -1)
                            }
                            AppText {
                                text: Math.round(volume.effectiveValue) + "%"
                                font.pixelSize: Metrics.bodySizePx
                                Layout.minimumWidth: Metrics.scaled(48)
                                horizontalAlignment: Text.AlignRight
                            }
                        }
                    }
                    DelegateChoice {
                        MenuRow {
                            required property int index
                            readonly property var entry: root.rows[index] || ({})
                            function activationKey() {
                                return InputKeys.actionKey(null, [entry.key, entry.command], actionable, root.targetId)
                            }
                            width: list.width
                            label: entry.label || ""
                            detail: entry.detail || ""
                            iconName: entry.icon || ""
                            section: Boolean(entry.section)
                            // Only headings can give up space on a short touch layout.
                            height: section && Metrics.mobileLayout ? Metrics.scaled(20) : baseRowHeight
                            checked: Boolean(entry.checked)
                            highlighted: Metrics.keyboardFocusActive && root.focusedKey === entry.key
                            actionable: root.actionable(entry)
                            enabled: section || actionable
                            onActivated: {
                                root.perform(entry)
                                InputKeys.focus(root)
                            }
                            Accessible.role: section ? Accessible.StaticText : Accessible.Button
                            Accessible.name: {
                                if (entry.command?.action === "audioTrack")
                                    return qsTr("Audio: %1").arg(label)
                                if (entry.command?.action === "subtitleTrack")
                                    return qsTr("Subtitles: %1").arg(label)
                                return label
                            }
                            Accessible.description: detail
                            Accessible.selected: checked
                            Accessible.focusable: actionable
                            Accessible.focused: highlighted
                            Accessible.onPressAction: root.perform(entry)
                        }
                    }
                }
                FastWheelHandler {
                    flickable: list
                }

                TouchScroll {
                    view: list
                }
            }
        }
    }
    Item {
        anchors.fill: parent
        visible: root.moveMenuOpen
        Item {
            anchors.fill: parent
            TapHandler {
                gesturePolicy: TapHandler.ReleaseWithinBounds
                onTapped: root.back()
            }
        }
        PopupMenuPanel {
            anchors.centerIn: parent
            width: Math.min(parent.width - 2 * root.inset, Metrics.scaled(320))
            open: root.moveMenuOpen
            openHeight: moves.implicitHeight + 2 * Metrics.scaled(8)
            Column {
                id: moves
                anchors.centerIn: parent
                width: parent.width - 2 * Metrics.scaled(8)
                AppText {
                    width: parent.width
                    padding: Metrics.scaled(10)
                    text: root.focusedRow?.label || ""
                    maximumLineCount: 1
                    elide: Text.ElideRight
                    font.pixelSize: Metrics.bodySizePx
                    font.weight: Font.DemiBold
                }
                Repeater {
                    model: ["up", "down"]
                    MenuRow {
                        required property string modelData
                        readonly property bool up: modelData === "up"
                        visible: root.hasAction(root.focusedRow, modelData)
                        label: up ? qsTr("Move up") : root.focusedRow?.loadAdjacent ? qsTr("Load more of the queue") : qsTr(
                                                                                          "Move down")
                        iconName: up ? "arrow_upward" : "arrow_downward"
                        minimumRowHeight: Math.max(48, Metrics.touchTargetPx)
                        highlighted: Metrics.keyboardFocusActive && root.queueAction === modelData
                        onActivated: root.queueCommand(root.focusedRow, modelData)
                        Accessible.role: Accessible.MenuItem
                        Accessible.focused: highlighted
                        Accessible.name: !up && root.focusedRow?.loadAdjacent ? label : (up ? qsTr("Move %1 up") : qsTr(
                                                                                                  "Move %1 down")).arg(
                                                                                    root.focusedRow?.label || "")
                        Accessible.onPressAction: activated()
                    }
                }
            }
        }
    }
    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Metrics.scaled(12)
        visible: root.customContext !== null
        ActionButton {
            text: qsTr("Back to devices")
            kind: "flat"
            iconName: "arrow_back"
            onClicked: root.back()
        }
        ProviderSurface {
            id: customSurface
            focus: visible
            Layout.fillWidth: true
            Layout.fillHeight: true
            embedded: true
            context: root.customContext
            onFinished: {
                root.customContext = null
                InputKeys.focus(root)
            }
        }
    }
}
