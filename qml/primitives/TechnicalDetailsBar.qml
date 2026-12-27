import QtQuick
import "../theme"

Item {
    id: root

    property var info: null
    property int rightInset: Metrics.scaled(12)
    readonly property bool hasContent: infoLineRow.naturalTotalWidth > 0
    // PT Root UI's digit/cap ink center is 9.85% of an em above its typo line center.
    readonly property real textInkCenterOffset: -Metrics.metaSizePx * 0.0985
    readonly property real availableRowWidth: Math.max(0, width - rightInset)

    clip: true
    implicitWidth: infoLineRow.naturalTotalWidth + rightInset
    implicitHeight: Metrics.scaled(40)

    component InfoSegment: Row {
        property string iconName
        property string text
        readonly property bool hasValue: text.length > 0
        readonly property real naturalWidth: hasValue ? Math.ceil(segIcon.width + spacing + segText.implicitWidth) : 0
        spacing: Metrics.scaled(6)

        MaterialIcon {
            id: segIcon
            anchors.verticalCenter: parent.verticalCenter
            anchors.verticalCenterOffset: root.textInkCenterOffset
            name: parent.iconName
            iconSize: Metrics.metaSizePx + 4
            iconColor: Theme.textSecondary
        }

        SecondaryText {
            id: segText
            anchors.verticalCenter: parent.verticalCenter
            text: parent.text
            color: Theme.textPrimary
            font.pixelSize: Metrics.metaSizePx
            maximumLineCount: 1
        }
    }

    Row {
        id: infoLineRow
        readonly property var values: root.info || ({})
        readonly property string resolutionText: String(values.resolution || "")
        readonly property string hdrText: String(values.hdr || "")
        readonly property real gap: Metrics.scaled(16)
        readonly property var widths: ({
                                           "date": dateSegment.naturalWidth,
                                           "runtime": runtimeSegment.naturalWidth,
                                           "resolution": resolutionText.length > 0 ? Math.ceil(resolutionBadge.width) :
                                                                                     0,
                                           "hdr": hdrText.length > 0 ? Math.ceil(hdrLabel.implicitWidth) : 0,
                                           "audio": audioSegment.naturalWidth,
                                           "subs": subsSegment.naturalWidth
                                       })
        readonly property real naturalTotalWidth: {
            const keys = ["date", "runtime", "resolution", "hdr", "audio", "subs"]
            let sum = 0
            let count = 0
            for (let i = 0; i < keys.length; ++i) {
                const w = widths[keys[i]]
                if (w > 0) {
                    sum += w;
                    ++count
                }
            }
            return count > 0 ? sum + gap * (count - 1) : 0
        }
        // Drop whole segments rather than clipping one when narrow:
        // date -> runtime -> subtitle list -> audio list -> HDR -> resolution.
        readonly property var fitted: {
            const keys = ["date", "runtime", "resolution", "hdr", "audio", "subs"]
            const mask = {}
            for (let i = 0; i < keys.length; ++i)
                mask[keys[i]] = widths[keys[i]] > 0
            const maxW = root.availableRowWidth
            function currentWidth() {
                let sum = 0
                let count = 0
                for (let i = 0; i < keys.length; ++i) {
                    if (mask[keys[i]]) {
                        sum += widths[keys[i]];
                        ++count
                    }
                }
                return count > 0 ? sum + gap * (count - 1) : 0
            }
            const dropOrder = ["date", "runtime", "subs", "audio", "hdr", "resolution"]
            for (let d = 0; d < dropOrder.length && currentWidth() > maxW; ++d) {
                if (mask[dropOrder[d]])
                    mask[dropOrder[d]] = false
            }
            return mask
        }

        anchors.right: parent.right
        anchors.rightMargin: root.rightInset
        anchors.verticalCenter: parent.verticalCenter
        spacing: gap

        InfoSegment {
            id: dateSegment
            objectName: "techSegDate"
            visible: infoLineRow.fitted.date
            iconName: "calendar_today"
            text: String(infoLineRow.values.date || "")
        }

        InfoSegment {
            id: runtimeSegment
            objectName: "techSegRuntime"
            visible: infoLineRow.fitted.runtime
            iconName: "schedule"
            text: String(infoLineRow.values.runtime || "")
        }

        Rectangle {
            id: resolutionBadge
            objectName: "techSegResolution"
            visible: infoLineRow.fitted.resolution
            anchors.verticalCenter: parent.verticalCenter
            anchors.verticalCenterOffset: -Metrics.scaled(1) + root.textInkCenterOffset
            width: resolutionLabel.implicitWidth + Metrics.scaled(12)
            // Even padding keeps NativeRendering from snapping a half-pixel baseline upward.
            height: resolutionLabel.implicitHeight + 2 * Metrics.scaled(3)
            radius: Theme.radiusTiny
            color: "transparent"
            border.width: Theme.hoverBorderWidth
            border.color: Theme.textSecondary

            SecondaryText {
                id: resolutionLabel
                anchors.centerIn: parent
                anchors.verticalCenterOffset: Metrics.scaled(2) - 0.5
                text: infoLineRow.resolutionText
                color: Theme.textPrimary
                font.pixelSize: Metrics.metaSizePx - 1
                font.weight: Font.DemiBold
                maximumLineCount: 1
            }
        }

        SecondaryText {
            id: hdrLabel
            objectName: "techSegHdr"
            text: infoLineRow.hdrText
            visible: infoLineRow.fitted.hdr
            anchors.verticalCenter: parent.verticalCenter
            color: Theme.textPrimary
            font.pixelSize: Metrics.metaSizePx
            maximumLineCount: 1
        }

        InfoSegment {
            id: audioSegment
            objectName: "techSegAudio"
            visible: infoLineRow.fitted.audio
            iconName: "graphic_eq"
            text: String(infoLineRow.values.audio || "")
        }

        InfoSegment {
            id: subsSegment
            objectName: "techSegSubs"
            visible: infoLineRow.fitted.subs
            iconName: "subtitles"
            text: String(infoLineRow.values.subs || "")
        }
    }
}
