import QtQuick
import QtTest
import Spool
import "../../qml/shell" as Shell

TestCase {
    id: testCase
    name: "ShortcutsHelpDialog"
    width: 320
    height: 260
    visible: true
    when: windowShown

    Shell.KeyRouter {
        id: router
        anchors.fill: parent
        activeTarget: page
        shortcutsHelp: dialog
        shortcutsHelpAvailable: true
        textInputActive: input.activeFocus

        Item {
            id: page
            anchors.fill: parent
            property int routedKeys: 0
            property int backCalls: 0

            function routeKey(key, phase, repeat) {
                if (key !== Qt.Key_Shift)
                    ++routedKeys
                return false
            }

            function back() {
                ++backCalls
                return true
            }

            Item {
                id: launcher
                width: 60
                height: 28
            }

            TextInput {
                id: input
                anchors.top: launcher.bottom
                width: 120
            }
        }

        Shell.ShortcutsHelpDialog {
            id: dialog
            focusFallback: page
        }
    }

    function init() {
        failOnWarning(/.*/)
        page.routedKeys = 0
        page.backCalls = 0
        launcher.visible = true
        router.shortcutsHelpAvailable = true
        input.text = ""
        launcher.forceActiveFocus()
        verify(launcher.activeFocus)
    }

    function cleanup() {
        dialog.close()
    }

    function test_toggle_data() {
        return [
                    {
                        tag: "f1",
                        key: Qt.Key_F1,
                        modifiers: Qt.NoModifier
                    },
                    {
                        tag: "question-mark",
                        key: Qt.Key_Question,
                        modifiers: Qt.ShiftModifier
                    }
                ]
    }

    function test_toggle(data) {
        keyClick(data.key, data.modifiers)
        verify(dialog.opened)
        verify(findChild(dialog, "shortcutsHelpClose").activeFocus)
        keyClick(data.key, data.modifiers)
        verify(!dialog.opened)
        verify(launcher.activeFocus)
        compare(page.routedKeys, 0)
    }

    function test_escapeAndBack_data() {
        return [
                    {
                        tag: "escape",
                        key: Qt.Key_Escape
                    },
                    {
                        tag: "remote-back",
                        key: Qt.Key_Back
                    }
                ]
    }

    function test_escapeAndBack(data) {
        keyClick(Qt.Key_F1)
        verify(dialog.opened)
        keyClick(data.key)
        verify(!dialog.opened)
        verify(launcher.activeFocus)
        compare(page.backCalls, 0)
        compare(page.routedKeys, 0)
    }

    function test_repeatsAndDismissalStayInTheirGesture() {
        keyPress(Qt.Key_F1)
        verify(dialog.opened)
        const event = {
            key: Qt.Key_F1,
            text: "",
            modifiers: Qt.NoModifier,
            isAutoRepeat: true
        }
        verify(router.dispatch(event, "release"))
        verify(router.dispatch(event, "press"))
        keyRelease(Qt.Key_F1)
        verify(dialog.opened)

        keyPress(Qt.Key_Escape)
        verify(!dialog.opened)
        event.key = Qt.Key_Escape
        verify(router.dispatch(event, "release"))
        verify(router.dispatch(event, "press"))
        keyRelease(Qt.Key_Escape)
        verify(launcher.activeFocus)
        compare(page.backCalls, 0)
    }

    function test_textEntryKeepsQuestionMarkAndCaret() {
        input.forceActiveFocus()
        keyClick(Qt.Key_Question)
        compare(input.text, "?")
        verify(!dialog.opened)

        keyClick(Qt.Key_F1)
        verify(dialog.opened)
        keyClick(Qt.Key_Escape)
        verify(input.activeFocus)
        compare(input.cursorPosition, 1)
    }

    function test_disabledShortcutDoesNotOpen() {
        router.shortcutsHelpAvailable = false
        keyClick(Qt.Key_F1)
        verify(!dialog.opened)
        verify(launcher.activeFocus)
    }

    function test_narrowViewportScrollsAndCloseButtonWorks() {
        keyClick(Qt.Key_F1)
        const list = findChild(dialog, "shortcutsHelpList")
        tryVerify(() => list.contentHeight > list.height && list.height > 0, 1000,
        "Shortcut rows must overflow a usable viewport")
        compare(list.contentX, 0)
        compare(list.contentY, 0)
        keyClick(Qt.Key_Down)
        verify(list.contentY > 0)
        keyClick(Qt.Key_End)
        compare(list.contentY, list.contentHeight - list.height)
        // Late layout (font fallback, wrapping) must not strand End short of
        // the last row; simulate a viewport change after the key press.
        const laidOutHeight = list.height
        list.height = laidOutHeight - 40
        compare(list.contentY, list.contentHeight - list.height)
        list.height = laidOutHeight
        keyClick(Qt.Key_Home)
        compare(list.contentY, 0)

        keyClick(Qt.Key_Slash)
        compare(page.routedKeys, 0)
        mouseClick(findChild(dialog, "shortcutsHelpClose"))
        verify(!dialog.opened)
        verify(launcher.activeFocus)
    }

    function test_fallsBackWhenThePreviousFocusIsGone() {
        keyClick(Qt.Key_F1)
        launcher.visible = false
        keyClick(Qt.Key_Return)
        verify(!dialog.opened)
        verify(page.activeFocus)
    }

    function test_qmlExposesLocalizedGroupsAndBindings() {
        const groups = Shortcuts.groups()
        compare(groups.length, 4)
        compare(groups[0].title, "Global / Navigation")
        verify(groups[0].rows[0].keys.includes("F1"))
        verify(groups[0].rows[0].keys.includes("?"))
        compare(Shortcuts.action(Shortcuts.Playback, Qt.Key_S), Shortcuts.SubtitleMenu)
    }
}
