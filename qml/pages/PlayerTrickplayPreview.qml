import QtQuick
import Spool
import "../theme"
import "../primitives"
import "ChapterNavigation.js" as ChapterNavigation

Item {
    id: root
    objectName: "playerTrickplayPreview"

    required property var overlay
    readonly property var previewPlayer: overlay.hasPlayer ? overlay.player : null
    readonly property bool localHovering: overlay.timelineHovering && overlay.controlsReason !== "remote"
    readonly property bool active: previewPlayer !== null && overlay.controlsVisible
                                   && previewPlayer.trickplayAvailable && (overlay.scrubbing || overlay.remoteScrubbing
                                                                           || localHovering || overlay.previewing)
    readonly property double previewSeconds: overlay.scrubbing || overlay.remoteScrubbing ? overlay.scrubSeconds :
                                                                                            localHovering
                                                                                            ? overlay.timelineHoverSeconds :
                                                                                              overlay.positionSeconds()
    readonly property string chapterTitle: ChapterNavigation.titleAt(previewPlayer ? previewPlayer.chapters : [],
                                                                     previewSeconds)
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

    function sourceCrop() {
        return ready ? Qt.rect(-trickplayData.offsetX, -trickplayData.offsetY, trickplayData.width,
                               trickplayData.height) : Qt.rect(0, 0, 0, 0)
    }

    anchors.left: parent.left
    anchors.right: parent.right
    anchors.bottom: parent.bottom
    anchors.bottomMargin: dp(200)
    height: displayHeight
    visible: active
    z: 22

    Item {
        visible: root.ready && previewImage.ready
        readonly property real imageWidth: root.displayWidth
        readonly property real imageHeight: root.displayHeight
        x: Math.max(root.dp(52), Math.min(parent.width - imageWidth - root.dp(52), root.previewRatio * parent.width
                                          - imageWidth / 2))
        width: imageWidth
        height: imageHeight

        Rectangle {
            id: frame
            objectName: "trickplayFrame"
            width: parent.imageWidth
            height: parent.imageHeight
            color: "transparent"
            border.color: Theme.borderStrong
            border.width: 1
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
                anchors.bottomMargin: root.dp(8)
                width: Math.min(parent.width - root.dp(16), captionText.implicitWidth + root.dp(20))
                height: Math.ceil(captionText.implicitHeight) + root.dp(8)
                radius: height / 2
                color: "#C8101010"
                border.width: 1
                border.color: "#33FFFFFF"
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
