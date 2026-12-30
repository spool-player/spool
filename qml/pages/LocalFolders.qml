pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import Spool

FocusScope {
    id: root
    property var provider
    property var folders: provider && provider.arguments.configuration ? (provider.arguments.configuration.folders || []).slice(
                                                                             ) : []
    property string error: ""

    property bool checking: false

    function addFolder(value, saveAfter = false) {
        if (checking)
            return
        const folder = String(value || "").trim()
        if (!folder || folders.includes(folder)) {
            path.text = ""
            if (saveAfter)
                finishSave()
            return
        }
        error = ""
        checking = true
        function failed() {
            checking = false
            error = qsTr("Spool can’t open this folder. Check the path and your permissions.")
        }
        provider.request("checkFolder", {
                             path: folder
                         }).then(result => {
                             if (!result.available)
                                 return failed()
                             checking = false
                             folders = folders.concat([folder])
                             path.text = ""
                             if (saveAfter)
                                 finishSave()
                         }, failed)
    }
    function save() {
        addFolder(path.text, true)
    }
    function finishSave() {
        if (!folders.length) {
            error = qsTr("Choose at least one folder. Nothing is added automatically.")
            return
        }
        provider.complete({
                              account: "local-library",
                              label: qsTr("Local files"),
                              configuration: {
                                  folders: folders
                              }
                          })
    }
    function activate() {
        const item = InputKeys.focusedChild(root)
        if (item && typeof item.activate === "function")
            item.activate()
        else if (item && typeof item.clicked === "function")
            item.clicked()
    }
    Component.onCompleted: Qt.callLater(() => path.focusRow())

    ColumnLayout {
        anchors.centerIn: parent
        width: Math.min(parent.width - Metrics.pageMarginPx * 2, Metrics.scaled(720))
        spacing: Metrics.scaled(12)
        AppText {
            text: qsTr("Local files")
            font.pixelSize: Metrics.titleSizePx
            font.weight: Font.DemiBold
        }
        SecondaryText {
            Layout.fillWidth: true
            text: qsTr(
                      "Choose the folders to combine into one library. Subfolders are included; overlapping folders do not duplicate files. Changes are detected automatically.")
            wrapMode: Text.WordWrap
        }
        SecondaryText {
            readonly property var library: root.provider && root.provider.arguments.nativeProvider
            Layout.fillWidth: true
            visible: text.length > 0
            text: library ? library.folderNotice : ""
            textFormat: Text.PlainText
            color: Theme.errorText
            wrapMode: Text.Wrap
        }
        ListView {
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(contentHeight, root.height * 0.35)
            clip: true
            model: root.folders
            delegate: RowLayout {
                required property string modelData
                required property int index
                width: ListView.view.width
                SecondaryText {
                    Layout.fillWidth: true
                    text: modelData
                    elide: Text.ElideMiddle
                }
                ActionButton {
                    text: qsTr("Remove")
                    kind: "flat"
                    onClicked: root.folders = root.folders.filter((_, i) => i !== index)
                }
            }
        }
        TextFieldRow {
            id: path
            Layout.fillWidth: true
            enabled: !root.checking
            label: qsTr("Folder path")
            onTextEdited: root.error = ""
            onAccepted: root.addFolder(text)
        }
        RowLayout {
            enabled: !root.checking
            ActionButton {
                text: qsTr("Add folder")
                enabled: path.text.trim().length > 0
                onClicked: root.addFolder(path.text)
            }
            ActionButton {
                text: qsTr("Browse…")
                onClicked: folderDialog.active = true
            }
        }
        SecondaryText {
            Layout.fillWidth: true
            visible: root.error.length > 0
            text: root.error
            color: Theme.errorText
            wrapMode: Text.WordWrap
        }
        ActionButton {
            Layout.fillWidth: true
            text: root.provider && root.provider.role === "settings" ? qsTr("Save folders and rescan") : qsTr(
                                                                           "Add library")
            enabled: !root.checking
            kind: "primary"
            onClicked: root.save()
        }
    }
    Loader {
        id: folderDialog
        active: false
        source: "DesktopFolderDialog.qml"
        onLoaded: {
            item.title = qsTr("Choose a media folder")
            item.open()
        }
        Connections {
            target: folderDialog.item
            function onFolderSelected(folder) {
                root.addFolder(folder)
                folderDialog.active = false
            }
            function onDismissed() {
                folderDialog.active = false
            }
        }
    }
}
