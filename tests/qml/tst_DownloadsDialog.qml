import QtQuick
import QtTest
import Spool
import "../../qml/shell" as Shell
import "ViewIncubation.js" as Incubation

TestCase {
    id: testCase
    name: "DownloadsDialog"
    width: 1280
    height: 900
    visible: true
    when: windowShown
    readonly property var downloadController: downloads
    readonly property var sourceController: sources

    QtObject {
        id: downloads
        property var jobs: []
        property string selectionItemId: ""
        property bool enabled: true
        property bool mobile: false
        property bool canChooseFolder: true
        property string destination: "/downloads"
        property string problem: ""
        property var calls: []
        function statusFor(id) {
            return jobs.find(job => job.itemId === id) || ({})
        }
        function pause(id) {
            calls = calls.concat(["pause:" + id])
            jobs = jobs.map(job => Object.assign({}, job, {
                                                     state: "paused"
                                                 }))
        }
        function resume(id) {
            calls = calls.concat(["resume:" + id])
            jobs = jobs.map(job => Object.assign({}, job, {
                                                     state: "queued"
                                                 }))
        }
        function cancel(id) {
            calls = calls.concat(["cancel:" + id])
        }
        function close() {
            calls = calls.concat(["close"])
        }
    }
    QtObject {
        id: sources
        function downloadOptions(id) {
            return []
        }
    }
    Component {
        id: dialogComponent
        Shell.DownloadsDialog {
            downloads: testCase.downloadController
            sources: testCase.sourceController
            app: null
        }
    }

    Component {
        id: forwardingParent
        Item {
            property Item dialog
            property int calls: 0
            function activate() {
                if (++calls < 5)
                    dialog.activate()
            }
        }
    }
    function test_activationStaysInsideDialog() {
        const host = createTemporaryObject(forwardingParent, testCase)
        host.dialog = createTemporaryObject(dialogComponent, host)
        host.forceActiveFocus()
        compare(host.Window.activeFocusItem, host)
        host.activate()
        compare(host.calls, 1)
        compare(downloads.calls.length, 0)
    }

    function test_sizesReadAsOnEveryOtherScreen() {
        downloads.jobs = [
                    {
                        id: "job",
                        itemId: "movie",
                        title: "Movie",
                        state: "paused",
                        received: 1536,
                        total: 2147483648,
                        quality: "Original"
                    }
                ]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        verify(dialog)
        compare(dialog.statusText(downloads.jobs[0]), "Paused · 1.5 KB of 2.0 GB")
    }

    function init() {
        downloads.calls = []
        downloads.enabled = true
        downloads.jobs = [
                    {
                        id: "job",
                        itemId: "movie",
                        title: "Movie",
                        state: "downloading",
                        received: 512,
                        total: 4096,
                        quality: "Original"
                    }
                ]
    }

    function test_pauseResumeRetainsRemoteFocus() {
        const dialog = createTemporaryObject(dialogComponent, testCase)
        verify(dialog)
        tryCompare(dialog, "selectedJobId", "job")
        const pause = findChild(dialog, "pauseDownloadButton")
        const resume = findChild(dialog, "resumeDownloadButton")
        const cancel = findChild(dialog, "cancelDownloadButton")
        // macOS can exclude buttons from the Tab chain.
        cancel.activeFocusOnTab = false
        verify(pause.visible)
        verify(!resume.visible)
        dialog.focusJobAction()
        tryCompare(pause, "activeFocus", true)
        dialog.activate()
        compare(downloads.calls, ["pause:job"])
        tryCompare(dialog, "selectedState", "paused")
        tryCompare(resume, "activeFocus", true)
        verify(dialog.statusText(dialog.selectedJob).startsWith("Paused"))
        dialog.activate()
        compare(downloads.calls, ["pause:job", "resume:job"])
        tryCompare(dialog, "selectedState", "queued")
        tryCompare(pause, "activeFocus", true)
        verify(dialog.statusText(dialog.selectedJob).startsWith("Queued"))
        verify(dialog.routeKey(Qt.Key_Right, "press", false))
        tryCompare(cancel, "activeFocus", true)
        verify(dialog.routeKey(Qt.Key_Left, "press", false))
        tryCompare(pause, "activeFocus", true)
        verify(dialog.routeKey(Qt.Key_Tab, "press", false) === false)
    }

    // Jobs finishing while a row is still incubating, then the dialog closing,
    // must not make the list cancel a row that no longer exists.
    function test_jobsEndingWhileRowsIncubate() {
        failOnWarning(/DelegateModel/)
        downloads.jobs = Array.from({
                                        length: 40
                                    }, (_, index) => Object.assign({}, downloads.jobs[0], {
                                                                       id: "job" + index,
                                                                       itemId: "movie" + index
                                                                   }))
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const list = findChild(dialog, "downloadsList")
        tryCompare(list, "count", 40)
        Incubation.startBufferIncubation(testCase, list)
        downloads.jobs = downloads.jobs.slice(0, 2)
        dialog.syncRows()
        compare(list.count, 2)
        dialog.destroy()
        wait(0)
    }

    function test_disabledDownloadsCannotResume() {
        downloads.jobs = [Object.assign({}, downloads.jobs[0], {
                                            state: "paused"
                                        })]
        downloads.enabled = false
        const dialog = createTemporaryObject(dialogComponent, testCase)
        verify(dialog)
        const resume = findChild(dialog, "resumeDownloadButton")
        verify(!resume.visible)
    }

    function test_sizingMatchesContentAndFooterButtonsAreConsistent() {
        downloads.jobs = [Object.assign({}, downloads.jobs[0], {
                                            state: "complete"
                                        })]
        const singleDialog = createTemporaryObject(dialogComponent, testCase)
        verify(singleDialog)
        const singleList = findChild(singleDialog, "downloadsList")
        const singlePanel = findChild(singleDialog, "overlayDialogPanel")
        const footer = findChild(singleDialog, "downloadsFooter")
        verify(singleList && singlePanel && footer)
        tryCompare(singleList, "count", 1)
        tryVerify(() => singleList.contentHeight > 0 && singlePanel.height > 0)
        verify(singlePanel.height < Metrics.scaled(520), "single-item dialog should shrink-wrap content, got "
               + singlePanel.height)
        for (let i = 0; i < footer.children.length; ++i) {
            const child = footer.children[i]
            verify(child.kind !== undefined, "every footer control must be an ActionButton")
            verify(child.kind === "primary" || child.kind === "secondary", "footer button " + child.text
                   + " must be primary or secondary, got " + child.kind)
        }
        const removeButton = findChild(singleDialog, "removeDownloadButton")
        const closeButton = findChild(singleDialog, "closeDownloadsButton")
        verify(removeButton && closeButton)
        compare(removeButton.kind, "secondary")
        compare(closeButton.kind, "secondary")
        singleDialog.destroy()
        wait(0)

        downloads.jobs = Array.from({
                                        length: 40
                                    }, (_, index) => Object.assign({}, downloads.jobs[0], {
                                                                       id: "job" + index,
                                                                       itemId: "movie" + index,
                                                                       title: "Movie " + index
                                                                   }))
        const manyDialog = createTemporaryObject(dialogComponent, testCase)
        verify(manyDialog)
        const manyList = findChild(manyDialog, "downloadsList")
        const manyPanel = findChild(manyDialog, "overlayDialogPanel")
        tryCompare(manyList, "count", 40)
        tryVerify(() => manyList.contentHeight > manyList.height)
        verify(manyPanel.height <= testCase.height - Metrics.scaled(manyDialog.viewportMargin * 2) + 1)
    }
}
