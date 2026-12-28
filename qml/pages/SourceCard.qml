pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "SourceActions.js" as SourceActions

// One source on the Accounts list: what it is, who is watching, what needs
// doing, one labelled action and a More menu. Pressing the card does what the
// button says. With two or more people, a strip of them follows the card.
ColumnLayout {
    id: root

    required property var source
    property var update: null
    // Startup mode shows a waiting source's people at the full tile size.
    property bool startup: false
    property bool compact: false

    readonly property var status: SourceActions.statusOf(source)
    readonly property var primary: SourceActions.primaryAction(source, update)
    readonly property var issues: SourceActions.cardIssues(source)
    readonly property bool stripVisible: source.people.length >= 2 || (startup && source.waiting)
    readonly property bool canAdd: source.kind === "server" && source.profiles
    readonly property bool largeTiles: startup && source.waiting
    readonly property bool cardFocused: body.activeFocus && Metrics.keyboardFocusActive

    signal primaryRequested
    signal moreRequested(Item anchor)
    signal personRequested(var person, Item tile)
    signal personMenuRequested(var person, Item tile)
    signal addRequested(Item anchor)
    signal stopFocused(Item item)

    // The rows of focus stops this card adds to the page, top to bottom.
    function stopRows() {
        const rows = [[body, moreButton]]
        if (stripVisible) {
            const tiles = []
            for (let i = 0; i < people.count; ++i) {
                const tile = people.itemAt(i)
                if (tile)
                    tiles.push(tile)
            }
            if (addTile.visible)
                tiles.push(addTile)
            rows.push(tiles)
        }
        return rows
    }
    function tileFor(personKey) {
        for (let i = 0; i < people.count; ++i) {
            const tile = people.itemAt(i)
            if (tile && tile.personKey === personKey)
                return tile
        }
        return null
    }

    spacing: Metrics.scaled(10)

    Surface {
        id: body
        objectName: "sourceCard:" + root.source.key
        readonly property string focusKey: "card:" + root.source.key
        function activationKey() {
            return InputKeys.actionKey(SourceActions.settingsAccount(root.source), [root.primary.action,
                                                                                    root.primary.issue?.action,
                                                                                    root.primary.person?.key], enabled,
                                       focusKey)
        }
        Layout.fillWidth: true
        implicitHeight: cardLayout.implicitHeight + padding * 2
        readonly property int padding: Metrics.scaled(root.compact ? 14 : 18)
        focused: root.cardFocused
        hovered: cardHover.hovered && Metrics.pointerActive
        activeFocusOnTab: true
        onActiveFocusChanged: if (activeFocus)
                                  root.stopFocused(body)
        Accessible.role: Accessible.Button
        Accessible.name: [root.source.title, root.status.text, root.primary.label].join(", ")
        Accessible.description: [root.source.subtitle].concat(root.issues.map(issue => issue.summary)).concat(
            [Metrics.coarsePointer ? qsTr("Hold for more") : qsTr("Press Menu or hold for more")]).filter(part
                                                                                                          => part.length
                                                                                                             > 0).join(
            ". ")
        Accessible.focusable: true
        Accessible.focused: activeFocus
        Accessible.onPressAction: root.primaryRequested()

        // Under the content: buttons on the card take their own presses.
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            property string pressedKey
            onPressed: pressedKey = body.activationKey()
            onClicked: mouse => {
                if (pressedKey !== body.activationKey())
                    return
                InputKeys.focus(body)
                if (mouse.button === Qt.RightButton)
                    root.moreRequested(moreButton)
                else
                    root.primaryRequested()
            }
            onPressAndHold: {
                if (pressedKey !== body.activationKey())
                    return
                InputKeys.focus(body)
                root.moreRequested(moreButton)
            }
        }
        HoverHandler {
            id: cardHover
        }

        ColumnLayout {
            id: cardLayout
            x: body.padding
            y: body.padding
            width: body.width - body.padding * 2
            spacing: Metrics.scaled(12)

            RowLayout {
                Layout.fillWidth: true
                spacing: Metrics.scaled(14)

                ProviderIcon {
                    Layout.alignment: Qt.AlignTop
                    Layout.preferredWidth: Metrics.scaled(40)
                    Layout.preferredHeight: Metrics.scaled(40)
                    source: root.source.iconUrl
                    name: root.source.providerName
                    seed: root.source.moduleId
                    Accessible.ignored: true
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    spacing: Metrics.scaled(3)

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Metrics.scaled(14)
                        AppText {
                            objectName: "sourceTitle:" + root.source.key
                            Layout.fillWidth: true
                            text: root.source.title
                            font.pixelSize: Metrics.bodySizePx + Metrics.scaled(3)
                            font.weight: Font.DemiBold
                            elide: Text.ElideRight
                            maximumLineCount: 1
                            Accessible.ignored: true
                        }
                        // Ends against the primary button's fixed slot, so every
                        // card's status ends at the same x.
                        StatusLabel {
                            visible: !root.compact && !Metrics.mobileLayout
                            status: root.status
                            textName: visible ? "sourceStatus:" + root.source.key : ""
                            Layout.fillWidth: false
                            Layout.maximumWidth: Math.max(Metrics.scaled(120), cardLayout.width * 0.4)
                        }
                    }
                    SecondaryText {
                        objectName: "sourceSubtitle:" + root.source.key
                        Layout.fillWidth: true
                        visible: text.length > 0
                        text: root.source.subtitle
                        font.pixelSize: Metrics.metaSizePx
                        elide: Text.ElideRight
                        maximumLineCount: 1
                        Accessible.ignored: true
                    }
                    // Beside the title it would sit on the fold of an open phone.
                    StatusLabel {
                        visible: root.compact || Metrics.mobileLayout
                        status: root.status
                        textName: visible ? "sourceStatus:" + root.source.key : ""
                        Layout.fillWidth: true
                    }
                    Repeater {
                        model: root.issues
                        delegate: IssueLine {
                            required property var modelData
                            Layout.fillWidth: true
                            Layout.topMargin: Metrics.scaled(2)
                            issue: modelData
                            Accessible.ignored: true
                        }
                    }
                }

                ActionButton {
                    visible: !root.compact
                    objectName: visible ? "primaryButton:" + root.source.key : ""
                    Layout.alignment: Qt.AlignVCenter
                    Layout.preferredWidth: Metrics.scaled(184)
                    // The card is the focus stop; the button says what it does.
                    focusPolicy: Qt.NoFocus
                    kind: root.primary.action === "manage" ? "secondary" : "primary"
                    text: root.primary.label
                    function activationKey() {
                        return body.activationKey()
                    }
                    Accessible.ignored: true
                    onClicked: {
                        InputKeys.focus(body)
                        root.primaryRequested()
                    }
                }

                IconButton {
                    id: moreButton
                    objectName: "moreButton:" + root.source.key
                    readonly property string focusKey: "more:" + root.source.key
                    Layout.alignment: root.compact ? Qt.AlignTop : Qt.AlignVCenter
                    iconName: "more_vert"
                    accessibleName: qsTr("More for %1").arg(root.source.title)
                    onActiveFocusChanged: if (activeFocus)
                                              root.stopFocused(moreButton)
                    onClicked: root.moreRequested(moreButton)
                }
            }

            ActionButton {
                visible: root.compact
                objectName: visible ? "primaryButton:" + root.source.key : ""
                Layout.leftMargin: Metrics.scaled(54)
                focusPolicy: Qt.NoFocus
                kind: root.primary.action === "manage" ? "secondary" : "primary"
                text: root.primary.label
                Accessible.ignored: true
                onClicked: {
                    InputKeys.focus(body)
                    root.primaryRequested()
                }
            }
        }
    }

    component StatusLabel: RowLayout {
        id: label
        property var status: ({})
        property string textName: ""
        spacing: Metrics.scaled(6)
        Rectangle {
            visible: !label.status.busy
            Layout.preferredWidth: Metrics.scaled(8)
            Layout.preferredHeight: Metrics.scaled(8)
            radius: width / 2
            color: statusText.color
        }
        BusySpinner {
            visible: label.status.busy === true
            running: visible
            Layout.preferredWidth: Metrics.scaled(14)
            Layout.preferredHeight: Metrics.scaled(14)
        }
        AppText {
            id: statusText
            objectName: label.textName
            Layout.fillWidth: true
            text: String(label.status.text || "")
            color: label.status.tone === "accent" ? Theme.accent : label.status.tone === "error" ? Theme.errorText :
                                                                                                   Theme.textMuted

            font.pixelSize: Metrics.bodySizePx
            elide: Text.ElideRight
            maximumLineCount: 1
            Accessible.ignored: true
        }
    }

    Flow {
        id: strip
        visible: root.stripVisible
        Layout.fillWidth: true
        Layout.leftMargin: root.compact ? 0 : Metrics.scaled(72)
        spacing: Metrics.scaled(root.largeTiles ? 24 : 12)

        Repeater {
            id: people
            model: root.stripVisible ? root.source.people : []

            delegate: ProfileTile {
                id: tile
                required property var modelData
                readonly property string personKey: modelData.key
                readonly property string focusKey: "person:" + modelData.key
                objectName: "personTile:" + modelData.key
                // Rebuilt tiles must not take focus; the page decides.
                focus: false
                compact: !root.largeTiles
                tileSize: root.largeTiles ? Metrics.scaled(Metrics.laneAtLeast(root.width, "regular") ? 120 : 96) :
                                            Metrics.scaled(56)
                focused: activeFocus && Metrics.keyboardFocusActive
                username: modelData.label
                providerId: root.source.moduleId
                providerName: root.source.providerName
                providerIcon: root.source.iconUrl
                detail: modelData.state === "watching" && root.source.current === modelData ? qsTr("Watching") :
                                                                                              SourceActions.personStateLabel(
                                                                                                  modelData.state)
                detailColor: modelData.state === "failed" || modelData.state === "signIn" ? Theme.errorText :
                                                                                            modelData.state
                                                                                            === "watching"
                                                                                            ? Theme.accent :
                                                                                              Theme.textMuted
                badgeIcon: modelData.state === "locked" ? "lock" : modelData.state === "signIn" ? "key" :
                                                                                                  modelData.state
                                                                                                  === "failed"
                                                                                                  ? "error_outline" : ""
                // Unless the card above already says it.
                errorText: root.issues.some(issue => issue.summary === modelData.error) ? "" : modelData.error
                badgeAlert: modelData.state === "failed" || modelData.state === "signIn"
                busy: modelData.state === "opening" || modelData.state === "connecting" || modelData.state
                      === "removing"

                onActiveFocusChanged: if (activeFocus)
                                          root.stopFocused(tile)
                onAccepted: {
                    InputKeys.focus(tile)
                    root.personRequested(tile.modelData, tile)
                }
                onContextRequested: {
                    InputKeys.focus(tile)
                    root.personMenuRequested(tile.modelData, tile)
                }
            }
        }

        ProfileTile {
            id: addTile
            objectName: "addProfileTile:" + root.source.key
            readonly property string focusKey: "add:" + root.source.key
            visible: root.canAdd && root.stripVisible
            focus: false
            addTile: true
            compact: !root.largeTiles
            tileSize: root.largeTiles ? Metrics.scaled(Metrics.laneAtLeast(root.width, "regular") ? 120 : 96) : Metrics.scaled(
                                            56)

            focused: activeFocus && Metrics.keyboardFocusActive
            username: qsTr("Add a profile")
            onActiveFocusChanged: if (activeFocus)
                                      root.stopFocused(addTile)
            onAccepted: {
                InputKeys.focus(addTile)
                root.addRequested(addTile)
            }
        }
    }
}
