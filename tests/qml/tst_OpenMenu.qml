import QtQuick
import QtTest
import Spool
import "../../qml/shell" as Shell
import "ScreenshotUtils.js" as Screenshots

TestCase {
    id: testCase
    name: "OpenMenu"
    width: 1920
    height: 1080
    visible: true
    when: windowShown
    property var savedPlatform: ({})

    Item {
        id: page
        width: 1280
        height: 800

        Rectangle {
            anchors.fill: parent
            color: Theme.bgPage
        }

        Rectangle {
            id: entry
            x: parent.width - width - 20
            y: 12
            width: 120
            height: 44
        }

        Shell.KeyRouter {
            id: router
            anchors.fill: parent
            activeTarget: menu
            textInputActive: InputKeys.isTextInputItem(testCase.Window.window ? testCase.Window.window.activeFocusItem :
                                                                                null)

            Shell.OpenMenu {
                id: menu
                anchorItem: entry
            }
        }
    }

    TextInput {
        id: clipboard
    }

    SignalSpy {
        id: links
        target: menu
        signalName: "linkRequested"
    }

    SignalSpy {
        id: files
        target: menu
        signalName: "filesRequested"
    }

    function initTestCase() {
        for (const key of ["isTV", "isMobile", "hasDesktopPointer"])
            savedPlatform[key] = Platform[key]
    }

    function init() {
        failOnWarning(/.*/)
        usePlatform("desktop")
        // As in the app, where every key comes through the router.
        Screenshots.resetMetrics(Metrics, router)
        links.clear()
        files.clear()
    }

    function cleanup() {
        menu.close()
        for (const key of Object.keys(savedPlatform))
            Platform[key] = savedPlatform[key]
        Screenshots.resetMetrics(Metrics, router)
    }

    function usePlatform(kind) {
        Platform.isTV = kind === "tv"
        Platform.isMobile = kind === "phone"
        Platform.hasDesktopPointer = kind === "desktop"
    }

    function choose(name) {
        menu.open()
        const row = findChild(menu, "openChoice")
        verify(row)
        tryVerify(() => row.placementReady)
        if (name === "Link…")
            keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Return)
    }

    function openLink() {
        choose("Link…")
        tryVerify(() => findChild(menu, "openLinkField"))
        return findChild(menu, "openLinkField")
    }

    function enter(link) {
        const field = findChild(menu, "openLinkField")
        field.text = link
        findChild(menu, "openLinkPlay").clicked()
        const problem = findChild(menu, "openLinkProblem")
        return problem ? problem.text : ""
    }

    function test_offeredWhereALinkCanBeTyped_data() {
        return [
                    {
                        tag: "desktop",
                        offered: true
                    },
                    {
                        tag: "phone",
                        offered: true
                    },
                    {
                        tag: "tv",
                        offered: false
                    }
                ]
    }

    function test_offeredWhereALinkCanBeTyped(data) {
        usePlatform(data.tag)
        compare(menu.available, data.offered)
        menu.open()
        compare(menu.opened, data.offered)
        if (data.offered)
            compare(findChild(menu, "openChoice").options, ["Files…", "Link…"])
    }

    // The link dialog's field calls up the keyboard, which on a phone would lie
    // over the menu.
    function test_theMenuDoesNotAskForTheKeyboard() {
        usePlatform("phone")
        const typed = []
        const watch = () => typed.push(InputKeys.isTextInputItem(testCase.Window.window.activeFocusItem))
        testCase.Window.window.activeFocusItemChanged.connect(watch)
        menu.open()
        verify(findChild(menu, "openChoice"))
        wait(50)
        testCase.Window.window.activeFocusItemChanged.disconnect(watch)
        verify(!typed.includes(true), "no field had the focus on the way")
    }

    function test_filesOpensThePicker() {
        choose("Files…")
        compare(files.count, 1)
        verify(!menu.opened)
    }

    function test_linkIsCheckedBeforeItLeaves_data() {
        return [
                    {
                        tag: "empty",
                        link: ""
                    },
                    {
                        tag: "other scheme",
                        link: "ftp://x"
                    },
                    {
                        tag: "no scheme",
                        link: "media.invalid/film.mkv"
                    },
                    {
                        tag: "no host",
                        link: "https://"
                    },
                    {
                        tag: "password in the address",
                        link: "https://me:secret@media.invalid/film.mkv"
                    },
                    {
                        tag: "file on a phone",
                        link: "file:///film.mkv",
                        platform: "phone"
                    }
                ]
    }

    function test_linkIsCheckedBeforeItLeaves(data) {
        usePlatform(data.platform || "desktop")
        openLink()
        verify(enter(data.link) !== "", "the dialog says what is wrong")
        compare(links.count, 0)
        verify(menu.opened)
        // Typing again takes the complaint away.
        keyClick(Qt.Key_A)
        compare(findChild(menu, "openLinkProblem").text, "")
    }

    function test_linkLeavesOnce_data() {
        return [
                    {
                        tag: "https",
                        link: "https://media.invalid/film.mkv?token=1"
                    },
                    {
                        tag: "http, pasted with spaces around it",
                        link: "  http://192.0.2.1/film.mkv ",
                        sent: "http://192.0.2.1/film.mkv"
                    },
                    {
                        tag: "file on a desktop",
                        link: "file:///srv/film.mkv"
                    }
                ]
    }

    function test_linkLeavesOnce(data) {
        openLink()
        compare(enter(data.link), "")
        compare(links.count, 1)
        compare(links.signalArguments[0][0], data.sent || data.link)
        verify(!menu.opened)
    }

    function test_pasteReplacesWhatWasTyped() {
        clipboard.text = "https://media.invalid/pasted.mkv"
        clipboard.selectAll()
        clipboard.copy()
        const field = openLink()
        field.text = "half a li"
        findChild(menu, "openLinkPaste").clicked()
        compare(field.text, "https://media.invalid/pasted.mkv")
    }

    function test_keysReachEveryButton_data() {
        return [
                    {
                        tag: "Cancel",
                        left: 2
                    },
                    {
                        tag: "Play",
                        left: 0,
                        sent: "https://media.invalid/film.mkv"
                    }
                ]
    }

    function test_keysReachEveryButton(data) {
        openLink().text = data.sent || ""
        keyClick(Qt.Key_Down)
        for (let i = 0; i < data.left; ++i)
            keyClick(Qt.Key_Left)
        keyClick(Qt.Key_Return)
        verify(!menu.opened)
        compare(links.count, data.sent ? 1 : 0)
    }

    function test_backLeavesTheDialog() {
        openLink()
        // The first may only put the on-screen keyboard away.
        for (let i = 0; i < 2 && menu.opened; ++i)
            keyClick(Qt.Key_Escape)
        verify(!menu.opened)
        compare(links.count, 0)
    }

    function test_fitsEveryScreen_data() {
        return Screenshots.sizes.slice(0, 2).concat([
                                                        {
                                                            name: "desktop",
                                                            width: 1440,
                                                            height: 900,
                                                            touch: false
                                                        }
                                                    ]).map(size => Object.assign({
                                                                                     tag: size.name
                                                                                 }, size))
    }

    function test_fitsEveryScreen(data) {
        usePlatform(data.touch ? "phone" : "desktop")
        page.width = data.width
        page.height = data.height
        Screenshots.applySize(Metrics, data, router)
        openLink()
        enter("ftp://x")
        for (const name of ["openLinkField", "openLinkProblem", "openLinkCancel", "openLinkPaste", "openLinkPlay"]) {
            const item = findChild(menu, name)
            tryVerify(() => {
                const at = item.mapToItem(page, 0, 0)
                return item.width > 0 && at.x >= 0 && at.y >= 0 && at.x + item.width <= page.width && at.y
                        + item.height <= page.height
            }, 2000, name + " is inside the screen")
        }
        Screenshots.save(testCase, page, "open-link-" + data.name)
    }
}
