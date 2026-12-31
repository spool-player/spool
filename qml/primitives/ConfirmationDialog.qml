pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"

FocusScope {
    id: root

    property string title: qsTr("Confirm")
    property string message: ""
    property string confirmText: qsTr("Confirm")
    property bool destructive: false
    property string cancelText: qsTr("Cancel")
    // An optional second answer between Cancel and the confirmation.
    property string alternativeText: ""
    property list<string> extraChoices: []
    // Questions without a risky answer start on the confirmation instead.
    property bool focusConfirm: false

    signal accepted
    signal alternativeChosen
    signal extraChosen(int index)
    signal dismissed

    readonly property var buttons: buttonLayout.children.filter(child => child instanceof ActionButton && child.visible)

    anchors.fill: parent
    focus: true
    z: 200

    function routeKey(key, phase, repeat) {
        if (InputKeys.isBack(key, false, false)) {
            if (phase === "press" && !repeat)
                dismissed()
            return phase === "press"
        }
        if (!InputKeys.isDirection(key))
            return InputKeys.isAccept(key)
        if (phase === "press" && (InputKeys.isHorizontal(key) || buttonLayout.columns === 1)) {
            const index = buttons.findIndex(button => button.activeFocus)
            const step = key === Qt.Key_Left || key === Qt.Key_Up ? -1 : 1
            InputKeys.focus(buttons[Math.max(0, Math.min(buttons.length - 1, index + step))])
        }
        return true
    }

    function activate() {
        const focused = buttons.find(button => button.activeFocus)
        if (focused)
            focused.clicked()
        else
            dismissed()
    }

    function back() {
        dismissed()
        return true
    }

    Component.onCompleted: Qt.callLater(function () {
        InputKeys.focus(root.focusConfirm || !cancelButton.visible ? confirmButton : cancelButton)
    })

    Rectangle {
        anchors.fill: parent
        color: "#99000000"

        TapHandler {
            gesturePolicy: TapHandler.ReleaseWithinBounds
            onTapped: root.dismissed()
        }
    }

    Surface {
        anchors.centerIn: parent
        width: Math.min(parent.width - Metrics.pageMarginPx * 2, Metrics.scaled(560))
        height: Math.min(parent.height - Metrics.scaled(24), content.implicitHeight + 2 * viewport.anchors.margins)
        elevated: true
        baseColor: Theme.bgPanel

        PopupShield {}

        Flickable {
            id: viewport
            anchors.fill: parent
            anchors.margins: Metrics.scaled(24)
            contentHeight: content.implicitHeight
            interactive: contentHeight > height
            clip: true
            boundsBehavior: Flickable.StopAtBounds

            ColumnLayout {
                id: content
                width: viewport.width
                spacing: Metrics.scaled(16)

                AppText {
                    Layout.fillWidth: true
                    text: root.title
                    font.pixelSize: Metrics.titleSizePx
                    font.weight: Font.DemiBold
                    wrapMode: Text.Wrap
                }

                AppText {
                    Layout.fillWidth: true
                    visible: text.length > 0
                    text: root.message
                    color: Theme.textSecondary
                    font.pixelSize: Metrics.bodySizePx
                    wrapMode: Text.Wrap
                }

                GridLayout {
                    id: buttonLayout
                    columns: root.alternativeText.length > 0 || root.extraChoices.length || content.width
                             < Metrics.scaled(360) ? 1 : 3
                    Layout.fillWidth: true
                    Layout.topMargin: Metrics.scaled(8)
                    rowSpacing: Metrics.scaled(12)
                    columnSpacing: Metrics.scaled(12)

                    Item {
                        Layout.fillWidth: true
                        visible: buttonLayout.columns > 1
                    }

                    DialogButton {
                        id: cancelButton
                        visible: root.cancelText.length > 0
                        text: root.cancelText
                        onClicked: root.dismissed()
                    }

                    DialogButton {
                        visible: root.alternativeText.length > 0
                        text: root.alternativeText
                        onClicked: root.alternativeChosen()
                    }

                    DialogButton {
                        id: confirmButton
                        text: root.confirmText
                        kind: root.destructive ? "danger" : "primary"
                        onClicked: root.accepted()
                    }

                    Repeater {
                        model: root.extraChoices
                        delegate: DialogButton {
                            required property string modelData
                            required property int index
                            text: modelData
                            onClicked: root.extraChosen(index)
                        }
                    }
                }
            }
        }
    }

    component DialogButton: ActionButton {
        Layout.fillWidth: buttonLayout.columns === 1
        Layout.minimumWidth: 0
        Layout.maximumWidth: content.width
        onActiveFocusChanged: if (activeFocus)
                                  InputKeys.positionChild(viewport, this)
    }
}
