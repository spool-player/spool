pragma ComponentBehavior: Bound

import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule

TestCase {
    id: testCase
    name: "ProviderDetailsPage"
    // The window never resizes: a CI desktop may be smaller than a profile,
    // and resizing past it warns (Windows) or shrinks it silently (macOS, by
    // the Dock). The page host takes the profile's size and is scaled to the
    // window as it really is, so taps stay inside and grabs stay full size.
    width: 600
    height: 600
    readonly property real fitWidth: Math.min(width, Window.width > 0 ? Window.width : width)
    readonly property real fitHeight: Math.min(height, Window.height > 0 ? Window.height : height)
    visible: true

    property var page: null

    AccountsFixture {
        id: fixture
    }
    TestScreenshot {
        id: screenshot
    }
    Shell.KeyRouter {
        id: keys
        anchors.fill: parent
        activeTarget: testCase.page
        Item {
            id: host
            width: 768
            height: 884
            transformOrigin: Item.TopLeft
            scale: Math.min(1, testCase.fitWidth / width, testCase.fitHeight / height)
        }
    }
    Component {
        id: pageComponent
        Pages.ProviderDetailsPage {
            anchors.fill: parent
            shell: fixture.shell
        }
    }

    // Not `when: windowShown`: Qt sets that only if the window is exposed
    // within a few seconds of showing it, and the first window of a cold CI
    // compositor can take longer, which hangs the whole selector. A grab
    // completes only once the window renders, so wait for one instead.
    function initTestCase() {
        let rendered = false
        testCase.grabToImage(() => rendered = true)
        tryVerify(() => rendered, 60000, "the test window is exposed and renders")
        fixture.install(SurfaceFixture)
    }
    function useProfile(name) {
        const metrics = ThemeModule.Metrics
        const tv = name === "tv"
        const size = tv ? [1920, 1080] : name === "phone" ? [412, 915] : [768, 884]
        metrics.baselinePx = tv ? 1440 : 720
        metrics.mobileLayout = !tv
        metrics.coarsePointer = !tv
        metrics.pixelsPerMm = tv ? 3.8 : 6.3
        metrics.keyboardFocusActive = true
        metrics.pointerActive = false
        metrics.viewportWidth = size[0]
        metrics.viewportHeight = size[1]
        host.width = size[0]
        host.height = size[1]
    }
    function init() {
        failOnWarning(/.*/)
        ThemeModule.Theme.reducedMotion = true
        fixture.reset()
        useProfile("fold")
    }
    function cleanup() {
        page = null
    }

    // media: a server with SachK watching and Alex behind a PIN, one host
    // issue and an update waiting under "ask".
    function serverSource() {
        fixture.providers.modules = [fixture.module("example.server", "Jellyfin", {
                                                        removable: true,
                                                        bundled: false,
                                                        version: "0.2.0"
                                                    })]
        fixture.providers.accounts = [fixture.account("a1", {
                                                          address: "media.lan:8096",
                                                          detail: "media",
                                                          profileSet: "set-media",
                                                          issues: [
                                                              {
                                                                  code: "libraries_failing",
                                                                  severity: "warning",
                                                                  summary: "Some of this library isn't loading.",
                                                                  details: ["Libraries: the server took too long."],
                                                                  action: "retry",
                                                                  actionLabel: "Try again"
                                                              }
                                                          ]
                                                      }), fixture.account("a2", {
                                                                              address: "media.lan:8096",
                                                                              detail: "media",
                                                                              profileSet: "set-media",
                                                                              label: "Alex",
                                                                              enabled: false,
                                                                              running: false,
                                                                              locked: true,
                                                                              connectionState: "locked"
                                                                          })]
        fixture.store.installedProviders = [
                    {
                        id: "example.server",
                        provenance: "official"
                    }
                ]
        fixture.store.updates = [
                    {
                        id: "example.server",
                        version: "0.2.1"
                    }
                ]
        fixture.store.updateInfo = ({
                                        "example.server": {
                                            state: "available",
                                            version: "0.2.1"
                                        }
                                    })
        fixture.settings.values = ({
                                       "providers/updates": "ask"
                                   })
    }

    // An account-type source with one person and its add-on issues.
    function accountSource() {
        fixture.providers.modules = [fixture.module("example.addons", "Stremio", {
                                                        removable: true,
                                                        bundled: false
                                                    })]
        fixture.providers.accounts = [fixture.account("s1", {
                                                          moduleId: "example.addons",
                                                          providerName: "Stremio",
                                                          label: "Stremio",
                                                          profiles: false,
                                                          detail: "alex@example.com",
                                                          profileSet: "set-addons",
                                                          issues: [
                                                              {
                                                                  code: "addons_blocked",
                                                                  severity: "warning",
                                                                  summary: "1 add-on needs a streaming server",
                                                                  details: ["Example Add-on"],
                                                                  action: "settings",
                                                                  actionLabel: "Review add-ons"
                                                              },
                                                              {
                                                                  code: "addons_unused",
                                                                  severity: "info",
                                                                  summary: "1 add-on isn't used by Spool",
                                                                  details: ["Local Files: plays files on the other device only"],
                                                                  action: "",
                                                                  actionLabel: ""
                                                              }
                                                          ]
                                                      })]
        fixture.store.installedProviders = [
                    {
                        id: "example.addons",
                        provenance: "official"
                    }
                ]
    }

    function open(args) {
        fixture.routeArgs = args
        page = createTemporaryObject(pageComponent, host)
        verify(page)
        page.forceActiveFocus()
        const first = page.controls()[Math.min(1, page.controls().length - 1)]
        tryVerify(() => first.activeFocus, 2000, "the first control after Back takes focus")
        return page
    }
    function control(name) {
        const item = findChild(page, name)
        verify(item !== null, name)
        return item
    }
    function focusedKey() {
        const item = page.controls().find(item => item.activeFocus)
        return item ? item.focusKey : ""
    }
    function fullyInView(name) {
        const list = control("detailsList")
        const bounds = control(name).mapToItem(list, 0, 0, control(name).width, control(name).height)
        return bounds.y >= 0 && bounds.y + bounds.height <= list.height
    }
    function yOf(name) {
        return control(name).mapToItem(page, 0, 0).y
    }
    // Brings a control into view, then taps it.
    function tap(name) {
        page.focusControl(control(name))
        mouseClick(control(name))
    }
    function confirmationOpen() {
        const dialog = findChild(page, "removeConfirmation")
        return dialog !== null && dialog.buttons.some(button => button.activeFocus)
    }
    function pickerOpen(name) {
        const list = findChild(page, "optionPickerList")
        return findChild(page, name) !== null && list !== null && list.activeFocus
    }
    function texts(item, found) {
        found = found || []
        if (item.text !== undefined && item.visible)
            found.push(String(item.text))
        for (let i = 0; i < item.children.length; ++i)
            texts(item.children[i], found)
        return found
    }

    function test_groupsInOrderWithRemoveLast() {
        serverSource()
        open({
                 moduleId: "example.server",
                 set: "set-media"
             })
        compare(control("detailsTitle").text, "media")
        compare(control("detailsSubtitle").text, "Jellyfin · media.lan:8096")
        const order = ["statusGroup", "peopleGroup", "settingsGroup", "updateSectionHeader", "removeGroup"]
        for (const name of order)
            verify(control(name).visible, name)
        for (let i = 1; i < order.length; ++i)
            verify(yOf(order[i - 1]) < yOf(order[i]), order[i - 1] + " comes before " + order[i])
        compare(control("updateSectionHeader").title, "Jellyfin provider")
        compare(control("updateVersion").text, "Version 0.2.0")
        compare(control("personRow:a2").description, "PIN needed. Open this profile to change its settings.")
        compare(control("startupRow").valueText, "Whoever watched last")
        compare(page.controls()[page.controls().length - 1].focusKey, "removeProvider")
    }

    function test_linearFocusIncludesTheProviderSection() {
        serverSource()
        open({
                 moduleId: "example.server",
                 set: "set-media"
             })
        const expected = ["back", "issue:libraries_failing", "person:a1", "person:a2", "addProfile", "accountSettings",
                          "playback", "home", "startup", "update:primary", "update:check", "update:policy", "remove:a1",
                          "remove:a2", "removeProvider"]
        compare(page.controls().map(item => item.focusKey), expected)
        compare(focusedKey(), "issue:libraries_failing")
        keyClick(Qt.Key_Up)
        compare(focusedKey(), "back")
        const seen = [focusedKey()]
        for (let i = 1; i < expected.length; ++i) {
            keyClick(Qt.Key_Down)
            seen.push(focusedKey())
        }
        compare(seen, expected, "Down walks the column in order")
        tryVerify(() => fullyInView("removeProviderRow"), 2000, "focus brings the last row fully into view")
        keyClick(Qt.Key_Down)
        compare(focusedKey(), "removeProvider")
        keyClick(Qt.Key_Left)
        compare(focusedKey(), "removeProvider", "Left and Right do not move")
        for (let i = 0; i < 5; ++i)
            keyClick(Qt.Key_Up)
        compare(focusedKey(), "update:primary")
        keyClick(Qt.Key_Return)
        compare(fixture.called("update"), ["example.server"])
    }

    function test_removeConfirms() {
        serverSource()
        open({
                 moduleId: "example.server",
                 set: "set-media"
             })
        tap("removeProviderRow")
        tryVerify(confirmationOpen)
        compare(control("removeConfirmation").message,
                "Remove Jellyfin from Spool on this device? This signs out 2 accounts. Nothing is deleted from the server.")
        keyClick(Qt.Key_Escape)
        tryVerify(() => findChild(page, "removeConfirmation") === null)
        compare(fixture.called("uninstall"), [])
        tap("removePersonRow:a2")
        tryVerify(confirmationOpen)
        compare(control("removeConfirmation").message,
                "Remove Alex from Spool on this device? Nothing is deleted from the server.")
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Return)
        tryVerify(() => findChild(page, "removeConfirmation") === null)
        compare(fixture.called("removeAccount"), ["a2"])
        compare(fixture.called("uninstall"), [])
    }

    function test_accountTypeSource() {
        accountSource()
        open({
                 moduleId: "example.addons",
                 set: "set-addons"
             })
        compare(control("detailsTitle").text, "Stremio")
        compare(control("detailsSubtitle").text, "alex@example.com")
        verify(!control("peopleGroup").visible, "one person on an account-type source needs no list")
        verify(!control("startupRow").visible)
        verify(!texts(page).some(text => text.indexOf("PIN") >= 0), "no PIN sentence")
        compare(page.controls().map(item => item.focusKey), ["back", "issue:addons_blocked", "accountSettings",
                                                             "playback", "home", "update:check", "update:policy",
                                                             "remove:s1", "removeProvider"])
        compare(control("issueText:addons_unused").text, "1 add-on isn't used by Spool")
        compare(control("removePersonRow:s1").title, "Remove alex@example.com from this device…",
                "a person named for the provider goes by the account instead")
        tap("removePersonRow:s1")
        tryVerify(confirmationOpen)
        compare(control("removeConfirmation").message,
                "Remove alex@example.com from Spool on this device? Your Stremio account itself is not deleted.")
        keyClick(Qt.Key_Escape)
        tryVerify(() => findChild(page, "removeConfirmation") === null)
        tap("removeProviderRow")
        tryVerify(confirmationOpen)
        compare(control("removeConfirmation").message,
                "Remove Stremio from Spool on this device? This signs out 1 accounts. Your Stremio account itself is not deleted.")
        keyClick(Qt.Key_Escape)
        tryVerify(() => findChild(page, "removeConfirmation") === null)
        page.focusControl(control("issueAction:addons_blocked"))
        keyClick(Qt.Key_Return)
        compare(fixture.called("openSettings"), ["s1"], "Review add-ons opens the account's settings")
        page.focusControl(control("detailsBack"))
        tryVerify(() => control("detailsBack").mapToItem(page, 0, 0).y >= 0, 1000, "Back is in view again")
        mouseClick(control("detailsBack"))
        compare(fixture.called("pop"), ["accounts"])
    }

    function test_providerOnlyView() {
        serverSource()
        fixture.providers.accounts = []
        open({
                 moduleId: "example.server"
             })
        compare(control("detailsTitle").text, "Jellyfin")
        verify(!control("settingsGroup").visible)
        verify(!control("statusGroup").visible)
        compare(page.controls().map(item => item.focusKey), ["back", "addAccount", "update:primary", "update:check",
                                                             "update:policy", "removeProvider"])
        keyClick(Qt.Key_Return)
        compare(fixture.called("beginSetup"), [["example.server", "", "addProfile"]])
        tap("removeProviderRow")
        tryVerify(confirmationOpen)
        compare(control("removeConfirmation").message,
                "Remove Jellyfin from Spool on this device? Nothing is deleted from the server.")
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Return)
        tryVerify(() => findChild(page, "removeConfirmation") === null)
        compare(fixture.called("uninstall"), ["example.server"])
    }

    function test_startupChoice() {
        serverSource()
        open({
                 moduleId: "example.server",
                 set: "set-media"
             })
        tap("startupRow")
        tryVerify(() => pickerOpen("startupMenu"))
        compare(control("startupMenu").options, ["Always SachK", "Ask who’s watching", "Whoever watched last"])
        keyClick(Qt.Key_Up)
        keyClick(Qt.Key_Return)
        tryVerify(() => findChild(page, "startupMenu") === null)
        compare(fixture.called("setStartupChoice"), [["a1", "ask"]])
    }

    function test_screenshots_data() {
        return [
                    {
                        tag: "phone",
                        profile: "phone"
                    },
                    {
                        tag: "fold",
                        profile: "fold"
                    },
                    {
                        tag: "tv",
                        profile: "tv"
                    }
                ]
    }
    function test_screenshots(data) {
        useProfile(data.profile)
        accountSource()
        open({
                 moduleId: "example.addons",
                 set: "set-addons"
             })
        screenshot.save(testCase, host, "details-" + data.tag)
        serverSource()
        fixture.routeArgs = {
            moduleId: "example.server",
            set: "set-media"
        }
        tryCompare(control("detailsTitle"), "text", "media")
        page.focusFirst()
        compare(focusedKey(), "issue:libraries_failing")
        verify(fullyInView("issueAction:libraries_failing"), "the shot shows the focused row whole")
        screenshot.save(testCase, host, "details-server-" + data.tag)
    }
}
