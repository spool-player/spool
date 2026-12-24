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
        property var selectionCoveredItemIds: []
        property var selectionAbout: ({})
        property var selectionEpisodes: ({})
        property bool enabled: true
        property bool mobile: false
        property bool canChooseFolder: true
        property string destination: "/downloads"
        property string problem: ""
        property real freeBytes: -1
        property var calls: []
        property bool startsJobs: false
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
        function downloadNow(id) {
            calls = calls.concat(["downloadNow:" + id])
        }
        function retry(id) {
            calls = calls.concat(["retry:" + id])
        }
        function start(id, option) {
            calls = calls.concat(["start:" + id + ":" + option.label])
            // As the service does: the title joins the list and is no longer asked about.
            if (startsJobs) {
                jobs = jobs.concat([testCase.job("new", "preparing", {
                                                     itemId: id
                                                 })])
                selectionItemId = ""
            }
        }
        function startEpisodes(option) {
            calls = calls.concat(["startEpisodes:" + option.label])
        }
        function cancelAll() {
            calls = calls.concat(["cancelAll"])
        }
        function clearFinished() {
            calls = calls.concat(["clearFinished"])
        }
        function offlineItemId(id) {
            return "offline:" + id
        }
        function close() {
            calls = calls.concat(["close"])
        }
    }
    QtObject {
        id: sources
        property var versions: []
        function downloadOptions(id) {
            return versions
        }
    }
    Component {
        id: dialogComponent
        Shell.DownloadsDialog {
            downloads: testCase.downloadController
            sources: testCase.sourceController
            app: QtObject {
                function playItemId(id) {
                    downloads.calls = downloads.calls.concat(["play:" + id])
                }
            }
        }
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
        downloads.freeBytes = -1
        downloads.selectionItemId = ""
        downloads.selectionAbout = {}
        downloads.selectionEpisodes = {}
        sources.versions = []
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
        verify(dialog.statusText(dialog.selectedJob).startsWith("Waiting"))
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

    function job(id, state, more) {
        return Object.assign({
                                 id: id,
                                 itemId: "item-" + id,
                                 title: id,
                                 state: state,
                                 received: 0,
                                 total: 0
                             }, more || {})
    }

    function test_statusAndTap_data() {
        return [
                    {
                        tag: "waiting",
                        job: job("a", "queued"),
                        status: "Waiting",
                        calls: []
                    },
                    {
                        tag: "no connection",
                        job: job("a", "queued", {
                                     waiting: "network"
                                 }),
                        status: "Waiting for a connection",
                        calls: []
                    },
                    {
                        tag: "mobile data",
                        job: job("a", "queued", {
                                     waiting: "wifi"
                                 }),
                        status: "Waiting for Wi-Fi",
                        calls: [],
                        now: true
                    },
                    {
                        tag: "preparing",
                        job: job("a", "preparing"),
                        status: "Preparing…",
                        calls: []
                    },
                    {
                        tag: "running",
                        job: job("a", "downloading", {
                                     received: 420,
                                     total: 1000
                                 }),
                        status: "42% · 420 B of 1000 B",
                        calls: []
                    },
                    {
                        tag: "paused",
                        job: job("a", "paused", {
                                     received: 420,
                                     total: 1000
                                 }),
                        status: "Paused · 420 B of 1000 B",
                        calls: ["resume:a"]
                    },
                    {
                        tag: "failed",
                        job: job("a", "failed", {
                                     error: "Sign in again to download this."
                                 }),
                        status: "Failed · Sign in again to download this.",
                        calls: ["retry:a"]
                    },
                    {
                        tag: "finished",
                        job: job("a", "complete", {
                                     received: 1000
                                 }),
                        status: "Downloaded · 1000 B",
                        calls: ["close", "play:offline:a"]
                    },
                    {
                        tag: "file gone",
                        job: job("a", "complete", {
                                     missing: "file",
                                     error: "The file is no longer on this device."
                                 }),
                        status: "Failed · The file is no longer on this device.",
                        calls: ["retry:a"]
                    },
                    {
                        tag: "drive away",
                        job: job("a", "complete", {
                                     missing: "drive",
                                     error: "Drive not connected or file unavailable."
                                 }),
                        status: "Drive not connected or file unavailable.",
                        calls: []
                    }
                ]
    }
    function test_statusAndTap(data) {
        downloads.jobs = [data.job]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(0))
        const row = list.itemAtIndex(0)
        compare(row.detail, data.status)
        waitForRendering(dialog)
        mouseClick(row)
        compare(downloads.calls, data.calls)
        const now = findChild(dialog, "downloadNowButton")
        compare(now.visible, data.now === true)
        if (data.now) {
            now.clicked()
            compare(downloads.calls, ["downloadNow:a"])
        }
    }

    // A tap plays a finished file, so deleting it needs another way to choose
    // its row.
    function test_holdingARowOnlySelectsIt() {
        downloads.jobs = [job("a", "complete"), job("b", "complete")]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(1))
        waitForRendering(dialog)
        mousePress(list.itemAtIndex(1))
        tryCompare(dialog, "selectedJobId", "b")
        mouseRelease(list.itemAtIndex(1))
        compare(downloads.calls, [])
        verify(findChild(dialog, "removeDownloadButton").visible)
    }

    function test_startedDownloadIsTheSelectedRow() {
        downloads.startsJobs = true
        downloads.jobs = [job("old", "complete")]
        downloads.selectionItemId = "another"
        const dialog = createTemporaryObject(dialogComponent, testCase)
        dialog.choose({
                          label: "Original"
                      })
        downloads.startsJobs = false
        tryCompare(findChild(dialog, "downloadsList"), "count", 2)
        compare(dialog.selectedJobId, "new", "the buttons are about the title just started")
    }

    function test_seriesStandTogetherUnderOneHeading() {
        const watch = {
            series: "Orbital Watch"
        }
        downloads.jobs = [job("one", "complete", watch), job("film", "queued"), job("two", "queued", watch), job("alone",
                                                                                                                 "queued", {
                                                                                                                     series: "Tidal"
                                                                                                                 })]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const list = findChild(dialog, "downloadsList")
        tryCompare(list, "count", 5)
        const rows = dialog.rows.map(row => row.title)
        compare(rows, ["Orbital Watch · 1 of 2", "one", "two", "film", "alone"])
        tryVerify(() => list.itemAtIndex(0))
        verify(list.itemAtIndex(0).section)
        compare(list.itemAtIndex(0).Accessible.name, "Orbital Watch, 1 of 2 downloaded")
        compare(dialog.selectedJobId, "one", "a heading is never the selected row")
        dialog.focusEntry()
        dialog.routeKey(Qt.Key_Down, "press", false)
        dialog.routeKey(Qt.Key_Down, "press", false)
        compare(dialog.selectedJobId, "film")
        for (let step = 0; step < 4; ++step)
            dialog.routeKey(Qt.Key_Up, "press", false)
        compare(dialog.selectedJobId, "one")
    }

    function test_summaryAndWholeListActions() {
        const gigabyte = 1024 * 1024 * 1024
        downloads.freeBytes = 31 * gigabyte
        downloads.jobs = [job("a", "downloading", {
                                  received: gigabyte,
                                  total: 2 * gigabyte
                              }), job("b", "queued"), job("c", "complete", {
                                                              received: 14 * gigabyte
                                                          }), job("d", "failed"), job("e", "cancelled")]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        compare(findChild(dialog, "downloadsSummary").text,
                "1 downloading · 1 waiting · 14.0 GB on this device · 31.0 GB free")
        const cancelAll = findChild(dialog, "cancelAllDownloadsButton")
        const removeFailed = findChild(dialog, "removeFailedDownloadsButton")
        verify(cancelAll.visible && removeFailed.visible)
        cancelAll.clicked()
        compare(downloads.calls, [], "the whole list is asked about first")
        const question = () => findChild(dialog, "downloadsQuestion").item
        tryVerify(question)
        compare(question().title, "Cancel 2 downloads?")
        compare(question().message, "1.0 GB downloaded so far will be discarded.")
        question().accepted()
        compare(downloads.calls, ["cancelAll"])
        removeFailed.clicked()
        tryVerify(question)
        compare(question().title, "Remove 2 failed downloads from the list?")
        question().accepted()
        compare(downloads.calls, ["cancelAll", "clearFinished"])

        downloads.jobs = [job("a", "queued"), job("c", "complete")]
        verify(!cancelAll.visible, "one download has its own Cancel")
        verify(!removeFailed.visible)
    }

    function test_wholeSeasonIsAskedAboutOnce() {
        const gigabyte = 1024 * 1024 * 1024
        downloads.freeBytes = 31 * gigabyte
        downloads.selectionItemId = "season"
        downloads.selectionAbout = {
            title: "Season 1"
        }
        downloads.selectionEpisodes = {
            loading: true
        }
        sources.versions = [
                    {
                        label: "Original"
                    }
                ]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const summary = findChild(dialog, "downloadsSummary")
        const start = findChild(dialog, "startDownloadButton")
        verify(!start.visible, "nothing to start before the episodes are known")
        tryVerify(() => findChild(dialog, "closeDownloadsButton").activeFocus)
        downloads.selectionEpisodes = {
            total: 12,
            present: 2,
            bytes: 14 * gigabyte
        }
        tryVerify(() => start.visible)
        compare(findChild(dialog, "downloadsTitle").text, "Download Season 1")
        compare(summary.text, "12 episodes · 2 already in Downloads · about 14.0 GB · 31.0 GB free")
        compare(start.text, "Download 10 episodes")
        tryVerify(() => start.activeFocus, 1000, "OK on a remote starts what was asked for")

        downloads.freeBytes = 9 * gigabyte
        compare(summary.text, "Needs about 14.0 GB. 9.0 GB free.")
        verify(start.visible, "the viewer may still try")
        start.clicked()
        compare(downloads.calls, ["startEpisodes:Original"])

        downloads.selectionEpisodes = {
            total: 12,
            present: 12,
            bytes: 0
        }
        verify(!start.visible)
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
