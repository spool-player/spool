import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/theme"
import "ScreenshotUtils.js" as Screenshots
import "SurfaceTestUtils.js" as Utils

TestCase {
    id: testCase
    name: "ProviderUpdateSection"
    visible: true
    when: windowShown
    width: 1920
    height: 1080

    readonly property double hour: 3600000
    readonly property double today: {
        const noon = new Date()
        noon.setHours(12, 0, 0, 0)
        return noon.getTime()
    }

    QtObject {
        id: fakeStore
        property bool storeAvailable: true
        property bool checking: false
        property var updateInfo: ({})
        property var installedProviders: [
            {
                "id": "example.addon",
                "provenance": "official"
            }
        ]
        property var calls: []
        function acknowledgeChanges(id, version) {
            calls.push("seen:" + id + ":" + version)
            const current = updateInfo[id]
            if (current && current.installedVersion === version)
                testCase.setInfo(Object.assign({}, current, {
                                                   changes: []
                                               }))
        }
        function checkNow() {
            calls = calls.concat(["check"])
        }
        function update(id) {
            calls = calls.concat(["update:" + id])
        }
    }

    QtObject {
        id: fakeProviders
        property var modules: [
            {
                "id": "example.addon",
                "name": "Example Add-on",
                "version": "0.2.1",
                "publisher": "Example"
            }
        ]
    }

    QtObject {
        id: fakeSettings
        property var values: ({
                                  "providers/updates": "auto"
                              })
        function value(key) {
            return values[key]
        }
        function setValue(key, value) {
            const next = Object.assign({}, values)
            next[key] = value
            values = next
        }
    }

    // Stands in for the source page: a column with the section, moving focus
    // between its controls() the way the page does and forwarding input to
    // it while a dialog is open.
    Component {
        id: pageComponent
        Rectangle {
            id: page
            property alias section: section
            property int focusIndex: 0
            width: testCase.width
            height: testCase.height
            color: Theme.bg

            function key(code) {
                if (section.modalVisible) {
                    section.routeKey(code, "press", false)
                    section.routeKey(code, "release", false)
                    return
                }
                const controls = section.controls()
                if (code === Qt.Key_Down || code === Qt.Key_Up)
                    focusIndex = Math.max(0, Math.min(controls.length - 1, focusIndex + (code === Qt.Key_Down ? 1 :
                                                                                                                -1)))
                controls[focusIndex].forceActiveFocus()
            }
            function activate() {
                if (section.modalVisible)
                    section.activate()
                else
                    section.controls()[focusIndex].clicked()
            }

            Pages.ProviderUpdateSection {
                id: section
                x: Metrics.pageMarginPx
                y: Metrics.scaled(24)
                width: Math.min(parent.width - Metrics.pageMarginPx * 2, Metrics.scaled(900))
                moduleId: "example.addon"
                overlayParent: page
                store: fakeStore
                providers: fakeProviders
                settings: fakeSettings
            }
        }
    }

    function init() {
        failOnWarning(/.*/)
        Screenshots.resetMetrics(Metrics, testCase)
        fakeStore.storeAvailable = true
        fakeStore.checking = false
        fakeStore.updateInfo = ({})
        fakeProviders.modules = [fakeProviders.modules[0]]
        fakeStore.installedProviders = [
                    {
                        "id": "example.addon",
                        "provenance": "official"
                    }
                ]
        fakeStore.calls = []
        fakeSettings.values = ({
                                   "providers/updates": "auto"
                               })
    }

    function cleanup() {
        Screenshots.resetMetrics(Metrics, testCase)
        testCase.scale = 1
        testCase.width = 1920
        testCase.height = 1080
    }

    function info(fields) {
        return Object.assign({
                                 "state": "current",
                                 "installedVersion": "0.2.1",
                                 "version": "",
                                 "notes": "",
                                 "changes": [],
                                 "installedAt": 0,
                                 "previousVersion": "",
                                 "checkedAt": 0,
                                 "checkError": ""
                             }, fields)
    }

    function setInfo(fields) {
        fakeStore.updateInfo = ({
                                    "example.addon": info(fields)
                                })
    }

    function test_installedChangesShownOnce() {
        setInfo({
                    changes: ["Can now show live TV"]
                })
        const page = createPage()
        verify(waitForPolish(page.Window.window))
        verify(findChild(page, "updateChange"))
        tryCompare(page.section, "seenVersion", "0.2.1")
        page.visible = false
        compare(fakeStore.calls, ["seen:example.addon:0.2.1"])
        page.visible = true
        verify(!findChild(page, "updateChange"))
        setInfo({
                    state: "review",
                    changes: ["Can now use the network"]
                })
        page.visible = false
        compare(fakeStore.calls.length, 1, "pending review is never acknowledged")
    }

    function createPage() {
        const page = createTemporaryObject(pageComponent, testCase)
        verify(page)
        page.section.now = today
        return page
    }

    function text(page, name) {
        const item = findChild(page, name)
        verify(item, name)
        return item.visible ? item.text : ""
    }

    function keys(section) {
        return section.controls().map(control => control.focusKey)
    }

    function test_states_data() {
        return [
                    {
                        "tag": "current",
                        "info": {
                            "installedAt": today - 2 * hour,
                            "previousVersion": "0.2.0",
                            "notes": "Fixes add-on skipping.",
                            "checkedAt": today - 2 * hour
                        },
                        "status": "Updated today · Up to date, checked 2 h ago",
                        "notes": "What’s new: Fixes add-on skipping.",
                        "keys": ["update:check", "update:policy"]
                    },
                    {
                        "tag": "yesterday",
                        "info": {
                            "installedAt": today - 24 * hour,
                            "previousVersion": "0.2.0"
                        },
                        "status": "Updated yesterday",
                        "keys": ["update:check", "update:policy"]
                    },
                    {
                        "tag": "older",
                        "info": {
                            "installedAt": today - 10 * 24 * hour,
                            "previousVersion": "0.2.0"
                        },
                        "status": "Updated on " + new Date(today - 10 * 24 * hour).toLocaleDateString(Qt.locale(),
                                                                                                      "d MMM"),
                        "keys": ["update:check", "update:policy"]
                    },
                    {
                        "tag": "available",
                        "info": {
                            "state": "available",
                            "version": "0.2.2",
                            "notes": "Adds live TV.",
                            "changes": ["Can now show live TV"]
                        },
                        "status": "Update to 0.2.2 available",
                        "notes": "What’s new: Adds live TV.",
                        "primary": "Update to 0.2.2",
                        "keys": ["update:primary", "update:check", "update:policy"]
                    },
                    {
                        "tag": "review",
                        "info": {
                            "state": "review",
                            "version": "0.2.2",
                            "changes": ["Can now connect to api.example.com"]
                        },
                        "status": "Update to 0.2.2 needs your OK",
                        "primary": "Review update",
                        "keys": ["update:primary", "update:check", "update:policy"]
                    },
                    {
                        "tag": "waiting",
                        "info": {
                            "state": "waiting",
                            "version": "0.2.2"
                        },
                        "status": "Update to 0.2.2 · Waiting for playback to finish",
                        "keys": ["update:check", "update:policy"]
                    },
                    {
                        "tag": "installing",
                        "info": {
                            "state": "installing",
                            "version": "0.2.2"
                        },
                        "status": "Installing…",
                        "keys": ["update:check", "update:policy"]
                    },
                    {
                        "tag": "install failed",
                        "info": {
                            "state": "failed",
                            "version": "0.2.2"
                        },
                        "status": "Couldn’t install 0.2.2",
                        "primary": "Try again",
                        "keys": ["update:primary", "update:check", "update:policy"]
                    },
                    {
                        "tag": "checking",
                        "info": {},
                        "checking": true,
                        "status": "Checking…",
                        "keys": ["update:check", "update:policy"]
                    },
                    {
                        "tag": "check failed",
                        "info": {
                            "checkError": "Couldn't reach the provider store"
                        },
                        "status": "Couldn't reach the provider store",
                        "check": "Check again",
                        "keys": ["update:check", "update:policy"]
                    },
                    {
                        "tag": "an update on offer outranks a failed check",
                        "info": {
                            "state": "available",
                            "version": "0.2.2",
                            "checkError": "Couldn't reach the provider store"
                        },
                        "status": "Update to 0.2.2 available",
                        "primary": "Update to 0.2.2",
                        "check": "Check again",
                        "keys": ["update:primary", "update:check", "update:policy"]
                    }
                ]
    }

    function test_states(data) {
        setInfo(data.info)
        fakeStore.checking = Boolean(data.checking)
        const page = createPage()
        compare(findChild(page, "updateSectionHeader").title, "Example Add-on provider")
        compare(text(page, "updateVersion"), "Version 0.2.1")
        compare(text(page, "updateStatus"), data.status)
        compare(text(page, "updateNotes"), data.notes || "")
        compare(text(page, "updatePrimary"), data.primary || "")
        compare(text(page, "updateCheck"), data.check || "Check for updates")
        compare(keys(page.section), data.keys)
        compare(text(page, "updateProvenance"), "Spool provider store · by Example")
        const changes = (data.info.changes || []).map(change => "• " + change)
        const shown = []
        for (let i = 0; i < page.section.children.length; ++i) {
            const child = page.section.children[i]
            if (child.objectName === "updateChange")
                shown.push(child.text)
        }
        compare(shown, changes)
    }

    function test_providersThatCannotUpdateOnlySayWhatRuns_data() {
        return [
                    {
                        "tag": "native",
                        "provenance": "native",
                        "available": true,
                        "where": "Built into Spool · by Example"
                    },
                    {
                        "tag": "local file",
                        "provenance": "file",
                        "available": true,
                        "where": "Installed from a local file (unverified publisher) · by Example"
                    },
                    {
                        "tag": "bundled build",
                        "provenance": "bundled",
                        "available": false,
                        "where": "Bundled with Spool · by Example"
                    }
                ]
    }

    function test_providersThatCannotUpdateOnlySayWhatRuns(data) {
        fakeStore.installedProviders = [
                    {
                        "id": "example.addon",
                        "provenance": data.provenance
                    }
                ]
        fakeStore.storeAvailable = data.available
        setInfo({
                    "state": "available",
                    "version": "0.2.2",
                    "notes": "Adds live TV."
                })
        const page = createPage()
        compare(text(page, "updateVersion"), "Version 0.2.1")
        compare(text(page, "updateStatus"), "")
        compare(text(page, "updateNotes"), "")
        compare(text(page, "updateProvenance"), data.where)
        compare(page.section.controls(), [])
        verify(!findChild(page, "updateCheck").visible && !findChild(page, "updatePolicy").visible)
    }

    function test_buttonActions() {
        setInfo({
                    "state": "available",
                    "version": "0.2.2"
                })
        const page = createPage()
        mouseClick(findChild(page, "updatePrimary"))
        mouseClick(findChild(page, "updateCheck"))
        compare(fakeStore.calls, ["update:example.addon", "check"])
    }

    function test_reviewGoesThroughTheStore() {
        setInfo({
                    "state": "review",
                    "version": "0.2.2",
                    "changes": ["Can now connect to api.example.com"]
                })
        const page = createPage()
        page.key(Qt.Key_Up)
        page.activate()
        compare(fakeStore.calls, ["update:example.addon"], "the store asks for review; the shell opens the one dialog")
        verify(!page.section.modalVisible)
    }

    // One provider's feed failing says nothing about another's.
    function test_aFailedCheckBelongsToItsProvider() {
        fakeProviders.modules = fakeProviders.modules.concat([
                                                                 {
                                                                     "id": "sample.source",
                                                                     "name": "Sample Source",
                                                                     "version": "1.4.0",
                                                                     "publisher": "Sample"
                                                                 }
                                                             ])
        fakeStore.installedProviders = [
                    {
                        "id": "example.addon",
                        "provenance": "url"
                    },
                    {
                        "id": "sample.source",
                        "provenance": "official"
                    }
                ]
        fakeStore.updateInfo = ({
                                    "example.addon": info({
                                                              "checkError":
                                                              "Couldn't reach where Example Add-on is published"
                                                          }),
                                    "sample.source": info({
                                                              "installedVersion": "1.4.0",
                                                              "checkedAt": today
                                                          })
                                })
        const failing = createPage()
        compare(text(failing, "updateStatus"), "Couldn't reach where Example Add-on is published")
        const other = createPage()
        other.section.moduleId = "sample.source"
        compare(text(other, "updateStatus"), "Up to date, checked just now")
        compare(text(other, "updateCheck"), "Check for updates")
    }

    function test_policyPickerByRemote() {
        setInfo({})
        const page = createPage()
        page.key(Qt.Key_Down)
        compare(page.section.controls()[page.focusIndex].focusKey, "update:policy")
        compare(findChild(page, "updatePolicy").valueText, "Automatic")
        page.activate()
        verify(page.section.modalVisible, "the policy row opens a picker")
        tryVerify(() => page.section.pickerDialog.placementReady)
        page.key(Qt.Key_Down)
        page.activate()
        compare(fakeSettings.values["providers/updates"], "ask")
        verify(!page.section.modalVisible)
        compare(findChild(page, "updatePolicy").valueText, "Ask first")
        tryVerify(() => findChild(page, "updatePolicy").activeFocus, 1000, "focus returns to the row")
        page.activate()
        tryVerify(() => page.section.pickerDialog && page.section.pickerDialog.placementReady)
        verify(page.section.back())
        verify(!page.section.modalVisible)
        compare(fakeSettings.values["providers/updates"], "ask", "Back changes nothing")
    }

    function test_policyPickerByTouch() {
        Screenshots.applySize(Metrics, Screenshots.sizes[0], testCase)
        testCase.width = Metrics.viewportWidth
        testCase.height = Metrics.viewportHeight
        // The sheet moves out of the page to the outermost item.
        Utils.fitToWindow(testCase)
        setInfo({})
        const page = createPage()
        const row = findChild(page, "updatePolicy")
        verify(row.height >= Metrics.touchTargetPx)
        mouseClick(row)
        verify(page.section.modalVisible)
        const picker = page.section.pickerDialog
        tryVerify(() => picker.placementReady)
        const list = findChild(picker, "optionPickerList")
        tryVerify(() => list.itemAtIndex(2) !== null && list.itemAtIndex(2).height > 0)
        verify(waitForPolish(list.Window.window))
        // A second click this soon would be read as a double click.
        wait(Qt.styleHints.mouseDoubleClickInterval + 50)
        // On a phone the picker is a sheet, and it rises into place.
        tryCompare(findChild(picker, "optionPickerPanel"), "sheetOffset", 0)
        const point = list.itemAtIndex(2).mapToItem(testCase, list.width / 2, picker.rowHeight / 2)
        mouseClick(testCase, point.x, point.y)
        compare(fakeSettings.values["providers/updates"], "manual")
        verify(!page.section.modalVisible)
    }

    function test_touchTargets() {
        Screenshots.applySize(Metrics, Screenshots.sizes[0], testCase)
        setInfo({
                    "state": "available",
                    "version": "0.2.2"
                })
        const page = createPage()
        for (const control of page.section.controls())
            verify(control.height >= Metrics.touchTargetPx && control.width >= Metrics.touchTargetPx, control.focusKey)
    }

    function test_screenshots() {
        const states = [
                  {
                      "name": "current",
                      "info": {
                          "installedAt": today - 2 * hour,
                          "previousVersion": "0.2.0",
                          "notes": "Fixes add-on skipping.",
                          "checkedAt": today - 2 * hour
                      }
                  },
                  {
                      "name": "available",
                      "info": {
                          "state": "available",
                          "version": "0.2.2",
                          "notes": "Adds a live TV guide and fixes sign-in on some servers.",
                          "changes": ["Can now show live TV"]
                      }
                  },
                  {
                      "name": "review",
                      "info": {
                          "state": "review",
                          "version": "0.2.2",
                          "changes": ["Can now connect to api.example.com", "Can now search your local network"]
                      }
                  },
                  {
                      "name": "checking",
                      "info": {},
                      "checking": true
                  },
                  {
                      "name": "failed",
                      "info": {
                          "checkError": "Couldn't reach the provider store"
                      }
                  }
              ]
        for (const size of Screenshots.sizes) {
            Screenshots.applySize(Metrics, size, testCase)
            for (const state of states) {
                setInfo(state.info)
                fakeStore.checking = Boolean(state.checking)
                const page = createPage()
                page.width = size.width
                page.height = Math.min(size.height, page.section.y + page.section.implicitHeight + Metrics.scaled(24))
                verify(page.section.x + page.section.width <= page.width, "the section fits across")
                Screenshots.save(testCase, page, "update-section-" + state.name + "-" + size.name)
                page.visible = false
            }
        }
    }
}
