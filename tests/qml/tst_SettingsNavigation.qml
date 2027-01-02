import QtQuick
import QtTest
import "../../qml/theme"
import "../../qml/pages" as Pages
import "../../qml/pages/SettingsNavigation.js" as SettingsNavigation

TestCase {
    id: testCase
    name: "SettingsNavigation"
    width: 1000
    height: 720
    visible: true
    when: windowShown

    Item {
        id: elsewhere
    }

    Component {
        id: settingsComponent
        Pages.SettingsPage {
            height: testCase.height
        }
    }

    function test_narrowSearchHint() {
        const page = createTemporaryObject(settingsComponent, testCase, {
                                               width: Metrics.scaled(320)
                                           })
        const search = findChild(page, "settingsSearch")
        verify(search)
        compare(search.placeholderText, "Search settings")
    }

    function test_twoPaneGroupNavigation() {
        const page = createTemporaryObject(settingsComponent, testCase, {
                                               width: Metrics.scaled(1000)
                                           })
        verify(page)
        page.forceActiveFocus()
        const groups = findChild(page, "settingsGroups")
        const rows = findChild(page, "settingsRows")
        verify(groups && rows)
        tryVerify(() => groups.visible && groups.activeFocus && rows.count > 0)
        compare(page.pageTitle, SettingsNavigation.categoryTitle("appearance"))
        compare(page.selectedRowKey, "appearance/uiScalePercent")
        verify(page.routeKey(Qt.Key_Down, "press", false))
        tryCompare(page, "pageTitle", SettingsNavigation.categoryTitle("playback"))
        compare(groups.currentIndex, 1)
        verify(groups.activeFocus)
        verify(page.routeKey(Qt.Key_Right, "press", false))
        tryVerify(() => rows.activeFocus && rows.currentIndex === 0)
        verify(page.back())
        tryVerify(() => groups.activeFocus && groups.currentIndex === 1)
        page.activate()
        tryVerify(() => rows.activeFocus)
        // Selectors own Left. Move to a toggle before crossing the pane boundary.
        const toggle = SettingsNavigation.indexForRowKey(rows.model, "playback/rememberSeriesAudioTrack")
        verify(toggle >= 0)
        page.selectRow(toggle, true)
        tryVerify(() => page.rowControlAt(toggle) !== null)
        verify(page.routeKey(Qt.Key_Left, "press", false))
        tryVerify(() => groups.activeFocus && groups.currentIndex === 1)
        verify(!page.back())

        page.width = Metrics.scaled(400)
        tryVerify(() => !groups.visible && rows.activeFocus)
        compare(page.categoryId, "playback")
        compare(page.pageMode, "category")
        page.width = Metrics.scaled(1000)
        tryVerify(() => groups.visible && groups.currentIndex === 1)
        compare(page.pageTitle, SettingsNavigation.categoryTitle("playback"))
    }

    // A phone keeps the one list: a group opens as a page and Back returns.
    function test_compactSettingsIndex() {
        const page = createTemporaryObject(settingsComponent, testCase, {
                                               width: Metrics.scaled(400)
                                           })
        verify(page)
        page.forceActiveFocus()
        tryCompare(page, "pageMode", "index")
        verify(!findChild(page, "settingsGroups").visible)
        page.openCategory("playback", "")
        tryCompare(page, "pageMode", "category")
        compare(page.pageTitle, SettingsNavigation.categoryTitle("playback"))
        verify(page.back())
        compare(page.pageMode, "index")
    }

    function test_twoPaneRouteAndSearch() {
        const page = createTemporaryObject(settingsComponent, testCase, {
                                               width: Metrics.scaled(1000)
                                           })
        verify(page)
        page.forceActiveFocus()
        Router.push("settings", {
                        categoryId: "playback"
                    })
        page.configureServer("")
        compare(page.categoryId, "playback")
        // The page is open already, so nobody configures it again.
        Router.push("settings", {
                        rowKey: "theme/reducedMotion"
                    })
        tryCompare(page, "selectedRowKey", "theme/reducedMotion")
        compare(page.categoryId, "appearance")
        page.setSearchQuery("playback/watchedThresholdPercent")
        tryCompare(page, "selectedRowKey", "playback/watchedThresholdPercent")
        verify(findChild(page, "settingsGroups").visible)
        page.openSearchResult(page.currentRow())
        compare(page.categoryId, "playback")
        verify(page.back())
        compare(page.pageMode, "search")
        verify(page.back())
        compare(page.selectedRowKey, "theme/reducedMotion")
    }

    function twoPanePage() {
        const page = createTemporaryObject(settingsComponent, testCase, {
                                               width: Metrics.scaled(1000)
                                           })
        verify(page)
        page.forceActiveFocus()
        tryVerify(() => findChild(page, "settingsGroups").activeFocus)
        return page
    }

    function enterRow(page, rowKey) {
        const rows = findChild(page, "settingsRows")
        const index = SettingsNavigation.indexForRowKey(rows.model, rowKey)
        verify(index > 0)
        page.selectRow(index, true)
        tryVerify(() => rows.activeFocus && page.rowControlAt(index) !== null)
    }

    function test_rightReturnsToTheRowLeftBehind() {
        const page = twoPanePage()
        const groups = findChild(page, "settingsGroups")
        enterRow(page, "theme/reducedMotion")
        verify(page.routeKey(Qt.Key_Left, "press", false))
        verify(groups.activeFocus)
        verify(page.routeKey(Qt.Key_Right, "press", false))
        compare(page.selectedRowKey, "theme/reducedMotion")
        // Another group in between makes no difference.
        verify(page.back())
        verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(page.routeKey(Qt.Key_Up, "press", false))
        verify(page.routeKey(Qt.Key_Right, "press", false))
        compare(page.selectedRowKey, "theme/reducedMotion")
    }

    // The first setting is the zoom: holding Right must not run on into it.
    function test_heldRightOnlyEntersTheRows() {
        const page = twoPanePage()
        const zoom = Settings.uiScalePercent
        try {
            verify(page.routeKey(Qt.Key_Right, "press", false))
            tryVerify(() => findChild(page, "settingsRows").activeFocus)
            compare(page.selectedRowKey, "appearance/uiScalePercent")
            verify(page.routeKey(Qt.Key_Right, "press", true))
            compare(Settings.uiScalePercent, zoom)
            page.routeKey(Qt.Key_Right, "release", false)
            verify(page.routeKey(Qt.Key_Right, "press", false))
            compare(Settings.uiScalePercent, zoom + 5)
        } finally {
            Settings.setUiScalePercent(zoom)
        }
    }

    // Back from a page opened out of a row, or from a dialog.
    function test_focusReturnsToThePaneItLeft() {
        const page = twoPanePage()
        const groups = findChild(page, "settingsGroups")
        const rows = findChild(page, "settingsRows")
        enterRow(page, "theme/reducedMotion")
        elsewhere.forceActiveFocus()
        verify(!page.activeFocus)
        page.forceActiveFocus()
        tryVerify(() => rows.activeFocus)
        compare(page.selectedRowKey, "theme/reducedMotion")
        verify(page.back())
        elsewhere.forceActiveFocus()
        page.forceActiveFocus()
        tryVerify(() => groups.activeFocus)
    }

    // A finger sees no selection, so a Back that only moves it looks dead.
    function test_backUnderAFingerLeavesAtOnce() {
        const page = twoPanePage()
        enterRow(page, "theme/reducedMotion")
        Metrics.keyboardFocusActive = false
        try {
            verify(!page.back())
        } finally {
            Metrics.keyboardFocusActive = true
        }
    }

    function test_targetRowTakesTheFocus() {
        const page = twoPanePage()
        Router.push("settings", {
                        rowKey: "theme/reducedMotion"
                    })
        page.configureServer("")
        tryVerify(() => findChild(page, "settingsRows").activeFocus)
        compare(page.selectedRowKey, "theme/reducedMotion")
        Router.reset("settingsSync")
    }

    // A target is for arriving, not for coming Back from a page opened there.
    function test_targetIsUsedOnce() {
        const page = twoPanePage()
        Router.push("settings", {
                        rowKey: "theme/reducedMotion"
                    })
        page.configureServer("")
        compare(page.selectedRowKey, "theme/reducedMotion")
        enterRow(page, "theme/accent")
        Router.push("settingsSync")
        verify(Router.pop())
        page.configureServer("")
        compare(page.selectedRowKey, "theme/accent")
        Router.reset("settingsSync")
    }

    // Unfolding a phone keeps what was open, folding it again too.
    function test_unfoldingKeepsThePlace() {
        const page = createTemporaryObject(settingsComponent, testCase, {
                                               width: Metrics.scaled(400)
                                           })
        verify(page)
        page.forceActiveFocus()
        const groups = findChild(page, "settingsGroups")
        const rows = findChild(page, "settingsRows")
        tryCompare(page, "pageMode", "index")

        // On the index: the group it stood on.
        page.selectRow(SettingsNavigation.indexForRowKey(rows.model, "action/category/streaming"), true)
        page.width = Metrics.scaled(1000)
        tryVerify(() => groups.visible && groups.activeFocus)
        compare(page.categoryId, "streaming")
        compare(groups.currentIndex, 3)
        page.width = Metrics.scaled(400)
        tryVerify(() => rows.activeFocus)
        verify(page.back())
        compare(page.pageMode, "index")
        compare(page.selectedRowKey, "action/category/streaming")

        // In a search begun on the index: Back has a place to go.
        page.setSearchQuery("playback/watchedThresholdPercent")
        page.width = Metrics.scaled(1000)
        tryVerify(() => groups.visible)
        compare(page.pageMode, "search")
        verify(page.back())
        compare(page.pageMode, "category")
        verify(rows.count > 0)
        compare(page.categoryId, "streaming")

        // And one begun beside the groups, folded away.
        page.setSearchQuery("playback/watchedThresholdPercent")
        page.width = Metrics.scaled(400)
        verify(page.back())
        compare(page.pageMode, "category")
        compare(page.categoryId, "streaming")
        verify(page.back())
        compare(page.pageMode, "index")
    }

    // The row that unfolds a group stands at the lower edge of the screen. The
    // rows it unfolds come into view, and it stays there with the selection.
    function test_unfoldedGroupComesIntoView_data() {
        return [
                    {
                        "tag": "phone, finger",
                        "width": 400,
                        "pointer": true
                    },
                    {
                        "tag": "phone, remote",
                        "width": 400,
                        "pointer": false
                    },
                    {
                        "tag": "two panes, mouse",
                        "width": 1000,
                        "pointer": true
                    },
                    {
                        "tag": "two panes, remote",
                        "width": 1000,
                        "pointer": false
                    }
                ]
    }

    function test_unfoldedGroupComesIntoView(data) {
        const page = createTemporaryObject(settingsComponent, testCase, {
                                               width: Metrics.scaled(data.width),
                                               height: 420
                                           })
        verify(page)
        page.forceActiveFocus()
        page.openCategory("playback", "")
        const rows = findChild(page, "settingsRows")
        const opener = "action/toggleAdvanced/playback"
        let index = -1
        tryVerify(() => (index = SettingsNavigation.indexForRowKey(rows.model, opener)) >= 0)
        page.selectRow(index, true)
        rows.positionViewAtIndex(index, ListView.End)
        tryVerify(() => rows.itemAtIndex(index) !== null)
        const row = rows.itemAtIndex(index)
        verify(Math.abs(row.y + row.height - rows.contentY - rows.height) <= 1, "the row is not at the lower edge")
        const folded = rows.count
        if (data.pointer)
            mouseClick(row, row.width / 2, row.height - Metrics.scaled(16))
        else
            page.activate()
        tryVerify(() => rows.count > folded)
        tryVerify(() => {
            const first = rows.itemAtIndex(index + 1)
            return first !== null && first.y + first.height <= rows.contentY + rows.height + 1
        }, 2000, "the first row unfolded lies under the lower edge")
        tryVerify(() => !rows.moving && rows.itemAtIndex(index) !== null)
        const still = rows.itemAtIndex(index)
        verify(still.y >= rows.contentY - 1 && still.y + still.height <= rows.contentY + rows.height + 1,
               "the row that unfolded them is at " + (still.y - rows.contentY) + " of " + rows.height)
        compare(rows.currentIndex, index)
        compare(page.selectedRowKey, opener)
        Router.reset("settingsSync")
    }

    function test_folderPickerReopensWithItsNewBackend() {
        if (Qt.platform.os !== "linux")
            skip("Run the Qt Quick picker check on the Linux test host")
        const component = Qt.createComponent("../../qml/pages/DesktopFolderDialog.qml")
        compare(component.status, Component.Ready, component.errorString())
        const picker = createTemporaryObject(component, testCase, {
                                                 useSystemDialog: true
                                             })
        verify(picker)
        picker.open()
        const loader = picker.children[0]
        const firstDialog = loader.item
        verify(firstDialog.visible)
        compare(firstDialog.options, 0)
        firstDialog.reject()
        picker.open()
        compare(loader.item, firstDialog)
        firstDialog.reject()

        picker.useSystemDialog = false
        picker.open()
        verify(loader.item.visible)
        verify(loader.item !== firstDialog)
        verify(loader.item.options !== 0)
        loader.item.reject()
    }

    function valueLookup(values) {
        return function (key) {
            return values[key]
        }
    }

    function test_streamingMemory() {
        compare(SettingsNavigation.cacheDescription(64, 32),
                "Keeps about 34 sec behind (32 MB) and loads about 1 min ahead (64 MB) for a typical film.")
        compare(SettingsNavigation.cacheDescription(512, 128),
                "Keeps about 2 min behind (128 MB) and loads about 9 min ahead (512 MB) for a typical film.")
    }

    function test_progressiveDisclosureLevels() {
        compare(SettingsNavigation.detailLevel({}), 0)
        compare(SettingsNavigation.detailLevel({
                                                   "level": 1
                                               }), 1)
        compare(SettingsNavigation.detailLevel({
                                                   "level": 2
                                               }), 2)
    }

    function test_availabilityLabels() {
        compare(SettingsNavigation.platformLabel("colourKeys"), "webOS and Android TV")
        compare(SettingsNavigation.platformLabel("webos"), "webOS")
        compare(SettingsNavigation.platformLabel("android"), "Android")
        compare(SettingsNavigation.platformLabel("desktop"), "Computers, phones and tablets")
        compare(SettingsNavigation.platformLabel("Apple"), "Apple devices")
        compare(SettingsNavigation.platformLabel("macOS"), "macOS")
        const output = {
            type: "select",
            choiceLabels: ["Automatic", "ALSA"],
            choiceValues: ["auto", "alsa"]
        }
        compare(SettingsNavigation.dependencyLabel(output, "alsa"), "ALSA")
        compare(SettingsNavigation.dependencyLabel(output, "missing"), "")
        compare(SettingsNavigation.dependencyLabel({
                                                       type: "toggle"
                                                   }, "false"), "Off")
    }

    function test_platformAndDependencyFiltering() {
        const values = {
            "playback/mpvConfigMode": "custom"
        }
        const lookup = valueLookup(values)
        // Stands in for the Platform singleton. webOS and Android TV are both
        // televisions, so isTV alone cannot tell a webOS-only row from an
        // Android one -- which is why each platform is asked about directly.
        const desktop = {
            "isTV": false,
            "isWebOS": false,
            "isAndroid": false
        }
        const webos = {
            "isTV": true,
            "isWebOS": true,
            "isAndroid": false
        }
        const androidTv = {
            "isTV": true,
            "isWebOS": false,
            "isAndroid": true
        }
        const androidPhone = {
            "isTV": false,
            "isWebOS": false,
            "isAndroid": true
        }

        const buttons = {
            "platform": "colourKeys"
        }
        verify(SettingsNavigation.platformSupported(buttons, webos))
        verify(SettingsNavigation.platformSupported(buttons, androidTv))
        verify(!SettingsNavigation.platformSupported(buttons, androidPhone))
        verify(!SettingsNavigation.platformSupported(buttons, desktop))
        verify(!SettingsNavigation.platformSupported(buttons, {
                                                         "isTV": true,
                                                         "isTVOS": true
                                                     }))

        verify(SettingsNavigation.rowAvailable({
                                                   "platform": "desktop"
                                               }, desktop, false, lookup))
        verify(!SettingsNavigation.rowAvailable({
                                                    "platform": "desktop"
                                                }, webos, false, lookup))
        verify(SettingsNavigation.rowAvailable({
                                                   "platform": "webos"
                                               }, webos, false, lookup))
        verify(!SettingsNavigation.rowAvailable({
                                                    "platform": "webos"
                                                }, desktop, false, lookup))
        // A webOS row must not leak onto Android TV just because it is a
        // television.
        verify(!SettingsNavigation.rowAvailable({
                                                    "platform": "webos"
                                                }, androidTv, false, lookup))
        verify(SettingsNavigation.rowAvailable({
                                                   "platform": "android"
                                               }, androidPhone, false, lookup))
        verify(SettingsNavigation.rowAvailable({
                                                   "platform": "android"
                                               }, androidTv, false, lookup))
        verify(!SettingsNavigation.rowAvailable({
                                                    "platform": "android"
                                                }, desktop, false, lookup))
        compare(SettingsNavigation.rowAvailable({
                                                    "platform": "macOS"
                                                }, desktop, false, lookup), Qt.platform.os === "osx")
        compare(SettingsNavigation.rowAvailable({
                                                    "platform": "Apple"
                                                }, desktop, false, lookup), ["osx", "ios", "tvos"].includes(
                    Qt.platform.os))

        verify(SettingsNavigation.rowAvailable({
                                                   "dependsOnKey": "playback/mpvConfigMode",
                                                   "dependsOnValue": "custom"
                                               }, desktop, false, lookup))
        verify(!SettingsNavigation.rowAvailable({
                                                    "dependsOnKey": "playback/mpvConfigMode",
                                                    "dependsOnValue": "standard"
                                                }, desktop, false, lookup))
        verify(!SettingsNavigation.rowAvailable(null, desktop, false, lookup))
        verify(!SettingsNavigation.rowAvailable({
                                                    "requiresHdrPlayback": true
                                                }, desktop, false, lookup))
        verify(SettingsNavigation.rowAvailable({
                                                   "requiresHdrPlayback": true
                                               }, desktop, true, lookup))
    }

    function test_focusClampsAfterFiltering() {
        compare(SettingsNavigation.clampIndex(-1, 5), 0)
        compare(SettingsNavigation.clampIndex(3, 5), 3)
        compare(SettingsNavigation.clampIndex(9, 5), 4)
        compare(SettingsNavigation.clampIndex(4, 2), 1)
        compare(SettingsNavigation.clampIndex(0, 0), -1)
    }

    function test_stableKeyLookupSupportsArraysAndListModels() {
        const rows = [
                  {
                      "rowKey": "a"
                  },
                  {
                      "rowKey": "b"
                  }
              ]
        compare(SettingsNavigation.indexForRowKey(rows, "b"), 1)
        compare(SettingsNavigation.indexForRowKey(rows, "missing"), -1)

        const model = Qt.createQmlObject("import QtQuick; ListModel {}", this)
        model.append(rows[0])
        model.append(rows[1])
        compare(SettingsNavigation.indexForRowKey(model, "a"), 0)
        model.destroy()
    }

    function test_nearestSourceOrderPrefersPrecedingRowOnTie() {
        const rows = [
                  {
                      "rowKey": "before",
                      "sourceIndex": 8
                  },
                  {
                      "rowKey": "after",
                      "sourceIndex": 12
                  }
              ]
        compare(SettingsNavigation.nearestRowKey(rows, 10), "before")
        compare(SettingsNavigation.nearestRowKey(rows, 11), "after")
        compare(SettingsNavigation.nearestRowKey([], 10), "")
    }

    function test_reconcileRowsPreservesPrefixAndSuffix() {
        const model = Qt.createQmlObject("import QtQuick; ListModel {}", this)
        model.append({
                         "rowKey": "prefix",
                         "showHeader": true,
                         "sourceIndex": 0
                     })
        model.append({
                         "rowKey": "remove",
                         "showHeader": false,
                         "sourceIndex": 2
                     })
        model.append({
                         "rowKey": "suffix",
                         "showHeader": false,
                         "sourceIndex": 6
                     })
        SettingsNavigation.reconcileRows(model, [
                                             {
                                                 "rowKey": "prefix",
                                                 "showHeader": true,
                                                 "sourceIndex": 0
                                             },
                                             {
                                                 "rowKey": "insert-one",
                                                 "showHeader": false,
                                                 "sourceIndex": 2
                                             },
                                             {
                                                 "rowKey": "insert-two",
                                                 "showHeader": false,
                                                 "sourceIndex": 4
                                             },
                                             {
                                                 "rowKey": "suffix",
                                                 "showHeader": true,
                                                 "sourceIndex": 6
                                             }
                                         ])
        compare(model.count, 4)
        compare(model.get(0).rowKey, "prefix")
        compare(model.get(1).rowKey, "insert-one")
        compare(model.get(2).rowKey, "insert-two")
        compare(model.get(3).rowKey, "suffix")
        compare(model.get(3).showHeader, true)
        model.destroy()
    }

    function test_valueRouting_data() {
        return [
                    {
                        tag: "right-adjusts",
                        mode: "row",
                        action: "right",
                        edit: true,
                        next: "row",
                        effect: "value"
                    },
                    {
                        tag: "left-adjusts",
                        mode: "row",
                        action: "left",
                        edit: true,
                        next: "row",
                        effect: "value"
                    },
                    {
                        tag: "begin-edit",
                        mode: "row",
                        action: "activate",
                        edit: true,
                        next: "value-editing",
                        effect: "begin-edit"
                    },
                    {
                        tag: "editing-right",
                        mode: "value-editing",
                        action: "right",
                        edit: true,
                        next: "value-editing",
                        effect: "value"
                    },
                    {
                        tag: "finish-edit",
                        mode: "value-editing",
                        action: "back",
                        edit: true,
                        next: "row",
                        effect: "end-edit"
                    },
                    {
                        tag: "move-row",
                        mode: "value-editing",
                        action: "down",
                        edit: true,
                        next: "row",
                        effect: "move-down"
                    },
                    {
                        tag: "activate-toggle",
                        mode: "row",
                        action: "activate",
                        edit: false,
                        next: "row",
                        effect: "activate"
                    }
                ]
    }

    function test_valueRouting(data) {
        const result = SettingsNavigation.valueRoute(data.mode, data.action, data.edit)
        compare(result.mode, data.next)
        compare(result.effect, data.effect)
    }
}
