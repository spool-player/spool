pragma ComponentBehavior: Bound

import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule

// When Play can't start: the dialog that names the source, the reason and the
// fix, the line it leaves under Play, and a title its source only lists. The
// real details page and dialog, with the app, hub and registry as fixtures.
// Every name is invented.
TestCase {
    id: testCase
    name: "PlayProblemDialog"
    width: 600
    height: 600
    readonly property real fitWidth: Math.min(width, Window.width > 0 ? Window.width : width)
    readonly property real fitHeight: Math.min(height, Window.height > 0 ? Window.height : height)
    visible: true

    property var page: null
    property var calls: []

    function record(name, value) {
        calls = calls.concat([[name, value]])
    }
    function called(name) {
        return calls.filter(call => call[0] === name).map(call => call[1])
    }

    TestScreenshot {
        id: screenshot
    }

    QtObject {
        id: app
        property bool busy: false
        property string startingPlayItemId: ""
        property var playProblem: ({})
        property var playProblems: ({})
        property string playingItemId: ""
        property var bufferingPrompt: ({})
        property real upNextRemainingSeconds: 0
        function playItemId(itemId, fromStart) {
            testCase.record("play", itemId)
            busy = true
            startingPlayItemId = itemId
        }
        function playItemIdFrom(itemId) {
            playItemId(itemId, false)
        }
        function playFromModel(model, index) {
            testCase.record("playFromModel", index)
        }
        function dismissPlayProblem() {
            testCase.record("dismiss", "")
            playProblem = ({})
        }
        function retryPlay(itemId) {
            testCase.record("retry", itemId || "")
            playProblem = ({})
        }
        function playOtherSource(itemId) {
            testCase.record("other", itemId || "")
            playProblem = ({})
        }
        function showErrorToast(message) {
            testCase.record("toast", message)
        }
        // The answer to the Play in flight: it could not start.
        function fail(problem) {
            busy = false
            startingPlayItemId = ""
            const all = Object.assign({}, playProblems)
            all[problem.itemId] = problem
            playProblems = all
            playProblem = problem
        }
    }

    QtObject {
        id: sources
        property var other: ({})
        signal sourceChoicesReady(int requestId, string itemId, var rows)
        signal itemActionsReady(int requestId, var actions, string problem)
        signal capabilitySupportChanged(string accountId)
        function alternatesOf() {
            return []
        }
        function sourceNames() {
            return []
        }
        function requestSourceChoices() {
            return 0
        }
        function otherPlayableSource() {
            return other
        }
        function accountOf(itemId) {
            return String(itemId).split(":")[0]
        }
        function originOf() {
            return {
                "providerName": "Example",
                "serverName": "Den Plex"
            }
        }
        function collectionEditingAvailable() {
            return false
        }
        function requestItemActions() {
            return -1
        }
        function cancelItemActions() {
        }
    }

    QtObject {
        id: providers
        property var accounts: []
        function retryAccount(accountId) {
            testCase.record("retryAccount", accountId)
        }
    }

    QtObject {
        id: content
        property var detailItem: ({})
        property bool detailItemBusy: false
        property bool detailRowsBusy: false
        property var detailSeasons: null
        property var detailSeasonOptions: null
        property var detailSimilarItems: null
        property var detailTrailers: null
        property var detailExtras: null
        property int detailContextInitialIndex: -1
        signal detailRowsChanged
        function detailMediaInfo() {
            return null
        }
        function loadItemDetail() {
        }
        function loadDetailRows() {
        }
        function cancelDetailRequests() {
        }
    }

    QtObject {
        id: browse
        property var items: null
        property string containerId: ""
        property string title: ""
    }

    QtObject {
        id: settings
        property var values: ({})
        property int uiScalePercent: 100
    }

    QtObject {
        id: capabilities
        property bool segments: false
        property bool groupPlayback: false
    }

    QtObject {
        id: nativeWindow
        property real systemMemoryBytes: 0
    }

    QtObject {
        id: itemState
        signal favoriteChanged(string itemId, bool favorite)
        signal playedChanged(string itemId, bool played)
        function setFavorite() {
        }
        function setPlayed() {
        }
    }

    QtObject {
        id: router
        signal routeChanged
    }

    QtObject {
        id: shellFixture
        property string route: "itemDetails"
        property var routeArgs: ({})
        property var detailLayoutMemory: ({})
        function rememberDetailLayout() {
        }
        function runPlayIssue(action, accountId) {
            testCase.record("runPlayIssue", [action, accountId])
        }
    }

    Shell.KeyRouter {
        id: keys
        anchors.fill: parent
        activeTarget: dialogLoader.item || testCase.page
        Item {
            id: host
            width: 768
            height: 884
            transformOrigin: Item.TopLeft
            scale: Math.min(1, testCase.fitWidth / width, testCase.fitHeight / height)

            // Mounted the way AppShell mounts it.
            Loader {
                id: dialogLoader
                anchors.fill: parent
                z: 10
                active: Boolean(app.playProblem && app.playProblem.itemId)
                sourceComponent: Shell.PlayProblemDialog {
                    problem: app.playProblem
                    onIssueAction: (action, accountId) => testCase.record("issueAction", [action, accountId])
                }
                // AppShell gives the page its focus back the same way.
                onActiveChanged: if (!active && testCase.page)
                                     testCase.page.forceActiveFocus()
            }
        }
    }

    Component {
        id: pageComponent
        Pages.ItemDetailsPage {
            anchors.fill: parent
            shell: shellFixture
        }
    }

    function initTestCase() {
        let rendered = false
        testCase.grabToImage(() => rendered = true)
        tryVerify(() => rendered, 60000, "the test window is exposed and renders")
        SurfaceFixture.install("Sources", sources)
        SurfaceFixture.install("App", app)
        SurfaceFixture.install("Providers", providers)
        SurfaceFixture.install("Content", content)
        SurfaceFixture.install("Browse", browse)
        SurfaceFixture.install("Settings", settings)
        SurfaceFixture.install("ItemState", itemState)
        SurfaceFixture.install("Router", router)
        SurfaceFixture.install("ProviderCapabilities", capabilities)
        SurfaceFixture.install("NativeWindow", nativeWindow)
    }

    // Phone 412x915 and Fold inner 768x884 are touch; TV is a remote.
    function useProfile(name) {
        const metrics = ThemeModule.Metrics
        const tv = name === "tv"
        const size = tv ? [1920, 1080] : name === "phone" ? [412, 915] : [768, 884]
        metrics.baselinePx = tv ? 1440 : 720
        metrics.mobileLayout = !tv
        metrics.coarsePointer = !tv
        metrics.pixelsPerMm = tv ? 3.8 : 6.3
        metrics.keyboardFocusActive = tv
        metrics.pointerActive = false
        metrics.viewportWidth = size[0]
        metrics.viewportHeight = size[1]
        host.width = size[0]
        host.height = size[1]
    }

    function init() {
        failOnWarning(/.*/)
        ThemeModule.Theme.reducedMotion = true
        calls = []
        app.busy = false
        app.startingPlayItemId = ""
        app.playProblem = ({})
        app.playProblems = ({})
        sources.other = ({})
        providers.accounts = [account([])]
        useProfile("fold")
    }
    function cleanup() {
        // Let the page's queued scrolling run before it goes.
        wait(0)
        page = null
    }

    function account(issues) {
        return {
            "id": "den",
            "moduleId": "example.plex",
            "providerName": "Example",
            "issues": issues
        }
    }
    function film(extra) {
        return Object.assign({
                                 "movieId": "den:film",
                                 "itemType": "Movie",
                                 "title": "The Film",
                                 "playable": true,
                                 "lookupOnly": false,
                                 "runtimeTicks": 60000000000
                             }, extra || {})
    }
    function torrents(extra) {
        return Object.assign({
                                 "itemId": "den:film",
                                 "accountId": "den",
                                 "sourceName": "Den Plex",
                                 "issue": {
                                     "code": "streaming_server_required",
                                     "severity": "warning",
                                     "summary": "These streams are torrents, which need a streaming server.",
                                     "details": ["Example Add-on"],
                                     "action": "settings",
                                     "actionLabel": "Set a streaming server"
                                 },
                                 "retry": false,
                                 "otherSource": {
                                     "itemId": "loft:film",
                                     "name": "media"
                                 }
                             }, extra || {})
    }
    function openPage(item) {
        if (page) {
            wait(0)
            page.destroy()
        }
        content.detailItem = item
        shellFixture.routeArgs = {
            "itemId": item.movieId,
            "snapshot": item
        }
        page = createTemporaryObject(pageComponent, host)
        verify(page)
        page.forceActiveFocus()
        // Taps go where the buttons are drawn, so wait for the first layout.
        waitForRendering(host)
        return page
    }
    function control(root, name) {
        const item = findChild(root, name)
        verify(item !== null, name)
        return item
    }
    function dialog() {
        return dialogLoader.item
    }
    function button(name) {
        return control(dialog(), name)
    }
    function visibleButtons() {
        return ["playProblemAction", "playProblemOtherSource", "playProblemRetry", "playProblemClose"].filter(name
                                                                                                              => button(
                                                                                                                     name).visible)
    }
    function focusedButton() {
        return visibleButtons().find(name => button(name).activeFocus) || ""
    }
    function openDialog(problem) {
        app.playProblem = problem
        tryVerify(() => dialog() !== null && (!ThemeModule.Metrics.keyboardFocusActive || focusedButton().length > 0),
        2000, "the dialog opens, with a button focused for a remote")
    }
    function findText(root, text) {
        if (!root)
            return null
        if (root.text === text && root.visible)
            return root
        for (let i = 0; i < root.children.length; ++i) {
            const found = findText(root.children[i], text)
            if (found)
                return found
        }
        return null
    }
    // A press where a finger would land, as the accounts tests tap.
    function tap(item) {
        mouseClick(item)
    }

    // Step 0 of the redesign: seven presses of Play on a title whose source
    // has nothing to play. One press is one attempt, the answer is one dialog,
    // and after it closes the same sentence sits under Play.
    function test_sevenPressesAreOneAttemptAndOneAnswer_data() {
        return [
                    {
                        "tag": "touch",
                        "remote": false
                    },
                    {
                        "tag": "remote",
                        "remote": true
                    }
                ]
    }
    function test_sevenPressesAreOneAttemptAndOneAnswer(data) {
        useProfile(data.remote ? "tv" : "fold")
        openPage(film())
        const play = control(page, "detailPrimaryAction")
        const press = () => data.remote ? keyClick(Qt.Key_Return) : tap(play)
        if (data.remote) {
            page.focusDefaultAction()
            tryVerify(() => play.activeFocus)
        }
        press()
        compare(called("play"), ["den:film"])
        // While the source is asked, Play spins and ignores presses.
        verify(control(play, "detailActionSpinner").visible)
        for (let i = 0; i < 3; ++i)
            press()
        compare(called("play").length, 1, "presses while Play starts do nothing")

        app.fail(torrents())
        tryVerify(() => dialog() !== null)
        waitForRendering(host)
        verify(!control(play, "detailActionSpinner").visible)
        // The dialog is modal: the rest of the presses land on it.
        for (let i = 0; i < 3; ++i) {
            if (data.remote)
                keyClick(Qt.Key_Down)
            else
                tap(play)
        }
        compare(called("play").length, 1, "presses behind the dialog do nothing")
        compare(called("toast"), [], "no toast")
        compare(called("dismiss"), [])
        compare(control(dialog(), "playProblemTitle").text, "Can't play from Den Plex")

        if (data.remote)
            keyClick(Qt.Key_Back)
        else
            tap(button("playProblemClose"))
        tryVerify(() => dialog() === null)
        waitForRendering(host)
        compare(called("dismiss").length, 1)
        const line = control(page, "detailPlayProblem")
        verify(line.visible)
        compare(control(line, "issueText:streaming_server_required").text,
                "Den Plex: these streams are torrents, which need a streaming server.")
        const fix = control(page, "detailPlayProblemAction")
        verify(fix.visible)
        compare(fix.text, "Set a streaming server")
        tryVerify(() => fix.mapToItem(page, 0, 0).y > play.mapToItem(page, 0, 0).y + play.height / 2, 2000,
        "the line sits under Play")
        if (data.remote) {
            keyClick(Qt.Key_Down)
            tryVerify(() => fix.activeFocus, 2000, "Down from Play reaches the line's fix")
            keyClick(Qt.Key_Return)
        } else {
            tap(fix)
        }
        compare(called("runPlayIssue"), [["settings", "den"]])
    }

    function test_theLineGoesWithTheRememberedProblem() {
        app.playProblems = {
            "den:film": torrents()
        }
        openPage(film())
        verify(control(page, "detailPlayProblem").visible)
        app.playProblems = ({})
        verify(!control(page, "detailPlayProblem").visible)
    }

    // The fix first, then another copy, then trying again, then Close, in one
    // column; a remote starts on the fix and Back closes.
    function test_buttonOrderAndRemoteFocus() {
        useProfile("tv")
        openPage(film())
        openDialog(torrents({
                                "retry": true
                            }))
        compare(visibleButtons(), ["playProblemAction", "playProblemOtherSource", "playProblemRetry",
                                   "playProblemClose"])
        const y = visibleButtons().map(name => button(name).mapToItem(dialog(), 0, 0).y)
        for (let i = 1; i < y.length; ++i)
            verify(y[i] > y[i - 1], "one column, in order")
        compare(button("playProblemAction").text, "Set a streaming server")
        compare(button("playProblemOtherSource").text, "Play from media")
        compare(button("playProblemRetry").text, "Try again")
        compare(focusedButton(), "playProblemAction")
        keyClick(Qt.Key_Down)
        compare(focusedButton(), "playProblemOtherSource")
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        compare(focusedButton(), "playProblemClose")
        keyClick(Qt.Key_Up)
        compare(focusedButton(), "playProblemRetry")
        // The detail lines are listed under the sentence.
        verify(findText(control(dialog(), "playProblemIssue"), "Example Add-on") !== null)
        keyClick(Qt.Key_Back)
        tryVerify(() => dialog() === null)
        compare(called("dismiss").length, 1)
    }

    function test_eachButtonDoesItsAction_data() {
        return [
                    {
                        "tag": "fix opens settings",
                        "problem": torrents(),
                        "button": "playProblemAction",
                        "expect": [["issueAction", ["settings", "den"]], ["dismiss", ""]]
                    },
                    {
                        "tag": "fix signs in",
                        "problem": torrents({
                                                "issue": {
                                                    "code": "sign_in_required",
                                                    "severity": "error",
                                                    "summary": "Den Plex needs you to sign in again.",
                                                    "details": [],
                                                    "action": "signIn",
                                                    "actionLabel": "Sign in again"
                                                }
                                            }),
                        "button": "playProblemAction",
                        "expect": [["issueAction", ["signIn", "den"]], ["dismiss", ""]]
                    },
                    {
                        "tag": "fix tries again",
                        "problem": torrents({
                                                "retry": true,
                                                "issue": {
                                                    "code": "connection_failed",
                                                    "severity": "error",
                                                    "summary": "Spool could not reach the server.",
                                                    "details": [],
                                                    "action": "retry",
                                                    "actionLabel": "Try again"
                                                }
                                            }),
                        "button": "playProblemAction",
                        "expect": [["retry", ""]]
                    },
                    {
                        "tag": "another copy",
                        "problem": torrents(),
                        "button": "playProblemOtherSource",
                        "expect": [["other", ""]]
                    },
                    {
                        "tag": "try again",
                        "problem": torrents({
                                                "retry": true
                                            }),
                        "button": "playProblemRetry",
                        "expect": [["retry", ""]]
                    },
                    {
                        "tag": "close",
                        "problem": torrents(),
                        "button": "playProblemClose",
                        "expect": [["dismiss", ""]]
                    }
                ]
    }
    function test_eachButtonDoesItsAction(data) {
        openPage(film())
        openDialog(data.problem)
        if (data.problem.issue.action === "retry")
            verify(!button("playProblemRetry").visible, "a fix that tries again is not offered twice")
        tap(button(data.button))
        compare(calls, data.expect)
        tryVerify(() => dialog() === null)
    }

    function test_playFromOnlyWithAnotherPlayableCopy() {
        useProfile("tv")
        openPage(film())
        openDialog(torrents({
                                "otherSource": {}
                            }))
        compare(visibleButtons(), ["playProblemAction", "playProblemClose"])
        app.playProblem = ({})
        tryVerify(() => dialog() === null)
        // Anything else: Spool's sentence, the code muted under it, Try again.
        openDialog(torrents({
                                "otherSource": {},
                                "retry": true,
                                "issue": {
                                    "code": "provider_error",
                                    "severity": "error",
                                    "summary": "Den Plex couldn't start this.",
                                    "details": ["Reason code: provider_error"],
                                    "action": "",
                                    "actionLabel": ""
                                }
                            }))
        compare(visibleButtons(), ["playProblemRetry", "playProblemClose"])
        compare(focusedButton(), "playProblemRetry")
        verify(Boolean(findChild(dialog(), "issueText:provider_error")))
    }

    // A title its source only lists: no Play and no Restart; the reason is
    // first, then its fix and another copy.
    function test_aTitleItsSourceOnlyLists_data() {
        return [
                    {
                        "tag": "with an account issue",
                        "issues": [
                            {
                                "code": "no_stream_addons",
                                "severity": "warning",
                                "summary": "No add-on on this account provides streams.",
                                "details": [],
                                "action": "settings",
                                "actionLabel": "Review add-ons"
                            },
                            {
                                "code": "addons_unused",
                                "severity": "info",
                                "summary": "1 add-on isn't used by Spool",
                                "details": [],
                                "action": "",
                                "actionLabel": ""
                            }
                        ],
                        "code": "no_stream_addons",
                        "text": "No add-on on this account provides streams."
                    },
                    {
                        "tag": "without one",
                        "issues": [
                            {
                                "code": "addons_unused",
                                "severity": "info",
                                "summary": "1 add-on isn't used by Spool",
                                "details": [],
                                "action": "",
                                "actionLabel": ""
                            }
                        ],
                        "code": "lookup_only",
                        "text": "Den Plex only lists this title. None of its sources can play it."
                    }
                ]
    }
    function test_aTitleItsSourceOnlyLists(data) {
        useProfile("tv")
        providers.accounts = [account(data.issues)]
        sources.other = {
            "itemId": "loft:film",
            "name": "media"
        }
        openPage(film({
                          "playable": false,
                          "lookupOnly": true,
                          "resumeTicks": 15000000000
                      }))
        verify(!control(page, "detailPrimaryAction").visible, "no Play")
        verify(!control(page, "detailRestartAction").visible, "no Restart")
        verify(control(page, "detailLookupReason").visible)
        compare(control(page, "issueText:" + data.code).text, data.text)
        const fix = control(page, "detailLookupAction")
        const other = control(page, "detailLookupOtherSource")
        compare(other.text, "Play from media")
        verify(other.visible)
        page.focusDefaultAction()
        if (data.code === "lookup_only") {
            verify(!fix.visible, "Spool's own sentence has no fix")
            tryVerify(() => other.activeFocus, 2000, "another copy is first in the focus order")
        } else {
            verify(fix.visible)
            compare(fix.text, "Review add-ons")
            tryVerify(() => fix.activeFocus, 2000, "the fix is first in the focus order")
            keyClick(Qt.Key_Return)
            compare(called("runPlayIssue"), [["settings", "den"]])
            keyClick(Qt.Key_Right)
            tryVerify(() => other.activeFocus)
        }
        verify(control(page, "detailLookupReason").mapToItem(page, 0, 0).y < other.mapToItem(page, 0, 0).y + 1,
               "the reason comes first")
        keyClick(Qt.Key_Return)
        compare(called("other"), ["den:film"])
        verify(control(other, "detailActionSpinner").visible === false)
    }

    function test_aTitleItsSourceOnlyListsByTouch() {
        sources.other = ({})
        providers.accounts = [account([
                                          {
                                              "code": "sign_in_required",
                                              "severity": "error",
                                              "summary": "Sign in again to keep watching.",
                                              "details": [],
                                              "action": "signIn",
                                              "actionLabel": "Sign in again"
                                          }
                                      ])]
        openPage(film({
                          "playable": false,
                          "lookupOnly": true
                      }))
        verify(!control(page, "detailLookupOtherSource").visible, "no other copy, no Play from")
        tap(control(page, "detailLookupAction"))
        compare(called("runPlayIssue"), [["signIn", "den"]])
        compare(called("play"), [])
    }

    // Offscreen pictures for review, at each profile.
    function test_screenshots_data() {
        return [
                    {
                        "tag": "phone"
                    },
                    {
                        "tag": "fold"
                    },
                    {
                        "tag": "tv"
                    }
                ]
    }
    function test_screenshots(data) {
        if (screenshot.directory.length === 0)
            skip("SPOOL_TEST_SCREENSHOT_DIR is not set")
        useProfile(data.tag)
        openPage(film({
                          "resumeTicks": 15000000000
                      }))
        openDialog(torrents())
        screenshot.save(testCase, host, "dialog-" + data.tag)
        app.dismissPlayProblem()
        app.playProblems = {
            "den:film": torrents()
        }
        tryVerify(() => dialog() === null)
        screenshot.save(testCase, host, "line-" + data.tag)
        app.playProblems = ({})
        providers.accounts = [account([
                                          {
                                              "code": "no_stream_addons",
                                              "severity": "warning",
                                              "summary": "No add-on on this account provides streams.",
                                              "details": [],
                                              "action": "settings",
                                              "actionLabel": "Review add-ons"
                                          }
                                      ])]
        sources.other = {
            "itemId": "loft:film",
            "name": "media"
        }
        openPage(film({
                          "playable": false,
                          "lookupOnly": true
                      }))
        screenshot.save(testCase, host, "unplayable-" + data.tag)
    }
}
