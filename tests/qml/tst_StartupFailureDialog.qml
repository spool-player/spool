import QtQuick
import QtTest
import Spool as AppUi
import "../../qml/shell" as Shell

TestCase {
    id: testCase
    name: "StartupFailureDialog"
    width: 1280
    height: 720
    visible: true
    when: windowShown

    property int acceptedCalls: 0
    property int dismissedCalls: 0
    property int fallbackCalls: 0

    Shell.KeyRouter {
        id: keyRouter
        activeTarget: failureDialog
        backHandler: function () {
            ++testCase.fallbackCalls
            return true
        }
    }

    AppUi.ConfirmationDialog {
        id: failureDialog
        title: "Unable to start Spool"
        message: "Could not open the application database"
        confirmText: "Quit"
        cancelText: ""
        focusConfirm: true
        onAccepted: ++testCase.acceptedCalls
        onDismissed: ++testCase.dismissedCalls
    }

    function init() {
        acceptedCalls = 0
        dismissedCalls = 0
        fallbackCalls = 0
        wait(0)
    }

    function test_singleQuitButtonFocusAndActions() {
        compare(failureDialog.buttons.length, 1)
        verify(failureDialog.buttons[0].activeFocus)

        verify(failureDialog.routeKey(Qt.Key_Left, "press", false))
        verify(failureDialog.buttons[0].activeFocus)
        verify(failureDialog.routeKey(Qt.Key_Right, "press", false))
        verify(failureDialog.buttons[0].activeFocus)

        failureDialog.activate()
        compare(acceptedCalls, 1)
        compare(dismissedCalls, 0)

        verify(keyRouter.dispatch({
                                      key: Qt.Key_Back,
                                      text: "",
                                      modifiers: Qt.NoModifier,
                                      isAutoRepeat: false
                                  }, "press"))
        verify(keyRouter.dispatch({
                                      key: Qt.Key_Back,
                                      text: "",
                                      modifiers: Qt.NoModifier,
                                      isAutoRepeat: false
                                  }, "release"))
        compare(dismissedCalls, 1)
        compare(fallbackCalls, 0)
    }
}
