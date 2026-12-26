import QtQuick
import QtQuick.Layouts
import "../theme"

// The top of a settings page: the way back and the page's name. Items declared
// inside follow the name.
RowLayout {
    id: root

    property string title: ""
    property bool backVisible: true
    readonly property alias backButton: back
    signal backRequested

    spacing: Metrics.scaled(6)

    IconButton {
        id: back
        objectName: "pageBack"
        visible: root.backVisible
        iconName: "arrow_back"
        accessibleName: qsTr("Back")
        onClicked: root.backRequested()
    }
    AppText {
        Layout.fillWidth: true
        text: root.title
        font.pixelSize: Metrics.titleSizePx
        wrapMode: Text.Wrap
        Accessible.name: text
        Accessible.role: Accessible.Heading
    }
}
