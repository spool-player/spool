import QtQuick
import Spool
import "../theme"
import "../primitives"

Item {
    id: root
    objectName: "playerTrickplayPreview"

    required property var overlay
    property Item timeline
    readonly property bool thumbnail: ready && previewImage.ready
    readonly property var previewPlayer: overlay.hasPlayer ? overlay.player : null
    readonly property bool localHovering: overlay.timelineHovering && overlay.controlsReason !== "remote"
    readonly property bool active: previewPlayer !== null && overlay.controlsVisible
                                   && previewPlayer.trickplayAvailable && (overlay.scrubbing || overlay.remoteScrubbing
                                                                           || localHovering || overlay.previewing)
    readonly property double previewSeconds: overlay.scrubbing || overlay.remoteScrubbing ? overlay.scrubSeconds :
                                                                                            localHovering
                                                                                            ? overlay.timelineHoverSeconds :
                                                                                              overlay.positionSeconds()
    property var trickplayData: ({})
    property bool selectionPending: active
    readonly property bool ready: trickplayData && trickplayData.available === true
    readonly property real previewScale: typeof Settings !== "undefined" ? Math.max(25, Math.min(200, Number(
                                                                                                     Settings.values["playback/trickplayPreviewScalePercent"])
                                                                                                 || 100)) / 100 : 1
    readonly property real aspect: ready && trickplayData.height > 0 ? trickplayData.width / trickplayData.height : 16
                                                                       / 9
    readonly property real displayWidth: ready ? Math.max(0, Math.min(Metrics.scaled(320) * previewScale, width - dp(104),
                                                                      Math.max(0, overlay.height - dp(252)) * aspect)) :
                                                 0
    readonly property real displayHeight: displayWidth / aspect
    readonly property real previewRatio: overlay.hasPlayer && overlay.player.durationSeconds > 0 ? Math.max(0, Math.min(
                                                                                                                1, previewSeconds
                                                                                                                / overlay.player.durationSeconds)) :
                                                                                                   0

    onActiveChanged: {
        selectionPending = active
        if (!active)
            trickplayData = ({})
    }
    onPreviewSecondsChanged: if (active)
                                 selectionPending = true
    onPreviewPlayerChanged: {
        trickplayData = ({})
        selectionPending = active
    }

    Connections {
        target: root.previewPlayer
        ignoreUnknownSignals: true
        function onTrickplayChanged() {
            if (!root.active)
                root.trickplayData = ({})
            root.selectionPending = root.active
        }
    }

    // Keep the scheduler outside the image-ready container so a pending
    // asynchronous image cannot prevent the first selection from running.
    FrameAnimation {
        running: root.active && root.selectionPending
        onTriggered: {
            root.selectionPending = false
            root.trickplayData = root.previewPlayer.trickplayForSeconds(root.previewSeconds)
        }
    }

    function dp(value) {
        return overlay.dp(value)
    }

    function covers(label) {
        if (thumbnail || !localHovering || !visible)
            return false
        const corner = mapToItem(label, bubble.x + captionPill.x, captionPill.y)
        return corner.x < label.width && corner.x + captionPill.width > 0 && corner.y < label.height && corner.y
                + captionPill.height > 0
    }

    function sourceCrop() {
        return ready ? Qt.rect(-trickplayData.offsetX, -trickplayData.offsetY, trickplayData.width,
                               trickplayData.height) : Qt.rect(0, 0, 0, 0)
    }

    anchors.left: parent.left
    anchors.right: parent.right
    anchors.bottom: parent.bottom
    anchors.bottomMargin: visible && !thumbnail && timeline ? parent.height - timeline.mapToItem(parent, 0,
                                                                                                 timeline.trackTop).y
                                                              + dp(6) : dp(200)
    height: thumbnail ? displayHeight : captionPill.height
    visible: active || (localHovering && overlay.controlsVisible && overlay.hasPlayer)
    z: 22

    Item {
        id: bubble
        visible: root.thumbnail || root.localHovering
        readonly property real imageWidth: root.thumbnail ? root.displayWidth : captionText.implicitWidth + root.dp(36)
        readonly property real imageHeight: root.height
        readonly property real center: root.timeline ? root.timeline.mapToItem(root, root.previewRatio
                                                                               * root.timeline.width, 0).x :
                                                       root.previewRatio * root.width
        x: Math.max(0, Math.min(parent.width - imageWidth, center - imageWidth / 2))
        width: imageWidth
        height: imageHeight

        Rectangle {
            id: frame
            objectName: "trickplayFrame"
            width: parent.imageWidth
            height: parent.imageHeight
            color: "transparent"
            border.color: Theme.borderStrong
            border.width: root.thumbnail ? 1 : 0
            radius: Theme.radiusLarge
            clip: true

            TrickplayPreviewItem {
                id: previewImage
                objectName: "playerTrickplayTexture"
                anchors.fill: parent
                source: root.ready ? root.trickplayData.url : ""
                crop: root.sourceCrop()
            }

            Rectangle {
                id: captionPill
                objectName: "trickplayCaptionPill"
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottom: parent.bottom
                anchors.bottomMargin: root.thumbnail ? root.dp(8) : 0
                width: Math.min(parent.width - root.dp(16), captionText.implicitWidth + root.dp(20))
                height: Math.ceil(captionText.implicitHeight) + root.dp(8)
                radius: height / 2
                color: Theme.overlayPill
                border.width: 1
                border.color: Theme.overlayPillBorder
                antialiasing: true

                AppText {
                    id: captionText
                    objectName: "trickplayPositionLabel"
                    anchors.centerIn: parent
                    width: Math.min(implicitWidth, parent.width - root.dp(16))
                    text: root.overlay.formatClock(root.previewSeconds)
                    horizontalAlignment: Text.AlignHCenter
                    maximumLineCount: 1
                    elide: Text.ElideRight
                    color: Theme.textPrimary
                    font.pixelSize: root.dp(20)
                    font.weight: Font.Medium
                }
            }
        }
    }
}
