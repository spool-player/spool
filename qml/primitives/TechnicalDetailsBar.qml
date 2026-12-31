import QtQuick
import "../theme"

Item {
    id: root

    property var info: null
    property int rightInset: Metrics.scaled(12)
    // On one line, whole parts go where they do not fit. A bar that wraps
    // drops none: it takes another line, and a list longer than a line takes
    // as many as it needs.
    property bool wrap: false
    // Its lines end at the right edge, or start at the left one.
    property bool leading: false
    readonly property bool hasContent: infoLine.naturalTotalWidth > 0
    // PT Root UI's digit/cap ink center is 9.85% of an em above its typo line center.
    readonly property real textInkCenterOffset: -Metrics.metaSizePx * 0.0985
    readonly property real availableRowWidth: Math.max(0, width - rightInset)
    readonly property int lineHeight: Metrics.scaled(24)

    clip: true
    implicitWidth: infoLine.naturalTotalWidth + rightInset
    implicitHeight: Math.max(Metrics.scaled(40), infoLine.height + Metrics.scaled(16))

    component InfoSegment: Item {
        property string key
        property string iconName
        property string text
        readonly property bool hasValue: text.length > 0
        readonly property real naturalWidth: hasValue ? Math.ceil(segText.x + segText.implicitWidth) : 0
        readonly property real firstLine: segText.height / Math.max(1, segText.lineCount)

        visible: infoLine.fitted[key] === true
        x: infoLine.at(key).x
        y: infoLine.at(key).y
        width: Math.min(naturalWidth, root.availableRowWidth)
        height: root.lineHeight + segText.height - firstLine

        MaterialIcon {
            id: segIcon
            y: (root.lineHeight - height) / 2 + root.textInkCenterOffset
            name: parent.iconName
            iconSize: Metrics.metaSizePx + 4
            iconColor: Theme.textSecondary
        }

        SecondaryText {
            id: segText
            x: segIcon.width + Metrics.scaled(6)
            y: (root.lineHeight - parent.firstLine) / 2
            width: Math.min(implicitWidth, Math.max(0, root.availableRowWidth - x))
            text: parent.text
            color: Theme.textPrimary
            font.pixelSize: Metrics.metaSizePx
            wrapMode: root.wrap ? Text.Wrap : Text.NoWrap
            maximumLineCount: root.wrap ? 8 : 1
        }
    }

    Item {
        id: infoLine
        readonly property var values: root.info || ({})
        readonly property string resolutionText: String(values.resolution || "")
        readonly property string hdrText: String(values.hdr || "")
        readonly property real gap: Metrics.scaled(16)
        readonly property real lineGap: Metrics.scaled(6)
        readonly property var keys: ["date", "runtime", "resolution", "hdr", "audio", "subs"]
        readonly property var widths: ({
                                           "date": dateSegment.naturalWidth,
                                           "runtime": runtimeSegment.naturalWidth,
                                           "resolution": resolutionText.length > 0 ? Math.ceil(resolutionBadge.width) :
                                                                                     0,
                                           "hdr": hdrText.length > 0 ? Math.ceil(hdrLabel.implicitWidth) : 0,
                                           "audio": audioSegment.naturalWidth,
                                           "subs": subsSegment.naturalWidth
                                       })
        readonly property var heights: ({
                                            "date": dateSegment.height,
                                            "runtime": runtimeSegment.height,
                                            "resolution": root.lineHeight,
                                            "hdr": root.lineHeight,
                                            "audio": audioSegment.height,
                                            "subs": subsSegment.height
                                        })
        readonly property real naturalTotalWidth: {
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
            const mask = {}
            for (let i = 0; i < keys.length; ++i)
                mask[keys[i]] = widths[keys[i]] > 0
            if (root.wrap)
                return mask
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
        // Where each part stands: one after the other, and on the next line
        // from the left where the line is full.
        readonly property var placed: {
            const room = root.availableRowWidth
            const out = {}
            let x = 0
            let y = 0
            let lineHeight = 0
            let widest = 0
            for (let i = 0; i < keys.length; ++i) {
                if (!fitted[keys[i]])
                    continue
                const w = Math.min(widths[keys[i]], room)
                if (root.wrap && x > 0 && x + w > room) {
                    x = 0
                    y += lineHeight + lineGap
                    lineHeight = 0
                }
                out[keys[i]] = Qt.point(x, y)
                widest = Math.max(widest, x + w)
                x += w + gap
                lineHeight = Math.max(lineHeight, heights[keys[i]])
            }
            out.size = Qt.size(Math.ceil(widest), y + lineHeight)
            return out
        }

        function at(key) {
            return placed[key] || Qt.point(0, 0)
        }

        x: root.leading ? 0 : Math.round(root.width - root.rightInset - width)
        anchors.verticalCenter: parent.verticalCenter
        width: placed.size.width
        height: placed.size.height

        InfoSegment {
            id: dateSegment
            objectName: "techSegDate"
            key: "date"
            iconName: "calendar_today"
            text: String(infoLine.values.date || "")
        }

        InfoSegment {
            id: runtimeSegment
            objectName: "techSegRuntime"
            key: "runtime"
            iconName: "schedule"
            text: String(infoLine.values.runtime || "")
        }

        Item {
            objectName: "techSegResolution"
            visible: infoLine.fitted.resolution === true
            x: infoLine.at("resolution").x
            y: infoLine.at("resolution").y
            width: resolutionBadge.width
            height: root.lineHeight

            Rectangle {
                id: resolutionBadge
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
                    text: infoLine.resolutionText
                    color: Theme.textPrimary
                    font.pixelSize: Metrics.metaSizePx - 1
                    font.weight: Font.DemiBold
                    maximumLineCount: 1
                }
            }
        }

        Item {
            objectName: "techSegHdr"
            visible: infoLine.fitted.hdr === true
            x: infoLine.at("hdr").x
            y: infoLine.at("hdr").y
            width: hdrLabel.implicitWidth
            height: root.lineHeight

            SecondaryText {
                id: hdrLabel
                anchors.verticalCenter: parent.verticalCenter
                text: infoLine.hdrText
                color: Theme.textPrimary
                font.pixelSize: Metrics.metaSizePx
                maximumLineCount: 1
            }
        }

        InfoSegment {
            id: audioSegment
            objectName: "techSegAudio"
            key: "audio"
            iconName: "graphic_eq"
            text: String(infoLine.values.audio || "")
        }

        InfoSegment {
            id: subsSegment
            objectName: "techSegSubs"
            key: "subs"
            iconName: "subtitles"
            text: String(infoLine.values.subs || "")
        }
    }
}
