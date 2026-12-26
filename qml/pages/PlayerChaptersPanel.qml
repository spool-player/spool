pragma ComponentBehavior: Bound

import QtQuick
import Spool
import "../primitives"
import "../theme"

FocusScope {
    id: root
    objectName: "playerChaptersPanel"

    required property var overlay
    // A reset of the model can precede the session notification.
    property int currentRow: 0
    readonly property var chapters: overlay.hasPlayer ? overlay.player.chapters : []
    readonly property real panelWidth: {
        const available = parent ? parent.width : 0
        return Metrics.lane(available) === "compact" ? available : Math.min(Math.round(available * 0.42), Metrics.scaled(
                                                                                430))
    }
    readonly property alias room: panelSurface.room
    readonly property real occupiedWidth: visible ? Math.min(width, Math.max(0, width - panelSurface.x)) : 0

    signal dismissed

    function focusRow(index) {
        list.currentIndex = list.count > 0 ? Math.max(0, Math.min(index, list.count - 1)) : -1
        InputKeys.focus(list)
    }

    function activate() {
        if (list.currentIndex < 0 || list.currentIndex >= chapters.length)
            return
        // The overlay routes this through group playback when appropriate.
        overlay.seekTo(chapters[list.currentIndex].start)
        dismissed()
    }

    function back() {
        dismissed()
        return true
    }

    function routeKey(key, phase, repeat) {
        if (InputKeys.isBack(key) || key === Qt.Key_Left)
            return phase === "release" || repeat || back()
        if (phase === "release")
            return true
        return list.routeKey(key, phase, repeat)
    }

    transform: Translate {
        y: panelSurface.slide
    }

    PlayerPanelSurface {
        id: panelSurface
        objectName: "chaptersPanelSurface"
        panel: root
        dimmed: !root.overlay.fitsVideo
        content: list
        contentHeight: heading.height + list.anchors.topMargin + list.contentHeight
        onDismissed: root.dismissed()
    }

    PanelHeader {
        id: heading
        anchors.top: parent.top
        anchors.left: list.left
        anchors.right: list.right
        anchors.topMargin: panelSurface.topInset
        title: qsTr("Chapters")
        closeVisible: !Platform.isTV
        closeName: qsTr("Close chapters")
        onClosed: root.dismissed()
    }

    MenuListView {
        id: list
        objectName: "chapterList"
        width: Math.max(0, Math.min(root.panelWidth, root.width - panelSurface.leftInset - panelSurface.rightInset))
        anchors.top: heading.bottom
        anchors.bottom: parent.bottom
        anchors.right: parent.right
        anchors.topMargin: Metrics.scaled(12)
        anchors.bottomMargin: panelSurface.bottomInset
        anchors.rightMargin: panelSurface.rightInset
        dismissOnBack: false
        dismissOnHorizontal: false
        model: root.chapters
        onCurrentIndexChanged: if (currentIndex >= 0)
                                   root.currentRow = currentIndex
        onAccepted: root.activate()

        delegate: MenuRow {
            required property int index
            required property var modelData
            objectName: "chapterRow" + index
            width: ListView.view.width
            label: modelData.title
            detail: root.overlay.formatClock(modelData.start)
            checked: root.overlay.hasPlayer && root.overlay.player.currentChapter === index
            highlighted: list.activeFocus && list.currentIndex === index
            onActivated: {
                list.currentIndex = index
                root.activate()
            }
        }
    }
}
