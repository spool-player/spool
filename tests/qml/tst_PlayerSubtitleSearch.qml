pragma ComponentBehavior: Bound
import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/theme"

TestCase {
    id: testCase
    name: "PlayerSubtitleSearch"
    when: windowShown
    visible: true
    width: 1920
    height: 1080
    TestScreenshot {
        id: screenshot
    }
    QtObject {
        id: fixture
        property int cancellations: 0
        property string download: ""
        property var requested: []
        property var subtitleLanguageOptions: ["Any language", "English", "French", "German", "Spanish"]
        function subtitleLanguageCodes() {
            return ["", "eng", "fre", "ger", "spa"]
        }
        function preferredSubtitleLanguages() {
            return ["eng", "fre", "ger"]
        }
        function searchSubtitles(languages) {
            requested = languages
        }
        function downloadSubtitle(id, language) {
            download = id
        }
        function cancelSubtitleSearch() {
            ++cancellations
        }
        signal subtitleResults(var results, bool partial)
        signal subtitleFailed(string code)
        signal subtitleLoaded(bool saved)
    }
    Rectangle {
        id: screen
        color: "#101e29"
        Pages.PlayerSubtitleSearchPanel {
            id: panel
            anchors.fill: parent
            player: fixture
            settings: fixture
            onDismissed: visible = false
        }
    }
    function test_search_data() {
        return [
                    {
                        tag: "phone",
                        width: 390,
                        height: 844,
                        touch: true
                    },
                    {
                        tag: "desktop",
                        width: 1366,
                        height: 768,
                        touch: false
                    },
                    {
                        tag: "tv",
                        width: 1920,
                        height: 1080,
                        touch: false
                    }
                ]
    }
    function test_search(data) {
        screen.width = data.width
        screen.height = data.height
        Metrics.viewportWidth = data.width
        Metrics.viewportHeight = data.height
        Metrics.zoomPercent = 100
        Metrics.mobileLayout = data.touch
        Metrics.coarsePointer = data.touch
        Metrics.keyboardFocusActive = !data.touch
        Metrics.pointerActive = false
        Metrics.baselinePx = data.touch ? 720 : 1440
        Metrics.pixelsPerMm = data.touch ? 6.3 : 3.8
        function capture(state) {
            waitForRendering(screen, 100)
            screenshot.save(testCase, screen, "subtitles-" + data.tag + "-" + state)
        }
        function key(code) {
            verify(panel.routeKey(code, "press", false))
        }
        fixture.cancellations = 0
        fixture.download = ""
        panel.visible = true
        panel.open()
        compare(fixture.requested.length, 3)
        verify(panel.searching)
        capture("searching")
        const rows = [
                  {
                      id: "a",
                      language: "eng",
                      title: "The Silent Coast • BluRay 1080p",
                      source: "OpenSubtitles",
                      exactMatch: true,
                      hearingImpaired: true
                  },
                  {
                      id: "b",
                      language: "eng",
                      title: "The Silent Coast • WEB-DL",
                      source: "Community",
                      forced: true
                  },
                  {
                      id: "c",
                      language: "eng",
                      title: "The Silent Coast • Extended Edition",
                      source: "Community",
                      machineTranslated: true
                  }
              ]
        fixture.subtitleResults(rows, false)
        compare(panel.rows.length, 3)
        key(Qt.Key_Down)
        capture("results")
        key(Qt.Key_Up)
        key(Qt.Key_Right)
        key(Qt.Key_Return)
        compare(panel.rows.length, 0)
        verify(panel.statusText.includes("French"))
        capture("empty")
        key(Qt.Key_Left)
        key(Qt.Key_Return)
        fixture.subtitleResults(rows, true)
        verify(panel.rows[3].retry)
        capture("incomplete")
        key(Qt.Key_Down)
        key(Qt.Key_Return)
        compare(fixture.download, "a")
        compare(panel.downloading, "a")
        capture("loading")
        fixture.subtitleFailed("subtitle_quota")
        verify(panel.error.length > 0)
        capture("error")
        key(Qt.Key_Up)
        panel.choose(3)
        verify(panel.choosing)
        const picker = findChild(panel, "optionPickerPanel")
        verify(picker)
        tryCompare(picker, "opacity", 1)
        capture("languages")
        key(Qt.Key_Down)
        key(Qt.Key_Return)
        compare(fixture.requested.length, 1)
        key(Qt.Key_Escape)
        compare(fixture.cancellations, 1)
        verify(!panel.visible)
    }
}
