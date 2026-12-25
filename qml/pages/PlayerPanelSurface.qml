import QtQuick
import Spool
import "../primitives"
import "../theme"

// The ground under a panel over the picture, and the room it leaves around the
// panel's content. For a remote or a mouse it floats beside the edge. Under a
// finger it belongs to the edge: the right one where the picture keeps room
// beside it, else the bottom one, from where it can be pulled away.
Surface {
    id: root

    required property Item panel
    required property Item content
    property real padding: Metrics.scaled(14)
    readonly property bool docked: Boolean(Platform.touchscreen)
    readonly property bool sheet: docked && Metrics.sheetMenus
    readonly property real sheetTop: sheet ? Math.round(panel.height * 0.15) : 0
    readonly property real handleHeight: sheet ? Metrics.scaled(12) : 0

    readonly property real leftInset: docked ? padding + panel.SafeArea.margins.left : Metrics.pageMarginPx
    readonly property real rightInset: docked ? padding + panel.SafeArea.margins.right : Metrics.pageMarginPx
    readonly property real topInset: sheet ? sheetTop + handleHeight + padding : docked ? padding
                                                                                          + panel.SafeArea.margins.top :
                                                                                          Metrics.pageMarginPx
    readonly property real bottomInset: docked ? padding + panel.SafeArea.margins.bottom : Metrics.pageMarginPx
    // How far the finger has pulled the sheet from its place.
    property real pulled: 0

    signal dismissed

    x: sheet ? 0 : content.x - padding
    y: docked ? sheetTop : topInset - padding
    width: docked ? panel.width - x : content.width + padding * 2
    height: docked ? panel.height - y : panel.height - topInset - bottomInset + padding * 2
    topRightRadius: docked && !sheet ? 0 : radius
    bottomLeftRadius: docked ? 0 : radius
    topLeftRadius: docked && !sheet ? 0 : radius
    bottomRightRadius: bottomLeftRadius
    border.width: docked ? 0 : 1
    baseColor: Theme.bgPanel
    elevated: true

    onVisibleChanged: {
        settle.stop()
        pulled = visible && sheet && !Theme.reducedMotion ? height : 0
        if (pulled > 0)
            settle.start()
    }

    NumberAnimation {
        id: settle
        target: root
        property: "pulled"
        to: 0
        duration: Theme.reducedMotion ? 0 : 200
        easing.type: Easing.OutCubic
    }

    Rectangle {
        parent: root.panel
        anchors.fill: parent
        z: -1
        visible: root.sheet
        color: "#99000000"
        opacity: 1 - Math.min(1, root.pulled / Math.max(1, root.height))

        MouseArea {
            anchors.fill: parent
            onClicked: root.dismissed()
        }
    }

    PopupShield {}

    Item {
        width: parent.width
        height: root.handleHeight + root.padding + Metrics.controlHeightPx
        visible: root.sheet

        DragHandler {
            target: null
            xAxis.enabled: false
            onActiveTranslationChanged: if (active)
                                            root.pulled = Math.max(0, activeTranslation.y)
            onActiveChanged: {
                if (active) {
                    settle.stop()
                } else if (root.pulled > root.height * 0.3) {
                    root.dismissed()
                } else {
                    settle.start()
                }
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
}
