pragma ComponentBehavior: Bound

import QtQuick
import QtTest
import Spool
import "../../qml/shell" as Shell
import "../../qml/theme"

TestCase {
    id: testCase
    name: "DiagnosticsExportDialog"
    width: 1920
    height: 1080
    visible: true
    when: windowShown

    // What SettingsPage passes: Android shares, a TV or desktop saves.
    property bool shares: true
    property int acceptedCalls: 0
    property int dismissedCalls: 0

    // What the export holds for a household with two providers, one of them
    // in trouble: several dozen lines, as the viewer sees it before saving.
    readonly property string realisticReport: JSON.stringify({
                                                                 "schemaVersion": 2,
                                                                 "disclosure":
                                                                 "Contains app and platform versions, architecture, uptime, counts of the kinds of errors Spool showed, provider error codes, the ids and versions of installed providers with counts and health codes of their accounts, and the provider update setting. Excludes account, media, server, network, path, credential, cookie, and header data.",
                                                                 "appVersion": "0.9.4",
                                                                 "platform": "android",
                                                                 "platformVersion": "16",
                                                                 "architecture": "arm64",
                                                                 "qtVersion": "6.12.0",
                                                                 "diagnosticsOptIn": false,
                                                                 "uptimeSeconds": 5412,
                                                                 "errorCategories": [
                                                                     {
                                                                         "category": "timeout",
                                                                         "count": 3,
                                                                         "lastSecondsAgo": 41
                                                                     },
                                                                     {
                                                                         "category": "sign_in_expired",
                                                                         "count": 1,
                                                                         "lastSecondsAgo": 1290
                                                                     },
                                                                     {
                                                                         "category": "playback",
                                                                         "count": 1,
                                                                         "lastSecondsAgo": 3605
                                                                     }
                                                                 ],
                                                                 "providerErrors": [
                                                                     {
                                                                         "provider": "com.example.media",
                                                                         "code": "operation_timeout",
                                                                         "count": 3,
                                                                         "lastSecondsAgo": 41
                                                                     },
                                                                     {
                                                                         "provider": "com.example.addon",
                                                                         "code": "provider_error",
                                                                         "count": 2,
                                                                         "lastSecondsAgo": 977
                                                                     }
                                                                 ],
                                                                 "providers": [
                                                                     {
                                                                         "id": "com.example.addon",
                                                                         "version": "0.2.1",
                                                                         "channel": "official",
                                                                         "state": "ok",
                                                                         "accounts": {
                                                                             "total": 1,
                                                                             "running": 1,
                                                                             "needsSignIn": 0,
                                                                             "failed": 0
                                                                         }
                                                                     },
                                                                     {
                                                                         "id": "com.example.media",
                                                                         "version": "0.2.21",
                                                                         "channel": "bundled",
                                                                         "state": "ok",
                                                                         "accounts": {
                                                                             "total": 2,
                                                                             "running": 1,
                                                                             "needsSignIn": 1,
                                                                             "failed": 0
                                                                         }
                                                                     }
                                                                 ],
                                                                 "updates": {
                                                                     "policy": "auto",
                                                                     "pending": 0
                                                                 },
                                                                 "accountIssues": [
                                                                     {
                                                                         "provider": "com.example.addon",
                                                                         "issues": [
                                                                             {
                                                                                 "code": "addons_need_review",
                                                                                 "severity": "warning"
                                                                             },
                                                                             {
                                                                                 "code": "addons_unsupported",
                                                                                 "severity": "info"
                                                                             }
                                                                         ]
                                                                     }
                                                                 ]
                                                             }, null, 4)

    readonly property var profiles: [
        {
            tag: "phone",
            width: 412,
            height: 915,
            touch: true
        },
        {
            tag: "fold",
            width: 768,
            height: 884,
            touch: true
        },
        {
            tag: "tv",
            width: 1920,
            height: 1080,
            touch: false
        }
    ]
    // Pointer tests need their targets inside the real window, and a CI
    // display can be as small as 1024x768 (Windows clamps larger windows),
    // so taps and drags use a small phone that fits.
    readonly property var smallPhone: ({
                                           "tag": "small-phone",
                                           "width": 360,
                                           "height": 640,
                                           "touch": true
                                       })

    TestScreenshot {
        id: screenshot
    }

    Shell.KeyRouter {
        id: router
        width: 1920
        height: 1080
        activeTarget: dialogLoader.item

        Loader {
            id: dialogLoader
            anchors.fill: parent
            active: false
            sourceComponent: Shell.DiagnosticsExportDialog {
                title: testCase.shares ? "Share diagnostics?" : "Save diagnostics report?"
                intro: testCase.shares
                       ? "Spool puts this report in a ZIP and opens Android’s share menu. This is everything it contains." :
                         "This is everything the report contains."
                report: testCase.realisticReport
                confirmText: testCase.shares ? "Share" : "Save"
                onAccepted: ++testCase.acceptedCalls
                onDismissed: ++testCase.dismissedCalls
            }
        }
    }

    // Sits above the dialog to see each touch point as it is delivered; it
    // only watches, so the dialog still receives every touch.
    Item {
        anchors.fill: router
        z: 1

        PointHandler {
            id: finger
            acceptedDevices: PointerDevice.TouchScreen
        }
    }

    function applyProfile(profile) {
        shares = profile.touch
        router.width = profile.width
        router.height = profile.height
        Metrics.viewportWidth = profile.width
        Metrics.viewportHeight = profile.height
        Metrics.zoomPercent = 100
        Metrics.mobileLayout = profile.touch
        Metrics.coarsePointer = profile.touch
        Metrics.keyboardFocusActive = !profile.touch
        Metrics.pointerActive = false
        Metrics.baselinePx = profile.touch ? 720 : 1440
        Metrics.pixelsPerMm = profile.touch ? 6.3 : 3.8
    }

    function openDialog(profile) {
        applyProfile(profile)
        dialogLoader.active = true
        tryVerify(() => dialogLoader.item !== null)
        const view = findChild(dialogLoader.item, "diagnosticsReportView")
        // A remote starts on Cancel; touch shows no focus at all.
        if (!profile.touch)
            tryVerify(() => findChild(dialogLoader.item, "diagnosticsExportCancel").activeFocus)
        tryVerify(() => view.height > 0 && view.contentHeight > view.height)
        return view
    }

    function init() {
        failOnWarning(/.*/)
        acceptedCalls = 0
        dismissedCalls = 0
    }

    function cleanup() {
        dialogLoader.active = false
        applyProfile(profiles[2])
    }

    function test_layout_data() {
        return profiles
    }

    // Cancel and Save or Share stay inside the screen and the report scrolls instead
    // of pushing them off it; the report text is shown in full, unclipped.
    function test_layout(data) {
        const view = openDialog(data)
        const dialog = dialogLoader.item
        for (const name of ["diagnosticsExportCancel", "diagnosticsExportConfirm"]) {
            const button = findChild(dialog, name)
            const corner = button.mapToItem(router, 0, 0)
            verify(button.visible && button.height > 0, name + " is shown")
            verify(corner.x >= 0 && corner.y >= 0 && corner.x + button.width <= data.width && corner.y + button.height
                   <= data.height, name + " is on screen at " + data.tag)
            if (data.touch)
                verify(button.height >= Metrics.touchTargetPx, name + " is big enough to tap")
        }
        const text = findChild(dialog, "diagnosticsReportText")
        compare(view.contentHeight, text.implicitHeight)
        verify(text.lineCount >= 40, "the whole report is laid out, not cut to a few lines")
        verify(text.width <= view.width, "the report wraps within its box")
        screenshot.save(testCase, router, "diagnostics-export-" + data.tag)
    }

    function test_scrollsWithRemote() {
        const view = openDialog(profiles[2])
        keyClick(Qt.Key_Down)
        verify(view.contentY > 0, "Down scrolls the report")
        keyClick(Qt.Key_End)
        tryCompare(view, "contentY", view.contentHeight - view.height)
        keyClick(Qt.Key_Up)
        verify(view.contentY < view.contentHeight - view.height, "Up scrolls back")
        keyClick(Qt.Key_Home)
        compare(view.contentY, 0)
        verify(findChild(dialogLoader.item, "diagnosticsExportCancel").activeFocus,
               "scrolling leaves the focused button where it was")
    }

    function test_scrollsByTouch() {
        const view = openDialog(smallPhone)
        verify(waitForPolish(testCase.Window.window), "the dialog has settled")
        const x = view.width / 2
        const start = view.height - 10
        const step = Qt.styleHints.startDragDistance + 5
        verify(start > 5 * step, "the drag stays inside the report")
        const touch = touchEvent(view)
        touch.press(0, view, x, start).commit()
        // Qt merges touch moves until the next frame, and a Flickable needs
        // several of them to start moving, so wait for each one to arrive.
        for (let moved = step; moved <= 5 * step; moved += step) {
            touch.move(0, view, x, start - moved).commit()
            const sceneY = view.mapToItem(null, x, start - moved).y
            tryVerify(() => Math.abs(finger.point.scenePosition.y - sceneY) <= 1, 5000, "the move arrives")
        }
        verify(view.dragging, "the report follows the finger")
        verify(view.contentY > 0, "a drag scrolls the report")
        touch.release(0, view, x, start - 5 * step).commit()
        tryVerify(() => !view.dragging)
    }

    function test_scrollsByWheel() {
        const view = openDialog(profiles[1])
        mouseWheel(view, view.width / 2, view.height / 2, 0, -240)
        tryVerify(() => view.contentY > 0, 2000, "the wheel scrolls the report")
    }

    function test_previewOnly() {
        openDialog(profiles[2])
        const dialog = dialogLoader.item
        dialog.confirmText = ""
        verify(!findChild(dialog, "diagnosticsExportConfirm").visible)
        compare(dialog.buttons.length, 1)
        keyClick(Qt.Key_Right)
        verify(findChild(dialog, "diagnosticsExportCancel").activeFocus)
        keyClick(Qt.Key_Return)
        compare(acceptedCalls, 0)
        compare(dismissedCalls, 1)
    }

    function test_remoteReachesBothButtons() {
        openDialog(profiles[2])
        const cancel = findChild(dialogLoader.item, "diagnosticsExportCancel")
        const confirm = findChild(dialogLoader.item, "diagnosticsExportConfirm")
        keyClick(Qt.Key_Right)
        verify(confirm.activeFocus, "Right reaches Save")
        keyClick(Qt.Key_Down)
        verify(confirm.activeFocus, "scrolling keeps Save focused")
        keyClick(Qt.Key_Return)
        compare(acceptedCalls, 1)
        compare(dismissedCalls, 0)
        keyClick(Qt.Key_Left)
        verify(cancel.activeFocus, "Left returns to Cancel")
        keyClick(Qt.Key_Return)
        compare(dismissedCalls, 1)
        keyClick(Qt.Key_Escape)
        compare(dismissedCalls, 2)
        compare(acceptedCalls, 1)
    }

    function test_touchReachesBothButtons() {
        openDialog(smallPhone)
        const cancel = findChild(dialogLoader.item, "diagnosticsExportCancel")
        const confirm = findChild(dialogLoader.item, "diagnosticsExportConfirm")
        // A phone taps with a finger, so the buttons are tapped by touch.
        for (const button of [confirm, cancel]) {
            const touch = touchEvent(button)
            touch.press(0, button).commit()
            touch.release(0, button).commit()
        }
        tryCompare(testCase, "acceptedCalls", 1)
        tryCompare(testCase, "dismissedCalls", 1)
    }
}
