pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

FocusScope {
    id: root

    required property LiveTvGuide guide
    property var programme: ({})
    property var channel: ({})
    property var details: ({})
    property bool failed: false
    property bool pending: false
    readonly property bool compact: !Metrics.laneAtLeast(width, "regular")
    readonly property bool airing: guide.airing(programme)
    readonly property string episode: {
        const season = programme.season >= 0 ? programme.season : details.seasonNumber || -1
        const number = programme.episode >= 0 ? programme.episode : details.episodeNumber
        const label = number > 0 ? (season >= 0 ? qsTr("S%1 E%2").arg(season).arg(number) : qsTr("Episode %1").arg(
                                                      number)) : ""
        const title = programme.episodeTitle || (details.seriesName && details.title !== programme.title ? details.title :
                                                                                                           "")
        return [label, title].filter(Boolean).join(" · ")
    }

    anchors.fill: parent
    objectName: "programmeSheet"
    visible: false

    function open(item, station) {
        programme = item
        channel = station
        details = ({})
        failed = false
        visible = true
        body.contentY = 0
        InputKeys.focus(airing ? watch : dismiss)
        pending = !item.overview || !item.thumbTag || !item.title
        if (pending)
            LiveTv.requestProgramme(item.id)
    }

    function close() {
        visible = false
        guide.focusGrid()
    }

    function cancel() {
        if (pending) {
            pending = false
            LiveTv.cancelProgramme()
        }
    }

    onVisibleChanged: {
        if (!visible) {
            // A cached route can be hidden by its loader and shown again.
            visible = false
            cancel()
            programme = ({})
            channel = ({})
            details = ({})
        }
    }
    Component.onDestruction: cancel()
    onAiringChanged: if (visible && !airing)
                         InputKeys.focus(dismiss)

    Connections {
        target: LiveTv
        enabled: root.pending
        function onProgrammeDetailsReady(item, failed) {
            root.pending = false
            root.failed = failed
            root.details = item
        }
    }

    function activate() {
        if (airing && watch.activeFocus)
            watch.clicked()
        else
            close()
    }

    function routeKey(key, phase) {
        if (!InputKeys.isDirection(key))
            return false
        if (phase === "press") {
            if (key === Qt.Key_Left && airing)
                InputKeys.focus(watch)
            else if (key === Qt.Key_Right)
                InputKeys.focus(dismiss)
            else if (key === Qt.Key_Up || key === Qt.Key_Down)
                body.contentY = Math.max(0, Math.min(body.contentHeight - body.height, body.contentY + (key
                                                                                                        === Qt.Key_Up ?
                                                                                                            -1 : 1) * body.height
                                                     * 0.8))
        }
        return true
    }

    Rectangle {
        anchors.fill: parent
        color: "#AA000000"
        MouseArea {
            anchors.fill: parent
            onClicked: root.close()
        }
    }

    Rectangle {
        id: panel
        readonly property int inset: Metrics.scaled(24)
        width: root.compact ? root.width : Math.min(root.width - inset * 2, Metrics.scaled(880))
        height: Math.min(root.height - inset, content.implicitHeight + inset * 2 + actions.height + inset)
        anchors.horizontalCenter: parent.horizontalCenter
        y: root.compact ? root.height - height : (root.height - height) / 2
        color: Theme.bgPanel
        radius: Theme.radiusPanel
        border.color: Theme.borderStrong

        Rectangle {
            objectName: "programmeSheetHandle"
            visible: root.compact
            anchors.horizontalCenter: parent.horizontalCenter
            y: Metrics.scaled(10)
            width: Metrics.scaled(36)
            height: Metrics.scaled(4)
            radius: height / 2
            color: Theme.borderStrong
        }

        MouseArea {
            anchors.fill: parent
        }

        Flickable {
            id: body
            anchors.fill: parent
            anchors.margins: panel.inset
            anchors.bottomMargin: actions.height + panel.inset * 2
            clip: true
            contentHeight: content.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            flickDeceleration: Metrics.flickDecelerationPx
            maximumFlickVelocity: Metrics.maximumFlickVelocityPx

            GridLayout {
                id: content
                width: body.width
                columns: root.compact ? 1 : 2
                columnSpacing: panel.inset
                rowSpacing: Metrics.scaled(14)

                ImageCard {
                    Layout.preferredWidth: root.compact ? body.width : Metrics.scaled(300)
                    Layout.preferredHeight: width * 9 / 16
                    Layout.alignment: Qt.AlignTop
                    imageUrl: !root.visible ? "" : Art.url(root.programme.thumbTag ? {
                                                                                         movieId: root.programme.id,
                                                                                         thumbTag: root.programme.thumbTag
                                                                                     } : root.details, "landscape",
                                                           Metrics.scaled(760))
                    visible: imageUrl.length > 0
                    fallbackIcon: "tv"
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    spacing: Metrics.scaled(10)
                    AppText {
                        objectName: "programmeTitle"
                        Layout.fillWidth: true
                        text: root.programme.title || root.details.title || ""
                        font.weight: Font.DemiBold
                        font.pixelSize: Metrics.titleSizePx
                        wrapMode: Text.Wrap
                        Accessible.role: Accessible.Heading
                    }
                    AppText {
                        Layout.fillWidth: true
                        text: root.episode
                        visible: text.length > 0
                        font.pixelSize: Metrics.scaled(22)
                        wrapMode: Text.Wrap
                    }
                    SecondaryText {
                        Layout.fillWidth: true
                        font.pixelSize: Metrics.scaled(19)
                        wrapMode: Text.Wrap
                        text: !root.programme.id ? "" : qsTr("%1  %2 · %3 · %4 – %5").arg(root.channel.channelNumber
                                                                                          || "").arg(root.channel.title
                                                                                                     || root.details.channelName
                                                                                                     || "").arg(
                                                       root.guide.dayLabel(root.programme.startMs)).arg(
                                                       root.guide.clockTime(root.programme.startMs)).arg(
                                                       root.guide.clockTime(root.programme.endMs))
                    }
                    AppText {
                        objectName: "programmeOverview"
                        lineHeight: 1.25
                        Layout.fillWidth: true
                        Layout.topMargin: Metrics.scaled(8)
                        font.pixelSize: Metrics.scaled(21)
                        wrapMode: Text.Wrap
                        text: root.programme.overview || root.details.overview || ""
                        visible: text.length > 0
                    }
                    SecondaryText {
                        objectName: "programmeError"
                        Layout.fillWidth: true
                        font.pixelSize: Metrics.scaled(19)
                        wrapMode: Text.Wrap
                        color: Theme.errorText
                        visible: root.failed
                        text: qsTr("Couldn't load more programme details.")
                    }
                    BusySpinner {
                        running: root.pending
                        visible: running
                    }
                }
            }
        }

        RowLayout {
            id: actions
            anchors.left: parent.left
            anchors.bottom: parent.bottom
            anchors.margins: panel.inset
            spacing: Metrics.scaled(12)
            ActionButton {
                id: watch
                objectName: "programmeWatch"
                minimumWidth: Math.min(Metrics.scaled(132), (panel.width - panel.inset * 2 - actions.spacing) / 2)
                visible: root.airing
                kind: "primary"
                text: qsTr("Watch")
                iconName: "play_arrow"
                onClicked: {
                    const id = root.channel.movieId
                    root.close()
                    LiveTv.playChannelId(id)
                }
            }
            ActionButton {
                id: dismiss
                minimumWidth: watch.minimumWidth
                text: qsTr("Close")
                onClicked: root.close()
            }
        }
    }
}
