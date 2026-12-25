import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

Rectangle {
    id: root

    property string text: ""
    property bool cancellable: false
    signal cancelled

    color: Theme.busyScrim
    function activate() {
        cancelled()
    }
    function back() {
        cancelled()
        return true
    }

    MouseArea {
        anchors.fill: parent
    }

    Surface {
        anchors.centerIn: parent
        width: Math.min(Metrics.scaled(510), parent.width - Metrics.scaled(40))
        height: column.implicitHeight + Metrics.scaled(48)
        elevated: true

        ColumnLayout {
            id: column
            anchors.centerIn: parent
            width: parent.width - Metrics.scaled(48)
            spacing: Metrics.scaled(20)

            RowLayout {
                Layout.alignment: Qt.AlignHCenter
                Layout.fillWidth: false
                Layout.maximumWidth: column.width
                spacing: Metrics.scaled(16)

                BusySpinner {
                    running: true
                    Layout.preferredWidth: Metrics.scaled(30)
                    Layout.preferredHeight: Metrics.scaled(30)
                }

                AppText {
                    Layout.fillWidth: true
                    text: root.text
                    font.pixelSize: Metrics.bodySizePx
                    wrapMode: Text.Wrap
                }
            }

            ActionButton {
                objectName: "cancelPlaybackStart"
                Layout.alignment: Qt.AlignHCenter
                Layout.minimumHeight: Math.max(48, Metrics.touchTargetPx)
                visible: root.cancellable
                text: qsTr("Cancel")
                focused: Metrics.keyboardFocusActive
                onClicked: root.cancelled()
            }
        }
    }
}
