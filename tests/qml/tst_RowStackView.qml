import QtQuick
import QtTest
import Spool

TestCase {
    id: testCase
    name: "RowStackView"
    width: 640
    height: 900
    visible: true
    when: windowShown

    Component {
        id: stackComponent
        RowStackView {
            width: 640
            height: 900
            loading: true
            sections: [
                {
                    "key": "populated",
                    "model": [
                        {
                            "title": "First"
                        },
                        {
                            "title": "Second"
                        }
                    ],
                    "reserveWhileLoading": true
                },
                {
                    "key": "pending",
                    "model": [],
                    "reserveWhileLoading": true
                }
            ]
        }
    }

    Component {
        id: otherComponent
        Item {}
    }

    SignalSpy {
        id: sectionsSpy
        signalName: "sectionsChanged"
    }

    SignalSpy {
        id: activatedSpy
        signalName: "activated"
    }

    function init() {
        failOnWarning(/.*/)
    }

    function latestSection(libraryId, itemId, position) {
        return {
            "key": "latestLibrary:" + libraryId,
            "model": [
                {
                    "id": itemId,
                    "title": itemId
                },
                {
                    "id": itemId + "-second",
                    "title": itemId + "-second"
                }
            ],
            "contextSource": "latestLibrary:" + position
        }
    }

    function test_defersAnEmptyRowUntilNeeded() {
        const stack = createTemporaryObject(stackComponent, testCase, {
                                                "loading": false
                                            })
        verify(stack)
        tryVerify(() => stack.rowAt(0) !== null)
        compare(stack.rowAt(1), null)

        stack.loading = true
        tryVerify(() => stack.rowAt(1) !== null)
        verify(stack.rowAt(1).rowVisible)
    }

    function test_loadingPreservesRowsAndHorizontalSelection() {
        const stack = createTemporaryObject(stackComponent, testCase)
        verify(stack)
        tryVerify(function () {
            return stack.rowAt(0) !== null && stack.rowAt(1) !== null
        })
        const populated = stack.rowAt(0)
        const pending = stack.rowAt(1)
        populated.currentIndex = 1
        compare(pending.rowVisible, true)
        sectionsSpy.target = stack
        sectionsSpy.clear()

        stack.loading = false
        tryCompare(pending, "rowVisible", false)
        compare(stack.rowAt(0), populated)
        compare(populated.currentIndex, 1)
        compare(sectionsSpy.count, 0)

        stack.loading = true
        tryCompare(pending, "rowVisible", true)
        compare(stack.rowAt(1), pending)
        compare(stack.rowAt(0), populated)
        compare(populated.currentIndex, 1)
        compare(sectionsSpy.count, 0)
        sectionsSpy.target = null
    }

    function test_focusGoneAgainIsNotTakenBack() {
        Metrics.keyboardFocusActive = true
        const stack = createTemporaryObject(stackComponent, testCase)
        const other = createTemporaryObject(otherComponent, testCase)
        tryVerify(() => stack.rowAt(0) !== null)
        stack.forceActiveFocus()
        tryVerify(() => stack.rowAt(0).activeFocus)
        other.forceActiveFocus()
        stack.forceActiveFocus()
        other.forceActiveFocus()
        wait(50)
        verify(other.activeFocus)
    }

    function test_explicitReservationDoesNotDependOnLoading() {
        const stack = createTemporaryObject(stackComponent, testCase, {
                                                "loading": false,
                                                "sections": [
                                                    {
                                                        "model": [],
                                                        "reserveWhenEmpty": true
                                                    }
                                                ]
                                            })
        verify(stack)
        tryVerify(function () {
            return stack.rowAt(0) !== null
        })
        compare(stack.rowAt(0).rowVisible, true)
    }

    function test_latestRowInsertedAheadKeepsSelectedRowActivatable() {
        const stack = createTemporaryObject(stackComponent, testCase, {
                                                "height": 700,
                                                "sections": [latestSection("aaaa:movies", "movies0", 0), latestSection(
                                                        "bbbb:series", "series0", 1)]
                                            })
        verify(stack)
        tryVerify(() => stack.rowAt(1) !== null)
        verify(stack.focusSection(1))
        stack.currentRow().currentIndex = 1
        verify(waitForPolish(stack.Window.window))
        activatedSpy.target = stack
        activatedSpy.clear()
        compare(stack.currentItem().id, "series0-second")
        const screenY = stack.currentRow().mapToItem(stack, 0, 0).y

        stack.sections = [latestSection("cccc:movies", "new0", 0), latestSection("aaaa:movies", "movies0", 1), latestSection("bbbb:series",
                                                                                                                             "series0",
                                                                                                                             2)]
        verify(waitForPolish(stack.Window.window))
        tryVerify(function () {
            return stack.count === 3 && stack.currentRow() !== null
        })

        verify(stack.activeFocus, "the stack keeps keyboard focus through the rebuild")
        compare(stack.currentSection, 2, "the anchor must follow the key, not the index the row used to have")
        compare(stack.currentItem().id, "series0-second", "late shelves must not change the selected card")
        verify(Math.abs(stack.currentRow().mapToItem(stack, 0, 0).y - screenY) < 1,
               "late shelves must not move the focused card on screen")

        stack.activate()
        tryCompare(activatedSpy, "count", 1)
        compare(activatedSpy.signalArguments[0][0].key, "latestLibrary:bbbb:series")
        compare(activatedSpy.signalArguments[0][1], 1)
        compare(activatedSpy.signalArguments[0][2].id, "series0-second")
        activatedSpy.target = null
    }
}
