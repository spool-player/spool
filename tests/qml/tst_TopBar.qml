import QtQuick
import QtTest
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule
import "SurfaceTestUtils.js" as Utils
import "LayoutAuditUtils.js" as Audit

TestCase {
    id: testCase
    name: "TopBar"
    width: 1280
    height: 720
    visible: true
    when: windowShown
    property var bar
    Item {
        id: contentFocus
    }
    QtObject {
        id: capabilities
        property bool groupPlayback: false
    }
    QtObject {
        id: remote
        property bool available: false
        property string selectedTargetId: ""
        property var targets: []
        property string problem: ""
        function setQueueVisible() {
        }
        function setChooserVisible() {
        }
        function refresh() {
        }
    }
    QtObject {
        id: group
        property bool enabled: false
        property bool loadingGroups: false
        property var groups: []
        property int refreshCount: 0
        property string created: ""
        function createGroup(accountId, name) {
            created = name
        }
        signal groupChanged
        property string currentGroupName: "Film night"
        property string groupState: "Playing"
        property int participantCount: 2
        property var participants: ["Anna", "Ben"]
        function refreshGroups() {
            ++refreshCount
        }
    }
    QtObject {
        id: providers
        property var accounts: []
    }
    QtObject {
        id: store
        property var updates: []
    }
    QtObject {
        id: settings
        property string policy: "auto"
        property var values: ({})
        function value(key) {
            return key === "providers/updates" ? policy : undefined
        }
    }
    Component {
        id: barComponent
        Shell.TopBar {
            width: testCase.width
            height: 64
            onContentRequested: contentFocus.forceActiveFocus()
        }
    }
    Component {
        id: spyComponent
        SignalSpy {
            signalName: "downloadsRequested"
        }
    }
    SignalSpy {
        id: navSpy
        signalName: "navigate"
    }
    SignalSpy {
        id: contentSpy
        signalName: "contentRequested"
    }

    function initTestCase() {
        SurfaceFixture.install("ProviderCapabilities", capabilities)
        SurfaceFixture.install("RemoteTargets", remote)
        SurfaceFixture.install("Player", testCase)
        SurfaceFixture.install("App", testCase)
        SurfaceFixture.install("Group", group)
        SurfaceFixture.install("Providers", providers)
        SurfaceFixture.install("Store", store)
        SurfaceFixture.install("Settings", settings)
    }
    function init() {
        Audit.applyViewport(ThemeModule.Metrics, 1280, 720, 100, false)
        ThemeModule.Metrics.keyboardFocusActive = true
        ThemeModule.Theme.reducedMotion = true
        capabilities.groupPlayback = false
        remote.available = false
        remote.selectedTargetId = ""
        providers.accounts = []
        store.updates = []
        settings.policy = "auto"
        group.enabled = false
        group.loadingGroups = false
        group.groups = []
        group.refreshCount = 0
        navSpy.clear()
        contentSpy.clear()
        bar = createTemporaryObject(barComponent, testCase)
        verify(bar)
        navSpy.target = bar
        contentSpy.target = bar
        bar.focusCurrent()
        tryVerify(() => bar.activeFocus)
    }
    function button(name) {
        return Utils.find(bar, item => item.accessibleName === name)
    }

    function test_activeRouteAndActivation_data() {
        return [
                    {
                        tag: "home",
                        route: "home",
                        name: "Home",
                        index: 0
                    },
                    {
                        tag: "library",
                        route: "libraryGrid",
                        name: "Home",
                        index: 0
                    },
                    {
                        tag: "search",
                        route: "search",
                        name: "Search",
                        index: 1
                    },
                    {
                        tag: "accounts",
                        route: "accounts",
                        name: "Accounts",
                        index: 2
                    },
                    {
                        tag: "settings",
                        route: "settings",
                        name: "Settings",
                        index: 3
                    }
                ]
    }
    function test_activeRouteAndActivation(data) {
        bar.currentRoute = data.route
        bar.focusCurrent()
        compare(bar.focusedIndex(), data.index)
        const selected = button(data.name)
        verify(selected)
        verify(selected.selected)
        verify(selected.activeFocus)
        const primary = ["Home", "Search", "Accounts", "Settings"]
        compare(primary.filter(name => button(name).selected).length, 1)
        bar.activate()
        compare(navSpy.signalArguments[0][0], data.route === "libraryGrid" ? "home" : data.route)
    }

    function test_optionalControls_data() {
        return [
                    {
                        tag: "neither",
                        group: false,
                        remote: false
                    },
                    {
                        tag: "group",
                        group: true,
                        remote: false
                    },
                    {
                        tag: "remote",
                        group: false,
                        remote: true
                    },
                    {
                        tag: "both",
                        group: true,
                        remote: true
                    }
                ]
    }
    function test_optionalControls(data) {
        capabilities.groupPlayback = data.group
        remote.available = data.remote
        compare(bar.groupVisible, data.group)
        compare(bar.remoteVisible, data.remote)
        compare(button("Watch together").visible, data.group)
        compare(button("Playback devices").visible, data.remote)
        compare(bar.lastIndex(), 3 + Number(data.group) + Number(data.remote))
        bar.focusIndex(99)
        compare(bar.focusedIndex(), bar.lastIndex())
        verify(Utils.find(bar, item => item.activeFocus && item.accessibleName === (data.group ? "Watch together" :
                                                                                                 data.remote
                                                                                                 ? "Playback devices" :
                                                                                                   "Settings")))
        bar.focusIndex(-1)
        compare(bar.focusedIndex(), 0)
    }

    function test_leftRightAndContentTransfer_data() {
        return [
                    {
                        tag: "top",
                        edge: "top",
                        towards: Qt.Key_Down
                    },
                    {
                        tag: "bottom",
                        edge: "bottom",
                        towards: Qt.Key_Up
                    }
                ]
    }
    function test_leftRightAndContentTransfer(data) {
        bar.edge = data.edge
        verify(bar.routeKey(Qt.Key_Right, "press", false))
        compare(bar.focusedIndex(), 1)
        verify(button("Search").activeFocus)
        verify(bar.routeKey(Qt.Key_Left, "press", false))
        compare(bar.focusedIndex(), 0)
        verify(bar.routeKey(data.towards, "press", false))
        compare(contentSpy.count, 1)
        verify(contentFocus.activeFocus)
        compare(navSpy.count, 0)
        verify(!bar.back())
    }

    function test_layoutAtNarrowAndWideWidths_data() {
        return [
                    {
                        tag: "narrow",
                        width: 360
                    },
                    {
                        tag: "wide",
                        width: 1920
                    }
                ]
    }
    function test_layoutAtNarrowAndWideWidths(data) {
        bar.width = data.width
        capabilities.groupPlayback = true
        remote.available = true
        tryVerify(() => button("Watch together").mapToItem(bar, 0, 0).x > button("Settings").mapToItem(bar, 0, 0).x)
        let previousRight = 0
        for (const name of ["Home", "Search", "Accounts", "Settings", "Playback devices", "Watch together"]) {
            const control = button(name)
            const cell = control.parent
            const point = cell.mapToItem(bar, 0, 0)
            verify(point.x >= previousRight - 0.5, name + " overlaps preceding control")
            verify(point.x + cell.width <= bar.width + 0.5, name + " exceeds rail")
            verify(control.width > 0 && control.height > 0)
            previousRight = point.x + cell.width
        }
        bar.currentRoute = "search"
        bar.focusCurrent()
        verify(button("Search").selected && button("Search").activeFocus)
    }

    function test_accountsAttentionDot_data() {
        return [
                    {
                        tag: "healthy",
                        accounts: [
                            {
                                needsSignIn: false,
                                issues: [
                                    {
                                        severity: "info"
                                    }
                                ]
                            }
                        ],
                        updates: [
                            {
                                id: "example"
                            }
                        ],
                        policy: "auto",
                        dot: false
                    },
                    {
                        tag: "sign-in",
                        accounts: [
                            {
                                needsSignIn: true,
                                issues: []
                            }
                        ],
                        updates: [],
                        policy: "auto",
                        dot: true
                    },
                    {
                        tag: "warning",
                        accounts: [
                            {
                                needsSignIn: false,
                                issues: [
                                    {
                                        severity: "warning"
                                    }
                                ]
                            }
                        ],
                        updates: [],
                        policy: "auto",
                        dot: true
                    },
                    {
                        tag: "update under ask",
                        accounts: [],
                        updates: [
                            {
                                id: "example"
                            }
                        ],
                        policy: "ask",
                        dot: true
                    },
                    {
                        tag: "update for review",
                        accounts: [],
                        updates: [
                            {
                                id: "example",
                                review: true
                            }
                        ],
                        policy: "auto",
                        dot: true
                    }
                ]
    }
    function test_accountsAttentionDot(data) {
        settings.policy = data.policy
        store.updates = data.updates
        providers.accounts = data.accounts
        const accounts = Utils.find(bar, item => item.iconName === "switch_account")
        verify(accounts)
        const dot = Utils.find(accounts, item => item.objectName === "attentionDot")
        verify(dot)
        compare(dot.visible, data.dot)
        compare(accounts.accessibleName, data.dot ? "Accounts, needs attention" : "Accounts")
        compare(accounts.Accessible.name, accounts.accessibleName)
    }

    function test_watchTogetherOpensOnFirstActivation_data() {
        return [
                    {
                        tag: "top-after-edge-change",
                        initialEdge: "bottom",
                        edge: "top"
                    },
                    {
                        tag: "bottom-after-edge-change",
                        initialEdge: "top",
                        edge: "bottom"
                    }
                ]
    }
    function test_watchTogetherOpensOnFirstActivation(data) {
        providers.accounts = [
                    {
                        id: "acct-1",
                        label: "Audit Viewer",
                        providerName: "Jellyfin",
                        capabilities: {
                            groupPlayback: true
                        },
                        running: true,
                        enabled: true,
                        needsSignIn: false,
                        issues: []
                    }
                ]
        capabilities.groupPlayback = true
        bar.edge = data.initialEdge
        bar.edge = data.edge
        bar.focusIndex(bar.lastIndex())
        verify(button("Watch together").activeFocus)
        bar.activate()
        tryVerify(() => bar.groupMenuOpen)
        const loader = findChild(bar, "groupMenuLoader")
        const groupMenu = findChild(bar, "groupMenu")
        const list = findChild(bar, "groupMenuList")
        verify(loader && groupMenu && list)
        tryVerify(() => groupMenu.visible && loader.height > 40 && groupMenu.height > 40)
        tryVerify(() => list.activeFocus && list.currentIndex >= 0)
        verify(groupMenu.isActionable(groupMenu.entries[list.currentIndex]))
        compare(group.refreshCount, 1)
        groupMenu.activateEntry(list.currentIndex)
        compare(group.created, "Audit Viewer's group")
        providers.accounts = [
                    {
                        id: "a",
                        label: "",
                        providerName: "Cinema",
                        running: true,
                        enabled: true,
                        capabilities: {
                            groupPlayback: true
                        }
                    },
                    {
                        id: "b",
                        label: "Offline",
                        providerName: "Local",
                        running: true,
                        enabled: true,
                        capabilities: {}
                    }
                ]
        group.groups = [
                    {
                        id: "g",
                        name: "Anna's group",
                        participants: ["Anna", "Ben"],
                        accountLabel: "Cinema"
                    }
                ]
        bar.openGroupMenu()
        compare(groupMenu.entries.length, 2)
        compare(groupMenu.entries[0].label, "Anna's group")
        compare(groupMenu.entries[0].sub, "Anna, Ben")
        compare(groupMenu.entries[1].groupName, "Cinema's group")
        providers.accounts = providers.accounts.concat([Object.assign({}, providers.accounts[0], {
                                                                          id: "c",
                                                                          label: "Home"
                                                                      })])
        group.groups = group.groups.slice()
        compare(groupMenu.entries[0].sub, "Anna, Ben · via Cinema")
        group.groups = [
                    {
                        id: "g",
                        name: "Group",
                        participants: ["", ""],
                        accountLabel: "Cinema"
                    }
                ]
        compare(groupMenu.entries[0].sub, "2 people · via Cinema")
        verify(bar.back())
        compare(bar.groupMenuOpen, false)
    }

    // An unfolded phone and a tablet hold the bar down their left side.
    function test_sideRailStacksAndOpensItsMenusBesideIt() {
        ThemeModule.Metrics.coarsePointer = true
        capabilities.groupPlayback = true
        remote.available = true
        bar.downloadsAvailable = true
        bar.edge = "left"
        bar.width = 68
        bar.height = 700
        const names = ["Home", "Search", "Accounts", "Settings", "Playback devices", "Watch together", "Downloads"]
        tryVerify(() => button("Watch together").mapToItem(bar, 0, 0).y > button("Settings").mapToItem(bar, 0, 0).y)
        let previousBottom = 0
        for (const name of names) {
            const cell = button(name).parent
            const place = cell.mapToItem(bar, 0, 0)
            verify(place.y >= previousBottom - 0.5, name + " overlaps the one above")
            verify(place.y + cell.height <= bar.height + 0.5, name + " runs off the rail")
            verify(place.x >= -0.5 && place.x + cell.width <= bar.width + 0.5, name + " is wider than the rail")
            verify(Math.min(cell.width, cell.height) >= ThemeModule.Metrics.touchTargetPx, name
                   + " is too small for a finger")

            previousBottom = place.y + cell.height
        }
        bar.focusIndex(0)
        verify(bar.routeKey(Qt.Key_Down, "press", false))
        verify(button("Search").activeFocus)
        verify(bar.routeKey(Qt.Key_Up, "press", false))
        compare(bar.focusedIndex(), 0)
        verify(bar.routeKey(Qt.Key_Right, "press", false))
        compare(contentSpy.count, 1)
        let downloads = 0
        bar.downloadsRequested.connect(() => {
            ++downloads
        })
        bar.focusIndex(bar.lastIndex())
        bar.activate()
        compare(downloads, 1)
        verify(bar.routeKey(Qt.Key_Up, "press", false))
        bar.activate()
        tryVerify(() => bar.groupMenuOpen)
        const loader = findChild(bar, "groupMenuLoader")
        tryVerify(() => loader.height > 40)
        const place = loader.mapToItem(testCase, 0, 0)
        verify(place.x >= bar.width && place.x + loader.width <= testCase.width, "the menu opens beside the rail")
        verify(place.y >= 0 && place.y + loader.height <= testCase.height, "the menu stays on the screen")
        verify(bar.back())
    }

    // A thumb's bar names its entries; the rail and the top bar stay icons.
    function test_namesOnlyOnBottomBar() {
        remote.available = true
        capabilities.groupPlayback = true
        bar.downloadsAvailable = true
        bar.openFilesAvailable = true
        const primary = ["Home", "Search", "Accounts", "Settings"]
        const names = primary.concat(["Playback devices", "Watch together", "Downloads", "Open…"])
        for (const edge of ["bottom", "top", "left"]) {
            bar.edge = edge
            bar.width = bar.sideways ? bar.implicitHeight : 800
            bar.height = bar.sideways ? 600 : bar.implicitHeight
            for (const name of names) {
                const entry = button(name)
                tryVerify(() => entry.visible)
                const caption = name === "Playback devices" ? "Cast" : name
                tryCompareLabel(entry, caption, edge === "bottom")
            }
        }
        bar.edge = "bottom"
        bar.height = bar.implicitHeight
        bar.width = 5 * bar.minCellWidth + 2 * bar.sideMargin
        for (const name of primary.concat(["More"]))
            tryCompareLabel(button(name), name, true)
    }

    function tryCompareLabel(entry, caption, shown) {
        tryVerify(() => Boolean(Utils.text(entry, caption)) === shown, 5000, caption)
    }

    // To a finger an outline is the keyboard's; the open page is a filled pill.
    function test_openPageIsAPillUnderAFinger() {
        const home = button("Home")
        const pill = findChild(home, "railPill")
        bar.focusIndex(1)
        compare(pill.visible, false)
        verify(home.background.border.width > 0)
        ThemeModule.Metrics.mobileLayout = true
        try {
            compare(home.selected, true)
            compare(pill.visible, true)
            compare(home.background.border.width, 0)
            compare(findChild(button("Settings"), "railPill").visible, false)
            bar.focusIndex(0)
            tryVerify(() => home.activeFocus)
            compare(pill.visible, false, "a keyboard on it gets its ring")
            verify(home.background.border.width > 0)
        } finally {
            ThemeModule.Metrics.mobileLayout = false
        }
    }

    Rectangle {
        id: page
        anchors.fill: parent
        z: -1
        property int opened: 0
        TapHandler {
            onTapped: ++page.opened
        }
    }

    // A finger that puts a menu away does not also open the film beneath it.
    function test_tapOutsideAMenuOnlyClosesIt() {
        ThemeModule.Metrics.coarsePointer = true
        capabilities.groupPlayback = true
        bar.openGroupMenu()
        tryVerify(() => bar.groupMenuOpen)
        page.opened = 0
        const touch = touchEvent(testCase)
        touch.press(0, testCase, 300, 600).commit()
        touch.release(0, testCase, 300, 600).commit()
        tryVerify(() => !bar.groupMenuOpen)
        compare(page.opened, 0)
        wait(400)
        touch.press(0, testCase, 300, 600).commit()
        touch.release(0, testCase, 300, 600).commit()
        compare(page.opened, 1, "with the menu gone the page has its touches back")
    }

    // Somebody joins, the group pauses, another account answers: the row the
    // viewer is on stays, and OK runs what it says.
    function test_groupMenuKeepsItsRow() {
        capabilities.groupPlayback = true
        group.enabled = true
        bar.openGroupMenu()
        tryVerify(() => bar.groupMenuOpen)
        const menu = findChild(bar, "groupMenu")
        const list = findChild(bar, "groupMenuList")
        tryVerify(() => list.activeFocus)
        const selected = () => {
            compare(menu.currentIndex, list.currentIndex)
            return menu.entries[list.currentIndex]
        }
        compare(selected().kind, "repeat")
        menu.routeKey(Qt.Key_Down, "press", false)
        menu.routeKey(Qt.Key_Down, "press", false)
        compare(selected().kind, "ignoreWait")
        group.groupState = "Paused"
        group.groupChanged()
        compare(selected().kind, "ignoreWait")
        group.participants = []
        group.groupChanged()
        compare(selected().kind, "ignoreWait", "a line less above it")
        menu.closeMenu()
        group.enabled = false
        const found = id => ({
            id: id,
            name: id,
            participants: ["Anna"],
            accountLabel: "Cinema"
        })
        providers.accounts = [
                    {
                        id: "a",
                        label: "",
                        providerName: "Cinema",
                        running: true,
                        enabled: true,
                        capabilities: capabilities
                    }
                ]
        bar.openGroupMenu()
        compare(selected().kind, "create")
        group.groups = [found("one"), found("two")]
        compare(selected().groupId, "one", "the groups that opening asked for are there")
        menu.routeKey(Qt.Key_Down, "press", false)
        group.groups = [found("new"), found("one"), found("two")]
        compare(selected().groupId, "two")
        const renamed = Object.assign(found("two"), {
                                          name: "one"
                                      })
        group.groups = [renamed, found("one")]
        compare(selected().groupId, "two", "renamed groups can share a name")
        group.groups = [found("one"), renamed]
        compare(selected().groupId, "two", "a refresh can reorder namesakes")
        menu.routeKey(Qt.Key_Down, "press", false)
        group.groups = []
        compare(selected().kind, "create")
    }

    function test_moreMenuKeepsItsRow() {
        capabilities.groupPlayback = true
        remote.available = true
        bar.downloadsAvailable = true
        bar.openFilesAvailable = true
        bar.width = 285
        bar.openMoreMenu()
        const list = findChild(bar, "navMoreMenuList")
        compare(list.count, 4)
        for (let step = 0; step < 3; ++step)
            list.routeKey(Qt.Key_Down, "press", false)
        compare(bar.moreEntries[list.currentIndex].id, "openFiles")
        bar.width = 300
        compare(list.count, 3, "Downloads have a button of their own now")
        compare(bar.moreEntries[list.currentIndex].id, "openFiles")
        bar.openFilesEnabled = false
        compare(bar.moreEntries[list.currentIndex].id, "group", "the selected action became unavailable")
        bar.openFilesEnabled = true
        bar.closeMoreMenu(false)
    }

    function cleanup() {
        ThemeModule.Metrics.coarsePointer = false
        Audit.applyViewport(ThemeModule.Metrics, 1920, 1080, 100, false)
    }

    function settle(item) {
        verify(waitForPolish(item.Window.window, 1000))
    }

    function test_eightCellsNoOverlapAt412Scale150() {
        Audit.applyViewport(ThemeModule.Metrics, 412, 915, 150, false)
        bar.width = 412
        bar.height = ThemeModule.Metrics.topBarHeightPx
        bar.edge = "bottom"
        capabilities.groupPlayback = true
        remote.available = true
        bar.downloadsAvailable = true
        bar.openFilesAvailable = true
        const openFilesBtn = findChild(bar, "shellOpenFiles")
        verify(openFilesBtn, "Open should be laid out inside TopBar")
        tryVerify(() => openFilesBtn.visible && openFilesBtn.width > 0)
        const names = ["Home", "Search", "Accounts", "Settings", "Playback devices", "Watch together", "Downloads",
                       "Open…"]
        const controls = names.map(name => button(name))
        for (let i = 0; i < controls.length; ++i) {
            verify(controls[i], "missing control " + names[i])
            verify(controls[i].visible, names[i] + " should be visible at 412 @ 150%")
        }
        tryVerify(() => Audit.auditTree(bar, bar, {
                                            interactiveItems: controls
                                        }) === "", 5000, Audit.auditTree(bar, bar, {
                                                                             interactiveItems: controls
                                                                         }))
        // Remote/keyboard navigation walks through all 8 cells including Open files.
        bar.focusIndex(0)
        for (let step = 0; step < 7; ++step)
            verify(bar.routeKey(Qt.Key_Right, "press", false))
        compare(bar.focusedIndex(), 7)
        verify(openFilesBtn.activeFocus)
        let opened = 0
        bar.openFilesRequested.connect(() => {
            ++opened
        })
        bar.activate()
        compare(opened, 1)
    }

    // The list of what is on its way here is not a level down as long as one
    // more button fits beside More.
    function test_downloadsStayInTheBarOfAPhone_data() {
        return [
                    {
                        tag: "room for one",
                        width: 384,
                        inBar: true
                    },
                    {
                        tag: "no room",
                        width: 330,
                        inBar: false
                    }
                ]
    }
    function test_downloadsStayInTheBarOfAPhone(data) {
        Audit.applyViewport(ThemeModule.Metrics, data.width, 900, 100, true)
        ThemeModule.Metrics.coarsePointer = true
        ThemeModule.Metrics.pixelsPerMm = 6.3
        bar.width = data.width
        bar.height = ThemeModule.Metrics.touchTargetPx + 10
        bar.edge = "bottom"
        capabilities.groupPlayback = true
        remote.available = true
        bar.openFilesAvailable = true
        bar.downloadsAvailable = true
        const downloads = findChild(bar, "shellDownloads")
        const more = findChild(bar, "navMoreButton")
        tryVerify(() => more.visible)
        compare(downloads.visible, data.inBar)
        compare(bar.moreEntries.some(entry => entry.id === "downloads"), !data.inBar, "it is in one place")
        settle(bar)
        compare(Audit.auditTree(bar, bar), "")
        const asked = createTemporaryObject(spyComponent, testCase, {
                                                "target": bar
                                            })
        bar.focusIndex(bar.lastIndex() - (data.inBar ? 1 : 0))
        bar.activate()
        if (!data.inBar)
            bar.activateMoreEntry(bar.moreEntries.findIndex(entry => entry.id === "downloads"))
        compare(asked.count, 1)
    }

    function test_moreCellAt320Scale150OpensAllThreeActions() {
        Audit.applyViewport(ThemeModule.Metrics, 320, 700, 150, false)
        bar.width = 320
        bar.height = ThemeModule.Metrics.topBarHeightPx
        bar.edge = "bottom"
        bar.y = 700 - bar.height
        capabilities.groupPlayback = true
        remote.available = true
        bar.openFilesAvailable = true
        const moreBtn = findChild(bar, "navMoreButton")
        verify(moreBtn, "More cell should exist")
        tryVerify(() => moreBtn.visible)
        verify(!button("Playback devices").visible)
        verify(!button("Watch together").visible)
        verify(!findChild(bar, "shellOpenFiles").visible)
        tryVerify(() => Audit.auditTree(bar, bar) === "", 5000, Audit.auditTree(bar, bar))

        // Walk right to More cell and open its PopupMenuPanel.
        bar.focusIndex(0)
        for (let step = 0; step < 4; ++step)
            verify(bar.routeKey(Qt.Key_Right, "press", false))
        verify(moreBtn.activeFocus)
        bar.activate()
        tryVerify(() => bar.moreMenuOpen)
        const moreList = findChild(bar, "navMoreMenuList")
        verify(moreList)
        compare(moreList.count, 3)

        // Activate Open files (3rd entry).
        let opened = 0
        bar.openFilesRequested.connect(() => {
            ++opened
        })
        verify(bar.routeKey(Qt.Key_Down, "press", false))
        verify(bar.routeKey(Qt.Key_Down, "press", false))
        bar.activate()
        compare(opened, 1)
        compare(bar.moreMenuOpen, false)

        // Re-open More menu and activate Watch together (2nd entry).
        providers.accounts = [
                    {
                        id: "acct-1",
                        label: "Viewer",
                        providerName: "Jellyfin",
                        capabilities: {
                            groupPlayback: true
                        },
                        running: true,
                        enabled: true,
                        needsSignIn: false,
                        issues: []
                    }
                ]
        bar.focusIndex(bar.lastIndex())
        bar.activate()
        tryVerify(() => bar.moreMenuOpen)
        verify(bar.routeKey(Qt.Key_Down, "press", false))
        bar.activate()
        tryVerify(() => bar.groupMenuOpen)
        verify(bar.back())
        compare(bar.groupMenuOpen, false)
        verify(moreBtn.activeFocus)

        // Re-open More menu and activate Playback devices (1st entry).
        bar.activate()
        tryVerify(() => bar.moreMenuOpen)
        bar.activate()
        tryVerify(() => bar.remoteMenuOpen)
        verify(bar.back())
        compare(bar.remoteMenuOpen, false)
        verify(moreBtn.activeFocus)

        // Hidden actions stay hidden: when Watch together is unsupported at
        // pointer width, 6 cells fit directly; on a denser touch screen where
        // the More cell remains active, Watch together is omitted from it.
        capabilities.groupPlayback = false
        verify(!button("Watch together").visible)
        ThemeModule.Metrics.coarsePointer = true
        ThemeModule.Metrics.pixelsPerMm = 6.0
        tryVerify(() => moreBtn.visible)
        bar.focusIndex(bar.lastIndex())
        bar.activate()
        tryVerify(() => bar.moreMenuOpen)
        compare(moreList.count, 2)
        verify(bar.back())
        compare(bar.moreMenuOpen, false)
    }

    function test_eightCellsMatrixAudit() {
        capabilities.groupPlayback = true
        remote.available = true
        bar.downloadsAvailable = true
        bar.openFilesAvailable = true
        for (const entry of Audit.MATRIX) {
            Audit.applyViewport(ThemeModule.Metrics, entry.w, entry.h, entry.s, false)
            bar.width = entry.w
            bar.height = ThemeModule.Metrics.topBarHeightPx
            bar.edge = entry.w < 700 ? "bottom" : "top"
            settle(bar)
            tryVerify(() => bar.width === entry.w && bar.height === ThemeModule.Metrics.topBarHeightPx
                            && Audit.auditTree(bar, bar) === "", 5000, "TopBar failed at " + entry.w + "x" + entry.h
            + " @" + entry.s + "%: " + Audit.auditTree(bar, bar))
        }
    }
}
