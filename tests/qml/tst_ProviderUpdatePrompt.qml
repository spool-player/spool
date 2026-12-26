import QtQuick
import QtTest
import "../../qml/shell" as Shell
import "../../qml/theme"
import "ScreenshotUtils.js" as Screenshots

TestCase {
    id: testCase
    name: "ProviderUpdatePrompt"
    visible: true
    when: windowShown
    width: 1920
    height: 1080

    QtObject {
        id: fakeStore
        property var updates: []
        property var calls: []
        function update(id) {
            calls = calls.concat(["update:" + id])
        }
        function dismissUpdate(id) {
            calls = calls.concat(["dismiss:" + id])
        }
    }

    QtObject {
        id: fakeSettings
        property var values: ({
                                  "providers/updates": "ask"
                              })
        function value(key) {
            return values[key]
        }
    }

    // Home with the prompt along its bottom edge, as AppShell mounts it.
    // Small enough that its buttons sit inside the smallest CI display: a
    // Windows runner's screen can be smaller than this window, and clicks
    // past its edge never arrive. Screenshots size it themselves.
    Component {
        id: homeComponent
        Rectangle {
            id: home
            property alias prompt: prompt
            property int leaves: 0
            width: 1000
            height: 600
            color: Theme.bg

            Shell.ProviderUpdatePrompt {
                id: prompt
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.bottomMargin: Metrics.scaled(24)
                shown: true
                store: fakeStore
                settings: fakeSettings
                // AppShell gives it focus when it asks for it.
                onFocusRequested: forceActiveFocus()
                onLeaveRequested: home.leaves += 1
            }
        }
    }

    function init() {
        failOnWarning(/.*/)
        Screenshots.resetMetrics(Metrics, testCase)
        fakeStore.updates = []
        fakeStore.calls = []
        setPolicy("ask")
    }

    function cleanup() {
        Screenshots.resetMetrics(Metrics, testCase)
    }

    function setPolicy(policy) {
        fakeSettings.values = ({
                                   "providers/updates": policy
                               })
    }

    function entry(id, name, fields) {
        return Object.assign({
                                 "id": id,
                                 "name": name,
                                 "version": "0.2.2",
                                 "notes": "",
                                 "changes": [],
                                 "review": false,
                                 "dismissed": false
                             }, fields || {})
    }

    function createHome() {
        const home = createTemporaryObject(homeComponent, testCase)
        verify(home)
        return home
    }

    // The card lays itself out once it is shown: click where it has settled.
    function tap(home, name) {
        verify(waitForPolish(home.Window.window))
        const button = findChild(home, name)
        verify(button.visible && button.enabled)
        mouseClick(button)
    }

    function title(home) {
        return findChild(home, "providerUpdatePromptTitle").text
    }

    function test_showsOnlyWhatNeedsTheViewer() {
        const home = createHome()
        fakeStore.updates = [entry("example.addon", "Example Add-on", {
                                       "notes": "Adds live TV."
                                   })]
        verify(home.prompt.visible, "ask first offers the update")
        compare(title(home), "Update for Example Add-on")
        compare(findChild(home, "providerUpdatePromptDetail").text, "Version 0.2.2. What's new: Adds live TV.")
        compare(findChild(home, "providerUpdateAccept").text, "Update")
        setPolicy("auto")
        verify(!home.prompt.visible, "automatic updates do not ask")
        setPolicy("manual")
        verify(!home.prompt.visible, "only when I check does not ask")
        fakeStore.updates = [entry("example.addon", "Example Add-on", {
                                       "review": true
                                   })]
        verify(home.prompt.visible, "an update waiting for review asks under any policy")
        compare(title(home), "Example Add-on update needs your OK")
        compare(findChild(home, "providerUpdateAccept").text, "Review")
        fakeStore.updates = [entry("example.addon", "Example Add-on", {
                                       "review": true,
                                       "dismissed": true
                                   })]
        verify(!home.prompt.visible, "a version the viewer said not now to stays away")
    }

    function test_severalUpdatesAreOnePrompt() {
        const home = createHome()
        fakeStore.updates = [entry("example.addon", "Example Add-on"), entry("sample.source", "Sample Source")]
        compare(title(home), "Updates for Example Add-on and Sample Source")
        tap(home, "providerUpdateAccept")
        tryCompare(fakeStore, "calls", ["update:example.addon", "update:sample.source"])
    }

    function test_notNowIsRememberedByTouch() {
        Screenshots.applySize(Metrics, Screenshots.sizes[0], testCase)
        const home = createHome()
        fakeStore.updates = [entry("example.addon", "Example Add-on")]
        const notNow = findChild(home, "providerUpdateNotNow")
        verify(notNow.height >= Metrics.touchTargetPx)
        tap(home, "providerUpdateNotNow")
        tryCompare(fakeStore, "calls", ["dismiss:example.addon"])
    }

    function test_remoteReachesAndOperatesThePrompt() {
        const home = createHome()
        fakeStore.updates = [entry("example.addon", "Example Add-on", {
                                       "review": true
                                   })]
        tryVerify(() => findChild(home, "providerUpdateAccept").activeFocus, 1000,
        "the prompt asks for focus as it appears and starts on its action")
        verify(home.prompt.routeKey(Qt.Key_Left, "press", false))
        verify(findChild(home, "providerUpdateNotNow").activeFocus)
        verify(home.prompt.routeKey(Qt.Key_Right, "press", false))
        verify(findChild(home, "providerUpdateAccept").activeFocus)
        waitOutAcceptGuard(home)
        home.prompt.activate()
        compare(fakeStore.calls, ["update:example.addon"], "Review asks the store, which opens the review dialog")
        compare(home.leaves, 1, "and hands focus back")

        verify(home.prompt.routeKey(Qt.Key_Up, "press", false))
        compare(home.leaves, 2, "Up leaves the prompt for the page")

        verify(home.prompt.back())
        verify(!home.prompt.visible, "Back sets the prompt aside without answering")
        compare(fakeStore.calls, ["update:example.addon"])
        fakeStore.updates = fakeStore.updates.concat([entry("sample.source", "Sample Source", {
                                                                "review": true
                                                            })])
        verify(!home.prompt.visible, "the same review is still asked about first, and stays aside")
        fakeStore.updates = [entry("sample.source", "Sample Source")]
        verify(home.prompt.visible, "something new to ask about brings it back")
    }

    function waitOutAcceptGuard(home) {
        tryVerify(() => !home.prompt.acceptHeld, 2000, "the prompt accepts OK a moment after it took focus")
    }

    // Runs `act` in the very turn the prompt starts holding OK back, however
    // slow that turn was, and returns what it recorded once it has run.
    function whenGuardStarts(home, act) {
        const seen = {
            "record": null
        }
        const started = () => {
            if (!home.prompt.acceptHeld || seen.record !== null)
                return
            home.prompt.acceptHeldChanged.disconnect(started)
            seen.record = act()
        }
        home.prompt.acceptHeldChanged.connect(started)
        return seen
    }

    // The prompt can appear just as an OK press meant for Home arrives.
    function test_anOkPressOnItsWayDoesNotAnswer() {
        const home = createHome()
        const early = whenGuardStarts(home, () => {
            home.prompt.activate()
            return fakeStore.calls.slice()
        })
        fakeStore.updates = [entry("example.addon", "Example Add-on")]
        tryVerify(() => early.record !== null && findChild(home, "providerUpdateAccept").activeFocus)
        compare(early.record, [], "OK right after the prompt took focus does nothing")
        verify(home.prompt.routeKey(Qt.Key_Left, "press", false))
        verify(findChild(home, "providerUpdateNotNow").activeFocus, "direction keys work at once")
        verify(home.prompt.routeKey(Qt.Key_Right, "press", false))
        waitOutAcceptGuard(home)
        home.prompt.activate()
        compare(fakeStore.calls, ["update:example.addon"], "a fresh press after the pause answers")
    }

    function test_backWorksAtOnce() {
        const home = createHome()
        const early = whenGuardStarts(home, () => ({
            "handled": home.prompt.back(),
            "visible": home.prompt.visible,
            "calls": fakeStore.calls.slice()
        }))
        fakeStore.updates = [entry("example.addon", "Example Add-on")]
        tryVerify(() => early.record !== null)
        verify(early.record.handled, "Back is handled while OK is held back")
        verify(!early.record.visible, "and closes the prompt")
        compare(early.record.calls, [])
    }

    Component {
        id: reviewDialogComponent
        Shell.ProviderReviewDialog {
            providerName: "Example Add-on"
            version: "0.2.2"
            changes: ["Can now connect to api.example.com", "Can now search your local network"]
            notes: "Adds live TV."
        }
    }

    function test_reviewDialogNamesWhatTheUpdateAdds() {
        const dialog = createTemporaryObject(reviewDialogComponent, testCase)
        compare(dialog.title, "Update Example Add-on to 0.2.2?")
        compare(dialog.message, "This update can do more than the version you have:\n"
                + "• Can now connect to api.example.com\n• Can now search your local network\n\nWhat's new: Adds live TV.")
        compare(dialog.confirmText, "Update")
        compare(dialog.cancelText, "Cancel")
    }

    function test_remoteNotNow() {
        const home = createHome()
        fakeStore.updates = [entry("example.addon", "Example Add-on")]
        tryVerify(() => home.prompt.activeFocus)
        home.prompt.routeKey(Qt.Key_Left, "press", false)
        waitOutAcceptGuard(home)
        home.prompt.activate()
        compare(fakeStore.calls, ["dismiss:example.addon"])
        compare(home.leaves, 1)
    }

    QtObject {
        id: updatingStore
        signal updated(string id, string name, string version, bool background)
        property var updateInfo: ({})
    }

    Component {
        id: noticesComponent
        Shell.ProviderUpdateNotices {
            property var said: []
            store: updatingStore
            groupWindowMs: 50
            onNotify: (message, detailsId) => said = said.concat([[message, detailsId]])
        }
    }

    function test_noticesGroupInstallsThatLandTogether() {
        const notices = createTemporaryObject(noticesComponent, testCase)
        updatingStore.updateInfo = ({
                                        "sample.source": {
                                            "notes": "Adds live TV.",
                                            "changes": []
                                        }
                                    })
        updatingStore.updated("example.addon", "Example Add-on", "0.2.1", true)
        updatingStore.updated("sample.source", "Sample Source", "1.4.0", true)
        tryCompare(notices, "said", [["Example Add-on and Sample Source updated", "sample.source"]])
        updatingStore.updated("example.addon", "Example Add-on", "0.2.2", true)
        tryCompare(notices, "said", [["Example Add-on and Sample Source updated", "sample.source"],
                                     ["Example Add-on updated to 0.2.2", ""]])
    }

    function test_noticesWaitForThePlayer() {
        const notices = createTemporaryObject(noticesComponent, testCase)
        updatingStore.updateInfo = ({})
        notices.held = true
        updatingStore.updated("example.addon", "Example Add-on", "0.2.1", true)
        wait(150)
        compare(notices.said, [], "nothing is said over the player")
        notices.held = false
        tryCompare(notices, "said", [["Example Add-on updated to 0.2.1", ""]])
    }

    function test_screenshots() {
        const cases = [
                  {
                      "name": "update",
                      "updates": [entry("example.addon", "Example Add-on", {
                                            "notes": "Adds a live TV guide and fixes sign-in on some servers."
                                        })]
                  },
                  {
                      "name": "review",
                      "updates": [entry("example.addon", "Example Add-on", {
                                            "review": true
                                        })]
                  }
              ]
        for (const size of [Screenshots.sizes[0], Screenshots.sizes[2]]) {
            Screenshots.applySize(Metrics, size, testCase)
            for (const shot of cases) {
                const home = createHome()
                home.width = size.width
                home.height = size.height
                fakeStore.updates = shot.updates
                verify(waitForPolish(home.Window.window))
                const card = findChild(home, "providerUpdatePrompt")
                const accept = findChild(home, "providerUpdateAccept")
                // The resize lays the card out again over the next frames.
                tryVerify(() => card.x >= 0 && card.x + card.width <= home.width, 5000, "the prompt fits across")
                tryVerify(() => accept.mapToItem(home, accept.width, 0).x <= card.x + card.width, 5000,
                "its buttons stay on the card")
                waitForRendering(home)
                Screenshots.save(testCase, home, "home-prompt-" + shot.name + "-" + size.name)
                home.visible = false
            }
        }
    }
}
