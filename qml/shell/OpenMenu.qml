import QtQuick
import Spool
import "../primitives"

// The Open entry in the bar: its menu, then the dialog that asks for a link.
// Not offered on a television. A media address is far longer than the server
// names typed there with a remote, and other apps can still send one.
Item {
    id: root

    readonly property bool available: !Platform.isTV && (Platform.hasDesktopPointer || Platform.isMobile)
    property Item anchorItem: null
    // "" while closed.
    property string stage: ""
    readonly property bool opened: stage !== ""
    signal filesRequested
    signal linkRequested(string link)
    signal closed

    anchors.fill: parent
    // The dialog centres itself in what the on-screen keyboard leaves.
    anchors.bottomMargin: {
        const keyboard = Qt.inputMethod.visible ? Qt.inputMethod.keyboardRectangle : null
        return parent && keyboard && keyboard.height > 0 ? Math.max(0, parent.height - keyboard.y) : 0
    }

    function open() {
        if (available)
            stage = "choice"
    }

    function close() {
        stage = ""
        closed()
    }

    function back() {
        return panel.item.back()
    }

    function activate() {
        panel.item.activate()
    }

    function routeKey(key, phase, repeat) {
        return panel.item.routeKey(key, phase, repeat)
    }

    Loader {
        id: panel
        anchors.fill: parent
        // Nothing while closed: a dialog standing by would be built first and
        // call up the keyboard before the menu took its place.
        sourceComponent: root.stage === "choice" ? choice : root.stage === "link" ? link : null
    }

    Component {
        id: choice
        OptionPickerDialog {
            objectName: "openChoice"
            title: qsTr("Open")
            options: [qsTr("Files…"), qsTr("Link…")]
            currentIndex: -1
            activatesOnRelease: true
            anchorItem: root.anchorItem
            onSelected: index => {
                if (index === 1) {
                    root.stage = "link"
                    return
                }
                root.close()
                root.filesRequested()
            }
            onDismissed: root.close()
        }
    }

    Component {
        id: link
        OpenLinkDialog {
            objectName: "openLink"
            acceptsFiles: Platform.hasDesktopPointer
            onSubmitted: address => {
                root.close()
                root.linkRequested(address)
            }
            onDismissed: root.close()
        }
    }
}
