import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/theme" as ThemeModule

TestCase {
    id: testCase
    name: "SettingsSyncPage"
    visible: true
    when: windowShown
    width: 900
    height: 650

    QtObject {
        id: sync
        property bool accountChangePending: false
        property string accountChangeWarning: ""
        property string accountId: "account"
        property var accounts: [
            {
                id: "account",
                moduleId: "fixture.test",
                syncSupported: true,
                syncLabel: "Home server"
            }
        ]
        property bool audioFilterRecoveryAvailable: true
        property bool audioFilterRecoveryEnabled: false
        property var audioLibraryChoiceCounts: ({
                                                    account: 5,
                                                    device: 0
                                                })
        property bool audioLibraryChoicePending: true
        property string audioLibraryChoiceProblem: ""
        property string deviceDocumentProblem: ""
        property string audioLibraryNotice: ""
        property bool customized: false
        property bool enabled: true
        property string problemDetail: ""
        property var states: ({})
        property string status: "synced"
        property string summary: ""
        property var resolved: []
        function resolveAudioLibraryChoice(choice) {
            resolved = resolved.concat([choice])
            audioLibraryChoicePending = false
        }
        function confirmAccountChange(accepted) {
        }
        function resetSettingOverrides() {
        }
        function retry() {
        }
        function setAccountId(id) {
        }
        function setAudioFilterRecoveryEnabled(enabled) {
        }
        function setEnabled(enabled) {
        }
        function setSettingsEnabled(keys, enabled) {
        }
    }
    QtObject {
        id: settings
        property var settingsSchema: []
        property var values: ({})
    }
    QtObject {
        id: accountFixture
        property var setupArgs: []
        property var setupContext: null
        function beginSetup(moduleId, accountId, purpose) {
            setupArgs = [moduleId, accountId, purpose]
            return setupContext
        }
        function useAccount(id) {
        }
    }
    Component {
        id: pageComponent
        Pages.SettingsSyncPage {
            width: testCase.width
            height: testCase.height
            syncController: sync
            settingsController: settings
            accountController: accountFixture
        }
    }

    function test_reconnectSelectedAccount() {
        const opened = []
        const page = createTemporaryObject(pageComponent, testCase, {
                                               shell: {
                                                   openProviderScreen: context => opened.push(context)
                                               }
                                           })
        sync.status = "signedOut"
        accountFixture.setupContext = {
            target: "account"
        }
        page.recover()
        compare(accountFixture.setupArgs, ["fixture.test", "account", "reconnect"])
        compare(opened.length, 1)
        compare(opened[0].target, "account")
        accountFixture.setupContext = null
        page.recover()
        compare(opened.length, 1, "an account removed in another window opens no sign-in")
        sync.status = "synced"
    }

    function test_wideFormColumn() {
        const metrics = ThemeModule.Metrics
        const before = [metrics.viewportWidth, metrics.viewportHeight]
        metrics.viewportWidth = 1440
        metrics.viewportHeight = 900
        sync.audioLibraryChoicePending = false
        sync.audioLibraryNotice = "Some chains did not fit. ".repeat(16)
        const page = createTemporaryObject(pageComponent, testCase, {
                                               width: 1440,
                                               height: 900
                                           })
        const list = findChild(page, "syncSettingsList")
        compare(list.width, metrics.formColumnWidth(1440))
        fuzzyCompare(list.mapToItem(page, list.width / 2, 0).x, 720, 1)
        const index = list.model.indexOf("libraryNotice")
        verify(index >= 0)
        tryVerify(() => list.itemAtIndex(index) !== null)
        const description = findChild(list.itemAtIndex(index), "settingDescription")
        verify(description.lineCount > 1)
        verify(!description.truncated)
        // The way back is a control on the page, reached above the first row.
        page.forceActiveFocus()
        const back = findChild(page, "pageBack")
        for (let i = 0; i < 12 && !back.activeFocus; ++i)
            page.routeKey(Qt.Key_Up, "press", false)
        verify(back.activeFocus)
        // Closing the list goes back to the row that opened it, notice or not.
        page.activateRow(list.model.indexOf("preset"))
        verify(page.advancedExpanded)
        verify(page.back())
        compare(list.model[list.currentIndex], "preset")
        sync.audioLibraryNotice = ""
        metrics.viewportWidth = before[0]
        metrics.viewportHeight = before[1]
    }

    function test_choicesThatRemoveChainsAskFirst() {
        sync.resolved = []
        sync.audioLibraryChoicePending = true
        const page = createTemporaryObject(pageComponent, testCase)
        const picker = findChild(page, "libraryPicker")
        tryVerify(() => picker.item)
        tryCompare(picker.item, "placementReady", true)
        verify(picker.item.options[0].indexOf("5") >= 0, picker.item.options[0])
        compare(picker.item.options[1], "Replace them with this device’s chains")
        compare(picker.item.currentIndex, 2)

        picker.item.selected(0)
        compare(sync.resolved.length, 0)
        const confirmation = findChild(page, "libraryConfirmation")
        tryVerify(() => confirmation.item)
        verify(confirmation.item.message.indexOf("5 chains from this device") >= 0, confirmation.item.message)
        confirmation.item.dismissed()
        compare(sync.resolved.length, 0)
        tryVerify(() => picker.item)

        picker.item.selected(0)
        tryVerify(() => confirmation.item)
        confirmation.item.accepted()
        compare(sync.resolved, ["account"])
    }

    function test_choicesThatRemoveNothingApplyAtOnce() {
        sync.resolved = []
        sync.audioLibraryChoicePending = true
        const page = createTemporaryObject(pageComponent, testCase)
        const picker = findChild(page, "libraryPicker")
        tryVerify(() => picker.item)
        picker.item.selected(1)
        compare(sync.resolved, ["device"])
        compare(findChild(page, "libraryConfirmation").item, null)
    }

    function test_budgetNoticeShowsInTheSyncStatus() {
        sync.audioLibraryChoicePending = false
        sync.audioLibraryNotice = ""
        const page = createTemporaryObject(pageComponent, testCase)
        verify(page.rows.indexOf("libraryNotice") < 0)
        sync.audioLibraryNotice = "Night · Light turned off: the combined boost would exceed 30 dB."
        compare(page.rows[2], "libraryNotice")
        sync.audioLibraryNotice = ""
    }
}
