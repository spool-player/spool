pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

FocusScope {
    id: root
    property var shell
    readonly property bool contentReady: !CollectionEditing.busy || CollectionEditing.entries.length > 0
    property int actionIndex: -1
    property int pendingIndex: -1
    property int revealedIndex: -1
    readonly property var actions: {
        const result = []
        if (CollectionEditing.movable) {
            result.push({
                            id: "up",
                            label: "Move up",
                            icon: "arrow_upward"
                        })
            result.push({
                            id: "down",
                            label: "Move down",
                            icon: "arrow_downward"
                        })
        }
        if (CollectionEditing.removable)
            result.push({
                            id: "remove",
                            label: "Remove",
                            icon: "remove_circle_outline"
                        })
        result.push({
                        id: "refresh",
                        label: "Refresh",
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
        CollectionEditing.open(String(Router.args.containerId || ""), String(Router.args.title || "Collection"))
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
            if (root.pendingIndex >= 0 && !CollectionEditing.busy) {
                const index = Math.min(root.pendingIndex, CollectionEditing.entries.length - 1)
                root.pendingIndex = -1
                if (index >= 0)
                    CollectionEditing.selectEntry(CollectionEditing.entries[index].entryId)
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
            list.currentIndex = Qt.binding(() => CollectionEditing.selectedIndex)
        }
    }

    function actionEnabled(id) {
        if (CollectionEditing.busy)
            return false
        const index = CollectionEditing.selectedIndex
        if (id === "refresh")
            return CollectionEditing.containerId.length > 0
        if (index < 0)
            return false
        if (id === "up")
            return index > 0
        if (id === "down")
            return index + 1 < CollectionEditing.entries.length || CollectionEditing.hasMore
        return true
    }
    function perform(id) {
        if (!actionEnabled(id))
            return
        const entry = CollectionEditing.selectedEntryId
        if (id === "up" || id === "down")
            CollectionEditing.moveEntry(entry, id === "up" ? -1 : 1)
        else if (id === "remove")
            CollectionEditing.removeEntry(entry)
        else
            CollectionEditing.refresh()
    }
    function activate() {
        if (actionIndex < 0)
            actionIndex = 0
        else
            perform(actions[actionIndex].id)
    }
    function back() {
        if (actionIndex < 0)
            return false
        actionIndex = -1
        return true
    }
    function routeKey(key, phase, repeat) {
        if (phase === "release")
            return InputKeys.isDirection(key)
        if (key === Qt.Key_Left || key === Qt.Key_Right) {
            actionIndex = Math.max(-1, Math.min(actions.length - 1, actionIndex + (key === Qt.Key_Right ? 1 : -1)))
            return true
        }
        if (key === Qt.Key_Up || key === Qt.Key_Down) {
            actionIndex = -1
            const index = CollectionEditing.selectedIndex + (key === Qt.Key_Down ? 1 : -1)
            if (index >= 0 && index < CollectionEditing.entries.length)
                CollectionEditing.selectEntry(CollectionEditing.entries[index].entryId)
            else if (key === Qt.Key_Down && CollectionEditing.hasMore && !CollectionEditing.busy) {
                pendingIndex = index
                CollectionEditing.requestNextPage()
            } else if (key === Qt.Key_Up && index < 0 && shell)
                shell.focusNavBar()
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
                onClicked: Router.pop()
            }
            AppText {
                Layout.fillWidth: true
                text: CollectionEditing.title || "Collection entries"
                font.pixelSize: Metrics.titleSizePx
                elide: Text.ElideRight
            }
        }
        AppText {
            Layout.fillWidth: true
            text: {
                if (CollectionEditing.problem)
                    return CollectionEditing.problem
                if (CollectionEditing.busy)
                    return qsTr("Loading…")
                if (CollectionEditing.entries.length === 0)
                    return qsTr("No entries.")
                return Metrics.keyboardFocusActive ? qsTr(
                                                         "Use Up and Down to select an entry, and Right to choose its actions.") :
                                                     qsTr("Tap an entry to select it.")
            }
            color: Theme.textSecondary
            font.pixelSize: Metrics.bodySizePx
            wrapMode: Text.WordWrap
        }
        ListView {
            id: list
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: entryRows
            currentIndex: CollectionEditing.selectedIndex
            boundsBehavior: Flickable.StopAtBounds
            delegate: MenuRow {
                required property int index
                // Media IDs may repeat; this identity is the exact occurrence.
                required property string entryId
                required property string title
                width: list.width
                label: String(index + 1) + ". " + title
                highlighted: entryId === CollectionEditing.selectedEntryId
                onActivated: {
                    CollectionEditing.selectEntry(entryId)
                    root.actionIndex = Metrics.keyboardFocusActive ? 0 : -1
                    InputKeys.focus(root)
                }
                Accessible.name: label
                Accessible.selected: entryId === CollectionEditing.selectedEntryId
            }
            footer: MenuRow {
                width: list.width
                visible: CollectionEditing.hasMore
                height: visible ? Math.max(Metrics.touchTargetPx, Metrics.scaled(46)) : 0
                label: CollectionEditing.busy ? "Loading…" : "Load more entries"
                iconName: "expand_more"
                actionable: !CollectionEditing.busy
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
            readonly property int minimumActionWidth: Math.max(Metrics.touchTargetPx, Metrics.scaled(160))
            columns: Math.min(root.actions.length, Math.max(1, Math.floor((width + columnSpacing) / (minimumActionWidth
                                                                                                     + columnSpacing))))
            columnSpacing: Metrics.gapPx
            rowSpacing: Metrics.scaled(4)
            uniformCellWidths: true
            Repeater {
                model: root.actions
                delegate: MenuRow {
                    required property int index
                    required property var modelData
                    Layout.fillWidth: true
                    Layout.preferredHeight: rowHeight
                    label: modelData.label
                    iconName: modelData.icon
                    highlighted: root.actionIndex === index
                    actionable: root.actionEnabled(modelData.id)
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
