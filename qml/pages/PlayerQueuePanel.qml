import QtQuick
import Spool
import "../primitives"
import "../theme"

// The queue as a right-edge sheet over live video, replacing the dropdown that
// borrowed the playback-settings menu. Built on the SubtitleSettingsPanel
// shape: a Surface anchored to the list rather than the parent, so the panel
// hugs the edge and leaves the picture it is queueing against on screen.
//
// The list shows PlayQueue.outline rather than the queue itself: runs the
// queue filled in for itself are folded, so starting an episode of a long
// series no longer opens onto several hundred rows. Rows here are outline
// rows, and the two index spaces are kept apart on purpose -- everything that
// edits the queue speaks in source rows, and everything that moves focus
// speaks in outline rows, with sourceRowAt/rowForSourceRow between them.
FocusScope {
    id: root

    required property var overlay

    readonly property var queue: PlayQueue
    readonly property var outline: PlayQueue.outline
    // Editing works in a SyncPlay group too: AppController publishes the change
    // to the server and the group's broadcast settles everyone's queue.
    readonly property bool editable: true
    readonly property bool shuffleAvailable: root.overlay.shuffleAvailable

    // A picked-up block, whether by remote or by pointer. Both funnel through
    // the same preview/commit pair so there is one reorder path to reason
    // about, and both speak in source rows because that is what the queue
    // itself understands. A single row is a block of one.
    property int grabbedRow: -1
    property int grabbedCount: 0
    property int grabbedOrigin: -1
    property bool previewed: false
    property bool pointerDragging: false
    property bool removeFocused: false
    property var pendingRemoval: null
    onVisibleChanged: if (!visible)
                          pendingRemoval = null

    function entryId(index) {
        const entry = queue.get(index)
        return entry.playlistItemId || entry.movieId
    }

    // The group can refuse the request or change another row first. Only
    // settle focus for the requested entry disappearing in this update.
    Connections {
        target: root.queue
        function onQueueChanged() {
            const request = root.pendingRemoval
            root.pendingRemoval = null
            if (!request || !root.visible || root.queue.count !== request.count - 1)
                return
            // Removing another row either leaves this entry where it was
            // or shifts it one place toward the head.
            if (root.overlay.syncPlayActive && ((request.index < root.queue.count && root.entryId(request.index)
                                                 === request.id) || (request.index > 0 && root.entryId(request.index - 1)
                                                                     === request.id)))
                return
            root.settleFocusAfterRemoval(request.row)
        }
    }
    readonly property bool reordering: grabbedRow >= 0

    signal dismissed
    signal addRequested

    // A sheet takes a share of the picture it is queueing against, capped so
    // a wide window does not hand it half the film. A window narrow enough
    // that a share of it would not hold a row of episode text gets the sheet
    // over the whole screen instead, which is the phone form of the same rule.
    readonly property real panelWidth: {
        const available = parent ? parent.width : 0
        if (Metrics.lane(available) === "compact")
            return available
        return Math.min(Math.round(available * 0.42), Metrics.scaled(430))
    }
    readonly property alias room: panelSurface.room
    property alias controlsRoom: panelSurface.controlsRoom
    property alias controlsTop: panelSurface.controlsTop
    readonly property alias sheet: panelSurface.sheet
    readonly property alias coversControls: panelSurface.coversControls
    readonly property real sheetTop: panelSurface.sheetTop + panelSurface.slide
    readonly property real occupiedWidth: visible ? Math.min(width, Math.max(0, width - panelSurface.x)) : 0

    function focusSourceRow(sourceRow) {
        const target = root.outline.rowForSourceRow(sourceRow)
        removeFocused = false
        list.currentIndex = Math.max(0, Math.min(target < 0 ? 0 : target, list.count - 1))
        InputKeys.focus(list)
    }

    function settleFocusAfterRemoval(preferredOutlineRow) {
        removeFocused = false
        if (list.count <= 0) {
            list.currentIndex = -1
            addButton.forceActiveFocus()
            return
        }
        list.currentIndex = Math.max(0, Math.min(preferredOutlineRow, list.count - 1))
        InputKeys.focus(list)
    }

    function removeAtOutlineRow(outlineRow) {
        if (outlineRow < 0 || outlineRow >= list.count)
            return false
        const sourceRow = root.outline.sourceRowAt(outlineRow)
        if (sourceRow < 0)
            return false
        removeFocused = false
        pendingRemoval = {
            "row": outlineRow,
            "count": queue.count,
            "index": sourceRow,
            "id": entryId(sourceRow)
        }
        App.removeQueueItem(sourceRow)
        return true
    }

    // Kept for the overlay's existing call, which knows only about the queue.
    function focusRow(index) {
        focusSourceRow(index)
    }

    function spanAt(row) {
        return root.outline.groupSpanAt(row)
    }

    function beginGrab(row) {
        const span = spanAt(row)
        if (Number(span.count) <= 0)
            return false
        root.grabbedRow = Number(span.first)
        root.grabbedCount = Number(span.count)
        root.grabbedOrigin = Number(span.first)
        return true
    }

    function endGrab() {
        root.grabbedRow = -1
        root.grabbedCount = 0
        root.grabbedOrigin = -1
        root.previewed = false
    }

    function previewMoveTo(sourceRow) {
        if (grabbedRow < 0 || sourceRow === grabbedRow)
            return false
        if (!App.previewQueueMoveRange(grabbedRow, grabbedCount, sourceRow, previewed))
            return false
        previewed = true
        grabbedRow = sourceRow
        return true
    }

    function cancelReorder(closing = false) {
        if (grabbedRow < 0)
            return false
        const undone = grabbedRow !== grabbedOrigin && App.previewQueueMoveRange(grabbedRow, grabbedCount, grabbedOrigin,
                                                                                 true)
        const origin = grabbedOrigin
        endGrab()
        pointerDragging = false
        list.interactive = true
        if (!closing)
            focusSourceRow(origin)
        else if (undone)
            App.toastMessage(qsTr("Queue move undone"), false)
        return true
    }

    function dropReorder() {
        if (grabbedRow < 0)
            return false
        App.commitQueueMoveRange(grabbedOrigin, grabbedCount, grabbedRow)
        const landed = grabbedRow
        endGrab()
        pointerDragging = false
        list.interactive = true
        focusSourceRow(landed)
        return true
    }

    // Where a block would land if it were let go over this outline row. The
    // block is lifted out first, so a row below it has already shifted up by
    // the block's own size -- which is why the two directions differ.
    function dropTargetFor(row) {
        const span = spanAt(row)
        const first = Number(span.first)
        const count = Number(span.count)
        if (first < 0 || count <= 0 || first === grabbedRow)
            return -1
        if (first > grabbedRow)
            return first + count - grabbedCount
        return first
    }

    function dragToScenePosition(sceneY) {
        if (grabbedRow < 0)
            return
        const local = list.mapFromItem(null, 0, sceneY)
        const row = list.indexAt(list.width / 2, local.y + list.contentY)
        if (row < 0)
            return
        const target = dropTargetFor(row)
        if (target >= 0)
            previewMoveTo(target)
    }

    function stepGrabbed(delta) {
        const at = root.outline.rowForSourceRow(grabbedRow)
        const neighbour = at + delta
        if (at < 0 || neighbour < 0 || neighbour >= list.count)
            return true
        const target = dropTargetFor(neighbour)
        if (target >= 0 && previewMoveTo(target)) {
            const moved = root.outline.rowForSourceRow(grabbedRow)
            list.currentIndex = moved
            list.positionViewAtIndex(moved, ListView.Contain)
        }
        return true
    }

    // KeyRouter defers activation to key release for any target that owns a
    // longPress member, so VideoSurface only advertises one while this panel is
    // open. Returning false here leaves the press behaving normally.
    function activationKey() {
        if (shuffleButton.activeFocus)
            return InputKeys.actionKey(null, "shuffle", shuffleAvailable)
        if (addButton.activeFocus)
            return "add"
        const current = list.currentItem
        const action = grabbedRow >= 0 ? "drop" : current?.folded ? "expand" : removeFocused ? "remove" : "play"
        return InputKeys.actionKey(current?.entry, action, Boolean(current), list.currentIndex)
    }

    function longPress() {
        if (!editable || grabbedRow >= 0 || list.count < 2)
            return false
        if (list.currentIndex < 0 || list.currentIndex >= list.count)
            return false
        return beginGrab(list.currentIndex)
    }

    // Reached on the release that completed the grab gesture. Dropping here
    // would undo the pick-up the user just made.
    function finishOpeningGesture() {
    }

    function toggleCurrentGroup() {
        if (list.currentIndex < 0)
            return false
        const sourceRow = root.outline.sourceRowAt(list.currentIndex)
        const folded = list.count
        if (!root.outline.toggleGroup(list.currentIndex))
            return false
        // The row that drew the band is still the row it was; keep the cursor
        // on it so opening a run does not throw focus somewhere else.
        focusSourceRow(sourceRow)
        list.revealUnfolded(list.currentIndex, list.count - folded)
        return true
    }

    function activate() {
        if (grabbedRow >= 0) {
            dropReorder()
            return
        }
        if (shuffleButton.activeFocus) {
            if (shuffleAvailable)
                root.queue.shuffled = !root.queue.shuffled
            return
        }
        if (addButton.activeFocus) {
            root.addRequested()
            return
        }
        if (list.currentIndex < 0 || list.currentIndex >= list.count)
            return
        // A folded row stands for a whole run, so there is nothing single to
        // play: opening it is the only thing activation can sensibly mean.
        if (list.currentItem && list.currentItem.folded) {
            toggleCurrentGroup()
            return
        }
        if (removeFocused) {
            removeAtOutlineRow(list.currentIndex)
            return
        }
        App.playQueueItem(root.outline.sourceRowAt(list.currentIndex))
    }

    function back() {
        if (cancelReorder())
            return true
        if (removeFocused) {
            removeFocused = false
            return true
        }
        root.dismissed()
        return true
    }

    function routeKey(key, phase, repeat) {
        if (InputKeys.isBack(key))
            return phase === "press" && (repeat || back())
        if (phase === "release")
            return true

        if (grabbedRow >= 0) {
            if (key === Qt.Key_Up)
                return stepGrabbed(-1)
            if (key === Qt.Key_Down)
                return stepGrabbed(1)
            // Nothing else should escape a grab: leaving the panel mid-move
            // would strand the row somewhere the user did not choose.
            return true
        }

        if (shuffleButton.activeFocus) {
            if (key === Qt.Key_Down) {
                if (list.count > 0)
                    InputKeys.focus(list)
                else
                    addButton.forceActiveFocus()
                return true
            }
            if (key === Qt.Key_Left) {
                root.dismissed()
                return true
            }
            return true
        }

        if (addButton.activeFocus) {
            if (key === Qt.Key_Up && list.count > 0) {
                removeFocused = false
                list.currentIndex = list.count - 1
                InputKeys.focus(list)
                return true
            }
            if (key === Qt.Key_Left) {
                root.dismissed()
                return true
            }
            return true
        }

        // Left steps back from the row's Remove action first, then returns to
        // the video and its transport. Right opens a folded run or reaches the
        // entry's Remove action.
        if (key === Qt.Key_Left) {
            if (removeFocused) {
                removeFocused = false
                return true
            }
            root.dismissed()
            return true
        }
        if (key === Qt.Key_Right) {
            if (list.currentItem && list.currentItem.folded) {
                toggleCurrentGroup()
                return true
            }
            if (list.currentItem && list.currentItem.showsEntry && !removeFocused)
                removeFocused = true
            return true
        }

        if (key === Qt.Key_Up || key === Qt.Key_Down)
            removeFocused = false

        if (key === Qt.Key_Up && list.currentIndex <= 0 && shuffleButton.visible) {
            shuffleButton.forceActiveFocus()
            return true
        }
        if (key === Qt.Key_Down && (list.count === 0 || list.currentIndex >= list.count - 1)) {
            addButton.forceActiveFocus()
            return true
        }
        return list.routeKey(key, phase, repeat)
    }

    transform: Translate {
        y: panelSurface.slide
    }

    PlayerPanelSurface {
        id: panelSurface
        objectName: "queuePanelSurface"
        panel: root
        dimmed: (!sheet || coversControls) && !root.overlay.fitsVideo
        content: list
        contentHeight: heading.height + list.anchors.topMargin + list.contentHeight + list.anchors.bottomMargin
                       + addButton.height
        padding: root.overlay.dp(14)
        onDismissed: root.dismissed()
    }

    Item {
        id: heading

        anchors.top: parent.top
        anchors.left: list.left
        anchors.right: list.right
        anchors.topMargin: panelSurface.topInset
        height: header.height + (hint.visible ? hint.implicitHeight : 0)

        PanelHeader {
            id: header
            anchors.left: parent.left
            anchors.right: parent.right
            title: qsTr("Queue")
            closeVisible: !Platform.isTV
            closeName: qsTr("Close queue")
            onClosed: root.dismissed()

            IconButton {
                id: shuffleButton
                objectName: "queueShuffleButton"
                visible: root.shuffleAvailable
                // Shuffle stays accented, but only remote focus gets a ring.
                chromeless: true
                selected: Boolean(root.queue && root.queue.shuffled)
                iconName: "shuffle"
                accessibleName: selected ? qsTr("Turn off shuffle") : qsTr("Shuffle queue")
                Accessible.checked: selected
                onClicked: {
                    if (root.shuffleAvailable)
                        root.queue.shuffled = !root.queue.shuffled
                }
                onVisibleChanged: {
                    if (!visible && activeFocus) {
                        if (list.count > 0)
                            InputKeys.focus(list)
                        else
                            addButton.forceActiveFocus()
                    }
                }
            }
        }

        // A picked-up row is the one state with no obvious way out, so it says
        // so rather than leaving the user to guess at the remote.
        SecondaryText {
            id: hint
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: header.bottom
            visible: root.reordering || (root.overlay.syncPlayActive && list.count > 0)
            text: root.reordering ? Metrics.coarsePointer ? qsTr("Moving — let go to drop") : qsTr(
                                                                "Moving — Up/Down to place, OK to drop, Back to cancel") :
                                                            qsTr("Changes apply to everyone in the group")
            color: root.reordering ? Theme.accent : Theme.textMuted
            font.pixelSize: Metrics.metaSizePx
            maximumLineCount: 1
            elide: Text.ElideRight
        }
    }

    MenuListView {
        id: list
        ReaderView {
            id: reader
            content: list.contentItem
        }

        width: Math.max(0, Math.min(root.panelWidth, root.width - panelSurface.leftInset - panelSurface.rightInset))
        anchors.top: heading.bottom
        anchors.bottom: addButton.top
        anchors.right: parent.right
        anchors.topMargin: Metrics.scaled(12)
        anchors.bottomMargin: Metrics.scaled(10)
        anchors.rightMargin: panelSurface.rightInset
        spacing: overlay.dp(4)

        // The panel owns Back and the horizontals; the list only walks rows.
        dismissOnBack: false
        dismissOnHorizontal: false

        model: root.outline

        onCurrentIndexChanged: root.removeFocused = false
        onCountChanged: {
            if (count <= 0) {
                root.removeFocused = false
            } else if (currentIndex >= count) {
                root.removeFocused = false
                currentIndex = count - 1
            }
        }

        // The drag lives here rather than on a row, because a row can be
        // destroyed mid-drag: previewing a move re-folds the outline around
        // where the block now sits, which can take whole runs in and out of
        // view. A handler on the list outlives all of that; the row under the
        // press is found by hit testing instead of by owning the handler.
        DragHandler {
            id: listDrag
            enabled: !Platform.isTV && root.editable && list.count > 1
            target: null
            xAxis.enabled: false
            yAxis.enabled: true

            onActiveChanged: {
                if (active) {
                    const row = list.indexAt(list.width / 2, centroid.pressPosition.y + list.contentY)
                    if (row < 0 || !root.beginGrab(row)) {
                        return
                    }
                    root.pointerDragging = true
                    list.interactive = false
                    list.currentIndex = row
                    return
                }
                if (root.pointerDragging)
                    root.dropReorder()
            }

            onCentroidChanged: if (active && root.pointerDragging)
                                   root.dragToScenePosition(centroid.scenePosition.y)
        }

        delegate: PlayerQueueRow {
            readerActive: reader.active
            required property int index
            required property var model

            readonly property int sourceRow: root.outline.sourceRowAt(index)

            width: ListView.view.width
            dp: root.overlay.dp
            accessibleTitle: model.displayTitle
            entry: model.item
            entryType: model.itemType
            title: model.displayTitle
            subtitle: model.displaySubtitle
            episodeCode: model.episodeCode
            genericEpisodeTitle: model.genericEpisodeTitle
            playable: model.playable
            progress: model.progress
            position: sourceRow + 1
            outlineKind: model.outlineKind
            groupLabel: model.groupLabel
            groupDetail: model.groupDetail
            groupCount: model.groupCount
            inGroup: model.inGroup
            userQueuedRunStart: model.userQueuedRunStart
            current: sourceRow === root.queue.currentIndex
            highlighted: index === list.currentIndex && list.activeFocus && Metrics.keyboardFocusActive
            actionFocus: root.removeFocused && highlighted ? "remove" : ""
            grabbed: root.grabbedRow >= 0 && sourceRow >= root.grabbedRow && sourceRow < root.grabbedRow
                     + root.grabbedCount
            reordering: root.reordering
            pointerEnabled: !Platform.isTV && root.editable

            onActivated: {
                list.currentIndex = index
                root.removeFocused = false
                App.playQueueItem(sourceRow)
            }
            onSelectRequested: {
                list.currentIndex = index
                root.removeFocused = false
                InputKeys.focus(list)
            }
            onRemoveRequested: root.removeAtOutlineRow(index)
            onToggleRequested: {
                list.currentIndex = index
                root.toggleCurrentGroup()
            }
        }
    }

    // Always in reach, whatever the queue is doing above it: the one way in
    // to putting something new in the queue without leaving playback.
    ActionButton {
        id: addButton

        anchors.left: list.left
        anchors.right: list.right
        anchors.bottom: parent.bottom
        anchors.bottomMargin: panelSurface.bottomInset
        kind: "secondary"
        iconName: "add"
        text: qsTr("Add to queue")
        onClicked: root.addRequested()

        Keys.onUpPressed: event => {
            if (list.count > 0)
                InputKeys.focus(list)
            event.accepted = true
        }
    }
}
