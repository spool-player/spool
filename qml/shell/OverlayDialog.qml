import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

FocusScope {
    id: root
    default property alias content: body.data
    property real preferredWidth: 620
    property real preferredHeight: -1
    property real minimumHeight: 0
    property real padding: 24
    property real viewportMargin: 48
    property color panelColor: Theme.bgPanel
    // On a phone: the panel stands on the bottom edge, as wide as the screen,
    // and a drag down on its top puts it away.
    property bool sheet: false
    // As high as the screen lets it, whatever is in it.
    property bool sheetFills: false
    // How far the sheet is from its place, as a part of its height.
    property real sheetAway: 0
    readonly property alias panel: panelSurface
    signal dismissed

    anchors.fill: parent
    focus: true

    Rectangle {
        anchors.fill: parent
        color: "#99000000"
        opacity: 1 - root.sheetAway
        MouseArea {
            anchors.fill: parent
            onClicked: root.dismissed()
        }
    }

    Component.onCompleted: if (sheet && !Theme.reducedMotion) {
                               sheetAway = 1
                               sheetReturn.start()
                           }

    NumberAnimation {
        id: sheetReturn
        target: root
        property: "sheetAway"
        to: 0
        duration: Theme.reducedMotion ? 0 : 200
        easing.type: Easing.OutCubic
    }

    Surface {
        id: panelSurface
        objectName: "overlayDialogPanel"
        anchors.centerIn: root.sheet ? undefined : parent
        anchors.horizontalCenter: root.sheet ? parent.horizontalCenter : undefined
        anchors.bottom: root.sheet ? parent.bottom : undefined
        anchors.bottomMargin: -root.sheetAway * height
        readonly property real handleHeight: root.sheet ? Metrics.scaled(24) : 0
        readonly property real bottomInset: root.sheet ? root.SafeArea.margins.bottom : 0
        readonly property real maxHeight: Math.max(0, root.sheet ? parent.height - root.SafeArea.margins.top - Metrics.scaled(
                                                                       8) : parent.height - Metrics.scaled(
                                                                       root.viewportMargin * 2))
        readonly property real naturalHeight: root.preferredHeight > 0 ? Metrics.scaled(root.preferredHeight) :
                                                                         body.implicitHeight + body.anchors.topMargin
                                                                         + body.anchors.bottomMargin
        width: root.sheet ? parent.width : Math.min(Math.max(0, parent.width - Metrics.scaled(root.viewportMargin * 2)),
                                                    Metrics.scaled(root.preferredWidth))
        height: root.sheet && root.sheetFills ? maxHeight : Math.min(maxHeight, Math.max(Metrics.scaled(
                                                                                             root.minimumHeight),
                                                                                         naturalHeight))
        bottomLeftRadius: root.sheet ? 0 : radius
        bottomRightRadius: bottomLeftRadius
        border.width: root.sheet ? 0 : 1

        elevated: true
        baseColor: root.panelColor

        PopupShield {}

        Item {
            anchors.left: parent.left
            anchors.right: parent.right
            height: panelSurface.handleHeight + Metrics.scaled(48)
            visible: root.sheet

            DragHandler {
                target: null
                xAxis.enabled: false
                onActiveTranslationChanged: if (active)
                                                root.sheetAway = Math.max(0, activeTranslation.y / panelSurface.height)
                onActiveChanged: {
                    if (active) {
                        sheetReturn.stop()
                        return
                    }
                    const thrown = root.sheetAway > 0.3
                    sheetReturn.start()
                    if (thrown)
                        root.dismissed()
                }
            }

            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                y: Metrics.scaled(10)
                width: Metrics.scaled(36)
                height: Metrics.scaled(4)
                radius: height / 2
                color: Theme.borderStrong
            }
        }

        ColumnLayout {
            id: body
            anchors.fill: parent
            anchors.margins: Metrics.scaled(root.padding)
            anchors.topMargin: panelSurface.handleHeight + Metrics.scaled(root.sheet ? 4 : root.padding)
            anchors.bottomMargin: panelSurface.bottomInset + Metrics.scaled(root.padding)
            spacing: Metrics.scaled(14)
        }
    }
}
