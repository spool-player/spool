import QtQuick
import "../primitives"
import "../theme"

Rectangle {
    id: card

    required property var textStyle
    property bool hdrPlayback: false
    readonly property string sample: qsTr("The night is quiet.")
    readonly property color sampleColor: hdrPlayback ? textStyle.hdrTextColor : textStyle.textColor
    readonly property real sampleScale: Math.max(scene.height / 720, Metrics.scaled(15) / textStyle.fontSize)
                                        * textStyle.scalePercent / 100

    objectName: "subtitleAppearancePreview"
    radius: Theme.radiusLarge
    color: Theme.inputFill
    border.color: Theme.border
    Accessible.role: Accessible.Grouping
    Accessible.name: caption.text

    SecondaryText {
        id: caption

        anchors.top: parent.top
        anchors.left: parent.left
        anchors.margins: Metrics.scaled(12)
        text: qsTr("Subtitle preview")
        color: Theme.textSecondary
        font.pixelSize: Metrics.metaSizePx
        font.weight: Font.DemiBold
        Accessible.ignored: true
    }

    Canvas {
        id: scene

        anchors.fill: parent
        anchors.margins: Metrics.scaled(5)
        anchors.topMargin: caption.y + caption.height + Metrics.scaled(8)
        Accessible.role: Accessible.StaticText
        Accessible.name: card.sample

        onAvailableChanged: if (available)
                                requestPaint()
        onWidthChanged: requestPaint()
        onHeightChanged: requestPaint()
        onPaint: {
            if (!available || width <= 0 || height <= 0)
                return
            const painter = getContext("2d")
            painter.reset()
            painter.clearRect(0, 0, width, height)
            painter.save()
            painter.beginPath()
            painter.roundedRect(0, 0, width, height, Theme.radiusMedium, Theme.radiusMedium)
            painter.clip()

            const sky = painter.createLinearGradient(0, 0, width, height)
            sky.addColorStop(0, "#11182a")
            sky.addColorStop(0.52, "#3d536f")
            sky.addColorStop(1, "#182238")
            painter.fillStyle = sky
            painter.fillRect(0, 0, width, height)

            // A dusk horizon gives the same line both light and dark areas to cross.
            painter.fillStyle = "#19243a"
            painter.beginPath()
            painter.moveTo(0, height * 0.52)
            painter.lineTo(width * 0.24, height * 0.71)
            painter.lineTo(width * 0.56, height * 0.55)
            painter.lineTo(width * 0.76, height * 0.72)
            painter.lineTo(width, height * 0.57)
            painter.lineTo(width, height)
            painter.lineTo(0, height)
            painter.closePath()
            painter.fill()

            const style = card.textStyle
            let scale = card.sampleScale
            const fontStyle = (style.italic ? "italic " : "") + (style.bold ? "bold " : "")
            const family = JSON.stringify(style.fontFamily)
            painter.font = fontStyle + Math.max(1, Math.round(style.fontSize * scale)) + "px " + family
            const lineWidth = painter.measureText(card.sample).width
            const usableWidth = Math.max(1, width - Metrics.scaled(24))
            if (lineWidth > usableWidth) {
                scale *= usableWidth / lineWidth
                painter.font = fontStyle + Math.max(1, Math.floor(style.fontSize * scale)) + "px " + family
            }
            const fontSize = style.fontSize * scale
            const halfHeight = fontSize * 0.65
            const padding = style.backgroundBox ? style.shadowOffset * scale : 0
            const safeInset = Math.min(height / 2, halfHeight + padding + Metrics.scaled(3))
            const bottom = height * style.verticalPosition / 100 - style.textMargin * height / 720
            const y = Math.max(safeInset, Math.min(height - safeInset, bottom - halfHeight))
            const x = width / 2
            painter.textAlign = "center"
            painter.textBaseline = "middle"
            painter.lineJoin = "round"

            if (style.backgroundBox) {
                const halfWidth = painter.measureText(card.sample).width / 2 + padding
                painter.fillStyle = style.backColor
                painter.fillRect(x - halfWidth, y - halfHeight - padding, halfWidth * 2, (halfHeight + padding) * 2)
            } else if (style.shadowOffset !== 0) {
                const offset = style.shadowOffset * scale
                painter.fillStyle = style.backColor
                painter.fillText(card.sample, x + offset, y + offset)
            }
            if (style.outlineSize > 0) {
                painter.strokeStyle = style.outlineColor
                painter.lineWidth = style.outlineSize * scale * 2
                painter.strokeText(card.sample, x, y)
            }
            painter.fillStyle = card.sampleColor
            painter.fillText(card.sample, x, y)
            painter.restore()
        }
    }

    onTextStyleChanged: scene.requestPaint()
    onSampleColorChanged: scene.requestPaint()
    onSampleScaleChanged: scene.requestPaint()
}
