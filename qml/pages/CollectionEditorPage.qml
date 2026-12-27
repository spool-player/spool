pragma ComponentBehavior: Bound

import QtQuick
import Spool
import QtQuick.Layouts
import "../theme"
import "../primitives"

FocusScope {
    id: root
    property var shell
    readonly property bool contentReady: !CollectionEditing.busy || CollectionEditing.entries.length > 0
    property int moving: -1
    property bool dropPending: false
    readonly property bool holdsBack: moving >= 0
    property int actionIndex: -1
    property int pendingIndex: -1
    property int revealedIndex: -1
    readonly property var actions: {
        const result = []
        if (CollectionEditing.movable) {
            result.push({
                            id: "top",
                            label: qsTr("Move to top"),
                            icon: "vertical_align_top"
                        })
            result.push({
                            id: "bottom",
                            label: qsTr("Move to bottom"),
                            icon: "vertical_align_bottom"
                        })
        }
        if (CollectionEditing.removable)
            result.push({
                            id: "remove",
                            label: qsTr("Remove"),
                            icon: "remove_circle_outline"
                        })
        result.push({
                        id: "refresh",
                        label: qsTr("Refresh"),
                        icon: "refresh"
                    })
        return result
    }
    onActionsChanged: actionIndex = Math.min(actionIndex, actions.length - 1)

    function enter() {
        if (!visible || Router.route !== "collectionEditor")
            return
        if (CollectionEditing.containerId === String(Router.args.containerId || ""))
            return
        actionIndex = -1
        pendingIndex = -1
        CollectionEditing.open(String(Router.args.containerId || ""), String(Router.args.title || qsTr("Collection")))
        InputKeys.focus(root)
    }
    Component.onCompleted: {
        updateEntries(true)
        enter()
    }
    onVisibleChanged: {
        if (visible)
            enter()
        else
            CollectionEditing.close()
    }
    Component.onDestruction: {
        editorEvents.enabled = false
        if (Router.route === "collectionEditor")
            CollectionEditing.close()
    }
    Connections {
        id: editorEvents
        target: CollectionEditing
        function onEntriesUpdated(reset) {
            root.updateEntries(reset)
        }
        function onChanged() {
            if (root.holdsBack && !CollectionEditing.movable)
                root.finishMove(false)
            if (root.pendingIndex >= 0 && !CollectionEditing.busy) {
                const index = Math.min(root.pendingIndex, CollectionEditing.entries.length - 1)
                root.pendingIndex = -1
                if (index >= 0)
                    root.stepTo(index)
                if (root.dropPending)
                    root.finishMove(true)
            }
            const selectedIndex = CollectionEditing.selectedIndex
            if (selectedIndex !== root.revealedIndex) {
                root.revealedIndex = selectedIndex
                if (selectedIndex >= 0)
                    list.positionViewAtIndex(selectedIndex, ListView.Contain)
            }
        }
    }

    function updateEntries(reset) {
        if (reset) {
            // Detach the view first. A ListView keeps the index of a cache
            // buffer row it is still incubating across removals and cancels it
            // on its next clear (teardown, reset), by then on a row that is
            // gone ("DelegateModel::cancel: index out range"). Detaching
            // cancels it while the row exists.
            moving = -1
            dropPending = false
            pendingIndex = -1
            list.model = null
            entryRows.clear()
            revealedIndex = -1
        }
        // Append new pages to keep the existing delegates and scroll position.
        const entries = CollectionEditing.entries
        for (let index = entryRows.count; index < entries.length; ++index) {
            const entry = entries[index]
            entryRows.append({
                                 entryId: entry.entryId,
                                 title: entry.title
                             })
        }
        if (reset) {
            list.model = entryRows
            // Attaching a model moves the current row to the first one.
            list.currentIndex = Qt.binding(() => root.holdsBack ? root.moving : CollectionEditing.selectedIndex)
        }
    }

    function pickUp(index) {
        if (holdsBack || !CollectionEditing.movable || CollectionEditing.busy || index < 0 || index >= entryRows.count)
            return
        CollectionEditing.selectEntry(entryRows.get(index).entryId)
        moving = index
        actionIndex = -1
    }
    function stepTo(index) {
        if (index < 0 || index === moving || CollectionEditing.busy)
            return
        if (index >= entryRows.count) {
            if (CollectionEditing.hasMore) {
                pendingIndex = entryRows.count
                CollectionEditing.requestNextPage()
            }
        } else if (holdsBack) {
            entryRows.move(moving, index, 1)
            moving = index
            list.positionViewAtIndex(index, ListView.Contain)
        } else {
            CollectionEditing.selectEntry(entryRows.get(index).entryId)
        }
    }
    function finishMove(save) {
        dropPending = save && pendingIndex >= 0 && holdsBack
        if (dropPending)
            return
        pendingIndex = -1
        const from = CollectionEditing.selectedIndex
        if (!holdsBack || from < 0)
            return
        const offset = moving - from
        if (save && offset && !CollectionEditing.busy) {
            CollectionEditing.moveEntry(CollectionEditing.selectedEntryId, offset)
        } else if (offset) {
            entryRows.move(moving, from, 1)
            list.positionViewAtIndex(from, ListView.Contain)
        }
        moving = -1
    }
    function actionEnabled(id) {
        if (holdsBack || CollectionEditing.busy)
            return false
        const index = CollectionEditing.selectedIndex
        if (id === "refresh")
            return CollectionEditing.containerId.length > 0
        if (index < 0)
            return false
        if (id === "top")
            return index > 0
        if (id === "bottom")
            return index + 1 < CollectionEditing.entries.length || CollectionEditing.hasMore
        return true
    }
    function selectionKey(action) {
        const entry = action === "refresh" ? null : CollectionEditing.entries[CollectionEditing.selectedIndex]
        return InputKeys.actionKey(entry, action, holdsBack ? !dropPending : actionEnabled(action),
                                   CollectionEditing.containerId)
    }

    function activationKey() {
        return selectionKey(holdsBack ? "drop" : actions[actionIndex]?.id || (CollectionEditing.movable ? "move" :
                                                                                                          "actions"))
    }

    function perform(id) {
        if (!actionEnabled(id))
            return
        const entry = CollectionEditing.selectedEntryId
        if (id === "top")
            CollectionEditing.moveEntry(entry, -CollectionEditing.selectedIndex)
        else if (id === "bottom")
            CollectionEditing.moveToBottom(entry)
        else if (id === "remove")
            CollectionEditing.removeEntry(entry)
        else
            CollectionEditing.refresh()
    }
    function activate() {
        if (holdsBack)
            finishMove(true)
        else if (actionIndex < 0 && CollectionEditing.movable)
            pickUp(CollectionEditing.selectedIndex)
        else if (actionIndex < 0)
            actionIndex = 0
        else
            perform(actions[actionIndex].id)
    }
    function back() {
        if (holdsBack) {
            finishMove(false)
            return true
        }
        if (actionIndex < 0)
            return false
        actionIndex = -1
        return true
    }
    function routeKey(key, phase, repeat) {
        if (phase === "release")
            return InputKeys.isDirection(key)
        if (key === Qt.Key_Left || key === Qt.Key_Right) {
            if (holdsBack)
                return true
            actionIndex = Math.max(-1, Math.min(actions.length - 1, actionIndex + (key === Qt.Key_Right ? 1 : -1)))
            return true
        }
        if (key === Qt.Key_Up || key === Qt.Key_Down) {
            actionIndex = -1
            const index = (holdsBack ? moving : CollectionEditing.selectedIndex) + (key === Qt.Key_Down ? 1 : -1)
            if (index < 0 && !holdsBack && shell)
                shell.focusNavBar()
            else
                stepTo(index)
            return true
        }
        return false
    }

    ListModel {
        id: entryRows
    }
    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }
    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Metrics.pageMarginPx
        spacing: Metrics.gapPx
        RowLayout {
            Layout.fillWidth: true
            spacing: Metrics.gapPx
            IconButton {
                visible: Metrics.mobileLayout
                Layout.preferredWidth: Metrics.controlHeightPx
                Layout.preferredHeight: Metrics.controlHeightPx
                iconName: "arrow_back"
                accessibleName: qsTr("Back")
                chromeless: true
                focusOnClick: false
                onClicked: if (!root.back())
                               Router.pop()
            }
            AppText {
                Layout.fillWidth: true
                text: CollectionEditing.title || qsTr("Collection items")
                font.pixelSize: Metrics.titleSizePx
                elide: Text.ElideRight
            }
        }
        AppText {
            Layout.fillWidth: true
            text: {
                if (root.holdsBack)
                    return drag.pressed ? qsTr("Release to move.") : qsTr(
                                              "Up or Down to move. OK to save. Back to cancel.")
                if (CollectionEditing.problem)
                    return CollectionEditing.problem
                if (CollectionEditing.busy)
                    return qsTr("Loading…")
                if (CollectionEditing.entries.length === 0)
                    return qsTr("Nothing in this collection yet. Add items from an item’s menu.")
                if (CollectionEditing.movable)
                    return Metrics.coarsePointer ? qsTr("Drag a handle to move an item.") : qsTr(
                                                       "OK to move. Right for actions.")
                return Metrics.coarsePointer ? qsTr("Tap an item to select it.") : qsTr(
                                                   "Use Up and Down to select an item, and Right to choose its actions.")
            }
            color: Theme.textSecondary
            font.pixelSize: Metrics.bodySizePx
            wrapMode: Text.WordWrap
        }
        ListView {
            id: list
            ReaderView {
                content: list.contentItem
            }
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: entryRows
            currentIndex: root.holdsBack ? root.moving : CollectionEditing.selectedIndex
            readonly property int grip: CollectionEditing.movable ? Metrics.controlHeightPx : 0
            boundsBehavior: Flickable.StopAtBounds
            delegate: MenuRow {
                required property int index
                // Media IDs may repeat; this identity is the exact occurrence.
                required property string entryId
                function activationKey() {
                    return InputKeys.actionKey(this, "select", pointerActivationEnabled, CollectionEditing.containerId)
                }
                required property string title
                width: list.width - list.grip
                pointerActivationEnabled: !root.holdsBack
                MaterialIcon {
                    anchors.left: parent.right
                    width: list.grip
                    height: parent.height
                    visible: CollectionEditing.movable
                    name: "drag_handle"
                    iconSize: Metrics.scaled(24)
                    iconColor: root.moving === index ? Theme.accent : Theme.textSecondary
                }
                label: String(index + 1) + ". " + title
                highlighted: entryId === CollectionEditing.selectedEntryId
                // The buttons below act on it, so a finger sees it too.
                selectionShown: highlighted
                onActivated: {
                    CollectionEditing.selectEntry(entryId)
                    root.actionIndex = Metrics.keyboardFocusActive ? 0 : -1
                    InputKeys.focus(root)
                }
                Accessible.name: label
                Accessible.selected: entryId === CollectionEditing.selectedEntryId
            }
            MouseArea {
                id: drag
                parent: list
                anchors.right: parent.right
                width: list.grip
                height: list.height
                preventStealing: true
                cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                onPressed: mouse => {
                    list.cancelFlick()
                    root.pickUp(list.indexAt(1, mouse.y + list.contentY))
                }
                onPositionChanged: mouse => {
                    if (pressed && root.holdsBack)
                        root.stepTo(list.indexAt(1, mouse.y + list.contentY))
                }
                onReleased: root.finishMove(true)
                onCanceled: root.finishMove(false)
                Timer {
                    interval: 120
                    repeat: true
                    running: drag.pressed && root.holdsBack && (drag.mouseY < 0 || drag.mouseY > list.height)
                    onTriggered: root.stepTo(root.moving + (drag.mouseY < 0 ? -1 : 1))
                }
            }
            footer: MenuRow {
                width: list.width
                visible: CollectionEditing.hasMore
                height: visible ? Math.max(Metrics.touchTargetPx, Metrics.scaled(46)) : 0
                label: CollectionEditing.busy ? qsTr("Loading…") : qsTr("Load more items")
                iconName: "expand_more"
                actionable: !root.holdsBack && !CollectionEditing.busy
                onActivated: CollectionEditing.requestNextPage()
            }
            FastWheelHandler {
                flickable: list
            }

            TouchScroll {
                view: list
            }
        }
        GridLayout {
            Layout.fillWidth: true
            readonly property int cellWidth: Math.max(Metrics.touchTargetPx, Metrics.scaled(210)) + columnSpacing
            columns: width + columnSpacing >= cellWidth * root.actions.length ? root.actions.length : width + columnSpacing
                                                                                >= cellWidth * 2 ? 2 : 1
            columnSpacing: Metrics.gapPx
            rowSpacing: Metrics.scaled(4)
            uniformCellWidths: true
            Repeater {
                model: root.actions
                delegate: MenuRow {
                    required property int index
                    required property var modelData
                    Layout.fillWidth: true
                    label: modelData.label
                    iconName: modelData.icon
                    highlighted: root.actionIndex === index
                    actionable: root.actionEnabled(modelData.id)
                    function activationKey() {
                        return root.selectionKey(modelData.id)
                    }
                    onActivated: {
                        root.actionIndex = Metrics.keyboardFocusActive ? index : -1
                        root.perform(modelData.id)
                        InputKeys.focus(root)
                    }
                    Accessible.role: Accessible.Button
                    Accessible.name: label
                    Accessible.onPressAction: root.perform(modelData.id)
                }
            }
        }
    }
}
