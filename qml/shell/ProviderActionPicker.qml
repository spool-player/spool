pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import Spool

FocusScope {
    id: root
    property var provider
    property Component remoteControls: null
    property string pinLabel: qsTr("Account PIN")
    property string pinExplanation: qsTr("Cancelling keeps your current account active.")
    // Offered with a PIN the provider says can be remembered.
    property string rememberLabel: ""
    property string rememberDescription: ""
    property bool remember: false
    readonly property bool rememberOffered: kind === "homePin" && !!rememberLabel && provider
                                            && provider.arguments.remember === true
    property var sortChoices: []
    readonly property string kind: provider ? String(provider.arguments.kind || "") : ""
    readonly property bool choosing: kind === "playlist" || kind === "collection"
    readonly property bool naming: choosing || kind === "rename" || kind === "renameCollection"
    readonly property var downloadVariants: kind === "download" && provider ? provider.arguments.variants || [] : []
    property bool busy: false
    property bool exhausted: true
    property string cursor: ""
    property string error: ""
    property bool initialFocusPending: false
    readonly property real preferredOverlayHeight: contentLayout.implicitHeight + Metrics.pageMarginPx * 2
    readonly property bool hidesOverlayCloseButton: true
    function viewerClaimedFocus() {
        if (name.text.length > 0 || name.editing || name.activeFocus)
            return true
        const current = Window.activeFocusItem
        return Boolean(current && (current === cancelButton || current === createButton || current === confirm))
    }
    function settleChoosingFocus(loadFinished) {
        if (!choosing || !initialFocusPending)
            return
        if (viewerClaimedFocus()) {
            initialFocusPending = false
            return
        }
        if (list.count > 0) {
            initialFocusPending = false
            list.currentIndex = 0
            InputKeys.focus(list)
        } else if (loadFinished) {
            initialFocusPending = false
            name.focusRow()
        }
    }
    function submitNewName() {
        const trimmed = name.text.trim()
        if (!trimmed || busy)
            return
        provider.complete({
                              newName: trimmed
                          })
    }
    function loadTargets(append) {
        if (busy)
            return
        busy = true
        provider.requestList("targets", {
                                 kind: kind,
                                 itemId: provider.arguments.itemId,
                                 playlistType: provider.arguments.playlistType || "video",
                                 cursor: append ? cursor : undefined
                             }, append).then(result => {
                                 cursor = String(result.cursor || "")
                                 exhausted = result.exhausted !== false
                                 busy = false
                                 if (!append)
                                     Qt.callLater(() => settleChoosingFocus(true))
                             }, () => {
                                 busy = false
                                 error = qsTr("Couldn’t load destinations. Check your connection and permissions.")
                                 if (!append)
                                     Qt.callLater(() => settleChoosingFocus(true))
                             })
    }
    function submitPin() {
        const value = pin.text
        // No PIN is empty; an empty answer is a stray Enter, and a provider
        // may take it as consent rather than refuse it.
        if (!value)
            return
        pin.text = ""
        const answers = {
            pin: value
        }
        if (rememberOffered)
            answers.remember = remember
        provider.complete(answers)
    }
    function recoverListFocus(view) {
        const candidate = InputKeys.topLeftVisibleCandidate(view, view)
        const selected = InputKeys.topLeftVisibleCandidate({
                                                               count: view.currentItem ? 1 : 0,
                                                               width: view.width,
                                                               height: view.height,
                                                               itemAtIndex: index => view.currentItem,
                                                               mapToItem: (clip, x, y, width, height) => view.mapToItem(
                                                                                                             clip, x, y,
                                                                                                             width, height)
                                                           }, view)
        if (view.activeFocus && selected && (selected.fullyVisible || selected.visibleFraction
                                             >= InputKeys.focusRecoveryVisibleThreshold))
            return false
        if (candidate)
            InputKeys.focusIndexWithoutScrolling(view, candidate.index)
        return true
    }

    function activate() {
        const item = InputKeys.focusedChild(root)
        if (!item || InputKeys.isTextInputItem(item))
            return
        const view = kind === "download" ? downloadList : choosing ? list : null
        if (view && view.visible && view.activeFocus) {
            if (!recoverListFocus(view))
                view.activate()
            return
        }
        if (typeof item.activate === "function")
            item.activate()
        else if (typeof item.clicked === "function")
            item.clicked()
    }
    function routeKey(key, phase, repeat) {
        const item = InputKeys.focusedChild(root)
        if (!item || InputKeys.isTextInputItem(item))
            return false
        if (kind !== "download" && !choosing)
            return false
        const view = kind === "download" ? downloadList : list
        if (!view.visible)
            return false
        if (InputKeys.isAccept(key))
            return true
        if (!InputKeys.isDirection(key))
            return false
        if (choosing && !view.activeFocus)
            return false
        if (phase === "press") {
            if (recoverListFocus(view))
                return true
            if (key === Qt.Key_Up || key === Qt.Key_Down) {
                const next = view.currentIndex + (key === Qt.Key_Down ? 1 : -1)
                if (next >= 0 && next < view.count) {
                    view.currentIndex = next
                    view.positionViewAtIndex(next, ListView.Contain)
                } else if (choosing && key === Qt.Key_Down) {
                    name.focusRow()
                } else {
                    InputKeys.focus(cancelButton)
                }
            }
        }
        return true
    }
    Component.onCompleted: {
        if (choosing) {
            initialFocusPending = true
            loadTargets(false)
        }
        if (kind === "rename" || kind === "renameCollection")
            name.text = String(provider.arguments.title || "")
        Qt.callLater(() => {
            if (kind === "homePin")
                pin.focusRow()
            else if (kind === "download")
                InputKeys.focus(downloadList.count > 0 ? downloadList : cancelButton)
            else if (choosing)
                settleChoosingFocus(!busy)
            else if (naming)
                name.focusRow()
            else if (kind === "collectionSort" && sortButtons.count)
                InputKeys.focus(sortButtons.itemAt(0))
            else if (kind === "remoteControls" && remoteLoader.item)
                InputKeys.focus(remoteLoader.item)
            else
                InputKeys.focus(cancelButton)
        })
    }
    ColumnLayout {
        id: contentLayout
        anchors.fill: root.kind === "homePin" ? undefined : parent
        anchors.centerIn: root.kind === "homePin" ? parent : undefined
        anchors.margins: root.kind === "homePin" ? 0 : Metrics.pageMarginPx
        width: Math.min(parent.width - Metrics.pageMarginPx * 2, Metrics.scaled(520))
        height: root.kind === "homePin" ? implicitHeight : parent.height - Metrics.pageMarginPx * 2
        spacing: Metrics.scaled(12)
        AppText {
            Layout.fillWidth: true
            text: ({
                       download: qsTr("Choose version"),
                       playlist: qsTr("Add to playlist"),
                       collection: qsTr("Add to collection"),
                       rename: qsTr("Rename"),
                       renameCollection: qsTr("Rename collection"),
                       collectionSort: qsTr("Collection order"),
                       confirm: qsTr("Delete from the server?"),
                       remoteControls: qsTr("Device controls"),
                       homePin: qsTr("Unlock %1").arg(String(root.provider.arguments.title || qsTr("account")))
                   })[root.kind] || ""
            font.pixelSize: Metrics.titleSizePx
            font.weight: Font.DemiBold
            wrapMode: Text.WordWrap
        }
        SecondaryText {
            Layout.fillWidth: true
            visible: !!root.error
            text: root.error
            color: Theme.errorText
            wrapMode: Text.WordWrap
        }
        Loader {
            id: remoteLoader
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 0
            Layout.preferredHeight: active ? Math.max(Metrics.scaled(240), item ? item.implicitHeight : Metrics.scaled(
                                                                                      240)) : 0
            visible: active
            active: root.kind === "remoteControls"
            sourceComponent: root.remoteControls
        }
        TextFieldRow {
            id: pin
            Layout.fillWidth: true
            visible: root.kind === "homePin"
            label: root.pinLabel
            echoMode: TextInput.Password
            inputMethodHints: Qt.ImhDigitsOnly | Qt.ImhNoPredictiveText
            onAccepted: root.submitPin()
        }
        SecondaryText {
            Layout.fillWidth: true
            visible: root.kind === "homePin"
            text: root.pinExplanation
            wrapMode: Text.WordWrap
        }
        ToggleRow {
            Layout.fillWidth: true
            visible: root.rememberOffered
            title: root.rememberLabel
            description: root.rememberDescription
            checked: root.remember
            onToggled: checked => root.remember = checked
        }
        ListView {
            id: list
            objectName: "actionPickerList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 0
            Layout.preferredHeight: count > 0 ? (contentHeight > 0 ? contentHeight : count * Math.max(
                                                                         Metrics.touchTargetPx, Metrics.scaled(46))) : 0
            visible: root.choosing && count > 0
            clip: true
            model: root.provider ? root.provider.rows : null
            keyNavigationEnabled: true
            onCountChanged: if (count > 0)
                                root.settleChoosingFocus(false)
            delegate: MenuRow {
                required property var record
                required property int index
                width: ListView.view.width
                label: record.title
                iconName: root.kind === "collection" ? "video_library" : "playlist_play"
                highlighted: ListView.isCurrentItem && list.activeFocus
                onActivated: {
                    list.currentIndex = index
                    InputKeys.focus(list)
                    root.provider.complete({
                                               targetId: record.id,
                                               targetName: record.title
                                           })
                }
            }
            ListScrollBar {
                anchors.top: parent.top
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                flickable: list
            }
            function activate() {
                if (currentItem)
                    currentItem.activated()
            }

            TouchScroll {
                view: list
            }
        }
        ListView {
            id: downloadList
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 0
            Layout.preferredHeight: count > 0 ? (contentHeight > 0 ? contentHeight : count * Math.max(
                                                                         Metrics.touchTargetPx, Metrics.scaled(46))) : 0
            visible: root.kind === "download" && count > 0
            clip: true
            model: root.downloadVariants
            keyNavigationEnabled: true
            delegate: MenuRow {
                required property var modelData
                required property int index
                width: downloadList.width
                label: String(modelData.label || "")
                detail: String(modelData.detail || "")
                iconName: "download"
                highlighted: ListView.isCurrentItem && downloadList.activeFocus
                onActivated: {
                    downloadList.currentIndex = index
                    InputKeys.focus(downloadList)
                    root.provider.complete({
                                               variantId: modelData.id
                                           })
                }
            }
            ListScrollBar {
                anchors.top: parent.top
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                flickable: downloadList
            }
            function activate() {
                if (currentItem)
                    currentItem.activated()
            }

            TouchScroll {
                view: downloadList
            }
        }
        ActionButton {
            visible: root.choosing && !root.exhausted
            enabled: !root.busy
            text: root.busy ? qsTr("Loading…") : qsTr("Load more")
            onClicked: root.loadTargets(true)
        }
        Repeater {
            id: sortButtons
            model: root.kind === "collectionSort" ? root.sortChoices : []
            delegate: ActionButton {
                required property var modelData
                text: modelData.label
                onClicked: root.provider.complete({
                                                      sort: modelData.value
                                                  })
            }
        }
        RowLayout {
            Layout.fillWidth: true
            visible: root.naming
            spacing: Metrics.scaled(10)

            TextFieldRow {
                id: name
                objectName: "actionPickerNameField"
                Layout.fillWidth: true
                label: root.choosing ? qsTr("New %1").arg(root.kind) : qsTr("Name")
                KeyNavigation.right: createButton.visible && createButton.enabled ? createButton : null
                KeyNavigation.down: cancelButton
                onAccepted: root.submitNewName()
            }

            ActionButton {
                id: createButton
                objectName: "actionPickerCreateButton"
                Layout.alignment: Qt.AlignVCenter
                visible: root.choosing
                enabled: !root.busy && !!name.text.trim()
                text: qsTr("Create")
                kind: "primary"
                KeyNavigation.left: name
                KeyNavigation.down: cancelButton
                onClicked: root.submitNewName()
            }
        }
        RowLayout {
            objectName: "actionPickerFooter"
            Layout.alignment: Qt.AlignRight
            spacing: Metrics.scaled(10)
            ActionButton {
                id: cancelButton
                text: root.kind === "remoteControls" ? qsTr("Close") : qsTr("Cancel")
                onClicked: root.provider.close()
            }
            ActionButton {
                visible: root.kind === "homePin"
                text: qsTr("Unlock")
                kind: "primary"
                onClicked: root.submitPin()
            }
            ActionButton {
                id: confirm
                visible: root.kind === "confirm" || (root.naming && !root.choosing)
                enabled: !root.busy && (root.kind === "confirm" || !!name.text.trim())
                text: root.kind === "confirm" ? qsTr("Delete") : qsTr("Save")
                kind: root.kind === "confirm" ? "danger" : "primary"
                onClicked: root.provider.complete(root.kind === "confirm" ? {
                                                                                confirmed: true
                                                                            } : {
                                                      newName: name.text.trim()
                                                  })
            }
        }
    }
}
