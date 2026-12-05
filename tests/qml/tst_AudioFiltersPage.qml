import QtQuick
import QtTest
import "../../qml/pages" as Pages

TestCase {
    id: testCase
    name: "AudioFiltersPage"
    when: windowShown
    width: 900
    height: 650

    QtObject {
        id: stored
        property var audioFilters: [
            {
                id: "first",
                name: "Night mode",
                enabled: false,
                starred: true
            },
            {
                id: "second",
                name: "Speaker EQ",
                enabled: false,
                starred: false
            }
        ]
        function moveAudioFilter(id, direction) {
            if (id === "second" && direction === -1)
                audioFilters = [audioFilters[1], audioFilters[0]]
            return ""
        }
        function saveAudioFilter(id, definition) {
            return definition.chain === "volume=1" ? "" : "Unsupported audio filter"
        }
    }
    QtObject {
        id: sync
        property bool editing: false
        function beginEdit(key) {
            editing = true
        }
        function endEdit(key, changed) {
            editing = false
        }
    }

    Pages.AudioFiltersPage {
        id: page
        anchors.fill: parent
        settingsController: stored
        syncController: sync
    }

    function test_remoteReorderAndValidation() {
        const menu = findChild(page, "audioFilterMenu")
        verify(menu)
        page.focusEntry()
        compare(menu.currentIndex, 0)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        page.activate()
        compare(page.selectedId, "second")
        verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(page.routeKey(Qt.Key_Down, "press", false))
        page.activate()
        compare(stored.audioFilters[0].id, "second")
        compare(page.selectedId, "second")
        verify(page.back())

        menu.currentIndex = 2
        page.activate()
        verify(sync.editing)
        const field = findChild(page, "audioFilterField_chain")
        field.text = "amovie=forbidden"
        page.save()
        compare(page.issue, "Unsupported audio filter")
        compare(field.text, "amovie=forbidden")
        verify(sync.editing)
        field.text = "volume=1"
        page.save()
        compare(page.draft, null)
        verify(!sync.editing)
    }
}
