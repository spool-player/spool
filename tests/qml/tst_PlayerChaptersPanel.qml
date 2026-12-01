import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/theme" as ThemeModule

TestCase {
    id: testCase
    name: "PlayerChaptersPanel"
    when: windowShown
    visible: true
    width: 800
    height: 600

    QtObject {
        id: playerDouble
        property var chapters: []
        property int currentChapter: 1
    }

    Item {
        id: returnTarget
    }

    QtObject {
        id: overlayDouble
        property bool hasPlayer: true
        property var player: playerDouble
        property real soughtSeconds: -1
        property int seekCount: 0
        property int dismissCount: 0

        function formatClock(seconds) {
            return Math.floor(seconds / 60) + ":" + String(seconds % 60).padStart(2, "0")
        }
        function seekTo(seconds) {
            soughtSeconds = seconds;
            ++seekCount
        }
    }

    Component {
        id: panelComponent
        Pages.PlayerChaptersPanel {
            width: testCase.width
            height: testCase.height
            overlay: overlayDouble
            onDismissed: {
                ++overlayDouble.dismissCount
                visible = false
                focus = false
                returnTarget.forceActiveFocus()
            }
        }
    }

    function init() {
        ThemeModule.Metrics.keyboardFocusActive = true
        overlayDouble.hasPlayer = true
        overlayDouble.soughtSeconds = -1
        overlayDouble.seekCount = 0
        overlayDouble.dismissCount = 0
        playerDouble.currentChapter = 1
        playerDouble.chapters = [
                    {
                        title: "Opening",
                        start: 0
                    },
                    {
                        title: "Act II",
                        start: 60
                    },
                    {
                        title: "Credits",
                        start: 110
                    }
                ]
    }

    function createPanel() {
        const panel = createTemporaryObject(panelComponent, testCase)
        verify(panel)
        const list = findChild(panel, "chapterList")
        verify(list)
        tryCompare(list, "count", playerDouble.chapters.length)
        panel.focusRow(playerDouble.currentChapter)
        tryCompare(list, "activeFocus", true)
        return panel
    }

    function test_rendersTitlesStartTimesAndActiveChapter() {
        const panel = createPanel()
        const list = findChild(panel, "chapterList")
        compare(list.currentIndex, 1)
        for (let index = 0; index < playerDouble.chapters.length; ++index) {
            const row = list.itemAtIndex(index)
            verify(row)
            compare(row.label, playerDouble.chapters[index].title)
            compare(row.detail, overlayDouble.formatClock(playerDouble.chapters[index].start))
            compare(row.checked, index === 1)
            compare(row.highlighted, index === 1)
        }
        playerDouble.currentChapter = 2
        verify(!list.itemAtIndex(1).checked)
        verify(list.itemAtIndex(2).checked)
        // Playback changes the active marker without stealing the user's cursor.
        compare(list.currentIndex, 1)
    }

    function test_remoteNavigationActivatesSelectedChapterOnce() {
        const panel = createPanel()
        verify(panel.routeKey(Qt.Key_Down, "press", false))
        verify(panel.routeKey(Qt.Key_Down, "release", false))
        compare(findChild(panel, "chapterList").currentIndex, 2)
        panel.activate()
        compare(overlayDouble.soughtSeconds, 110)
        compare(overlayDouble.seekCount, 1)
        compare(overlayDouble.dismissCount, 1)
        verify(returnTarget.activeFocus)
    }

    function test_pointerActivatesChapter() {
        const panel = createPanel()
        const list = findChild(panel, "chapterList")
        list.forceLayout()
        waitForRendering(panel)
        const row = list.itemAtIndex(0)
        verify(row)
        tryVerify(() => row.width > 0 && row.height > 0)
        mouseClick(row, row.width / 2, row.height / 2)
        tryCompare(overlayDouble, "soughtSeconds", 0)
        compare(overlayDouble.seekCount, 1)
        compare(overlayDouble.dismissCount, 1)
    }

    function test_emptyStateCannotSeek() {
        playerDouble.chapters = []
        const panel = createPanel()
        compare(findChild(panel, "chapterList").currentIndex, -1)
        verify(findChild(panel, "chaptersEmptyState").visible)
        panel.activate()
        compare(overlayDouble.seekCount, 0)
        compare(overlayDouble.dismissCount, 0)
    }

    function test_backReturnsFocus_data() {
        return [
                    {
                        tag: "Escape",
                        key: Qt.Key_Escape
                    },
                    {
                        tag: "Back",
                        key: Qt.Key_Back
                    },
                    {
                        tag: "Left",
                        key: Qt.Key_Left
                    }
                ]
    }

    function test_backReturnsFocus(data) {
        const panel = createPanel()
        verify(!returnTarget.activeFocus)
        verify(panel.routeKey(data.key, "press", false))
        verify(panel.routeKey(data.key, "release", false))
        compare(overlayDouble.dismissCount, 1)
        compare(overlayDouble.seekCount, 0)
        verify(returnTarget.activeFocus)
    }

    function test_chapterListCanBecomeEmptyWhileOpen() {
        const panel = createPanel()
        playerDouble.chapters = []
        tryCompare(findChild(panel, "chapterList"), "count", 0)
        panel.activate()
        compare(overlayDouble.seekCount, 0)
        verify(panel.back())
        verify(returnTarget.activeFocus)
    }

    function test_compactPanelKeepsRowsInsideWindow() {
        const panel = createPanel()
        panel.width = 360
        const list = findChild(panel, "chapterList")
        verify(list.width > 0)
        verify(list.x >= 0)
        verify(list.x + list.width <= panel.width)
    }
}
