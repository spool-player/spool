import QtQuick
import QtTest
import "../../qml/pages" as Pages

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
        id: accounts
        function beginSetup() {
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
            accountController: accounts
        }
    }

    function test_choicesThatRemoveChainsAskFirst() {
        sync.resolved = []
        sync.audioLibraryChoicePending = true
        const page = createTemporaryObject(pageComponent, testCase)
        const picker = findChild(page, "libraryPicker")
        tryVerify(() => picker.item)
        tryCompare(picker.item, "placementReady", true)
        verify(picker.item.options[0].indexOf("5") >= 0, picker.item.options[0])
        compare(picker.item.options[1], "Replace them with this device's chains")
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
