import QtQuick
import QtTest
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule

TestCase {
    id: testCase
    name: "RouteStack"
    visible: true
    when: windowShown
    width: 1280
    height: 720

    property var host: null
    property int generation: 0
    readonly property var pageKeys: ["home", "libraryGrid", "itemDetails", "personDetails", "search", "settings",
        "subtitleSettings", "accounts", "addProvider", "providerScreen", "collectionEditor"]
    readonly property string pageQml: 'import QtQuick; FocusScope {
        property var shell
        property bool contentReady: true
        property int uiTransitionToken: 0
        property int activationCount: 0
        property int configureCount: 0
        property string sourceId: ""
        function configureServer(value) { sourceId = value; ++configureCount }
        function activate() { ++activationCount }
    }'

    QtObject {
        id: shellDouble
        property var routeArgs: ({
                                     "sourceId": "fixture-source"
                                 })
        property int homeCalls: 0
        function goHome() {
            ++homeCalls
            testCase.host.route = "home"
        }
    }

    Component {
        id: stackComponent
        Shell.RouteStack {
            width: testCase.width
            height: testCase.height
            startupReady: false
            shell: shellDouble
            property var sources: ({})
            function pageSource(key) {
                return sources[key]
            }
        }
    }

    function sourceName(key) {
        return "page" + generation + key
    }

    function init() {
        ++generation
        NativeWindow.systemMemoryBytes = 0
        Providers.hasAccounts = false
        shellDouble.homeCalls = 0
        const sources = {}
        for (const key of pageKeys) {
            verify(RouteStackTest.writePage(sourceName(key), pageQml))
            sources[key] = RouteStackTest.source(sourceName(key))
        }
        host = createTemporaryObject(stackComponent, testCase, {
                                         "sources": sources
                                     })
        verify(host)
    }

    function cleanup() {
        host = null
    }

    function timer(name) {
        const result = findChild(host, name)
        verify(result, name)
        return result
    }

    function start(route) {
        host.route = route || "home"
        host.startupReady = true
    }

    function navigate(route) {
        host.route = route
        tryCompare(host, "activeRoute", route)
        tryCompare(host, "pendingLoader", null)
        verify(host.activeItem)
    }

    function lastTransition() {
        const transitions = RouteStackTest.transitions()
        verify(transitions.length > 0)
        return transitions[transitions.length - 1]
    }

    function failSource(key) {
        const sources = Object.assign({}, host.sources)
        sources[key] = RouteStackTest.source(sourceName(key) + "Repaired")
        host.sources = sources
    }

    // A missing or uncompilable source can fail inside setSource(): the type
    // loader thread may finish before the Loader looks, so Loader.Error and
    // handleLoadError() run synchronously. A page that compiles but cannot be
    // created fails from the asynchronous incubation, so the loader is still
    // Loading when the caller looks and reports its error on a later tick.
    function failIncubation(key) {
        const name = sourceName(key) + "Uncreatable"
        verify(RouteStackTest.writePage(name,
                                        "import QtQuick; FocusScope { property var shell; required property var unset }"))
        const sources = Object.assign({}, host.sources)
        sources[key] = RouteStackTest.source(name)
        host.sources = sources
    }

    function repairSource(key) {
        verify(RouteStackTest.writePage(sourceName(key) + "Repaired", pageQml))
    }

    function verifyFailure(route) {
        compare(host.loadFailed, true)
        compare(host.failedRoute, route)
        compare(host.activeRoute, route)
        compare(host.pages[host.pageKey(route)], undefined)
        compare(host.pendingLoader, null)
        compare(host.uiTransitionToken, 0)
        compare(timer("routeSettleWatchdog").running, false)
        compare(host.startupSettled, true)
        compare(host.activeItem.objectName, "routeLoadError")
        compare(host.activeItem.contentReady, true)
        verify(host.activeItem.visible)
        const token = RouteStackTest.transitions().length
        compare(RouteStackTest.marks(token), ["instance", "shell", "model_ready", "content_ready"])
    }

    function test_startupIsGatedAndSettlesWithThePage() {
        compare(host.ready, false)
        compare(Object.keys(host.pages).length, 0)
        compare(host.startupSettled, false)
        start()
        compare(host.ready, true)
        compare(host.activeRoute, "home")
        compare(host.startupSettled, true)
        compare(host.uiTransitionToken, 0)
        compare(timer("routeSettleWatchdog").running, false)
        compare(lastTransition().cache, "miss")
        compare(lastTransition().from, "")
        compare(lastTransition().to, "home")
    }

    function test_cacheMissHitAndFocus() {
        start()
        const home = host.activeLoader
        navigate("libraryGrid")
        const library = host.activeLoader
        verify(library !== home)
        compare(home.visible, false)
        compare(library.visible, true)
        verify(host.activeItem.activeFocus)
        compare(lastTransition().cache, "miss")
        compare(lastTransition().from, "home")
        navigate("home")
        compare(host.activeLoader, home)
        compare(home.visible, true)
        compare(library.visible, false)
        compare(lastTransition().cache, "hit")
        compare(lastTransition().name, "route:home:warm")
        compare(host.useOrder, ["libraryGrid", "home"])
    }

    function test_promotedLoadActivatesExactlyOnce() {
        start()
        host.preloadRoute("settings")
        const loader = host.pages.settings
        compare(loader.status, Loader.Loading)
        navigate("settings")
        compare(host.activeLoader, loader)
        compare(lastTransition().cache, "promoted")
        compare(host.activeItem.configureCount, 1)
        compare(host.activeItem.sourceId, "fixture-source")
        compare(host.activeItem.uiTransitionToken, RouteStackTest.transitions().length)
    }

    function test_readinessClosesTransitionAndStartup() {
        verify(RouteStackTest.writePage(sourceName("home"), pageQml.replace("contentReady: true",
                                                                            "contentReady: false")))
        start()
        compare(host.startupSettled, false)
        verify(host.uiTransitionToken > 0)
        verify(timer("routeSettleWatchdog").running)
        host.activeItem.contentReady = true
        compare(host.startupSettled, true)
        compare(host.uiTransitionToken, 0)
        compare(timer("routeSettleWatchdog").running, false)
    }

    function test_pageWithoutReadinessSettlesImmediately() {
        verify(RouteStackTest.writePage(sourceName("home"), pageQml.replace("property bool contentReady: true", "")))
        start()
        compare(host.activeItem.contentReady, undefined)
        compare(host.startupSettled, true)
        compare(host.uiTransitionToken, 0)
        compare(timer("routeSettleWatchdog").running, false)
    }

    function test_errorOnFirstRouteClosesStartupAndRetryWorks() {
        failSource("home")
        const spy = createTemporaryQmlObject('import QtTest; SignalSpy {}', testCase)
        spy.target = host
        spy.signalName = "loadError"
        start()
        verifyFailure("home")
        compare(spy.count, 1)
        compare(spy.signalArguments[0][0], "home")
        compare(findChild(host, "routeHomeButton").visible, false)
        compare(host.back(), false)
        repairSource("home")
        // Activate travels through the same shell/remote entry point as a page.
        host.activate()
        compare(host.loadFailed, false)
        compare(host.activeRoute, "home")
        verify(host.pages.home)
        compare(host.pages.home.status, Loader.Ready)
        compare(lastTransition().cache, "miss")
        compare(host.pendingLoader, null)
    }

    function test_errorAfterNavigationAndPointerRetry() {
        start()
        const home = host.pages.home
        failSource("libraryGrid")
        navigate("libraryGrid")
        verifyFailure("libraryGrid")
        compare(host.pages.home, home)
        compare(home.visible, false)
        verify(findChild(host, "routeHomeButton").visible)
        verify(findChild(host, "routeRetryButton").activeFocus)
        repairSource("libraryGrid")
        verify(waitForPolish(host.Window.window))
        mouseClick(findChild(host, "routeRetryButton"))
        compare(host.loadFailed, false)
        compare(host.activeLoader, host.pages.libraryGrid)
        compare(lastTransition().cache, "miss")
        compare(home.visible, false)
    }

    function test_errorBackAndHomeFallback_data() {
        return [
                    {
                        tag: "back",
                        action: "back"
                    },
                    {
                        tag: "home-button",
                        action: "pointer"
                    },
                    {
                        tag: "remote-home",
                        action: "remote"
                    }
                ]
    }

    function test_errorBackAndHomeFallback(data) {
        start()
        const home = host.pages.home
        failSource("itemDetails")
        navigate("itemDetails")
        verifyFailure("itemDetails")
        if (data.action === "back")
            verify(host.back())
        else if (data.action === "pointer") {
            verify(waitForPolish(host.Window.window))
            mouseClick(findChild(host, "routeHomeButton"))
        } else {
            verify(host.routeKey(Qt.Key_Right, "press", false))
            verify(host.routeKey(Qt.Key_Right, "release", false))
            verify(findChild(host, "routeHomeButton").activeFocus)
            host.activate()
        }
        compare(shellDouble.homeCalls, 1)
        compare(host.route, "home")
        compare(host.loadFailed, false)
        compare(host.activeLoader, home)
        compare(home.visible, true)
        compare(host.activeRoute, "home")
        compare(lastTransition().cache, "hit")
    }

    // By touch, focus is not moved from page to page. The page left behind
    // still may not keep it: closing the player hands focus to the stack, and
    // the search field, hidden by then, brought the keyboard up over a film.
    function test_hiddenPageGivesUpItsField() {
        const metrics = ThemeModule.Metrics
        const previousKeyboard = metrics.keyboardFocusActive
        try {
            metrics.keyboardFocusActive = false
            const name = sourceName("search") + "Field"
            verify(RouteStackTest.writePage(name, pageQml.replace(/\}$/,
                                                                  'TextInput { objectName: "field"; focus: true } }')))
            const sources = Object.assign({}, host.sources)
            sources.search = RouteStackTest.source(name)
            host.sources = sources
            start("home")
            navigate("home")
            navigate("search")
            const field = findChild(host.activeItem, "field")
            verify(field)
            field.forceActiveFocus()
            verify(field.activeFocus)
            navigate("home")
            host.forceActiveFocus()
            compare(field.activeFocus, false)
            verify(host.activeFocus, "keys still reach the shell")
        } finally {
            metrics.keyboardFocusActive = previousKeyboard
        }
    }

    function test_backgroundErrorEvictsWithoutInterruptingActiveTransition() {
        verify(RouteStackTest.writePage(sourceName("home"), pageQml.replace("contentReady: true",
                                                                            "contentReady: false")))
        start()
        const token = host.uiTransitionToken
        failSource("itemDetails")
        host.preloadRoute("itemDetails")
        tryVerify(() => !host.pages.itemDetails)
        compare(host.loadFailed, false)
        compare(host.activeRoute, "home")
        compare(host.uiTransitionToken, token)
        verify(timer("routeSettleWatchdog").running)
        host.activeItem.contentReady = true
        compare(host.uiTransitionToken, 0)
        repairSource("itemDetails")
        navigate("itemDetails")
        compare(host.loadFailed, false)
        compare(lastTransition().cache, "miss")
    }

    function test_initialNonHomeErrorCanFallBackWithoutShell() {
        host.shell = null
        failSource("libraryGrid")
        start("libraryGrid")
        verifyFailure("libraryGrid")
        verify(host.back())
        compare(host.route, "home")
        compare(host.activeRoute, "home")
        compare(host.loadFailed, false)
        compare(host.pages.home.status, Loader.Ready)
        compare(shellDouble.homeCalls, 0)
    }

    function test_promotedErrorClearsPendingAndPrewarmContinues() {
        Providers.hasAccounts = true
        start()
        failIncubation("itemDetails")
        host.preloadRoute("itemDetails")
        compare(host.pages.itemDetails.status, Loader.Loading)
        navigate("itemDetails")
        verifyFailure("itemDetails")
        compare(lastTransition().cache, "promoted")
        host.prewarmQueue = ["libraryGrid"]
        const prewarm = timer("routePrewarmTimer")
        prewarm.interval = 1
        prewarm.restart()
        tryVerify(() => Boolean(host.pages.libraryGrid))
        tryCompare(host.pages.libraryGrid, "status", Loader.Ready)
        compare(host.prewarmQueue.length, 0)
        compare(host.pendingLoader, null)
        compare(host.loadFailed, true)
    }

    function test_repeatedFailureCreatesFreshLoader() {
        failSource("home")
        start()
        verifyFailure("home")
        const count = RouteStackTest.transitions().length
        host.retryLoad()
        verifyFailure("home")
        compare(RouteStackTest.transitions().length, count + 1)
        compare(lastTransition().cache, "miss")
        repairSource("home")
        host.retryLoad()
        compare(host.loadFailed, false)
        verify(host.pages.home)
    }

    function test_backgroundFailureRestartsPrewarmStoppedAtBudget() {
        start()
        host.preloadRoute("libraryGrid")
        failIncubation("itemDetails")
        host.preloadRoute("itemDetails")
        const failed = host.pages.itemDetails
        compare(failed.status, Loader.Loading)
        host.prewarmQueue = ["personDetails"]
        const prewarm = timer("routePrewarmTimer")
        prewarm.stop()
        // Emulate the budget check which stops the timer while all three
        // resident slots are occupied, before this load reports its error.
        compare(Object.keys(host.pages).length, host.residentPageBudget)
        tryVerify(() => !host.pages.itemDetails)
        verify(prewarm.running)
        prewarm.interval = 1
        prewarm.restart()
        tryVerify(() => Boolean(host.pages.personDetails))
        compare(host.loadFailed, false)
        compare(host.pendingLoader, null)
    }

    function test_invalidComponentCanBeRepairedAndRevisited() {
        start()
        verify(RouteStackTest.writePage(sourceName("search"), "import QtQuick; Item { invalid syntax }"))
        navigate("search")
        verifyFailure("search")
        verify(RouteStackTest.writePage(sourceName("search"), pageQml))
        verify(host.back())
        navigate("search")
        compare(host.loadFailed, false)
        compare(host.pages.search.status, Loader.Ready)
        compare(lastTransition().cache, "miss")
    }

    function test_residentBudget_data() {
        return [
                    {
                        tag: "unknown",
                        gib: 0,
                        budget: 3
                    },
                    {
                        tag: "tiny",
                        gib: 1,
                        budget: 1
                    },
                    {
                        tag: "small",
                        gib: 2,
                        budget: 3
                    },
                    {
                        tag: "medium",
                        gib: 4,
                        budget: 5
                    },
                    {
                        tag: "large",
                        gib: 8,
                        budget: 8
                    }
                ]
    }

    function test_residentBudget(data) {
        NativeWindow.systemMemoryBytes = data.gib * 1024 * 1024 * 1024
        compare(host.residentPageBudget, data.budget)
        compare(host.pinnedPageKey, data.budget >= 2 ? "home" : "")
    }

    function test_budgetEvictsUnshownThenLeastRecentlyUsedAndPinsHome() {
        start()
        navigate("libraryGrid")
        navigate("itemDetails")
        host.preloadRoute("settings")
        host.preloadRoute("personDetails")
        host.evictBeyondBudget()
        compare(Object.keys(host.pages).sort(), ["home", "itemDetails", "libraryGrid"])
        compare(host.pages.settings, undefined)
        compare(host.pages.personDetails, undefined)
        navigate("search")
        host.evictBeyondBudget()
        compare(Object.keys(host.pages).sort(), ["home", "itemDetails", "search"])
        compare(host.useOrder, ["home", "itemDetails", "search"])
        navigate("itemDetails")
        navigate("personDetails")
        host.evictBeyondBudget()
        compare(Object.keys(host.pages).sort(), ["home", "itemDetails", "personDetails"])
    }

    function test_smallestBudgetCanEvictHomeButNeverTheActivePage() {
        NativeWindow.systemMemoryBytes = 1024 * 1024 * 1024
        start()
        navigate("libraryGrid")
        host.evictBeyondBudget()
        compare(Object.keys(host.pages), ["libraryGrid"])
        compare(host.activeLoader, host.pages.libraryGrid)
        compare(host.pinnedPageKey, "")
    }

    function test_prewarmHonorsBudgetAndPendingReadiness() {
        Providers.hasAccounts = true
        start()
        const prewarm = timer("routePrewarmTimer")
        verify(host.prewarmScheduled)
        verify(prewarm.running)
        host.activeItem.contentReady = false
        prewarm.interval = 1
        prewarm.restart()
        wait(30)
        compare(Object.keys(host.pages).length, 1)
        host.activeItem.contentReady = true
        // A real outstanding Loader is covered by promoted-error recovery;
        // hold this guard deterministically while the short timer ticks.
        host.pendingLoader = host.activeLoader
        wait(30)
        compare(Object.keys(host.pages).length, 1)
        host.pendingLoader = null
        tryCompare(host, "prewarmQueue", ["personDetails", "settings", "subtitleSettings"], 3000)
        tryCompare(prewarm, "running", false)
        compare(Object.keys(host.pages).length, host.residentPageBudget)
    }

    function test_trimReleasesInactiveResidentsIncludingPinnedHomeAndStopsPrewarm() {
        Providers.hasAccounts = true
        start()
        navigate("libraryGrid")
        navigate("itemDetails")
        const active = host.activeLoader
        host.trim()
        compare(Object.keys(host.pages), ["itemDetails"])
        compare(host.activeLoader, active)
        compare(host.activeLoader.visible, true)
        compare(host.prewarmQueue.length, 0)
        compare(timer("routePrewarmTimer").running, false)
        navigate("home")
        compare(lastTransition().cache, "miss")
        compare(host.prewarmQueue.length, 0)
        compare(timer("routePrewarmTimer").running, false)
    }

    function test_transientPagesAreDestroyedOnLeave() {
        start("accounts")
        verify(host.pages.accounts)
        navigate("addProvider")
        compare(host.pages.accounts, undefined)
        navigate("home")
        compare(host.pages.addProvider, undefined)
        verify(host.pages.home)
    }

    function test_watchdogClosesUnsettledPageAsBackstop() {
        verify(RouteStackTest.writePage(sourceName("home"), pageQml.replace("contentReady: true",
                                                                            "contentReady: false")))
        start()
        const watchdog = timer("routeSettleWatchdog")
        compare(watchdog.interval, 5000)
        verify(host.uiTransitionToken > 0)
        compare(host.startupSettled, false)
        watchdog.interval = 1
        watchdog.restart()
        tryCompare(host, "uiTransitionToken", 0)
        compare(host.startupSettled, true)
        compare(watchdog.running, false)
        compare(host.loadFailed, false)
        compare(host.activeItem.contentReady, false)
        const token = RouteStackTest.transitions().length
        compare(RouteStackTest.marks(token), ["instance", "shell", "model_ready", "content_ready"])
    }
}
