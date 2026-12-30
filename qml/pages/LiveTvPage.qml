pragma ComponentBehavior: Bound

import QtQuick
import Spool
import QtQuick.Layouts
import "../theme"
import "../primitives"

// Live TV: the programme guide and the channel list of one account. Each
// account's lineup is its own; with several, the source button moves
// between them.
FocusScope {
    id: root

    property var shell
    readonly property bool contentReady: !LiveTv.loading || LiveTv.channels.count > 0
    readonly property bool showingLoadError: LiveTv.channels.count === 0 && !LiveTv.loading && Boolean(
                                                 LiveTv.loadFailed)
    readonly property string loadErrorText: showingLoadError ? String(LiveTv.loadError || "") : ""
    readonly property string routeTab: shell?.routeArgs?.tab === "channels" ? "channels" : "guide"
    property string tab: routeTab
    property string locatedChannel: ""
    property string pendingChannel: ""

    function showRoute() {
        // A manual tab choice lasts only for this visit.
        tab = Qt.binding(() => root.routeTab)
        if (tab === "guide")
            locateChannel(false)
    }

    function showGuide() {
        tab = "guide"
        locateChannel(true)
        focusEntry()
    }

    function locateChannel(force) {
        const id = String(LiveTv.targetChannel?.movieId || "")
        if (!id || (!force && id === locatedChannel))
            return
        if (accountChoices.length > 1) {
            const account = Sources.accountOf(id)
            if (account !== LiveTv.accountId) {
                if (!force || !accountChoices.some(choice => choice.id === account))
                    return
                LiveTv.accountId = account
            }
        }
        pendingChannel = id
        Qt.callLater(positionChannel)
    }

    function positionChannel() {
        if (!pendingChannel || !visible || tab !== "guide")
            return
        const row = LiveTv.rowOfChannel(pendingChannel)
        if (row < 0) {
            // A number can tune outside favourites. Wait for the last page
            // before deciding whether the filter hides the playing channel.
            if (!LiveTv.loading && !LiveTv.loadFailed && LiveTv.hiddenByFilter(pendingChannel)) {
                LiveTv.favoritesOnly = false
                Qt.callLater(positionChannel)
            }
            return
        }
        locatedChannel = pendingChannel
        pendingChannel = ""
        guide.showNow(row)
    }

    readonly property var accountChoices: LiveTv.accounts || []
    readonly property int accountIndex: accountChoices.findIndex(account => account.id === LiveTv.accountId)
    readonly property var headerButtons: [guideTab, channelsTab, favoritesButton].concat(accountChoices.length > 1
                                                                                         ? [sourceButton] : [])
    readonly property bool compactLane: Metrics.lane(root.width) === "compact"
    // One row needs the title and up to four buttons side by side; a long
    // source name can outgrow a medium window, so measure instead of guessing.
    readonly property real headerRowWidth: {
        const buttons = [guideTab, channelsTab, favoritesButton].concat(accountChoices.length > 1 ? [sourceButton] : [])
        return buttons.reduce((sum, button) => sum + Math.max(Metrics.scaled(132), button.implicitWidth)
                                               + Metrics.scaled(8), headerTitle.implicitWidth + Metrics.scaled(24))
    }
    readonly property bool compactHeader: compactLane || headerRowWidth > root.width - Metrics.pageMarginPx * 2
    readonly property bool compactButtonsSingleLine: guideTab.implicitWidth + channelsTab.implicitWidth
                                                     + favoritesButton.implicitWidth + Metrics.scaled(8) * 2 <= Math.max(
                                                         0, root.width - Metrics.pageMarginPx * 2)

    function focusEntry() {
        if (showingLoadError)
            InputKeys.focus(liveTvErrorPlaceholder.actionButton)
        else if (LiveTv.channels.count === 0)
            InputKeys.focus(tab === "guide" ? guideTab : channelsTab)
        else if (tab === "guide")
            guide.focusGrid()
        else
            InputKeys.focus(channelList)
    }

    readonly property bool hasChannels: LiveTv.channels.count > 0
    onHasChannelsChanged: {
        if (hasChannels && (guideTab.activeFocus || channelsTab.activeFocus))
            Qt.callLater(focusEntry)
    }

    onShowingLoadErrorChanged: {
        if (showingLoadError && activeFocus)
            InputKeys.focus(liveTvErrorPlaceholder.actionButton)
        else if (!showingLoadError && liveTvErrorPlaceholder.actionButton.activeFocus)
            focusEntry()
    }

    function headerIndex() {
        return headerButtons.findIndex(button => button.activeFocus)
    }

    function nextAccount() {
        if (accountChoices.length < 2)
            return
        const next = accountChoices[(Math.max(0, accountIndex) + 1) % accountChoices.length]
        LiveTv.accountId = next.id
    }

    // The channel whose menu is open keeps its focus look meanwhile.
    property string menuTarget: ""
    readonly property string menuChannel: shell && shell.itemMenuOpen ? menuTarget : ""

    function openChannelMenu(index, anchor) {
        if (!shell || sheet.visible || index < 0 || index >= LiveTv.channels.count)
            return false
        LiveTv.cancelNumber()
        menuTarget = String(LiveTv.channels.get(index).movieId || "")
        return shell.openItemMenu(LiveTv.channels.get(index), anchor, {
                                      source: "liveChannels",
                                      model: LiveTv.channels,
                                      index: index,
                                      deferBackdropDismissal: true
                                  })
    }

    function channelMenu() {
        if (tab === "channels" && channelList.activeFocus)
            return openChannelMenu(channelList.currentIndex, channelList.currentItem?.names)
        return guide.gridFocused && openChannelMenu(guide.focusRow, guide.channelAnchor)
    }

    function longPress() {
        if (tab === "guide" && !guide.channelFocused)
            return !sheet.visible && guide.gridFocused && guide.showProgramme(guide.focusedProgramme)
        return channelMenu()
    }

    function activate() {
        if (sheet.visible) {
            sheet.activate()
            return
        }
        if (LiveTv.pendingNumber) {
            LiveTv.commitNumber()
            return
        }
        const header = headerIndex()
        if (header >= 0) {
            headerButtons[header].clicked()
            return
        }
        if (liveTvErrorPlaceholder.visible && liveTvErrorPlaceholder.actionButton.activeFocus) {
            LiveTv.refresh()
            return
        }
        if (tab === "guide")
            guide.activate()
        else if (channelList.activeFocus && channelList.currentIndex >= 0)
            LiveTv.playChannel(channelList.currentIndex)
    }

    function back() {
        if (sheet.visible) {
            sheet.close()
            return true
        }
        if (LiveTv.pendingNumber) {
            LiveTv.cancelNumber()
            return true
        }
        return guide.back()
    }

    function routeKey(key, phase, repeat, modifiers = Qt.NoModifier) {
        if (LiveTv.pendingNumber && phase === "press" && (InputKeys.isDirection(key) || key === Qt.Key_PageUp || key
                                                          === Qt.Key_PageDown || key === Qt.Key_AudioForward || key
                                                          === Qt.Key_AudioRewind))
            LiveTv.cancelNumber()
        if (sheet.visible)
            return sheet.routeKey(key, phase)
        if (guide.choosingDay)
            return guide.routeKey(key, phase, repeat)
        if (modifiers === Qt.NoModifier && (key === Qt.Key_Period || key === Qt.Key_Minus) && LiveTv.pendingNumber) {
            if (phase === "press" && !repeat)
                LiveTv.enterSeparator()
            return true
        }
        if (modifiers === Qt.NoModifier && key >= Qt.Key_0 && key <= Qt.Key_9) {
            if (phase === "press" && !repeat) {
                missing.stop()
                LiveTv.enterDigit(key - Qt.Key_0, true)
            }
            return true
        }
        const header = headerIndex()
        if (header >= 0) {
            if (!InputKeys.isDirection(key))
                return false
            if (phase !== "press")
                return true
            if (key === Qt.Key_Left && header > 0)
                InputKeys.focus(headerButtons[header - 1])
            else if (key === Qt.Key_Right && header + 1 < headerButtons.length)
                InputKeys.focus(headerButtons[header + 1])
            else if (key === Qt.Key_Up && shell)
                shell.focusNavBar()
            else if (key === Qt.Key_Down)
                focusEntry()
            return true
        }
        if (liveTvErrorPlaceholder.visible && liveTvErrorPlaceholder.actionButton.activeFocus) {
            if (!InputKeys.isDirection(key))
                return false
            if (phase === "press" && key === Qt.Key_Up)
                InputKeys.focus(tab === "guide" ? guideTab : channelsTab)
            return true
        }
        if (tab === "guide")
            return guide.routeKey(key, phase, repeat)
        if (!InputKeys.isDirection(key))
            return false
        if (phase !== "press")
            return true
        if (key === Qt.Key_Up && channelList.currentIndex < channelList.columns)
            InputKeys.focus(channelsTab)
        else if (InputKeys.isVertical(key))
            channelList.moveBy(key === Qt.Key_Up ? -channelList.columns : channelList.columns)
        else {
            // To the end of its row and no further.
            const column = channelList.currentIndex % channelList.columns + (key === Qt.Key_Left ? -1 : 1)
            if (column >= 0 && column < channelList.columns)
                channelList.moveBy(key === Qt.Key_Left ? -1 : 1)
        }
        return true
    }

    Component.onCompleted: {
        const accountId = shell && shell.routeArgs ? String(shell.routeArgs.accountId || "") : ""
        if (accountId.length > 0)
            LiveTv.accountId = accountId
        LiveTv.refresh()
        showRoute()
    }
    onVisibleChanged: {
        if (visible) {
            showRoute()
            LiveTv.refreshGuideRangeIfStale()
        }
    }
    onActiveFocusChanged: {
        if (activeFocus && !sheet.visible && !guide.choosingDay)
            focusEntry()
        else if (!activeFocus && LiveTv.pendingNumber)
            LiveTv.cancelNumber()
    }

    Connections {
        target: LiveTv
        enabled: root.visible && !sheet.visible
        function onLoadingChanged() {
            if (!LiveTv.loading && root.pendingChannel)
                Qt.callLater(root.positionChannel)
        }
        function onChannelSelected(row) {
            root.pendingChannel = ""
            if (root.tab === "guide")
                guide.focusChannel(row)
            else {
                channelList.currentIndex = row
                channelList.positionViewAtIndex(row, GridView.Contain)
                InputKeys.focus(channelList)
            }
        }
        function onNumberNotFound(number) {
            missing.message = qsTr("No channel %1").arg(number)
            missing.restart()
        }
    }

    Connections {
        target: LiveTv
        // The programme on show and the focused row were the last account's.
        function onAccountIdChanged() {
            sheet.visible = false
            if (root.activeFocus && root.headerIndex() < 0)
                root.focusEntry()
        }
    }

    Connections {
        target: ProviderCapabilities
        function onChanged() {
            LiveTv.refresh()
        }
    }

    ColumnLayout {
        enabled: !sheet.visible
        anchors.fill: parent
        anchors.leftMargin: Metrics.pageMarginPx
        anchors.rightMargin: Metrics.pageMarginPx
        anchors.topMargin: Metrics.scaled(16)
        anchors.bottomMargin: Metrics.scaled(12)
        spacing: Metrics.scaled(12)

        GridLayout {
            id: headerLayout
            enabled: !guide.choosingDay
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            columns: root.compactHeader ? (root.compactButtonsSingleLine ? 3 : 2) : 6
            columnSpacing: Metrics.scaled(8)
            rowSpacing: Metrics.scaled(8)

            AppText {
                id: headerTitle
                text: qsTr("Live TV")
                font.pixelSize: Metrics.titleSizePx
                font.weight: Font.DemiBold
                Accessible.role: Accessible.Heading
                Layout.row: 0
                Layout.column: 0
                Layout.columnSpan: root.compactHeader ? (sourceButton.visible && root.compactButtonsSingleLine
                                                         ? Math.max(1, headerLayout.columns - 1) :
                                                           headerLayout.columns) : 1
                Layout.fillWidth: root.compactHeader
                Layout.minimumWidth: 0
                Layout.rightMargin: root.compactHeader ? 0 : Metrics.scaled(16)
                elide: Text.ElideRight
            }
            ActionButton {
                id: guideTab
                objectName: "liveTvGuideTab"
                minimumWidth: 0
                Layout.row: root.compactHeader ? 1 : 0
                Layout.column: root.compactHeader ? 0 : 1
                Layout.fillWidth: root.compactHeader
                Layout.minimumWidth: 0
                Layout.preferredWidth: root.compactHeader ? implicitWidth : Math.max(Metrics.scaled(132), implicitWidth)
                kind: activeFocus && Metrics.keyboardFocusActive ? "primary" : root.tab === "guide" ? "current" :
                                                                                                      "secondary"
                text: qsTr("Guide")
                Accessible.checkable: true
                Accessible.checked: root.tab === "guide"
                onClicked: {
                    root.tab = "guide"
                    root.locateChannel(false)
                }
            }
            ActionButton {
                id: channelsTab
                objectName: "liveTvChannelsTab"
                minimumWidth: 0
                Layout.row: root.compactHeader ? 1 : 0
                Layout.column: root.compactHeader ? 1 : 2
                Layout.fillWidth: root.compactHeader
                Layout.minimumWidth: 0
                Layout.preferredWidth: root.compactHeader ? implicitWidth : Math.max(Metrics.scaled(132), implicitWidth)
                kind: activeFocus && Metrics.keyboardFocusActive ? "primary" : root.tab === "channels" ? "current" :
                                                                                                         "secondary"
                text: qsTr("Channels")
                Accessible.checkable: true
                Accessible.checked: root.tab === "channels"
                onClicked: root.tab = "channels"
            }
            ActionButton {
                id: favoritesButton
                objectName: "liveTvFavorites"
                minimumWidth: 0
                Layout.row: root.compactHeader ? (root.compactButtonsSingleLine ? 1 : 2) : 0
                Layout.column: root.compactHeader ? (root.compactButtonsSingleLine ? 2 : 0) : 3
                Layout.columnSpan: root.compactHeader && !root.compactButtonsSingleLine ? 2 : 1
                Layout.fillWidth: root.compactHeader
                Layout.minimumWidth: 0
                Layout.preferredWidth: root.compactHeader ? implicitWidth : Math.max(Metrics.scaled(132), implicitWidth)
                kind: activeFocus && Metrics.keyboardFocusActive ? "primary" : LiveTv.favoritesOnly ? "current" :
                                                                                                      "secondary"
                iconName: "favorite"
                text: qsTr("Favourites")
                Accessible.checkable: true
                Accessible.checked: LiveTv.favoritesOnly
                onClicked: LiveTv.favoritesOnly = !LiveTv.favoritesOnly
            }
            Item {
                visible: !root.compactHeader
                Layout.row: 0
                Layout.column: 4
                Layout.fillWidth: true
                Layout.minimumWidth: 0
            }
            ActionButton {
                id: sourceButton
                objectName: "liveTvSource"
                visible: root.accountChoices.length > 1
                minimumWidth: 0
                Layout.row: root.compactHeader ? (root.compactButtonsSingleLine ? 0 : 3) : 0
                Layout.column: root.compactHeader ? (root.compactButtonsSingleLine ? Math.max(0, headerLayout.columns
                                                                                              - 1) : 0) : 5
                Layout.columnSpan: root.compactHeader && !root.compactButtonsSingleLine ? 2 : 1
                Layout.fillWidth: root.compactHeader && !root.compactButtonsSingleLine
                Layout.alignment: root.compactHeader && !root.compactButtonsSingleLine ? Qt.AlignVCenter : (
                                                                                             Qt.AlignRight
                                                                                             | Qt.AlignVCenter)
                Layout.minimumWidth: 0
                Layout.preferredWidth: root.compactHeader ? implicitWidth : Math.max(Metrics.scaled(132), implicitWidth)
                Layout.maximumWidth: root.compactHeader && root.compactButtonsSingleLine ? Math.round(
                                                                                               headerLayout.width
                                                                                               * 0.52) : -1
                iconName: "dns"
                text: root.accountIndex >= 0 ? String(root.accountChoices[root.accountIndex].server
                                                      || root.accountChoices[root.accountIndex].name) : ""
                Accessible.name: qsTr("Live TV account: %1").arg(text)
                onClicked: root.nextAccount()
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumWidth: 0
            Layout.minimumHeight: 0
            Layout.preferredHeight: 0

            EmptyPlaceholder {
                id: liveTvErrorPlaceholder
                objectName: "liveTvErrorPlaceholder"
                visible: root.showingLoadError
                anchors.centerIn: parent
                width: Math.min(parent.width - 2 * Metrics.pageMarginPx, Metrics.scaled(480))
                error: true
                title: qsTr("Couldn’t load Live TV")
                detail: root.loadErrorText
                actionText: qsTr("Try again")
                actionObjectName: "liveTvRetryButton"
                onActionTriggered: LiveTv.refresh()
            }

            SecondaryText {
                objectName: "liveTvEmpty"
                visible: LiveTv.channels.count === 0 && !LiveTv.loading && !LiveTv.loadFailed
                anchors.centerIn: parent
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                font.pixelSize: Metrics.bodySizePx
                text: LiveTv.favoritesOnly ? qsTr("No favourite channels yet.") : qsTr(
                                                 "Your provider sent no channels. Refresh to try again.")
            }

            BusySpinner {
                anchors.centerIn: parent
                running: LiveTv.loading && LiveTv.channels.count === 0
                visible: running
            }

            LiveTvGuide {
                id: guide
                anchors.fill: parent
                visible: root.tab === "guide" && LiveTv.channels.count > 0
                channels: LiveTv.channels
                guideModel: LiveTv.guide
                menuChannel: root.menuChannel
                onChannelMenuRequested: (index, anchor) => root.openChannelMenu(index, anchor)
                onEscapeUp: InputKeys.focus(guideTab)
                onProgrammeRequested: (programme, channel) => {
                    LiveTv.cancelNumber()
                    sheet.open(programme, channel)
                }
            }

            NavGrid {
                id: channelList
                ReaderView {
                    id: reader
                    content: channelList.contentItem
                }
                objectName: "liveTvChannelList"
                // Open phones and tablets have room for two.
                readonly property int columns: Metrics.mobileLayout && !root.compactLane ? 2 : 1
                readonly property real gap: columns > 1 ? Metrics.scaled(12) : 0
                anchors.fill: parent
                // Every cell ends in a gap; the last one lies outside.
                anchors.rightMargin: -gap
                cellWidth: Math.floor(width / columns)
                cellHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(72)) + Metrics.scaled(6)
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                visible: root.tab === "channels" && count > 0
                focus: false
                activeFocusOnTab: count > 0
                model: LiveTv.channels
                Accessible.name: qsTr("Channels")

                // The lineup's airing is a snapshot. Ask the guide for just
                // the channels on screen, without resetting the lineup.
                property real nowMs: Date.now()
                readonly property real slotStart: guide.alignToHalfHour(nowMs)
                function requestAirings() {
                    if (!visible || cellHeight <= 0 || height <= 0)
                        return
                    const top = Math.max(0, contentY - originY)
                    const first = Math.floor(top / cellHeight) * cellHeight
                    const end = Math.ceil((top + height) / cellHeight) * cellHeight
                    LiveTv.guide.showViewport(first * columns, (end - first) * columns, cellHeight, 0, slotStart,
                                              slotStart + guide.halfHourMs)
                }
                onVisibleChanged: if (visible)
                                      Qt.callLater(requestAirings)
                onSlotStartChanged: Qt.callLater(requestAirings)
                onContentYChanged: Qt.callLater(requestAirings)
                onHeightChanged: Qt.callLater(requestAirings)
                onCellHeightChanged: Qt.callLater(requestAirings)
                onColumnsChanged: Qt.callLater(requestAirings)
                onCountChanged: {
                    Qt.callLater(requestAirings)
                    if (root.pendingChannel)
                        Qt.callLater(root.positionChannel)
                }
                Timer {
                    objectName: "channelClock"
                    running: channelList.visible
                    repeat: true
                    triggeredOnStart: true
                    interval: 30000
                    onTriggered: channelList.nowMs = Date.now()
                }

                FastWheelHandler {
                    flickable: channelList
                }

                delegate: Item {
                    id: channelRow
                    required property int index
                    required property var item
                    readonly property alias names: names
                    Accessible.role: Accessible.ListItem
                    Accessible.name: !reader.active ? "" : [item.channelNumber, item.title, airingTitle, item.favorite ? qsTr(
                                                                                                                             "Favorite") :
                                                                                                                         ""].filter(
                                                          Boolean).join(" · ")
                    Accessible.focusable: true
                    Accessible.focused: chosen
                    Accessible.onPressAction: play()
                    function play() {
                        channelList.currentIndex = index
                        LiveTv.playChannel(index)
                    }
                    readonly property bool chosen: GridView.isCurrentItem && channelList.activeFocus
                    readonly property var airing: {
                        if (item.airingTitle && (!item.airingEndMs || item.airingEndMs > channelList.nowMs))
                            return null
                        // Re-read when the guide block arrives.
                        return channelList.visible && guide.guideRevision >= 0 ? LiveTv.guide.programmeAt(index,
                                                                                                          channelList.nowMs) :
                                                                                 ({})
                    }
                    readonly property string airingTitle: String((airing ? airing.title : item.airingTitle) || "")
                    readonly property real progress: {
                        const start = Number((airing ? airing.startMs : item.airingStartMs) || 0)
                        const end = Number((airing ? airing.endMs : item.airingEndMs) || 0)
                        return end > start ? Math.max(0, Math.min(1, (channelList.nowMs - start) / (end - start))) : 0
                    }

                    width: channelList.cellWidth - channelList.gap
                    height: channelList.cellHeight - Metrics.scaled(6)

                    Surface {
                        objectName: "channelRowSurface"
                        anchors.fill: parent
                        baseColor: Theme.bgPanel
                        focused: channelRow.chosen || root.menuChannel === channelRow.item.movieId
                        hovered: rowHover.hovered && Metrics.pointerActive
                    }
                    HoverHandler {
                        id: rowHover
                    }
                    TapHandler {
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        longPressThreshold: Metrics.longPressSeconds
                        onLongPressed: channelRow.menu()
                        onTapped: (point, button) => button === Qt.RightButton ? channelRow.menu() : channelRow.play()
                    }
                    function menu() {
                        channelList.currentIndex = index
                        root.openChannelMenu(index, names)
                    }

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: root.compactLane ? Metrics.scaled(10) : Metrics.scaled(16)
                        anchors.rightMargin: root.compactLane ? Metrics.scaled(10) : Metrics.scaled(16)
                        spacing: root.compactLane ? Metrics.scaled(10) : Metrics.scaled(16)

                        AppText {
                            Layout.preferredWidth: root.compactLane ? Metrics.scaled(42) : Metrics.scaled(64)
                            Layout.minimumWidth: 0
                            text: String(channelRow.item.channelNumber || "")
                            font.pixelSize: Metrics.scaled(20)
                            font.weight: Font.DemiBold
                            horizontalAlignment: Text.AlignRight
                            elide: Text.ElideRight
                        }
                        ImageCard {
                            decorative: true
                            Layout.preferredWidth: root.compactLane ? Metrics.scaled(44) : Metrics.scaled(56)
                            Layout.preferredHeight: root.compactLane ? Metrics.scaled(44) : Metrics.scaled(56)
                            imageUrl: Art.url(channelRow.item, "square", Metrics.scaled(112))
                            fallbackIcon: "tv"
                            fillMode: Image.PreserveAspectFit
                            bordered: false
                        }
                        ColumnLayout {
                            id: names
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            spacing: Metrics.scaled(2)
                            AppText {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: String(channelRow.item.title || "")
                                font.pixelSize: Metrics.bodySizePx
                                maximumLineCount: 1
                                elide: Text.ElideRight
                            }
                            SecondaryText {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                text: channelRow.airingTitle
                                visible: text.length > 0
                                font.pixelSize: Metrics.metaSizePx
                                wrapMode: channelList.columns > 1 ? Text.Wrap : Text.NoWrap
                                maximumLineCount: channelList.columns
                                elide: Text.ElideRight
                            }
                            Rectangle {
                                objectName: "liveTvChannelProgress"
                                Layout.fillWidth: true
                                Layout.preferredHeight: Metrics.scaled(3)
                                visible: channelRow.progress > 0
                                color: Theme.borderStrong
                                Rectangle {
                                    width: parent.width * channelRow.progress
                                    height: parent.height
                                    color: Theme.accent
                                }
                            }
                        }
                        Item {
                            visible: channelList.columns === 1 || Boolean(channelRow.item.favorite)
                            Layout.preferredWidth: Metrics.iconSizePx
                            Layout.preferredHeight: Metrics.iconSizePx
                            MaterialIcon {
                                anchors.centerIn: parent
                                visible: Boolean(channelRow.item.favorite)
                                name: "favorite"
                                iconColor: Theme.textMuted
                                iconSize: Metrics.iconSizePx
                            }
                        }
                    }
                }
            }
        }
    }

    Timer {
        id: missing
        property string message
        interval: 4000
    }

    Rectangle {
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: Metrics.pageMarginPx
        visible: Boolean(LiveTv.pendingNumber) || missing.running
        color: Theme.floatingPanel
        radius: Theme.radiusLarge
        border.color: Theme.border
        width: numberLabel.implicitWidth + Metrics.scaled(28)
        height: numberLabel.implicitHeight + Metrics.scaled(24)
        AppText {
            id: numberLabel
            objectName: "guideNumber"
            anchors.centerIn: parent
            horizontalAlignment: Text.AlignHCenter
            text: LiveTv.pendingNumber ? LiveTv.pendingNumber + "–" + (LiveTv.waitingForChannels ? "\n" + qsTr(
                                                                                                       "Loading channels…") :
                                                                                                   "") : missing.message
            font.pixelSize: Metrics.scaled(22)
            font.weight: Font.DemiBold
            color: LiveTv.pendingNumber ? Theme.accent : Theme.textPrimary
        }
    }

    LiveTvProgrammeSheet {
        id: sheet
        guide: guide
    }
}
