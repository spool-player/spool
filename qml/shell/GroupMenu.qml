pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

// The top bar's watch-together menu. In a group it shows who is in it, the
// group's repeat and shuffle, whether the group waits for this device, and a
// way out; otherwise the groups every account can see, and a way to start one.
FocusScope {
    id: menu
    objectName: "groupMenu"

    property bool menuOpen: false
    property var entries: []
    property int currentIndex: 0
    // The host bounds the menu to its viewport: 0 means natural height.
    property real maximumHeight: 0
    signal requestClose

    visible: menuOpen
    readonly property real preferredMenuHeight: maximumHeight > 0 ? Math.min(panel.implicitHeight, maximumHeight) :
                                                                    panel.implicitHeight
    implicitHeight: panel.implicitHeight
    height: preferredMenuHeight

    readonly property var groupSettings: ["repeat", "shuffle", "ignoreWait"]
    readonly property var nextRepeatMode: ({
                                               "RepeatNone": "RepeatAll",
                                               "RepeatAll": "RepeatOne",
                                               "RepeatOne": "RepeatNone"
                                           })

    function isActionable(entry) {
        return entry && (entry.kind === "join" || entry.kind === "create" || entry.kind === "leave" || groupSettings.indexOf(
                             entry.kind) >= 0)
    }

    function firstActionable(list) {
        for (let i = 0; i < list.length; ++i)
            if (isActionable(list[i]))
                return i
        return 0
    }

    function people(count) {
        return qsTr("%n people", "", count)
    }

    function buildEntries() {
        const out = []
        if (Group.enabled) {
            const parts = [people(Group.participantCount)]
            if (Group.groupState.length > 0)
                parts.push(Group.groupState)
            if (Group.pingMs > 0)
                parts.push(Math.round(Group.pingMs) + " ms")
            out.push({
                         kind: "current",
                         label: Group.currentGroupName,
                         sub: parts.join(" · "),
                         icon: "groups"
                     })
            const names = Group.participants.join(", ")
            if (names.length > 0)
                out.push({
                             kind: "info",
                             label: names,
                             sub: "",
                             icon: "person"
                         })
            out.push({
                         kind: "repeat",
                         label: qsTr("Repeat"),
                         sub: Group.repeatMode === "RepeatAll" ? qsTr("Queue") : Group.repeatMode === "RepeatOne" ? qsTr(
                                                                                                                        "Current item") :
                                                                                                                    qsTr("Off"),
                         icon: Group.repeatMode === "RepeatOne" ? "repeat_one" : "repeat"
                     }, {
                         kind: "shuffle",
                         label: qsTr("Shuffle"),
                         sub: "",
                         icon: "shuffle",
                         checked: Group.shuffled
                     }, {
                         kind: "ignoreWait",
                         label: qsTr("Don’t wait for me"),
                         sub: Group.ignoreWait ? qsTr("The group keeps playing while this device buffers") : qsTr(
                                                     "The group pauses while this device buffers"),
                         icon: "hourglass_empty",
                         checked: Group.ignoreWait
                     })
            out.push({
                         kind: "leave",
                         label: qsTr("Leave"),
                         sub: "",
                         icon: "logout"
                     })
            return out
        }
        const accounts = Providers.accounts.filter(source => source.running && source.enabled
                                                             && source.capabilities.groupPlayback)

        const groups = Group.groups || []
        for (const group of groups) {
            const participants = group.participants || []
            const names = participants.filter(name => name.trim()).join(", ")
            out.push({
                         kind: "join",
                         groupId: group.id,
                         label: group.name || qsTr("Group"),
                         sub: (names || people(participants.length)) + (accounts.length > 1 ? qsTr(" · via %1").arg(
                                                                                                  group.accountLabel) :
                                                                                              ""),
                         icon: "login"
                     })
        }
        if (groups.length === 0)
            out.push({
                         kind: "info",
                         label: Group.loadingGroups ? qsTr("Looking for groups…") : qsTr("No groups yet"),
                         sub: "",
                         icon: Group.loadingGroups ? "hourglass_empty" : "block"
                     })
        for (const source of accounts) {
            out.push({
                         kind: "create",
                         accountId: source.id,
                         groupName: qsTr("%1's group").arg(source.label || source.providerName),
                         label: qsTr("New group"),
                         sub: source.label ? source.label + " · " + source.providerName : source.providerName,
                         icon: "add"
                     })
        }
        return out
    }

    function openMenu() {
        Group.refreshGroups()
        entries = buildEntries()
        currentIndex = firstActionable(entries)
        menuOpen = true
        list.currentIndex = currentIndex
        InputKeys.focus(list)
        Qt.callLater(function () {
            if (!menuOpen)
                return
            list.currentIndex = currentIndex
            InputKeys.focus(list)
        })
    }

    function closeMenu() {
        menuOpen = false
    }

    function activateEntry(index) {
        const entry = entries[index]
        if (!entry)
            return
        // Group settings change in place; the menu stays open to show them.
        if (entry.kind === "repeat") {
            Group.requestRepeatMode(nextRepeatMode[Group.repeatMode] || "RepeatAll")
            return
        }
        if (entry.kind === "shuffle") {
            Group.requestShuffle(!Group.shuffled)
            return
        }
        if (entry.kind === "ignoreWait") {
            Group.setIgnoreWait(!Group.ignoreWait)
            return
        }
        if (entry.kind === "join")
            Group.joinGroup(entry.groupId)
        else if (entry.kind === "create")
            Group.createGroup(entry.accountId, entry.groupName)
        else if (entry.kind === "leave")
            Group.leaveGroup()
        else
            return
        requestClose()
    }

    function routeKey(key, phase, repeat) {
        return list.routeKey(key, phase, repeat)
    }

    function activate() {
        list.activate()
    }

    function back() {
        requestClose()
        return true
    }

    Connections {
        target: Group
        enabled: menu.menuOpen
        function onGroupsChanged() {
            menu.entries = menu.buildEntries()
            menu.currentIndex = Math.min(menu.currentIndex, Math.max(0, menu.entries.length - 1))
        }
        function onGroupChanged() {
            // Keep the row a group setting was just changed on.
            const kind = (menu.entries[menu.currentIndex] || {}).kind
            menu.entries = menu.buildEntries()
            const same = menu.entries[menu.currentIndex]
            if (!same || same.kind !== kind || !menu.isActionable(same))
                menu.currentIndex = menu.firstActionable(menu.entries)
        }
    }

    Surface {
        id: panel
        anchors.fill: parent
        implicitHeight: contentColumn.implicitHeight + Metrics.scaled(20)
        elevated: true
        baseColor: Theme.bgRaised
        clip: true

        PopupShield {}

        ColumnLayout {
            id: contentColumn
            anchors.fill: parent
            anchors.margins: Metrics.scaled(10)
            spacing: Metrics.scaled(6)

            AppText {
                Layout.fillWidth: true
                Layout.leftMargin: Metrics.scaled(4)
                text: qsTr("Watch together")
                color: Theme.textMuted
                font.pixelSize: Metrics.scaled(12)
                font.weight: Font.DemiBold
            }

            MenuListView {
                id: list
                objectName: "groupMenuList"
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.minimumHeight: 0
                Layout.preferredHeight: contentHeight > 0 ? contentHeight : menu.entries.length * Metrics.scaled(48)
                interactive: contentHeight > height
                model: menu.entries
                currentIndex: menu.currentIndex
                rowEnabled: function (entry, index) {
                    return menu.isActionable(menu.entries[index])
                }
                onCurrentIndexChanged: menu.currentIndex = currentIndex
                onDismissed: menu.requestClose()
                onAccepted: index => menu.activateEntry(index)

                delegate: MenuRow {
                    required property int index
                    required property var modelData
                    width: list.width
                    label: modelData.label || ""
                    detail: modelData.sub || ""
                    iconName: modelData.icon || ""
                    actionable: menu.isActionable(modelData)
                    highlighted: ListView.isCurrentItem && list.activeFocus
                    checked: modelData.checked === true
                    checkIconName: modelData.checked === undefined ? "" : "done"
                    onHovered: list.currentIndex = index
                    onActivated: menu.activateEntry(index)
                }
            }
        }
    }
}
