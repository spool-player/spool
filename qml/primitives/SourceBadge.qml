import QtQuick
import "../theme"

// Where something comes from, when there is more than one place it could:
// a provider's mark beside a server's name, as a quiet pill that reads over
// artwork as well as over the page.
OverlayPill {
    id: root

    property url iconUrl
    property string text: ""
    property int iconSize: Metrics.scaled(18)
    property real maximumWidth: Metrics.scaled(260)

    readonly property real horizontalPadding: Metrics.scaled(overlay ? 16 : 14)
    readonly property bool iconReady: icon.status === Image.Ready
    readonly property real labelMaxWidth: Math.max(0, Math.min(Metrics.scaled(220), maximumWidth - horizontalPadding - (
                                                                   iconReady ? iconSize + content.spacing : 0)))

    // A letter or two says nothing: with no room for a name show the mark
    // alone, or nothing.
    readonly property bool labelFits: labelMaxWidth >= Metrics.scaled(24)

    visible: text.length > 0 && (labelFits || iconReady)
    implicitWidth: Math.min(maximumWidth, content.implicitWidth + horizontalPadding)
    implicitHeight: Math.max(iconSize, label.implicitHeight) + Metrics.scaled(10)
    clip: true

    Row {
        id: content
        anchors.centerIn: parent
        spacing: Metrics.scaled(7)

        Image {
            id: icon
            anchors.verticalCenter: parent.verticalCenter
            width: root.iconSize
            height: root.iconSize
            visible: root.iconReady
            source: root.iconUrl
            sourceSize.width: width * 2
            sourceSize.height: height * 2
            fillMode: Image.PreserveAspectFit
            asynchronous: true
            smooth: true
        }

        AppText {
            id: label
            anchors.verticalCenter: parent.verticalCenter
            visible: root.labelFits
            Accessible.ignored: !root.visible || !visible
            width: Math.min(Math.ceil(implicitWidth), root.labelMaxWidth)
            text: root.text
            color: Theme.textPrimary
            font.pixelSize: Metrics.metaSizePx
            font.weight: Font.DemiBold
            elide: Text.ElideRight
            maximumLineCount: 1
        }
    }
}
