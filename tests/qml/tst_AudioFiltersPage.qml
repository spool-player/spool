import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/theme" as ThemeModule

TestCase {
    id: testCase
    name: "AudioFiltersPage"
    visible: true
    when: windowShown
    width: 900
    height: 650

    QtObject {
        id: stored
        property var audioFilterCatalog: []
        property string audioFilterCatalogError: ""
        property bool audioFilterCatalogLoading: false
        property int importCount: 0
        property bool longFile: false
        property string enabledFilterId: ""
        property string currentAudioFilterOutput: "pulse/speakers"
        property var audioFilterOutputs: ({
                                              "pulse/speakers": "Speakers",
                                              "pulse/headphones": "Headphones"
                                          })
        property string movedOutput: ""
        property var audioFilters: [
            {
                id: "first",
                name: "Night mode",
                chain: "volume=1",
                finalizer: "alimiter",
                enabled: false,
                starred: true
            },
            {
                id: "second",
                name: "Speaker EQ",
                chain: "volume=1",
                finalizer: "",
                enabled: false,
                starred: false
            }
        ]
        function audioFilterStack(output) {
            return audioFilters
        }
        function hasAudioFilterStack(output) {
            return output === "pulse/speakers"
        }
        function audioFilterSteps(chain) {
            return chain ? chain.split(",") : []
        }
        function moveAudioFilter(id, direction, output) {
            if (id === "second" && direction === -1)
                audioFilters = [audioFilters[1], audioFilters[0]]
            movedOutput = output
            return ""
        }
        function saveAudioFilter(id, definition) {
            if (definition.chain !== "volume=1")
                return "Unsupported audio filter"
            if (definition.name === "Catalog filter" || definition.name === "Shared filter")
                ++importCount
            return ""
        }
        function setAudioFilterEnabled(id, enabled) {
            enabledFilterId = enabled ? id : ""
            return ""
        }
        function previewAudioFilterCode(code) {
            return code === "a-valid-code" ? {
                                                 name: "Shared filter",
                                                 chain: "volume=1"
                                             } : {
                error: "Invalid share code"
            }
        }
        property string submittedUse: ""
        function browseAudioFilterCatalog() {
            audioFilterCatalog = [
                        {
                            slug: "catalog-filter",
                            use: "night",
                            libraryState: "",
                            name: "Catalog filter",
                            author: "Author",
                            chain: "volume=1",
                            finalizer: "alimiter"
                        }
                    ]
        }
        property string audioFilterTrial: ""
        function tryAudioFilterFromCatalog(slug) {
            audioFilterTrial = slug
            return ""
        }
        function endAudioFilterTrial() {
            audioFilterTrial = ""
        }
        function addAudioFilterFromCatalog(slug) {
            if (slug === "catalog-filter")
                ++importCount
            return ""
        }
        function prepareAudioFilterSubmission(id, use, author) {
            submittedUse = use
            if (use === "other")
                return {
                    error: "Add a description first"
                }
            return {
                slug: "night-mode",
                file: longFile ? "{\n" + "    \"chain\": \"equalizer=f=1000:t=q:w=1:g=-1\",\n".repeat(60) + "}\n" :
                                 "{\n    \"name\": \"Night mode\"\n}\n",
                url: "https://spool-player.github.io/spool-audio-chains/submit/#c=abc",
                qr: "data:image/svg+xml;base64,PHN2ZyB4bWxucz0iaHR0cDovL3d3dy53My5vcmcvMjAwMC9zdmciIHZpZXdCb3g9IjAgMCAxIDEiLz4=",
                catalogChecked: true
            }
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

    Component {
        id: pageComponent
        Pages.AudioFiltersPage {
            settingsController: stored
            syncController: sync
        }
    }

    Keys.onPressed: event => {
        if (event.key === Qt.Key_Return) {
            page.activate()
            event.accepted = true
        } else if (event.key === Qt.Key_Escape) {
            event.accepted = page.back()
        } else {
            event.accepted = page.routeKey(event.key, "press", event.isAutoRepeat)
        }
    }

    function test_wideFormColumn() {
        const metrics = ThemeModule.Metrics
        const before = [metrics.viewportWidth, metrics.viewportHeight, stored.audioFilters]
        metrics.viewportWidth = 1440
        metrics.viewportHeight = 900
        stored.audioFilters = [Object.assign({}, before[2][0], {
                                                 description: "Separate bass and treble compression. ".repeat(12)
                                             })]
        const page = createTemporaryObject(pageComponent, testCase, {
                                               width: 1440,
                                               height: 900
                                           })
        const menu = findChild(page, "audioFilterMenu")
        tryVerify(() => menu.itemAtIndex(1) !== null)
        compare(menu.width, metrics.formColumnWidth(1440))
        verify(menu.width < 1440 - metrics.pageMarginPx * 2)
        fuzzyCompare(menu.mapToItem(page, menu.width / 2, 0).x, 720, 1)
        const description = findChild(menu.itemAtIndex(1), "settingDescription")
        verify(description.lineCount > 1)
        verify(!description.truncated)
        metrics.viewportWidth = before[0]
        metrics.viewportHeight = before[1]
        stored.audioFilters = before[2]
    }

    function test_remoteReorderAndValidation() {
        const menu = findChild(page, "audioFilterMenu")
        verify(menu)
        page.focusEntry()
        compare(menu.currentIndex, 0)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Return)
        compare(page.selectedId, "second")
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Return)
        compare(stored.audioFilters[0].id, "second")
        compare(stored.movedOutput, "pulse/speakers")
        compare(page.selectedId, "second")
        keyClick(Qt.Key_Escape)
        page.activateRow(page.rows.findIndex(row => row.action === "library"))
        page.activateRow(page.rows.findIndex(row => row.action === "add"))
        verify(sync.editing)
        const field = findChild(page, "audioFilterField_chain")
        // The buttons share a line: across with Left and Right, off it with Up.
        verify(waitForPolish(page.Window.window))
        const buttons = page.formButtons
        page.formControls()[page.fields.length - 1].forceActiveFocus()
        page.moveForm(1)
        verify(buttons[0].activeFocus)
        keyClick(Qt.Key_Right)
        verify(buttons[1].activeFocus)
        keyClick(Qt.Key_Left)
        keyClick(Qt.Key_Left)
        verify(buttons[0].activeFocus)
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Up)
        verify(!buttons.some(button => button.activeFocus), "button positions " + buttons.map(button => button.y))
        field.text = "amovie=forbidden"
        page.save()
        compare(page.issue, "Unsupported audio filter")
        compare(field.text, "amovie=forbidden")
        verify(sync.editing)
        field.text = "volume=1,highpass=f=38"
        page.openSteps("chain")
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Return)
        keyClick(Qt.Key_Return)
        keyClick(Qt.Key_Escape)
        keyClick(Qt.Key_Escape)
        compare(field.text, "highpass=f=38,volume=1")
        field.text = "volume=1"
        page.save()
        compare(page.draft, null)
        verify(!sync.editing)
    }

    function test_shareAndCatalogImport() {
        page.openShare("code")
        const input = findChild(page, "audioFilterShareInput")
        input.text = "bad-code"
        page.submitShare()
        compare(page.shareMode, "code")
        compare(page.issue, "Invalid share code")
        input.text = "a-valid-code"
        page.submitShare()
        compare(page.shareMode, "")
        compare(findChild(page, "audioFilterPreviewChain").text, "volume=1")
        compare(stored.importCount, 0)
        page.confirmPreview()
        compare(stored.importCount, 1)
        verify(page.shareStatus.length > 0)

        page.activateRow(page.rows.findIndex(row => row.action === "catalog"))
        verify(page.showingCatalog)
        compare(page.rows[0].label, "Catalog filter")
        verify(page.rows[0].detail.includes("Night mode") && page.rows[0].detail.includes("Author"))
        page.activateRow(0)
        compare(stored.importCount, 1)
        compare(findChild(page, "audioFilterPreviewFinalizer").text, "alimiter")
        const tryButton = findChild(page, "audioFilterTryButton")
        verify(tryButton.visible)
        tryButton.clicked()
        compare(stored.audioFilterTrial, "catalog-filter")
        compare(tryButton.text, "Stop trying")
        compare(stored.importCount, 1)
        page.confirmPreview()
        compare(stored.audioFilterTrial, "")
        compare(stored.importCount, 2)
        verify(page.shareStatus.includes("Catalog filter"))
        verify(page.back())

        page.showingLibrary = false
        page.activateRow(1)
        const id = page.selectedId
        verify(id.length > 0)
        page.activateRow(0)
        compare(stored.enabledFilterId, "")
        compare(findChild(page, "audioFilterPreviewChain").text, "volume=1")
        page.confirmPreview()
        compare(stored.enabledFilterId, id)
    }

    function test_submissionReachableWithDpad() {
        stored.longFile = true
        page.selectedId = "first"
        page.activateRow(page.rows.findIndex(row => row.action === "submit"))
        page.activateRow(page.rows.findIndex(row => row.use === "night"))
        verify(page.submission)
        const view = findChild(page, "audioFilterSubmissionView")
        const consent = findChild(page, "audioFilterSubmissionConsent")
        const qr = findChild(page, "audioFilterSubmissionQr")
        verify(consent.activeFocus, "the review opens on the consent button")
        page.activate()
        verify(page.submissionConsent)
        tryVerify(() => qr.visible && qr.height > 0 && view.height > 0)
        verify(waitForPolish(page.Window.window))
        verify(view.contentHeight > view.height + qr.height, "the long file pushes the QR below the fold")
        verify(qr.mapToItem(view, 0, 0).y >= view.height, "the QR starts off screen")
        for (let i = 0; i < 4 && !qr.activeFocus; ++i)
            verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(qr.activeFocus, "the remote reaches the QR")
        verify(waitForPolish(page.Window.window))
        const top = qr.mapToItem(view, 0, 0).y
        verify(top >= 0 && top + qr.height <= view.height + 1, "the QR is scrolled fully on screen")
        page.activate()
        verify(page.submissionConsent, "selecting the QR changes nothing")
        for (let i = 0; i < 4 && !consent.activeFocus; ++i)
            verify(page.routeKey(Qt.Key_Up, "press", false))
        verify(consent.activeFocus, "the remote returns to the consent button")
        verify(waitForPolish(page.Window.window))
        verify(consent.mapToItem(view, 0, 0).y >= 0, "the consent button is scrolled back on screen")
        page.activate()
        verify(!page.submissionConsent, "consent can be withdrawn from the remote")
        verify(page.back())
        verify(page.back())
        verify(page.back())
        stored.longFile = false
    }

    function test_shareToCatalogNeedsUseAndConsent() {
        page.selectedId = "first"
        page.activateRow(page.rows.findIndex(row => row.action === "submit"))
        verify(page.submitting)
        compare(page.rows.length, 6)
        page.activateRow(page.rows.findIndex(row => row.use === "other"))
        compare(stored.submittedUse, "other")
        compare(page.issue, "Add a description first")
        compare(page.submission, null)
        page.activateRow(page.rows.findIndex(row => row.use === "night"))
        compare(page.issue, "")
        verify(page.submission)
        verify(findChild(page, "audioFilterSubmissionFile").text.includes("Night mode"))
        const qr = findChild(page, "audioFilterSubmissionQr")
        const open = findChild(page, "audioFilterSubmissionOpen")
        verify(!qr.visible && !open.visible, "nothing leaves the device before consent")
        findChild(page, "audioFilterSubmissionConsent").clicked()
        verify(page.submissionConsent)
        tryVerify(() => qr.visible)
        verify(page.back())
        compare(page.submission, null)
        verify(!page.submissionConsent, "consent is asked again for the next review")
        verify(page.back())
        verify(!page.submitting)
        verify(page.back())
    }
}
