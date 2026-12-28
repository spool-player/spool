pragma ComponentBehavior: Bound

import QtQuick
import "../theme"
import "../primitives"
import "DownloadStatus.js" as DownloadStatus

// What can be done with one title of the Downloads list, on a phone.
PopupMenuPanel {
    id: root
    openHeight: heading.height + list.contentHeight + Metrics.scaled(32)
    scroller: list

    property string title: ""
    // Names from DownloadStatus.offers, joined: bytes arriving under the finger
    // then leave the rows alone.
    property string offered: ""
    readonly property var entries: offered.split(",").filter(Boolean).map(name => Object.assign({
                                                                                                    "name": name
                                                                                                }, DownloadStatus.actionInfo(
                                                                                                    name)))
    signal chosen(string action)

    function routeKey(key, phase, repeat) {
        return list.routeKey(key, phase, repeat) || InputKeys.isAccept(key)
    }
    function activate() {
        list.activate()
    }
    Component.onCompleted: {
        open = true
        InputKeys.focus(list)
    }

    AppText {
        id: heading
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: Metrics.scaled(22)
        text: root.title
        font.pixelSize: Metrics.bodySizePx + Metrics.scaled(2)
        font.weight: Font.DemiBold
        wrapMode: Text.Wrap
        maximumLineCount: 2
        elide: Text.ElideRight
    }

    MenuListView {
        id: list
        objectName: "downloadActions"
        anchors.fill: parent
        anchors.margins: Metrics.scaled(12)
        anchors.topMargin: heading.height + Metrics.scaled(12)
        model: root.entries
        entryProvider: index => root.entries[index]
        onAccepted: index => root.chosen(root.entries[index].name)
        onDismissed: root.sheetDismissed()
        delegate: MenuRow {
            required property int index
            required property var modelData
            width: list.width
            label: modelData.label
            iconName: modelData.icon
            destructive: modelData.name === "delete"
            highlighted: ListView.isCurrentItem && list.activeFocus
            onActivated: root.chosen(modelData.name)
        }
    }
}
