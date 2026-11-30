pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

FocusScope {
    id: root

    property var shell
    readonly property var historyModel: App.watchHistory
    readonly property bool contentReady: true
    readonly property bool modalVisible: optionsLoader.active || confirmLoader.active
    property var optionTarget: null
    property Item optionAnchor: null
    property var clearTarget: null
    readonly property var optionActions: {
        if (!optionTarget)
            return []
        const choices = []
        if (!optionTarget.completed)
            choices.push({
                             label: qsTr("Mark completed"),
                             kind: "complete"
                         })
        if (optionTarget.completed || optionTarget.hasProgress)
            choices.push({
                             label: qsTr("Mark unwatched"),
                             kind: "unwatch"
                         })
        choices.push({
                         label: qsTr("Remove from history"),
                         kind: "remove"
                     })
        choices.push({
                         label: qsTr("Clear history for this account…"),
                         kind: "clear"
                     })
        return choices
    }

    function focusEntry() {
        if (!modalVisible)
            InputKeys.focus(filters.itemAt(historyModel.filter))
    }

    function focusRows() {
        if (list.clampEnabled())
            InputKeys.focus(list)
        else
            focusEntry()
    }

    function timestamp(ticks) {
        const seconds = Math.max(0, Math.floor(ticks / 10000000))
        const minutes = Math.floor(seconds / 60)
        const tail = String(seconds % 60).padStart(2, "0")
        return minutes < 60 ? minutes + ":" + tail : Math.floor(minutes / 60) + ":" + String(minutes % 60).padStart(2,
                                                                                                                    "0") + ":"
                              + tail
    }

    function openOptions(row) {
        list.currentIndex = row.index
        optionAnchor = row.actionButton
        optionTarget = {
            accountId: row.historyAccountId,
            itemId: row.historyItemId,
            title: row.displayTitle,
            completed: row.historyCompleted,
            hasProgress: row.historyPosition > 0
        }
    }

    function closeOptions() {
        optionTarget = null
        optionAnchor = null
        focusRows()
    }

    function closeConfirmation() {
        const wasAll = clearTarget.accountId === ""
        clearTarget = null
        if (wasAll && clearButton.enabled)
            InputKeys.focus(clearButton)
        else
            focusRows()
    }

    function activate() {
        if (confirmLoader.item)
            confirmLoader.item.activate()
        else if (optionsLoader.item)
            optionsLoader.item.activate()
        else if (clearButton.activeFocus)
            clearButton.clicked()
        else if (list.currentItem && list.currentItem.actionButton.activeFocus)
            openOptions(list.currentItem)
        else if (list.activeFocus && list.currentItem)
            list.currentItem.play()
        else {
            for (let i = 0; i < filters.count; i++) {
                if (filters.itemAt(i).activeFocus) {
                    filters.itemAt(i).clicked()
                    break
                }
            }
        }
    }

    function back() {
        if (confirmLoader.active)
            closeConfirmation()
        else if (optionsLoader.active)
            closeOptions()
        else
            return false
        return true
    }

    function routeKey(key, phase, repeat) {
        if (confirmLoader.item)
            return confirmLoader.item.routeKey(key, phase, repeat)
        if (optionsLoader.item)
            return optionsLoader.item.routeKey(key, phase, repeat)
        if (!InputKeys.isDirection(key))
            return false
        if (phase !== "press")
            return true
        if (list.activeFocus || (list.currentItem && list.currentItem.actionButton.activeFocus)) {
            if (key === Qt.Key_Right && list.currentItem)
                InputKeys.focus(list.currentItem.actionButton)
            else if (key === Qt.Key_Left)
                focusRows()
            else if (key === Qt.Key_Up && list.currentIndex <= 0)
                focusEntry()
            else if (key === Qt.Key_Up || key === Qt.Key_Down) {
                focusRows()
                list.moveSelection(key === Qt.Key_Up ? -1 : 1)
            }
            return true
        }
        if (clearButton.activeFocus) {
            if (key === Qt.Key_Down || key === Qt.Key_Left)
                focusEntry()
            else if (key === Qt.Key_Up && shell)
                shell.focusNavBar()
            return true
        }
        for (let i = 0; i < filters.count; i++) {
            if (!filters.itemAt(i).activeFocus)
                continue
            if (key === Qt.Key_Left && i > 0)
                InputKeys.focus(filters.itemAt(i - 1))
            else if (key === Qt.Key_Right && i + 1 < filters.count)
                InputKeys.focus(filters.itemAt(i + 1))
            else if ((key === Qt.Key_Right || key === Qt.Key_Up) && clearButton.enabled)
                InputKeys.focus(clearButton)
            else if (key === Qt.Key_Up && shell)
                shell.focusNavBar()
            else if (key === Qt.Key_Down)
                focusRows()
            return true
        }
        return false
    }

    onActiveFocusChanged: if (activeFocus)
                              focusEntry()
    onVisibleChanged: if (!visible) {
                          optionTarget = null
                          optionAnchor = null
                          clearTarget = null
                      }

    Connections {
        target: root.historyModel
        function onModelReset() {
            // An account switch or prune can invalidate an open row menu.
            root.back()
        }
    }

    ColumnLayout {
        enabled: !root.modalVisible
        anchors.fill: parent
        anchors.leftMargin: Metrics.scaled(24)
        anchors.rightMargin: Metrics.scaled(24)
        anchors.topMargin: Metrics.scaled(16)
        anchors.bottomMargin: Metrics.scaled(12)
        spacing: Metrics.scaled(12)

        RowLayout {
            Layout.fillWidth: true
            spacing: Metrics.scaled(12)

            ColumnLayout {
                Layout.fillWidth: true
                spacing: Metrics.scaled(4)

                AppText {
                    Layout.fillWidth: true
                    text: qsTr("Watch history")
                    font.pixelSize: Metrics.titleSizePx
                    font.weight: Font.DemiBold
                    Accessible.role: Accessible.Heading
                }
                SecondaryText {
                    Layout.fillWidth: true
                    text: qsTr("Playback on this device. Changes here don’t affect your provider’s history.")
                    font.pixelSize: Metrics.bodySizePx
                    wrapMode: Text.Wrap
                }
            }
            IconButton {
                id: clearButton
                objectName: "clearHistory"
                Layout.alignment: Qt.AlignTop
                iconName: "delete_sweep"
                accessibleName: qsTr("Clear all local watch history")
                enabled: root.historyModel.hasHistory
                onClicked: root.clearTarget = ({
                                                   accountId: ""
                                               })
            }
        }

        GridLayout {
            Layout.fillWidth: true
            Layout.maximumWidth: Metrics.scaled(560)
            columns: 3
            uniformCellWidths: true
            columnSpacing: Metrics.scaled(6)

            Repeater {
                id: filters
                model: [qsTr("All"), qsTr("In progress"), qsTr("Completed")]
                delegate: ActionButton {
                    required property int index
                    required property string modelData
                    objectName: "historyFilter" + index
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    kind: root.historyModel.filter === index ? "primary" : "secondary"
                    text: modelData
                    Accessible.checkable: true
                    Accessible.checked: root.historyModel.filter === index
                    onClicked: root.historyModel.filter = index
                }
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            SecondaryText {
                objectName: "historyEmpty"
                visible: list.count === 0
                anchors.centerIn: parent
                width: parent.width
                font.pixelSize: Metrics.bodySizePx
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                text: root.historyModel.filter === 1 ? qsTr("Nothing in progress.") : root.historyModel.filter === 2
                                                       ? qsTr("Nothing completed yet.") : qsTr(
                                                             "Items you play from a source will appear here.")
            }

            MenuListView {
                id: list
                objectName: "historyList"
                anchors.fill: parent
                focus: false
                activeFocusOnTab: count > 0
                dismissOnBack: false
                dismissOnHorizontal: false
                model: root.historyModel
                spacing: Metrics.scaled(6)
                Accessible.name: qsTr("Recently watched items")
                onCountChanged: {
                    if (count === 0 && root.activeFocus && !root.modalVisible)
                        root.focusEntry()
                }

                delegate: Item {
                    id: entry
                    required property int index
                    required property string historyAccountId
                    required property string historyItemId
                    required property string historyTitle
                    required property string historySeries
                    required property string historyEpisode
                    required property var historyArtwork
                    required property real historyPosition
                    required property real historyDuration
                    required property bool historyCompleted
                    required property date historyLastWatched
                    required property real historyResume
                    readonly property alias actionButton: optionsButton
                    readonly property string displayTitle: historyTitle || qsTr("Untitled item")
                    readonly property string context: [historySeries, historyEpisode].filter(value => value.length > 0).join(
                        " · ")
                    readonly property string progressText: historyCompleted ? qsTr("Completed") : historyResume > 0
                                                                              ? qsTr("Resume at %1").arg(root.timestamp(
                                                                                                             historyResume)) :
                                                                                qsTr("No saved resume point")
                    readonly property real progress: historyCompleted ? 1 : historyDuration > 0 ? Math.min(1,
                                                                                                           historyPosition
                                                                                                           / historyDuration) :
                                                                                                  0
                    readonly property string watchedDate: historyLastWatched.toLocaleDateString(Qt.locale(),
                                                                                                Locale.ShortFormat)
                    readonly property bool chosen: ListView.isCurrentItem && list.activeFocus

                    function play() {
                        App.playFromHistory(historyAccountId, historyItemId)
                    }

                    width: Math.max(0, list.width - (scrollBar.visible ? scrollBar.visualWidth + Metrics.scaled(6) : 0))
                    height: Math.max(info.implicitHeight + Metrics.scaled(18), Metrics.scaled(86))

                    Surface {
                        anchors.fill: parent
                        baseColor: Theme.bgPanel
                        focused: entry.chosen
                        hovered: playHover.hovered && Metrics.pointerActive
                    }

                    RowLayout {
                        anchors.fill: parent
                        anchors.margins: Metrics.scaled(8)
                        spacing: Metrics.scaled(10)

                        Item {
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            Accessible.role: Accessible.Button
                            Accessible.name: entry.historyResume > 0 ? qsTr("Resume %1").arg(entry.displayTitle) : qsTr(
                                                                           "Play %1").arg(entry.displayTitle)
                            Accessible.description: [entry.context, entry.progressText, entry.watchedDate].filter(value
                                                                                                                  => value.length
                                                                                                                     > 0).join(
                                ", ")
                            Accessible.focusable: true
                            Accessible.focused: entry.chosen
                            Accessible.onPressAction: entry.play()

                            RowLayout {
                                anchors.fill: parent
                                spacing: Metrics.scaled(12)

                                ImageCard {
                                    Layout.preferredWidth: Metrics.scaled(46)
                                    Layout.fillHeight: true
                                    imageUrl: Art.url(entry.historyArtwork, "poster", Math.round(Metrics.scaled(92)))
                                    fallbackIcon: "movie"
                                    Accessible.ignored: true
                                }
                                ColumnLayout {
                                    id: info
                                    Layout.fillWidth: true
                                    spacing: Metrics.scaled(3)

                                    AppText {
                                        Layout.fillWidth: true
                                        text: entry.displayTitle
                                        font.pixelSize: Metrics.bodySizePx
                                        font.weight: Font.DemiBold
                                        elide: Text.ElideRight
                                        Accessible.ignored: true
                                    }
                                    SecondaryText {
                                        Layout.fillWidth: true
                                        visible: entry.context.length > 0
                                        text: entry.context
                                        font.pixelSize: Metrics.metaSizePx
                                        elide: Text.ElideRight
                                        Accessible.ignored: true
                                    }
                                    SecondaryText {
                                        Layout.fillWidth: true
                                        text: entry.progressText + " · " + entry.watchedDate
                                        font.pixelSize: Metrics.metaSizePx
                                        elide: Text.ElideRight
                                        Accessible.ignored: true
                                    }
                                    Rectangle {
                                        Layout.fillWidth: true
                                        Layout.maximumWidth: Metrics.scaled(180)
                                        Layout.preferredHeight: Metrics.scaled(3)
                                        visible: entry.progress > 0
                                        color: Theme.borderStrong
                                        radius: height / 2
                                        Rectangle {
                                            width: parent.width * entry.progress
                                            height: parent.height
                                            color: Theme.accent
                                            radius: height / 2
                                        }
                                    }
                                }
                            }
                            HoverHandler {
                                id: playHover
                            }
                            TapHandler {
                                gesturePolicy: TapHandler.ReleaseWithinBounds
                                onTapped: {
                                    list.currentIndex = entry.index
                                    root.focusRows()
                                    entry.play()
                                }
                            }
                        }

                        IconButton {
                            id: optionsButton
                            objectName: "historyActions" + entry.index
                            iconName: "more_vert"
                            accessibleName: qsTr("Actions for %1").arg(entry.displayTitle)
                            focusPolicy: entry.ListView.isCurrentItem && Metrics.keyboardFocusActive ? Qt.StrongFocus :
                                                                                                       Qt.NoFocus
                            onClicked: root.openOptions(entry)
                        }
                    }
                }
            }

            ListScrollBar {
                id: scrollBar
                width: visible ? implicitWidth : 0
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.right: parent.right
                flickable: list
            }
        }
    }

    Loader {
        id: optionsLoader
        anchors.fill: parent
        active: root.optionTarget !== null
        sourceComponent: OptionPickerDialog {
            anchorItem: root.optionAnchor
            title: root.optionTarget ? root.optionTarget.title : ""
            options: root.optionActions.map(action => action.label)
            onDismissed: root.closeOptions()
            onSelected: index => {
                const target = root.optionTarget
                const kind = root.optionActions[index].kind
                root.closeOptions()
                if (kind === "complete" || kind === "unwatch")
                    root.historyModel.setCompleted(target.accountId, target.itemId, kind === "complete")
                else if (kind === "remove")
                    root.historyModel.remove(target.accountId, target.itemId)
                else
                    root.clearTarget = target
            }
        }
    }

    Loader {
        id: confirmLoader
        anchors.fill: parent
        active: root.clearTarget !== null
        sourceComponent: ConfirmationDialog {
            title: root.clearTarget && root.clearTarget.accountId ? qsTr("Clear this account’s history?") : qsTr(
                                                                        "Clear all watch history?")
            message: root.clearTarget && root.clearTarget.accountId ? qsTr(
                                                                          "This removes the local history and resume points for this account only.") :
                                                                      qsTr("This removes the local history and resume points for all accounts on this device.")
            confirmText: qsTr("Clear history")
            destructive: true
            onDismissed: root.closeConfirmation()
            onAccepted: {
                const accountId = root.clearTarget.accountId
                root.closeConfirmation()
                if (accountId)
                    root.historyModel.clearAccount(accountId)
                else
                    root.historyModel.clearAll()
            }
        }
    }
}
