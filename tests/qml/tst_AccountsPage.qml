pragma ComponentBehavior: Bound

import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule

TestCase {
    id: testCase
    name: "AccountsPage"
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
        Pages.AccountsPage {
            anchors.fill: parent
            shell: fixture.shell
        }
    }

    Component {
        id: addComponent
        Pages.AddProviderPage {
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

    // Phone 412x915 and Fold inner 768x884 are touch; TV is a remote.
    function useProfile(name, keyboard) {
        const metrics = ThemeModule.Metrics
        const tv = name === "tv"
        const size = tv ? [1920, 1080] : name === "phone" ? [412, 915] : [768, 884]
        metrics.baselinePx = tv ? 1440 : 720
        metrics.mobileLayout = !tv
        metrics.coarsePointer = !tv
        metrics.pixelsPerMm = tv ? 3.8 : 6.3
        metrics.keyboardFocusActive = keyboard === undefined ? tv : keyboard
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
        useProfile("fold", true)
    }
    function cleanup() {
        ThemeModule.Metrics.zoomPercent = 100
        page = null
    }

    function open(args) {
        fixture.routeArgs = args || ({})
        page = createTemporaryObject(pageComponent, host)
        verify(page)
        page.forceActiveFocus()
        tryVerify(() => page.focusedStop() !== null, 2000, "a stop takes focus")
        return page
    }
    function control(name) {
        const item = findChild(page, name)
        verify(item !== null, name)
        return item
    }
    function focusedKey() {
        const item = page.focusedStop()
        return item ? item.focusKey : ""
    }
    function menu() {
        return findChild(page, "accountsMenu")
    }
    function inView(item) {
        const list = control("accountsList")
        const top = item.mapToItem(list, 0, 0).y
        return top >= 0 && top + item.height <= list.height + 1
    }

    // A server watched by SachK, another needing sign-in, and an account-type
    // source with a warning and a note.
    function mixedSources() {
        fixture.threeSources()
        const rows = fixture.providers.accounts.slice()
        rows[1] = fixture.account("a2", {
                                      moduleId: "example.plex",
                                      providerName: "Plex",
                                      address: "plex.example:32400",
                                      detail: "Den Plex",
                                      label: "Luke",
                                      running: false,
                                      needsSignIn: true,
                                      connectionState: "failed",
                                      errorText: "Sign in again to use this profile.",
                                      issues: [
                                          {
                                              code: "sign_in_required",
                                              severity: "error",
                                              summary: "Sign in again to keep watching.",
                                              details: [],
                                              action: "signIn",
                                              actionLabel: "Sign in again"
                                          }
                                      ]
                                  })
        rows[2] = fixture.account("a3", {
                                      moduleId: "example.addons",
                                      providerName: "Stremio",
                                      label: "Stremio",
                                      profiles: false,
                                      detail: "alex@example.com",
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
                                              details: [],
                                              action: "",
                                              actionLabel: ""
                                          }
                                      ]
                                  })
        fixture.providers.accounts = rows
    }

    function twoPeople() {
        fixture.threeSources()
        const rows = fixture.providers.accounts.slice()
        rows.splice(1, 0, fixture.account("a1b", {
                                              address: "media.lan:8096",
                                              detail: "media",
                                              profileSet: "set-a1",
                                              label: "Alex",
                                              enabled: false,
                                              running: false,
                                              connectionState: "locked",
                                              locked: true
                                          }))
        fixture.providers.accounts = rows
    }

    function test_threeSourcesRenderAndTheThirdScrollsIntoView() {
        useProfile("phone", true)
        fixture.threeSources()
        open()
        compare(control("accountsTitle").text, "Accounts")
        compare(control("sourceTitle:set-a1").text, "media")
        compare(control("sourceSubtitle:set-a1").text, "Jellyfin · media.lan:8096")
        compare(control("sourceTitle:set-a2").text, "Den Plex")
        compare(control("sourceTitle:set-a3").text, "Stremio")
        compare(control("sourceSubtitle:set-a3").text, "alex@example.com · 2 add-ons (2 skipped)")
        compare(focusedKey(), "card:set-a1")
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        compare(focusedKey(), "card:set-a3")
        tryVerify(() => inView(control("sourceCard:set-a3")), 2000, "the third card is in view")
        // A longer list scrolls, says so with a scroll bar, and every card
        // is reached.
        const rows = fixture.providers.accounts.slice()
        for (let i = 4; i <= 8; ++i)
            rows.push(fixture.account("a" + i, {
                                          address: "server" + i + ".lan:8096",
                                          detail: "Server " + i
                                      }))
        fixture.providers.accounts = rows
        tryVerify(() => findChild(page, "sourceCard:set-a8") !== null)
        tryVerify(() => control("accountsList").contentHeight > control("accountsList").height)
        tryVerify(() => control("accountsScrollBar").visible, 2000, "a list longer than the screen has a scroll bar")
        tryCompare(page, "lastFocus", "card:set-a3", 2000, "a rebuilt list keeps focus on the same card")
        compare(focusedKey(), "card:set-a3")
        verify(!inView(control("sourceCard:set-a8")))
        for (let i = 4; i <= 8; ++i)
            keyClick(Qt.Key_Down)
        compare(focusedKey(), "card:set-a8")
        tryVerify(() => inView(control("sourceCard:set-a8")), 2000, "the last card is scrolled into view")
        keyClick(Qt.Key_Down)
        compare(focusedKey(), "addAccount")
        tryVerify(() => inView(control("addAccountButton")))
    }

    // The only account waits for its source: Spool must not look new.
    function test_keptAccountIsNamed_data() {
        return [
                    {
                        tag: "phone"
                    },
                    {
                        tag: "tv"
                    }
                ]
    }
    function test_keptAccountIsNamed(data) {
        useProfile(data.tag)
        fixture.providers.accounts = []
        open()
        verify(!control("keptAccountsNotice").visible, "nothing is said when no account waits")
        const notice
              = "A saved account is waiting because its service did not load. Add the service again to get it back."
        fixture.providers.waitingAccounts = [
                    {
                        id: "waiting",
                        label: "Robin on Media"
                    }
                ]
        fixture.providers.keptAccountsNotice = notice
        tryVerify(() => control("keptAccountsNotice").visible)
        verify(inView(control("addAccountButton")))
        screenshot.save(testCase, host, "kept-accounts-" + data.tag)
        verify(control("removeWaiting:waiting").text.includes("Robin on Media"))
        keyClick(Qt.Key_Up)
        compare(focusedKey(), "person:waiting")
        keyClick(Qt.Key_Return)
        tryVerify(confirmationOpen)
        verify(control("removeConfirmation").message.includes("Robin on Media"))
        keyClick(Qt.Key_Escape)
        compare(fixture.called("removeAccount"), [])
        tryCompare(page, "modalVisible", false)
        compare(focusedKey(), "person:waiting")
        keyClick(Qt.Key_Return)
        tryVerify(confirmationOpen)
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Return)
        tryVerify(() => !page.modalVisible)
        compare(fixture.called("removeAccount"), ["waiting"])
        page.destroy()

        page = createTemporaryObject(addComponent, host)
        verify(page)
        compare(control("addProviderTitle").text, "Add an account")
        compare(control("addProviderSubtitle").text, notice)
        verify(control("addProviderSubtitle").width <= host.width)
        screenshot.save(testCase, host, "kept-add-" + data.tag)
        fixture.providers.keptAccountsNotice = ""
        compare(control("addProviderTitle").text, "Welcome to Spool")
    }

    function test_profileStripOnlyForTwoOrMore() {
        fixture.threeSources()
        open()
        compare(findChild(page, "personTile:a1"), null, "one person is named in the status, not a tile")
        compare(control("sourceStatus:set-a1").text, "Watching as SachK")
        twoPeople()
        tryVerify(() => findChild(page, "personTile:a1") !== null)
        verify(control("personTile:a1b").visible)
        verify(control("addProfileTile:set-a1").visible)
        compare(control("personTile:a1b").detail, "PIN needed")
        compare(findChild(page, "personTile:a3"), null)
    }

    function test_failedProfileSaysWhy() {
        const reason = "The server refused the connection."
        twoPeople()
        const rows = fixture.providers.accounts.slice()
        const failure = {
            locked: false,
            connectionState: "failed",
            issues: [
                {
                    code: "connection_failed",
                    severity: "error",
                    summary: reason,
                    details: [],
                    action: "retry",
                    actionLabel: "Try again"
                }
            ]
        }
        const failed = rows.slice()
        failed[1] = Object.assign({}, rows[1], failure)
        fixture.providers.accounts = failed
        open()
        const tile = control("personTile:a1b")
        const label = findChild(tile, "profileError")
        compare(tile.detail, "Can’t connect")
        verify(label.visible)
        compare(label.text, reason)
        verify(tile.Accessible.description.includes(reason))
        tryVerify(() => tile.height >= label.mapToItem(tile, 0, label.height).y, 5000,
        "the tile makes room for the reason")
        verify(!findChild(control("personTile:a1"), "profileError").visible)

        // The card speaks for the person in use, so their tile does not repeat it.
        const current = rows.slice()
        current[0] = Object.assign({}, rows[0], failure, {
                                       running: false
                                   })
        fixture.providers.accounts = current
        tryVerify(() => control("personTile:a1").detail === "Can’t connect")
        verify(control("sourceCard:set-a1").Accessible.description.includes(reason))
        verify(!findChild(control("personTile:a1"), "profileError").visible)
    }

    function test_labelPerState_data() {
        const signIn = {
            needsSignIn: true,
            running: false,
            connectionState: "failed"
        }
        const warning = {
            issues: [
                {
                    code: "addons_blocked",
                    severity: "warning",
                    summary: "1 add-on needs a streaming server",
                    details: [],
                    action: "settings",
                    actionLabel: "Review add-ons"
                }
            ]
        }
        return [
                    {
                        tag: "watching",
                        row: {},
                        status: "Watching as SachK",
                        label: "Manage"
                    },
                    {
                        tag: "hidden",
                        row: {
                            enabled: false
                        },
                        status: "Open · hidden from Home",
                        label: "Manage"
                    },
                    {
                        tag: "opening",
                        row: {
                            running: false,
                            pending: true,
                            connectionState: "starting"
                        },
                        status: "Opening…",
                        label: "Cancel"
                    },
                    {
                        tag: "sign-in",
                        row: signIn,
                        status: "Sign in needed",
                        label: "Sign in again"
                    },
                    {
                        tag: "can't connect",
                        row: {
                            running: false,
                            connectionState: "failed"
                        },
                        status: "Can’t connect",
                        label: "Try again"
                    },
                    {
                        tag: "pin",
                        row: {
                            running: false,
                            locked: true,
                            connectionState: "locked"
                        },
                        status: "PIN needed",
                        label: "Manage"
                    },
                    {
                        tag: "nobody",
                        row: {
                            running: false,
                            enabled: false,
                            connectionState: "choose"
                        },
                        status: "Nobody watching",
                        label: "Watch as SachK"
                    },
                    {
                        tag: "warning",
                        row: warning,
                        status: "Watching as SachK",
                        label: "Review add-ons"
                    },
                    {
                        tag: "update under ask",
                        row: {},
                        policy: "ask",
                        status: "Watching as SachK",
                        label: "Update to 0.2.1"
                    },
                    {
                        tag: "update under auto",
                        row: {},
                        policy: "auto",
                        status: "Watching as SachK",
                        label: "Manage"
                    },
                    {
                        tag: "update for review",
                        row: {},
                        policy: "auto",
                        review: true,
                        status: "Watching as SachK",
                        label: "Update to 0.2.1"
                    }
                ]
    }
    function test_labelPerState(data) {
        fixture.providers.modules = [fixture.module("example.server", "Jellyfin")]
        if (data.policy) {
            fixture.settings.values = ({
                                           "providers/updates": data.policy
                                       })
            fixture.store.updates = [
                        {
                            id: "example.server",
                            version: "0.2.1",
                            review: data.review === true
                        }
                    ]
        }
        fixture.providers.accounts = [fixture.account("a1", Object.assign({
                                                                              address: "media.lan:8096",
                                                                              detail: "media"
                                                                          }, data.row))]
        open()
        compare(control("sourceStatus:set-a1").text, data.status)
        compare(control("primaryButton:set-a1").text, data.label)
    }

    function test_heldOkCannotOpenAnotherSource() {
        mixedSources()
        open()
        compare(focusedKey(), "card:set-a2")
        keys.pressAccept(Qt.Key_Return, false)
        control("sourceCard:set-a1").forceActiveFocus()
        keys.releaseAccept(Qt.Key_Return, false)
        compare(fixture.called("pushRoute"), [])
    }

    function test_okAndTapRunThePrimaryAction() {
        mixedSources()
        open()
        // Focus starts on the first source that needs attention.
        compare(focusedKey(), "card:set-a2")
        keyClick(Qt.Key_Return)
        compare(fixture.called("beginSetup"), [["example.plex", "a2", "reconnect"]])
        mouseClick(control("sourceCard:set-a3"), 30, 30)
        compare(fixture.called("openSettings"), ["a3"], "Review add-ons opens the account's settings")
        compare(focusedKey(), "card:set-a3")
        mouseClick(control("primaryButton:set-a1"))
        compare(fixture.called("pushRoute"), [["providerDetails",
                                               {
                                                   moduleId: "example.server",
                                                   set: "set-a1"
                                               }
                                              ]])
        compare(fixture.called("checkpoint"), [
                    {
                        rowKey: "card:set-a1"
                    }
                ], "back from the details page returns to this card")
    }

    function test_backReturnsToTheCardItCameFrom() {
        fixture.threeSources()
        open({
                 rowKey: "card:set-a3"
             })
        compare(focusedKey(), "card:set-a3")
    }

    function test_missingCredentialsOfferSignIn() {
        twoPeople()
        const rows = fixture.providers.accounts.slice()
        rows[0] = Object.assign({}, rows[0], {
                                    running: false,
                                    connectionState: "failed",
                                    issues: [
                                        {
                                            code: "credentials_unavailable",
                                            severity: "error",
                                            summary: "Sign-in unavailable"
                                        }
                                    ]
                                })
        fixture.providers.accounts = rows
        open()
        mouseClick(control("moreButton:set-a1"))
        tryVerify(menuOpen)
        compare(menu().options[1], "Sign in again")
        keyClick(Qt.Key_Escape)
        keyClick(Qt.Key_Left)
        keyClick(Qt.Key_Down)
        compare(focusedKey(), "person:a1")
        keyClick(Qt.Key_Menu)
        tryVerify(menuOpen)
        compare(menu().options[0], "Sign in again")
        keyClick(Qt.Key_Return)
        tryVerify(() => fixture.called("beginSetup").length > 0)
        compare(fixture.called("beginSetup"), [["example.server", "a1", "reconnect"]])
    }

    function test_changeFailedServerAddress() {
        fixture.threeSources()
        const rows = fixture.providers.accounts.slice()
        rows[0] = Object.assign({}, rows[0], {
                                    running: false,
                                    connectionState: "failed",
                                    canChangeAddress: true
                                })
        fixture.providers.accounts = rows
        open()
        mouseClick(control("moreButton:set-a1"))
        tryVerify(menuOpen)
        compare(menu().options[1], "Change address")
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Return)
        tryVerify(() => fixture.called("beginSetup").length > 0)
        compare(fixture.called("beginSetup"), [["example.server", "a1", "reconnect"]])
    }

    function test_moreMenuContentAndOrder() {
        twoPeople()
        open()
        mouseClick(control("moreButton:set-a1"))
        tryVerify(menuOpen)
        compare(menu().options, ["Manage", "Account settings", "Playback settings", "Hide from Home", "Add a profile",
                                 "Remove from this device…"])
        keyClick(Qt.Key_Escape)
        tryVerify(() => menu() === null)
        compare(focusedKey(), "more:set-a1")
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        keyClick(Qt.Key_Down)
        compare(focusedKey(), "more:set-a3")
        keyClick(Qt.Key_Menu)
        tryVerify(menuOpen)
        compare(menu().options, ["Manage", "Account settings", "Playback settings", "Hide from Home",
                                 "Remove from this device…"], "an account-type source adds no profile")
    }

    function test_updateDuringCardPress_data() {
        const cases = []
        for (const input of ["hold", "right", "long OK", "tap", "OK", "phone button"])
            cases.push({
                           tag: input
                       })
        return cases
    }

    function test_updateDuringCardPress(data) {
        const compact = data.tag === "phone button"
        if (compact)
            useProfile("phone", true)
        fixture.threeSources()
        open()
        const card = control("sourceCard:set-a1")
        const keyboard = data.tag.includes("OK")
        const button = data.tag === "right" ? Qt.RightButton : Qt.LeftButton
        compare(focusedKey(), card.focusKey)
        compare(control("primaryButton:set-a1").text, "Manage")
        verify(waitForPolish(card.Window.window))
        const target = compact ? control("primaryButton:set-a1") : card
        if (keyboard)
            keyPress(Qt.Key_Return)
        else
            mousePress(target, 30, 30, button)
        fixture.store.updates = [
                    {
                        id: "example.server",
                        version: "0.2.1",
                        review: true
                    }
                ]
        if (data.tag === "hold" || data.tag === "long OK")
            wait((keyboard ? keys.longPressInterval : Qt.styleHints.mousePressAndHoldInterval) + 150)
        if (keyboard)
            keyRelease(Qt.Key_Return)
        else
            mouseRelease(target, 30, 30, button)
        compare(control("primaryButton:set-a1").text, "Update to 0.2.1")
        compare(fixture.called("pushRoute"), [])
        compare(fixture.called("update"), [])
        if (compact || data.tag === "tap" || data.tag === "OK")
            verify(!menuOpen())
        else
            tryVerify(menuOpen, 1000)
    }

    function test_menuAndLongPressOpenMore() {
        fixture.threeSources()
        open()
        keyClick(Qt.Key_Menu)
        tryVerify(menuOpen)
        compare(menu().title, "media")
        keyClick(Qt.Key_Escape)
        tryVerify(() => menu() === null)
        keyPress(Qt.Key_Return)
        wait(keys.longPressInterval + 150)
        keyRelease(Qt.Key_Return)
        tryVerify(() => menu() !== null, 2000, "a long OK press opens More")
        compare(fixture.called("pushRoute").length, 0, "and does not also run the primary action")
        keyClick(Qt.Key_Escape)
        tryVerify(() => menu() === null)
        const card = control("sourceCard:set-a2")
        mousePress(card, 30, 30)
        wait(1000)
        mouseRelease(card, 30, 30)
        tryVerify(() => menu() !== null, 2000, "holding a card opens More")
        compare(menu().title, "Den Plex")
    }

    function confirmationOpen() {
        const dialog = findChild(page, "removeConfirmation")
        return dialog !== null && dialog.buttons.some(button => button.activeFocus)
    }
    function menuOpen() {
        const list = findChild(page, "optionPickerList")
        return menu() !== null && list !== null && list.activeFocus
    }
    function chooseLast() {
        const options = menu().options
        for (let i = 1; i < options.length; ++i)
            keyClick(Qt.Key_Down)
        compare(findChild(page, "optionPickerList").currentIndex, options.length - 1, "the keys reach the last entry")
        keyClick(Qt.Key_Return)
    }

    function test_removeConfirmsAndCancels() {
        twoPeople()
        open()
        keyClick(Qt.Key_Menu)
        tryVerify(menuOpen)
        chooseLast()
        tryVerify(confirmationOpen)
        compare(control("removeConfirmation").message,
                "Remove media and its 2 profiles from Spool on this device? Nothing is deleted from the server.")
        keyClick(Qt.Key_Escape)
        tryVerify(() => findChild(page, "removeConfirmation") === null)
        compare(fixture.called("removeAccount"), [], "cancelling removes nothing")
        compare(focusedKey(), "card:set-a1")
        keyClick(Qt.Key_Menu)
        tryVerify(menuOpen)
        chooseLast()
        tryVerify(confirmationOpen)
        keyClick(Qt.Key_Right)
        keyClick(Qt.Key_Return)
        tryVerify(() => findChild(page, "removeConfirmation") === null)
        compare(fixture.called("removeAccount"), ["a1", "a1b"], "confirming removes the whole source")
    }

    function test_personMenu() {
        twoPeople()
        open()
        keyClick(Qt.Key_Down)
        compare(focusedKey(), "person:a1")
        keyClick(Qt.Key_Right)
        compare(focusedKey(), "person:a1b")
        keyClick(Qt.Key_Menu)
        tryVerify(menuOpen)
        compare(menu().options, ["Remove from this device…"])
        chooseLast()
        tryVerify(confirmationOpen)
        compare(control("removeConfirmation").message,
                "Remove Alex from Spool on this device? Nothing is deleted from the server.")
        keyClick(Qt.Key_Escape)
        tryVerify(() => findChild(page, "removeConfirmation") === null)
        compare(focusedKey(), "person:a1b")
        keyClick(Qt.Key_Return)
        compare(fixture.called("useAccount"), ["a1b"], "OK on a tile watches as that person")
    }

    function test_rowAndColumnNavigation() {
        twoPeople()
        open()
        compare(focusedKey(), "card:set-a1")
        keyClick(Qt.Key_Right)
        compare(focusedKey(), "more:set-a1")
        keyClick(Qt.Key_Right)
        compare(focusedKey(), "more:set-a1", "the row ends at More")
        keyClick(Qt.Key_Down)
        compare(focusedKey(), "person:a1b", "the strip keeps the column")
        keyClick(Qt.Key_Right)
        compare(focusedKey(), "add:set-a1")
        keyClick(Qt.Key_Down)
        compare(focusedKey(), "more:set-a2", "the next card keeps the column it can")
        keyClick(Qt.Key_Left)
        compare(focusedKey(), "card:set-a2")
        keyClick(Qt.Key_Up)
        keyClick(Qt.Key_Up)
        compare(focusedKey(), "card:set-a1")
        keyClick(Qt.Key_Up)
        compare(fixture.called("focusNavBar").length, 1, "Up from the first row goes to the nav bar")
    }

    function test_startupModeStartsOnTheWaitingTile() {
        useProfile("tv")
        fixture.threeSources()
        const rows = fixture.providers.accounts.slice()
        const waiting = {
            address: "plex.example:32400",
            moduleId: "example.plex",
            providerName: "Plex",
            detail: "Den Plex",
            profileSet: "set-a2",
            running: false,
            enabled: false,
            connectionState: "choose"
        }
        rows[1] = fixture.account("a2", Object.assign({
                                                          label: "Luke"
                                                      }, waiting))
        rows.splice(2, 0, fixture.account("a2b", Object.assign({
                                                                   label: "Kim"
                                                               }, waiting)))
        fixture.providers.accounts = rows
        fixture.providers.startupChoicePending = true
        open({
                 startup: true
             })
        compare(control("accountsTitle").text, "Who’s watching?")
        compare(focusedKey(), "person:a2")
        screenshot.save(testCase, page, "startup-tv")
        verify(control("sourceCard:set-a2").mapToItem(page, 0, 0).y < control("sourceCard:set-a1").mapToItem(page, 0,
                                                                                                             0).y, "the source waiting for a choice comes first")
        verify(control("personTile:a2").tileSize >= ThemeModule.Metrics.scaled(96), "waiting people keep large tiles")
        compare(control("sourceStatus:set-a2").text, "Nobody watching")
        keyClick(Qt.Key_Up)
        keyClick(Qt.Key_Up)
        compare(fixture.called("focusNavBar").length, 0, "the nav bar waits until someone is chosen")
    }

    function test_issueLines() {
        mixedSources()
        open()
        compare(control("issueText:addons_blocked").text, "1 add-on needs a streaming server: Example Add-on")
        compare(control("issueText:addons_unused").text, "1 add-on isn't used by Spool")
        compare(findChild(control("sourceCard:set-a2"), "issueText:sign_in_required"), null,
                "the status already says sign in is needed")
        compare(control("sourceStatus:set-a2").text, "Sign in needed")
    }

    function test_everyStopIsATouchTarget_data() {
        return [
                    {
                        tag: "phone",
                        profile: "phone"
                    },
                    {
                        tag: "fold",
                        profile: "fold"
                    }
                ]
    }
    function test_everyStopIsATouchTarget(data) {
        useProfile(data.profile, false)
        twoPeople()
        open()
        const target = ThemeModule.Metrics.touchTargetPx
        verify(target >= 44)
        const stops = []
        for (const row of page.focusRows()) {
            if (row.length !== undefined)
                stops.push(...row)
            else
                stops.push(row)
        }
        verify(stops.length >= 8)
        for (const stop of stops) {
            verify(stop.width >= target, stop.focusKey + " is " + stop.width + " wide")
            verify(stop.height >= target, stop.focusKey + " is " + stop.height + " high")
        }
    }

    // Six services, the longest description among them, and the link line.
    function openWelcome() {
        const names = ["Emby", "Jellyfin", "Plex", "Stremio", "Open Movies", "This computer"]
        fixture.store.linksAllowed = true
        fixture.store.official = names.map((name, index) => ({
            id: "example.service" + index,
            name: name,
            summary: index === 3 ? "Your account: add-ons, library and progress, with your own streaming server" :
                                   "Your " + name + " server",
            compatible: true,
            installed: true
        }))
        page = createTemporaryObject(addComponent, host)
        verify(page)
        const grid = control("addProviderGrid")
        tryCompare(grid, "count", 6 + fixture.store.community.length)
        tryVerify(() => grid.itemAtIndex(5) !== null && grid.itemAtIndex(5).y > 0)
        return grid
    }

    function test_longWelcomeRowGrows() {
        useProfile("phone")
        const grid = openWelcome()
        const row = grid.itemAtIndex(3)
        const detail = findChild(row, "providerDetail")
        detail.text = "Deine Mediathek, Erweiterungen und dein Fortschritt mit deinem eigenen Streamingserver"
        tryVerify(() => detail.lineCount >= 3 && !detail.truncated)
        verify(row.height > grid.itemAtIndex(2).height)
        verify(row.y + row.height <= grid.itemAtIndex(4).y)
        verify(detail.mapToItem(row, 0, detail.height).y <= row.height)
        const card = detail.parent.parent
        for (const zoom of [100, 120]) {
            ThemeModule.Metrics.zoomPercent = zoom
            tryVerify(() => !detail.truncated && card.height - detail.mapToItem(card, 0, detail.height).y
                            >= ThemeModule.Metrics.scaled(12))
        }
    }

    function test_welcomeFitsAPhone() {
        useProfile("phone")
        const grid = openWelcome()
        compare(grid.columns, 1)
        const link = control("addProviderLink")
        tryVerify(() => link.visible && link.height >= ThemeModule.Metrics.touchTargetPx)
        tryVerify(() => link.mapToItem(host, 0, link.height).y <= host.height, 5000, "the link line is on the page")
        for (let i = 0; i < 6; ++i) {
            const row = grid.itemAtIndex(i)
            verify(row.height >= ThemeModule.Metrics.touchTargetPx)
            const detail = findChild(row, "providerDetail")
            tryVerify(() => detail.width > 0 && !detail.truncated, 5000, "full description in row " + i)
        }
        // Folding the phone out turns the rows into cards, and back.
        useProfile("fold")
        tryVerify(() => grid.columns > 1)
        const detail = findChild(grid.itemAtIndex(3), "providerDetail")
        tryCompare(detail, "lineCount", 2)
        useProfile("phone")
        tryCompare(grid, "columns", 1)
    }

    // 320 dp is a small phone, or a larger one set to a large "Display size".
    function test_welcomeOnANarrowPhone_data() {
        return [
                    {
                        "tag": "320",
                        "width": 320,
                        "height": 640
                    },
                    {
                        "tag": "360",
                        "width": 360,
                        "height": 800
                    }
                ]
    }
    function test_welcomeOnANarrowPhone(data) {
        useProfile("phone")
        host.width = data.width
        host.height = data.height
        ThemeModule.Metrics.viewportWidth = data.width
        ThemeModule.Metrics.viewportHeight = data.height
        fixture.store.community = [
                    {
                        "id": "example.community",
                        "name": "Harbour Films",
                        "summary": "Films from the harbour",
                        "compatible": true,
                        "installed": true,
                        "updateAvailable": true,
                        "version": "2.10.0"
                    }
                ]
        const grid = openWelcome()
        tryCompare(grid, "count", 7)
        const title = control("addProviderTitle")
        const whole = item => item.width > 0 && !item.truncated && item.mapToItem(host, item.width, 0).x <= host.width
        compare(title.text, "Welcome to Spool")
        tryVerify(() => whole(title), 5000, "the whole heading")
        for (let i = 0; i < 7; ++i) {
            const name = findChild(grid.itemAtIndex(i), "providerName")
            tryVerify(() => whole(name), 5000, "the whole name in row " + i + ": " + name.text)
        }
        const update = findChild(grid.itemAtIndex(6), "providerUpdate")
        tryVerify(() => update.visible && whole(update), 5000, "the whole update line")
        screenshot.save(testCase, host, "welcome-narrow-" + data.tag)
        // With an account the heading shares its line with the way back.
        fixture.providers.hasAccounts = true
        tryCompare(title, "text", "Add an account")
        tryVerify(() => whole(title), 5000, "the whole heading beside the way back")
        fixture.providers.hasAccounts = false
    }

    function test_welcomeOnAShortPage() {
        useProfile("phone")
        host.width = 915
        host.height = 412
        ThemeModule.Metrics.viewportWidth = 915
        ThemeModule.Metrics.viewportHeight = 412
        const grid = openWelcome()
        compare(grid.columns, 2)
        // The link comes into view with the focus, however short the page.
        host.height = 260
        grid.forceActiveFocus()
        grid.currentIndex = 5
        page.routeKey(Qt.Key_Down, "press", false)
        const link = control("addProviderLink")
        verify(link.activeFocus)
        const top = link.mapToItem(host, 0, 0).y
        verify(top >= 0 && top + link.height <= host.height, String(top))
    }

    function test_welcomeScreenshots_data() {
        return test_screenshots_data()
    }
    function test_welcomeScreenshots(data) {
        useProfile(data.profile)
        openWelcome()
        screenshot.save(testCase, host, "welcome-" + data.tag)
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
        mixedSources()
        open()
        verify(control("sourceCard:set-a3").visible)
        screenshot.save(testCase, host, "list-" + data.tag)
        twoPeople()
        wait(50)
        screenshot.save(testCase, host, "list-strip-" + data.tag)
    }
}
