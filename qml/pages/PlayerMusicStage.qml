pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import Spool
import "../theme"
import "../primitives"

// Audio has no picture of its own, so the screen it would have filled carries
// the record instead: the cover large and left of centre, with what is playing
// set beside it. On narrow viewports where the cover and a 220 dp text column
// do not fit side by side, they stack vertically above the controls.
Item {
    id: root

    required property var overlay

    readonly property var item: overlay.currentQueueItem || ({})
    readonly property string trackTitle: {
        const queued = String(root.item.title || "").trim()
        if (queued.length > 0)
            return queued
        return overlay.hasPlayer ? overlay.player.title : ""
    }
    readonly property string artistText: String(root.item.albumArtist || "").trim()
    readonly property string albumText: String(root.item.album || "").trim()
    readonly property string yearText: Number(root.item.year || 0) > 0 ? String(root.item.year) : ""
    readonly property string queuePositionText: {
        const queue = overlay.playQueue
        if (!queue || queue.count <= 1)
            return ""
        return "Track " + (queue.currentIndex + 1) + " of " + queue.count
    }
    readonly property real viewportScale: Math.max(1, Math.min(1.8, Math.min(root.width / root.dp(1600), root.height
                                                                             / root.dp(900))))
    readonly property bool compactLane: Metrics.lane(root.width) === "compact"
    readonly property real sideMargin: compactLane ? Metrics.pageMarginPx : root.dp(52)
    readonly property real bottomBand: Math.max(root.dp(280), overlay && overlay.hudReservedHeight
                                                ? overlay.hudReservedHeight : 0)
    // The chrome owns the lower band of the screen; centre the record in what
    // is left rather than in the window, so it never sits behind the controls.
    readonly property real stageHeight: Math.max(root.dp(140), root.height - bottomBand)
    readonly property real sideBySideCoverSize: Math.max(root.dp(180), Math.min(Math.max(root.dp(240), root.height
                                                                                         - root.dp(280)) * 0.9, root.dp(
                                                                                    560) * viewportScale))
    readonly property bool stacked: root.width - 2 * sideMargin < sideBySideCoverSize + root.dp(40) + root.dp(220)
    readonly property real coverSize: stacked ? stackedCoverSize : Math.min(sideBySideCoverSize, Math.max(root.dp(120),
                                                                                                          stageHeight
                                                                                                          * 0.92))
    readonly property real textWidth: Math.min(root.dp(680) * viewportScale, Math.max(root.dp(220), root.width - coverSize
                                                                                      - root.dp(200)))
    readonly property real stackedMaxWidth: Math.max(1, root.width - 2 * sideMargin)
    readonly property real stackedTopClearance: sideMargin + Math.max(Metrics.touchTargetPx, root.dp(64)) + root.dp(8)
    readonly property real stackedCoverSize: {
        const availableHeight = Math.max(1, stageHeight - stackedTopClearance - stackedTextColumn.implicitHeight
                                         - root.dp(24))
        return Math.max(1, Math.min(stackedMaxWidth, stageHeight * 0.5, availableHeight))
    }

    function dp(value) {
        return overlay ? overlay.dp(value) : Math.round(value)
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    // The cover again, filling the screen behind everything, dimmed far enough
    // to read as a tint rather than as a second copy of the artwork.
    Image {
        anchors.fill: parent
        source: root.coverImageUrl.length > 0 ? coverMeasure.artworkSource(root.coverImageUrl) : ""
        visible: status === Image.Ready
        fillMode: Image.PreserveAspectCrop
        asynchronous: true
        cache: false
        opacity: 0.18
        sourceSize.width: Math.max(1, Math.round(width / 3))
    }

    readonly property string coverImageUrl: Art.url(root.item, "poster")

    ImageCard {
        id: coverMeasure
        visible: false
        width: 0
        height: 0
        imageUrl: root.coverImageUrl
    }

    Rectangle {
        anchors.fill: parent
        gradient: Gradient {
            GradientStop {
                position: 0
                color: Qt.rgba(0, 0, 0, 0.45)
            }
            GradientStop {
                position: 1
                color: Qt.rgba(0, 0, 0, 0.85)
            }
        }
    }

    // Cover and title read as one block, so centre the pair rather than
    // pinning the cover to an edge.
    RowLayout {
        visible: !root.stacked
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.top: parent.top
        // Weighted low rather than centred, so the controls sit close under the
        // record instead of across a gap from it.
        anchors.topMargin: Math.max(root.dp(12), Math.round((root.stageHeight - root.coverSize) * 0.62))
        width: Math.min(root.width - 2 * root.sideMargin, root.coverSize + spacing + root.textWidth)
        height: root.coverSize
        spacing: root.dp(40)

        ImageCard {
            objectName: !root.stacked ? "musicStageCover" : ""
            Layout.preferredWidth: root.coverSize
            Layout.preferredHeight: root.coverSize
            imageUrl: root.coverImageUrl
            fallbackIcon: "music_note"
            fallbackTint: Theme.libraryTint(root.albumText.length > 0 ? root.albumText : root.trackTitle)
        }

        ColumnLayout {
            objectName: !root.stacked ? "musicStageText" : ""
            Layout.fillWidth: true
            Layout.preferredWidth: root.textWidth
            Layout.alignment: Qt.AlignVCenter
            spacing: root.dp(10)

            AppText {
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? implicitHeight : 0
                visible: root.queuePositionText.length > 0
                text: root.queuePositionText
                color: Theme.accent
                font.pixelSize: Math.round(root.dp(23) * root.viewportScale)
                font.weight: Font.DemiBold
                maximumLineCount: 1
                elide: Text.ElideRight
            }

            AppText {
                Layout.fillWidth: true
                Layout.topMargin: root.dp(8)
                text: root.trackTitle
                color: Theme.textPrimary
                font.pixelSize: Math.round(root.dp(62) * root.viewportScale)
                font.weight: Font.Bold
                maximumLineCount: 2
                wrapMode: Text.Wrap
                elide: Text.ElideRight
            }

            AppText {
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? implicitHeight : 0
                visible: root.artistText.length > 0
                text: root.artistText
                color: Theme.textSecondary
                font.pixelSize: Math.round(root.dp(34) * root.viewportScale)
                font.weight: Font.DemiBold
                maximumLineCount: 1
                elide: Text.ElideRight
            }

            AppText {
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? implicitHeight : 0
                visible: root.albumText.length > 0
                text: root.yearText.length > 0 ? root.albumText + "  ·  " + root.yearText : root.albumText
                color: Theme.textMuted
                font.pixelSize: Math.round(root.dp(26) * root.viewportScale)
                font.weight: Font.Medium
                maximumLineCount: 1
                elide: Text.ElideRight
            }
        }
    }

    ColumnLayout {
        id: stackedLayout
        visible: root.stacked
        anchors.horizontalCenter: parent.horizontalCenter
        y: Math.max(root.stackedTopClearance, Math.round(root.stackedTopClearance + (root.stageHeight
                                                                                     - root.stackedTopClearance
                                                                                     - implicitHeight) * 0.45))
        width: root.stackedMaxWidth
        spacing: root.dp(20)

        ImageCard {
            objectName: root.stacked ? "musicStageCover" : ""
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: root.stackedCoverSize
            Layout.preferredHeight: root.stackedCoverSize
            imageUrl: root.coverImageUrl
            fallbackIcon: "music_note"
            fallbackTint: Theme.libraryTint(root.albumText.length > 0 ? root.albumText : root.trackTitle)
        }

        ColumnLayout {
            id: stackedTextColumn
            objectName: root.stacked ? "musicStageText" : ""
            Layout.fillWidth: true
            spacing: root.dp(8)

            AppText {
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? implicitHeight : 0
                visible: root.queuePositionText.length > 0
                text: root.queuePositionText
                color: Theme.accent
                font.pixelSize: Math.round(root.dp(23) * root.viewportScale)
                font.weight: Font.DemiBold
                horizontalAlignment: Text.AlignHCenter
                maximumLineCount: 1
                elide: Text.ElideRight
            }

            AppText {
                Layout.fillWidth: true
                text: root.trackTitle
                color: Theme.textPrimary
                font.pixelSize: Math.round(root.dp(62) * root.viewportScale)
                font.weight: Font.Bold
                horizontalAlignment: Text.AlignHCenter
                maximumLineCount: 2
                wrapMode: Text.Wrap
                elide: Text.ElideRight
            }

            AppText {
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? implicitHeight : 0
                visible: root.artistText.length > 0
                text: root.artistText
                color: Theme.textSecondary
                font.pixelSize: Math.round(root.dp(34) * root.viewportScale)
                font.weight: Font.DemiBold
                horizontalAlignment: Text.AlignHCenter
                maximumLineCount: 1
                elide: Text.ElideRight
            }

            AppText {
                Layout.fillWidth: true
                Layout.preferredHeight: visible ? implicitHeight : 0
                visible: root.albumText.length > 0
                text: root.yearText.length > 0 ? root.albumText + "  ·  " + root.yearText : root.albumText
                color: Theme.textMuted
                font.pixelSize: Math.round(root.dp(26) * root.viewportScale)
                font.weight: Font.Medium
                horizontalAlignment: Text.AlignHCenter
                maximumLineCount: 1
                elide: Text.ElideRight
            }
        }
    }
}
