pragma ComponentBehavior: Bound

import QtQuick
import Spool
import "../theme"
import "../primitives"
import "../primitives/ItemTypes.js" as ItemTypes

Rectangle {
    id: root
    required property var controller
    required property bool active
    required property real seconds
    required property real availableHeight
    required property real fraction
    property string textureName: ""
    property bool showTime: true
    readonly property bool selecting: active && Boolean(controller?.trickplayAvailable)
    property var frame: ({})
    property bool pending: selecting
    readonly property bool picture: frame.available === true && image.ready
    readonly property real aspect: picture && frame.height > 0 ? frame.width / frame.height : 16 / 9
    readonly property real previewScale: typeof Settings !== "undefined" ? Math.max(25, Math.min(200, Number(
                                                                                                     Settings.values["playback/trickplayPreviewScalePercent"])
                                                                                                 || 100)) / 100 : 1
    readonly property int padding: Metrics.scaled(6)
    readonly property int gap: showTime && picture ? padding : 0
    readonly property real pictureWidth: picture ? Math.max(0, Math.min(Metrics.scaled(260) * previewScale, parent.width
                                                                        - 2 * padding, (availableHeight - clock.height
                                                                                        - 2 * padding - gap) * aspect)) :
                                                   0
    visible: active && (showTime || picture)
    width: Math.max(clock.implicitWidth + padding * 2, pictureWidth) + padding * 2
    height: clock.height + 2 * padding + image.height + gap
    x: Math.max(0, Math.min(parent.width - width, fraction * parent.width - width / 2))
    anchors.bottom: parent.top
    radius: Theme.radiusSmall
    color: Theme.bgRaised
    border.color: Theme.borderStrong
    Accessible.ignored: true

    function refresh() {
        pending = selecting
        if (!selecting)
            frame = ({})
    }
    onSelectingChanged: refresh()
    onSecondsChanged: pending = selecting
    Connections {
        target: root.selecting ? root.controller : null
        ignoreUnknownSignals: true
        function onTrickplayChanged() {
            root.refresh()
        }
    }
    FrameAnimation {
        running: root.selecting && root.pending
        onTriggered: {
            root.pending = false
            root.frame = root.controller.trickplayForSeconds(root.seconds)
        }
    }

    TrickplayPreviewItem {
        id: image
        objectName: root.textureName
        anchors.horizontalCenter: parent.horizontalCenter
        y: root.padding
        width: root.pictureWidth
        height: width / root.aspect
        source: root.frame.available ? root.frame.url : ""
        crop: root.frame.available ? Qt.rect(-root.frame.offsetX, -root.frame.offsetY, root.frame.width, root.frame.height) :
                                     Qt.rect(0, 0, 0, 0)
    }
    AppText {
        id: clock
        visible: root.showTime
        height: visible ? implicitHeight : 0
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: root.padding
        text: ItemTypes.durationText(root.seconds * 10000000) || "0:00"
        font.pixelSize: Metrics.bodySizePx
        font.weight: Font.DemiBold
    }
}
