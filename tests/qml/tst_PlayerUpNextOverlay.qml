import QtQuick
import QtTest
import "../../qml/pages" as Pages

TestCase {
    id: testCase

    name: "PlayerUpNextOverlay"
    when: windowShown
    visible: true
    width: 640
    height: 360

    Component {
        id: cardComponent

        Pages.PlayerUpNextOverlay {
            episodeTitle: "The Crossing"
            episodeCode: "S02E03"
            artworkUrl: Qt.resolvedUrl("../../app/icons/png/spool/64.png").toString()
            remainingSeconds: 10
            progress: 0
            hasCredits: true
            navigationFocused: true
        }
    }

    function init() {
        failOnWarning(/.*/)
    }

    function test_metadataCountdownAndVisibility() {
        const card = createTemporaryObject(cardComponent, testCase)
        verify(card)
        verify(card.visible)
        compare(findChild(card, "upNextTitle").text, "The Crossing")
        compare(findChild(card, "upNextEpisodeCode").text, "S02E03")
        tryCompare(findChild(card, "upNextArtwork"), "artworkReady", true)
        verify(!findChild(card, "upNextArtwork").showingFallback)
        compare(findChild(card, "upNextTime").text, "In 10 s")
        card.remainingSeconds = 4
        card.progress = 0.6
        compare(findChild(card, "upNextTime").text, "In 4 s")
        const bar = findChild(card, "upNextProgress")
        tryVerify(() => bar.parent.width > 0)
        compare(bar.width, bar.parent.width * 0.6)
        card.remainingSeconds = 0
        verify(!card.visible)
        verify(!card.enabled)
    }

    function test_missingArtworkAndEpisodeCode() {
        const card = createTemporaryObject(cardComponent, testCase, {
                                               artworkUrl: "",
                                               episodeCode: ""
                                           })
        verify(card)
        verify(card.visible)
        verify(findChild(card, "upNextArtwork").showingFallback)
        verify(!findChild(card, "upNextEpisodeCode").visible)
        compare(findChild(card, "upNextTitle").text, "The Crossing")
        verify(findChild(card, "upNextPlayNow").enabled)
    }

    function test_pointerActions() {
        const card = createTemporaryObject(cardComponent, testCase)
        verify(card)
        const play = createTemporaryObject(signalSpy, testCase, {
                                               target: card,
                                               signalName: "playNowRequested"
                                           })
        const credits = createTemporaryObject(signalSpy, testCase, {
                                                  target: card,
                                                  signalName: "watchCreditsRequested"
                                              })
        const dismiss = createTemporaryObject(signalSpy, testCase, {
                                                  target: card,
                                                  signalName: "dismissed"
                                              })
        const names = ["upNextPlayNow", "upNextWatchCredits"]
        for (const name of names) {
            const button = findChild(card, name)
            tryVerify(() => button.width > 0 && button.height > 0)
            mouseClick(button, button.width / 2, button.height / 2)
        }
        const touchButton = findChild(card, "upNextDismiss")
        const touch = touchEvent(touchButton)
        touch.press(0, touchButton, touchButton.width / 2, touchButton.height / 2).commit()
        touch.release(0, touchButton, touchButton.width / 2, touchButton.height / 2).commit()
        compare(play.count, 1)
        compare(credits.count, 1)
        compare(dismiss.count, 1)
    }

    function test_remoteAndKeyboardNavigation() {
        const card = createTemporaryObject(cardComponent, testCase)
        verify(card)
        const credits = createTemporaryObject(signalSpy, testCase, {
                                                  target: card,
                                                  signalName: "watchCreditsRequested"
                                              })
        const dismiss = createTemporaryObject(signalSpy, testCase, {
                                                  target: card,
                                                  signalName: "dismissed"
                                              })
        verify(findChild(card, "upNextPlayNow").selected)
        verify(card.routeKey(Qt.Key_Right, "press", false))
        compare(card.actionIndex, 0)
        verify(card.routeKey(Qt.Key_Right, "release", false))
        verify(findChild(card, "upNextWatchCredits").selected)
        card.activate()
        compare(credits.count, 1)
        verify(card.routeKey(Qt.Key_Tab, "release", false))
        verify(findChild(card, "upNextDismiss").selected)
        card.activate()
        compare(dismiss.count, 1)

        card.width = 290
        verify(card.stacked)
        verify(!card.routeKey(Qt.Key_Down, "release", false))
        verify(card.routeKey(Qt.Key_Up, "release", false))
        compare(card.actionIndex, 1)
        card.remainingSeconds = 0
        compare(card.actionIndex, 0)
        verify(!card.routeKey(Qt.Key_Tab, "release", false))
    }

    function test_findSomethingElse_data() {
        return [
                    {
                        tag: "row",
                        width: 412
                    },
                    {
                        tag: "stacked",
                        width: 290
                    }
                ]
    }

    function test_findSomethingElse(data) {
        const card = createTemporaryObject(cardComponent, testCase)
        const button = findChild(card, "upNextBrowse")
        verify(!button.visible)
        card.canBrowse = true
        card.width = data.width
        verify(waitForPolish(card.Window.window))
        verify(button.visible && button.width > 0)
        const browse = createTemporaryObject(signalSpy, testCase, {
                                                 target: card,
                                                 signalName: "browseRequested"
                                             })
        mouseClick(button)
        compare(browse.count, 1)
        compare(card.stacked, data.tag === "stacked")
        for (let i = 0; i < (card.stacked ? 3 : 1); ++i)
            verify(card.routeKey(Qt.Key_Down, "release", false))
        verify(button.selected)
        card.activate()
        compare(browse.count, 2)
        verify(!card.routeKey(Qt.Key_Down, "release", false), "Down again leaves the card")
        verify(card.routeKey(Qt.Key_Up, "release", false))
        verify(!button.selected)
        card.actionIndex = 3
        card.canBrowse = false
        compare(card.actionIndex, 0)
    }

    function test_withoutCreditsOffersTwoActions() {
        const card = createTemporaryObject(cardComponent, testCase, {
                                               hasCredits: false
                                           })
        verify(card)
        const button = findChild(card, "upNextWatchCredits")
        verify(!button.visible)
        verify(card.routeKey(Qt.Key_Right, "release", false))
        verify(findChild(card, "upNextDismiss").selected)
        verify(card.routeKey(Qt.Key_Left, "release", false))
        verify(findChild(card, "upNextPlayNow").selected)
        verify(card.routeKey(Qt.Key_Backtab, "release", false))
        verify(findChild(card, "upNextDismiss").selected)
        verify(card.routeKey(Qt.Key_Tab, "release", false))
        verify(findChild(card, "upNextPlayNow").selected)

        card.hasCredits = true
        verify(button.visible)
        verify(card.routeKey(Qt.Key_Right, "release", false))
        verify(button.selected)
        card.hasCredits = false
        verify(findChild(card, "upNextPlayNow").selected)
    }

    Component {
        id: signalSpy
        SignalSpy {}
    }
}
