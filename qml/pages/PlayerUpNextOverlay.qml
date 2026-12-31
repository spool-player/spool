pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Templates as T
import "../theme"
import "../primitives"

Rectangle {
    id: root

    required property string episodeTitle
    required property string episodeCode
    required property string artworkUrl
    required property int remainingSeconds
    required property real progress
    required property bool hasCredits
    property bool canBrowse: false
    property bool navigationFocused: false
    property real uiScale: 1
    property int actionIndex: 0
    readonly property bool stacked: width < dp(356)

    signal playNowRequested
    signal watchCreditsRequested
    signal browseRequested
    signal dismissed

    implicitWidth: dp(412)
    implicitHeight: content.implicitHeight + 2 * inset
    readonly property int inset: dp(14)
    visible: remainingSeconds > 0
    enabled: visible
    radius: Theme.radiusPanel
    color: Qt.alpha(Theme.bgPanel, 0.97)
    border.width: 1
    border.color: Theme.borderStrong

    function dp(value) {
        return Math.round(value * uiScale)
    }

    function activate() {
        if (!enabled)
            return
        if (actionIndex === 0)
            playNowRequested()
        else if (actionIndex === 1)
            watchCreditsRequested()
        else if (actionIndex === 3)
            browseRequested()
        else
            dismissed()
    }

    // The player routes remote keys through its input shield and paints the
    // selected action here, just as it does for its transport controls.
    function routeKey(key, phase, repeat) {
        if (!enabled)
            return false
        const tab = key === Qt.Key_Tab || key === Qt.Key_Backtab
        const last = canBrowse ? 3 : 2
        // "Find something else" lies below the others.
        if (!stacked && canBrowse && InputKeys.isVertical(key) && (key === Qt.Key_Down) === (actionIndex < 3)) {
            if (phase === "release" && !repeat)
                actionIndex = key === Qt.Key_Down ? 3 : 0
            return true
        }
        if (!stacked && actionIndex === 3 && InputKeys.isHorizontal(key))
            return true
        const axis = stacked ? InputKeys.isVertical(key) : InputKeys.isHorizontal(key)
        if (!tab && !axis)
            return false
        const backwards = key === Qt.Key_Left || key === Qt.Key_Up || key === Qt.Key_Backtab
        const step = backwards ? -1 : 1
        let next = actionIndex + step
        if (next === 1 && !hasCredits)
            next += step
        if (stacked && !tab && (next < 0 || next > last))
            return false
        if (phase === "release" && !repeat)
            actionIndex = tab ? (next + last + 1) % (last + 1) : Math.max(0, Math.min(stacked ? last : 2, next))
        return true
    }

    onVisibleChanged: if (!visible)
                          actionIndex = 0
    onCanBrowseChanged: if (!canBrowse && actionIndex === 3)
                            actionIndex = 0
    onHasCreditsChanged: if (!hasCredits && actionIndex === 1)
                             actionIndex = 0

    ColumnLayout {
        id: content
        anchors.fill: parent
        anchors.margins: root.inset
        spacing: root.dp(10)

        RowLayout {
            Layout.fillWidth: true
            spacing: root.dp(12)

            ImageCard {
                objectName: "upNextArtwork"
                Layout.preferredWidth: root.dp(112)
                Layout.preferredHeight: root.dp(63)
                imageUrl: root.artworkUrl
                artworkEnabled: root.visible
                fallbackIcon: "tv"
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: root.dp(3)

                AppText {
                    Layout.fillWidth: true
                    text: qsTr("Next Up")
                    color: Theme.textSecondary
                    font.pixelSize: root.dp(14)
                    font.weight: Font.DemiBold
                }
                AppText {
                    objectName: "upNextTitle"
                    Layout.fillWidth: true
                    text: root.episodeTitle
                    font.pixelSize: root.dp(20)
                    font.weight: Font.DemiBold
                    elide: Text.ElideRight
                }
                AppText {
                    objectName: "upNextEpisodeCode"
                    visible: text.length > 0
                    text: root.episodeCode
                    color: Theme.textSecondary
                    font.pixelSize: root.dp(14)
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: root.dp(8)

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: root.dp(4)
                radius: height / 2
                color: Theme.bgRaised

                Rectangle {
                    objectName: "upNextProgress"
                    width: parent.width * root.progress
                    height: parent.height
                    radius: height / 2
                    color: Theme.accent
                }
            }

            AppText {
                objectName: "upNextTime"
                text: qsTr("In %1 s").arg(root.remainingSeconds)
                color: Theme.textSecondary
                font.pixelSize: root.dp(14)
            }
        }

        GridLayout {
            Layout.fillWidth: true
            columns: root.stacked ? 1 : root.hasCredits ? 3 : 2
            columnSpacing: root.dp(6)
            rowSpacing: root.dp(6)

            UpNextAction {
                objectName: "upNextPlayNow"
                index: 0
                primary: true
                text: qsTr("Play now")
                onClicked: root.playNowRequested()
            }
            UpNextAction {
                objectName: "upNextWatchCredits"
                index: 1
                visible: root.hasCredits
                text: qsTr("Watch credits")
                onClicked: root.watchCreditsRequested()
            }
            UpNextAction {
                objectName: "upNextDismiss"
                index: 2
                text: qsTr("Dismiss")
                onClicked: root.dismissed()
            }
            UpNextAction {
                objectName: "upNextBrowse"
                index: 3
                visible: root.canBrowse
                Layout.columnSpan: parent.columns
                text: qsTr("Find something else")
                onClicked: root.browseRequested()
            }
        }
    }

    component UpNextAction: T.Button {
        id: action

        required property int index
        property bool primary: false
        readonly property bool selected: root.navigationFocused && Metrics.keyboardFocusActive && root.actionIndex
                                         === index

        implicitWidth: implicitContentWidth + leftPadding + rightPadding
        leftPadding: root.dp(9)
        rightPadding: leftPadding
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        Layout.preferredWidth: implicitWidth
        Layout.preferredHeight: Math.max(Metrics.touchTargetPx, root.dp(42))
        focusPolicy: Qt.NoFocus
        hoverEnabled: true
        Accessible.name: text
        Accessible.focusable: enabled
        Accessible.focused: selected
        Accessible.onPressAction: if (enabled)
                                      clicked()

        background: Rectangle {
            radius: Theme.radiusMedium
            color: action.primary ? (action.pressed ? Theme.accentDim : Theme.accent) : (action.pressed
                                                                                         || action.hovered
                                                                                         ? Theme.bgHover :
                                                                                           Theme.bgRaised)
            border.width: action.selected ? Theme.focusBorderWidth : 1
            border.color: action.selected ? Theme.textPrimary : action.hovered ? Theme.borderStrong : Theme.border
        }

        contentItem: AppText {
            text: action.text
            font.pixelSize: root.dp(15)
            font.weight: Font.DemiBold
            color: action.primary ? Theme.accentText : Theme.textPrimary
            elide: Text.ElideRight
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }
}
