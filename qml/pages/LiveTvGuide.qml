pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

// The programme grid: channels down, time across, from the current half
// hour forward. Focus is a row and a moment in time, so moving up or down
// lands on whatever airs then on the next channel, the way a guide does.
FocusScope {
    id: root

    property var channels
    property var guideModel
    signal escapeUp

    readonly property real halfHourMs: 30 * 60 * 1000
    readonly property real spanMs: gridArea.width < Metrics.scaled(700) ? 3 * halfHourMs : 6 * halfHourMs
    readonly property real minimumStartMs: alignToHalfHour(nowMs)
    // As far as the server holds guide data, else two weeks.
    readonly property real maximumStartMs: {
        const fallback = minimumStartMs + 14 * 24 * 3600 * 1000
        const end = LiveTv.guideEndMs > 0 ? alignToHalfHour(LiveTv.guideEndMs - spanMs) : fallback
        return Math.max(minimumStartMs, Math.min(fallback, end))
    }
    property real nowMs: Date.now()
    property real windowStartMs: minimumStartMs
    readonly property real windowEndMs: windowStartMs + spanMs
    readonly property real pxPerMs: gridArea.width > 0 ? gridArea.width / spanMs : 0
    property int focusRow: 0
    property real focusTimeMs: nowMs
    // Re-read whenever a block lands or the lineup changes.
    readonly property var focusedProgramme: guideModel && guideRevision + rows.count >= 0 ? guideModel.programmeAt(focusRow,
                                                                                                                   Math.max(focusTimeMs,
                                                                                                                            windowStartMs)) :
                                                                                            ({})
    property int guideRevision: 0
    readonly property int channelColumnWidth: Metrics.laneAtLeast(root.width, "regular") ? Math.min(Math.round(
                                                                                                        root.width
                                                                                                        * 0.34), Math.max(
                                                                                                        Metrics.scaled(
                                                                                                            280), Math.ceil(
                                                                                                            channelNameSample.advanceWidth)
                                                                                                        + Metrics.scaled(
                                                                                                            124))) : Math.min(
                                                                                               Math.round(root.width
                                                                                                          * 0.45), Metrics.scaled(
                                                                                                   200))
    readonly property int rowHeight: Metrics.scaled(64)

    TextMetrics {
        id: channelNameSample
        font.family: Typography.sans
        font.pixelSize: Metrics.metaSizePx
        text: "Widescreen Cinema HD"
    }

    function clockTime(ms) {
        return new Date(ms).toLocaleTimeString(Qt.locale(), Locale.ShortFormat)
    }

    // What the guide marks a programme with, most telling first.
    function badges(programme) {
        const flags = programme && programme.flags ? Array.from(programme.flags) : []
        const labels = [["live", qsTr("Live")], ["premiere", qsTr("Premiere")], ["new", qsTr("New")], ["repeat", qsTr(
                                                                                                           "Repeat")],
                        ["hd", qsTr("HD")]]
        return labels.filter(label => flags.indexOf(label[0]) >= 0).map(label => label[1]).join(" · ")
    }

    function airing(programme) {
        return Boolean(programme && programme.id) && programme.startMs <= nowMs && nowMs < programme.endMs
    }

    function focusGrid() {
        InputKeys.focus(rows)
    }

    function moveWindowTo(startMs) {
        windowStartMs = Math.max(minimumStartMs, Math.min(maximumStartMs, alignToHalfHour(startMs)))
    }

    function showFocusedTime() {
        const time = Math.max(focusTimeMs, minimumStartMs)
        if (time < windowStartMs)
            moveWindowTo(time)
        else if (time >= windowStartMs + spanMs - halfHourMs)
            moveWindowTo(time - spanMs + 2 * halfHourMs)
    }

    function step(direction) {
        const from = focusedProgramme && focusedProgramme.id ? (direction > 0 ? focusedProgramme.startMs : Math.max(
                                                                                    focusedProgramme.startMs,
                                                                                    windowStartMs)) : focusTimeMs
        const next = guideModel.adjacentProgramme(focusRow, from, direction)
        if (next && next.id)
            focusTimeMs = direction > 0 ? next.startMs : Math.max(next.startMs, minimumStartMs)
        else
            focusTimeMs = Math.max(minimumStartMs, from + direction * halfHourMs)
        if (direction < 0 && focusTimeMs <= windowStartMs && windowStartMs > minimumStartMs)
            moveWindowTo(windowStartMs - halfHourMs)
        showFocusedTime()
    }

    function moveRow(delta) {
        const row = Math.max(0, Math.min(rows.count - 1, focusRow + delta))
        if (delta < 0 && focusRow === 0) {
            escapeUp()
            return
        }
        focusRow = row
        rows.positionViewAtIndex(row, ListView.Contain)
    }

    function activate() {
        if (!rows.activeFocus)
            return
        // Anything on now, or a gap in the guide now, tunes the channel.
        if (airing(focusedProgramme) || (!focusedProgramme.id && focusTimeMs <= nowMs + halfHourMs))
            LiveTv.playChannel(focusRow)
    }

    function routeKey(key, phase, repeat) {
        const paging = key === Qt.Key_PageUp || key === Qt.Key_PageDown
        if (!InputKeys.isDirection(key) && !paging)
            return false
        if (phase !== "press")
            return true
        if (!rows.activeFocus) {
            focusGrid()
            return true
        }
        const page = Math.max(1, Math.floor(rows.height / rowHeight) - 1)
        if (key === Qt.Key_Up)
            moveRow(-1)
        else if (key === Qt.Key_Down)
            moveRow(1)
        else if (key === Qt.Key_PageUp)
            focusRow === 0 ? escapeUp() : moveRow(-Math.min(page, focusRow))
        else if (key === Qt.Key_PageDown)
            moveRow(page)
        else
            step(key === Qt.Key_Right ? 1 : -1)
        return true
    }

    function requestVisible() {
        if (!guideModel || rows.count === 0)
            return
        guideModel.showViewport(rows.contentY - rows.originY, rows.height, rowHeight, rows.spacing, windowStartMs,
                                windowEndMs)
    }

    // The half hour at or before `timeMs` on the local clock, which in
    // zones such as UTC+5:45 is not a UTC half hour.
    function alignToHalfHour(timeMs) {
        const offsetMs = -new Date(timeMs).getTimezoneOffset() * 60 * 1000
        return Math.floor((timeMs + offsetMs) / halfHourMs) * halfHourMs - offsetMs
    }

    onWindowStartMsChanged: Qt.callLater(requestVisible)
    onSpanMsChanged: Qt.callLater(requestVisible)
    onVisibleChanged: if (visible)
                          Qt.callLater(requestVisible)

    Connections {
        target: root.guideModel
        function onDataChanged() {
            root.guideRevision++
        }
        function onModelReset() {
            root.focusRow = 0
            root.guideRevision++
            Qt.callLater(root.requestVisible)
        }
    }

    Timer {
        interval: 30000
        running: root.visible
        repeat: true
        onTriggered: {
            root.nowMs = Date.now()
            if (root.windowStartMs < root.minimumStartMs)
                root.windowStartMs = root.minimumStartMs
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: Metrics.scaled(8)

        // What is focused, in words, for the screen and for a screen reader.
        ColumnLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: Metrics.scaled(56)
            spacing: Metrics.scaled(2)

            AppText {
                objectName: "liveTvFocusedTitle"
                Layout.fillWidth: true
                text: root.focusedProgramme.id ? String(root.focusedProgramme.title || "") : qsTr("No guide data")
                font.pixelSize: Metrics.scaled(20)
                elide: Text.ElideRight
            }
            SecondaryText {
                Layout.fillWidth: true
                font.pixelSize: Metrics.metaSizePx
                elide: Text.ElideRight
                text: {
                    const programme = root.focusedProgramme
                    if (!programme.id)
                        return ""
                    const times = qsTr("%1 – %2").arg(root.clockTime(programme.startMs)).arg(root.clockTime(
                                                                                                 programme.endMs))
                    const when = root.airing(programme) ? qsTr("On now · %1").arg(times) : programme.startMs
                                                          > root.nowMs ? qsTr("Starts %1").arg(times) : times
                    const marks = root.badges(programme)
                    const line = marks.length > 0 ? when + " · " + marks : when
                    return programme.episodeTitle ? line + " · " + programme.episodeTitle : line
                }
            }
        }

        // Time ruler.
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: Metrics.scaled(28)

            Item {
                x: root.channelColumnWidth
                width: parent.width - root.channelColumnWidth
                height: parent.height
                clip: true

                Repeater {
                    model: Math.ceil(root.spanMs / root.halfHourMs)
                    delegate: SecondaryText {
                        required property int index
                        x: index * root.halfHourMs * root.pxPerMs + Metrics.scaled(6)
                        anchors.verticalCenter: parent ? parent.verticalCenter : undefined
                        font.pixelSize: Metrics.metaSizePx
                        text: root.clockTime(root.windowStartMs + index * root.halfHourMs)
                    }
                }
            }
        }

        Item {
            id: gridFrame
            Layout.fillWidth: true
            Layout.fillHeight: true

            Item {
                id: gridArea
                x: root.channelColumnWidth
                width: parent.width - root.channelColumnWidth
                height: parent.height
            }

            ListView {
                id: rows
                objectName: "liveTvGuideRows"
                anchors.fill: parent
                clip: true
                model: root.guideModel
                currentIndex: root.focusRow
                activeFocusOnTab: count > 0
                boundsBehavior: Flickable.StopAtBounds
                spacing: Metrics.scaled(4)
                highlightFollowsCurrentItem: false
                reuseItems: true
                cacheBuffer: root.rowHeight * 4
                Accessible.role: Accessible.Table
                Accessible.name: qsTr("Programme guide")
                onContentYChanged: Qt.callLater(root.requestVisible)
                onCountChanged: Qt.callLater(root.requestVisible)
                onHeightChanged: Qt.callLater(root.requestVisible)

                delegate: Item {
                    id: guideRow
                    required property int index
                    required property var programmes
                    readonly property var channel: root.channels ? root.channels.get(index) : ({})
                    readonly property bool focusedRow: rows.activeFocus && root.focusRow === index

                    width: rows.width
                    height: root.rowHeight

                    Rectangle {
                        width: root.channelColumnWidth - Metrics.scaled(6)
                        height: parent.height
                        radius: Metrics.scaled(6)
                        color: guideRow.focusedRow ? Theme.focusedFill : Theme.bgRaised

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: Metrics.scaled(10)
                            anchors.rightMargin: Metrics.scaled(10)
                            spacing: Metrics.scaled(8)
                            AppText {
                                text: String(guideRow.channel.channelNumber || "")
                                font.pixelSize: Metrics.bodySizePx
                                font.weight: Font.DemiBold
                            }
                            ImageCard {
                                Layout.preferredWidth: Metrics.scaled(36)
                                Layout.preferredHeight: Metrics.scaled(36)
                                imageUrl: Art.url(guideRow.channel, "square", Metrics.scaled(72))
                                fallbackIcon: "tv"
                                fillMode: Image.PreserveAspectFit
                                bordered: false
                            }
                            AppText {
                                objectName: "liveTvGuideChannelName"
                                Layout.fillWidth: true
                                text: String(guideRow.channel.title || "")
                                font.pixelSize: Metrics.metaSizePx
                                elide: Text.ElideRight
                            }
                        }
                        TapHandler {
                            onTapped: {
                                root.focusRow = guideRow.index
                                root.focusTimeMs = root.nowMs
                                root.focusGrid()
                                LiveTv.playChannel(guideRow.index)
                            }
                        }
                    }

                    Item {
                        x: root.channelColumnWidth
                        width: parent.width - root.channelColumnWidth
                        height: parent.height
                        clip: true

                        Repeater {
                            model: guideRow.programmes
                            delegate: Rectangle {
                                id: cell
                                required property var modelData
                                readonly property real startMs: Math.max(modelData.startMs, root.windowStartMs)
                                readonly property real endMs: Math.min(modelData.endMs, root.windowEndMs)
                                readonly property bool focused: guideRow.focusedRow && root.focusedProgramme.id
                                                                === modelData.id
                                readonly property bool onNow: root.airing(modelData)

                                x: (startMs - root.windowStartMs) * root.pxPerMs
                                width: Math.max(0, (endMs - startMs) * root.pxPerMs - Metrics.scaled(3))
                                height: parent.height
                                radius: Metrics.scaled(6)
                                color: focused ? Theme.accentPanel : onNow ? Theme.bgHover : Theme.bgPanel
                                border.width: focused ? Metrics.focusRingPx : 0
                                border.color: Theme.accent

                                ColumnLayout {
                                    anchors.fill: parent
                                    anchors.leftMargin: Metrics.scaled(8)
                                    anchors.rightMargin: Metrics.scaled(6)
                                    anchors.topMargin: Metrics.scaled(6)
                                    anchors.bottomMargin: Metrics.scaled(6)
                                    spacing: 0
                                    AppText {
                                        Layout.fillWidth: true
                                        text: String(cell.modelData.title || "")
                                        font.pixelSize: Metrics.metaSizePx
                                        elide: Text.ElideRight
                                    }
                                    SecondaryText {
                                        Layout.fillWidth: true
                                        text: {
                                            const marks = root.badges(cell.modelData)
                                            const time = root.clockTime(cell.modelData.startMs)
                                            return marks.length > 0 ? time + " · " + marks : time
                                        }
                                        font.pixelSize: Metrics.scaled(12)
                                        elide: Text.ElideRight
                                    }
                                }
                                TapHandler {
                                    onTapped: {
                                        root.focusRow = guideRow.index
                                        root.focusTimeMs = Math.max(cell.modelData.startMs, root.minimumStartMs)
                                        root.focusGrid()
                                        root.activate()
                                    }
                                }
                            }
                        }
                    }
                }

                // Now.
                Rectangle {
                    objectName: "liveTvNowLine"
                    z: 2
                    visible: rows.count > 0 && root.nowMs >= root.windowStartMs && root.nowMs < root.windowEndMs
                    x: root.channelColumnWidth + (root.nowMs - root.windowStartMs) * root.pxPerMs
                    y: Math.max(0, rows.originY - rows.contentY)
                    width: Metrics.scaled(2)
                    height: rows.count > 0 ? Math.max(0, Math.min(rows.height - y, rows.contentHeight - Math.max(0,
                                                                                                                 rows.contentY
                                                                                                                 - rows.originY))) :
                                             0
                    color: Theme.accent
                    opacity: 0.8
                }

                TouchScroll {
                    view: rows
                }
            }
        }
    }
}
