import QtCore as Core
import QtQuick
import QtQuick.Window
import QtTest
import Spool as Spool
import "../../qml/pages" as Pages
import "../../qml/primitives" as Primitives
import "../../qml/shell" as Shell
import "../../qml/theme"
import "SurfaceTestUtils.js" as Utils

TestCase {
    id: testCase
    name: "ExtensionIntegration"
    width: 1280
    height: 720
    visible: true
    when: windowShown

    Rectangle {
        id: scene
        anchors.fill: parent
        color: Theme.bg
        Pages.SettingsPage {
            id: settingsPage
            anchors.fill: parent
        }
        Pages.SettingsSyncPage {
            id: syncPage
            anchors.fill: parent
            visible: false
        }
        Pages.SubtitleSettingsPanel {
            id: subtitlePage
            anchors.fill: parent
            visible: false
        }
        Pages.RemoteControlPage {
            id: remotePage
            anchors.fill: parent
            visible: false
        }
        Shell.KeyRouter {
            anchors.fill: parent
            activeTarget: conflictPrompt.item
            focus: conflictPrompt.active
            Shell.SettingsConflictPrompt {
                id: conflictPrompt
                syncController: SettingsSync
                available: !shellLoader.active
            }
        }
        Loader {
            id: shellLoader
            anchors.fill: parent
            active: false
            focus: active
            sourceComponent: Shell.AppShell {}
        }
        Shell.ProviderSurface {
            id: surface
            anchors.fill: parent
            visible: context !== null
        }
    }
    Binding {
        target: Metrics
        property: "viewportWidth"
        value: testCase.width
    }
    Binding {
        target: Metrics
        property: "viewportHeight"
        value: testCase.height
    }
    Binding {
        target: Metrics
        property: "zoomPercent"
        value: Settings.uiScalePercent
    }
    Component {
        id: textFieldComponent
        Primitives.TextFieldRow {
            width: 400
            height: 60
        }
    }
    SignalSpy {
        id: announcements
        target: accessibilityProbe
        signalName: "announcement"
    }

    function cycle() {
        const before = Integration.cycles
        SettingsSync.retry()
        tryVerify(() => Integration.cycles > before && !SettingsSync.busy, 10000)
    }
    function state(key) {
        return SettingsSync.states[key] || ({})
    }
    function selectSetting(key) {
        const destination = Settings.settingsSchema.find(row => row.key === key)
        verify(destination, "Setting is absent from the public schema: " + key)
        settingsPage.openCategory(destination.categoryId, key)
        tryCompare(settingsPage, "selectedRowKey", key)
        compare(settingsPage.pageMode, "category")
    }
    function record(identity, key) {
        return Integration.stats(identity).document.entries[key].value
    }
    function capture(name) {
        const path = Integration.capturePath(name)
        if (path.length) {
            waitForRendering(scene)
            const image = grabImage(scene)
            compare(image.width, testCase.width)
            compare(image.height, testCase.height)
            image.save(path)
        }
    }
    function test_conflictInShell() {
        tryVerify(() => Integration.cycles > 0 && !SettingsSync.busy, 10000)
        const key = "theme/accent"
        const before = Settings.values[key]
        // Exercise the remote path without loading the desktop file picker.
        const wasTV = Spool.Platform.isTV
        Spool.Platform.isTV = true
        shellLoader.active = true
        const shell = shellLoader.item
        verify(shell)
        SettingsSync.setSettingEnabled(key, false)
        Settings.setValue(key, "1")
        Integration.changeAccountSetting("first", key, "2")
        SettingsSync.resetSettingOverrides()
        cycle()
        verify(SettingsSync.settingConflicts[key])
        const stack = findChild(shell, "shellRouteStack")
        verify(shell.otherOverlayInputOwned && !shell.playerHoldsScreen)
        compare(shell.activeTarget, stack, "wait for the startup screen to clear")
        App.playbackTransition = true
        stack.startupSettled = true
        tryCompare(shell, "otherOverlayInputOwned", false)
        verify(shell.playerHoldsScreen && !shell.playerExpanded)
        compare(shell.activeTarget, stack, "the next episode still owns the screen")
        compare(shell.overlayInputOwned, false)
        App.playbackTransition = false
        tryVerify(() => shell.activeTarget !== stack && shell.activeTarget.buttons[0].activeFocus)
        keyClick(Qt.Key_Down)
        verify(shell.activeTarget.buttons[1].activeFocus)
        keyClick(Qt.Key_Back)
        tryCompare(shell, "activeTarget", stack)
        compare(SettingsSync.status, "conflict")
        compare(record("first", key), "2")
        SettingsSync.retry()
        tryVerify(() => shell.activeTarget !== stack && shell.activeTarget.buttons[0].activeFocus)
        verify(shell.back())
        compare(shell.activeTarget, stack)
        compare(SettingsSync.status, "conflict")
        SettingsSync.retry()
        tryVerify(() => shell.activeTarget !== stack && shell.activeTarget.buttons[0].activeFocus)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Select)
        compare(shell.activeTarget, stack)
        shellLoader.active = false
        Spool.Platform.isTV = wasTV
        tryVerify(() => record("first", key) === "1")
        Settings.setValue(key, before)
        cycle()
        // The upload above may still have been waiting for its readback.
        tryVerify(() => record("first", key) === before && state(key).status === "synced", 5000,
        "The next test needs the original accent on both sides")
    }

    function test_backLeavesSearch_data() {
        return [
                    {
                        tag: "field takes the focus",
                        follows: true
                    },
                    {
                        tag: "row is a stop of its own",
                        follows: false
                    }
                ]
    }
    function test_backLeavesSearch(data) {
        // Exercise the shell without loading the desktop file picker.
        const wasTV = Spool.Platform.isTV
        const followed = Theme.textEntryFollowsFocus
        Spool.Platform.isTV = true
        shellLoader.active = true
        try {
            const shell = shellLoader.item
            Theme.textEntryFollowsFocus = data.follows
            const stack = findChild(shell, "shellRouteStack")
            stack.startupSettled = true
            tryCompare(shell, "otherOverlayInputOwned", false)
            const before = shell.route
            shell.pushRoute("search")
            tryCompare(shell, "route", "search")
            const field = createTemporaryObject(textFieldComponent, shell)
            field.focusField()
            tryCompare(shell, "textInputActive", true)
            verify(shell.back())
            if (!data.follows) {
                compare(shell.route, "search", "the first Back only leaves the field")
                compare(shell.textInputActive, false)
                verify(shell.back())
            }
            tryCompare(shell, "route", before)
        } finally {
            shellLoader.active = false
            Theme.textEntryFollowsFocus = followed
            Spool.Platform.isTV = wasTV
        }
    }

    // The dialog owns the keys while it is up, and goes with its page.
    function test_playProblemInShell() {
        const wasTV = Spool.Platform.isTV
        Spool.Platform.isTV = true
        shellLoader.active = true
        const shell = shellLoader.item
        verify(shell)
        const stack = findChild(shell, "shellRouteStack")
        stack.startupSettled = true
        tryCompare(shell, "otherOverlayInputOwned", false)
        const route = shell.route
        const start = Router.route
        function fail() {
            App.playProblem = {
                "itemId": "den:film",
                "accountId": "den",
                "sourceName": "Den",
                "issue": {
                    "code": "http_403",
                    "severity": "error",
                    "summary": "Den doesn't allow this account to play this title.",
                    "details": [],
                    "action": "",
                    "actionLabel": ""
                },
                "retry": false,
                "otherSource": {}
            }
            tryVerify(() => shell.activeTarget && shell.activeTarget.objectName === "playProblemDialog")
        }
        fail()
        for (const key of [Qt.Key_Comma, Qt.Key_K, Qt.Key_F]) {
            keyClick(key, Qt.ControlModifier)
            compare(shell.route, route, "no shortcut opens a page behind the dialog")
        }
        // A question drawn under the dialog waits for its turn.
        shell.providerOverlay = {
            "moduleId": "",
            "component": "",
            "close": function () {}
        }
        compare(shell.activeTarget.objectName, "playProblemDialog")
        verify(shell.back())
        verify(!App.playProblem.itemId && shell.providerOverlay !== null, "Back answers what is on top")
        shell.providerOverlay = null
        fail()
        Router.push("settings")
        tryVerify(() => !App.playProblem.itemId, 2000, "leaving the page closes the dialog")
        // One title's page after another is the same route, and another page.
        Router.reset("itemDetails", {
                         "itemId": "den:film",
                         "title": "Film",
                         "itemType": "Movie"
                     })
        const left = App.pagesLeft
        Router.push("itemDetails", {
                        "itemId": "den:sequel",
                        "title": "Sequel",
                        "itemType": "Movie"
                    })
        verify(App.pagesLeft > left, "the first title's Play does not follow to the next")
        // A Play that waits for a sign-in hears how the sign-in ended.
        for (const signedIn of [false, true]) {
            shell.linkingAccountId = "den"
            Providers.accountSelectionFinished("den", signedIn)
        }
        compare(Array.from(App.signIns), ["den failed", "den"])
        Router.reset(start)
        // Back takes back a Play on its way before it moves any page, the
        // home screen included, which has nowhere to go back to.
        for (const page of ["home", "settings"]) {
            Router.reset("home")
            if (page !== "home")
                Router.push(page)
            tryCompare(shell, "otherOverlayInputOwned", false)
            InputKeys.focus(stack)
            App.startingPlayItemId = "den:film"
            keyClick(Qt.Key_Back)
            compare(App.startingPlayItemId, "", "Back calls the start off from " + page)
            compare(Router.route, page, "and stays there")
            keyClick(Qt.Key_Back)
            compare(Router.route, "home", "the next Back is an ordinary one")
        }
        Router.reset(start)
        shellLoader.active = false
        Spool.Platform.isTV = wasTV
    }

    // The player closes over the page of what it played, which may not be the
    // one it was started from: nobody left anything.
    function test_theEpisodeThatBrokeSaysSoOverItsOwnPage() {
        const shell = openShell(false)
        Router.reset("itemDetails", {
                         "itemId": "den:first",
                         "title": "First",
                         "itemType": "Episode"
                     })
        PlayQueue.currentEntry = {
            "movieId": "den:second",
            "title": "Second",
            "itemType": "Episode"
        }
        Player.sessionActive = true
        Player.visible = true
        tryVerify(() => shell.playerExpanded)
        App.playProblem = {
            "itemId": "den:second",
            "accountId": "den",
            "sourceName": "Den",
            "issue": {
                "code": "stream_broken",
                "summary": "The stream from Den stopped coming through."
            },
            "retry": true
        }
        Player.sessionActive = false
        Player.visible = false
        tryVerify(() => shell.routeArgs.itemId === "den:second")
        compare(App.playProblem.itemId, "den:second", "the page behind the player leaves the dialog open")
        tryVerify(() => shell.activeTarget?.objectName === "playProblemDialog")
        Router.push("settings")
        tryVerify(() => !App.playProblem.itemId, 2000, "leaving that page closes it")
    }

    // The shell with its startup screen gone, on a television or a phone.
    property var platformBefore: null
    property string routeBefore: ""
    // What the shell of a phone leaves behind.
    property var metricsBefore: []
    function openShell(phone) {
        tryVerify(() => Integration.cycles > 0 && !SettingsSync.busy, 10000)
        platformBefore = [Spool.Platform.isTV, Spool.Platform.isMobile, Spool.Platform.hasDesktopPointer]
        routeBefore = Router.route
        metricsBefore = ["mobileLayout", "coarsePointer", "baselinePx", "keyboardFocusActive"].map(name => [name,
        Metrics[name]])
        Spool.Platform.isTV = !phone
        Spool.Platform.isMobile = phone
        Spool.Platform.hasDesktopPointer = false
        App.initialized = true
        shellLoader.active = true
        const stack = findChild(shellLoader.item, "shellRouteStack")
        tryVerify(() => stack.activeItem)
        stack.startupSettled = true
        tryCompare(shellLoader.item, "overlayInputOwned", false)
        tryCompare(shellLoader.item, "activeTarget", stack)
        return shellLoader.item
    }
    function cleanup() {
        if (!platformBefore)
            return
        shellLoader.active = false
        App.initialized = false
        App.startingPlayItemId = ""
        App.cancelPendingPlayback()
        PlayQueue.currentEntry = {}
        Router.reset(routeBefore)
        Downloads.close()
        testCase.width = 1280
        testCase.height = 720
        Spool.Platform.isTV = platformBefore[0]
        Spool.Platform.isMobile = platformBefore[1]
        Spool.Platform.hasDesktopPointer = platformBefore[2]
        Spool.Platform.touchscreen = false
        platformBefore = null
        metricsBefore.forEach(([name, value]) => Metrics[name] = value)
    }

    // The page would otherwise take Back for itself and leave the film coming.
    function test_backCallsOffAPlayBeforeThePageHasIt() {
        const shell = openShell(false)
        shell.pushRoute("settingsSync")
        tryVerify(() => shell.activePage && shell.activePage.advancedExpanded === false)
        const page = shell.activePage
        page.advancedExpanded = true
        App.startingPlayItemId = "den:film"
        keyClick(Qt.Key_Back)
        compare(App.startingPlayItemId, "", "Back is for the film")
        compare(page.advancedExpanded, true, "and leaves the page alone")
        keyClick(Qt.Key_Back)
        compare(page.advancedExpanded, false, "the next one is the page's")
    }

    function test_cancelAStart() {
        const shell = openShell(true)
        const page = shell.activeTarget
        App.playbackStarting = true
        App.busy = true
        const panel = findChild(shell, "shellBusyOverlay")
        verify(!panel.active, "a second quick OK cannot hit Cancel")
        tryVerify(() => panel.item)
        const cancel = findChild(panel.item, "cancelPlaybackStart")
        verify(cancel && cancel.visible && cancel.height >= 48)
        mouseClick(cancel)
        tryCompare(App, "busy", false)
        compare(shell.activeTarget, page)
        App.playbackStarting = true
        App.busy = true
        tryVerify(() => panel.item)
        keyClick(Qt.Key_Back)
        compare(App.playbackStarting, false)
        compare(shell.activeTarget, page)
    }

    TestScreenshot {
        id: screenshot
    }

    function test_cancelWithMusicPlaying() {
        testCase.height = 800
        const shell = openShell(true)
        const mini = findChild(shell, "shellMiniPlayer")
        mini.player = {
            visible: true,
            mediaKind: "audio",
            title: "Night music",
            fileLoaded: true,
            paused: false,
            durationSeconds: 180,
            positionSeconds: 65,
            seekable: true
        }
        mini.localMinimized = true
        tryVerify(() => mini.visible && mini.canMinimize)
        App.busyText = "Starting…"
        App.playbackStarting = true
        App.busy = true
        const panel = findChild(shell, "shellBusyOverlay")
        tryVerify(() => panel.item)
        const cancel = findChild(panel.item, "cancelPlaybackStart")
        verify(cancel.visible)
        verify(waitForPolish(shell.Window.window))
        waitForRendering(shell)
        screenshot.save(testCase, shell, "r2-cancel-music")
        mouseClick(cancel)
        tryCompare(App, "busy", false)
        verify(mini.visible)
        App.busyText = ""
    }

    // The next item covers the screen while it loads, so Back is about that
    // one, not the page nobody sees.
    function test_backWhileTheNextItemLoads_data() {
        return [
                    {
                        tag: "film on a television",
                        phone: false,
                        type: "Movie",
                        gap: true,
                        route: "itemDetails"
                    },
                    {
                        tag: "film on a phone",
                        phone: true,
                        type: "Movie",
                        gap: true,
                        route: "itemDetails"
                    },
                    {
                        tag: "film the group plays next",
                        phone: true,
                        type: "Movie",
                        gap: false,
                        route: "settings"
                    },
                    {
                        tag: "music on a television",
                        phone: false,
                        type: "Audio",
                        gap: true,
                        playsOn: true,
                        route: "settings"
                    },
                    {
                        tag: "music on a phone",
                        phone: true,
                        type: "Audio",
                        gap: true,
                        playsOn: true,
                        route: "settings"
                    },
                    {
                        tag: "music in the mini player",
                        phone: true,
                        type: "Audio",
                        gap: true,
                        minimized: true,
                        playsOn: true,
                        route: "home"
                    }
                ]
    }
    function test_backWhileTheNextItemLoads(data) {
        const shell = openShell(data.phone)
        Router.reset("home")
        Router.push("settings")
        const mini = findChild(shell, "shellMiniPlayer")
        PlayQueue.currentEntry = {
            "movieId": "den:next",
            "title": "Next",
            "itemType": data.type
        }
        App.playbackTransition = data.gap
        mini.localMinimized = Boolean(data.minimized)
        App.playbackStarting = true
        App.busy = true
        const panel = findChild(shell, "shellBusyOverlay")
        if (data.minimized)
            verify(!panel.active, "the mini player says it itself")
        else
            tryCompare(panel, "active", true)
        keyClick(Qt.Key_Back)
        compare(App.playbackStarting, Boolean(data.playsOn), "only music goes on")
        compare(Router.route, data.route)
        compare(mini.localMinimized, Boolean(data.playsOn))
        verify(!shell.playerHoldsScreen, "and nothing holds the screen any more")
    }

    // The message leads to the list, and would only cover its last rows there.
    function test_downloadNewsStaysOffItsList() {
        const shell = openShell(true)
        const message = findChild(shell, "toastMessage")
        Downloads.announced("Downloading 12 episodes")
        compare(message.text, "Downloading 12 episodes")
        shell.openDownloads("")
        compare(message.text, "", "opening the list takes it away")
        Downloads.announced("Den: 12 episodes downloaded")
        compare(message.text, "", "and the open list says the rest itself")
        Downloads.close()
        App.toastMessage("Something else", false)
        shell.openDownloads("")
        compare(message.text, "Something else", "other messages stay")
    }

    function test_cancelAllDisappearsWithOneDownloadLeft() {
        const shell = openShell(false)
        shell.openDownloads("")
        tryCompare(shell.activeTarget, "objectName", "downloadsDialog")
        const dialog = shell.activeTarget
        const job = id => ({
            id,
            itemId: id,
            title: id,
            state: "queued",
            received: 0,
            total: 0
        })
        dialog.downloads = {
            jobs: [job("one"), job("two")],
            selectionItemId: "",
            selectionEpisodes: {},
            selectionAbout: {},
            enabled: true,
            mobile: false,
            destination: "",
            canChooseFolder: false,
            close: () => Downloads.close(),
            problem: ""
        }
        const cancelAll = findChild(dialog, "cancelAllDownloadsButton")
        const list = findChild(dialog, "downloadsList")
        tryCompare(list, "count", 2)
        tryCompare(dialog, "activeFocus", true)
        cancelAll.forceActiveFocus()
        verify(cancelAll.activeFocus)
        dialog.downloads = Object.assign({}, dialog.downloads, {
                                             jobs: [job("one")]
                                         })
        tryCompare(cancelAll, "visible", false)
        tryCompare(list, "count", 1)
        tryCompare(list, "activeFocus", true)
        keyClick(Qt.Key_Down)
        verify(dialog.activeFocus && focusItem().visible)
        keyClick(Qt.Key_Back)
        compare(Downloads.opened, false)
    }

    function test_playProblemKeepsTheKeysWhenRetryGoesAway_data() {
        return [
                    {
                        tag: "hidden",
                        hidden: true
                    },
                    {
                        tag: "disabled",
                        hidden: false
                    }
                ]
    }
    function test_playProblemKeepsTheKeysWhenRetryGoesAway(data) {
        const shell = openShell(false)
        App.playProblem = {
            itemId: "den:film",
            retry: true
        }
        tryCompare(shell.activeTarget, "objectName", "playProblemDialog")
        const dialog = shell.activeTarget
        const retry = findChild(dialog, "playProblemRetry")
        tryCompare(retry, "activeFocus", true)
        if (data.hidden)
            App.playProblem = {
                itemId: "den:film",
                retry: false
            }
        else
            retry.enabled = false
        tryCompare(findChild(dialog, "playProblemClose"), "activeFocus", true)
        keyClick(Qt.Key_Back)
        verify(!shell.playProblemPending)
    }

    // One key, typed in the search say, is not a keyboard picked up for good,
    // also where the thing under the finger takes the touch for itself.
    function test_aFingerEndsKeyboardMode() {
        Spool.Platform.touchscreen = true
        const shell = openShell(true)
        Utils.fitToWindow(shell)
        const button = findChild(shell, "shellOpenFiles")
        verify(button && button.visible)
        for (const target of [shell, button, button]) {
            keyClick(Qt.Key_Down)
            compare(Metrics.keyboardFocusActive, true)
            const touch = touchEvent(shell)
            touch.press(0, target, 10, 10).commit()
            compare(Metrics.keyboardFocusActive, false, String(target))
            touch.move(0, shell, 300, 300).commit()
            touch.release(0, shell, 300, 300).commit()
        }
    }

    // Search is no form whose text would be lost: typing there leaves Open on,
    // while a drop still waits.
    function test_openWhileTypingInSearch() {
        const shell = openShell(true)
        const bar = findChild(shell, "shellNavigationBar")
        shell.pushRoute("search")
        tryCompare(shell, "chromeRoute", "search")
        const stack = findChild(shell, "shellRouteStack")
        tryVerify(() => findChild(stack, "fieldTrailingButton") !== null)
        const field = findChild(stack, "fieldTrailingButton").parent
        field.focusField()
        tryCompare(shell, "textInputActive", true)
        compare(shell.fileInputBlocked, true)
        compare(bar.openFilesEnabled, true)
        const button = findChild(shell, "shellOpenFiles")
        if (button.visible)
            mouseClick(button)
        else
            bar.activateMoreEntry(bar.moreEntries.findIndex(entry => entry.id === "openFiles"))
        const choice = findChild(shell, "openChoice")
        verify(choice)
        choice.dismissed()
        // The focus is on the bar now, so what the viewer picked gets through.
        tryCompare(shell, "fileInputBlocked", false)
    }

    // Hidden, and takes the focus back whenever it loses it.
    Component {
        id: insistentComponent
        FocusScope {
            property int taken: 0
            visible: false
            onActiveFocusChanged: if (activeFocus) {
                                      ++taken
                                  } else {
                                      Qt.callLater(forceActiveFocus)
                                  }
        }
    }
    function focusItem() {
        return testCase.Window.window.activeFocusItem
    }
    function inShell(item) {
        for (let up = item; up; up = up.parent) {
            if (up === shellLoader.item)
                return true
        }
        return false
    }

    // Whatever took the focus out of the shell, the next key counts again.
    function test_focusAboveTheShellComesBack_data() {
        return [
                    {
                        tag: "keys in use",
                        keyboard: true
                    },
                    {
                        tag: "touch in use",
                        keyboard: false
                    }
                ]
    }
    function test_focusAboveTheShellComesBack(data) {
        const shell = openShell(false)
        shell.pushRoute("settings")
        tryVerify(() => shell.activePage && shell.activePage.activeFocus)
        Metrics.keyboardFocusActive = data.keyboard
        // What a closing popup does when it has nothing to return to.
        shellLoader.focus = false
        verify(!inShell(focusItem()))
        tryCompare(shell, "activeFocus", true)
        keyClick(Qt.Key_Back)
        compare(Router.route, "home")
        shellLoader.focus = Qt.binding(() => shellLoader.active)
    }

    // A menu gives the focus back to where it came from, also when another
    // page has taken over by then.
    function test_focusLeavesAHiddenPage() {
        const shell = openShell(false)
        const stack = findChild(shell, "shellRouteStack")
        const home = shell.activePage
        shell.pushRoute("settings")
        tryVerify(() => shell.activePage !== home && shell.activePage.activeFocus)
        verify(!home.visible)
        home.forceActiveFocus()
        verify(!shell.activePage.activeFocus)
        tryVerify(() => shell.activePage.activeFocus && focusItem().visible)
        verify(stack.activeFocus)
    }

    // Turning off the last source leaves Home remembering an empty, hidden list.
    Component {
        id: rememberedItem
        Item {
            width: 40
            height: 40
        }
    }
    function test_emptyHomeReturnsToTheBar_data() {
        return [
                    {
                        tag: "hidden",
                        visible: false
                    },
                    {
                        tag: "disabled",
                        visible: true
                    }
                ]
    }
    function test_emptyHomeReturnsToTheBar(data) {
        const shell = openShell(false)
        const bar = findChild(shell, "shellNavigationBar")
        const home = shell.activePage
        const item = createTemporaryObject(rememberedItem, home)
        item.forceActiveFocus()
        shell.pushRoute("settings")
        tryCompare(shell, "chromeRoute", "settings")
        item.visible = data.visible
        item.enabled = !data.visible
        keyClick(Qt.Key_Back)
        tryCompare(shell, "chromeRoute", "home")
        tryCompare(bar, "activeFocus", true)
        verify(focusItem().visible && focusItem().enabled)
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Return)
        tryVerify(() => shell.chromeRoute !== "home")
    }

    function test_emptyHomeFromTheStart() {
        const shell = openShell(false)
        const bar = findChild(shell, "shellNavigationBar")
        tryCompare(bar, "activeFocus", true)
        keyClick(Qt.Key_Down)
        tryCompare(bar, "activeFocus", true)
        verify(focusItem().width > 0 && focusItem().height > 0)
    }

    function test_focusLeavesAPageUnderneath() {
        const shell = openShell(false)
        const home = shell.activePage
        shell.pushRoute("settings")
        tryCompare(shell, "chromeRoute", "settings")
        home.parent.visible = true
        home.forceActiveFocus()
        verify(home.visible && home.activeFocus)
        tryVerify(() => shell.activePage.activeFocus)
    }

    function test_aHiddenItemThatInsistsKeepsNoKeyFromTheShell() {
        const shell = openShell(false)
        shell.pushRoute("settings")
        tryVerify(() => shell.activePage && shell.activePage.activeFocus)
        const insistent = createTemporaryObject(insistentComponent, shell)
        insistent.forceActiveFocus()
        wait(100)
        verify(insistent.taken <= 3, "taken " + insistent.taken + " times")
        keyClick(Qt.Key_Back)
        compare(Router.route, "home")
        insistent.destroy()
    }

    // The system ended the app in the background and starts it again. The page
    // the viewer left waits for its source, and gives way to Home without it.
    function test_theSystemBringsTheAppBack_data() {
        const library = Integration.first.replace(/-/g, "").slice(0, 8) + ":movies"
        const film = library.replace("movies", "film")
        return [
                    {
                        tag: "a library that is there again",
                        page: "libraryGrid",
                        args: {
                            browseKind: "library",
                            browseId: library
                        },
                        answers: true
                    },
                    {
                        tag: "a library that is not",
                        page: "libraryGrid",
                        args: {
                            browseKind: "library",
                            browseId: library
                        }
                    },
                    {
                        tag: "a film whose server runs",
                        page: "itemDetails",
                        args: {
                            itemId: film
                        },
                        runs: true
                    },
                    {
                        tag: "a film whose server does not",
                        page: "itemDetails",
                        args: {
                            itemId: "00000000:film"
                        }
                    },
                    {
                        tag: "a running source whose sign-in has expired",
                        page: "itemDetails",
                        args: {
                            itemId: Integration.second.replace(/-/g, "").slice(0, 8) + ":film"
                        },
                        expire: true
                    }
                ]
    }
    function test_theSystemBringsTheAppBack(data) {
        tryVerify(() => Integration.cycles > 0 && !SettingsSync.busy, 10000)
        App.browsed = ""
        Integration.beginLibraries()
        Integration.bringBack(data.page, data.args)
        if (data.expire) {
            verify(Integration.expireSignIn())
            compare(Sources.accountOf(data.args.itemId), Integration.second)
        }
        platformBefore = [Spool.Platform.isTV, Spool.Platform.isMobile, Spool.Platform.hasDesktopPointer]
        routeBefore = "settingsSync"
        App.initialized = true
        shellLoader.active = true
        const stack = findChild(shellLoader.item, "shellRouteStack")
        if (!data.runs) {
            compare(stack.activeItem, null, "nothing is shown of it yet")
            wait(300)
            compare(stack.activeItem, null)
        }
        if (data.answers)
            Integration.finishLibraries(true)
        tryVerify(() => stack.activeItem, 6000)
        compare(Router.route, data.answers || data.runs ? data.page : "home")
        compare(App.browsed, data.answers ? data.args.browseId : "", "the grid is filled first")
        if (data.expire)
            Providers.retryAccount(Integration.second)
        if (data.answers) {
            shellLoader.item.popRoute()
            compare(Router.route, "home", "and Back leads where it did")
        }
    }

    // Accounts begins without a history when nobody is watching any more.
    function test_backLeavesAPageWithoutHistory() {
        const shell = openShell(false)
        Router.reset("settings")
        tryVerify(() => shell.activePage && shell.activePage.activeFocus)
        compare(Router.canPop, false)
        keyClick(Qt.Key_Back)
        compare(Router.route, "home")
    }

    // Settings on a computer. Tests that open a file dialog need Qt's own,
    // which is all there is on Linux without a desktop portal.
    function openDesktopSettings() {
        const shell = openShell(false)
        Spool.Platform.isTV = false
        Spool.Platform.hasDesktopPointer = true
        shell.pushRoute("settings")
        tryVerify(() => shell.fileDropDialog && shell.activePage && shell.activePage.activeFocus)
        return shell
    }
    function test_upFromSettingsSearch() {
        testCase.width = 280
        const shell = openDesktopSettings()
        const bar = findChild(shell, "shellNavigationBar")
        verify(shell.activePage.openSearch())
        tryCompare(shell, "textInputActive", true)
        failOnWarning(/Binding loop.*textInputActive/)
        keyClick(Qt.Key_Up)
        tryCompare(bar, "activeFocus", true)
        compare(shell.textInputActive, false)
    }
    function openFileDialog(shell) {
        keyClick(Qt.Key_O, Qt.ControlModifier)
        const dialog = Array.from(shell.fileDropDialog.children).find(child => child.item?.backKey !== undefined).item
        verify(dialog.visible)
        // Whatever wants the focus back asks for it a turn later.
        wait(0)
        verify(focusItem() && !inShell(focusItem()), "the dialog keeps the keys")
        return dialog
    }

    function test_theFileDialogKeepsTheKeysDuringPlayback() {
        if (Qt.platform.os !== "linux")
            skip("Others open the system's dialog")
        const shell = openDesktopSettings()
        try {
            Player.sessionActive = true
            Player.visible = true
            tryVerify(() => shell.playerExpanded && shell.activeTarget?.overlay && shell.activeTarget.activeFocus)
            const surface = shell.activeTarget
            shell.activePage.forceActiveFocus()
            tryCompare(surface, "activeFocus", true, 5000, "a page behind the player does not get the keys")
            const dialog = openFileDialog(shell)
            keyClick(Qt.Key_Escape)
            tryCompare(dialog, "visible", false)
            tryCompare(surface, "activeFocus", true)
            compare(shell.playerExpanded, true, "that Back was the dialog's")
        } finally {
            Player.visible = false
            Player.sessionActive = false
        }
    }

    function test_aBackAcrossTheFileDialogCountsOnce() {
        if (Qt.platform.os !== "linux")
            skip("Others open the system's dialog")
        const shell = openDesktopSettings()
        openFileDialog(shell)
        keyPress(Qt.Key_Escape)
        tryCompare(shell, "activeFocus", true)
        keyClick(Qt.Key_Shift)
        keyRelease(Qt.Key_Escape)
        compare(Router.route, "settings", "the dialog's Back ends with its release")

        shell.pushRoute("settingsSync")
        tryVerify(() => shell.activePage?.advancedExpanded === false && shell.activePage.activeFocus)
        // Back at once, with the page still about to choose its first row.
        keyPress(Qt.Key_Escape)
        wait(0)
        verify(shell.activePage.activeFocus, "the page that left does not take the focus back")
        const dialog = openFileDialog(shell)
        keyRelease(Qt.Key_Escape)
        dialog.reject()
        tryCompare(shell, "activeFocus", true)
        keyClick(Qt.Key_Escape)
        compare(Router.route, "home", "the next Back is a new one")
    }

    // Its menu would run what it offered there on the new page.
    QtObject {
        id: homeRow
        property int moved: 0
        function beginMoveById(libraryId) {
            ++moved
        }
    }
    function test_theItemMenuGoesWithItsPage() {
        const shell = openShell(false)
        shell.openLibraryMenu({
                                  libraryId: "den:films",
                                  name: "Films"
                              }, null, {
                                  row: homeRow
                              })
        compare(shell.itemMenuOpen, true)
        keyClick(Qt.Key_Comma, Qt.ControlModifier)
        compare(Router.route, "settings")
        compare(shell.itemMenuOpen, false)
        tryVerify(() => shell.activePage.activeFocus && focusItem().visible)
        keyClick(Qt.Key_Return)
        wait(0)
        compare(homeRow.moved, 0)
    }

    // The page behind the question keeps still, and only Open opens the link.
    function test_browserDownloadQuestion() {
        const shell = openShell(false)
        shell.pushRoute("settings")
        compare(Router.route, "settings")
        shell.back()
        compare(Router.route, "home")
        verify(Router.canForward)
        Sources.confirmBrowserDownload()
        const dialog = shell.consentDialog
        verify(dialog)
        tryVerify(() => dialog.buttons.some(button => button.activeFocus && button.text === dialog.cancelText))
        shell.forward()
        compare(Router.route, "home")
        keyClick(Qt.Key_Comma, Qt.ControlModifier)
        compare(Router.route, "home")
        keyClick(Qt.Key_Escape)
        tryVerify(() => !shell.consentDialog)
        compare(Router.route, "home")
    }

    // OK acts on its release here, and only where it went down.
    function test_aHeldOkStaysWithItsButton() {
        const shell = openDesktopSettings()
        failOnWarning(/'activate' of null/)
        function openChoice() {
            findChild(shell, "shellNavigationBar").openFilesRequested()
            tryVerify(() => focusItem()?.activatesOnRelease === true)
            return shell.activeTarget
        }
        const menu = openChoice()
        keyPress(Qt.Key_Return)
        keyClick(Qt.Key_Down)
        keyRelease(Qt.Key_Return)
        compare(menu.stage, "choice", "the other row was not chosen")
        keyClick(Qt.Key_Up)
        keyPress(Qt.Key_Return)
        keyClick(Qt.Key_Space)
        compare(menu.stage, "choice", "OK is still down")
        keyClick(Qt.Key_Escape)
        compare(menu.stage, "")
        keyRelease(Qt.Key_Return)
        verify(inShell(focusItem()))

        const folder = Downloads.destination
        Downloads.setDestination(Core.StandardPaths.writableLocation(Core.StandardPaths.TempLocation))
        const chosen = Downloads.destination
        verify(chosen !== folder)
        shell.openDownloads("", null, true)
        tryVerify(() => focusItem()?.activatesOnRelease === true)
        keyPress(Qt.Key_Return)
        keyClick(Qt.Key_Right)
        keyRelease(Qt.Key_Return)
        compare(Downloads.destination, chosen, "the folder was not reset")
        Downloads.resetDestination()
    }

    function test_theFileDialogGivesTheKeyboardBack() {
        if (Qt.platform.os !== "linux")
            skip("Others open the system's dialog")
        const shell = openDesktopSettings()
        for (const key of [Qt.Key_Escape, Qt.Key_Back, Qt.Key_Escape]) {
            openFileDialog(shell)
            keyClick(key)
            tryCompare(shell, "activeFocus", true)
            compare(Router.route, "settings", "that Back was the dialog's")
        }
        // A held OK would go on to open the first file there.
        findChild(shell, "shellNavigationBar").openFilesRequested()
        tryCompare(shell, "activeTarget", findChild(shell, "openChoice").parent.parent)
        tryVerify(() => focusItem().activatesOnRelease !== undefined)
        keyPress(Qt.Key_Return)
        verify(inShell(focusItem()), "nothing opens before the key is up")
        keyRelease(Qt.Key_Return)
        tryVerify(() => !inShell(focusItem()))
        keyClick(Qt.Key_Escape)
        tryCompare(shell, "activeFocus", true)
        InputKeys.focus(shell.activePage)
        keyClick(Qt.Key_Escape)
        compare(Router.route, "home", "and this one is the page's")
    }

    // Folded into More on a narrow screen, Open is a row of a menu, and an
    // open menu is one of the things that keep files away.
    function test_openInTheMoreMenu() {
        const shell = openShell(true)
        const bar = findChild(shell, "shellNavigationBar")
        testCase.width = 280
        tryCompare(bar, "overflowToMore", true)
        compare(bar.openFilesEnabled, true)
        bar.openMoreMenu()
        compare(bar.moreMenuOpen, true)
        compare(shell.fileInputBlocked, true, "a drop still waits for the menu")
        const index = bar.moreEntries.findIndex(entry => entry.id === "openFiles")
        verify(index >= 0)
        compare(bar.moreEntries[index].enabled, true)
        bar.activateMoreEntry(index)
        compare(bar.moreMenuOpen, false)
        verify(findChild(shell, "openChoice"), "the Open menu takes its place")

        // With keys: leaving Open goes back to More, not to the bar's first button.
        keyClick(Qt.Key_Escape)
        tryVerify(() => !findChild(shell, "openChoice"))
        Metrics.keyboardFocusActive = true
        const more = findChild(bar, "navMoreButton")
        more.forceActiveFocus()
        keyClick(Qt.Key_Return)
        tryCompare(bar, "moreMenuOpen", true)
        tryVerify(() => !more.activeFocus)
        bar.activateMoreEntry(index)
        tryVerify(() => findChild(shell, "openChoice") !== null)
        keyClick(Qt.Key_Escape)
        tryVerify(() => !findChild(shell, "openChoice"))
        tryCompare(more, "activeFocus", true)
        keyClick(Qt.Key_Return)
        tryCompare(bar, "moreMenuOpen", true)
    }

    function test_conflictsTogether() {
        tryVerify(() => Integration.cycles > 0 && !SettingsSync.busy, 10000)
        const keys = ["subtitles/textColor", "theme/accent", "theme/technicalMetadata"]
        const before = keys.map(key => Settings.values[key])
        const zoom = Settings.uiScalePercent
        const here = ["#ffff00", "1", "Hidden"]
        const there = ["#00ffff", "2", "On details only"]
        function disagree() {
            SettingsSync.setSettingsEnabled(keys, false)
            for (let i = 0; i < keys.length; ++i) {
                Settings.setValue(keys[i], here[i])
                Integration.changeAccountSetting("first", keys[i], there[i])
            }
            SettingsSync.resetSettingOverrides()
            cycle()
            tryVerify(() => conflictPrompt.item && conflictPrompt.item.buttons[0].activeFocus)
            tryVerify(() => Object.keys(SettingsSync.settingConflicts).length === 3, 5000,
            "Expected conflicts for text colour, accent colour and technical details")
        }
        function restore() {
            keys.forEach((key, i) => Settings.setValue(key, before[i]))
            cycle()
            tryVerify(() => !SettingsSync.busy && keys.every((key, i) => Settings.values[key] === before[i] && record(
                                                                             "first", key) === before[i] && state(
                                                                             key).status === "synced"))
        }
        try {
            announcements.clear()
            disagree()
            const dialog = conflictPrompt.item
            verify(accessibilityProbe.inspect(dialog).description.includes("1 of 3"), dialog.Accessible.description)
            tryVerify(() => announcements.signalArguments.some(args => args[0] === dialog && args[1].includes("1 of 3")
                                                                       && args[2] === Accessible.Assertive))
            compare(dialog.buttons.length, 5)
            compare(accessibilityProbe.inspect(dialog.buttons[3]).name, "Keep this device’s for all")
            compare(accessibilityProbe.inspect(dialog.buttons[4]).name, "Use the account’s for all")
            keyClick(Qt.Key_Down)
            keyClick(Qt.Key_Return)
            tryVerify(() => dialog.Accessible.description.includes("2 of 3") && dialog.buttons[0].activeFocus)
            tryVerify(() => announcements.signalArguments.some(args => args[0] === dialog && args[1].includes(
                                                                           "2 of 3")))

            // A zoomed dialog can be taller than the viewport. Remote focus
            // needs to bring the final answer on screen before Select.
            Settings.setValue("appearance/uiScalePercent", 180)
            tryCompare(Metrics, "zoomPercent", 180)
            verify(waitForPolish(dialog.Window.window))
            for (let i = 0; i < 4; ++i)
                keyClick(Qt.Key_Down)
            verify(dialog.buttons[4].activeFocus)
            tryVerify(() => {
                const button = dialog.buttons[4]
                const top = button.mapToItem(scene, 0, 0).y
                return top >= 0 && top + button.height <= scene.height
            })
            keyClick(Qt.Key_Select)
            tryCompare(conflictPrompt, "active", false)
            tryVerify(() => record("first", keys[0]) === here[0])
            tryVerify(() => Settings.values[keys[1]] === there[1] && Settings.values[keys[2]] === there[2])
            Settings.setValue("appearance/uiScalePercent", zoom)
            tryCompare(Metrics, "zoomPercent", zoom)
            restore()
            disagree()
            const keepAll = conflictPrompt.item.buttons[3]
            // Laid out is enough for a touch: a prompt that is drawn already and
            // does not change draws no further frame to wait for.
            verify(waitForItemPolished(keepAll))
            const touch = touchEvent(keepAll)
            touch.press(0, keepAll).commit()
            touch.release(0, keepAll).commit()
            tryVerify(() => !conflictPrompt.active && keys.every((key, i) => record("first", key) === here[i]))
        } finally {
            Settings.setValue("appearance/uiScalePercent", zoom)
            SettingsSync.resetSettingOverrides()
            SettingsSync.resolveSettingConflicts(keys, true)
            restore()
        }
    }

    function test_deviceFontOptIn() {
        if (!Settings.systemSubtitleFonts.length)
            skip("System fonts unavailable on this platform")
        tryVerify(() => Integration.cycles > 0 && !SettingsSync.busy, 10000)
        const key = "subtitles/font"
        const before = Settings.values[key]
        const font = "system:" + Settings.systemSubtitleFonts[0]
        SettingsSync.setSettingEnabled(key, false)
        Settings.setValue(key, font)
        tryVerify(() => Settings.values[key] === font)
        SettingsSync.setSettingEnabled(key, true)
        cycle()
        compare(Settings.values[key], font)
        compare(record("first", key), font)
        Settings.setValue(key, before)
        cycle()
        SettingsSync.resetSettingOverrides()
        cycle()
    }

    function test_endToEnd() {
        tryVerify(() => testCase.Window.window.active && Qt.application.state === Qt.ApplicationActive, 10000,
        "Provider integration requires a natively active application window")
        tryVerify(() => Integration.running(Integration.first) && Integration.running(Integration.second), 10000)
        tryVerify(() => Integration.cycles > 0 && !SettingsSync.busy, 10000)
        compare(SettingsSync.accountId, Integration.first)
        compare(Settings.uiScalePercent, 100)
        tryCompare(settingsPage, "contentReady", true)

        // The same settings page edits a single account, with a remote-selectable
        // Default/On/Off choice and a separate default action for numeric rows.
        settingsPage.configureServer(Integration.first)
        selectSetting("playback/threadedStreaming")
        compare(settingsPage.rowOptions(settingsPage.currentRow())[0], "Default (On)")
        settingsPage.activate()
        tryCompare(settingsPage, "choiceDialogVisible", true)
        settingsPage.routeKey(Qt.Key_Down, "press", false)
        settingsPage.routeKey(Qt.Key_Down, "press", false)
        settingsPage.activate()
        tryCompare(settingsPage, "choiceDialogVisible", false)
        compare(Settings.effectiveValue("playback/threadedStreaming", Integration.first), false)
        compare(Settings.effectiveValue("playback/threadedStreaming", Integration.second), true)
        verify(Settings.hasServerOverride("playback/threadedStreaming", Integration.first))
        settingsPage.activate()
        tryCompare(settingsPage, "choiceDialogVisible", true)
        settingsPage.routeKey(Qt.Key_Up, "press", false)
        settingsPage.routeKey(Qt.Key_Up, "press", false)
        settingsPage.activate()
        tryCompare(settingsPage, "choiceDialogVisible", false)
        verify(!Settings.hasServerOverride("playback/threadedStreaming", Integration.first))
        Settings.setServerValue("playback/forwardCacheSizeMiB", 64, Integration.first)
        settingsPage.openCategory("streaming", "action/useDefault/playback/forwardCacheSizeMiB")
        tryCompare(settingsPage, "selectedRowKey", "action/useDefault/playback/forwardCacheSizeMiB")
        settingsPage.activate()
        verify(!Settings.hasServerOverride("playback/forwardCacheSizeMiB", Integration.first))
        compare(Settings.serverPlaybackSummary(Integration.first), "Using your defaults")
        settingsPage.configureServer("")

        // Preserve the rendered search result, not just query/model state, when
        // the category's retained row moves the ListView content origin.
        Metrics.keyboardFocusActive = true
        Settings.setValue("appearance/uiScalePercent", 180)
        tryCompare(Settings, "uiScalePercent", 180)
        verify(settingsPage.openSearch())
        tryVerify(() => testCase.Window.window.activeFocusItem && testCase.Window.window.activeFocusItem.cursorPosition
                        !== undefined)
        for (const key of [Qt.Key_W, Qt.Key_A, Qt.Key_T, Qt.Key_C, Qt.Key_H, Qt.Key_E, Qt.Key_D])
            keyClick(key)
        tryCompare(settingsPage, "searchQuery", "watched")
        tryCompare(settingsPage, "selectedRowKey", "playback/watchedThresholdPercent")
        settingsPage.routeKey(Qt.Key_Down, "press", false)
        settingsPage.routeKey(Qt.Key_Down, "release", false)
        settingsPage.activate()
        compare(settingsPage.pageMode, "category")
        compare(settingsPage.categoryId, "playback")
        compare(settingsPage.selectedRowKey, "playback/watchedThresholdPercent")
        verify(settingsPage.back())
        compare(settingsPage.pageMode, "search")
        compare(settingsPage.searchQuery, "watched")
        compare(settingsPage.selectedRowKey, "playback/watchedThresholdPercent")
        tryVerify(() => {
            const result = settingsPage.rowControlAt(settingsPage.currentIndex)
            if (!result || !result.visible || result.height <= 0)
                return false
            const bounds = result.mapToItem(scene, 0, 0, result.width, result.height)
            return bounds.y >= 0 && bounds.y + bounds.height <= scene.height
        })
        capture("settings-search-return-180")
        verify(settingsPage.back())
        Settings.setValue("appearance/uiScalePercent", 100)
        tryCompare(Settings, "uiScalePercent", 100)

        // Settings category controls -> Settings -> durable intent -> worker
        // HTTP -> stateful loopback -> read-back -> per-setting status.
        settingsPage.setRowValue(settingsPage.rowsByKey["audio/trackMode"], "Smart", -1)
        selectSetting("theme/reducedMotion")
        settingsPage.activateRow(settingsPage.currentRow(), settingsPage.currentIndex)
        cycle()
        // Local persistence can queue another sync while the first cycle is
        // finishing. Wait for the writes this test made to reach the provider.
        tryVerify(() => Integration.stats("first").native.audioMode === "Smart" && state("audio/trackMode").status
                        === "synced" && state("theme/reducedMotion").status === "synced", 10000)
        compare(Integration.stats("first").native.audioMode, "Smart")
        compare(state("theme/reducedMotion").status, "synced", JSON.stringify(state("theme/reducedMotion")))
        compare(record("first", "theme/reducedMotion"), true)
        compare(state("audio/trackMode").backend, "native")
        compare(state("theme/reducedMotion").backend, "spool")
        compare(state("audio/trackMode").status, "synced")
        compare(state("theme/reducedMotion").status, "synced")

        // Customization is isolated on the sync page, not a horizontal focus
        // stop beside every ordinary value editor.
        settingsPage.visible = false
        syncPage.visible = true
        syncPage.forceActiveFocus()
        syncPage.activateRow(2)
        verify(syncPage.advancedExpanded)
        const categoryIndex = syncPage.categories.findIndex(category => category.keys.indexOf("theme/reducedMotion")
                                                                        >= 0)

        verify(categoryIndex >= 0)
        syncPage.activateRow(3 + categoryIndex)
        tryVerify(() => !state("theme/reducedMotion").enabled)
        tryVerify(() => SettingsSync.customized)
        capture("sync-custom-categories")
        syncPage.visible = false
        settingsPage.visible = true
        settingsPage.activateRow(settingsPage.currentRow(), settingsPage.currentIndex)
        cycle()
        compare(Settings.values["theme/reducedMotion"], false)
        compare(record("first", "theme/reducedMotion"), true)
        Settings.setValue("theme/technicalMetadata", "Hidden")
        tryCompare(Settings.values, "theme/technicalMetadata", "Hidden")
        Integration.changeAccountSetting("first", "theme/technicalMetadata", "On details only")
        SettingsSync.resetSettingOverrides()
        cycle()
        verify(!SettingsSync.customized)
        verify(state("theme/reducedMotion").enabled)
        // Only reduced motion changed here alone. Technical details changed on both devices.
        compare(record("first", "theme/technicalMetadata"), "On details only")
        compare(Settings.values["theme/technicalMetadata"], "Hidden")
        tryVerify(() => conflictPrompt.item && conflictPrompt.item.buttons[0].activeFocus)
        const description = conflictPrompt.item.Accessible.description
        for (const text of ["Technical details", "This device · Never", "Account · Details page only"])
            verify(description.includes(text), description)
        keyClick(Qt.Key_Escape)
        tryVerify(() => !conflictPrompt.active)
        compare(SettingsSync.status, "conflict")
        compare(record("first", "theme/technicalMetadata"), "On details only")
        cycle()
        tryVerify(() => conflictPrompt.item && conflictPrompt.item.buttons[0].activeFocus)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Return)
        tryVerify(() => !conflictPrompt.active && Settings.values["theme/technicalMetadata"] === "On details only")
        compare(Settings.values["theme/reducedMotion"], false)
        tryVerify(() => !record("first", "theme/reducedMotion") && state("theme/reducedMotion").status === "synced",
        10000)
        verify(!state("playback/maxStreamingHeight").enabled)

        SettingsSync.setSettingEnabled("theme/technicalMetadata", false)
        Settings.setValue("theme/technicalMetadata", "Hidden")
        Integration.changeAccountSetting("first", "theme/technicalMetadata", "Always")
        SettingsSync.setSettingEnabled("theme/technicalMetadata", true)
        cycle()
        tryVerify(() => conflictPrompt.item)
        const keepHere = conflictPrompt.item.buttons[1]
        verify(waitForPolish(keepHere.Window.window))
        const touch = touchEvent(keepHere)
        touch.press(0, keepHere).commit()
        touch.release(0, keepHere).commit()
        tryVerify(() => !conflictPrompt.active && record("first", "theme/technicalMetadata") === "Hidden", 10000)

        // Account replacement during a delayed HTTP snapshot cannot apply A's
        // in-flight response to B or alter the explicitly selected sync source.
        Integration.holdNextRead()
        SettingsSync.retry()
        tryVerify(() => Integration.readPending())
        verify(SettingsSync.busy)
        SettingsSync.setAccountId(Integration.second)
        if (SettingsSync.accountChangePending)
            SettingsSync.confirmAccountChange(true)
        Integration.releaseRead()
        // The cancelled first-account cycle can finish before the debounced
        // second-account cycle starts. Wait for B's applied snapshot, not that
        // temporary idle interval.
        tryVerify(() => SettingsSync.accountId === Integration.second && !SettingsSync.busy
                        && Settings.values["audio/trackMode"] === "Default" && state("audio/trackMode").status
                        === "synced", 10000)
        compare(Settings.values["audio/trackMode"], "Default")
        wait(400)
        compare(Settings.values["audio/trackMode"], "Default")

        // Category, sync and subtitle surfaces across three viewports, two zoom
        // levels and confirmed/pending/error/opt-out states in the active window.
        for (const size of [[1280, 720], [1920, 1080], [3840, 2160]]) {
            testCase.width = size[0]
            testCase.height = size[1]
            testCase.Window.window.width = size[0]
            testCase.Window.window.height = size[1]
            for (const zoom of [100, 150]) {
                Settings.setValue("appearance/uiScalePercent", zoom)
                tryCompare(Settings, "uiScalePercent", zoom)
                for (const status of ["synced", "pending", "error", "off"]) {
                    Integration.setStorageFailure(false)
                    SettingsSync.setSettingEnabled("theme/reducedMotion", true)
                    SettingsSync.setSettingEnabled("subtitles/scalePercent", true)
                    cycle()
                    if (status === "off") {
                        SettingsSync.setSettingEnabled("theme/reducedMotion", false)
                        SettingsSync.setSettingEnabled("subtitles/scalePercent", false)
                    } else if (status === "error") {
                        Integration.setStorageFailure(true)
                        cycle()
                    } else if (status === "pending") {
                        SettingsSync.beginEdit("theme/reducedMotion")
                        Settings.setValue("theme/reducedMotion", !Settings.values["theme/reducedMotion"])
                        SettingsSync.beginEdit("subtitles/scalePercent")
                        Settings.setValue("subtitles/scalePercent", Settings.values["subtitles/scalePercent"] === 100
                                          ? 110 : 100)
                    }
                    tryVerify(() => state("theme/reducedMotion").status === status, 10000, JSON.stringify(state(
                                                                                                              "theme/reducedMotion")))
                    tryVerify(() => state("subtitles/scalePercent").status === status, 10000, JSON.stringify(state(
                                                                                                                 "subtitles/scalePercent")))
                    const suffix = size[0] + "x" + size[1] + "-" + zoom + "-" + status
                    settingsPage.visible = true
                    subtitlePage.visible = false
                    selectSetting("theme/reducedMotion")
                    capture("settings-" + suffix)
                    settingsPage.visible = false
                    syncPage.visible = true
                    capture("sync-" + suffix)
                    syncPage.visible = false
                    subtitlePage.visible = true
                    capture("subtitles-" + suffix)
                    if (status === "pending") {
                        SettingsSync.endEdit("theme/reducedMotion", true)
                        SettingsSync.endEdit("subtitles/scalePercent", true)
                    }
                }
            }
        }
        Integration.setStorageFailure(false)
        subtitlePage.visible = false
        remotePage.visible = true
        RemoteTargets.setChooserVisible(true)
        try {
            tryVerify(() => !RemoteTargets.busy && RemoteTargets.targets.length >= 3, 10000)
        } finally {
            if (RemoteTargets.busy || RemoteTargets.targets.length < 3) {
                // Numeric, fixed-fixture evidence only; never print target/account payloads.
                console.warn("remote discovery receipt: " + JSON.stringify({
                                                                               busy: RemoteTargets.busy,
                                                                               targetsCount:
                                                                               RemoteTargets.targets.length,
                                                                               chooserVisible:
                                                                               RemoteTargets.chooserVisible,
                                                                               available: RemoteTargets.available,
                                                                               windowActive:
                                                                               testCase.Window.window.active,
                                                                               appState: Qt.application.state,
                                                                               firstRunning: Integration.running(
                                                                                                 Integration.first),
                                                                               secondRunning: Integration.running(
                                                                                                  Integration.second),
                                                                               firstRequests: Integration.stats(
                                                                                                  "first").remoteTargetRequests
                                                                                              || 0,
                                                                               secondRequests: Integration.stats(
                                                                                                   "second").remoteTargetRequests
                                                                                               || 0
                                                                           }))
            }
        }
        const target = RemoteTargets.targets.find(row => row.accountId === Integration.first && !row.isLocal)
        verify(target)
        remotePage.focusedKey = remotePage.rows.find(row => row.targetId === target.id).key
        remotePage.activate()
        tryVerify(() => RemoteTargets.selectedTargetId === target.id && !RemoteTargets.busy, 10000)
        compare(Integration.stats("first").queue.length, 2)
        remotePage.focusedKey = "queue"
        remotePage.activate()
        tryVerify(() => RemoteTargets.queue.length === 2 && !RemoteTargets.queueBusy, 10000)
        remotePage.focusedKey = "entry:two"
        verify(remotePage.focusedIndex >= 0)
        verify(remotePage.routeKey(Qt.Key_Right, "press", false))
        compare(remotePage.queueAction, "remove")
        compare(remotePage.focusedRow.remove.action, "queueRemove")
        compare(remotePage.focusedRow.remove.entryId, "two")
        remotePage.activate()
        tryVerify(() => Integration.stats("first").queue.length === 1, 10000)
        compare(Integration.stats("first").queue[0].entryId, "one")
        RemoteTargets.disconnectTarget()
        remotePage.visible = false

        Integration.startProtected()
        tryVerify(() => Integration.picker !== null, 10000)
        surface.context = Integration.picker
        tryVerify(() => surface.screen !== null, 10000)
        const pin = findChild(surface.screen, "integrationPin")
        const submit = findChild(surface.screen, "integrationSubmit")
        verify(pin && submit)
        pin.text = "bad"
        mouseClick(submit)
        tryVerify(() => surface.context.closed, 10000)
        verify(!Integration.running(Integration.protectedAccount))
        verify(Integration.running(Integration.first))
        surface.context = null
        tryVerify(() => Providers.accounts.find(account => account.id === Integration.protectedAccount).connectionState
                        === "locked", 10000)
        Integration.startProtected()
        tryVerify(() => Integration.picker !== null && !Integration.picker.closed, 10000)
        surface.context = Integration.picker
        tryVerify(() => surface.screen !== null, 10000)
        findChild(surface.screen, "integrationPin").text = "1234"
        mouseClick(findChild(surface.screen, "integrationSubmit"))
        tryVerify(() => Integration.running(Integration.protectedAccount), 10000)
        surface.context = null
        remotePage.visible = false
        settingsPage.visible = false
        subtitlePage.visible = false
        syncPage.visible = true
        Metrics.keyboardFocusActive = true
        SettingsSync.setEnabled(false)
        syncPage.forceActiveFocus()
        syncPage.focusEntry()
        const recovery = findChild(syncPage, "syncRecovery")
        const syncList = findChild(syncPage, "syncSettingsList")
        tryCompare(recovery, "activeFocus", true)
        syncPage.routeKey(Qt.Key_Down, "press", false)
        tryCompare(syncList, "activeFocus", true)
        syncList.currentIndex = 0
        syncPage.routeKey(Qt.Key_Up, "press", false)
        tryCompare(recovery, "activeFocus", true)
        syncPage.activate()
        tryVerify(() => SettingsSync.enabled)
        cycle()
        capture("sync-recovered")
    }
}
