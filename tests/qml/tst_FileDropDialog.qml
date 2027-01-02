import QtQuick
import QtTest
import "ScreenshotUtils.js" as Screenshots
import "../../qml/shell" as Shell

// Everything that opens files or links goes through this dialog.
TestCase {
    id: testCase
    name: "FileDropDialog"
    width: 1280
    height: 800
    visible: true
    when: windowShown
    property var dialog

    QtObject {
        id: store
        property var transfers: []
        property var classified: []
        property var inspected: []
        property var installs: []
        property int releases: 0
        signal filesClassified(string requestId, var packages, var media, string error)
        signal fileInspectionFinished(string requestId, var preview, string error)
        signal fileInstallationFinished(string token, string moduleId, string error)
        function classifyFiles(urls) {
            classified = classified.concat([urls])
            return "classify-" + classified.length
        }
        function inspectFile(url) {
            inspected = inspected.concat([String(url)])
            return "inspect-" + inspected.length
        }
        function installInspected(token) {
            installs = installs.concat([token])
        }
        function cancelInspection() {
        }
        function releaseFiles() {
            ++releases
            app.playedAtRelease = app.played.length
        }
        function answer(packages, media, error = "") {
            filesClassified("classify-" + classified.length, packages, media, error)
        }
    }

    QtObject {
        id: app
        property var played: []
        property int playedAtRelease: 0
        property var toasts: []
        function playLocalFiles(urls, append) {
            played = played.concat([
                                       {
                                           "urls": urls.map(String),
                                           "append": append
                                       }
                                   ])
        }
        function showErrorToast(message) {
            toasts = toasts.concat([message])
        }
    }

    QtObject {
        id: player
        property bool sessionActive: false
        property bool localPlaylist: false
    }

    Component {
        id: dialogComponent
        Shell.FileDropDialog {
            shell: testCase
        }
    }

    function initTestCase() {
        SurfaceFixture.install("Store", store)
        SurfaceFixture.install("App", app)
        SurfaceFixture.install("Player", player)
    }

    function init() {
        store.classified = []
        store.inspected = []
        store.installs = []
        app.played = []
        app.toasts = []
        player.sessionActive = false
        dialog = createTemporaryObject(dialogComponent, testCase)
        verify(dialog)
    }

    function test_mixedFiles() {
        const packages = ["file:///a.szo", "file:///b.szo"]
        const films = ["file:///a.mkv", "file:///b.mkv"]
        dialog.submitUrls(packages.concat(films))
        store.answer(packages, films)
        tryCompare(dialog, "phase", "mixed")
        const description = findChild(dialog, "dropDescription")
        verify(description)
        compare(description.wrapMode, Text.Wrap)
        verify(description.text.includes("Review"))
        Screenshots.save(testCase, testCase, "dropped-files")
    }

    function test_openedFromOutsidePlaysInPlaceOfWhatIsPlaying() {
        player.sessionActive = true
        dialog.submitUrls(["file:///a.mkv", "file:///b.mkv"], true)
        store.answer([], ["file:///a.mkv", "file:///b.mkv"])
        compare(app.played, [
                    {
                        "urls": ["file:///a.mkv", "file:///b.mkv"],
                        "append": false
                    }
                ])
        verify(!dialog.opened)
        // Files stay open until the player has taken them, and no longer.
        store.releases = 0
        tryVerify(() => store.releases > 0)
        compare(app.playedAtRelease, 1)
        // The next drop still asks.
        dialog.submitUrls(["file:///c.mkv"])
        store.answer([], ["file:///c.mkv"])
        compare(app.played.length, 1)
        compare(dialog.phase, "media")
    }

    function test_cancelDoesNotWaitForASlowLender() {
        dialog.submitUrls(["content://lender.invalid/slow"], true)
        compare(dialog.phase, "classifying")
        store.releases = 0
        dialog.back()
        verify(!dialog.opened)
        tryVerify(() => store.releases > 0)
        store.answer([], ["content://lender.invalid/slow"])
        compare(app.played.length, 0)
    }

    function test_whatCannotBeOpenedIsAToast() {
        dialog.submitUrls(["file:///missing.mkv"], true)
        store.answer([], [], "There is no file there.")
        compare(app.toasts, ["There is no file there."])
        compare(app.played.length, 0)
        verify(!dialog.opened)
    }

    function test_aProviderLinkAsksBeforeItInstalls() {
        dialog.submitUrls(["https://store.invalid/x.szo"], true)
        store.answer(["https://store.invalid/x.szo"], [])
        compare(store.inspected, ["https://store.invalid/x.szo"])
        store.fileInspectionFinished("inspect-1", {
                                         "token": "approve-me",
                                         "id": "fixture.x",
                                         "host": "store.invalid",
                                         "linkHost": "store.invalid"
                                     }, "")
        compare(dialog.phase, "consent")
        compare(store.installs.length, 0)
        verify(dialog.packageDescription().includes("download from store.invalid —"))
        dialog.back()
        compare(store.installs.length, 0)
        verify(!dialog.opened)
    }

    function test_aPackageFromAnotherHostNamesBothHosts() {
        dialog.submitUrls(["https://feed.invalid/spool-provider.json"], true)
        store.answer(["https://feed.invalid/spool-provider.json"], [])
        store.fileInspectionFinished("inspect-1", {
                                         "token": "approve-me",
                                         "id": "fixture.x",
                                         "host": "packages.invalid",
                                         "linkHost": "feed.invalid"
                                     }, "")
        verify(dialog.packageDescription().includes("download from packages.invalid, through a link on feed.invalid —"))
    }

    function test_whatAPackageSaysStaysInItsLine() {
        dialog.submitUrls(["https://store.invalid/x.szo"], true)
        store.answer(["https://store.invalid/x.szo"], [])
        store.fileInspectionFinished("inspect-1", {
                                         "token": "approve-me",
                                         "name": "%0 %2",
                                         "id": "%1",
                                         "publisher": "%3",
                                         "host": "store.invalid",
                                         "version": "2",
                                         "installedVersion": "1",
                                         "isUpdate": true,
                                         "summary": "%1 %14",
                                         "capabilities": ["search"],
                                         "sha256": "abc"
                                     }, "")
        compare(dialog.packageDescription().split("\n").slice(0, 11), ["Provider: %0 %2", "ID: %1",
                                                                       "Publisher (not verified): %3",
                                                                       "Source: download from store.invalid — unverified executable provider code",
                                                                       "Installed source: Not installed",
                                                                       "Version: 1 → 2", "", "%1 %14", "",
                                                                       "Capabilities:", "• search"])
        verify(dialog.packageDescription().includes(
                   "\nSHA-256 (byte integrity only, not publisher authentication):\nabc\n"))
        dialog.back()
    }
}
