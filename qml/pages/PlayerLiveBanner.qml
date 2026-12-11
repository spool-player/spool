import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

// The channel a live stream is on, what is airing, and any number being
// typed. It shows with the controls and for a few seconds after a zap.
Item {
    id: root

    property bool live: false
    property bool controlsVisible: false
    readonly property var channel: LiveTv.currentChannel
    readonly property string number: LiveTv.pendingNumber
    readonly property real airingProgress: {
        const start = Number(channel.airingStartMs || 0)
        const end = Number(channel.airingEndMs || 0)
        return end > start ? Math.max(0, Math.min(1, (clock.now - start) / (end - start))) : 0
    }

    function show() {
        hideTimer.restart()
    }

    function clockTime(ms) {
        return ms > 0 ? new Date(ms).toLocaleTimeString(Qt.locale(), Locale.ShortFormat) : ""
    }

    visible: live && (controlsVisible || hideTimer.running || number.length > 0)
    implicitWidth: Math.min(Metrics.scaled(520), panel.implicitWidth)
    implicitHeight: panel.implicitHeight
    width: implicitWidth
    height: implicitHeight
    objectName: "playerLiveBanner"

    Connections {
        target: LiveTv
        function onCurrentChannelChanged() {
            root.show()
        }
        function onNumberNotFound(number) {
            root.show()
            missing.text = qsTr("No channel %1").arg(number)
        }
    }

    Timer {
        id: hideTimer
        interval: 4000
        onTriggered: missing.text = ""
    }

    QtObject {
        id: clock
        property real now: Date.now()
    }

    Timer {
        interval: 30000
        running: root.visible
        repeat: true
        triggeredOnStart: true
        onTriggered: clock.now = Date.now()
    }

    Rectangle {
        anchors.fill: parent
        radius: Metrics.scaled(10)
        color: Theme.floatingPanel
        border.color: Theme.border
    }

    ColumnLayout {
        id: panel
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: Metrics.scaled(14)
        y: Metrics.scaled(12)
        spacing: Metrics.scaled(4)
        implicitWidth: Math.max(heading.implicitWidth, airing.implicitWidth) + Metrics.scaled(28)
        implicitHeight: childrenRect.height + Metrics.scaled(24)

        RowLayout {
            id: heading
            spacing: Metrics.scaled(10)

            AppText {
                objectName: "liveChannelNumber"
                text: root.number.length > 0 ? root.number + "–" : String(root.channel.channelNumber || "")
                visible: text.length > 0
                font.pixelSize: Metrics.scaled(22)
                font.weight: Font.DemiBold
                color: root.number.length > 0 ? Theme.accent : Theme.textPrimary
            }
            AppText {
                objectName: "liveChannelName"
                Layout.fillWidth: true
                text: String(root.channel.title || "")
                font.pixelSize: Metrics.scaled(20)
                elide: Text.ElideRight
            }
            MetadataChip {
                text: qsTr("LIVE")
            }
        }

        SecondaryText {
            id: airing
            objectName: "liveAiringTitle"
            Layout.fillWidth: true
            visible: text.length > 0
            text: {
                const title = String(root.channel.airingTitle || "")
                const end = root.clockTime(Number(root.channel.airingEndMs || 0))
                return title.length > 0 && end.length > 0 ? qsTr("%1 · until %2").arg(title).arg(end) : title
            }
            font.pixelSize: Metrics.bodySizePx
            elide: Text.ElideRight
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: Metrics.scaled(3)
            visible: root.airingProgress > 0
            color: Theme.borderStrong
            Rectangle {
                width: parent.width * root.airingProgress
                height: parent.height
                color: Theme.accent
            }
        }

        SecondaryText {
            id: missing
            visible: text.length > 0
            color: Theme.errorText
            font.pixelSize: Metrics.metaSizePx
        }
    }
}
