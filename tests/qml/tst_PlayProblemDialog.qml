pragma ComponentBehavior: Bound

import QtQuick
import QtTest
import Spool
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
    // The dialog's hold, so presses that must land inside it can hold it
    // past any stall of a starved runner.
    property int holdMs: 700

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
        signal playbackSourcesChanged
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
        function playItemIdFrom(itemId, positionTicks, runtimeTicks) {
            testCase.record("playFrom", [itemId, positionTicks, runtimeTicks])
            busy = true
            startingPlayItemId = itemId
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
        function playQueueNext() {
            testCase.record("next", "")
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
        signal alternatesChanged(var itemIds)
        signal sourceChoicesReady(int requestId, string itemId, var rows)
        signal itemActionsReady(int requestId, var actions, string problem)
        signal downloadSupportReady(string id)
        signal capabilitySupportChanged(string accountId)
        property int requests: 0
        function alternatesOf() {
            return other.itemId ? ["den:film", other.itemId] : []
        }
        function sourceNames() {
            return []
        }
        function requestSourceChoices() {
            return ++requests
        }
        function otherPlayableSource() {
            // The hub returns a fresh QVariantMap with each answer.
            return Object.assign({}, other)
        }
        function accountOf(itemId) {
            return String(itemId).split(":")[0]
        }
        function sourceNameOf() {
            return "Den Plex"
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
        id: downloads
        readonly property bool supported: false
        readonly property bool enabled: false
        readonly property var jobs: []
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
        function loadDetailRowsNear() {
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
                    acceptHoldMs: testCase.holdMs
                    onIssueAction: (action, accountId) => testCase.record("issueAction", [action, accountId])
                }
                // AppShell gives the page its focus back the same way.
                onActiveChanged: if (!active && testCase.page)
                                     testCase.page.forceActiveFocus()
            }
        }
    }

    Component {
        id: bareDialog
        Shell.PlayProblemDialog {}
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
        SurfaceFixture.install("Downloads", downloads)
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
        holdMs = 700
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
                                     "details": ["From Example Add-on"],
                                     "action": "settings",
                                     "actionLabel": "Set a streaming server"
                                 },
                                 "retry": false,
                                 "otherSource": {
                                     "itemId": "loft:film",
                                     "name": "Den Jellyfin"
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
        // Taps go where the buttons are drawn, so wait for the first layout. Play can show up after that frame's
        // layout, and until the row has made room for it, it lies on its neighbours.
        waitForRendering(host)
        verify(waitForPolish(host.Window.window), "the page's layout settles")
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
        return ["playProblemOtherSource", "playProblemAction", "playProblemRetry", "playProblemNext",
                "playProblemClose"].filter(name => button(name).visible)
    }
    function focusedButton() {
        return visibleButtons().find(name => button(name).activeFocus) || ""
    }
    // Open, and past the moment in which it ignores OK and taps.
    function openDialog(problem) {
        app.playProblem = problem
        tryVerify(() => dialog() !== null && !dialog().acceptHeld && (!ThemeModule.Metrics.keyboardFocusActive
                                                                      || focusedButton().length > 0), 2000,
        "the dialog opens and takes presses, with a button focused for a remote")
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
        // Every press is the same press: OK on a remote, a tap where Play was
        // and then where the dialog's first button is.
        const press = () => {
            if (data.remote)
                keyClick(Qt.Key_Return)
            else
                tap(dialog() ? button("playProblemOtherSource") : play)
        }
        if (data.remote) {
            page.focusDefaultAction()
            tryVerify(() => play.activeFocus)
        }
        press()
        compare(called("play"), ["den:film"])
        // While the source is asked, Play spins and ignores presses.
        verify(control(play, "detailActionSpinner").visible)
        press()
        press()
        compare(called("play").length, 1, "presses while Play starts do nothing")

        // The answer arrives with presses still on their way: they land on
        // the dialog as it appears and must not answer it unread. The hold
        // outlasts any pause here, so only the guard decides.
        holdMs = 60000
        app.fail(torrents())
        tryVerify(() => dialog() !== null && (data.remote ? focusedButton() === "playProblemOtherSource" : button(
                                                                "playProblemOtherSource").width > 0), 2000,
        "the dialog is ready for the presses on their way")
        verify(dialog().acceptHeld, "the dialog opens holding OK and taps")
        verify(!control(play, "detailActionSpinner").visible)
        for (let i = 0; i < 4; ++i)
            press()
        compare(called("play").length, 1, "one press of Play is one attempt")
        compare(called("issueAction"), [], "a press on its way does not run the fix")
        compare(called("other"), [], "a press on its way does not play another copy")
        compare(called("retry"), [], "a press on its way does not try again")
        compare(called("dismiss"), [], "a press on its way does not close the dialog")
        compare(called("toast"), [], "no toast")
        verify(dialog() !== null, "the dialog is still up")
        verify(dialog().acceptHeld, "the presses landed while the dialog held them")
        compare(control(dialog(), "playProblemTitle").text, "Can’t play from Den Plex")
        // Back closes at once.
        keyClick(Qt.Key_Back)
        tryVerify(() => dialog() === null)
        compare(called("dismiss").length, 1, "Back closes while OK is held")

        // Once the moment has passed, a press answers it.
        holdMs = 700
        app.fail(torrents())
        tryVerify(() => dialog() !== null)
        tryVerify(() => !dialog().acceptHeld, 2000, "the dialog takes presses a moment after it opens")
        if (data.remote)
            tryVerify(() => focusedButton() === "playProblemOtherSource")
        press()
        compare(called("other"), [""], "a later press plays the other copy")
        tryVerify(() => dialog() === null)
        verify(waitForPolish(host.Window.window))
        const line = control(page, "detailPlayProblem")
        verify(line.visible)
        compare(control(line, "issueText:streaming_server_required").text,
                "Den Plex: These streams are torrents, which need a streaming server.")
        const fix = control(page, "detailPlayProblemAction")
        verify(fix.visible)
        compare(fix.text, "Set a streaming server")
        tryVerify(() => fix.mapToItem(page, 0, 0).y > play.mapToItem(page, 0, 0).y + play.height / 2, 2000,
        "the line sits under Play")
        if (data.remote) {
            page.focusDefaultAction()
            tryVerify(() => play.activeFocus)
            keyClick(Qt.Key_Down)
            tryVerify(() => fix.activeFocus, 2000, "Down from Play reaches the line's fix")
            keyClick(Qt.Key_Return)
        } else {
            tap(fix)
        }
        compare(called("runPlayIssue"), [["settings", "den"]])
    }

    // As shipped, the dialog holds OK and taps for 700 ms.
    function test_theHoldLasts700Milliseconds() {
        const shipped = createTemporaryObject(bareDialog, host, {
                                                  "problem": torrents()
                                              })
        verify(shipped)
        compare(shipped.acceptHoldMs, 700)
        verify(shipped.acceptHeld, "it holds from the moment it opens")
    }

    // The provider's sentence is kept as written, after the source's name.
    function test_theLineKeepsTheSentenceAsWritten() {
        app.playProblems = {
            "den:film": torrents({
                                     "issue": {
                                         "code": "addon_silent",
                                         "severity": "warning",
                                         "summary": "Example Add-on did not answer.",
                                         "details": [],
                                         "action": "",
                                         "actionLabel": ""
                                     }
                                 })
        }
        openPage(film())
        compare(control(page, "issueText:addon_silent").text, "Den Plex: Example Add-on did not answer.")
        verify(!control(page, "detailPlayProblemAction").visible, "no fix, no button")
    }

    // A sentence that names the source further on is not led by it again.
    function test_theLineNamesTheSourceOnce() {
        app.playProblems = {
            "den:film": torrents({
                                     "issue": {
                                         "code": "media_failed",
                                         "severity": "error",
                                         "summary": "Spool could not play the file Den Plex sent.",
                                         "details": [],
                                         "action": "",
                                         "actionLabel": ""
                                     }
                                 })
        }
        openPage(film())
        compare(control(page, "issueText:media_failed").text, "Spool could not play the file Den Plex sent.")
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
        compare(visibleButtons(), ["playProblemOtherSource", "playProblemAction", "playProblemRetry",
                                   "playProblemClose"])
        const y = visibleButtons().map(name => button(name).mapToItem(dialog(), 0, 0).y)
        for (let i = 1; i < y.length; ++i)
            verify(y[i] > y[i - 1], "one column, in order")
        compare(button("playProblemAction").text, "Set a streaming server")
        compare(button("playProblemOtherSource").text, "Play from Den Jellyfin")
        compare(button("playProblemRetry").text, "Try again")
        compare(button("playProblemOtherSource").kind, "primary")
        compare(button("playProblemAction").kind, "secondary")
        compare(focusedButton(), "playProblemOtherSource")
        keyClick(Qt.Key_Down)
        compare(focusedButton(), "playProblemAction")
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        compare(focusedButton(), "playProblemClose")
        keyClick(Qt.Key_Up)
        compare(focusedButton(), "playProblemRetry")
        // The detail lines are listed under the sentence.
        verify(findText(control(dialog(), "playProblemIssue"), "From Example Add-on") !== null)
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

    // The copy on offer can drop out, or change, while the viewer reads.
    function test_theOfferedCopyChangesUnderTheRemote() {
        useProfile("tv")
        openPage(film())
        openDialog(torrents())
        compare(focusedButton(), "playProblemOtherSource")
        app.playProblem = torrents({
                                       "otherSource": {
                                           "itemId": "attic:film",
                                           "name": "Attic"
                                       }
                                   })
        compare(button("playProblemOtherSource").text, "Play from Attic")
        verify(dialog().acceptHeld, "OK meant for the old words does not start the new copy")
        keyClick(Qt.Key_Return)
        compare(called("other"), [])
        app.playProblem = torrents({
                                       "otherSource": {}
                                   })
        tryVerify(() => focusedButton() === "playProblemAction", 2000, "focus moves to a button that is there")
        tryVerify(() => !dialog().acceptHeld)
        keyClick(Qt.Key_Return)
        compare(called("issueAction"), [["settings", "den"]], "OK works after the change")
    }

    // Every copy has been asked: no source is named, and nothing leads back.
    function test_everyCopyRefused() {
        useProfile("tv")
        openPage(film())
        openDialog(torrents({
                                "sourceName": "",
                                "retry": true,
                                "otherSource": {},
                                "issue": {
                                    "code": "no_copy_plays",
                                    "severity": "error",
                                    "summary": "Den Plex and Loft couldn't play this title.",
                                    "details": ["Den Plex took too long to respond."],
                                    "action": "",
                                    "actionLabel": ""
                                }
                            }))
        compare(control(dialog(), "playProblemTitle").text, "Can’t play this item")
        compare(visibleButtons(), ["playProblemRetry", "playProblemClose"])
    }

    function test_playFromOnlyWithAnotherPlayableCopy() {
        useProfile("tv")
        openPage(film())
        openDialog(torrents({
                                "otherSource": {}
                            }))
        compare(visibleButtons(), ["playProblemAction", "playProblemClose"])
        compare(focusedButton(), "playProblemAction", "without another copy the fix is first")
        compare(button("playProblemAction").kind, "primary")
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
    // first, then another copy and its fix.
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
                        "accountIssue": "No add-on on this account provides streams."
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
                        "accountIssue": ""
                    }
                ]
    }
    function test_latePlayableCopy() {
        useProfile("tv")
        providers.accounts = [account([])]
        openPage(film({
                          playable: false,
                          lookupOnly: true
                      }))
        const other = control(page, "detailLookupOtherSource")
        const before = sources.requests
        verify(!other.visible)
        // Like the C++ map, this change is invisible to a QML binding.
        sources.other.itemId = "loft:film"
        sources.other.name = "Den Jellyfin"
        sources.alternatesChanged(["den:another"])
        verify(!other.visible)
        compare(sources.requests, before)
        sources.alternatesChanged(["den:film", "loft:film"])
        compare(sources.requests, before + 1)
        tryVerify(() => other.visible)
        compare(other.text, "Play from Den Jellyfin")
    }

    function test_aTitleItsSourceOnlyLists(data) {
        useProfile("tv")
        providers.accounts = [account(data.issues)]
        sources.other = {
            "itemId": "loft:film",
            "name": "Den Jellyfin"
        }
        openPage(film({
                          "playable": false,
                          "lookupOnly": true,
                          "resumeTicks": 15000000000
                      }))
        verify(!control(page, "detailPrimaryAction").visible, "no Play")
        verify(!control(page, "detailRestartAction").visible, "no Restart")
        verify(control(page, "detailLookupReason").visible)
        // The source and the reason, always first.
        const reason = control(page, "detailLookupIssue")
        compare(reason.severity, "info")
        compare(control(reason, "issueText:lookup_only").text,
                "Den Plex lists this title but has nothing to play for it.")
        const accountLine = control(page, "detailLookupAccountIssue")
        compare(accountLine.visible, data.accountIssue.length > 0, "the account's warning, when it has one")
        if (data.accountIssue.length > 0) {
            compare(control(accountLine, "issueText:no_stream_addons").text, data.accountIssue)
            verify(!accountLine.inline, "the account's warning is a line of its own")
            verify(reason.mapToItem(page, 0, 0).y < accountLine.mapToItem(page, 0, 0).y,
                   "the source's line comes first")

        }
        const fix = control(page, "detailLookupAction")
        const other = control(page, "detailLookupOtherSource")
        compare(other.text, "Play from Den Jellyfin")
        verify(other.visible)
        page.focusDefaultAction()
        if (data.accountIssue.length === 0) {
            verify(!fix.visible, "Spool's own sentence has no fix")
            tryVerify(() => other.activeFocus, 2000, "another copy is first in the focus order")
        } else {
            verify(fix.visible)
            compare(fix.text, "Review add-ons")
            verify(other.primary && !fix.primary, "another copy is the primary button")
            tryVerify(() => other.activeFocus, 2000, "another copy is first in the focus order")
            keyClick(Qt.Key_Right)
            tryVerify(() => fix.activeFocus)
            keyClick(Qt.Key_Return)
            compare(called("runPlayIssue"), [["settings", "den"]])
            keyClick(Qt.Key_Left)
            tryVerify(() => other.activeFocus)
        }
        verify(control(page, "detailLookupReason").mapToItem(page, 0, 0).y < other.mapToItem(page, 0, 0).y + 1,
               "the reason comes first")
        keyClick(Qt.Key_Return)
        // As with the source menu, the progress the page shows is where the
        // other copy resumes.
        compare(called("playFrom"), [["loft:film", 15000000000, 60000000000]])
        verify(control(other, "detailActionSpinner").visible, "the pressed button spins while its Play starts")
        keyClick(Qt.Key_Return)
        compare(called("playFrom").length, 1, "one press, one attempt")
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
        verify(control(page, "detailLookupAction").primary, "the fix is the primary button")
        tap(control(page, "detailLookupAction"))
        compare(called("runPlayIssue"), [["signIn", "den"]])
        compare(called("play"), [])
        // With no progress shown, the other copy plays as a plain Play.
        sources.other = {
            "itemId": "loft:film",
            "name": "Den Jellyfin"
        }
        openPage(film({
                          "playable": false,
                          "lookupOnly": true
                      }))
        tap(control(page, "detailLookupOtherSource"))
        compare(called("play"), ["loft:film"])
        compare(called("playFrom"), [])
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
        if (!TestScreenshots.directory)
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
            "name": "Den Jellyfin"
        }
        openPage(film({
                          "playable": false,
                          "lookupOnly": true
                      }))
        screenshot.save(testCase, host, "unplayable-" + data.tag)
    }

    // The episode of a queue that broke off: again, or on to the next one.
    function test_aBrokenEpisodeCanBeSkipped_data() {
        return [
                    {
                        "tag": "more to come",
                        "next": true
                    },
                    {
                        "tag": "the last one",
                        "next": false
                    }
                ]
    }
    function test_aBrokenEpisodeCanBeSkipped(data) {
        useProfile("tv")
        openDialog({
                       "itemId": "den:film",
                       "accountId": "den",
                       "sourceName": "Den Plex",
                       "issue": {
                           "summary": "The stream stopped coming through."
                       },
                       "retry": true,
                       "next": data.next
                   })
        compare(visibleButtons(), data.next ? ["playProblemRetry", "playProblemNext", "playProblemClose"] :
                                              ["playProblemRetry", "playProblemClose"])
        compare(focusedButton(), "playProblemRetry")
        if (!data.next)
            return
        keyClick(Qt.Key_Down)
        compare(focusedButton(), "playProblemNext")
        keyClick(Qt.Key_Return)
        compare(called("next").length, 1)
        compare(called("retry").length, 0)
        tryVerify(() => dialog() === null)
    }
}
