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
}
