import QtQuick
import QtTest
import Spool
import "../../qml/shell" as Shell
import "ScreenshotUtils.js" as Screenshots

TestCase {
    id: testCase
    name: "ToastLayer"
    when: windowShown
    visible: true
    width: 800
    height: 600

    property Item toast

    Shell.KeyRouter {
        id: keys
        activeTarget: toast && toast.retryActionVisible ? toast : null
    }

    Component {
        id: toastComponent
        ToastLayer {
            anchors.fill: parent
        }
    }

    SignalSpy {
        id: announcements
        target: accessibilityProbe
        signalName: "announcement"
    }

    function init() {
        toast = createTemporaryObject(toastComponent, testCase)
        verify(toast)
        announcements.clear()
        failedPage.loadErrorText = ""
    }

    function checkAnnouncement(index, message, politeness) {
        compare(announcements.count, index + 1)
        const args = announcements.signalArguments[index]
        compare(args[0], toast)
        compare(args[1], message)
        compare(args[2], politeness)
    }

    function test_noticeFits_data() {
        const rows = []
        for (const w of [412, 1280])
            for (const zoom of [100, 150])
                rows.push({
                              tag: w + "-" + zoom,
                              w,
                              h: w === 412 ? 915 : 800,
                              zoom
                          })
        return rows
    }

    function test_noticeFits(data) {
        const before = [Metrics.viewportWidth, Metrics.viewportHeight, Metrics.zoomPercent, Metrics.mobileLayout]
        try {
            width = Metrics.viewportWidth = data.w
            height = Metrics.viewportHeight = data.h
            Metrics.zoomPercent = data.zoom
            Metrics.mobileLayout = data.w === 412
            const surface = findChild(toast, "toastSurface")
            const label = findChild(toast, "toastMessage")
            toast.show("Ben joined")
            verify(waitForPolish(toast.Window.window))
            compare(label.lineCount, 1, "label " + label.width + " natural " + label.implicitWidth)
            verify(surface.y > height / 2)
            toast.pageCovered = true
            verify(surface.y > height / 2)
            toast.atTop = true
            verify(surface.y < height / 4)
            toast.showNext()
            toast.show("The connection to the server was lost. ".repeat(6))
            verify(waitForPolish(toast.Window.window))
            verify(label.lineCount > 1 && !label.truncated)
            verify(label.contentWidth <= label.width && label.contentHeight <= surface.height)
            verify(surface.width <= width && surface.height <= height)
        } finally {
            width = 800
            height = 600
            Metrics.viewportWidth = before[0]
            Metrics.viewportHeight = before[1]
            Metrics.zoomPercent = before[2]
            Metrics.mobileLayout = before[3]
        }
    }

    function test_informationAndExitPromptArePolite() {
        toast.show("Downloaded")
        checkAnnouncement(0, "Downloaded", Accessible.Polite)
        toast.show("Press back again to exit", toast.briefDurationMs)
        compare(announcements.count, 1)
        toast.showNext()
        checkAnnouncement(1, "Press back again to exit", Accessible.Polite)
        toast.showNext()
        compare(announcements.count, 2)
        compare(toast.message, "")
    }

    function test_errorsAreAssertiveWhenShown() {
        toast.show("Download failed", 0, true)
        checkAnnouncement(0, "Download failed", Accessible.Assertive)
        toast.show("Could not open file", 0, true)
        compare(announcements.count, 1)
        toast.showNext()
        checkAnnouncement(1, "Could not open file", Accessible.Assertive)
    }

    function test_timerAnnouncesTheNextToast() {
        toast.show("First", 50)
        toast.show("Second")
        checkAnnouncement(0, "First", Accessible.Polite)
        tryCompare(toast, "message", "Second")
        checkAnnouncement(1, "Second", Accessible.Polite)
    }

    function test_onlyDisplayedQueueEntriesAreAnnounced() {
        toast.show("Visible")
        toast.show("Dropped", 0, true)
        toast.show("Next")
        toast.show("Last")
        checkAnnouncement(0, "Visible", Accessible.Polite)
        toast.showNext()
        checkAnnouncement(1, "Next", Accessible.Polite)
        toast.showNext()
        checkAnnouncement(2, "Last", Accessible.Polite)
    }

    function test_actionReplacesQueueAndAnnouncesOnce() {
        toast.show("Visible")
        toast.show("Replaced")
        let triggered = false
        toast.showAction("Subtitle appearance reset", "Undo", function () {
            triggered = true
        })
        checkAnnouncement(1, "Subtitle appearance reset", Accessible.Assertive)
        toast.triggerAction()
        verify(triggered)
        compare(announcements.count, 2)
        compare(toast.message, "")
    }

    // An update that installed itself is news, not an alarm: it stays long
    // enough to reach "What's new" and is announced politely.
    function test_newsWithAnActionStaysLongerAndIsPolite() {
        let opened = false
        toast.showAction("Example Add-on updated to 0.2.1", "What's new", function () {
            opened = true
        }, toast.actionDurationMs, true)
        checkAnnouncement(0, "Example Add-on updated to 0.2.1", Accessible.Polite)
        verify(toast.displayedDurationMs > toast.defaultDurationMs)
        compare(toast.displayedDurationMs, toast.actionDurationMs)
        compare(findChild(toast, "toastAction").kind, "secondary")
        Screenshots.save(testCase, toast, "toast-update")
        toast.triggerAction()
        verify(opened)
        compare(toast.message, "")
    }

    function test_emptyMessagesAreSilent() {
        toast.show("")
        toast.showAction("", "Undo", function () {})
        compare(announcements.count, 0)
    }

    function test_accessibleMessageTracksVisibleToast() {
        toast.show("Downloaded")
        const label = findChild(toast, "toastMessage")
        verify(label)
        compare(accessibilityProbe.inspect(label).role, Accessible.AlertMessage)
        compare(accessibilityProbe.inspect(label).name, "Downloaded")
        toast.showNext()
        compare(accessibilityProbe.inspect(label).name, "")
    }

    QtObject {
        id: fakeRouter
        signal routeChanged
    }

    QtObject {
        id: fakeBrowse
        property bool loadFailed: false
        signal loadErrorChanged
    }

    QtObject {
        id: fakeLiveTv
        property bool loadFailed: false
        signal loadErrorChanged
    }

    QtObject {
        id: fakeApp
        signal pageErrorToast(string message)
        property string playbackRetryMessage: ""
        property bool playbackRetrying: false
        property string busyText: ""
        property int attempts: 0
        function retryPlayback() {
            ++attempts
            playbackRetryMessage = ""
            playbackRetrying = true
        }
    }

    function test_automaticRetryShowsItsReasonWhileBusy() {
        toast.app = fakeApp
        fakeApp.busyText = "Restoring the previous quality…"
        fakeApp.playbackRetrying = true
        const shown = toast.message
        fakeApp.playbackRetrying = false
        fakeApp.busyText = ""
        compare(shown, "Restoring the previous quality…")
        compare(toast.message, "")
    }

    function test_playbackFailureTakesOneRemotePress() {
        toast.app = fakeApp
        fakeApp.attempts = 0
        keys.forceActiveFocus()
        fakeApp.playbackRetryMessage = "The channel stopped broadcasting. Try again in a moment."
        compare(toast.message, fakeApp.playbackRetryMessage)
        compare(toast.actionText, "Try again")
        verify(toast.isError && toast.displayedDurationMs >= toast.actionDurationMs)
        checkAnnouncement(0, toast.message, Accessible.Assertive)
        const button = findChild(toast, "toastAction")
        verify(button && button.visible && button.focused)
        compare(button.kind, "secondary")
        Screenshots.save(testCase, toast, "toast-retry")
        keyClick(Qt.Key_Select)
        compare(fakeApp.attempts, 1)
        compare(toast.message, "Trying again...")
        compare(toast.actionText, "")
        keyClick(Qt.Key_Select)
        compare(fakeApp.attempts, 1)
        fakeApp.playbackRetrying = false
        compare(toast.message, "")
        fakeApp.playbackRetryMessage = "Playback was interrupted."
        keyClick(Qt.Key_Back)
        compare(toast.message, "")
        compare(fakeApp.attempts, 1)
        fakeApp.playbackRetryMessage = ""
    }

    function test_playbackDismissalPreservesUnrelatedMessages() {
        toast.app = fakeApp
        fakeApp.playbackRetryMessage = "Playback failed"
        compare(toast.actionText, "Try again")
        toast.show("Saved")
        fakeApp.playbackRetryMessage = ""
        compare(toast.message, "Saved")
        verify(!toast.isError && !toast.actionText)
        fakeApp.playbackRetryMessage = "Stream failed"
        toast.showAction("Updated", "Details", function () {})
        fakeApp.playbackRetryMessage = ""
        compare(toast.actionText, "Details")
        verify(!toast.isError)
    }

    function test_pageScopedErrorsDismissWhileUnscopedErrorsSurvive() {
        toast.router = fakeRouter
        toast.browse = fakeBrowse
        toast.liveTv = fakeLiveTv
        toast.app = fakeApp

        const surface = findChild(toast, "toastSurface")
        const label = findChild(toast, "toastMessage")
        verify(surface && label)

        // Page-scoped error toast uses error theme and dismisses on route change.
        fakeApp.pageErrorToast("Library refresh failed")
        compare(toast.message, "Library refresh failed")
        compare(toast.isError, true)
        compare(toast.pageScoped, true)
        compare(surface.baseColor, Theme.errorPanel)
        compare(label.color, Theme.errorText)

        fakeRouter.routeChanged()
        compare(toast.message, "")
        compare(toast.isError, false)
        compare(toast.pageScoped, false)

        // Page-scoped error dismisses when inline load error appears on Browse or LiveTv.
        toast.show("Next page failed", 0, true, true)
        compare(toast.message, "Next page failed")
        fakeBrowse.loadFailed = true
        fakeBrowse.loadErrorChanged()
        compare(toast.message, "")
        fakeBrowse.loadFailed = false

        toast.show("Lineup refresh failed", 0, true, true)
        compare(toast.message, "Lineup refresh failed")
        fakeLiveTv.loadFailed = true
        fakeLiveTv.loadErrorChanged()
        compare(toast.message, "")
        fakeLiveTv.loadFailed = false

        // Unscoped error toast survives route changes and inline load errors.
        toast.show("Could not save watch history on this device.", 0, true)
        compare(toast.isError, true)
        compare(toast.pageScoped, false)
        fakeRouter.routeChanged()
        compare(toast.message, "Could not save watch history on this device.")
        fakeBrowse.loadFailed = true
        fakeBrowse.loadErrorChanged()
        compare(toast.message, "Could not save watch history on this device.")
        fakeBrowse.loadFailed = false
        toast.showNext()
        compare(toast.message, "")

        // A queued unscoped error survives route change and inline error while the active page-scoped error goes.
        toast.show("Library refresh failed", 0, true, true)
        toast.show("Quality change failed", 0, true, false)
        fakeRouter.routeChanged()
        compare(toast.message, "Quality change failed")
        compare(toast.isError, true)
        compare(toast.pageScoped, false)
        toast.showNext()

        // Same when dismissed by an inline load error.
        toast.show("Library refresh failed", 0, true, true)
        toast.show("Group playback failed", 0, true, false)
        fakeBrowse.loadFailed = true
        fakeBrowse.loadErrorChanged()
        compare(toast.message, "Group playback failed")
        compare(toast.pageScoped, false)
        fakeBrowse.loadFailed = false
        toast.showNext()

        // A queued page-scoped error behind an unscoped error is dropped without touching the active toast.
        toast.show("Watch history failed", 0, true, false)
        toast.show("Page refresh failed", 0, true, true)
        fakeRouter.routeChanged()
        compare(toast.message, "Watch history failed")
        toast.showNext()
        compare(toast.message, "")

        // Non-error info toast keeps neutral styling and survives route changes.
        toast.show("Signed in")
        compare(toast.isError, false)
        compare(surface.baseColor, Theme.bgPanel)
        compare(label.color, Theme.textPrimary)
        fakeRouter.routeChanged()
        compare(toast.message, "Signed in")
    }

    QtObject {
        id: failedPage
        property string loadErrorText: ""
    }

    function test_toastGivesWayToTheSameErrorOnThePage() {
        const sentence = "Spool could not complete this action. Try again."

        toast.page = failedPage
        // The source reports the failure just before the page shows it.
        toast.show(sentence, 0, true)
        failedPage.loadErrorText = sentence
        compare(toast.message, "")

        // Also while it still waits behind another message.
        failedPage.loadErrorText = ""
        toast.show("Signed in")
        toast.show(sentence, 0, true)
        failedPage.loadErrorText = sentence
        compare(toast.message, "Signed in")
        toast.showNext()
        compare(toast.message, "")

        // Whatever fails while the page stands there is another failure.
        toast.show(sentence, 0, true)
        compare(toast.message, sentence)
        toast.showNext()

        failedPage.loadErrorText = ""
        toast.show("Could not save watch history.", 0, true)
        failedPage.loadErrorText = sentence
        compare(toast.message, "Could not save watch history.")
    }

    function test_comingBackToTheFailedPageKeepsNewerErrors() {
        const sentence = "Spool could not complete this action. Try again."
        failedPage.loadErrorText = sentence
        toast.page = failedPage
        toast.app = fakeApp
        for (const away of ["page", "pageCovered"]) {
            toast[away] = away === "page" ? null : true
            fakeApp.playbackRetryMessage = sentence
            compare(toast.actionText, "Try again")
            toast[away] = away === "page" ? failedPage : false
            compare(toast.actionText, "Try again", away)
            fakeApp.playbackRetryMessage = ""
            compare(toast.message, "")

            toast[away] = away === "page" ? null : true
            toast.show(sentence, 0, true)
            toast[away] = away === "page" ? failedPage : false
            compare(toast.message, sentence, away)
            toast.showNext()
        }

        // Not even a page failing now takes the film's "Try again" away.
        failedPage.loadErrorText = ""
        fakeApp.playbackRetryMessage = sentence
        failedPage.loadErrorText = sentence
        compare(toast.actionText, "Try again")
        fakeApp.playbackRetryMessage = ""
    }
}
