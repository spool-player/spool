import QtQuick
import "../theme"

Surface {
    id: root
    property string title: qsTr("Nothing here yet")
    property string detail: "..."
    property bool error: false
    property string actionText: ""
    property string actionObjectName: ""
    readonly property alias actionButton: actionBtn
    signal actionTriggered

    baseColor: error ? Theme.errorPanel : Theme.bgPanel
    border.color: error ? Qt.rgba(Theme.errorText.r, Theme.errorText.g, Theme.errorText.b, 0.35) : Theme.border
    implicitWidth: Metrics.scaled(360)
    implicitHeight: Math.max(Metrics.scaled(128), content.implicitHeight + Metrics.scaled(40))

    Column {
        id: content
        anchors.centerIn: parent
        width: Math.max(0, root.width - Metrics.scaled(48))
        spacing: Metrics.scaled(10)

        AppText {
            anchors.horizontalCenter: parent.horizontalCenter
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            text: root.title
            color: root.error ? Theme.errorText : Theme.textPrimary
            font.pixelSize: Metrics.bodySizePx + 2
            font.weight: Font.DemiBold
        }
        SecondaryText {
            anchors.horizontalCenter: parent.horizontalCenter
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            visible: text.length > 0
            text: root.detail
            color: root.error ? Theme.errorText : Theme.textMuted
            opacity: root.error ? 0.9 : 1
            font.pixelSize: Metrics.metaSizePx
        }
        ActionButton {
            id: actionBtn
            objectName: root.actionObjectName
            anchors.horizontalCenter: parent.horizontalCenter
            visible: root.actionText.length > 0
            text: root.actionText
            kind: "primary"
            Keys.onReturnPressed: event => {
                root.actionTriggered()
                event.accepted = true
            }
            Keys.onEnterPressed: event => {
                root.actionTriggered()
                event.accepted = true
            }
            Keys.onSpacePressed: event => {
                root.actionTriggered()
                event.accepted = true
            }
            onClicked: root.actionTriggered()
        }
    }
}
