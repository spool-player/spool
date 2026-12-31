import QtQuick
import QtTest
import QtQuick.Dialogs
import "../../qml/pages" as Pages
import "SurfaceTestUtils.js" as Utils
import Spool as Spool
import "../../qml/shell" as Shell
import "../../qml/theme"

TestCase {
    id: testCase
    name: "ShellFocus"
    width: 1280
    height: 720
    visible: true
    when: windowShown

    Loader {
        id: host
        anchors.fill: parent
        active: false
        focus: active
        sourceComponent: Shell.AppShell {}
    }

    AccountsFixture {
        id: accounts
    }
    property var registry

    QtObject {
        id: openRequests
        signal arrived
        function take() {
            return []
        }
    }

    // Supply the rows only after the window has drawn the empty page.
    ListModel {
        id: rows
    }
    ListModel {
        id: emptyRows
        function showViewport() {
        }
        function programmeAt() {
            return ({})
        }
    }
    ListModel {
        id: history
        property int filter: 0
        readonly property bool hasHistory: count > 0
    }
    QtObject {
        id: browse
        readonly property var items: rows
        readonly property int visit: Number(App.visit || 0)
        property bool showing: false
        property bool loadingMore: true
        property string libraryCollectionType: "movies"
        property string title: "Films"
        property var query: ({})
        property var filterOptions: ({})
        property int filterActiveCount: 0
        property bool hasMore: false
        signal pagingChanged
        signal reloadRequested
        signal seekMoved(int row, bool settled)
        signal changed
        function prefetchPageForIndex() {
        }
        function prefetchVisibleRange() {
        }
        function mediaInfoFor() {
            return null
        }
    }
    QtObject {
        id: content
        property var detailItem: ({})
        property bool detailItemBusy: true
        property bool detailRowsBusy: true
        property var detailSeasons: rows
        property var detailSeasonOptions: emptyRows
        property var detailSimilarItems: emptyRows
        property var detailTrailers: emptyRows
        property var detailExtras: emptyRows
        property int detailContextInitialIndex: 0
        property var personItemRows: []
        property bool personItemsBusy: true
        signal detailRowsChanged
        function detailMediaInfo() {
            return null
        }
        function mediaInfoForItem() {
            return null
        }
        function loadItemDetail() {
        }
        function loadDetailRowsNear() {
        }
        function loadDetailRows() {
        }
        function cancelDetailRequests() {
        }
        function loadPersonItems() {
        }
        function cancelPersonRequests() {
        }
    }
    QtObject {
        id: tv
        property var targetChannel: ({})
        property int tuned: -1
        property var keys: []
        property bool waitingForChannels: false
        function enterDigit(digit, focusOnly) {
            keys.push((focusOnly ? "find " : "tune ") + digit)
        }
        function channelUp() {
            keys.push("up")
        }
        function hiddenByFilter() {
            return false
        }
        function offers() {
            return true
        }
        function playChannel(row) {
            tuned = row
        }
        property bool loading: true
        property var channels: rows
        property var onNow: emptyRows
        property var guide: emptyRows
        signal programmeDetailsReady(var item, bool failed)
        signal channelSelected(int row)
        signal numberNotFound(string number)
        property bool showing: false
        property string accountId: ""
        property bool favoritesOnly: false
        property string pendingNumber: ""
        function refresh() {
        }
        function refreshGuideRangeIfStale() {
        }
        function refreshOnNow() {
        }
        function cancelNumber() {
            pendingNumber = ""
        }
    }

    QtObject {
        id: editor
        property bool busy: true
        property string containerId: ""
        property string title: "Collection"
        property string problem: ""
        property bool hasMore: false
        property var entries: []
        readonly property int selectedIndex: entries.length - 1
        signal entriesUpdated(bool reset)
        signal changed
        function close() {
            entries = []
            busy = true
        }
    }

    function initTestCase() {
        registry = Providers
        SurfaceFixture.install("OpenRequests", openRequests)
        SurfaceFixture.install("CollectionEditing", editor)
        SurfaceFixture.install("Browse", browse)
        SurfaceFixture.install("Content", content)
        SurfaceFixture.install("LiveTv", tv)
        App.watchHistory = history
        Spool.Platform.touchscreen = false
        Spool.Platform.isTV = true
        Spool.Platform.hasDesktopPointer = false
        Metrics.keyboardFocusActive = true
        tryVerify(() => Integration.cycles > 0 && !SettingsSync.busy, 10000)
    }

    function cleanup() {
        host.active = false
        Player.visible = Player.sessionActive = Player.fileLoaded = Player.paused = false
        Player.mediaKind = "none"
        Player.backAllowed = false
        App.playbackStarting = false
        PlayQueue.currentEntry = {}
        App.playbackTransition = false
        App.visit = 0
        Spool.Platform.touchscreen = false
        if (Providers === accounts.providers) {
            wait(0)
            SurfaceFixture.install("Providers", registry)
            accounts.reset()
        }
        App.initialized = false
        Downloads.close()
        if (Browse !== browse) {
            SurfaceFixture.install("Browse", browse)
            SurfaceFixture.resetSearch()
        }
        Metrics.keyboardFocusActive = true
        Search.clear()
        rows.clear()
        history.clear()
        content.detailItem = {}
        content.personItemRows = []
        content.detailItemBusy = content.detailRowsBusy = content.personItemsBusy = true
        tv.pendingNumber = ""
        tv.keys = []
        tv.targetChannel = {}
        tv.waitingForChannels = false
        App.reconnectingLive = App.changingChannel = false
        browse.loadingMore = tv.loading = true
        Integration.beginLibraries()
        Integration.finishLibraries(false)
    }

    function test_pageFocus_data() {
        const cases = []
        for (const name of ["home", "libraryGrid", "search", "Movie", "Series", "Season", "personDetails", "liveTv",
                            "downloads", "watchHistory", "collectionEditor", "accounts", "audioFilters"]) {
            for (const populated of [false, true])
                cases.push({
                               tag: name + (populated ? "-late" : "-empty"),
                               name,
                               populated
                           })
        }
        for (const name of ["settings", "settingsSync", "subtitleSettings", "openSourceNotices", "addProvider",
                            "providerDetails", "remoteControl", "providerScreen"])
            cases.push({
                           tag: name,
                           name
                       })
        return cases
    }

    function reply(data, page) {
        const film = {
            movieId: "fixture:film",
            itemType: "Movie",
            title: "First film",
            playable: true
        }
        switch (data.name) {
        case "audioFilters":
            if (data.populated)
                compare(Settings.setAudioFilterEnabled(Settings.audioFilters[0].id, true, ""), "")
            compare(page.stack.length, data.populated ? 1 : 0)
            break
        case "accounts":
            if (data.populated)
                accounts.providers.accounts = [accounts.account("viewer")]
            compare(page.sources.length, data.populated ? 1 : 0)
            break
        case "home":
            Integration.finishLibraries(data.populated)
            break
        case "libraryGrid":
            if (data.populated)
                rows.append({
                                item: film,
                                loaded: true
                            })
            browse.loadingMore = false
            break
        case "search":
            verify(SurfaceFixture.finishSearch("film", data.populated ? "results" : "empty"))
            tryCompare(Search, "busy", false)
            break
        case "Movie":
        case "Series":
        case "Season":
            if (data.populated) {
                content.detailItem = Object.assign({}, page.routeItem, {
                                                       overview: "Details received"
                                                   })
                if (data.name !== "Movie") {
                    const type = data.name === "Series" ? "Season" : "Episode"
                    rows.append({
                                    item: {
                                        movieId: "fixture:row",
                                        title: type,
                                        itemType: type
                                    },
                                    loaded: true
                                })
                }
            }
            content.detailItemBusy = content.detailRowsBusy = false
            content.detailRowsChanged()
            break
        case "personDetails":
            if (data.populated) {
                rows.append({
                                item: film,
                                loaded: true
                            })
                content.personItemRows = [
                            {
                                model: rows,
                                key: "movies",
                                title: "Films",
                                kind: "poster"
                            }
                        ]
            }
            content.personItemsBusy = false
            break
        case "liveTv":
            if (data.populated)
                rows.append({
                                item: {
                                    movieId: "fixture:channel",
                                    title: "Channel",
                                    channelNumber: "1"
                                }
                            })
            tv.loading = false
            break
        case "downloads":
            if (data.populated)
                page.downloads = {
                    jobs: [
                        {
                            id: "job",
                            itemId: "film",
                            title: "Film",
                            state: "queued",
                            received: 0,
                            total: 0
                        }
                    ],
                    selectionItemId: "",
                    selectionEpisodes: {},
                    selectionAbout: {},
                    enabled: true,
                    mobile: false,
                    destination: "",
                    canChooseFolder: false,
                    problem: "",
                    close: () => Downloads.close()
                }
            tryCompare(findChild(page, "downloadsList"), "count", data.populated ? 1 : 0)
            break
        case "collectionEditor":
            if (data.populated)
                editor.entries = [
                            {
                                entryId: "1",
                                title: "First film"
                            }
                        ]
            editor.busy = false
            editor.entriesUpdated(true)
            break
        case "watchHistory":
            if (data.populated)
                history.append({
                                   historyAccountId: "account",
                                   historyItemId: "film",
                                   historyTitle: "Film",
                                   historySeries: "",
                                   historyEpisode: "",
                                   historyArtwork: {},
                                   historyPosition: 0,
                                   historyDuration: 0,
                                   historyCompleted: true,
                                   historyLastWatched: new Date(),
                                   historyResume: 0
                               })
            break
        }
    }

    function openPage(shell, name) {
        if (name === "home")
            return shell.activePage
        if (name === "downloads") {
            shell.openDownloads("")
            tryCompare(shell.activeTarget, "objectName", "downloadsDialog")
            return shell.activeTarget
        }
        let route = name
        const args = {}
        if (["Movie", "Series", "Season"].includes(name)) {
            route = "itemDetails"
            args.itemId = "fixture:title"
            args.itemType = name
            args.returnRoute = "home"
        } else if (name === "liveTv")
            args.tab = "channels"
        else if (name === "personDetails")
            args.personId = "fixture:person"
        else if (name === "providerScreen")
            args.context = Integration.picker
        shell.pushRoute(route, args)
        tryCompare(shell, "chromeRoute", route)
        if (name === "search") {
            Search.setQuery("film")
            Search.submit()
            tryCompare(Search, "busy", true)
        }
        return shell.activePage
    }

    function checkFocus(owner, stage) {
        verify(owner, stage)
        tryVerify(() => {
            const focus = testCase.Window.activeFocusItem
            return owner.activeFocus && focus && focus.visible && focus.enabled && focus.width > 0 && focus.height > 0
        }, 2000, stage + " in " + owner)
    }

    // Home's list creates a row with its next layout, not with the page.
    function homeLibraryRow(shell) {
        let row = null
        tryVerify(() => row = findChild(shell.activePage, "libraryMediaRow"), 5000, "Home shows its libraries")
        return row
    }

    function openHome() {
        Router.reset("home")
        App.initialized = true
        host.active = true
        const shell = host.item
        tryVerify(() => shell.activePage && shell.chromeRoute === "home")
        const stack = findChild(shell, "shellRouteStack")
        stack.startupSettled = true
        tryCompare(shell, "overlayInputOwned", false)
        return shell
    }

    Component {
        id: picker
        Pages.DesktopFileDialog {
            options: FileDialog.DontUseNativeDialog
        }
    }

    function test_pageLoadsBehindWindow_data() {
        const cases = [
                  {
                      tag: "menu"
                  },
                  {
                      tag: "sheet"
                  }
              ]
        for (const route of ["libraryGrid", "search", "openSourceNotices", "subtitleSettings"])
            cases.push({
                           tag: "files-" + route,
                           route
                       })
        return cases
    }

    function test_pageLoadsBehindWindow(data) {
        const sheet = data.tag === "sheet"
        const route = data.route || "libraryGrid"
        const dialog = data.route ? createTemporaryObject(picker, testCase) : null
        const coarse = Metrics.coarsePointer
        try {
            if (sheet) {
                testCase.width = 390
                Spool.Platform.touchscreen = true
            }
            const shell = openHome()
            const stack = findChild(shell, "shellRouteStack")
            // Pause between asking for the page and loading it.
            stack.ready = false
            shell.pushRoute(route, route === "subtitleSettings" ? {
                                                                      rowKey: "subtitles/scalePercent"
                                                                  } : {})
            Metrics.keyboardFocusActive = true
            Metrics.coarsePointer = false
            if (data.route) {
                verify(dialog)
                dialog.open()
                tryVerify(() => dialog.visible && !shell.activeFocus && testCase.Window.activeFocusItem)
            } else {
                verify(shell.openItemMenu({
                                              movieId: "fixture:film",
                                              itemType: "Movie",
                                              title: "Film"
                                          }))
                checkFocus(findChild(shell, "contextMenuList"), "open menu")
                compare(findChild(shell, "itemContextMenuPanel").sheet, sheet)
            }
            verify(waitForPolish(shell.Window.window))
            const control = testCase.Window.activeFocusItem
            stack.beginStartup()
            tryCompare(shell, "chromeRoute", route)
            verify(waitForPolish(shell.Window.window))
            compare(testCase.Window.activeFocusItem, control)
            if (dialog)
                dialog.reject()
            else
                keyClick(Qt.Key_Back)
            checkFocus(route === "libraryGrid" ? findChild(shell.activePage, "libraryResultsGrid") : shell.activePage,
                       "new page after dismissal")
        } finally {
            if (dialog)
                dialog.close()
            testCase.width = 1280
            Metrics.coarsePointer = coarse
        }
    }

    function test_tvBackAfterPicture_data() {
        return [
                    {
                        tag: "hidden"
                    },
                    {
                        tag: "controls"
                    },
                    {
                        tag: "slow"
                    },
                    {
                        tag: "burst"
                    },
                    {
                        tag: "used in the guard"
                    },
                    {
                        tag: "used"
                    }
                ]
    }

    function test_tvBackAfterPicture(data) {
        const shell = openHome()
        const burst = data.tag === "burst"
        App.playbackStarting = true
        const used = data.tag.startsWith("used")
        Player.backAllowed = burst || data.tag === "slow" || data.tag === "used"
        if (burst) {
            App.startingPlayItemId = "fixture:film"
            keyClick(Qt.Key_Back)
            compare(App.startingPlayItemId, "")
        }
        Player.mediaKind = "video"
        Player.sessionActive = Player.visible = Player.fileLoaded = true
        App.playbackStarting = false
        tryVerify(() => shell.playbackTarget?.overlay)
        const overlay = shell.playbackTarget.overlay
        if (data.tag === "hidden" || burst)
            overlay.hideControls()
        else
            verify(overlay.controlsVisible, "the opening controls are still up")
        if (used) {
            keyClick(Qt.Key_Down)
            compare(overlay.focusZone, "actions")
            keyClick(Qt.Key_Back)
            verify(Player.visible, "Back only hides controls the viewer has used")
            verify(!overlay.controlsVisible)
        }
        if (burst) {
            keyClick(Qt.Key_Back)
            keyClick(Qt.Key_Back)
            verify(Player.visible, "the burst only calls off the start")
            tryCompare(shell.startBack, "running", false)
        }
        keyClick(Qt.Key_Back)
        verify(!Player.visible, "a fresh Back stops the film")
    }

    QtObject {
        id: liveCapabilities
        readonly property bool liveTv: true
        readonly property bool groupPlayback: false
    }

    // A channel on its way back takes the channel keys, one press after the
    // other, but only while the player has the screen.
    function test_channelKeysWhileReconnecting() {
        const previous = ProviderCapabilities
        SurfaceFixture.install("ProviderCapabilities", liveCapabilities)
        try {
            const shell = openHome()
            rows.append({
                            item: {
                                title: "Channel 1"
                            },
                            loaded: true
                        })
            emptyRows.append({
                                 loaded: true,
                                 failed: false,
                                 programmes: []
                             })
            tv.loading = false
            tv.targetChannel = {
                channelNumber: "7",
                title: "Horizon"
            }
            const bar = findChild(shell, "shellMiniPlayer")
            Player.mediaKind = "video"
            Player.live = Player.backAllowed = Player.fileLoaded = Player.sessionActive = Player.visible = true
            tryVerify(() => shell.playerExpanded)
            App.playbackTransition = App.playbackStarting = App.reconnectingLive = true
            Player.visible = Player.sessionActive = false
            keyClick(Qt.Key_PageUp)
            compare(tv.keys, ["up"])
            App.playbackStarting = App.reconnectingLive = false
            App.changingChannel = true
            keyClick(Qt.Key_PageUp)
            compare(tv.keys, ["up", "up"], "the next press counts while the first one gathers")
            const overlay = findChild(shell, "shellBusyOverlay")
            tryVerify(() => overlay.item)
            compare(overlay.item.text, "7 · Horizon")
            verify(overlay.item.cancellable)
            tv.waitingForChannels = true
            compare(overlay.item.text, "Loading channels…")

            App.changingChannel = App.playbackTransition = false
            Player.visible = Player.sessionActive = true
            tryVerify(() => shell.playerExpanded)
            keyClick(Qt.Key_Guide)
            tryVerify(() => bar.visible && shell.chromeRoute === "liveTv")
            App.playbackTransition = App.playbackStarting = App.reconnectingLive = true
            Player.visible = Player.sessionActive = false
            shell.activePage.focusEntry()
            tv.keys = []
            keyClick(Qt.Key_1)
            compare(tv.keys, ["find 1"], "in the bar, a number finds a channel in the guide")
            keyClick(Qt.Key_PageUp)
            compare(tv.keys, ["find 1"], "and the page keys belong to the page")
        } finally {
            App.playbackTransition = App.playbackStarting = App.reconnectingLive = App.changingChannel = false
            host.active = false
            Player.live = false
            emptyRows.clear()
            SurfaceFixture.install("ProviderCapabilities", previous)
        }
    }

    function test_liveGuide_data() {
        const cases = []
        for (const device of ["desktop", "phone", "tablet", "tv"])
            for (const path of ["button", "key", "back"])
                cases.push({
                               tag: device + "-" + path,
                               device,
                               path
                           })
        // Back also stops a channel after returning from a remote Guide command.
        for (const device of ["phone", "tv"])
            cases.push({
                           tag: device + "-remote",
                           device,
                           path: "remote"
                       })
        return cases
    }

    function test_liveGuide(data) {
        const previous = ProviderCapabilities
        const coarse = Metrics.coarsePointer
        SurfaceFixture.install("ProviderCapabilities", liveCapabilities)
        Spool.Platform.isTV = data.device === "tv"
        Spool.Platform.hasDesktopPointer = data.device === "desktop"
        Spool.Platform.touchscreen = !Spool.Platform.isTV && !Spool.Platform.hasDesktopPointer
        const size = {
            phone: [390, 844],
            tablet: [1024, 768],
            desktop: [1280, 720],
            tv: [1920, 1080]
        }[data.device]
        width = size[0]
        height = size[1]
        try {
            const shell = openHome()
            for (let i = 1; i <= 2; ++i) {
                rows.append({
                                item: {
                                    title: "Channel " + i
                                },
                                loaded: true
                            })
                emptyRows.append({
                                     loaded: true,
                                     failed: false,
                                     programmes: []
                                 })
            }
            tv.loading = false
            Player.embeddedVideoOutput = !Spool.Platform.isTV
            Player.mediaKind = "video"
            Player.title = "Channel 1"
            Player.live = Player.backAllowed = Player.fileLoaded = Player.sessionActive = Player.visible = true
            tryVerify(() => shell.playbackTarget?.overlay?.guideAvailable)
            const overlay = shell.playbackTarget.overlay
            if (data.path === "button") {
                overlay.actionIndex = overlay.barActions.indexOf("guide")
                verify(overlay.actionIndex >= 0)
                overlay.activateAction()
            } else if (data.path === "remote")
                shell.handleRemoteUiAction("guide")
            else
                keyClick(data.path === "key" ? Qt.Key_Guide : Qt.Key_Back)
            if (data.path === "back")
                shell.pushRoute("liveTv", {
                                    tab: "guide"
                                })
            tryVerify(() => shell.activePage?.tab === "guide" && !shell.playerExpanded)
            const bar = findChild(shell, "shellMiniPlayer")
            if (data.path === "back") {
                verify(!Player.visible && !bar.visible, "opening Guide after Back must leave the channel stopped")
                return
            }
            verify(Player.visible && bar.visible, "channel still playing in the bar")
            compare(bar.showVideo, Player.embeddedVideoOutput)
            const grid = findChild(shell.activePage, "liveTvGuideRows")
            tryVerify(() => grid?.currentItem && !bar.activeFocus)
            // A finger and the Back gesture leave keyboard focus asleep.
            if (!Metrics.keyboardFocusActive)
                keyClick(Qt.Key_Down)
            tryVerify(() => grid.activeFocus)
            const guide = findChild(shell.activePage, "liveTvGuide")
            const start = guide.windowStartMs
            keyClick(Qt.Key_AudioForward)
            compare(guide.windowStartMs, guide.shiftDay(start, 1))
            keyClick(Qt.Key_AudioRewind)
            compare(guide.windowStartMs, start)
            keyClick(Qt.Key_Down)
            tryCompare(grid, "currentIndex", 1)
            keyClick(Qt.Key_Return)
            tryCompare(tv, "tuned", 1)
            verify(!Player.paused && bar.visible)
            findChild(shell.activePage, "liveTvChannelsTab").clicked()
            compare(shell.activePage.tab, "channels")
            keyClick(Qt.Key_Back)
            tryVerify(() => shell.playerExpanded && !bar.visible)
            verify(!overlay.canMinimize)
            if (data.path === "remote") {
                keyClick(Qt.Key_Back)
                verify(!Player.visible && !bar.visible, "Back in the full player stops live video")
                return
            }
            keyClick(Qt.Key_Guide)
            tryVerify(() => shell.activePage.tab === "guide" && grid.activeFocus && bar.visible)
            keyClick(Qt.Key_Back)
            tryVerify(() => shell.playerExpanded && !bar.visible)
            keyClick(Qt.Key_Guide)
            tryVerify(() => grid.activeFocus && bar.visible)
            keyClick(Qt.Key_MediaStop)
            tryVerify(() => !Player.visible && !bar.visible)
        } finally {
            host.active = false
            tv.tuned = -1
            Player.embeddedVideoOutput = Player.live = false
            Player.title = "Song"
            emptyRows.clear()
            Spool.Platform.isTV = true
            Spool.Platform.hasDesktopPointer = false
            width = 1280
            height = 720
            Metrics.coarsePointer = coarse
            SurfaceFixture.install("ProviderCapabilities", previous)
        }
    }

    // Opened from the grid, a folder is a place of its own with the list it
    // is in behind it.
    function test_backLeavesAFolderForTheListItIsIn() {
        App.visit = 1
        const shell = openHome()
        const page = openPage(shell, "libraryGrid")
        for (let row = 0; row < 4; ++row)
            rows.append({
                            movieId: "fixture:folder" + row,
                            itemType: "Folder",
                            item: {
                                movieId: "fixture:folder" + row,
                                title: "Folder " + row,
                                itemType: "Folder"
                            },
                            loaded: true
                        })
        browse.loadingMore = false
        const grid = findChild(page, "libraryResultsGrid")
        const open = row => {
            tryVerify(() => grid.currentIndex === 0 && grid.currentItem && grid.currentItem.activeFocus)
            for (let step = 0; step < row; ++step)
                keyClick(Qt.Key_Right)
            tryVerify(() => grid.currentIndex === row && grid.currentItem && grid.currentItem.activeFocus)
            keyClick(Qt.Key_Return)
        }
        open(2)
        compare(App.visit, 2)
        open(1)
        compare(App.visit, 3)
        tryCompare(grid, "currentIndex", 0)
        for (const [visit, row] of [[2, 1], [1, 2]]) {
            keyClick(Qt.Key_Back)
            compare(shell.route, "libraryGrid")
            compare(App.browsed, visit, "Back shows the list the folder is in")
            tryVerify(() => grid.currentIndex === row && grid.currentItem && grid.currentItem.activeFocus, 5000,
            "on that folder")
        }
        keyClick(Qt.Key_Back)
        tryCompare(shell, "chromeRoute", "home")
    }

    function minimizeFromGrid() {
        const shell = openHome()
        const stack = findChild(shell, "shellRouteStack")
        const page = openPage(shell, "libraryGrid")
        reply({
                  name: "libraryGrid",
                  populated: true
              }, page)
        rows.append({
                        item: {
                            movieId: "fixture:other",
                            title: "Another",
                            itemType: "Movie"
                        },
                        loaded: true
                    })
        const grid = findChild(page, "libraryResultsGrid")
        tryVerify(() => grid.currentItem && grid.currentItem.activeFocus)
        keyClick(Qt.Key_Right)
        tryCompare(grid, "currentIndex", 1)
        const card = grid.currentItem
        PlayQueue.currentEntry = {
            itemType: "Audio",
            title: "Song"
        }
        Player.mediaKind = "audio"
        Player.visible = Player.fileLoaded = true
        tryCompare(shell, "playerExpanded", true)
        keyClick(Qt.Key_Back)
        const bar = findChild(shell, "shellMiniPlayer")
        tryVerify(() => bar.visible && Player.visible)
        compare(stack.y + stack.height, bar.y)
        checkFocus(card, "return from player")
        return {
            shell,
            bar,
            card
        }
    }

    function test_browseWithMusic_data() {
        return [
                    {
                        tag: "folded",
                        w: 362,
                        h: 926
                    },
                    {
                        tag: "phone",
                        w: 412,
                        h: 915
                    },
                    {
                        tag: "open",
                        w: 984,
                        h: 1092
                    },
                    {
                        tag: "tablet",
                        w: 1200,
                        h: 800
                    },
                    {
                        tag: "desktop",
                        w: 1280,
                        h: 720
                    },
                    {
                        tag: "tv",
                        w: 1920,
                        h: 1080
                    }
                ]
    }

    function test_browseWithMusic(data) {
        const coarse = Metrics.coarsePointer
        Spool.Platform.isTV = data.tag === "tv"
        Spool.Platform.hasDesktopPointer = data.tag === "desktop"
        Spool.Platform.touchscreen = !Spool.Platform.isTV && !Spool.Platform.hasDesktopPointer
        width = data.w
        height = data.h
        try {
            const shell = openHome()
            const stack = findChild(shell, "shellRouteStack")
            const bar = findChild(shell, "shellMiniPlayer")
            PlayQueue.currentEntry = {
                itemType: "Audio",
                title: "Song"
            }
            Player.mediaKind = "audio"
            Player.visible = Player.fileLoaded = true
            tryVerify(() => shell.playerExpanded)
            keyClick(Qt.Key_Back)
            tryVerify(() => bar.visible && Player.visible)
            for (const route of ["home", "libraryGrid", "settings"]) {
                if (route !== "home")
                    openPage(shell, route)
                tryVerify(() => shell.chromeRoute === route && shell.activePage && bar.visible)
                verify(waitForPolish(shell.Window.window))
                compare(stack.y + stack.height, bar.y)
                const nav = findChild(shell, "shellNavigationBar")
                verify(bar.y + bar.height <= (shell.navBarAtBottom ? nav.y : bar.parent.height))
                verify(!shell.navBarAtSide || bar.x >= nav.width)
            }
        } finally {
            host.active = false
            width = 1280
            height = 720
            Spool.Platform.isTV = true
            Spool.Platform.hasDesktopPointer = false
            Metrics.coarsePointer = coarse
        }
    }

    function test_tvMiniPlayerFocus() {
        const {
            shell,
            bar,
            card
        } = minimizeFromGrid()
        keyClick(Qt.Key_Down)
        checkFocus(findChild(bar, "miniPlayerExpand"), "Down from the last row")
        keyClick(Qt.Key_Up)
        checkFocus(card, "Up restores the card")
        keyClick(Qt.Key_Up)
        keyClick(Qt.Key_Up)
        checkFocus(findChild(shell, "shellNavigationBar"), "navigation bar")
        wait(330)
        tryCompare(shell, "heldReleaseKey", 0)
        keyClick(Qt.Key_Up)
        checkFocus(bar, "wrap from navigation")
        keyClick(Qt.Key_Back)
        checkFocus(card, "Back restores the card")
        Player.visible = false
        App.playbackTransition = true
        wait(0)
        verify(bar.visible && !shell.playerHoldsScreen)
        Player.visible = true
        App.playbackTransition = false
        wait(0)
        checkFocus(card, "next song")
        Player.visible = false
        tryVerify(() => !bar.visible)
        checkFocus(card, "end of queue")
    }

    function direction(key, repeat = false) {
        return {
            key,
            isAutoRepeat: repeat,
            modifiers: 0,
            text: "",
            nativeScanCode: 0,
            nativeVirtualKey: 0
        }
    }

    function test_tvHoldUp_data() {
        return [
                    {
                        tag: "unflagged"
                    },
                    {
                        tag: "pairs"
                    },
                    {
                        tag: "flagged"
                    }
                ]
    }

    function test_tvHoldUp(data) {
        const {
            shell,
            bar
        } = minimizeFromGrid()
        shell.webOsScanCodes = true
        const nav = findChild(shell, "shellNavigationBar")
        for (let i = 0; i < 6; ++i) {
            shell.dispatch(direction(Qt.Key_Up, i > 0 && data.tag === "flagged"), "press")
            if (data.tag === "pairs")
                shell.dispatch(direction(Qt.Key_Up), "release")
            wait(40)
            if (i >= 1)
                verify(nav.activeFocus, "hold stops at navigation on press " + i)
        }
        shell.dispatch(direction(Qt.Key_Up), "release")
        wait(330)
        tryCompare(shell, "heldReleaseKey", 0)
        keyClick(Qt.Key_Up)
        checkFocus(bar, "a fresh press wraps")
    }

    function test_tvHoldDownHome() {
        const {
            shell,
            bar
        } = minimizeFromGrid()
        shell.goHome()
        tryCompare(shell, "chromeRoute", "home")
        Integration.finishLibraries(true)
        checkFocus(homeLibraryRow(shell), "Home library")
        shell.dispatch(direction(Qt.Key_Down), "press")
        for (let i = 0; i < 8; ++i) {
            shell.dispatch(direction(Qt.Key_Down, true), "press")
            wait(35)
            verify(!bar.activeFocus, "held Down stops on the last row")
        }
        const last = testCase.Window.activeFocusItem
        shell.dispatch(direction(Qt.Key_Down), "release")
        keyPress(Qt.Key_Down)
        checkFocus(bar, "fresh press at end of Home")
        shell.dispatch(direction(Qt.Key_Down, true), "press")
        shell.dispatch(direction(Qt.Key_Up, true), "press")
        verify(bar.activeFocus)
        keyRelease(Qt.Key_Down)
        keyClick(Qt.Key_Back)
        checkFocus(last, "return to Home")
    }

    function test_tvHoldDownAtEnd_data() {
        const cases = []
        for (const home of [false, true])
            for (const pairs of [false, true])
                cases.push({
                               tag: (home ? "home" : "library") + (pairs ? "-pairs" : "-unflagged"),
                               home,
                               pairs
                           })
        return cases
    }

    function test_tvHoldDownAtEnd(data) {
        const {
            shell,
            bar
        } = minimizeFromGrid()
        shell.webOsScanCodes = true
        if (data.home) {
            shell.goHome()
            tryCompare(shell, "chromeRoute", "home")
            Integration.finishLibraries(true)
            checkFocus(homeLibraryRow(shell), "Home library")
            keyClick(Qt.Key_Down)
            wait(330)
            tryCompare(shell, "heldReleaseKey", 0)
        }
        for (let i = 0; i < 5; ++i) {
            shell.dispatch(direction(Qt.Key_Down), "press")
            if (data.pairs)
                shell.dispatch(direction(Qt.Key_Down), "release")
            wait(40)
            verify(bar.activeFocus, "hold stays on the bar on press " + i)
        }
        shell.dispatch(direction(Qt.Key_Down), "release")
        keyClick(Qt.Key_Up)
        checkFocus(shell.activePage, "Up returns immediately")
    }

    function test_pageIsLeftWithItsPlace() {
        const shell = openHome()
        const page = openPage(shell, "personDetails")
        content.personItemRows = [
                    {
                        model: [
                            {
                                movieId: "fixture:film",
                                itemType: "Movie"
                            }
                        ],
                        key: "movies",
                        title: "Films",
                        kind: "poster"
                    }
                ]
        content.personItemsBusy = false
        tryVerify(() => page.currentMediaItem().movieId === "fixture:film")
        shell.pushRoute("search")
        shell.popRoute("home")
        compare(shell.route, "personDetails")
        compare(JSON.parse(shell.routeArgs.rowKey), ["movies", 0, "fixture:film"])
    }

    function test_tvWaitForDetails() {
        const {
            shell,
            bar
        } = minimizeFromGrid()
        const page = openPage(shell, "Season")
        rows.clear()
        verify(waitForRendering(page))
        verify(page.loadingDetailRows)
        page.focusActionRow()
        keyClick(Qt.Key_Down)
        verify(!bar.activeFocus)
        checkFocus(page, "wait for season rows")
    }

    function test_tvFilmMenuEnd() {
        const {
            shell
        } = minimizeFromGrid()
        Player.visible = false
        const page = openPage(shell, "Movie")
        rows.clear()
        reply({
                  name: "Movie",
                  populated: false
              }, page)
        verify(waitForPolish(page.Window.window))
        compare(page.focusZones(), ["actions"])
        const menu = page.orderedActions().find(action => action.label === "More")
        verify(menu)
        page.focusActionIndex(page.orderedActions().indexOf(menu))
        keyClick(Qt.Key_Return)
        tryCompare(page, "focusZone", "overflow")
        page.focusOverflow(page.overflowOptions().length - 1)
        keyClick(Qt.Key_Down)
        verify(!page.overflowOpen)
        checkFocus(menu, "Down at the end of the menu")
    }

    function test_tvBarFromLastRow_data() {
        return [
                    {
                        tag: "Movie"
                    },
                    {
                        tag: "search"
                    }
                ]
    }

    function test_tvBarFromLastRow(data) {
        const {
            shell,
            bar
        } = minimizeFromGrid()
        const page = openPage(shell, data.tag)
        reply({
                  name: data.tag,
                  populated: true
              }, page)
        verify(waitForPolish(page.Window.window))
        if (data.tag === "search") {
            keyClick(Qt.Key_Down)
            tryVerify(() => page.results && page.results.activeFocus)
            Search.retry()
            verify(Search.busy)
            for (let i = 0; i < 6; ++i)
                keyClick(Qt.Key_Down)
            verify(page.results.activeFocus, "stay in results while another source is answering")
            reply({
                      name: "search",
                      populated: true
                  }, page)
        }
        for (let i = 0; i < 12; ++i) {
            const last = testCase.Window.activeFocusItem
            keyClick(Qt.Key_Down)
            wait(25)
            if (bar.activeFocus) {
                keyClick(Qt.Key_Back)
                checkFocus(last, "return from bar to " + data.tag)
                return
            }
        }
        fail("Down at the end of " + data.tag + " did not reach playback")
    }

    function test_tvBarHintOnce() {
        const {
            shell,
            bar
        } = minimizeFromGrid()
        const text = findChild(shell, "toastMessage")
        compare(text.text, "Still playing. Press Up past the menu for the controls.")
        tryCompare(text, "text", "", 4000)
        bar.expand()
        tryCompare(shell, "playerExpanded", true)
        keyClick(Qt.Key_Back)
        tryCompare(bar, "visible", true)
        compare(text.text, "")
    }

    function test_tvBarKeepsLastCardVisible() {
        const {
            shell,
            bar
        } = minimizeFromGrid()
        const grid = findChild(shell.activePage, "libraryResultsGrid")
        Player.visible = false
        tryCompare(bar, "visible", false)
        for (let i = 2; i < 42; ++i)
            rows.append({
                            item: {
                                movieId: "fixture:" + i,
                                title: "Film " + i,
                                itemType: "Movie"
                            },
                            loaded: true
                        })
        grid.currentIndex = rows.count - 1
        grid.positionViewAtEnd()
        tryVerify(() => grid.currentItem && grid.currentItem.activeFocus)
        const card = grid.currentItem
        const visible = () => card.mapToItem(grid, 0, card.height).y <= grid.height
        tryVerify(visible)
        Player.visible = true
        tryCompare(shell, "playerExpanded", true)
        keyClick(Qt.Key_Back)
        tryCompare(bar, "visible", true)
        checkFocus(card, "last card remains selected")
        tryVerify(visible, 1000, "last card stays above the player")
    }

    function test_libraryScrollSurvivesSongEnd() {
        const {
            shell,
            bar
        } = minimizeFromGrid()
        const grid = findChild(shell.activePage, "libraryResultsGrid")
        for (let i = 2; i < 90; ++i)
            rows.append({
                            item: {
                                movieId: "fixture:" + i,
                                title: "Film " + i,
                                itemType: "Movie"
                            },
                            loaded: true
                        })
        verify(waitForPolish(grid.Window.window))
        // The resize queues ensureCurrentVisible after layout. Let it position
        // the selected card before the pointer scrolls away from it.
        let positioned = false
        Qt.callLater(() => positioned = true)
        tryVerify(() => positioned)
        shell.activePage.beginPointerNavigation(null)
        grid.contentY = grid.originY + grid.cellHeight * 4
        verify(waitForPolish(grid.Window.window))
        const before = grid.contentY
        verify(grid.activeFocus && before > grid.originY, "focus " + grid.activeFocus + ", scroll " + (before
                                                                                                       - grid.originY))
        Player.visible = false
        tryCompare(bar, "visible", false)
        verify(waitForPolish(grid.Window.window))
        compare(grid.contentY, before)
    }

    function test_libraryHeading_data() {
        const cases = []
        for (const w of [336, 411])
            for (const scale of [100, 150])
                cases.push({
                               tag: w + "-" + scale,
                               w,
                               scale
                           })
        return cases
    }

    function test_libraryHeading(data) {
        const {
            shell
        } = minimizeFromGrid()
        const old = Settings.uiScalePercent
        try {
            browse.title = "Evening Sessions Live"
            testCase.width = data.w
            shell.setUiScale(data.scale)
            tryCompare(Metrics, "zoomPercent", data.scale)
            tryCompare(shell.activePage, "width", data.w)
            verify(waitForPolish(shell.activePage.Window.window))
            const title = Utils.text(shell.activePage, browse.title)
            const count = Utils.text(shell.activePage, shell.activePage.headerDetail())
            verify(title && count)
            verify(title.width >= Metrics.scaled(36), "room for the first letters of the library name")
            if (data.w === 411 || data.scale === 100)
                verify(count.width >= count.implicitWidth, "item count needs " + count.implicitWidth + ", got "
                       + count.width)
            const heading = title.parent
            verify(heading.mapToItem(count, heading.width, 0).x <= 0, "chevron clears item count")
        } finally {
            testCase.width = 1280
            shell.setUiScale(old)
            browse.title = "Films"
        }
    }

    function test_tvMiniPlayerReplacement() {
        const {
            shell,
            bar
        } = minimizeFromGrid()
        App.expandPlayerRequested()
        tryVerify(() => shell.playerExpanded && !bar.visible && !bar.localMinimized)
        keyClick(Qt.Key_Back)
        tryCompare(bar, "visible", true)
        Player.mediaKind = "video"
        wait(0)
        verify(!shell.playerExpanded && bar.visible, "a queued film takes no screen from the page")
    }

    function test_browseWhileAFilmPlays_data() {
        return [
                    {
                        tag: "phone",
                        size: [390, 844]
                    },
                    {
                        tag: "tablet",
                        size: [1024, 768]
                    },
                    {
                        tag: "desktop",
                        size: [1280, 720]
                    },
                    {
                        tag: "tv",
                        size: [1920, 1080]
                    }
                ]
    }

    function test_browseWhileAFilmPlays(data) {
        const tvSet = data.tag === "tv"
        const coarse = Metrics.coarsePointer
        Spool.Platform.isTV = tvSet
        Spool.Platform.hasDesktopPointer = data.tag === "desktop"
        Spool.Platform.touchscreen = !tvSet && data.tag !== "desktop"
        width = data.size[0]
        height = data.size[1]
        try {
            const shell = openHome()
            PlayQueue.currentEntry = {
                itemType: "Movie",
                title: "The Crossing"
            }
            Player.embeddedVideoOutput = !tvSet
            Player.mediaKind = "video"
            Player.title = "The Crossing"
            Player.positionSeconds = 1200
            Player.backAllowed = Player.fileLoaded = Player.sessionActive = Player.visible = true
            tryVerify(() => shell.playbackTarget?.overlay)
            const overlay = shell.playbackTarget.overlay
            const bar = findChild(shell, "shellMiniPlayer")
            verify(!shell.navBar?.visible)
            // The remote's button, or the arrow for a finger and a mouse.
            compare(overlay.barActions.includes("browse"), !Spool.Platform.touchscreen)
            const browse = () => {
                if (tvSet) {
                    overlay.actionIndex = overlay.barActions.indexOf("browse")
                    overlay.activateAction()
                } else {
                    overlay.showControls("timeline")
                    const arrow = findChild(overlay, "playerBackButton")
                    tryVerify(() => arrow.visible && arrow.width > 0)
                    mouseClick(arrow)
                }
                tryVerify(() => bar.visible && !shell.playerExpanded)
            }
            browse()
            for (const route of ["search", "libraryGrid", "home"]) {
                if (route === "home")
                    shell.handleRemoteUiAction("home")
                else
                    shell.pushRoute(route)
                tryCompare(shell, "chromeRoute", route)
                verify(Player.visible && Player.sessionActive && bar.visible, "the film goes on beside " + route)
                compare(bar.showVideo, !tvSet)
            }
            compare(shell.somethingPlays, true)
            bar.expand()
            tryVerify(() => shell.playerExpanded && !bar.visible)
            verify(Player.visible && !Player.paused)
            compare(Player.positionSeconds, 1200)

            // Between two queued films the bar stays, and Back in the full player ends the film.
            browse()
            App.playbackTransition = true
            Player.visible = false
            wait(0)
            verify(bar.visible && !shell.playerHoldsScreen)
            Player.visible = true
            App.playbackTransition = false
            wait(0)
            verify(bar.visible && !shell.playerExpanded)
            bar.expand()
            tryVerify(() => shell.playerExpanded)
            overlay.hideControls()
            keyClick(Qt.Key_Back)
            tryVerify(() => !Player.visible && !bar.visible)
        } finally {
            host.active = false
            Player.embeddedVideoOutput = false
            Player.title = "Song"
            Player.positionSeconds = 0
            Spool.Platform.isTV = true
            Spool.Platform.hasDesktopPointer = false
            Spool.Platform.touchscreen = false
            width = 1280
            height = 720
            Metrics.coarsePointer = coarse
        }
    }

    function test_guideOwnsSeekKeysBeforeMiniPlayer() {
        const {
            shell,
            bar
        } = minimizeFromGrid()
        verify(bar.canSeek)
        Player.positionSeconds = 30
        keyClick(Qt.Key_AudioForward)
        compare(Player.positionSeconds, 40)
        keyClick(Qt.Key_AudioRewind)
        compare(Player.positionSeconds, 30)

        tv.loading = false
        shell.pushRoute("liveTv", {
                            tab: "guide"
                        })
        tryVerify(() => shell.activePage?.tab === "guide" && bar.visible)
        const guide = findChild(shell.activePage, "liveTvGuide")
        tryVerify(() => guide?.gridFocused)
        const start = guide.windowStartMs
        tv.pendingNumber = "1"
        keyClick(Qt.Key_AudioForward)
        compare(guide.windowStartMs, guide.shiftDay(start, 1))
        compare(tv.pendingNumber, "")
        compare(Player.positionSeconds, 30)
        keyClick(Qt.Key_AudioRewind)
        compare(guide.windowStartMs, start)
        compare(Player.positionSeconds, 30)
    }

    function test_tvMiniPlayerMediaKeys_data() {
        return [
                    {
                        tag: "page"
                    },
                    {
                        tag: "field",
                        field: true
                    }
                ]
    }

    function test_tvMiniPlayerMediaKeys(data) {
        const {
            shell,
            bar,
            card
        } = minimizeFromGrid()
        if (data.field) {
            shell.pushRoute("search")
            tryCompare(shell, "chromeRoute", "search")
            tryVerify(() => shell.textInputActive)
        }
        const focused = testCase.Window.activeFocusItem
        keyClick(Qt.Key_MediaPause)
        compare(Player.paused, true)
        keyClick(Qt.Key_MediaPause)
        compare(Player.paused, true)
        keyClick(Qt.Key_MediaPlay)
        compare(Player.paused, false)
        keyClick(Qt.Key_MediaPlay)
        compare(Player.paused, Qt.platform.os === "linux")
        keyClick(Qt.Key_Pause)
        compare(Player.paused, true)
        keyClick(Qt.Key_MediaTogglePlayPause)
        compare(Player.paused, false)
        keyClick(Qt.Key_MediaNext)
        compare(App.lastStep, 1)
        keyClick(Qt.Key_MediaPrevious)
        compare(App.lastStep, -1)
        keyClick(Qt.Key_MediaStop)
        tryVerify(() => !Player.visible && !bar.visible)
        checkFocus(focused, "transport keeps focus")
    }

    function openPlayerWithNotice() {
        Router.reset("home")
        App.initialized = true
        host.active = true
        const shell = host.item
        tryVerify(() => shell.activePage && shell.chromeRoute === "home")
        findChild(shell, "shellRouteStack").startupSettled = true
        Player.sessionActive = Player.visible = true
        tryVerify(() => shell.playbackTarget?.overlay)
        shell.showToastAction("Subtitle appearance reset", "Undo", function () {})
        verify(waitForPolish(shell.Window.window))
        return shell.playbackTarget.overlay
    }

    function test_dropOverPlayingVideoKeepsKeyboardFocus() {
        Spool.Platform.isTV = false
        Spool.Platform.hasDesktopPointer = true
        try {
            const shell = openHome()
            Player.mediaKind = "video"
            Player.sessionActive = Player.visible = Player.fileLoaded = true
            tryVerify(() => shell.playbackTarget?.overlay && shell.playbackTarget.activeFocus)
            const dialog = shell.fileDropDialog
            verify(dialog)
            dialog.showPhase("media")
            tryVerify(() => dialog.visible && dialog.buttons.length >= 2)
            // Let both the dialog's initial focus and any deferred regain run.
            wait(50)
            keyClick(Qt.Key_Right)
            wait(50)
            verify(dialog.buttons[1].activeFocus, "Play now keeps focus after Right")
            keyClick(Qt.Key_Escape)
            tryVerify(() => !dialog.visible && shell.playbackTarget.activeFocus)
        } finally {
            host.active = false
            Spool.Platform.hasDesktopPointer = false
            Spool.Platform.isTV = true
        }
    }

    function test_noticeClearsPlayerPanelsAndMenus() {
        const overlay = openPlayerWithNotice()
        const notice = findChild(host.item, "toastSurface")
        const top = () => notice.mapToItem(host.item, 0, 0).y
        verify(notice.visible && top() < height / 4)
        overlay.openQueuePanel()
        verify(waitForPolish(overlay.Window.window))
        verify(notice.visible && top() > height / 2)
        overlay.closeQueuePanel()
        verify(top() < height / 4)
        overlay.openMenu("debug")
        verify(top() > height / 2)
    }

    function test_noticeClearsPlayerRightInset() {
        const overlay = openPlayerWithNotice()
        const chrome = findChild(overlay, "playerHud").parent
        const notice = findChild(host.item, "toastSurface")
        chrome.anchors.leftMargin = 20
        chrome.anchors.rightMargin = 80
        verify(chrome.width < host.width)
        compare(notice.mapToItem(chrome, notice.width, 0).x, chrome.width - Metrics.pageMarginPx)
    }

    function test_searchGrid_data() {
        return [
                    {
                        tag: "remote"
                    },
                    {
                        tag: "mouse"
                    },
                    {
                        tag: "touch"
                    },
                    {
                        tag: "retry"
                    }
                ]
    }

    function test_searchGrid(data) {
        Spool.Platform.touchscreen = data.tag === "touch"
        SurfaceFixture.installSearchGrid(App)
        Router.reset("home")
        App.initialized = true
        host.active = true
        const shell = host.item
        tryVerify(() => shell.activePage && shell.chromeRoute === "home")
        findChild(shell, "shellRouteStack").startupSettled = true
        tryCompare(shell, "overlayInputOwned", false)
        shell.pushRoute("search")
        tryCompare(shell, "chromeRoute", "search")
        const page = shell.activePage
        Search.search("Pilot")
        tryVerify(() => !Search.busy && Search.movieResults.count === 3 && Search.episodeResults.count === 80)
        verify(waitForPolish(page.Window.window))
        keyClick(Qt.Key_Down)
        tryVerify(() => page.results && page.results.activeFocus)
        keyClick(Qt.Key_Down)
        tryVerify(() => page.results.currentRow() && page.results.currentRow().title === "Episodes"
                        && page.results.currentRow().selectionVisiblyUsable(page.results))
        const row = page.results.currentRow()
        for (let i = 0; i < 80; ++i)
            keyClick(Qt.Key_Right)
        tryVerify(() => row.currentCard() && row.currentCard().objectName === "mediaRowSeeAllCard"
                        && row.selectionVisiblyUsable(page.results))
        keyClick(Qt.Key_Left)
        compare(page.currentMediaItem().title, "Pilot 80")
        keyClick(Qt.Key_Right)
        const card = row.currentCard()
        const x = row.contentX
        const y = page.results.contentY
        if (data.tag === "retry")
            SurfaceFixture.addOfflineSearchAccount()
        if (data.tag === "touch") {
            const finger = touchEvent(card)
            finger.press(0, card, card.width / 2, card.height / 2).commit()
            finger.release(0, card, card.width / 2, card.height / 2).commit()
        } else if (data.tag === "mouse")
            mouseClick(card)
        else
            keyClick(Qt.Key_Return)
        tryCompare(shell, "chromeRoute", "libraryGrid")
        const grid = findChild(shell.activePage, "libraryResultsGrid")
        tryCompare(grid, "count", 200)
        tryVerify(() => grid.currentItem && grid.currentItem.item.title === "Pilot 1")
        if (data.tag === "retry") {
            tryVerify(() => shell.activePage.search.warning.includes("Kitchen") && !shell.activePage.search.busy)
            keyClick(Qt.Key_Up)
            tryVerify(() => !grid.activeFocus)
            keyClick(Qt.Key_Return)
            tryCompare(grid, "count", 201)
            compare(shell.activePage.search.warning, "")
        }
        keyClick(Qt.Key_Back)
        tryCompare(shell, "chromeRoute", "search")
        compare(Search.query, "Pilot")
        tryCompare(row, "contentX", x)
        compare(page.results.contentY, y)
        tryCompare(row, "activeFocus", true)
        compare(row.currentCard(), card)
    }

    function test_pageFocus(data) {
        const name = data.name
        if (name === "providerScreen") {
            Integration.startProtected()
            tryVerify(() => Integration.picker !== null)
        }
        if (name === "audioFilters") {
            for (const filter of Settings.audioFilterStack(""))
                compare(Settings.removeAudioFilterFromStack(filter.id, ""), "")
        }
        if (name === "home")
            Integration.beginLibraries()
        if (name === "accounts") {
            // Keep this a signed-in session while the list of people fills.
            accounts.providers.hasAccounts = true
            SurfaceFixture.install("Providers", accounts.providers)
        }
        Router.reset("home")
        App.initialized = true
        host.active = true
        const shell = host.item
        tryVerify(() => shell.activePage && shell.chromeRoute === "home")
        findChild(shell, "shellRouteStack").startupSettled = true
        tryCompare(shell, "overlayInputOwned", false)
        const page = openPage(shell, name)
        verify(waitForRendering(shell))
        wait(0)
        const grid = findChild(page, "libraryResultsGrid")
        checkFocus(name === "libraryGrid" ? grid : page, "before reply")
        if (name === "accounts")
            checkFocus(findChild(page, "addAccountButton"), "empty accounts")
        const first = testCase.Window.activeFocusItem
        reply(data, page)
        wait(0)
        // An empty Home says why, and its button is the way on.
        const homeTarget = () => name === "home" && data.populated ? findChild(page, "libraryMediaRow") :
                                                                     shell.activePage.headerAction
        checkFocus(name === "home" ? homeTarget() : page, "after reply")
        if (name === "libraryGrid") {
            verify(grid.activeFocus)
            compare(grid.count, data.populated ? 1 : 0)
            if (data.populated) {
                tryCompare(grid, "currentIndex", 0)
                tryVerify(() => grid.currentItem && grid.currentItem.activeFocus)
                compare(grid.currentItem.item.title, "First film")
            }
        } else if (name === "liveTv" && data.populated)
            checkFocus(findChild(page, "liveTvChannelList"), "channels")
        else if (name === "audioFilters")
            checkFocus(findChild(page, "audioFilterMenu"), "filter menu")
        else if (name === "search" || name === "watchHistory" || name === "downloads")
            checkFocus(first, "keep the selected control")
        keyClick(Qt.Key_Back)
        if (name === "search") {
            // First Back leaves text entry, the second leaves Search.
            compare(shell.chromeRoute, "search")
            checkFocus(page, "after leaving the field")
            keyClick(Qt.Key_Back)
        }
        tryCompare(shell, "chromeRoute", "home", 1000)
        tryCompare(Downloads, "opened", false)
        checkFocus(homeTarget(), "after Back")
    }
}
