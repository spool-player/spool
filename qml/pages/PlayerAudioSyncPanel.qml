pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import Spool
import "../theme"
import "../primitives"

OverlayDialog {
    id: root

    required property var overlay
    visible: overlay.audioSyncVisible
    preferredWidth: 760
    z: 45
    onDismissed: overlay.closeAudioSync()

    component SyncButton: ActionButton {
        id: syncBtn
        property bool syncFocused: false
        property string focusRingObjectName: ""
        focusPolicy: Qt.NoFocus
        Accessible.focused: syncFocused

        SyncRing {
            objectName: syncBtn.focusRingObjectName
            visible: syncBtn.syncFocused
        }
    }

    component SyncRing: Rectangle {
        anchors.fill: parent
        anchors.margins: -(Theme.focusBorderWidth + 2)
        radius: Theme.radiusMedium + Theme.focusBorderWidth + 2
        color: "transparent"
        border.width: Theme.focusBorderWidth
        border.color: Theme.accent
        antialiasing: true
        Accessible.ignored: true
    }

    AppText {
        Layout.fillWidth: true
        text: root.overlay.syncTarget === "subtitle" ? qsTr("Subtitle sync") : qsTr("Audio sync")
        color: Theme.textPrimary
        font.pixelSize: Metrics.titleSizePx
        font.weight: Font.DemiBold
    }

    RowLayout {
        Layout.fillWidth: true
        visible: root.overlay.syncTarget !== "subtitle"
        Layout.preferredHeight: visible ? implicitHeight : 0
        spacing: Math.max(12, Metrics.scaled(12))

        SyncButton {
            Layout.fillWidth: true
            text: qsTr("This file")
            kind: root.overlay.syncTarget === "audioFile" ? "primary" : "secondary"
            syncFocused: root.overlay.audioSyncRow === "target" && root.overlay.syncTarget === "audioFile"
            focusRingObjectName: "audioSyncFocusRing_audioFile"
            onClicked: {
                root.overlay.syncTarget = "audioFile"
                root.overlay.audioSyncRow = "target"
            }
        }
        SyncButton {
            Layout.fillWidth: true
            text: Settings.audioDelayTargetLabel
            kind: root.overlay.syncTarget === "audioOutput" ? "primary" : "secondary"
            syncFocused: root.overlay.audioSyncRow === "target" && root.overlay.syncTarget === "audioOutput"
            focusRingObjectName: "audioSyncFocusRing_audioOutput"
            onClicked: {
                root.overlay.syncTarget = "audioOutput"
                root.overlay.audioSyncRow = "target"
            }
        }
    }

    Item {
        Layout.fillWidth: true
        implicitHeight: delayControls.implicitHeight
        implicitWidth: delayControls.implicitWidth
        Accessible.role: Accessible.Slider
        Accessible.name: root.overlay.formatAudioDelay(root.overlay.currentSyncDelayMs)
        Accessible.focusable: true
        Accessible.focused: root.overlay.audioSyncRow === "delay"
        Accessible.onDecreaseAction: root.overlay.adjustAudioDelay(-1)
        Accessible.onIncreaseAction: root.overlay.adjustAudioDelay(1)

        SyncRing {
            objectName: "audioSyncFocusRing_delay"
            visible: root.overlay.audioSyncRow === "delay"
        }
        RowLayout {
            id: delayControls
            anchors.fill: parent
            spacing: 18
            ActionButton {
                focusPolicy: Qt.NoFocus
                text: "−"
                kind: "secondary"
                onClicked: {
                    root.overlay.audioSyncRow = "delay"
                    root.overlay.adjustAudioDelay(-1)
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 4
                AppText {
                    Layout.fillWidth: true
                    text: root.overlay.formatAudioDelay(root.overlay.currentSyncDelayMs)
                    color: Theme.textPrimary
                    font.pixelSize: Math.round(Metrics.titleSizePx * 1.8)
                    font.weight: Font.Bold
                    horizontalAlignment: Text.AlignHCenter
                }
                AppText {
                    Layout.fillWidth: true
                    text: root.overlay.syncTarget === "subtitle" ? qsTr("Negative values show subtitles earlier") : qsTr(
                                                                       "Negative values advance audio; positive values delay it")
                    color: Theme.textMuted
                    font.pixelSize: Metrics.metaSizePx
                    horizontalAlignment: Text.AlignHCenter
                }
                AppText {
                    Layout.fillWidth: true
                    visible: root.overlay.syncTarget !== "subtitle"
                    text: qsTr("Effective A/V correction: %1").arg(root.overlay.formatAudioDelay(
                                                                       root.overlay.player.effectiveAudioDelayMs
                                                                       - Settings.displayLatencyMs))
                    color: Theme.textMuted
                    font.pixelSize: Metrics.metaSizePx
                    horizontalAlignment: Text.AlignHCenter
                }
            }

            ActionButton {
                focusPolicy: Qt.NoFocus
                text: "+"
                kind: "secondary"
                onClicked: {
                    root.overlay.audioSyncRow = "delay"
                    root.overlay.adjustAudioDelay(1)
                }
            }
        }
    }

    AppText {
        Layout.fillWidth: true
        text: qsTr("Step size")
        color: root.overlay.audioSyncRow === "step" ? Theme.textPrimary : Theme.textSecondary
        font.pixelSize: Metrics.bodySizePx
        font.weight: Font.DemiBold
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: Math.max(12, Metrics.scaled(12))

        Repeater {
            model: root.overlay.audioSyncSteps.length
            delegate: SyncButton {
                required property int index
                Layout.fillWidth: true
                text: root.overlay.audioSyncSteps[index] + " ms"
                kind: root.overlay.audioSyncStepIndex === index ? "primary" : "secondary"
                syncFocused: root.overlay.audioSyncRow === "step" && root.overlay.audioSyncStepIndex === index
                focusRingObjectName: "audioSyncFocusRing_step" + index
                onClicked: {
                    root.overlay.audioSyncRow = "step"
                    root.overlay.audioSyncStepIndex = index
                }
            }
        }
    }

    SecondaryText {
        Layout.fillWidth: true
        visible: root.overlay.syncTarget !== "subtitle"
        wrapMode: Text.Wrap
        maximumLineCount: 4
        elide: Text.ElideRight
        text: root.overlay.player.audioPassthroughEnabled ? qsTr("Audio filters bypassed during passthrough") : Boolean(
                                                                root.overlay.player.audioFilterBypassed) ? qsTr(
                                                                                                               "Spool skipped your audio chains after a playback error. Restart playback to try them again.") :
                                                                                                           Settings.activeAudioFilterNames.length
                                                                                                           > 0 ? Settings.activeAudioFilterNames.join(
                                                                                                                     " → ") : qsTr(
                                                                                                                     "No active audio filters")
    }

    SyncButton {
        Layout.fillWidth: true
        visible: root.overlay.syncTarget !== "subtitle" && Settings.nightModeAvailable
        enabled: root.overlay.nightModeAvailable
        kind: root.overlay.nightModeEnabled ? "primary" : "secondary"
        syncFocused: root.overlay.audioSyncRow === "nightMode"
        focusRingObjectName: "audioSyncFocusRing_nightMode"
        text: root.overlay.nightModeEnabled ? qsTr("Night mode · On") : qsTr("Night mode · Off")
        onClicked: {
            root.overlay.audioSyncRow = "nightMode"
            root.overlay.toggleNightMode()
        }
    }
}
