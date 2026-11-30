import QtQuick
import QtTest
import Spool

TestCase {
    id: testCase
    name: "LibraryFilters"
    width: 960
    height: 640
    visible: true
    when: windowShown

    QtObject {
        id: sources
        readonly property bool multipleSources: false
    }
    QtObject {
        id: nativeWindow
        property real systemMemoryBytes: 0
    }
    QtObject {
        id: settings
        property var values: ({})
        property int uiScalePercent: 100
    }

    function choose(page, indexName, entries, label) {
        const target = entries.findIndex(entry => !entry.section && entry.label === label)
        verify(target >= 0, "Expected menu entry: " + label)
        while (page[indexName] !== target) {
            const before = page[indexName]
            const direction = before < target ? Qt.Key_Down : Qt.Key_Up
            verify(page.routeKey(direction, "press", false))
            page.routeKey(direction, "release", false)
            verify(page[indexName] !== before, "D-Pad moves through the menu")
        }
        page.activate()
    }

    function test_composeSortAndRemoveUsingFocus() {
        failOnWarning(/.*/)
        const browse = ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, 32, 0)
        browse.clearFilters()
        browse.setSort("SortName", "Ascending")
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               width: testCase.width,
                                               height: testCase.height
                                           })
        verify(page)
        const filter = findChild(page, "libraryFilterButton")
        const sort = findChild(page, "librarySortButton")
        const chips = findChild(page, "libraryFilterChips")
        const grid = findChild(page, "libraryResultsGrid")
        verify(filter && sort && chips && grid)
        verify(!chips.visible)
        browse.setQueryListValue("genres", "Drama", true)
        browse.setQueryListValue("genres", "Comedy", true)
        verify(chips.visible)
        compare(chips.entries.length, 2)

        filter.forceActiveFocus()
        page.activate()
        tryVerify(() => page.filterList && page.filterList.activeFocus)
        choose(page, "filterIndex", page.filterEntries, "Watched state")
        choose(page, "filterIndex", page.filterEntries, "In Progress")
        compare(browse.query.watched, "inProgress")
        choose(page, "filterIndex", page.filterEntries, "Watched")
        compare(browse.query.watched, "watched")
        choose(page, "filterIndex", page.filterEntries, "Decade")
        choose(page, "filterIndex", page.filterEntries, "1990s")
        compare(browse.query.yearFrom, 1990)
        compare(browse.query.yearTo, 1999)
        choose(page, "filterIndex", page.filterEntries, "Minimum rating")
        choose(page, "filterIndex", page.filterEntries, "7.5+ / 10")
        compare(browse.query.minRating, 7.5)
        compare(chips.entries.length, 5)
        compare(browse.filterActiveCount, 5)
        verify(page.back())
        verify(filter.activeFocus)

        // D-Pad can reach the chip row from the filter button. Desktop Enter
        // removes the focused chip without dropping focus or touching sort.
        verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(chips.activeFocus)
        compare(chips.currentIndex, 0)
        verify(page.routeKey(Qt.Key_Right, "press", false))
        compare(chips.currentIndex, 1)
        keyClick(Qt.Key_Return)
        tryCompare(browse, "filterActiveCount", 4)
        verify(chips.activeFocus)
        verify(page.routeKey(Qt.Key_Up, "press", false))
        verify(filter.activeFocus)

        verify(page.routeKey(Qt.Key_Left, "press", false))
        verify(sort.activeFocus)
        page.activate()
        tryVerify(() => page.sortList && page.sortList.activeFocus)
        choose(page, "sortIndex", page.sortEntries, "Community rating")
        choose(page, "sortIndex", page.sortEntries, "Ascending")
        compare(browse.query.sortBy, "CommunityRating")
        compare(browse.query.sortOrder, "Descending")
        verify(page.back())
        verify(sort.activeFocus)

        // The final chip returns focus to the filter button. Clearing all
        // filters, including a half-open year bound, preserves the sort.
        page.width = 420
        filter.forceActiveFocus()
        page.activate()
        tryVerify(() => page.filterList && page.filterList.activeFocus)
        choose(page, "filterIndex", page.filterEntries, "Clear all filters")
        compare(browse.filterActiveCount, 0)
        verify(page.back())
        verify(grid.activeFocus)
        browse.setYearRange(2000, 0)
        compare(chips.entries.length, 1)
        compare(chips.entries[0].label, "From 2000")
        chips.forceActiveFocus()
        page.activate()
        compare(browse.filterActiveCount, 0)
        verify(!chips.visible)
        verify(filter.activeFocus)
        compare(browse.query.sortBy, "CommunityRating")
        compare(browse.query.sortOrder, "Descending")
    }
}
