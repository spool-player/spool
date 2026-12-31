pragma ComponentBehavior: Bound

import QtQuick
import Spool
import QtQuick.Layouts
import "../theme"
import "../primitives"

// The programme grid: channels down, time across, from the current half
// hour forward. Focus is a row and a moment in time, so moving up or down
// lands on whatever airs then on the next channel, the way a guide does.
FocusScope {
    id: root

    objectName: "liveTvGuide"
    property var channels
    property var guideModel
    signal channelMenuRequested(int index, Item anchor)
    property bool channelFocused: false
    // Its cell keeps the focus look while its menu is open.
    property string menuChannel: ""
    readonly property Item channelAnchor: rows.currentItem ? rows.currentItem.channelCell : null
    signal escapeUp
    signal programmeRequested(var programme, var channel)
    readonly property bool choosingDay: picker.visible
    readonly property bool gridFocused: rows.activeFocus
    readonly property bool wide: Metrics.lane(width) === "wide"
    readonly property bool compact: Metrics.lane(width) === "compact"
    readonly property bool separateArrows: channelColumnWidth < dayButton.implicitWidth + Metrics.controlHeightPx * 2
                                           + Metrics.scaled(8)
    // A narrow screen under a finger: a sideways drag moves the time, so the
    // arrows and the line they stand on give their room to the channels.
    readonly property bool handheld: compact && Metrics.mobileLayout && !Metrics.keyboardFocusActive
    readonly property int nameSize: Metrics.scaled(wide ? 24 : 19)
    readonly property int timeSize: Metrics.scaled(wide ? 20 : 16)

    readonly property real halfHourMs: 30 * 60 * 1000
    readonly property real gridWidth: Math.max(0, width - channelColumnWidth)
    readonly property real spanMs: gridWidth < Metrics.scaled(700) ? 3 * halfHourMs : 6 * halfHourMs
    readonly property real minimumStartMs: alignToHalfHour(nowMs)
    // As far as the server holds guide data, else two weeks.
    readonly property real maximumStartMs: {
        const fallback = shiftDay(minimumStartMs, guideDays)
        const end = LiveTv.guideEndMs > 0 ? alignToHalfHour(LiveTv.guideEndMs - spanMs) : fallback
        return Math.max(minimumStartMs, Math.min(fallback, end))
    }
    property real nowMs: Date.now()
    property real windowStartMs: minimumStartMs
    readonly property real windowEndMs: windowStartMs + spanMs
    readonly property real pxPerMs: gridWidth / spanMs
    property int focusRow: 0
    property real focusTimeMs: nowMs
    // Re-read whenever a block lands or the lineup changes.
    readonly property var focusedProgramme: guideModel && guideRevision + rows.count >= 0 ? guideModel.programmeAt(focusRow,
                                                                                                                   Math.max(focusTimeMs,
                                                                                                                            windowStartMs)) :
                                                                                            ({})
    property int guideRevision: 0
    property int channelRevision: 0
    Connections {
        target: root.channels
        function onDataChanged() {
            root.channelRevision++
        }
        function onModelReset() {
            root.channelRevision++
        }
        function onRowsInserted() {
            root.channelRevision++
        }
        function onRowsRemoved() {
            root.channelRevision++
        }
    }
    readonly property int channelColumnWidth: compact ? Math.min(Math.round(width * 0.32), Metrics.scaled(136)) :
                                                        Math.min(Math.round(width * 0.36), Math.max(Metrics.scaled(280),
                                                                                                    Math.ceil(
                                                                                                        channelNameSample.advanceWidth)
                                                                                                    + Metrics.scaled(
                                                                                                        154)))
    readonly property int rowHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(wide ? 78 : 66))
    readonly property int guideDays: 14
    readonly property int windowDay: days.indexOf(dayLabel(windowStartMs))
    readonly property var days: {
        const result = [qsTr("Now")]
        const last = localDay(maximumStartMs, 0)
        // Count calendar dates independently of any clock change at midnight.
        for (let offset = 0; offset <= guideDays; ++offset) {
            const day = localDay(nowMs, offset)
            if (day <= last)
                result.push(dayLabel(day))
        }
        return result
    }

    TextMetrics {
        id: channelNameSample
        font.family: Typography.sans
        font.pixelSize: root.wide ? root.nameSize : root.compact ? root.timeSize : Metrics.metaSizePx
        text: "Widescreen Cinema HD"
    }

    function clockTime(ms) {
        return new Date(ms).toLocaleTimeString(Qt.locale(), I18n.shortTimeFormat)
    }

    // Move by calendar day, including on a clock change.
    function localDay(ms, offset) {
        const date = new Date(ms)
        return new Date(date.getFullYear(), date.getMonth(), date.getDate() + offset, 12).getTime()
    }

    function shiftDay(ms, offset) {
        const date = new Date(ms)
        const noon = localDay(ms, offset)
        const day = new Date(noon)
        day.setHours(date.getHours(), date.getMinutes(), 0, 0)
        // Qt can resolve a skipped midnight into the previous evening.
        // Carry the requested time across the gap using the actual clock change.
        if (localDay(day.getTime(), 0) !== noon)
            return day.getTime() + (day.getTimezoneOffset() - new Date(noon).getTimezoneOffset()) * 60000
        return day.getTime()
    }

    function dayLabel(ms) {
        const day = localDay(ms, 0)
        if (day === localDay(nowMs, 0))
            return qsTr("Today")
        if (day === localDay(nowMs, 1))
            return qsTr("Tomorrow")
        const locale = Qt.locale()
        const pattern = locale.dateFormat(Locale.LongFormat)
        const weekday = pattern.indexOf("ddd")
        return new Date(day).toLocaleDateString(locale, weekday > pattern.indexOf("d") ? "d ddd" : "ddd d")
    }

    function jumpDay(offset) {
        browseTo(shiftDay(windowStartMs, offset))
    }

    function browseTo(start) {
        moveWindowTo(start)
        focusTimeMs = windowStartMs === minimumStartMs ? nowMs : windowStartMs
        focusGrid()
    }

    function showNow(index) {
        refreshClock()
        moveWindowTo(nowMs)
        focusTimeMs = nowMs
        channelFocused = false
        focusRow = index
        rows.positionViewAtIndex(index, ListView.Contain)
        requestVisible()
    }

    function focusChannel(index) {
        focusRow = index
        rows.positionViewAtIndex(index, ListView.Contain)
        focusGrid()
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

    function guideStatus(row) {
        if (row && row.failed)
            return qsTr("Couldn’t load guide")
        return row && row.loaded ? qsTr("No guide data") : qsTr("Loading guide…")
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
        const programme = focusedProgramme
        const from = programme.id ? programme.startMs : focusTimeMs
        const next = guideModel.adjacentProgramme(focusRow, from, direction)
        if (next && next.id)
            focusTimeMs = direction > 0 ? next.startMs : Math.max(next.startMs, minimumStartMs)
        else if (direction > 0 && programme.id)
            focusTimeMs = programme.endMs
        else
            focusTimeMs = Math.max(minimumStartMs, Math.max(windowStartMs, from) + direction * halfHourMs)
        if (direction < 0 && focusTimeMs <= windowStartMs && windowStartMs > minimumStartMs)
            moveWindowTo(windowStartMs - halfHourMs)
        showFocusedTime()
        focusTimeMs = Math.min(focusTimeMs, windowEndMs - 1)
    }

    function moveRow(delta) {
        const row = Math.max(0, Math.min(rows.count - 1, focusRow + delta))
        if (delta < 0 && focusRow === 0) {
            InputKeys.focus(dayButton)
            return
        }
        focusChannel(row)
    }

    function showProgramme(programme) {
        if (!programme.id)
            return false
        programmeRequested(programme, channels.get(focusRow))
        return true
    }

    function activate() {
        if (picker.visible)
            picker.activate()
        else if (dayButton.activeFocus)
            dayButton.clicked()
        else if (earlier.activeFocus)
            earlier.clicked()
        else if (later.activeFocus)
            later.clicked()
        else if (rows.activeFocus && channelFocused)
            LiveTv.playChannel(focusRow)
        else if (rows.activeFocus && !showProgramme(focusedProgramme) && focusTimeMs <= nowMs + halfHourMs)
            LiveTv.playChannel(focusRow)
    }

    function back() {
        return picker.visible && picker.back()
    }

    function routeKey(key, phase, repeat) {
        if (picker.visible)
            return picker.routeKey(key, phase, repeat)
        if (key === Qt.Key_AudioForward || key === Qt.Key_AudioRewind) {
            if (phase === "press" && !repeat)
                jumpDay(key === Qt.Key_AudioForward ? 1 : -1)
            return true
        }
        const paging = key === Qt.Key_PageUp || key === Qt.Key_PageDown
        if (!InputKeys.isDirection(key) && !paging)
            return false
        if (phase !== "press")
            return true
        if (!rows.activeFocus) {
            if (key === Qt.Key_Up)
                escapeUp()
            else if (key === Qt.Key_Left)
                InputKeys.focus(later.activeFocus ? earlier : dayButton)
            else if (key === Qt.Key_Right)
                InputKeys.focus(dayButton.activeFocus ? earlier : later)
            else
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
        else if (key === Qt.Key_Left && windowStartMs === minimumStartMs && focusTimeMs <= nowMs)
            channelFocused = true
        else if (channelFocused)
            channelFocused = false
        else
            step(key === Qt.Key_Right ? 1 : -1)
        return true
    }

    function requestVisible() {
        if (!visible || !guideModel || rows.count === 0)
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
    onMaximumStartMsChanged: {
        if (windowStartMs > maximumStartMs) {
            moveWindowTo(maximumStartMs)
            focusTimeMs = windowStartMs
        }
    }
    onSpanMsChanged: {
        if (focusTimeMs >= windowEndMs)
            showFocusedTime()
        Qt.callLater(requestVisible)
    }
    onVisibleChanged: {
        if (visible) {
            refreshClock()
            Qt.callLater(requestVisible)
        } else
            picker.visible = false
    }

    Connections {
        target: root.guideModel
        function onDataChanged() {
            root.guideRevision++
        }
        // The focus stays on its channel when one above it comes or goes.
        function onRowsInserted(parent, first, last) {
            const added = last - first + 1
            if (first <= root.focusRow && first + added < root.guideModel.count)
                root.focusRow += added
            root.guideRevision++
        }
        function onRowsRemoved(parent, first, last) {
            if (last < root.focusRow)
                root.focusRow -= last - first + 1
            else if (first <= root.focusRow)
                root.focusRow = Math.max(0, Math.min(first, root.guideModel.count - 1))
            root.guideRevision++
        }
        function onModelReset() {
            root.focusRow = 0
            root.guideRevision++
            Qt.callLater(root.requestVisible)
        }
    }

    function refreshClock() {
        nowMs = Date.now()
        if (windowStartMs < minimumStartMs)
            windowStartMs = minimumStartMs
        if (focusTimeMs < nowMs)
            focusTimeMs = nowMs
    }

    Timer {
        interval: 30000
        running: root.visible
        repeat: true
        onTriggered: root.refreshClock()
    }

    ColumnLayout {
        anchors.fill: parent
        enabled: !picker.visible
        spacing: Metrics.scaled(8)

        // What is focused, in words, for the screen and for a screen reader.
        ColumnLayout {
            Layout.fillWidth: true
            visible: Metrics.keyboardFocusActive || (root.separateArrows && !root.handheld)
            Layout.preferredHeight: visible ? Math.max(Metrics.controlHeightPx, Metrics.scaled(root.wide ? 66 : 56)) : 0
            Layout.rightMargin: root.separateArrows ? Metrics.controlHeightPx * 2 : 0
            spacing: Metrics.scaled(2)

            AppText {
                objectName: "liveTvFocusedTitle"
                Layout.fillWidth: true
                text: root.focusedProgramme.id ? String(root.focusedProgramme.title || "") : root.guideStatus(
                                                     rows.currentItem)

                font.pixelSize: Metrics.scaled(root.wide ? 28 : 22)
                font.weight: Font.DemiBold
                elide: Text.ElideRight
            }
            SecondaryText {
                Layout.fillWidth: true
                font.pixelSize: root.timeSize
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

        // Keep the time marks aligned with the cells. On a narrow screen
        // the arrows share the summary row instead of obscuring a time.
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: Metrics.controlHeightPx

            ActionButton {
                id: dayButton
                objectName: "guideDay"
                width: root.separateArrows ? root.channelColumnWidth - Metrics.scaled(6) : root.channelColumnWidth - 2
                                             * height - Metrics.scaled(8)
                height: parent.height
                minimumWidth: 0
                text: root.dayLabel(root.windowStartMs)
                iconName: "expand_more"
                trailingIcon: true
                onClicked: picker.visible = true
            }

            Row {
                visible: !root.handheld
                x: root.separateArrows ? parent.width - width : dayButton.width
                y: root.separateArrows ? -height - Metrics.scaled(12) : 0
                IconButton {
                    id: earlier
                    objectName: "guideEarlier"
                    width: Metrics.controlHeightPx
                    iconName: "chevron_left"
                    accessibleName: qsTr("Earlier")
                    opacity: root.windowStartMs > root.minimumStartMs ? 1 : 0.45
                    onClicked: root.browseTo(root.windowStartMs - root.halfHourMs)
                }
                IconButton {
                    id: later
                    objectName: "guideLater"
                    width: Metrics.controlHeightPx
                    iconName: "chevron_right"
                    accessibleName: qsTr("Later")
                    opacity: root.windowStartMs < root.maximumStartMs ? 1 : 0.45
                    onClicked: root.browseTo(root.windowStartMs + root.halfHourMs)
                }
            }

            Rectangle {
                anchors.bottom: parent.bottom
                visible: nowLine.visible
                x: nowLine.x
                width: nowLine.width
                height: Metrics.scaled(8)
                color: Theme.accent
            }

            Repeater {
                model: Math.ceil(root.spanMs / root.halfHourMs)
                delegate: SecondaryText {
                    required property int index
                    x: root.channelColumnWidth + index * root.halfHourMs * root.pxPerMs + Metrics.scaled(6)
                    width: root.halfHourMs * root.pxPerMs - Metrics.scaled(6)
                    anchors.verticalCenter: parent ? parent.verticalCenter : undefined
                    font.pixelSize: root.timeSize
                    text: root.clockTime(root.windowStartMs + index * root.halfHourMs)
                    elide: Text.ElideRight
                }
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            MouseArea {
                anchors.fill: parent
                z: 2
                acceptedButtons: Qt.NoButton
                property real remainder: 0
                onWheel: wheel => {
                    const shift = wheel.modifiers & Qt.ShiftModifier
                    const pixels = wheel.pixelDelta
                    const delta = pixels.x || pixels.y ? pixels : wheel.angleDelta
                    const horizontal = Math.abs(delta.x) > Math.abs(delta.y)
                    wheel.accepted = horizontal || Boolean(shift)
                    if (!wheel.accepted || !root.gridWidth)
                        return
                    const unit = pixels.x || pixels.y ? root.pxPerMs * root.halfHourMs : 120
                    remainder += (horizontal ? delta.x : delta.y) / unit
                    const steps = Math.trunc(remainder)
                    remainder -= steps
                    if (steps)
                        root.browseTo(root.windowStartMs - steps * root.halfHourMs)
                }
            }

            ListView {
                id: rows
                keyNavigationEnabled: false
                objectName: "liveTvGuideRows"
                anchors.fill: parent
                clip: true
                model: root.guideModel
                currentIndex: root.focusRow
                activeFocusOnTab: count > 0
                flickDeceleration: Metrics.flickDecelerationPx
                maximumFlickVelocity: Metrics.maximumFlickVelocityPx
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
                    required property bool loaded
                    required property bool failed
                    readonly property alias channelCell: channelCell
                    readonly property var channel: root.channels && root.channelRevision >= 0 ? root.channels.get(index) : (
                                                                                                    {})
                    readonly property bool focusedRow: rows.activeFocus && root.focusRow === index
                    readonly property bool channelLit: (focusedRow && root.channelFocused) || (root.menuChannel && root.menuChannel
                                                                                               === channel.movieId)
                    readonly property color channelText: channelLit ? Theme.accentText : Theme.textPrimary

                    width: rows.width
                    height: root.rowHeight

                    Rectangle {
                        id: channelCell
                        objectName: "guideChannelCell"
                        width: root.channelColumnWidth - Metrics.scaled(6)
                        height: parent.height
                        radius: Metrics.scaled(6)
                        color: guideRow.channelLit ? Theme.accent : guideRow.focusedRow ? Theme.focusedFill :
                                                                                          Theme.bgRaised

                        GridLayout {
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            anchors.leftMargin: Metrics.scaled(10)
                            anchors.rightMargin: Metrics.scaled(heart.visible && !root.compact ? 36 : 10)
                            // Too narrow for a number and a name side by side.
                            columns: root.handheld ? 1 : 3
                            columnSpacing: Metrics.scaled(8)
                            rowSpacing: 0
                            AppText {
                                text: String(guideRow.channel.channelNumber || "")
                                visible: text.length > 0 || !root.handheld
                                font.pixelSize: root.handheld ? root.timeSize : root.nameSize
                                font.weight: Font.DemiBold
                                color: guideRow.channelText
                            }
                            ImageCard {
                                visible: !root.compact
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
                                color: guideRow.channelText
                                font.pixelSize: root.wide ? root.nameSize : root.compact && !root.handheld ? root.timeSize :
                                                                                                             Metrics.metaSizePx
                                wrapMode: root.handheld ? Text.Wrap : Text.NoWrap
                                maximumLineCount: root.handheld ? 2 : 1
                                elide: Text.ElideRight
                            }
                        }
                        MaterialIcon {
                            id: heart
                            objectName: "guideHeart"
                            anchors.right: parent.right
                            anchors.rightMargin: Metrics.scaled(root.compact ? 6 : 10)
                            // Beside the name, or in the corner where a name needs the width.
                            y: root.compact ? Metrics.scaled(6) : Math.round((parent.height - height) / 2)
                            visible: Boolean(guideRow.channel.favorite)
                            name: "favorite"
                            iconColor: guideRow.channelLit ? Theme.accentText : Theme.textMuted
                            iconSize: Metrics.scaled(18)
                        }
                        function menu() {
                            root.focusRow = guideRow.index
                            root.channelFocused = true
                            root.channelMenuRequested(guideRow.index, channelCell)
                        }
                        TapHandler {
                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                            longPressThreshold: Metrics.longPressSeconds
                            onLongPressed: channelCell.menu()
                            onTapped: (point, button) => {
                                if (button === Qt.RightButton) {
                                    channelCell.menu()
                                    return
                                }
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

                        SecondaryText {
                            anchors.centerIn: parent
                            objectName: "guideRowStatus"
                            visible: cells.count === 0
                            text: root.guideStatus(guideRow)
                            font.pixelSize: root.timeSize
                        }

                        // A horizontal DragHandler inside the flickable lets Qt decide
                        // the dominant axis. Above the list it would swallow vertical drags.
                        DragHandler {
                            target: null
                            yAxis.enabled: false
                            property real start
                            onActiveChanged: {
                                if (active) {
                                    start = root.windowStartMs
                                    updateWindow()
                                }
                            }
                            onCentroidChanged: updateWindow()
                            function updateWindow() {
                                if (!active || root.pxPerMs <= 0)
                                    return
                                const dx = centroid.position.x - centroid.pressPosition.x
                                const steps = Math.round(dx / (root.halfHourMs * root.pxPerMs))
                                const targetStart = start - steps * root.halfHourMs
                                if (targetStart !== root.windowStartMs)
                                    root.browseTo(targetStart)
                            }
                        }

                        // TODO(ui): when the time window moves, every row is announced changed and hands over a fresh
                        // list, so all cells on screen are rebuilt; count cells created per move, and try stable rows.
                        Repeater {
                            id: cells
                            model: guideRow.programmes
                            delegate: Rectangle {
                                id: cell
                                required property var modelData
                                readonly property real startMs: Math.max(modelData.startMs, root.windowStartMs)
                                readonly property real endMs: Math.min(modelData.endMs, root.windowEndMs)
                                readonly property bool focused: guideRow.focusedRow && !root.channelFocused
                                                                && root.focusedProgramme.id === modelData.id
                                readonly property bool onNow: root.airing(modelData)

                                x: (startMs - root.windowStartMs) * root.pxPerMs
                                width: Math.max(0, (endMs - startMs) * root.pxPerMs - Metrics.scaled(3))
                                height: root.rowHeight
                                radius: Metrics.scaled(6)
                                color: focused ? Theme.accent : cellTap.pressed ? Theme.focusedFill : onNow
                                                                                  ? Theme.bgHover : Theme.bgPanel
                                clip: true
                                border.width: focused ? Metrics.focusRingPx : 0
                                border.color: Theme.accent

                                Rectangle {
                                    id: programmeElapsed
                                    objectName: "programmeElapsed"
                                    visible: cell.onNow
                                    anchors.bottom: parent.bottom
                                    // Dark at the very edge, it would look like a bite out of the focused cell.
                                    anchors.bottomMargin: cell.focused ? Metrics.scaled(3) : 0
                                    height: Metrics.scaled(3)
                                    width: Math.max(0, Math.min(cell.width, (root.nowMs - cell.startMs) * root.pxPerMs))
                                    color: cell.focused ? Theme.accentText : Theme.accent
                                }

                                ColumnLayout {
                                    objectName: "guideCellCopy"
                                    visible: cell.width >= Metrics.scaled(40)
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.top: parent.top
                                    anchors.bottom: cell.onNow ? programmeElapsed.top : parent.bottom
                                    anchors.leftMargin: Metrics.scaled(8)
                                    anchors.rightMargin: Metrics.scaled(6)
                                    anchors.topMargin: Metrics.scaled(4)
                                    anchors.bottomMargin: cell.onNow ? Metrics.scaled(3) : Metrics.scaled(6)
                                    spacing: 0
                                    AppText {
                                        Layout.fillWidth: true
                                        text: String(cell.modelData.title || "")
                                        font.pixelSize: root.nameSize
                                        font.weight: cell.focused ? Font.DemiBold : Font.Medium
                                        color: cell.focused ? Theme.accentText : Theme.textPrimary
                                        elide: Text.ElideRight
                                    }
                                    SecondaryText {
                                        Layout.fillWidth: true
                                        text: {
                                            const marks = root.badges(cell.modelData)
                                            const time = root.clockTime(cell.modelData.startMs)
                                            return marks.length > 0 ? time + " · " + marks : time
                                        }
                                        font.pixelSize: root.timeSize
                                        color: cell.focused ? Theme.accentText : Theme.textSecondary
                                        elide: Text.ElideRight
                                    }
                                }
                                TapHandler {
                                    id: cellTap
                                    margin: cell.width < Metrics.scaled(40) ? Metrics.scaled(6) : 0
                                    onTapped: point => {
                                        // Passive handlers can share a tap. Only the top listing owns an overlap.
                                        const top = cell.parent.childAt(cell.x + point.position.x, point.position.y)
                                        if (top && top !== cell && top.modelData)
                                            return
                                        root.channelFocused = false
                                        root.focusRow = guideRow.index
                                        root.focusTimeMs = cell.startMs
                                        root.showProgramme(cell.modelData)
                                        root.showFocusedTime()
                                    }
                                }
                            }
                        }
                    }
                }

                // Now.
                Rectangle {
                    id: nowLine
                    objectName: "liveTvNowLine"
                    z: -1
                    visible: rows.count > 0 && root.nowMs >= root.windowStartMs && root.nowMs < root.windowEndMs
                    x: root.channelColumnWidth + (root.nowMs - root.windowStartMs) * root.pxPerMs
                    y: Math.max(0, rows.originY - rows.contentY)
                    width: Metrics.scaled(2)
                    height: rows.count > 0 ? Math.max(0, Math.min(rows.height - y, rows.contentHeight - Math.max(0,
                                                                                                                 rows.contentY
                                                                                                                 - rows.originY))) :
                                             0
                    color: Theme.accent
                    opacity: 0.45
                }

                TouchScroll {
                    view: rows
                }
            }
        }
    }

    OptionPickerDialog {
        id: picker
        visible: false
        title: qsTr("Go to day")
        anchorItem: dayButton
        options: visible ? root.days : []
        currentIndex: root.windowDay
        onSelected: index => {
            visible = false
            if (index === 0 || (index === 1 && root.windowDay === 1))
                root.browseTo(root.nowMs)
            else
                root.jumpDay(index - root.windowDay)
        }
        onDismissed: {
            visible = false
            InputKeys.focus(dayButton)
        }
    }
}
