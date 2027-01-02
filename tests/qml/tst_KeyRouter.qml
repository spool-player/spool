import QtQuick
import QtTest
import "../../qml/primitives" as Primitives
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule

TestCase {
    id: testCase
    name: "KeyRouter"
    width: 400
    height: 300
    visible: true
    when: windowShown

    property int routeCalls: 0
    property int backCalls: 0
    property int activateCalls: 0
    property int finishOpeningCalls: 0
    property int typeAheadCalls: 0
    property int globalCalls: 0
    property int fallbackCalls: 0
    property string typeAheadText: ""
    property bool routeResult: true
    property bool typeAheadResult: true

    property bool lastRouteRepeat: false
    property string lastRoutePhase: ""
    property int lastRouteKey: 0
    Item {
        // Reproduces AppShell's route property, which previously shadowed the
        // router's unqualified route() helper at runtime.
        property string route: "home"

        Shell.KeyRouter {
            id: keyRouter
            activeTarget: target
        }

        // What a text row is to the router: the focused item, asking for
        // its activation on the key's release.
        Item {
            id: textRow
            readonly property bool activatesOnRelease: true
        }

        // A field that took focus along with its page: nothing to step out to.
        FocusScope {
            id: pageField
            property bool stepsOut: false
            property int asked: 0
            function releaseTextInput() {
                ++asked
                return stepsOut
            }

            Item {
                id: pageFieldInput
                focus: true
            }
        }

        QtObject {
            id: target
            property bool directionRelease: true
            property bool handlesBackspaceShortcut: false
            function unhandledKey(key, phase, repeat, modifiers, text) {
                ++testCase.fallbackCalls
                return true
            }

            function routeKey(key, phase, repeat) {
                ++testCase.routeCalls
                testCase.lastRouteKey = key
                testCase.lastRouteRepeat = repeat
                testCase.lastRoutePhase = phase
                return testCase.routeResult
            }

            function back() {
                ++testCase.backCalls
                return true
            }

            function activate() {
                ++testCase.activateCalls
            }

            function finishOpeningGesture() {
                ++testCase.finishOpeningCalls
            }

            function typeAhead(text) {
                ++testCase.typeAheadCalls
                testCase.typeAheadText = text
                return testCase.typeAheadResult
            }
        }
    }

    function init() {
        routeCalls = 0
        backCalls = 0
        activateCalls = 0
        finishOpeningCalls = 0
        typeAheadCalls = 0
        typeAheadText = ""
        globalCalls = 0
        fallbackCalls = 0
        routeResult = true
        typeAheadResult = true
        lastRouteRepeat = false
        lastRoutePhase = ""
        lastRouteKey = 0
        target.handlesBackspaceShortcut = false
        keyRouter.pressedDirectionKey = 0
        keyRouter.clearAccept()
        keyRouter.backClaimed = null
        keyRouter.backspaceBack = null
        keyRouter.typeAheadKey = 0
        keyRouter.textInputActive = false
        keyRouter.backspaceNavigatesInTextInput = false
        keyRouter.webOsScanCodes = false
        keyRouter.tvOsRemote = false
        keyRouter.activeTarget = target
        keyRouter.backHandler = null
        keyRouter.globalHandler = null
        keyRouter.platformSendsRepeats = false
        keyRouter.platformSilent = false
        keyRouter.platformMayPairHolds = true
        keyRouter.platformPairsHolds = false
        keyRouter.lastReleaseKey = 0
        keyRouter.lastReleaseAt = 0
        keyRouter.heldReleaseKey = 0
        keyRouter.stopSustaining()
        keyRouter.sustainedHoldProbeDelay = 700
        keyRouter.sustainedHoldInterval = 50
    }

    Component {
        id: menuComponent
        Primitives.MenuListView {
            width: 200
            height: 100
            model: 2
            delegate: Item {
                height: 40
            }
            onEdgeDown: visible = false
        }
    }

    function test_webOSMenuTapsAndHold() {
        keyRouter.platformMayPairHolds = false
        keyRouter.webOsScanCodes = true
        const menu = createTemporaryObject(menuComponent, testCase)
        keyRouter.activeTarget = menu
        tryVerify(() => menu.count === 2 && menu.currentItem)
        const event = {
            key: Qt.Key_Down,
            modifiers: Qt.NoModifier,
            isAutoRepeat: false
        }
        verify(keyRouter.dispatch(event, "press"))
        verify(keyRouter.dispatch(event, "press"))
        compare(menu.currentIndex, 1)
        verify(menu.visible, "a hold stops at the last row")
        verify(keyRouter.dispatch(event, "release"))
        verify(keyRouter.dispatch(event, "press"))
        verify(keyRouter.dispatch(event, "release"))
        verify(!menu.visible, "the next tap leaves the menu")
        verify(!keyRouter.platformPairsHolds)
    }

    function test_siriRemoteBackHandlesBothPhasesWithoutOpeningContextMenu() {
        keyRouter.tvOsRemote = true
        routeResult = false
        keyRouter.globalHandler = function (key, phase, repeat, modifiers) {
            compare(key, Qt.Key_Back)
            return false
        }
        const event = {
            "key": Qt.Key_Menu,
            "text": "",
            "modifiers": Qt.NoModifier,
            "isAutoRepeat": false
        }
        verify(keyRouter.dispatch(event, "press"))
        compare(backCalls, 1)
        verify(keyRouter.dispatch(event, "release"))
        compare(backCalls, 1)
        compare(fallbackCalls, 0)
    }

    function test_siriRemoteRootBackIsUnacceptedForSystemLauncher() {
        keyRouter.tvOsRemote = true
        keyRouter.activeTarget = null
        keyRouter.backHandler = function () {
            return false
        }
        const event = {
            "key": Qt.Key_Menu,
            "text": "",
            "modifiers": Qt.NoModifier,
            "isAutoRepeat": false
        }
        verify(!keyRouter.dispatch(event, "press"))
        // A new app target can appear before UIKit sends the release.
        keyRouter.activeTarget = target
        verify(!keyRouter.dispatch(event, "release"))
        compare(routeCalls, 0)
        compare(backCalls, 0)
    }

    function test_backHoldCannotDismissTheNextTarget() {
        let modalDismissals = 0
        keyRouter.activeTarget = {
            back: function () {
                ++modalDismissals
                keyRouter.activeTarget = target
                return true
            }
        }
        routeResult = false
        const event = {
            key: Qt.Key_Escape,
            text: "",
            modifiers: Qt.NoModifier,
            isAutoRepeat: false
        }
        verify(keyRouter.dispatch(event, "press"))
        compare(modalDismissals, 1)

        event.isAutoRepeat = true
        verify(keyRouter.dispatch(event, "release"))
        verify(keyRouter.dispatch(event, "press"))
        compare(routeCalls, 0)
        compare(backCalls, 0)

        event.isAutoRepeat = false
        verify(keyRouter.dispatch(event, "release"))
        compare(backCalls, 0)
        verify(keyRouter.dispatch(event, "press"))
        compare(backCalls, 1)
        verify(keyRouter.dispatch(event, "release"))
    }

    function test_unflaggedBackPressRetainsOwnershipAfterTargetDisappears() {
        let dismissals = 0
        keyRouter.activeTarget = {
            back: function () {
                ++dismissals
                keyRouter.activeTarget = target
                return true
            }
        }
        routeResult = false
        verify(keyRouter.routeBack("press", false))
        verify(keyRouter.routeBack("press", false))
        compare(dismissals, 1)
        compare(backCalls, 0)
        verify(keyRouter.routeBack("release", false))
        verify(keyRouter.routeBack("press", false))
        compare(backCalls, 1)
        verify(keyRouter.routeBack("release", false))
    }

    function test_webOSBackClicksWithUnrecognizedReleases() {
        keyRouter.webOsScanCodes = true
        routeResult = false
        const press = {
            key: Qt.Key_Back,
            text: "",
            modifiers: Qt.NoModifier,
            isAutoRepeat: false
        }
        const release = {
            key: 0,
            nativeScanCode: 166,
            nativeVirtualKey: 0,
            text: "",
            modifiers: Qt.NoModifier,
            isAutoRepeat: false
        }
        compare(keyRouter.normalizedKey(release), 0)
        for (let click = 1; click <= 2; ++click) {
            verify(keyRouter.dispatch(press, "press"))
            compare(backCalls, click)
            verify(keyRouter.dispatch(release, "release"))
            compare(backCalls, click)
        }
    }

    function test_directionUsesRouterHelper() {
        verify(keyRouter.deliver(target, Qt.Key_Right, "press", false))
        compare(routeCalls, 1)
    }

    function test_fallbackOnlyReceivesUnhandledKeysOutsideTextEntry() {
        typeAheadResult = false
        const event = {
            "key": Qt.Key_J,
            "text": "j",
            "modifiers": Qt.NoModifier,
            "nativeScanCode": 0,
            "isAutoRepeat": false
        }
        verify(keyRouter.dispatchNormalized(event, Qt.Key_J, "press", false))
        compare(fallbackCalls, 0)
        routeResult = false
        verify(keyRouter.dispatchNormalized(event, Qt.Key_J, "press", false))
        compare(fallbackCalls, 1)
        keyRouter.textInputActive = true
        verify(!keyRouter.dispatchNormalized(event, Qt.Key_J, "press", false))
        compare(fallbackCalls, 1)
    }

    function test_unmarkedPressWhilePhysicallyDownBecomesRepeat() {
        verify(keyRouter.routeDirection(Qt.Key_Down, "press", false, Qt.NoModifier))
        compare(lastRouteRepeat, false)
        verify(keyRouter.routeDirection(Qt.Key_Down, "press", false, Qt.NoModifier))
        compare(lastRouteRepeat, true)
        compare(keyRouter.pressedDirectionKey, Qt.Key_Down)
        verify(keyRouter.routeDirection(Qt.Key_Down, "release", false, Qt.NoModifier))
        compare(keyRouter.pressedDirectionKey, 0)
    }

    function test_tenRapidClicksRemainIndependent() {
        for (let click = 0; click < 10; ++click) {
            verify(keyRouter.routeDirection(Qt.Key_Down, "press", false, Qt.NoModifier))
            compare(lastRouteRepeat, false)
            verify(keyRouter.routeDirection(Qt.Key_Down, "release", false, Qt.NoModifier))
            compare(lastRoutePhase, "release")
            compare(keyRouter.pressedDirectionKey, 0)
        }
    }

    function test_webOSScanOnlyDirectionReleaseStopsPhysicalHold() {
        keyRouter.webOsScanCodes = true
        verify(keyRouter.routeDirection(Qt.Key_Down, "press", false, Qt.NoModifier))
        verify(keyRouter.routeDirection(Qt.Key_Down, "press", false, Qt.NoModifier))
        compare(lastRouteRepeat, true)
        const releaseKey = keyRouter.normalizedKey({
                                                       "key": 0,
                                                       "nativeScanCode": 116,
                                                       "nativeVirtualKey": 0
                                                   })
        compare(releaseKey, Qt.Key_Down)
        verify(keyRouter.routeDirection(releaseKey, "release", false, Qt.NoModifier))
        compare(lastRoutePhase, "release")
        compare(lastRouteRepeat, false)
        compare(keyRouter.pressedDirectionKey, 0)
    }

    function test_webOSMissingReleaseDoesNotInventDirectionalRepeats() {
        keyRouter.webOsScanCodes = true
        keyRouter.sustainedHoldProbeDelay = 20
        keyRouter.sustainedHoldInterval = 10
        const event = {
            key: Qt.Key_Right,
            text: "",
            modifiers: Qt.NoModifier,
            isAutoRepeat: false
        }
        verify(keyRouter.dispatch(event, "press"))
        compare(routeCalls, 1)
        wait(80)
        compare(routeCalls, 1, "webOS already supplies repeats; a missing release is not a hold")
        verify(keyRouter.dispatch(event, "release"))
    }

    function test_directionDoesNotResumeAfterTargetChanges() {
        keyRouter.sustainedHoldProbeDelay = 20
        keyRouter.sustainedHoldInterval = 10
        const event = {
            key: Qt.Key_Right,
            text: "",
            modifiers: Qt.NoModifier,
            isAutoRepeat: false
        }
        verify(keyRouter.dispatch(event, "press"))
        compare(routeCalls, 1)
        keyRouter.activeTarget = null
        keyRouter.activeTarget = target
        wait(80)
        compare(routeCalls, 1, "changing input owners retires the previous directional gesture")
        verify(keyRouter.dispatch(event, "release"))
    }

    function test_backFallsThroughToTarget() {
        routeResult = false
        verify(keyRouter.routeBack("press", false))
        compare(routeCalls, 1)
        compare(backCalls, 1)
        verify(keyRouter.routeBack("release", false))
    }

    function test_releaseOnlyBackFallsThroughToTarget() {
        routeResult = false
        verify(keyRouter.routeBack("release", false))
        compare(routeCalls, 1)
        compare(backCalls, 1)
    }

    // A dialog in this window got the press and closed on it.
    function test_theReleaseOfADialogsBackIsNotOurs() {
        routeResult = false
        keyRouter.forceActiveFocus()
        textRow.forceActiveFocus()
        compare(keyRouter.activeFocus, false)
        keyPress(Qt.Key_Escape)
        keyRouter.forceActiveFocus()
        keyRelease(Qt.Key_Escape)
        compare(backCalls, 0)
        keyClick(Qt.Key_Escape)
        compare(backCalls, 1, "the next one is")
    }

    // Held keys repeat, and others may go down and up meanwhile.
    function test_aHeldBackThatClosedADialogIsNotOurs() {
        routeResult = false
        keyRouter.forceActiveFocus()
        textRow.forceActiveFocus()
        keyPress(Qt.Key_Escape)
        keyRouter.forceActiveFocus()
        const repeat = {
            key: Qt.Key_Escape,
            modifiers: Qt.NoModifier,
            text: "",
            isAutoRepeat: true
        }
        keyRouter.dispatch(repeat, "release")
        keyRouter.dispatch(repeat, "press")
        keyClick(Qt.Key_Shift)
        keyRelease(Qt.Key_Escape)
        compare(backCalls, 0)
        keyClick(Qt.Key_Escape)
        compare(backCalls, 1)
    }

    // The dialog had the release, and was closed with the pointer.
    function test_aBackReleasedInADialogIsOver() {
        routeResult = false
        keyRouter.forceActiveFocus()
        keyPress(Qt.Key_Escape)
        compare(backCalls, 1)
        textRow.forceActiveFocus()
        keyRelease(Qt.Key_Escape)
        keyRouter.forceActiveFocus()
        keyClick(Qt.Key_Escape)
        compare(backCalls, 2)
    }

    // No dialog of ours opens on webOS, whose remotes may send a release alone.
    function test_focusThatWasAwayCostsNoReleaseOnlyBack() {
        routeResult = false
        keyRouter.webOsScanCodes = true
        keyRouter.forceActiveFocus()
        textRow.forceActiveFocus()
        keyRouter.forceActiveFocus()
        keyRelease(Qt.Key_Back)
        compare(backCalls, 1)
    }

    function test_aHeldOkEndsWithItsControlAndItsKey() {
        textRow.forceActiveFocus()
        keyRouter.pressAccept(Qt.Key_Return, false)
        keyRouter.releaseAccept(Qt.Key_Space, false)
        compare(activateCalls, 0, "another key came up")
        keyRouter.releaseAccept(Qt.Key_Return, false)
        compare(activateCalls, 1)
        keyRouter.pressAccept(Qt.Key_Return, false)
        pageFieldInput.forceActiveFocus()
        keyRouter.releaseAccept(Qt.Key_Return, false)
        compare(activateCalls, 1, "the focus went elsewhere")
    }

    // OK opened a dialog, which had the release: the next OK is a new one.
    function test_acceptThatOpensADialogDoesNotSwallowTheNextOne() {
        typeAheadResult = false
        keyRouter.forceActiveFocus()
        keyPress(Qt.Key_Return)
        compare(activateCalls, 1)
        textRow.forceActiveFocus()
        keyRelease(Qt.Key_Return)
        keyRouter.forceActiveFocus()
        keyClick(Qt.Key_Return)
        compare(activateCalls, 2)
    }

    function test_backspaceNavigatesOnWebOSWithTextInput() {
        keyRouter.textInputActive = true
        keyRouter.backspaceNavigatesInTextInput = true

        verify(keyRouter.backspaceNavigates())
    }

    function test_backspaceStaysInDesktopTextInput() {
        keyRouter.textInputActive = true
        target.handlesBackspaceShortcut = true

        verify(!keyRouter.backspaceNavigates())
        verify(!keyRouter.dispatch(backspaceEvent(), "press"))
        compare(routeCalls, 0)
    }

    function backspaceEvent() {
        return {
            "key": Qt.Key_Backspace,
            "text": "",
            "modifiers": Qt.NoModifier,
            "isAutoRepeat": false
        }
    }

    function test_backspaceShortcutUsesTheUnnormalizedKeyInPlayback() {
        target.handlesBackspaceShortcut = true
        verify(keyRouter.dispatch(backspaceEvent(), "press"))
        verify(keyRouter.dispatch(backspaceEvent(), "release"))
        compare(lastRouteKey, Qt.Key_Backspace)
        compare(routeCalls, 2)
        compare(backCalls, 0)
    }

    function test_backspaceReleaseKeepsTheMeaningOfItsPress() {
        // Backspace closes a playback menu as Back; the speed shortcut it
        // re-enables must not take the release and strand the Back claim.
        routeResult = false
        verify(keyRouter.dispatch(backspaceEvent(), "press"))
        compare(backCalls, 1)
        target.handlesBackspaceShortcut = true
        verify(keyRouter.dispatch(backspaceEvent(), "release"))
        compare(lastRouteKey, Qt.Key_Back)
        verify(keyRouter.dispatch({
                                      "key": Qt.Key_Escape,
                                      "text": "",
                                      "modifiers": Qt.NoModifier,
                                      "isAutoRepeat": false
                                  }, "press"))
        compare(backCalls, 2)
    }

    function test_backspaceStillNavigatesWithoutAPlaybackShortcut() {
        routeResult = false
        verify(keyRouter.dispatch(backspaceEvent(), "press"))
        verify(keyRouter.dispatch(backspaceEvent(), "release"))
        compare(lastRouteKey, Qt.Key_Back)
        compare(backCalls, 1)
    }

    function test_webOSColorScansNormalizeAsQtColorKeys() {
        keyRouter.webOsScanCodes = true
        const scans = [406, 407, 408, 409]
        const keys = [Qt.Key_Red, Qt.Key_Green, Qt.Key_Yellow, Qt.Key_Blue]
        for (let index = 0; index < scans.length; ++index)
            compare(keyRouter.normalizedKey({
                                                "key": 0,
                                                "nativeScanCode": scans[index],
                                                "nativeVirtualKey": 0
                                            }), keys[index])
    }

    function test_acceptWithoutLongPressActivatesOnPress() {
        verify(keyRouter.pressAccept(Qt.Key_Return, false))
        compare(activateCalls, 1)
        verify(keyRouter.releaseAccept(Qt.Key_Return, false))
        compare(activateCalls, 1)
    }

    function test_acceptThatOpensATextFieldDoesNotSwallowTheNextOne() {
        const accept = {
            key: Qt.Key_Return,
            modifiers: Qt.NoModifier,
            text: ""
        }
        verify(keyRouter.dispatch(accept, "press"))
        compare(activateCalls, 1)
        keyRouter.textInputActive = true
        keyRouter.dispatch(accept, "release")
        keyRouter.textInputActive = false
        verify(keyRouter.dispatch(accept, "press"))
        compare(activateCalls, 2)
    }

    function test_acceptOnARowThatOpensAKeyboardWaitsForRelease() {
        textRow.forceActiveFocus()
        compare(keyRouter.Window.activeFocusItem, textRow)
        verify(keyRouter.pressAccept(Qt.Key_Return, false))
        compare(activateCalls, 0)
        verify(keyRouter.releaseAccept(Qt.Key_Return, false))
        compare(activateCalls, 1)
        textRow.focus = false
    }

    function test_remoteSelectRemainsImmediate_data() {
        return [
                    {
                        tag: "rapid-select",
                        directionHoldFirst: false,
                        selections: 2
                    },
                    {
                        tag: "select-after-direction-hold",
                        directionHoldFirst: true,
                        selections: 1
                    }
                ]
    }

    function test_remoteSelectRemainsImmediate(data) {
        let activated = 0
        keyRouter.activeTarget = {
            routeKey: function () {
                return false
            },
            longPress: function () {
                return false
            },
            activate: function () {
                ++activated
            }
        }
        const event = {
            key: Qt.Key_Down,
            text: "",
            modifiers: Qt.NoModifier,
            isAutoRepeat: false
        }
        if (data.directionHoldFirst) {
            keyRouter.dispatch(event, "press")
            keyRouter.dispatch(event, "release")
            keyRouter.dispatch(event, "press")
            keyRouter.dispatch(event, "release")
        }
        event.key = Qt.Key_Return
        for (let selection = 0; selection < data.selections; ++selection) {
            verify(keyRouter.dispatch(event, "press"))
            compare(activated, selection)
            verify(keyRouter.dispatch(event, "release"))
            compare(activated, selection + 1)
        }
    }

    function test_holdCannotOpenReplacement() {
        let opened = false
        const page = {
            activationKey: "first",
            longPress: () => {
                opened = true
                return true
            },
            activate: () => ++activateCalls
        }
        keyRouter.activeTarget = page
        keyRouter.longPressInterval = 10
        keyRouter.pressAccept(Qt.Key_Return, false)
        page.activationKey = "second"
        wait(100)
        keyRouter.releaseAccept(Qt.Key_Return, false)
        keyRouter.longPressInterval = 520
        verify(!opened)
        compare(activateCalls, 0)
    }

    function test_longPressReleaseFinishesOpeningGesture() {
        verify(keyRouter.pressAccept(Qt.Key_Return, false))
        keyRouter.longPressHandled = true
        verify(keyRouter.releaseAccept(Qt.Key_Return, false))
        compare(activateCalls, 1)
        compare(finishOpeningCalls, 1)
    }

    function test_printableKeyRoutesToTypeAheadWithoutTextInput() {
        const event = {
            "key": Qt.Key_A,
            "text": "a",
            "modifiers": Qt.NoModifier,
            "isAutoRepeat": false,
            "nativeScanCode": 0,
            "nativeVirtualKey": 0
        }
        verify(keyRouter.routeTypeAhead(event, Qt.Key_A, "press"))
        compare(typeAheadCalls, 1)
        compare(typeAheadText, "a")
        compare(keyRouter.typeAheadKey, Qt.Key_A)
        verify(keyRouter.routeTypeAhead(event, Qt.Key_A, "release"))
        compare(keyRouter.typeAheadKey, 0)
        compare(routeCalls, 0)
    }

    function test_typeAheadDoesNotStealModifiedOrTextInputKeys() {
        const event = {
            "key": Qt.Key_A,
            "text": "a",
            "modifiers": Qt.ControlModifier,
            "isAutoRepeat": false,
            "nativeScanCode": 0,
            "nativeVirtualKey": 0
        }
        verify(!keyRouter.routeTypeAhead(event, Qt.Key_A, "press"))
        compare(typeAheadCalls, 0)

        keyRouter.textInputActive = true
        event.modifiers = Qt.NoModifier
        verify(!keyRouter.routeTypeAhead(event, Qt.Key_A, "press"))
        compare(typeAheadCalls, 0)
    }

    function test_modifiedGlobalShortcutPrecedesTextInputAndTarget() {
        keyRouter.textInputActive = true
        keyRouter.globalHandler = function (key, phase, repeat, modifiers) {
            ++globalCalls
            compare(key, Qt.Key_Plus)
            compare(phase, "press")
            compare(repeat, false)
            verify(modifiers & Qt.ControlModifier)
            return true
        }
        const event = {
            "key": Qt.Key_Plus,
            "text": "+",
            "modifiers": Qt.ControlModifier,
            "isAutoRepeat": false,
            "nativeScanCode": 0,
            "nativeVirtualKey": 0
        }

        verify(keyRouter.dispatchNormalized(event, Qt.Key_Plus, "press", false))
        compare(globalCalls, 1)
        compare(routeCalls, 0)
    }

    function test_heldDirectionRepeatsWhereThePlatformSendsNoRepeat() {
        keyRouter.routeDirection(Qt.Key_Down, "press", false, Qt.NoModifier)
        compare(routeCalls, 1)
        compare(lastRouteRepeat, false)
        compare(keyRouter.sustainedKey, Qt.Key_Down)

        // The stand-in cadence, which the view sees as ordinary auto-repeat.
        keyRouter.emitSustainedRepeat()
        compare(routeCalls, 2)
        compare(lastRouteRepeat, true)
        keyRouter.emitSustainedRepeat()
        compare(routeCalls, 3)
        compare(lastRouteRepeat, true)

        keyRouter.routeDirection(Qt.Key_Down, "release", false, Qt.NoModifier)
        compare(keyRouter.sustainedKey, 0)
        keyRouter.emitSustainedRepeat()
        compare(routeCalls, 4)
        // Having held once with nothing heard from the platform, the next hold
        // need not wait out the probe.
        verify(keyRouter.platformSilent)
    }

    function test_platformRepeatSilencesTheStandIn() {
        keyRouter.routeDirection(Qt.Key_Down, "press", false, Qt.NoModifier)
        compare(keyRouter.sustainedKey, Qt.Key_Down)
        keyRouter.routeDirection(Qt.Key_Down, "press", true, Qt.NoModifier)
        verify(keyRouter.platformSendsRepeats)
        compare(keyRouter.sustainedKey, 0)

        // And never speaks again, even for a fresh press.
        keyRouter.routeDirection(Qt.Key_Down, "release", false, Qt.NoModifier)
        keyRouter.routeDirection(Qt.Key_Down, "press", false, Qt.NoModifier)
        compare(keyRouter.sustainedKey, 0)
    }

    function test_autoRepeatReleaseDoesNotEndTheHold() {
        keyRouter.routeDirection(Qt.Key_Right, "press", false, Qt.NoModifier)
        keyRouter.routeDirection(Qt.Key_Right, "release", true, Qt.NoModifier)
        compare(keyRouter.sustainedKey, Qt.Key_Right)
        keyRouter.routeDirection(Qt.Key_Right, "release", false, Qt.NoModifier)
        compare(keyRouter.sustainedKey, 0)
    }

    function test_aHoldThatOutlastsTheLimitStops() {
        keyRouter.routeDirection(Qt.Key_Up, "press", false, Qt.NoModifier)
        keyRouter.sustainedStartedAt = Date.now() - keyRouter.sustainedHoldLimit - 1
        const before = routeCalls
        keyRouter.emitSustainedRepeat()
        compare(routeCalls, before)
        compare(keyRouter.sustainedKey, 0)
    }

    function test_aPressRightAfterItsOwnReleaseIsStillTheSameHold() {
        keyRouter.noteRelease(Qt.Key_Down)
        verify(keyRouter.pressContinuesHold(Qt.Key_Down))
        // And having been caught once, the platform is not given the benefit
        // of the doubt again: every later release is held back.
        verify(keyRouter.platformPairsHolds)
    }

    function test_aPressLongAfterItsReleaseIsANewPress() {
        keyRouter.noteRelease(Qt.Key_Down)
        keyRouter.lastReleaseAt = Date.now() - keyRouter.releaseGrace - 1
        verify(!keyRouter.pressContinuesHold(Qt.Key_Down))
        verify(!keyRouter.platformPairsHolds)
    }

    // Only the platform that speaks this dialect is listened to for it.
    function test_aPlatformThatNeverPairsHoldsIsNotSecondGuessed() {
        keyRouter.platformMayPairHolds = false
        keyRouter.noteRelease(Qt.Key_Down)
        verify(!keyRouter.pressContinuesHold(Qt.Key_Down))
        verify(!keyRouter.platformPairsHolds)
    }

    // A hold on this remote arrives too slowly and too unevenly to keep a view
    // watchdog fed, so the cadence between its presses is driven here.
    function test_aPairedHoldIsDrivenAtTheStandInCadence() {
        keyRouter.platformPairsHolds = true
        keyRouter.routeDirection(Qt.Key_Down, "press", false, Qt.NoModifier)
        keyRouter.routeDirection(Qt.Key_Down, "press", false, Qt.NoModifier)
        compare(keyRouter.sustainedKey, Qt.Key_Down)
        verify(keyRouter.sustainedRepeating)
        // And the platform is never mistaken for one that repeats on its own,
        // which would stand the cadence down for the rest of the session.
        verify(!keyRouter.platformSendsRepeats)

        const before = routeCalls
        keyRouter.emitSustainedRepeat()
        compare(routeCalls, before + 1)
        compare(lastRouteRepeat, true)

        keyRouter.routeDirection(Qt.Key_Down, "release", false, Qt.NoModifier)
        compare(keyRouter.sustainedKey, 0)
    }

    function test_aDifferentKeyIsNotTheSameHold() {
        keyRouter.noteRelease(Qt.Key_Down)
        verify(!keyRouter.pressContinuesHold(Qt.Key_Up))
        verify(!keyRouter.platformPairsHolds)
    }

    function test_aHeldBackReleaseIsCancelledByThePressThatFollowsIt() {
        keyRouter.platformPairsHolds = true
        keyRouter.heldReleaseKey = Qt.Key_Right
        verify(keyRouter.pressContinuesHold(Qt.Key_Right))
        compare(keyRouter.heldReleaseKey, 0)
    }

    Component {
        id: pointerScrollFixture
        Shell.KeyRouter {
            id: host
            width: 320
            height: 200
            focus: true
            trackDesktopPointer: true
            property alias list: listView
            activeTarget: listTarget
            QtObject {
                id: listTarget
                function routeKey(key, phase, repeat) {
                    if (phase === "press" && key === Qt.Key_Down) {
                        listView.currentIndex = Math.min(listView.count - 1, listView.currentIndex + 1)
                        listView.contentY += 40
                        return true
                    }
                    return false
                }
            }
            ListView {
                id: listView
                anchors.fill: parent
                model: 20
                clip: true
                delegate: Rectangle {
                    required property int index
                    width: listView.width
                    height: 40
                    color: hover.hovered ? "blue" : "black"
                    HoverHandler {
                        id: hover
                    }
                }
            }
        }
    }

    function test_scrollingListUnderStationaryPointerKeepsPointerInactive() {
        const prevPointer = ThemeModule.Metrics.pointerActive
        const prevCoarse = ThemeModule.Metrics.coarsePointer
        const prevKeyboard = ThemeModule.Metrics.keyboardFocusActive
        try {
            ThemeModule.Metrics.pointerActive = false
            const host = createTemporaryObject(pointerScrollFixture, testCase)
            verify(host)
            host.forceActiveFocus()
            verify(waitForRendering(host))
            mouseMove(host, 120, 80)
            tryCompare(ThemeModule.Metrics, "pointerActive", true)
            keyClick(Qt.Key_Down)
            verify(waitForRendering(host))
            keyClick(Qt.Key_Down)
            verify(waitForRendering(host))
            verify(host.list.contentY > 0)
            // Qt delivers a hover event at the same scene position when the scene
            // moves beneath a stationary pointer; that must not re-enable pointerActive.
            mouseMove(host, 120, 80)
            compare(ThemeModule.Metrics.pointerActive, false)
            // Moving the mouse to a new scene position turns pointerActive back on.
            mouseMove(host, 140, 80)
            tryCompare(ThemeModule.Metrics, "pointerActive", true)
        } finally {
            ThemeModule.Metrics.pointerActive = prevPointer
            ThemeModule.Metrics.coarsePointer = prevCoarse
            ThemeModule.Metrics.keyboardFocusActive = prevKeyboard
        }
    }

    // Asking every parent of the field once reached the router itself, which
    // asked them all again until the stack ran out. Android then put the whole
    // app away for a Back that should have left the search page.
    function test_steppingOutOfAFieldEndsAtTheRouter() {
        pageFieldInput.forceActiveFocus()
        tryVerify(() => pageFieldInput.activeFocus)
        pageField.asked = 0
        pageField.stepsOut = false
        compare(keyRouter.releaseTextInput(), false)
        compare(pageField.asked, 1)
        pageField.stepsOut = true
        compare(keyRouter.releaseTextInput(), true)
        compare(pageField.asked, 2)
        keyRouter.forceActiveFocus()
    }

    // Back on a handset is a swipe from the edge. It must not ring the page
    // it returns to as though a keyboard had been picked up; any other key is
    // one.
    function test_handsetBackIsNotAKeyboard() {
        const metrics = ThemeModule.Metrics
        const previousCoarse = metrics.coarsePointer
        const previousKeyboard = metrics.keyboardFocusActive
        const press = key => keyRouter.dispatch({
                                                    "key": key,
                                                    "text": "",
                                                    "modifiers": Qt.NoModifier,
                                                    "isAutoRepeat": false
                                                }, "press")
        routeResult = false
        try {
            metrics.coarsePointer = true
            metrics.keyboardFocusActive = false
            verify(press(Qt.Key_Back))
            compare(backCalls, 1)
            compare(metrics.keyboardFocusActive, false)
            press(Qt.Key_Down)
            compare(metrics.keyboardFocusActive, true)
            metrics.coarsePointer = false
            metrics.keyboardFocusActive = false
            press(Qt.Key_Back)
            compare(metrics.keyboardFocusActive, true, "a remote's Back is a key like any other")
        } finally {
            metrics.coarsePointer = previousCoarse
            metrics.keyboardFocusActive = previousKeyboard
        }
    }
}
