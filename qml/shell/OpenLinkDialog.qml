import QtQuick
import QtQuick.Layouts
import Spool
import "../theme"
import "../primitives"

// Asks for the address of something to play. It only checks what a person can
// mistype; the shell opens the link like a dropped one.
OverlayDialog {
    id: root

    // A desktop also has paths another program can hand over as file URLs.
    property bool acceptsFiles: false
    readonly property var stops: [field, cancelButton, pasteButton, playButton]
    signal submitted(string link)

    preferredWidth: 560
    viewportMargin: 12
    Accessible.role: Accessible.Dialog
    Accessible.name: heading.text

    Component.onCompleted: field.focusField()

    function problemWith(link) {
        const parts = /^([a-z][a-z0-9+.-]*):\/\/([^\/?#]*)/i.exec(link)
        const scheme = parts ? parts[1].toLowerCase() : ""
        if (!link)
            return qsTr("Enter a link to a video or audio file.")
        if (acceptsFiles && scheme === "file")
            return ""
        if ((scheme !== "https" && scheme !== "http") || !parts[2])
            return qsTr("Use a link that starts with https:// or http://.")
        return parts[2].includes("@") ? qsTr("Links that contain a user name or password can't be opened.") : ""
    }

    function submit() {
        const link = field.text.trim()
        problem.text = problemWith(link)
        if (problem.text.length > 0)
            field.focusField()
        else
            submitted(link)
    }

    function back() {
        if (!field.releaseTextInput())
            dismissed()
        return true
    }

    function activate() {
        const stop = stops.find(item => item.activeFocus) || field
        if (stop === field)
            field.activate()
        else
            stop.clicked()
    }

    function routeKey(key, phase) {
        if (InputKeys.isBack(key, false, false))
            return false
        if (!InputKeys.isDirection(key) || phase !== "press")
            return true
        const index = stops.findIndex(item => item.activeFocus)
        if (InputKeys.isVertical(key))
            InputKeys.focus(key === Qt.Key_Down ? playButton : field)
        else if (index > 0)
            InputKeys.focus(stops[Math.max(1, Math.min(stops.length - 1, index + (key === Qt.Key_Right ? 1 : -1)))])
        return true
    }

    AppText {
        id: heading
        Layout.fillWidth: true
        text: qsTr("Open a link")
        font.pixelSize: Metrics.titleSizePx
        font.weight: Font.DemiBold
        wrapMode: Text.Wrap
        Accessible.role: Accessible.Heading
        Accessible.name: text
    }

    TextFieldRow {
        id: field
        objectName: "openLinkField"
        Layout.fillWidth: true
        label: qsTr("Link")
        placeholderText: "https://"
        inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
        enterKeyType: Qt.EnterKeyGo
        onTextEdited: problem.text = ""
        onAccepted: root.submit()
    }

    AppText {
        id: problem
        objectName: "openLinkProblem"
        Layout.fillWidth: true
        visible: text.length > 0
        color: Theme.errorText
        font.pixelSize: Metrics.bodySizePx
        wrapMode: Text.Wrap
        Accessible.role: Accessible.AlertMessage
        Accessible.name: text
    }

    Flow {
        Layout.fillWidth: true
        Layout.preferredHeight: childrenRect.height
        layoutDirection: Qt.RightToLeft
        spacing: Metrics.scaled(8)

        ActionButton {
            id: playButton
            objectName: "openLinkPlay"
            kind: "primary"
            text: qsTr("Play")
            onClicked: root.submit()
        }

        ActionButton {
            id: pasteButton
            objectName: "openLinkPaste"
            text: qsTr("Paste")
            onClicked: {
                field.paste()
                problem.text = ""
            }
        }

        ActionButton {
            id: cancelButton
            objectName: "openLinkCancel"
            text: qsTr("Cancel")
            onClicked: root.dismissed()
        }
    }
}
