import QtQuick
import QtTest
import Spool

TestCase {
    id: testCase
    name: "ToastLayer"
    when: windowShown
    visible: true
    width: 800
    height: 600

    property Item toast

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
    }

    function checkAnnouncement(index, message, politeness) {
        compare(announcements.count, index + 1)
        const args = announcements.signalArguments[index]
        compare(args[0], toast)
        compare(args[1], message)
        compare(args[2], politeness)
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

    function test_errorToastUsesErrorThemeAndDismissesOnRouteChange() {
        toast.router = fakeRouter
        toast.browse = fakeBrowse
        toast.show("Spool could not complete this action. Try again.", 0, true)
        const surface = findChild(toast, "toastSurface")
        const label = findChild(toast, "toastMessage")
        verify(surface && label)
        compare(toast.isError, true)
        compare(surface.baseColor, Theme.errorPanel)
        compare(label.color, Theme.errorText)

        fakeRouter.routeChanged()
        compare(toast.message, "")
        compare(toast.isError, false)

        // When the page enters an inline load-failed state, a duplicate error toast is dismissed.
        toast.show("Spool could not complete this action. Try again.", 0, true)
        compare(toast.isError, true)
        fakeBrowse.loadFailed = true
        fakeBrowse.loadErrorChanged()
        compare(toast.message, "")
        compare(toast.isError, false)
        fakeBrowse.loadFailed = false

        toast.show("Signed in")
        compare(toast.isError, false)
        compare(surface.baseColor, Theme.bgPanel)
        compare(label.color, Theme.textPrimary)

        fakeRouter.routeChanged()
        compare(toast.message, "Signed in")
    }
}
