import QtQuick
import Spool
import QtQuick.Layouts
import "../theme"
import "../primitives"

// The channel a live stream is on, what is airing, and any number being
// typed. It shows with the controls and for a few seconds after a zap.
Item {
    id: root

    property bool live: false
    property bool controlsVisible: false
    property real maximumWidth: Metrics.scaled(520)
    // Follows every channel press, before the channel has tuned.
    readonly property var channel: LiveTv.targetChannel
    readonly property string number: LiveTv.pendingNumber
    readonly property real startMs: Number(channel.airingStartMs || 0)
    readonly property real endMs: Number(channel.airingEndMs || 0)
    readonly property bool expired: endMs > 0 && clock.now >= endMs
    readonly property bool hasProgramme: live && startMs > 0 && endMs > startMs && !expired
    readonly property string programmeTitle: expired ? "" : String(channel.airingTitle || "").trim()
    readonly property string untilText: hasProgramme ? qsTr("until %1").arg(clockTime(endMs)) : ""
    readonly property real airingProgress: hasProgramme ? Math.max(0, (clock.now - startMs) / (endMs - startMs)) : 0

    function show() {
        hideTimer.restart()
    }

    function clockTime(ms) {
        return ms > 0 ? new Date(ms).toLocaleTimeString(Qt.locale(), I18n.shortTimeFormat) : ""
    }

    visible: live && (controlsVisible || hideTimer.running || number.length > 0 || LiveTv.waitingForChannels)
    // The layout sizes itself from its rows; the margins live here, so its
    // implicit size never depends on its own geometry.
    implicitWidth: Math.min(maximumWidth, panel.implicitWidth + Metrics.scaled(28))
    implicitHeight: panel.implicitHeight + Metrics.scaled(24)
    width: implicitWidth
    height: implicitHeight
    objectName: "playerLiveBanner"

    Connections {
        target: LiveTv
        function onTargetChannelChanged() {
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

    onVisibleChanged: clock.now = Date.now()
    onEndMsChanged: clock.now = Date.now()
    Timer {
        // Wake at the programme boundary even if it falls between clock ticks.
        interval: Math.max(1, Math.min(30000, root.endMs - clock.now))
        running: root.visible && root.hasProgramme
        repeat: true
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
        x: Metrics.scaled(14)
        y: Metrics.scaled(12)
        width: root.width - Metrics.scaled(28)
        spacing: Metrics.scaled(4)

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
                visible: text.length > 0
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
            text: root.programmeTitle && root.untilText ? root.programmeTitle + " · " + root.untilText :
                                                          root.programmeTitle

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
            objectName: "liveWaiting"
            visible: LiveTv.waitingForChannels
            text: qsTr("Loading channels…")
            font.pixelSize: Metrics.metaSizePx
        }

        SecondaryText {
            id: missing
            visible: text.length > 0
            color: Theme.errorText
            font.pixelSize: Metrics.metaSizePx
        }
    }
}
