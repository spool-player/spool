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
    // How high the content would like to be. A sheet stops there, or where the
    // picture needs the rest, until it is pulled up. Without it, a sheet takes
    // all it may.
    property real contentHeight: Infinity
    // Leave room above the queue even when pulled all the way up. In a window
    // too short for both, as on a split screen, the queue keeps its rows.
    property real controlsRoom: 0
    readonly property bool coversControls: sheet && controlsRoom > panel.height / 2
    property real controlsTop: panel.height
    readonly property real fullHeight: Math.min(panel.height * 0.85, coversControls ? Infinity : panel.height
                                                                                      - controlsRoom, contentHeight
                                                + handleHeight + padding * 2 + panel.SafeArea.margins.bottom)
    readonly property real lift: contentHeight < Infinity ? Math.max(0, fullHeight - panel.height * 0.6) : 0
    readonly property real sheetTop: sheet ? Math.round(panel.height - fullHeight + Math.max(0, lift + Math.min(0,
                                                                                                                pulled))) :
                                             0
    readonly property real handleHeight: sheet ? Metrics.scaled(12) : 0

    readonly property real leftInset: docked ? padding + panel.SafeArea.margins.left : Metrics.pageMarginPx
    readonly property real rightInset: docked ? padding + panel.SafeArea.margins.right : Metrics.pageMarginPx
    readonly property real topInset: sheet ? sheetTop + handleHeight + padding : docked ? padding
                                                                                          + panel.SafeArea.margins.top :
                                                                                          Metrics.pageMarginPx
    readonly property real bottomInset: docked ? padding + panel.SafeArea.margins.bottom : Metrics.pageMarginPx
    // How far the finger has pulled the sheet from its place; less than nothing
    // is up, where it grows instead of moving.
    property real pulled: 0
    readonly property real slide: Math.max(0, pulled)
    // Whether a sheet darkens what stays under it.
    property bool dimmed: true
    // What it leaves free, with the same gap around as it has to the edge.
    readonly property real gap: panel.width - x - width
    readonly property rect room: sheet ? Qt.rect(0, panel.SafeArea.margins.top, panel.width, sheetTop
                                                 - panel.SafeArea.margins.top) : Qt.rect(gap, gap, x - 2 * gap,
                                                                                         panel.height - 2 * gap)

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
            settleAt(0)
    }

    function settleAt(place) {
        settle.to = place
        settle.restart()
    }

    NumberAnimation {
        id: settle
        target: root
        property: "pulled"
        duration: Theme.reducedMotion ? 0 : 200
        easing.type: Easing.OutCubic
    }

    Rectangle {
        objectName: "panelScrim"
        parent: root.panel
        anchors.fill: parent
        z: -1
        visible: root.sheet
        color: root.dimmed ? "#99000000" : "transparent"
        opacity: 1 - Math.min(1, root.slide / Math.max(1, root.height))

        MouseArea {
            anchors.fill: parent
            anchors.bottomMargin: root.coversControls ? 0 : Math.max(0, root.panel.height - root.controlsTop
                                                                     + root.slide)
            onClicked: root.dismissed()
        }
    }

    PopupShield {}

    Item {
        width: parent.width
        height: root.handleHeight + root.padding + Metrics.controlHeightPx
        visible: root.sheet

        DragHandler {
            property real start: 0
            target: null
            xAxis.enabled: false
            onActiveTranslationChanged: if (active)
                                            root.pulled = Math.max(-root.lift, start + activeTranslation.y)
            onActiveChanged: {
                if (active) {
                    settle.stop()
                    start = root.pulled
                } else if (root.pulled > root.height * 0.3) {
                    root.dismissed()
                } else {
                    // A quarter of the way says which way it was meant to go.
                    const up = root.pulled < start ? start - root.pulled > root.lift / 4 : root.pulled - start
                                                     < root.lift / 4 && start < 0
                    root.settleAt(up ? -root.lift : 0)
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
