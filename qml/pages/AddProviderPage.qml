pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "../primitives/Artwork.js" as Artwork

// Adding an account: pick the service your media is on and sign in. Whether
// that service's provider still has to be downloaded, or updated first, is
// Spool's business, not the viewer's -- choosing a tile does whatever it
// takes and then opens its sign-in. A tile says when a newer release is
// waiting, so the update on the way to sign-in is no surprise. Spool's own
// services come first, then the community's; a provider shared as a link is
// one quiet button below.
FocusScope {
    id: root

    property var shell
    property string pendingSetup: ""
    property bool linkEditing: false
    property var menuEntry: null
    property var removingEntry: null
    // "grid" or "link": where remote focus is.
    property string focusArea: "grid"
    property string problemText: ""

    readonly property bool firstAccount: !Providers.hasAccounts
    readonly property string keptNotice: Providers.keptAccountsNotice || ""
    readonly property var entries: {
        const out = Store.official.map(entry => Object.assign({}, entry, {
                                                                  "community": false
                                                              }))
        if (Store.storeAvailable)
            out.push(...Store.community.map(entry => Object.assign({}, entry, {
                                                                       "community": true
                                                                   })))
        return out
    }
    readonly property bool linkAvailable: Store.storeAvailable && Store.linksAllowed

    // The store loads in pieces; stay on the same service as it does.
    property string currentId: ""
    onEntriesChanged: {
        const index = entries.findIndex(entry => entry.id === currentId)
        tiles.currentIndex = index >= 0 ? index : Math.min(Math.max(0, tiles.currentIndex), entries.length - 1)
    }

    focus: true
    Component.onCompleted: {
        Store.refresh(true)
        tiles.currentIndex = 0
        InputKeys.focus(tiles)
    }

    function stateOf(entry) {
        if (!entry)
            return ""
        if (entry.busy || pendingSetup === entry.id)
            return "busy"
        if (!entry.compatible)
            return entry.installed ? "ready" : "unavailable"
        return "ready"
    }

    function pendingUpdate(entry) {
        return entry && entry.installed && entry.updateAvailable && entry.compatible ? String(entry.version || "") : ""
    }

    function accountCount(entry) {
        return Providers.accounts.filter(account => account.moduleId === entry.id).length
    }

    function detailText(entry) {
        switch (stateOf(entry)) {
        case "busy":
            return qsTr("Getting ready…")
        case "unavailable":
            return qsTr("Needs a newer version of Spool")
        }
        const accounts = accountCount(entry)
        if (accounts > 0)
            return qsTr("%n accounts added · Add another", "", accounts)
        return entry.summary || ""
    }

    function beginSetup(id) {
        pendingSetup = ""
        // A service already signed in to starts from that sign-in, the way a
        // Plex app lists the account's other servers; a provider that cannot
        // reuse it just asks again.
        const signedIn = Providers.accounts.find(account => account.moduleId === id)
        const context = signedIn ? Providers.beginSetup(id, signedIn.id, "addServer") : Providers.beginSetup(id)
        if (context)
            shell.openProviderScreen(context)
    }

    // One action whatever the provider's state: the store gets it current,
    // then it opens the sign-in.
    function activateEntry(index) {
        const entry = entries[index]
        if (!entry || stateOf(entry) !== "ready")
            return
        problemText = ""
        pendingSetup = entry.id
        Store.prepareSetup(entry.id)
    }

    function openLink() {
        linkEditing = true
        focusArea = "link"
        Qt.callLater(() => linkField.focusField())
    }

    function submitLink(text) {
        const url = String(text || "").trim()
        if (url.length === 0)
            return
        pendingSetup = "*"
        Store.addFromUrl(url)
        closeLink()
    }

    function closeLink() {
        linkEditing = false
        focusArea = "grid"
        InputKeys.focus(tiles)
    }

    function openMenu(index) {
        const entry = entries[index]
        if (!entry || !entry.installed || entry.removable === false || entry.bundled)
            return false
        menuEntry = entry
        menuLoader.active = true
        return true
    }

    function choose(index) {
        const entry = menuEntry
        closeMenu()
        if (index === 0)
            activateEntry(entries.findIndex(candidate => candidate.id === entry.id))
        else if (index === 1)
            removingEntry = entry
    }

    function closeMenu() {
        menuLoader.active = false
        InputKeys.focus(tiles)
    }

    function activate() {
        if (removeConfirmation.item)
            return removeConfirmation.item.activate()
        if (menuLoader.item)
            return menuLoader.item.activate()
        if (focusArea === "link") {
            if (!linkEditing)
                openLink()
            return
        }
        activateEntry(tiles.currentIndex)
    }

    function longPress() {
        return focusArea === "grid" && openMenu(tiles.currentIndex)
    }

    function back() {
        if (removingEntry) {
            removingEntry = null
            InputKeys.focus(tiles)
            return true
        }
        if (menuLoader.item) {
            closeMenu()
            return true
        }
        if (linkEditing) {
            closeLink()
            return true
        }
        return false
    }

    function routeKey(key, phase, repeat) {
        if (removeConfirmation.item)
            return removeConfirmation.item.routeKey(key, phase, repeat)
        if (menuLoader.item)
            return menuLoader.item.routeKey(key, phase, repeat)
        if (linkEditing)
            return false
        if (phase !== "press")
            return InputKeys.isDirection(key)
        const columns = tiles.columns
        if (focusArea === "link") {
            if (key === Qt.Key_Up) {
                focusArea = "grid"
                InputKeys.focus(tiles)
            }
            return InputKeys.isDirection(key)
        }
        const index = tiles.currentIndex
        if (key === Qt.Key_Left && index % columns > 0)
            tiles.currentIndex = index - 1
        else if (key === Qt.Key_Right && index % columns < columns - 1 && index + 1 < entries.length)
            tiles.currentIndex = index + 1
        else if (key === Qt.Key_Up && index >= columns)
            tiles.currentIndex = index - columns
        else if (key === Qt.Key_Down) {
            if (index + columns < entries.length)
                tiles.currentIndex = index + columns
            else if (Math.floor(index / columns) < Math.floor((entries.length - 1) / columns))
                tiles.currentIndex = entries.length - 1
            else if (linkAvailable) {
                focusArea = "link"
                linkButton.forceActiveFocus()
            }
        } else if (key === Qt.Key_Menu || key === Qt.Key_M)
            return openMenu(index)
        else
            return InputKeys.isDirection(key)
        return true
    }

    function reveal(item) {
        const bounds = item.mapToItem(flick.contentItem, 0, 0, item.width, item.height)
        const margin = Metrics.scaled(24)
        if (bounds.y < flick.contentY)
            flick.contentY = Math.max(0, bounds.y - margin)
        else if (bounds.y + bounds.height > flick.contentY + flick.height)
            flick.contentY = bounds.y + bounds.height + margin - flick.height
    }

    Connections {
        target: Store
        function onInstalled(id) {
            if (root.pendingSetup === "*")
                root.beginSetup(id)
        }
        function onSetupReady(id) {
            if (root.pendingSetup === id)
                root.beginSetup(id)
        }
        function onProblem(message) {
            root.pendingSetup = ""
            root.problemText = message
        }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    Flickable {
        id: flick
        anchors.fill: parent
        contentWidth: width
        contentHeight: column.y + column.implicitHeight + Metrics.pageMarginPx
        boundsBehavior: Flickable.StopAtBounds
        clip: true

        ColumnLayout {
            id: column
            x: (flick.width - width) / 2
            y: tiles.shortPage ? Metrics.pageMarginPx : Math.max(Metrics.pageMarginPx, Metrics.scaled(56))
            width: Math.min(flick.width - Metrics.pageMarginPx * 2, Metrics.scaled(1120))
            spacing: Metrics.scaled(10)

            RowLayout {
                Layout.fillWidth: true
                spacing: Metrics.scaled(14)

                IconButton {
                    visible: !root.firstAccount
                    iconName: "arrow_back"
                    accessibleName: qsTr("Back")
                    onClicked: Router.pop("accounts")
                }

                AppText {
                    objectName: "addProviderTitle"
                    Layout.fillWidth: true
                    text: root.firstAccount && !root.keptNotice ? qsTr("Welcome to Spool") : qsTr("Add an account")
                    font.pixelSize: Metrics.scaled(44)
                    font.weight: Font.DemiBold
                    // A narrow phone shows it whole: smaller first, then on two lines.
                    fontSizeMode: Text.HorizontalFit
                    minimumPixelSize: Metrics.scaled(30)
                    wrapMode: Text.WordWrap
                    Layout.preferredHeight: contentHeight
                }

                BusySpinner {
                    Layout.preferredWidth: Metrics.scaled(24)
                    Layout.preferredHeight: Metrics.scaled(24)
                    running: Store.loading
                    visible: running
                }
            }

            AppText {
                objectName: "addProviderSubtitle"
                Layout.fillWidth: true
                text: root.keptNotice ? root.keptNotice : root.firstAccount ? qsTr(
                                                                                  "Where’s your media? Choose the provider it’s on and sign in.") :
                                                                              qsTr("Choose a provider and sign in. You can add as many as you like.")
                color: Theme.textSecondary
                font.pixelSize: Metrics.scaled(20)
                wrapMode: Text.WordWrap
            }
            AppText {
                Layout.fillWidth: true
                visible: Store.error.length > 0 && root.entries.length === 0
                text: Store.error
                color: Theme.errorText
                font.pixelSize: Metrics.bodySizePx
                wrapMode: Text.Wrap
            }

            Flow {
                id: tiles
                objectName: "addProviderGrid"

                // A narrow or short page lists the services, so they all fit on it.
                readonly property bool narrowPage: Metrics.lane(width) === "compact"
                readonly property bool shortPage: Metrics.lane(root.height) === "compact"
                readonly property bool rows: narrowPage || shortPage
                readonly property int columns: narrowPage ? 1 : shortPage ? 2 : Math.max(1, Math.floor(width
                                                                                                       / Metrics.scaled(
                                                                                                           250)))
                readonly property int inset: Metrics.scaled(rows ? 4 : 8)

                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(rows ? 10 : 26)
                focus: true
                property int currentIndex: -1
                readonly property int count: services.count
                readonly property Item currentItem: currentIndex >= 0 && currentIndex < count ? children[currentIndex] :
                                                                                                null
                function itemAtIndex(index) {
                    return services.itemAt(index)
                }
                onCurrentIndexChanged: {
                    root.currentId = root.entries[currentIndex] ? String(root.entries[currentIndex].id || "") : ""
                    if (currentItem && activeFocus)
                        root.reveal(currentItem)
                }
                onActiveFocusChanged: if (currentItem && activeFocus)
                                          root.reveal(currentItem)

                Repeater {
                    id: services
                    model: root.entries
                    delegate: tiles.tile
                }

                readonly property Component tile: Item {
                    id: slot

                    required property int index
                    required property var modelData
                    readonly property string serviceState: root.stateOf(modelData)
                    readonly property string updateVersion: serviceState === "ready" ? root.pendingUpdate(modelData) :
                                                                                       ""

                    readonly property bool current: index === tiles.currentIndex && Metrics.keyboardFocusActive
                                                    && tiles.activeFocus && root.focusArea === "grid"

                    Accessible.role: Accessible.Button
                    Accessible.name: modelData.name || ""
                    Accessible.description: root.detailText(modelData)
                    Accessible.focusable: true
                    Accessible.focused: current
                    Accessible.onPressAction: root.activateEntry(index)

                    width: Math.floor(tiles.width / tiles.columns)
                    height: tiles.rows ? Math.max(Metrics.touchTargetPx, Metrics.scaled(84), content.implicitHeight + 2
                                                  * content.anchors.topMargin) + tiles.inset * 2 : Metrics.scaled(212)

                    Rectangle {
                        anchors.fill: parent
                        anchors.margins: tiles.inset
                        radius: Theme.radiusPanel
                        color: slot.current ? Theme.focusedFill : hover.hovered ? Theme.bgHover : Theme.bgRaised
                        border.width: slot.current ? Theme.focusBorderWidth : Theme.hoverBorderWidth
                        border.color: slot.current ? Theme.accent : Theme.border
                        opacity: slot.serviceState === "unavailable" ? 0.55 : 1

                        // A card stacks its icon over the name; a row on a
                        // narrow page puts them side by side, with every line
                        // in the one column between icon and mark: a column that
                        // only one of them used took room from the name.
                        GridLayout {
                            id: content
                            anchors.fill: parent
                            anchors.margins: Metrics.scaled(tiles.rows ? 14 : 20)
                            columnSpacing: Metrics.scaled(tiles.rows ? 14 : 12)
                            rowSpacing: Metrics.scaled(tiles.rows ? 2 : 8)

                            ProviderIcon {
                                Layout.row: 0
                                Layout.column: 0
                                Layout.rowSpan: tiles.rows ? 3 : 1
                                Layout.preferredWidth: Metrics.scaled(tiles.rows ? 44 : 64)
                                Layout.preferredHeight: Layout.preferredWidth
                                source: Artwork.source(String(slot.modelData.iconUrl || ""))
                                name: slot.modelData.name || ""
                                seed: slot.modelData.id || ""
                            }

                            Item {
                                Layout.row: 0
                                Layout.column: tiles.rows ? 2 : 3
                                Layout.rowSpan: tiles.rows ? 3 : 1
                                Layout.alignment: Qt.AlignRight | (tiles.rows ? Qt.AlignVCenter : Qt.AlignTop)
                                Layout.preferredWidth: Metrics.scaled(26)
                                Layout.preferredHeight: Metrics.scaled(26)

                                BusySpinner {
                                    anchors.fill: parent
                                    running: slot.serviceState === "busy"
                                    visible: running
                                }
                                MaterialIcon {
                                    anchors.centerIn: parent
                                    visible: root.accountCount(slot.modelData) > 0 && slot.serviceState === "ready"
                                    name: "check_circle"
                                    iconSize: Metrics.scaled(24)
                                    iconColor: Theme.accent
                                }
                            }

                            AppText {
                                Layout.row: tiles.rows ? 0 : 1
                                Layout.column: tiles.rows ? 1 : 0
                                Layout.columnSpan: tiles.rows ? 1 : 4
                                Layout.fillWidth: true
                                Layout.alignment: Qt.AlignLeft | (tiles.rows ? Qt.AlignBottom : Qt.AlignVCenter)
                                Layout.topMargin: tiles.rows ? 0 : Metrics.scaled(4)
                                objectName: "providerName"
                                text: slot.modelData.name || ""
                                font.pixelSize: Metrics.scaled(tiles.rows ? 20 : 24)
                                font.weight: Font.DemiBold
                                elide: Text.ElideRight
                                maximumLineCount: 1
                            }

                            SecondaryText {
                                objectName: "providerDetail"
                                Layout.row: tiles.rows ? 1 : 2
                                Layout.column: tiles.rows ? 1 : 0
                                Layout.columnSpan: tiles.rows ? 1 : 4
                                Layout.fillWidth: true
                                Layout.fillHeight: !tiles.rows
                                Layout.alignment: Qt.AlignLeft | Qt.AlignTop
                                text: root.detailText(slot.modelData)
                                color: slot.serviceState === "unavailable" ? Theme.textMuted : Theme.textSecondary
                                font.pixelSize: Metrics.scaled(17)
                                wrapMode: Text.WordWrap
                                elide: Text.ElideRight
                                maximumLineCount: tiles.rows ? undefined : 2
                                verticalAlignment: Text.AlignTop
                            }

                            Flow {
                                Layout.row: tiles.rows ? 2 : 3
                                Layout.column: tiles.rows ? 1 : 0
                                Layout.columnSpan: tiles.rows ? 1 : 4
                                Layout.fillWidth: true
                                spacing: Metrics.scaled(12)
                                visible: slot.modelData.community === true || slot.updateVersion.length > 0
                                // Where both do not fit on a line, the update goes under "Community".

                                // Not made by Spool: said once, plainly, without
                                // turning the choice into a lecture.
                                AppText {
                                    visible: slot.modelData.community === true
                                    text: qsTr("Community")
                                    color: Theme.textMuted
                                    font.pixelSize: Metrics.scaled(14)
                                    font.weight: Font.DemiBold
                                    font.letterSpacing: Metrics.scaled(1)
                                }
                                // Choosing the tile installs it before sign-in.
                                AppText {
                                    objectName: "providerUpdate"
                                    width: Math.min(implicitWidth, parent.width)
                                    visible: slot.updateVersion.length > 0
                                    text: qsTr("Update to %1").arg(slot.updateVersion)
                                    color: Theme.accent
                                    font.pixelSize: Metrics.scaled(14)
                                    font.weight: Font.DemiBold
                                    font.letterSpacing: Metrics.scaled(1)
                                    elide: Text.ElideRight
                                }
                            }
                        }

                        HoverHandler {
                            id: hover
                        }

                        TapHandler {
                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                            onTapped: (point, button) => {
                                tiles.currentIndex = slot.index
                                root.focusArea = "grid"
                                if (button === Qt.RightButton)
                                    root.openMenu(slot.index)
                                else
                                    root.activateEntry(slot.index)
                            }
                            onLongPressed: root.openMenu(slot.index)
                        }
                    }
                }
            }

            RowLayout {
                Layout.alignment: Qt.AlignHCenter
                Layout.topMargin: Metrics.scaled(12)
                visible: root.pendingSetup === "*" || root.problemText.length > 0
                spacing: Metrics.scaled(10)
                BusySpinner {
                    Layout.preferredWidth: Metrics.scaled(20)
                    Layout.preferredHeight: Metrics.scaled(20)
                    running: root.pendingSetup === "*"
                    visible: running
                }
                AppText {
                    text: root.pendingSetup === "*" ? qsTr("Getting the provider from that link…") : root.problemText
                    color: root.pendingSetup === "*" ? Theme.textSecondary : Theme.errorText
                    font.pixelSize: Metrics.bodySizePx
                    wrapMode: Text.Wrap
                }
            }

            ActionButton {
                id: linkButton
                objectName: "addProviderLink"
                Layout.alignment: Qt.AlignHCenter
                Layout.topMargin: Metrics.scaled(18)
                visible: root.linkAvailable && !root.linkEditing
                kind: "flat"
                iconName: "link"
                text: qsTr("Have a link to a provider?")
                onClicked: root.openLink()
                onActiveFocusChanged: if (activeFocus)
                                          root.reveal(linkButton)
            }

            ColumnLayout {
                Layout.fillWidth: true
                Layout.maximumWidth: Metrics.scaled(720)
                Layout.alignment: Qt.AlignHCenter
                Layout.topMargin: Metrics.scaled(18)
                visible: root.linkEditing
                spacing: Metrics.scaled(10)

                TextFieldRow {
                    id: linkField
                    Layout.fillWidth: true
                    label: qsTr("Link")
                    placeholderText: "https://github.com/you/spool-provider"
                    inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                    onAccepted: root.submitLink(text)
                }

                RowLayout {
                    Layout.alignment: Qt.AlignRight
                    spacing: Metrics.scaled(10)
                    ActionButton {
                        text: qsTr("Cancel")
                        kind: "flat"
                        onClicked: root.closeLink()
                    }
                    ActionButton {
                        text: qsTr("Add")
                        kind: "primary"
                        enabled: linkField.text.trim().length > 0
                        onClicked: root.submitLink(linkField.text)
                    }
                }
            }
        }

        TouchScroll {
            view: flick
        }
    }

    Loader {
        id: menuLoader
        anchors.fill: parent
        active: false
        sourceComponent: OptionPickerDialog {
            visible: true
            anchorItem: tiles.currentItem
            title: root.menuEntry ? root.menuEntry.name : ""
            options: [qsTr("Add an account"), qsTr("Remove from this device")]
            onSelected: index => root.choose(index)
            onDismissed: root.closeMenu()
        }
    }
    Loader {
        id: removeConfirmation
        anchors.fill: parent
        active: Boolean(root.removingEntry)
        z: 210
        sourceComponent: ConfirmationDialog {
            title: qsTr("Remove %1?").arg(root.removingEntry.name)
            message: qsTr(
                         "Its accounts are signed out on this device. Nothing on your server is deleted, and you can add it again any time.")
            confirmText: qsTr("Remove")
            destructive: true
            onAccepted: {
                Store.uninstall(root.removingEntry.id)
                root.removingEntry = null
                InputKeys.focus(tiles)
            }
            onDismissed: {
                root.removingEntry = null
                InputKeys.focus(tiles)
            }
        }
    }
}
