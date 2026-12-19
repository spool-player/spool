pragma ComponentBehavior: Bound

import QtQuick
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
    property string tab: shell && shell.routeArgs && shell.routeArgs.tab === "channels" ? "channels" : "guide"
    readonly property var accountChoices: LiveTv.accounts || []
    readonly property int accountIndex: accountChoices.findIndex(account => account.id === LiveTv.accountId)
    readonly property var headerButtons: [guideTab, channelsTab, favoritesButton].concat(accountChoices.length > 1
                                                                                         ? [sourceButton] : [])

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

    function activate() {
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
        return false
    }

    function routeKey(key, phase, repeat) {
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
        if (key === Qt.Key_Up && channelList.currentIndex <= 0)
            InputKeys.focus(channelsTab)
        else if (key === Qt.Key_Up || key === Qt.Key_Down)
            channelList.moveSelection(key === Qt.Key_Up ? -1 : 1)
        return true
    }

    Component.onCompleted: {
        const accountId = shell && shell.routeArgs ? String(shell.routeArgs.accountId || "") : ""
        if (accountId.length > 0)
            LiveTv.accountId = accountId
        LiveTv.refresh()
    }
    onActiveFocusChanged: if (activeFocus)
                              focusEntry()

    Connections {
        target: ProviderCapabilities
        function onChanged() {
            LiveTv.refresh()
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.leftMargin: Metrics.pageMarginPx
        anchors.rightMargin: Metrics.pageMarginPx
        anchors.topMargin: Metrics.scaled(16)
        anchors.bottomMargin: Metrics.scaled(12)
        spacing: Metrics.scaled(12)

        RowLayout {
            Layout.fillWidth: true
            spacing: Metrics.scaled(8)

            AppText {
                text: qsTr("Live TV")
                font.pixelSize: Metrics.titleSizePx
                font.weight: Font.DemiBold
                Accessible.role: Accessible.Heading
                Layout.rightMargin: Metrics.scaled(16)
            }
            ActionButton {
                id: guideTab
                objectName: "liveTvGuideTab"
                kind: root.tab === "guide" ? "primary" : "secondary"
                text: qsTr("Guide")
                Accessible.checkable: true
                Accessible.checked: root.tab === "guide"
                onClicked: root.tab = "guide"
            }
            ActionButton {
                id: channelsTab
                objectName: "liveTvChannelsTab"
                kind: root.tab === "channels" ? "primary" : "secondary"
                text: qsTr("Channels")
                Accessible.checkable: true
                Accessible.checked: root.tab === "channels"
                onClicked: root.tab = "channels"
            }
            ActionButton {
                id: favoritesButton
                objectName: "liveTvFavorites"
                kind: LiveTv.favoritesOnly ? "primary" : "secondary"
                iconName: "favorite"
                text: qsTr("Favourites")
                Accessible.checkable: true
                Accessible.checked: LiveTv.favoritesOnly
                onClicked: LiveTv.favoritesOnly = !LiveTv.favoritesOnly
            }
            Item {
                Layout.fillWidth: true
            }
            ActionButton {
                id: sourceButton
                objectName: "liveTvSource"
                visible: root.accountChoices.length > 1
                iconName: "dns"
                text: root.accountIndex >= 0 ? String(root.accountChoices[root.accountIndex].server
                                                      || root.accountChoices[root.accountIndex].name) : ""
                Accessible.name: qsTr("Live TV source: %1").arg(text)
                onClicked: root.nextAccount()
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            EmptyPlaceholder {
                id: liveTvErrorPlaceholder
                objectName: "liveTvErrorPlaceholder"
                visible: root.showingLoadError
                anchors.centerIn: parent
                width: Math.min(parent.width - 2 * Metrics.pageMarginPx, Metrics.scaled(480))
                error: true
                title: qsTr("Couldn't load Live TV")
                detail: String(LiveTv.loadError || "")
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
                text: LiveTv.favoritesOnly ? qsTr("No favourite channels yet.") : qsTr("No channels to show.")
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
                onEscapeUp: InputKeys.focus(guideTab)
            }

            MenuListView {
                id: channelList
                objectName: "liveTvChannelList"
                anchors.fill: parent
                visible: root.tab === "channels" && count > 0
                focus: false
                activeFocusOnTab: count > 0
                dismissOnBack: false
                dismissOnHorizontal: false
                model: LiveTv.channels
                spacing: Metrics.scaled(6)
                Accessible.name: qsTr("Channels")

                delegate: Item {
                    id: channelRow
                    required property int index
                    required property var item
                    readonly property bool chosen: ListView.isCurrentItem && channelList.activeFocus
                    readonly property real progress: {
                        const start = Number(item.airingStartMs || 0)
                        const end = Number(item.airingEndMs || 0)
                        return end > start ? Math.max(0, Math.min(1, (Date.now() - start) / (end - start))) : 0
                    }

                    width: channelList.width
                    height: Metrics.scaled(72)

                    Surface {
                        anchors.fill: parent
                        baseColor: Theme.bgPanel
                        focused: channelRow.chosen
                        hovered: rowHover.hovered && Metrics.pointerActive
                    }
                    HoverHandler {
                        id: rowHover
                    }
                    TapHandler {
                        onTapped: {
                            channelList.currentIndex = channelRow.index
                            LiveTv.playChannel(channelRow.index)
                        }
                    }

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: Metrics.scaled(16)
                        anchors.rightMargin: Metrics.scaled(16)
                        spacing: Metrics.scaled(16)

                        AppText {
                            Layout.preferredWidth: Metrics.scaled(64)
                            text: String(channelRow.item.channelNumber || "")
                            font.pixelSize: Metrics.scaled(20)
                            font.weight: Font.DemiBold
                            horizontalAlignment: Text.AlignRight
                        }
                        ImageCard {
                            Layout.preferredWidth: Metrics.scaled(56)
                            Layout.preferredHeight: Metrics.scaled(56)
                            imageUrl: Art.url(channelRow.item, "square", Metrics.scaled(112))
                            fallbackIcon: "tv"
                            fillMode: Image.PreserveAspectFit
                            bordered: false
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: Metrics.scaled(2)
                            AppText {
                                Layout.fillWidth: true
                                text: String(channelRow.item.title || "")
                                font.pixelSize: Metrics.bodySizePx
                                elide: Text.ElideRight
                            }
                            SecondaryText {
                                Layout.fillWidth: true
                                text: String(channelRow.item.airingTitle || "")
                                visible: text.length > 0
                                font.pixelSize: Metrics.metaSizePx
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
}
