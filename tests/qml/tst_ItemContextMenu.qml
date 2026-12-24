import QtQuick
import QtTest
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule
import "SurfaceTestUtils.js" as Utils

TestCase {
    id: testCase
    name: "ItemContextMenu"
    width: 1280
    height: 900
    visible: true
    when: windowShown
    property var menu
    Item {
        id: returnFocus
    }
    QtObject {
        id: sources
        property bool canDownload: false
        property bool canEdit: false
        property int requestId: 0
        property int cancellations: 0
        signal itemActionsReady(int requestId, var actions, string problem)
        signal capabilitySupportChanged(string accountId)
        signal ran(string action, string item, string type, string container, string entry)
        function requestItemActions(item, type, container, entry) {
            return ++requestId
        }
        function cancelItemActions() {
            ++cancellations
        }
        function downloadOptions(item) {
            return canDownload ? [
                                     {
                                         id: "original"
                                     }
                                 ] : []
        }
        function collectionEditingAvailable(container) {
            return canEdit
        }
        function runItemAction(action, item, type, container, entry) {
            ran(action, item, type, container, entry)
        }
    }
    QtObject {
        id: downloads
        property bool supported: false
        property bool enabled: false
        property bool existing: false
        function statusFor(item) {
            return existing ? {
                                  id: item
                              } : ({})
        }
    }
    QtObject {
        id: state
        signal favoriteChanged(string changedItemId, bool favorite)
        signal playedChanged(string changedItemId, bool played)
        signal favoriteSet(string item, bool value)
        signal playedSet(string item, bool value)
        function setFavorite(item, value) {
            favoriteSet(item, value)
        }
        function setPlayed(item, value) {
            playedSet(item, value)
        }
    }
    QtObject {
        id: browse
        property string viewKind: ""
        property string title: "Fixture collection"
    }
    QtObject {
        id: libraries
        signal hiddenLibrariesChanged
        signal modelReset
    }
    Component {
        id: menuComponent
        Shell.ItemContextMenu {
            width: testCase.width
            height: testCase.height
            onClosed: returnFocus.forceActiveFocus()
        }
    }
    SignalSpy {
        id: closedSpy
        signalName: "closed"
    }
    SignalSpy {
        id: providerSpy
        target: sources
        signalName: "ran"
    }
    SignalSpy {
        id: favoriteSpy
        target: state
        signalName: "favoriteSet"
    }
    SignalSpy {
        id: playedSpy
        target: state
        signalName: "playedSet"
    }

    function initTestCase() {
        SurfaceFixture.install("Sources", sources)
        SurfaceFixture.install("Downloads", downloads)
        SurfaceFixture.install("ItemState", state)
        SurfaceFixture.install("Browse", browse)
        SurfaceFixture.install("Libraries", libraries)
    }
    function init() {
        ThemeModule.Metrics.keyboardFocusActive = true
        ThemeModule.Theme.reducedMotion = true
        sources.canDownload = false
        sources.canEdit = false
        sources.cancellations = 0
        downloads.supported = false
        downloads.enabled = false
        downloads.existing = false
        browse.viewKind = ""
        closedSpy.clear()
        providerSpy.clear()
        favoriteSpy.clear()
        playedSpy.clear()
        menu = createTemporaryObject(menuComponent, testCase)
        verify(menu)
        closedSpy.target = menu
    }
    function open(item, context) {
        verify(menu.openForItem(item || {
                                    movieId: "fixture-film",
                                    itemType: "Movie",
                                    title: "Fixture film"
                                }, returnFocus, context || {}))
        const list = findChild(menu, "contextMenuList")
        tryVerify(() => list.activeFocus && list.count > 0)
        return list
    }
    function option(action) {
        return menu.menuOptions.find(entry => entry.action === action)
    }
    function settle(actions) {
        sources.itemActionsReady(menu.actionsRequest, actions || [], "")
    }

    readonly property var serverActions: [
        {
            id: "collection",
            label: "Add to collection",
            icon: "library_add"
        },
        {
            id: "delete",
            label: "Delete from server",
            icon: "delete"
        }
    ]

    // One slip of a thumb from "Media info" is no place for it.
    function test_deleteStandsApartUnderAFinger() {
        ThemeModule.Metrics.mobileLayout = true
        try {
            const list = open()
            settle(serverActions)
            compare(menu.menuOptions[menu.menuOptions.length - 1].action, "provider:delete")
            tryVerify(() => list.itemAtIndex(list.count - 1) !== null)
            const row = list.itemAtIndex(list.count - 1)
            compare(row.label, "Delete from server")
            compare(row.destructive, true)
            compare(findChild(row, "menuRowSeparator").visible, true)
            compare(findChild(list.itemAtIndex(0), "menuRowSeparator").visible, false)
            menu.activateMenuIndex(list.count - 1)
            compare(providerSpy.count, 1)
            compare(providerSpy.signalArguments[0][0], "delete")
        } finally {
            ThemeModule.Metrics.mobileLayout = false
        }
    }

    function test_remoteAndMouseKeepTheOrder() {
        open()
        settle(serverActions)
        const actions = menu.menuOptions.map(entry => entry.action)
        verify(actions.indexOf("provider:delete") < actions.indexOf("info"))
        verify(menu.menuOptions.every(entry => !entry.destructive))
    }

    // TalkBack reads and presses rows, not the picture of them.
    function test_rowsSpeakAndAnswerAScreenReader() {
        const list = open()
        settle()
        const index = menu.menuOptions.findIndex(entry => entry.action === "favorite")
        tryVerify(() => list.itemAtIndex(index) !== null)
        const row = list.itemAtIndex(index)
        compare(row.Accessible.role, Accessible.MenuItem)
        compare(row.Accessible.name, "Add favourite")
        compare(row.Accessible.focusable, true)
        // Something that can be turned on says that it is off.
        compare(row.Accessible.checkable, true)
        compare(row.Accessible.checked, false)
        const watched = list.itemAtIndex(menu.menuOptions.findIndex(entry => entry.action === "played"))
        compare(watched.Accessible.checkable, true)
        const info = list.itemAtIndex(menu.menuOptions.findIndex(entry => entry.action === "info"))
        compare(info.Accessible.checkable, false, "opening something turns nothing on")
        row.Accessible.pressAction()
        compare(favoriteSpy.count, 1)
        compare(menu.opened, false)
    }

    function test_downloadCapabilityMatrix_data() {
        return [
                    {
                        tag: "unsupported",
                        supported: false,
                        enabled: true,
                        offered: true,
                        existing: false,
                        shown: false
                    },
                    {
                        tag: "disabled",
                        supported: true,
                        enabled: false,
                        offered: true,
                        existing: false,
                        shown: false
                    },
                    {
                        tag: "no-source",
                        supported: true,
                        enabled: true,
                        offered: false,
                        existing: false,
                        shown: false
                    },
                    {
                        tag: "available",
                        supported: true,
                        enabled: true,
                        offered: true,
                        existing: false,
                        shown: true
                    },
                    {
                        tag: "manage-existing",
                        supported: true,
                        enabled: false,
                        offered: false,
                        existing: true,
                        shown: true
                    }
                ]
    }
    function test_downloadCapabilityMatrix(data) {
        downloads.supported = data.supported
        downloads.enabled = data.enabled
        downloads.existing = data.existing
        sources.canDownload = data.offered
        open()
        settle()
        compare(Boolean(option("download")), data.shown)
    }

    function test_collectionEditingNeedsContainerSupport() {
        open(undefined, {
                 containerId: "fixture-collection"
             })
        settle()
        verify(!option("collectionEditor"))
        sources.canEdit = true
        menu.rebuildMenu()
        verify(option("collectionEditor"))
        menu.context = {}
        menu.rebuildMenu()
        verify(!option("collectionEditor"))
    }

    function test_nonActionableAndUnplayableItems() {
        open({
                 title: "Metadata only",
                 itemType: "Movie"
             })
        settle()
        verify(!option("favorite"))
        verify(!option("played"))
        verify(!option("addQueue"))
        verify(option("info"))
        menu.closeMenu()
        open({
                 movieId: "fixture-folder",
                 title: "Folder",
                 itemType: "Folder",
                 playable: false
             })
        settle()
        verify(!option("playNext"))
        verify(!option("addQueue"))
        verify(option("favorite"))
        verify(option("played"))
    }

    function test_rowActionsAreOfferedAndRun() {
        let ran = 0
        open(undefined, {
                 "rowActions": [
                     {
                         "icon": "chevron_right",
                         "label": "See all",
                         "run": () => ++ran
                     },
                     {
                         "icon": "visibility_off",
                         "label": "Hide row",
                         "run": () => {}
                     }
                 ]
             })
        settle()
        compare(option("row:0").label, "See all")
        compare(option("row:1").label, "Hide row")
        menu.activateMenuIndex(menu.menuOptions.indexOf(option("row:0")))
        compare(ran, 1)
        verify(!menu.opened, "a row action closes the menu")
    }

    function test_favoriteAndWatchedLabelsAndDispatch_data() {
        return [
                    {
                        tag: "favorite-on",
                        action: "favorite",
                        initial: false,
                        label: "Add favourite"
                    },
                    {
                        tag: "favorite-off",
                        action: "favorite",
                        initial: true,
                        label: "Remove favourite"
                    },
                    {
                        tag: "watched-on",
                        action: "played",
                        initial: false,
                        label: "Mark watched"
                    },
                    {
                        tag: "watched-off",
                        action: "played",
                        initial: true,
                        label: "Mark unwatched"
                    }
                ]
    }
    function test_favoriteAndWatchedLabelsAndDispatch(data) {
        const list = open({
                              movieId: "fixture-film",
                              itemType: "Movie",
                              title: "Film",
                              favorite: data.initial,
                              played: data.initial
                          })
        settle()
        compare(option(data.action).label, data.label)
        compare(option(data.action).checked, data.initial)
        verify(Utils.text(menu, data.label))
        list.currentIndex = menu.menuOptions.findIndex(entry => entry.action === data.action)
        compare(menu.menuIndex, list.currentIndex)
        menu.activate()
        const spy = data.action === "favorite" ? favoriteSpy : playedSpy
        compare(Array.from(spy.signalArguments[0]), ["fixture-film", !data.initial])
        compare(closedSpy.count, 1)
        verify(returnFocus.activeFocus)
    }

    function test_providerActionsIgnoreStaleRepliesAndPreserveSelection() {
        const list = open()
        verify(option("providerStatus"))
        list.currentIndex = menu.menuOptions.findIndex(entry => entry.action === "favorite")
        const before = menu.menuOptions
        sources.itemActionsReady(menu.actionsRequest + 1, [
                                     {
                                         id: "stale",
                                         label: "Stale"
                                     }
                                 ], "")
        compare(menu.menuOptions, before)
        settle([
                   {
                       id: "custom",
                       label: "Custom action"
                   },
                   {
                       id: "blocked",
                       label: "Unavailable action",
                       enabled: false,
                       reason: "No permission"
                   }
               ])
        compare(menu.menuOptions[menu.menuIndex].action, "favorite")
        verify(list.activeFocus)
        verify(!option("providerStatus"))
        verify(Utils.text(menu, "Custom action"))
        verify(Utils.text(menu, "No permission"))
        const blocked = menu.menuOptions.findIndex(entry => entry.action === "provider:blocked")
        menu.activateMenuIndex(blocked)
        compare(providerSpy.count, 0)
        verify(menu.opened)
        menu.activateMenuIndex(menu.menuOptions.findIndex(entry => entry.action === "provider:custom"))
        compare(Array.from(providerSpy.signalArguments[0]), ["custom", "fixture-film", "Movie", "", ""])
        compare(sources.cancellations, 1)
        verify(!menu.opened)
    }

    function test_remoteNavigationAndBackFocus_data() {
        return [
                    {
                        tag: "escape",
                        key: Qt.Key_Escape
                    },
                    {
                        tag: "remote",
                        key: Qt.Key_Back
                    }
                ]
    }
    function test_remoteNavigationAndBackFocus(data) {
        const list = open()
        settle()
        compare(menu.menuIndex, 0)
        verify(menu.routeKey(Qt.Key_Down, "press", false))
        compare(menu.menuIndex, 1)
        verify(menu.routeKey(Qt.Key_Up, "press", false))
        compare(menu.menuIndex, 0)
        verify(list.activeFocus)
        verify(menu.routeKey(data.key, "press", false))
        compare(closedSpy.count, 1)
        verify(returnFocus.activeFocus)
        verify(!menu.back())
        sources.itemActionsReady(sources.requestId, [
                                     {
                                         id: "late",
                                         label: "Late"
                                     }
                                 ], "")
        compare(menu.menuOptions.length, 0)
    }

    function test_opaqueGroundAndExclusiveFocusFill() {
        const list = open({
                              movieId: "fixture-film",
                              itemType: "Movie",
                              title: "Film",
                              favorite: true,
                              played: true
                          })
        settle()
        const panel = findChild(menu, "itemContextMenuPanel")
        verify(panel)
        compare(panel.color.a, 1)
        compare(panel.baseColor.a, 1)
        const favIndex = menu.menuOptions.findIndex(entry => entry.action === "favorite")
        verify(favIndex > 0)
        list.currentIndex = 0
        tryVerify(() => list.itemAtIndex(0) && list.itemAtIndex(favIndex))
        const focusedRow = list.itemAtIndex(0)
        const favRow = list.itemAtIndex(favIndex)
        const focusedBg = findChild(focusedRow, "menuRowBackground")
        const favBg = findChild(favRow, "menuRowBackground")
        const favTick = findChild(favRow, "menuRowCheckIcon")
        verify(focusedBg && favBg && favTick)
        compare(focusedBg.color, ThemeModule.Theme.focusedFill)
        compare(favBg.color.a, 0)
        verify(favTick.visible)
        compare(favTick.iconColor, ThemeModule.Theme.accent)
    }
}
