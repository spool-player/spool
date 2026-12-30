import QtQuick
import QtTest
import Spool
import "../../qml/shell" as Shell
import "../../qml/theme"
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
        property bool askDestination: false
        signal destinationChosen
        function answerDestination(folder) {
            askDestination = false
            calls = calls.concat([folder ? "folder" : "keep"])
            if (!folder)
                destinationChosen()
        }
        property bool canChooseFolder: true
        property string destination: "/downloads"
        property string folderLabel: "In Spool"
        property string problem: ""
        property bool elsewhere: false
        property string lostNotice: ""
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
            jobs = jobs.map(job => job.id === id ? Object.assign({}, job, {
                                                                     waiting: ""
                                                                 }) : job)
        }
        function resumeAll() {
            calls = calls.concat(["resumeAll"])
        }
        function retryAll() {
            calls = calls.concat(["retryAll"])
        }
        function remove(id, listOnly) {
            calls = calls.concat([(listOnly ? "forget:" : "remove:") + id])
        }
        function unlock(id) {
            calls = calls.concat(["unlock:" + id])
        }
        function keep(id) {
            calls = calls.concat(["keep:" + id])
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
        function clearFinished(listOnly) {
            calls = calls.concat([listOnly && listOnly.length ? "clearFinished:" + listOnly.join(",") :
                                                                "clearFinished"])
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

    Shell.KeyRouter {
        id: phone
        width: 411
        height: 860
    }

    function cleanup() {
        phone.activeTarget = null
        Metrics.mobileLayout = false
        Metrics.coarsePointer = false
        Metrics.keyboardFocusActive = true
        Metrics.viewportWidth = 1920
        Metrics.viewportHeight = 1080
        Metrics.baselinePx = 1440
    }

    function init() {
        downloads.calls = []
        downloads.freeBytes = -1
        downloads.selectionItemId = ""
        downloads.selectionAbout = {}
        downloads.selectionEpisodes = {}
        sources.versions = []
        downloads.enabled = true
        downloads.mobile = false
        downloads.askDestination = false
        downloads.elsewhere = false
        downloads.lostNotice = ""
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

    // What a conversion has so far is of no use after a pause.
    function test_pausingAConversionIsAskedAbout() {
        downloads.jobs = [job("job", "downloading", {
                                  received: 4096,
                                  restarts: true
                              })]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        tryCompare(dialog, "selectedJobId", "job")
        const pause = findChild(dialog, "pauseDownloadButton")
        pause.clicked()
        const question = findChild(dialog, "downloadsQuestion")
        tryVerify(() => question.item)
        compare(question.item.title, "Pause download?")
        compare(question.item.message, "A converted download starts again from the beginning.")
        compare(downloads.calls, [])
        dialog.back()
        tryVerify(() => !question.item)
        tryCompare(pause, "activeFocus", true)
        pause.clicked()
        tryVerify(() => question.item)
        question.item.accepted()
        compare(downloads.calls, ["pause:job"])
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

    function test_tvDriveExample() {
        const dialog = createTemporaryObject(dialogComponent, testCase)
        compare(findChild(dialog, "downloadFolderPath").placeholderText, "/tmp/usb/sda/sda1")
    }

    function test_statusAndTap_data() {
        const usbNotice = "Spool can’t see a USB drive at this folder. Some TVs don’t let apps use USB drives."
        return [
                    {
                        tag: "waiting",
                        job: job("a", "queued"),
                        status: "Waiting",
                        calls: []
                    },
                    {
                        tag: "open question",
                        job: job("a", "preparing", {
                                     waiting: "choice"
                                 }),
                        status: "Waiting for your choice",
                        calls: []
                    },
                    {
                        tag: "busy server",
                        job: job("a", "queued", {
                                     waiting: "server"
                                 }),
                        status: "Waiting for the server",
                        calls: []
                    },
                    {
                        tag: "hidden USB drive",
                        job: job("a", "queued", {
                                     waiting: "drive",
                                     error: usbNotice
                                 }),
                        status: usbNotice,
                        calls: []
                    },
                    {
                        tag: "conversion paused",
                        job: job("a", "paused", {
                                     received: 4096,
                                     restarts: true
                                 }),
                        status: "Paused · A converted download starts again from the beginning.",
                        calls: ["resume:a"]
                    },
                    {
                        tag: "hidden USB drive paused",
                        job: job("a", "paused", {
                                     error: usbNotice
                                 }),
                        status: usbNotice,
                        calls: ["resume:a"]
                    },
                    {
                        tag: "drive disconnected",
                        job: job("a", "queued", {
                                     waiting: "drive"
                                 }),
                        status: "Plug in the drive to continue.",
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
                        status: "Waiting for Wi-Fi without a data limit",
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
    function test_pressedRowCannotChangeAction() {
        downloads.jobs = [job("a", "downloading")]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(0))
        const row = list.itemAtIndex(0)
        verify(waitForPolish(dialog.Window.window))
        mousePress(row, 30, 20)
        downloads.jobs = [job("a", "paused")]
        tryVerify(() => row.modelData.state === "paused")
        mouseRelease(row, 30, 20)
        compare(downloads.calls, [])
        mouseClick(row, 30, 20)
        compare(downloads.calls, ["resume:a"])
    }

    function test_statusAndTap(data) {
        downloads.jobs = [data.job]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(0))
        const row = list.itemAtIndex(0)
        compare(row.detail, data.status)
        verify(waitForPolish(dialog.Window.window))
        mouseClick(row)
        compare(downloads.calls, data.calls)
        const now = findChild(dialog, "downloadNowButton")
        compare(now.visible, data.now === true)
        if (data.now) {
            InputKeys.focus(now)
            dialog.activate()
            compare(downloads.calls, ["downloadNow:a"])
            tryVerify(() => findChild(dialog, "pauseDownloadButton").activeFocus, 1000, "the focus goes on")
        }
    }

    function test_signInToResume() {
        downloads.jobs = [job("a", "queued", {
                                  waiting: "signIn",
                                  accountId: "viewer"
                              })]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(0))
        compare(list.itemAtIndex(0).detail, "Waiting for sign-in")
        let target = ""
        dialog.signIn.connect(id => target = id)
        const button = findChild(dialog, "signInDownloadButton")
        verify(button.visible)
        InputKeys.focus(button)
        dialog.activate()
        compare(target, "viewer")
    }

    function test_whatElseADownloadWaitsFor() {
        downloads.jobs = [job("a", "queued", {
                                  waiting: "credentials"
                              }), job("b", "queued", {
                                          waiting: "certificate"
                                      })]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(1))
        compare(list.itemAtIndex(0).detail, "Unlock your credential store to continue.")
        compare(list.itemAtIndex(1).detail, "Waiting until you trust the server’s certificate")
        const button = findChild(dialog, "unlockDownloadButton")
        verify(button.visible)
        InputKeys.focus(button)
        dialog.activate()
        compare(downloads.calls, ["unlock:a"])
        dialog.selectRow(1)
        verify(!button.visible)
    }

    // A tap plays a finished file, so deleting it needs another way to choose
    // its row.
    function test_holdingARowOnlySelectsIt() {
        downloads.jobs = [job("a", "complete"), job("b", "complete")]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(1))
        verify(waitForPolish(dialog.Window.window))
        mousePress(list.itemAtIndex(1))
        tryCompare(dialog, "selectedJobId", "b")
        mouseRelease(list.itemAtIndex(1))
        compare(downloads.calls, [])
        verify(findChild(dialog, "removeDownloadButton").visible)
    }

    function test_downloadSizes() {
        downloads.selectionItemId = "film"
        sources.versions = [
                    {
                        label: "Original",
                        mode: "original"
                    },
                    {
                        label: "SD",
                        mode: "transcoded",
                        maxBitrate: 8388608,
                        maxHeight: 480
                    },
                    {
                        label: "HD",
                        mode: "transcoded",
                        maxHeight: 720
                    }
                ]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        tryVerify(() => dialog.options.length === 3)
        downloads.selectionAbout = {
            videoHeight: 480
        }
        tryVerify(() => dialog.options.length === 2)
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(0) && list.itemAtIndex(1))
        compare(list.itemAtIndex(0).detail, "")
        compare(list.itemAtIndex(0).Accessible.name, "Original")
        compare(list.itemAtIndex(0).Accessible.description, "Original file")
        compare(list.itemAtIndex(0).height, list.itemAtIndex(1).height)
        compare(dialog.options[1].label, "SD")
        downloads.selectionAbout = {
            videoHeight: 480,
            size: 2147483648,
            runtimeTicks: 100000000
        }
        tryVerify(() => list.itemAtIndex(0)?.detail === "2.0 GB")
        compare(list.itemAtIndex(1).detail, "about 10.0 MB")
        const status = dialog.statusText({
                                             state: "downloading",
                                             received: 5242880,
                                             estimated: 10485760
                                         })
        verify(status.includes("50%") && status.includes("about 10.0 MB"), status)
    }

    function test_firstDestination() {
        downloads.mobile = true
        downloads.askDestination = true
        downloads.selectionItemId = "another"
        const dialog = createTemporaryObject(dialogComponent, testCase)
        dialog.choose({
                          label: "Original"
                      })
        compare(downloads.calls, [])
        dialog.back()
        compare(downloads.calls, ["keep", "start:another:Original"])
        dialog.choose({
                          label: "Converted"
                      })
        compare(downloads.calls[2], "start:another:Converted")
    }

    function test_firstFolderWaitsForPicker() {
        downloads.mobile = true
        downloads.askDestination = true
        downloads.selectionItemId = "another"
        const dialog = createTemporaryObject(dialogComponent, testCase)
        dialog.choose({
                          label: "Original"
                      })
        tryVerify(() => findChild(dialog, "downloadsQuestion").item)
        findChild(dialog, "downloadsQuestion").item.alternativeChosen()
        compare(downloads.calls, ["folder"])
        downloads.destinationChosen()
        compare(downloads.calls, ["folder", "start:another:Original"])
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
            series: "Orbital Watch",
            titleInSeries: "S01E01 · Pilot"
        }
        downloads.jobs = [job("one", "complete", watch), job("film", "queued"), job("two", "queued", watch), job("alone",
                                                                                                                 "queued", {
                                                                                                                     series: "Tidal"
                                                                                                                 })]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const list = findChild(dialog, "downloadsList")
        tryCompare(list, "count", 5)
        tryVerify(() => list.itemAtIndex(4))
        compare([0, 1, 2, 3, 4].map(index => list.itemAtIndex(index).label), ["Orbital Watch · 1 of 2", "S01E01 · Pilot",
                                                                              "S01E01 · Pilot", "film", "alone"],
                "a heading names the series for its rows")
        tryVerify(() => list.itemAtIndex(0))
        verify(list.itemAtIndex(0).section)
        compare(list.itemAtIndex(0).Accessible.name, "Orbital Watch, 1 of 2 downloaded")
        compare(dialog.selectedJobId, "one", "a heading is never the selected row")
        dialog.focusInitial()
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
                                                          }), job("d", "failed", {
                                                                      received: 3 * gigabyte
                                                                  }), job("e", "cancelled")]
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
        compare(question().message, "3.0 GB downloaded so far will be discarded. Downloaded files stay on this device.")
        question().accepted()
        compare(downloads.calls, ["cancelAll", "clearFinished"])

        downloads.jobs = [job("a", "queued"), job("c", "complete")]
        verify(!cancelAll.visible, "one download has its own Cancel")
        verify(!removeFailed.visible)
    }

    function test_aWholeFileCanBeKept() {
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const keep = findChild(dialog, "keepDownloadButton")
        downloads.jobs = [job("a", "failed")]
        verify(!keep.visible, "nothing to keep")
        downloads.jobs = [job("a", "failed", {
                                  keep: true
                              })]
        tryVerify(() => keep.visible)
        compare(keep.text, "Keep it")
        keep.clicked()
        compare(downloads.calls, ["keep:a"])
    }

    function test_wholeListGoesOnAtOnce() {
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const retryAll = findChild(dialog, "retryAllDownloadsButton")
        const resumeAll = findChild(dialog, "resumeAllDownloadsButton")
        downloads.jobs = [job("a", "failed"), job("b", "cancelled"), job("c", "paused")]
        verify(!retryAll.visible, "one failed download has its own Try again")
        verify(!resumeAll.visible, "one paused download has its own Resume")
        downloads.jobs = [job("a", "paused"), job("b", "queued"), job("c", "paused")]
        verify(resumeAll.visible)
        resumeAll.clicked()
        compare(downloads.calls, ["resumeAll"])
        downloads.calls = []
        downloads.jobs = [job("a", "failed"), job("b", "failed"), job("c", "paused")]
        verify(retryAll.visible)
        retryAll.clicked()
        compare(downloads.calls, ["retryAll"])
        downloads.enabled = false
        verify(!retryAll.visible)
    }

    function test_lostListSaysSo() {
        downloads.jobs = []
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const note = findChild(dialog, "downloadsEmptyNote")
        const openFolder = findChild(dialog, "openDownloadFolderButton")
        verify(note.text.startsWith("Nothing downloaded yet") && !openFolder.visible)
        downloads.elsewhere = true
        verify(note.text.includes("other Spool window") && !openFolder.visible)
        downloads.elsewhere = false
        downloads.lostNotice = "Spool could not read its download list."
        compare(note.text, downloads.lostNotice)
        verify(note.visible && openFolder.visible, "the files can still be reached")
        downloads.mobile = true
        verify(!openFolder.visible)
    }

    function test_otherWindowsDownloadsAreOnlyShown() {
        downloads.jobs = ["downloading", "paused", "failed"].map(state => job(state, state, {
                                                                                  elsewhere: true
                                                                              })).concat([job("done", "complete")])
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const buttons = ["pause", "resume", "cancel", "remove"].map(name => name + "DownloadButton").concat(
                  ["cancelAllDownloadsButton", "removeFailedDownloadsButton"])
        for (const row of downloads.jobs.slice(0, 3)) {
            dialog.selectedJobId = row.id
            for (const name of buttons)
                verify(!findChild(dialog, name).visible, name + " for " + row.state)
            compare(dialog.statusText(row), "In your other Spool window")
            dialog.activateJob(row)
        }
        compare(downloads.calls, [])
        verify(!dialog.summary().includes("downloading"))
        dialog.selectedJobId = "done"
        compare(dialog.offered, ["play", "delete"])
    }

    function test_removeFromMissingDrive() {
        downloads.jobs = [job("a", "complete", {
                                  missing: "drive"
                              }), job("b", "failed", {
                                          missing: "drive",
                                          received: 400
                                      }), job("c", "cancelled", {
                                                  missing: "drive"
                                              }), job("d", "failed", {
                                                          received: 20
                                                      })]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const question = () => findChild(dialog, "downloadsQuestion").item
        tryCompare(dialog, "selectedJobId", "a")
        compare(dialog.offered, ["remove"])
        const remove = findChild(dialog, "removeDownloadButton")
        remove.clicked()
        tryVerify(question)
        compare(question().message,
                "Only the list entry will be removed. The file will stay on the drive if it reconnects.")
        downloads.jobs = [job("a", "complete")].concat(downloads.jobs.slice(1))
        question().accepted()
        compare(downloads.calls, ["forget:a"], "reconnecting during confirmation must never delete the file")
        dialog.selectRow(2)
        remove.clicked()
        tryVerify(question)
        verify(question().message.includes("Only the list entry"))
        question().accepted()
        compare(downloads.calls, ["forget:a", "forget:c"])
        findChild(dialog, "removeFailedDownloadsButton").clicked()
        tryVerify(question)
        verify(question().message.includes("20 B") && question().message.includes("files will stay on those drives"))
        question().accepted()
        compare(downloads.calls, ["forget:a", "forget:c", "clearFinished:b,c"])
    }

    function test_removingAPartIsAskedAbout() {
        downloads.jobs = [job("a", "failed", {
                                  received: 2 * 1024 * 1024 * 1024
                              }), job("b", "failed")]
        const dialog = createTemporaryObject(dialogComponent, testCase)
        const remove = findChild(dialog, "removeDownloadButton")
        const question = () => findChild(dialog, "downloadsQuestion").item
        tryCompare(dialog, "selectedJobId", "a")
        remove.clicked()
        compare(downloads.calls, [], "what has arrived is not thrown away unasked")
        tryVerify(question)
        compare(question().message, "2.0 GB downloaded so far will be discarded.")
        question().accepted()
        compare(downloads.calls, ["remove:a"])
        dialog.selectRow(1)
        remove.clicked()
        compare(downloads.calls, ["remove:a", "remove:b"], "nothing arrived, nothing to ask")
    }

    // On a phone the list has the screen, and a title's actions are in its row.
    function phoneDialog(properties) {
        Metrics.mobileLayout = true
        Metrics.coarsePointer = true
        Metrics.keyboardFocusActive = false
        Metrics.viewportWidth = phone.width
        Metrics.viewportHeight = phone.height
        Metrics.baselinePx = 640
        const dialog = createTemporaryObject(dialogComponent, phone, properties || ({}))
        const panel = findChild(dialog, "overlayDialogPanel")
        tryVerify(() => Math.abs(panel.y + panel.height - phone.height) < 1, 2000, "a sheet stands on the bottom edge")
        return dialog
    }
    function rowMenu(dialog) {
        return findChild(dialog, "downloadRowMenu").item
    }

    function test_jobChangesDuringPress_data() {
        const cases = []
        for (const input of ["touch", "mouse", "OK", "button", "hold"]) {
            for (const state of ["preparing", "queued", "downloading", "replaced"]) {
                cases.push({
                               tag: input + "-" + state,
                               input: input,
                               state: state
                           })
            }
        }
        return cases
    }

    function test_jobChangesDuringPress(data) {
        const replaced = data.state === "replaced"
        const finished = data.state === "downloading"
        downloads.jobs = [job("a", replaced ? "downloading" : data.state, {
                                  waiting: data.state === "queued" ? "wifi" : ""
                              }), job("b", "downloading")]
        const dialog = phoneDialog()
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(0))
        const row = list.itemAtIndex(0)
        const button = data.input === "button"
        const hold = data.input === "hold"
        const target = button ? findChild(row, "downloadRowMenuButton") : row
        let taps = 0
        row.activated.connect(() => ++taps)
        verify(waitForPolish(dialog.Window.window))
        const point = target.mapToItem(phone, target.width / 2, 20)
        const touch = data.input === "touch" || hold ? touchEvent(phone) : null
        if (data.input === "OK") {
            phone.activeTarget = dialog
            list.forceActiveFocus()
            keyPress(Qt.Key_Return)
        } else if (touch) {
            touch.press(0, phone, point.x, point.y).commit()
        } else {
            mousePress(phone, point.x, point.y)
        }
        if (replaced)
            // OK follows the selection through a reorder, so remove its job.
            downloads.jobs = data.input === "OK" ? downloads.jobs.slice(1) : downloads.jobs.slice().reverse()
        else
            downloads.jobs = [job("a", finished ? "complete" : "downloading"), downloads.jobs[1]]
        tryVerify(() => list.itemAtIndex(0)?.modelData.id === downloads.jobs[0].id && list.itemAtIndex(
                            0).modelData.state === downloads.jobs[0].state)
        if (hold)
            wait(Metrics.longPressSeconds * 1000 + 150)
        if (data.input === "OK")
            keyRelease(Qt.Key_Return)
        else if (touch)
            touch.release(0, phone, point.x, point.y).commit()
        else
            mouseRelease(phone, point.x, point.y)
        compare(downloads.calls, [])
        compare(taps, !replaced && !finished && !button && !hold ? 1 : 0)
        compare(dialog.menuJobId, !replaced && (!finished || button || hold) ? "a" : "")
    }

    function test_phoneListFillsTheScreen() {
        downloads.jobs = [job("a", "downloading", {
                                  received: 10,
                                  total: 100
                              }), job("b", "queued"), job("c", "complete")]
        const dialog = phoneDialog()
        const panel = findChild(dialog, "overlayDialogPanel")
        compare(panel.width, phone.width)
        verify(panel.height > phone.height * 0.95, "the list has the screen's height, got " + panel.height)
        const summary = findChild(dialog, "downloadsSummary")
        Metrics.baselinePx = 400
        compare(summary.font.pixelSize, Metrics.metaSizePx + Metrics.scaled(1), "as the second line of a row")
        verify(summary.font.pixelSize < Metrics.bodySizePx + Metrics.scaled(2), "smaller than a title")
        Metrics.baselinePx = 640
        const shown = Array.from(findChild(dialog, "downloadsFooter").children).filter(button => button.visible)
        compare(shown.map(button => button.text), ["Cancel all"], "the bottom is for the whole list")
        findChild(dialog, "closeDownloadsSheet").clicked()
        compare(downloads.calls, ["close"])
    }

    function test_phoneRowButtonIsFreeOfTheScrollBar() {
        downloads.jobs = Array.from({
                                        length: 30
                                    }, (_, index) => job("job" + index, "queued"))
        const dialog = phoneDialog()
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(2) && list.contentHeight > list.height)
        verify(waitForPolish(dialog.Window.window))
        mouseClick(findChild(list.itemAtIndex(2), "downloadRowMenuButton"))
        tryVerify(() => rowMenu(dialog))
        compare(rowMenu(dialog).title, "job2")
    }

    function test_phoneRowHasItsOwnActions() {
        downloads.jobs = [job("a", "downloading", {
                                  received: 10,
                                  total: 100
                              }), job("b", "queued", {
                                          waiting: "wifi"
                                      }), job("c", "complete", {
                                                  received: 100
                                              })]
        const dialog = phoneDialog()
        const list = findChild(dialog, "downloadsList")
        tryVerify(() => list.itemAtIndex(2))
        const labels = () => rowMenu(dialog) ? rowMenu(dialog).entries.map(entry => entry.label) : []
        verify(waitForPolish(dialog.Window.window))
        mouseClick(list.itemAtIndex(0))
        tryVerify(() => rowMenu(dialog), 1000, "a tap has nothing better to do for a running download")
        compare(labels(), ["Pause", "Cancel download"])
        verify(rowMenu(dialog).sheetShown, "in the sheet every menu on a phone is")
        verify(rowMenu(dialog).height < phone.height / 2, "no higher than its rows, got " + rowMenu(dialog).height)
        const menuList = findChild(rowMenu(dialog), "downloadActions")
        tryVerify(() => menuList.itemAtIndex(0))
        const first = menuList.itemAtIndex(0)
        downloads.jobs = downloads.jobs.map(job => job.id === "a" ? Object.assign({}, job, {
                                                                                      received: 20
                                                                                  }) : job)
        wait(0)
        verify(menuList.itemAtIndex(0) === first, "arriving bytes leave the menu under the finger alone")
        rowMenu(dialog).chosen("cancel")
        verify(!rowMenu(dialog))
        const question = () => findChild(dialog, "downloadsQuestion").item
        tryVerify(question)
        compare(question().message, "20 B downloaded so far will be discarded.")
        question().accepted()
        compare(downloads.calls, ["cancel:a"])
        // The sheet that is gone takes its dimmed background along one turn later.
        wait(0)

        mouseClick(findChild(list.itemAtIndex(1), "downloadRowMenuButton"))
        tryVerify(() => rowMenu(dialog))
        compare(labels(), ["Download now", "Pause", "Cancel download"])
        rowMenu(dialog).chosen("now")
        compare(downloads.calls, ["cancel:a", "downloadNow:b"])

        wait(0)
        findChild(list.itemAtIndex(2), "downloadRowMenuButton").clicked()
        tryVerify(() => rowMenu(dialog))
        compare(labels(), ["Play offline", "Delete downloaded file"])
        const offered = index => {
            const list = findChild(rowMenu(dialog), "downloadActions")
            return list ? list.itemAtIndex(index) : null
        }
        tryVerify(() => offered(1))
        verify(!offered(0).destructive)
        verify(offered(1).destructive, "set apart, as Delete from server is")
        dialog.back()
        verify(!rowMenu(dialog), "Back puts the menu away first")
        compare(downloads.calls.length, 2)
        findChild(list.itemAtIndex(2), "downloadRowMenuButton").clicked()
        tryVerify(() => rowMenu(dialog))
        const jobs = downloads.jobs
        downloads.jobs = jobs.slice(0, 2)
        tryVerify(() => !rowMenu(dialog), 1000, "a title that goes takes its menu along")
        dialog.back()
        compare(downloads.calls.length, 3, "and Back is for the list again")
        downloads.jobs = jobs
        tryVerify(() => list.itemAtIndex(2))
        verify(waitForPolish(dialog.Window.window))
        downloads.calls = []
        mouseClick(list.itemAtIndex(2), 40, 20)
        compare(downloads.calls, ["close", "play:offline:c"], "a tap still plays")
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
        const original = {
            label: "Original",
            mode: "original"
        }
        sources.versions = [original]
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
        compare(summary.text, "12 episodes · 2 already in Downloads · originals about 14.0 GB · 31.0 GB free")
        compare(start.text, "Download 10 episodes")
        tryVerify(() => start.activeFocus, 1000, "OK on a remote starts what was asked for")

        downloads.freeBytes = 9 * gigabyte
        compare(summary.text, "The original files need about 14.0 GB. 9.0 GB free.")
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
