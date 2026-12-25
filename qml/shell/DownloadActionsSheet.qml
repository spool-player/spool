pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "DownloadStatus.js" as DownloadStatus

// What can be done with one title of the Downloads list, on a phone.
OverlayDialog {
    id: root
    sheet: true
    padding: 12

    property string title: ""
    // Names from DownloadStatus.offers, joined: bytes arriving under the finger
    // then leave the rows alone.
    property string offered: ""
    readonly property var entries: offered.split(",").filter(Boolean).map(name => Object.assign({
                                                                                                    "name": name
                                                                                                }, DownloadStatus.actions[name]))
    signal chosen(string action)

    function routeKey(key, phase, repeat) {
        return list.routeKey(key, phase, repeat) || InputKeys.isAccept(key)
    }
    function activate() {
        list.activate()
    }
    function back() {
        dismissed()
        return true
    }

    AppText {
        Layout.fillWidth: true
        Layout.leftMargin: Metrics.scaled(10)
        Layout.rightMargin: Metrics.scaled(10)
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
        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.preferredHeight: contentHeight
        model: root.entries
        entryProvider: index => root.entries[index]
        onAccepted: index => root.chosen(root.entries[index].name)
        onDismissed: root.dismissed()
        delegate: MenuRow {
            required property int index
            required property var modelData
            width: list.width
            label: modelData.label
            iconName: modelData.icon
            highlighted: ListView.isCurrentItem && list.activeFocus && Metrics.keyboardFocusActive
            Accessible.role: Accessible.MenuItem
            Accessible.name: label
            Accessible.onPressAction: activated()
            onActivated: root.chosen(modelData.name)
        }
    }
}
