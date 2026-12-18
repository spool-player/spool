import QtQuick
import QtTest
import "../../qml/pages" as Pages

TestCase {
    id: testCase
    name: "SubtitleSyncVisibility"
    width: 900
    height: 650
    visible: true
    when: windowShown

    QtObject {
        id: mockPlayer
        property bool autoSubtitleSyncAvailable: false
        property bool autoSubtitleSyncBusy: false
        property string autoSubtitleSyncStatus: ""
        property double autoSubtitleSyncConfidence: 0
        property bool audioPassthroughEnabled: false
        property bool audioFilterBypassed: false
        property int effectiveAudioDelayMs: 0
        property int runCalls: 0
        property int cancelCalls: 0

        function runAutoSubtitleSync() {
            ++runCalls
        }
        function cancelAutoSubtitleSync() {
            ++cancelCalls
        }
    }

    QtObject {
        id: mockOverlay
        property bool audioSyncVisible: true
        property string syncTarget: "subtitle"
        property string audioSyncRow: "delay"
        property int currentSyncDelayMs: 0
        property var audioSyncSteps: [25, 50, 100, 250]
        property int audioSyncStepIndex: 1
        property bool nightModeEnabled: false
        property bool nightModeAvailable: false
        property var player: mockPlayer

        function closeAudioSync() {
        }
        function adjustAudioDelay(delta) {
        }
        function formatAudioDelay(ms) {
            return ms + " ms"
        }
        function toggleNightMode() {
        }
    }

    Pages.PlayerAudioSyncPanel {
        id: panel
        anchors.centerIn: parent
        overlay: mockOverlay
    }

    function test_playerActionHiddenWhenUnavailableAndShownWhenAvailable() {
        const button = findChild(panel, "autoSubtitleSyncButton")
        verify(button, "autoSubtitleSyncButton must exist in PlayerAudioSyncPanel")

        // Stub / unavailable state: viewer must not see an option that does nothing.
        mockPlayer.autoSubtitleSyncAvailable = false
        compare(button.visible, false)

        // Fake / available state: button becomes visible and triggers sync / cancel.
        mockPlayer.autoSubtitleSyncAvailable = true
        compare(button.visible, true)
        button.clicked()
        compare(mockPlayer.runCalls, 1)

        mockPlayer.autoSubtitleSyncBusy = true
        button.clicked()
        compare(mockPlayer.cancelCalls, 1)
    }
}
