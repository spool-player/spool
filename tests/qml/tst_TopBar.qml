import QtQuick
import QtTest
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule
import "SurfaceTestUtils.js" as Utils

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
    }
    QtObject {
        id: group
        property bool enabled: false
        property bool loadingGroups: false
        property var groups: []
        property int refreshCount: 0
        signal groupChanged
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
        SurfaceFixture.install("Group", group)
        SurfaceFixture.install("Providers", providers)
        SurfaceFixture.install("Store", store)
        SurfaceFixture.install("Settings", settings)
    }
    function init() {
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
                        name: "My Media",
                        index: 0
                    },
                    {
                        tag: "library",
                        route: "libraryGrid",
                        name: "My Media",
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
        const primary = ["My Media", "Search", "Accounts", "Settings"]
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
        for (const name of ["My Media", "Search", "Accounts", "Settings", "Playback devices", "Watch together"]) {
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
        verify(bar.back())
        compare(bar.groupMenuOpen, false)
    }
}
