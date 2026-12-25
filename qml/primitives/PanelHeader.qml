import QtQuick
import QtQuick.Layouts
import "../theme"

// The name of a panel and the button that closes it, on one line. What is put
// inside stands between the two.
RowLayout {
    id: root

    property string title: ""
    property int titleLines: 1
    property bool closeVisible: false
    property string closeName: qsTr("Close")
    readonly property alias closeButton: closeIcon
    default property alias actions: slot.data

    signal closed

    spacing: Metrics.scaled(4)

    AppText {
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        text: root.title
        font.pixelSize: Metrics.titleSizePx
        font.weight: Font.DemiBold
        wrapMode: root.titleLines > 1 ? Text.Wrap : Text.NoWrap
        maximumLineCount: root.titleLines
        elide: Text.ElideRight
    }

    RowLayout {
        id: slot
    }

    // For a finger or a mouse. A remote closes with Back, and one more stop
    // before the rows would only be in its way.
    IconButton {
        id: closeIcon
        objectName: "panelCloseButton"
        visible: root.closeVisible
        Layout.preferredWidth: Math.max(48, Metrics.touchTargetPx, Metrics.scaled(44))
        Layout.preferredHeight: Layout.preferredWidth
        Layout.alignment: root.titleLines > 1 ? Qt.AlignTop : Qt.AlignVCenter
        focusPolicy: Qt.NoFocus
        chromeless: true
        iconName: "close"
        accessibleName: root.closeName
        onClicked: root.closed()
    }
}
