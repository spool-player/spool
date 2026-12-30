import QtQuick
import QtTest
import Spool

TestCase {
    id: testCase
    name: "ProviderForms"
    width: 1000
    height: 800
    visible: true
    when: windowShown
    property var providerContext: provider

    QtObject {
        id: provider
        property string moduleId: "spool.local"
        property string component: ""
        property string role: "settings"
        signal finished(var result, bool cancelled)
        property bool closed: false
        property var capabilities: ({
                                        discovery: true
                                    })
        property var arguments: ({
                                     kind: "homePin",
                                     title: "Protected account"
                                 })
        property var rows: []
        property var discovered: []
        property var completions: []
        property var pendingAuthentication: null
        property var pendingAuthenticationRejection: null
        property int authenticationCount: 0
        property var pendingPoll: null
        property bool deferList: false
        property var pendingListResolve: null
        property int closes: 0
        function request(operation, args) {
            if (operation === "checkFolder")
                return Promise.resolve({
                                           available: args.path !== "/missing"
                                       })
            if (operation === "discover")
                return Promise.resolve({
                                           servers: discovered
                                       })
            if (operation === "serverCandidates")
                return Promise.resolve({
                                           servers: ["https://fixture.invalid"]
                                       })
            if (operation === "probe")
                return Promise.resolve({
                                           name: "Living room",
                                           server: "https://fixture.invalid",
                                           users: [],
                                           codeEnabled: true
                                       })
            if (operation === "authenticate") {
                ++authenticationCount
                return new Promise((resolve, reject) => {
                    pendingAuthentication = resolve
                    pendingAuthenticationRejection = reject
                })
            }
            if (operation === "codeStart")
                return Promise.resolve({
                                           code: "123456",
                                           secret: "transient"
                                       })
            if (operation === "codePoll")
                return new Promise(resolve => pendingPoll = resolve)
            return Promise.reject("unexpected_operation")
        }
        function allowOrigin(url) {
            return Promise.resolve({})
        }
        function complete(value) {
            completions = completions.concat([value])
        }
        function cancelLanDiscovery() {
        }
        function close() {
            ++closes
        }
        function requestList(name, args, append) {
            if (deferList)
                return new Promise(resolve => pendingListResolve = resolve)
            return Promise.resolve({
                                       cursor: "",
                                       exhausted: true
                                   })
        }
    }
    Component {
        id: login
        ServerLogin {
            provider: testCase.providerContext
            codeLabel: "Link code"
            codeStartOperation: "codeStart"
            codePollOperation: "codePoll"
            codeEnabledField: "codeEnabled"
        }
    }
    Component {
        id: routedLogin
        KeyRouter {
            id: router
            property alias form: form
            activeTarget: routeAdapter
            textInputActive: InputKeys.isTextInputItem(router.Window.window ? router.Window.window.activeFocusItem :
                                                                              null)

            QtObject {
                id: routeAdapter
                function activate() {
                    form.activate()
                }
                function longPress() {
                    return false
                }
            }

            ServerLogin {
                id: form
                anchors.fill: parent
                provider: testCase.providerContext
                codeLabel: "Link code"
                codeStartOperation: "codeStart"
                codePollOperation: "codePoll"
                codeEnabledField: "codeEnabled"
            }
        }
    }
    Component {
        id: actionPicker
        ProviderActionPicker {
            provider: testCase.providerContext
        }
    }
    Component {
        id: linking
        ProviderLinkScreen {
            provider: testCase.providerContext
            pinRequired: true
        }
    }
    Component {
        id: localFolders
        LocalFolders {
            provider: testCase.providerContext
        }
    }
    Component {
        id: surface
        ProviderSurface {}
    }
    Component {
        id: providerPage
        KeyRouter {
            id: keys
            activeTarget: page
            textInputActive: InputKeys.isTextInputItem(keys.Window.activeFocusItem)
            ProviderScreenPage {
                id: page
                anchors.fill: parent
                shell: ({
                            routeArgs: {
                                context: testCase.providerContext
                            }
                        })
            }
        }
    }
    function test_headerBack_data() {
        return [
                    {
                        tag: "folders",
                        path: "pages/LocalFolders.qml"
                    },
                    {
                        tag: "login",
                        path: "shell/ServerLogin.qml"
                    }
                ]
    }
    function test_headerBack(data) {
        const previous = Metrics.keyboardFocusActive
        Metrics.keyboardFocusActive = true
        try {
            provider.component = "qrc:/qt/qml/Spool/qml/" + data.path
            const keys = form(providerPage)
            const back = accessibleItem(keys, "Back")
            verify(back)
            tryVerify(() => keys.activeFocus && keys.Window.activeFocusItem !== keys)
            settleLoginCallbacks()
            for (let i = 0; !back.activeFocus && i < 30; ++i)
                keyClick(Qt.Key_Backtab, Qt.ShiftModifier)
            verify(back.activeFocus)
            keyClick(Qt.Key_Return)
            compare(provider.closes, 1)
        } finally {
            Metrics.keyboardFocusActive = previous
        }
    }
    Component {
        id: forwardingParent
        Item {
            property Item child
            property int calls: 0
            function activate() {
                // A provider login can hold focus while its form is loading.
                if (++calls < 5)
                    child.activate()
            }
        }
    }
    function test_activationStaysInsideForm_data() {
        return [
                    {
                        tag: "link",
                        component: linking
                    },
                    {
                        tag: "surface",
                        component: surface
                    },
                    {
                        tag: "server",
                        component: login
                    },
                    {
                        tag: "folders",
                        component: localFolders
                    },
                    {
                        tag: "picker",
                        component: actionPicker
                    }
                ]
    }
    function test_activationStaysInsideForm(data) {
        const host = form(forwardingParent)
        host.child = createTemporaryObject(data.component, host, {
                                               width: host.width,
                                               height: host.height
                                           })
        verify(host.child)
        settleLoginCallbacks()
        host.forceActiveFocus()
        compare(host.Window.activeFocusItem, host)
        host.activate()
        compare(host.calls, 1)
        compare(provider.completions.length, 0)
        testCase.forceActiveFocus()
        settleLoginCallbacks()
    }
    function test_pickerWithNoFocusedControl() {
        provider.arguments = {
            kind: "download",
            variants: [
                {
                    title: "Video"
                }
            ]
        }
        const picker = form(actionPicker)
        picker.forceActiveFocus()
        if (picker.Window.activeFocusItem !== picker)
            picker.Window.activeFocusItem.focus = false
        compare(picker.Window.activeFocusItem, picker)
        verify(!picker.routeKey(Qt.Key_Return, "press", false))
        picker.activate()
        compare(picker.Window.activeFocusItem, picker)
        compare(provider.completions.length, 0)
    }
    function test_linkReadyAfterEarlyOk_data() {
        return [
                    {
                        tag: "tv",
                        tv: true
                    },
                    {
                        tag: "keyboard",
                        tv: false
                    }
                ]
    }
    function test_linkReadyAfterEarlyOk(data) {
        const wasTv = Platform.isTV
        const wasKeyboard = Metrics.keyboardFocusActive
        Platform.isTV = data.tv
        Metrics.keyboardFocusActive = true
        try {
            const page = form(surface)
            const host = createTemporaryObject(forwardingParent, page, {
                                                   width: page.width,
                                                   height: page.height
                                               })
            const link = createTemporaryObject(linking, host, {
                                                   width: host.width,
                                                   height: host.height,
                                                   pinRequired: false,
                                                   backText: "",
                                                   busy: true
                                               })
            host.child = link
            let retries = 0
            link.retryRequested.connect(() => ++retries)
            host.forceActiveFocus()
            host.activate()
            compare(retries, 0)
            link.code = "ABC123"
            link.busy = false
            const retry = accessibleItem(link, "Get a new code")
            tryCompare(retry, "activeFocus", true)
            compare(host.calls, 1)
            host.activate()
            compare(retries, 1)
            link.backText = "Back"
            const back = accessibleItem(link, "Back")
            tryCompare(back, "visible", true)
            verify(page.routeKey(Qt.Key_Down, "press", false))
            tryCompare(back, "activeFocus", true)
            verify(page.routeKey(Qt.Key_Up, "press", false))
            tryCompare(retry, "activeFocus", true)
        } finally {
            Metrics.keyboardFocusActive = wasKeyboard
            Platform.isTV = wasTv
        }
    }
    Component {
        id: startupPreference
        Item {
            id: fixture
            property alias dialog: dialog
            property int confirmations: 0
            property int alternatives: 0
            property int dismissals: 0
            ConfirmationDialog {
                id: dialog
                title: "When Spool starts"
                message: "Open Viewer One on Loopback Home every time, or choose who's watching first?"
                cancelText: "Not now"
                alternativeText: "Choose a profile at startup"
                confirmText: "Always use Viewer One"
                focusConfirm: true
                onAccepted: ++fixture.confirmations
                onAlternativeChosen: ++fixture.alternatives
                onDismissed: ++fixture.dismissals
            }
        }
    }
    function test_startupPreferenceFullTargetsAndRemote_data() {
        return [
                    {
                        tag: "desktop",
                        width: 900
                    },
                    {
                        tag: "portrait",
                        width: 380
                    }
                ]
    }
    function test_startupPreferenceFullTargetsAndRemote(data) {
        const view = createTemporaryObject(startupPreference, testCase, {
                                               width: data.width,
                                               height: 650
                                           })
        verify(view)
        tryVerify(() => view.dialog.buttons[2].activeFocus)
        verify(waitForPolish(view.Window.window))
        view.dialog.routeKey(Qt.Key_Up, "press", false)
        view.dialog.activate()
        compare(view.alternatives, 1)
        const confirm = view.dialog.buttons[2]
        verify(waitForPolish(confirm.Window.window))
        // Exercise the button outside its label, within the rendered target.
        mouseClick(confirm, Math.floor(confirm.width) - 8, Math.floor(confirm.height / 2))
        tryCompare(view, "confirmations", 1)
        compare(view.dismissals, 0)
    }
    function init() {
        provider.completions = []
        provider.pendingAuthentication = null
        provider.pendingAuthenticationRejection = null
        provider.authenticationCount = 0
        provider.pendingPoll = null
        provider.deferList = false
        provider.pendingListResolve = null
        provider.closes = 0
        provider.arguments = {
            kind: "homePin",
            title: "Protected account"
        }
    }
    function form(component) {
        const result = createTemporaryObject(component, testCase, {
                                                 width: 900,
                                                 height: 700
                                             })
        verify(result)
        return result
    }
    function accessibleItem(item, name) {
        if (!item.Accessible.ignored && item.Accessible.name === name)
            return item
        for (const child of item.children || []) {
            const found = accessibleItem(child, name)
            if (found)
                return found
        }
        return null
    }
    function settleLoginCallbacks() {
        // A resolved login promise queues its consumer before this marker;
        // also drain the resulting Qt.callLater focus/discovery callbacks.
        let settled = false
        Promise.resolve().then(() => Qt.callLater(() => settled = true))
        tryVerify(() => settled)
    }
    function test_tvUsernameAcceptStaysOnPasswordRow() {
        const previousFollowsFocus = Theme.textEntryFollowsFocus
        const previousKeyboardFocus = Metrics.keyboardFocusActive
        Theme.textEntryFollowsFocus = false
        Metrics.keyboardFocusActive = true
        try {
            const shell = form(routedLogin)
            shell.form.connect("fixture.invalid")
            tryCompare(shell.form, "step", "account")
            const username = accessibleItem(shell.form, "Username")
            const password = accessibleItem(shell.form, "Password")
            verify(username)
            verify(password)
            const usernameRow = username.parent
            const passwordRow = password.parent
            tryVerify(() => usernameRow.activeFocus && !username.activeFocus)
            keyClick(Qt.Key_Return)
            verify(username.activeFocus)
            username.text = "journey"
            keyClick(Qt.Key_Return)
            verify(passwordRow.activeFocus)
            verify(!password.activeFocus,
                   "accepting Username must land on Password row without re-triggering KeyRouter")
            compare(provider.authenticationCount, 0)
            keyClick(Qt.Key_Return)
            verify(password.activeFocus)
            compare(provider.authenticationCount, 0)
            password.text = "incorrect-password"
            keyClick(Qt.Key_Return)
            tryCompare(provider, "authenticationCount", 1)
        } finally {
            Theme.textEntryFollowsFocus = previousFollowsFocus
            Metrics.keyboardFocusActive = previousKeyboardFocus
        }
    }
    function test_wrappedRejectionKeepsPasswordVisibleWithoutFocusSteal() {
        const view = form(login)
        view.width = 360
        view.height = 280
        view.errorMessages = {
            invalid_credentials:
            "Wrong username or password. Check your account name and enter your password again to sign in to this server."
        }
        view.connect("fixture.invalid")
        tryCompare(view, "step", "account")
        const username = accessibleItem(view, "Username")
        const password = accessibleItem(view, "Password")
        verify(username)
        verify(password)
        tryVerify(() => username.activeFocus || username.parent.activeFocus)
        username.text = "member"
        password.text = "incorrect"
        password.forceActiveFocus()
        tryVerify(() => password.activeFocus)
        keyClick(Qt.Key_Return)
        tryVerify(() => provider.pendingAuthenticationRejection !== null)
        provider.pendingAuthenticationRejection("invalid_credentials")
        tryCompare(view, "busy", false)
        tryCompare(view, "error", view.errorMessages.invalid_credentials)
        compare(username.text, "member")
        const focused = view.Window.activeFocusItem
        verify(password.activeFocus, "expected password activeFocus, got " + (focused ? (focused.Accessible.name
                                                                                         || focused.objectName
                                                                                         || focused) : "null"))
        const error = accessibleItem(view, view.error)
        verify(error)
        compare(error.Accessible.role, Accessible.AlertMessage)
        compare(error.Accessible.focusable, false)
        const caption = error.children.find(child => typeof child.lineCount === "number" && child.text === view.error)
        verify(caption)
        tryVerify(() => caption.lineCount > 1)
        compare(caption.truncated, false)
        tryVerify(() => {
            for (const item of [password, error]) {
                const bounds = item.mapToItem(view, 0, 0, item.width, item.height)
                if (bounds.x < 0 || bounds.y < 0 || bounds.x + bounds.width > view.width || bounds.y + bounds.height
                        > view.height)
                    return false
            }
            return true
        })
        verify(password.activeFocus)
    }
    function test_destructivePickerStartsOnCancel() {
        provider.arguments = {
            kind: "confirm",
            title: "An item"
        }
        const view = form(actionPicker)
        const cancel = accessibleItem(view, "Cancel")
        verify(cancel)
        tryCompare(cancel, "activeFocus", true)
        view.activate()
        compare(provider.closes, 1)
        compare(provider.completions.length, 0)
    }
    function test_backCancelsPendingPasswordLogin() {
        const view = form(login)
        view.connect("fixture.invalid")
        tryCompare(view, "step", "account")
        view.signIn("member", "password")
        tryVerify(() => provider.pendingAuthentication !== null)
        verify(view.back())
        provider.pendingAuthentication({
                                           account: "stale"
                                       })
        settleLoginCallbacks()
        compare(provider.completions.length, 0)
        compare(view.step, "server")
    }
    function test_singleDiscoveredServerOpensOnceByItself() {
        provider.discovered = [
                    {
                        id: "living-room",
                        name: "Living room",
                        address: "https://fixture.invalid"
                    }
                ]
        const view = form(login)
        tryCompare(view, "step", "account")
        // Back is a way out of that guess, not into it again.
        verify(view.back())
        compare(view.step, "server")
        settleLoginCallbacks()
        compare(view.step, "server")
        provider.discovered = []
    }
    function test_cancelledCodeCannotCompleteAccount() {
        const view = form(login)
        view.connect("fixture.invalid")
        tryCompare(view, "step", "account")
        view.startCode()
        tryCompare(view, "code", "123456")
        view.pollCode()
        tryVerify(() => provider.pendingPoll !== null)
        view.cancelCode()
        provider.pendingPoll({
                                 authenticated: true,
                                 account: {
                                     account: "stale"
                                 }
                             })
        settleLoginCallbacks()
        compare(provider.completions.length, 0)
        compare(view.secret, "")
    }
    function test_linkPinClearsBeforeSubmission() {
        const view = form(linking)
        let submitted = ""
        view.pinSubmitted.connect(value => {
            submitted = value
            compare(view.pinText, "")
        })
        view.pinText = "1234"
        view.submitPin()
        compare(submitted, "1234")
    }
    function test_localFoldersAreExplicitAndCombined() {
        const view = form(localFolders)
        compare(view.folders, [])
        view.save()
        compare(provider.completions.length, 0)
        view.addFolder("/media/one")
        tryCompare(view, "folders", ["/media/one"])
        view.addFolder("/media/two")
        tryCompare(view, "folders", ["/media/one", "/media/two"])
        view.addFolder("/media/one")
        view.save()
        tryVerify(() => provider.completions.length === 1)
        compare(provider.completions[0].configuration.folders, ["/media/one", "/media/two"])
    }
    function test_saveTypedFolder() {
        const view = form(localFolders)
        const editor = accessibleItem(view, "Folder path")
        verify(editor)
        editor.text = " /media/one "
        view.save()
        tryVerify(() => provider.completions.length === 1)
        compare(provider.completions[0].configuration.folders, ["/media/one"])
    }
    function test_saveSecondFolder() {
        provider.arguments = {
            configuration: {
                folders: ["/media/one"]
            }
        }
        const view = form(localFolders)
        const editor = accessibleItem(view, "Folder path")
        verify(editor)
        editor.text = "/missing"
        view.save()
        tryVerify(() => view.error.length > 0 || provider.completions.length > 0)
        compare(provider.completions.length, 0)
        compare(editor.text, "/missing")
        editor.text = "/media/two"
        view.save()
        tryVerify(() => provider.completions.length === 1)
        compare(provider.completions[0].configuration.folders, ["/media/one", "/media/two"])
    }
    function test_addToCollectionCreateButtonAndEnter() {
        provider.arguments = {
            kind: "collection",
            itemId: "movie-1"
        }
        const rowsModel = createTemporaryQmlObject('import QtQuick; ListModel {}', testCase)
        rowsModel.append({
                             record: {
                                 id: "col-1",
                                 title: "Sci-Fi"
                             }
                         })
        provider.rows = rowsModel
        const view = form(actionPicker)
        tryVerify(() => !view.busy)
        const field = findChild(view, "actionPickerNameField")
        const createButton = findChild(view, "actionPickerCreateButton")
        const cancelButton = accessibleItem(view, "Cancel")
        verify(field && createButton && cancelButton)
        verify(createButton.visible)
        verify(!createButton.enabled)
        compare(createButton.kind, "primary")
        compare(cancelButton.kind, "secondary")
        compare(view.hidesOverlayCloseButton, true)
        verify(view.preferredOverlayHeight > 0 && view.preferredOverlayHeight < 600)

        field.text = "   "
        verify(!createButton.enabled)
        field.text = "Weekend Queue"
        verify(createButton.enabled)
        createButton.clicked()
        compare(provider.completions.length, 1)
        compare(provider.completions[0].newName, "Weekend Queue")

        field.text = "Road Trip"
        field.accepted()
        compare(provider.completions.length, 2)
        compare(provider.completions[1].newName, "Road Trip")
    }
    function test_addToCollectionFocusWaitsForAsyncLoad() {
        provider.arguments = {
            kind: "collection",
            itemId: "movie-1"
        }
        provider.deferList = true

        // 1. Non-empty async result: never focuses text field while loading, then focuses row 0.
        const rowsModel = createTemporaryQmlObject('import QtQuick; ListModel {}', testCase)
        provider.rows = rowsModel
        const view = form(actionPicker)
        const field = findChild(view, "actionPickerNameField")
        const list = findChild(view, "actionPickerList")
        verify(field && list)
        tryVerify(() => provider.pendingListResolve !== null)
        wait(0)
        verify(!field.activeFocus && !field.editing, "name field must not take focus while targets are loading")
        rowsModel.append({
                             record: {
                                 id: "col-1",
                                 title: "Sci-Fi"
                             }
                         })
        rowsModel.append({
                             record: {
                                 id: "col-2",
                                 title: "Drama"
                             }
                         })
        provider.pendingListResolve({
                                        cursor: "",
                                        exhausted: true
                                    })
        tryVerify(() => list.activeFocus && list.currentIndex === 0)
        view.destroy()
        wait(0)

        // 2. Empty async result: never focuses text field while loading, then focuses field when empty load settles.
        provider.pendingListResolve = null
        const emptyModel = createTemporaryQmlObject('import QtQuick; ListModel {}', testCase)
        provider.rows = emptyModel
        const emptyView = form(actionPicker)
        const emptyField = findChild(emptyView, "actionPickerNameField")
        verify(emptyField)
        tryVerify(() => provider.pendingListResolve !== null)
        wait(0)
        verify(!emptyField.activeFocus && !emptyField.editing,
               "name field must not take focus before empty load finishes")
        provider.pendingListResolve({
                                        cursor: "",
                                        exhausted: true
                                    })
        tryVerify(() => emptyField.activeFocus || emptyField.editing)
        emptyView.destroy()
        wait(0)

        // 3. Viewer starts typing while loading: arriving rows must not steal focus from the field.
        provider.pendingListResolve = null
        const typedModel = createTemporaryQmlObject('import QtQuick; ListModel {}', testCase)
        provider.rows = typedModel
        const typedView = form(actionPicker)
        const typedField = findChild(typedView, "actionPickerNameField")
        const typedList = findChild(typedView, "actionPickerList")
        verify(typedField && typedList)
        tryVerify(() => provider.pendingListResolve !== null)
        typedField.focusRow()
        typedField.text = "Draft"
        tryVerify(() => typedField.activeFocus || typedField.editing)
        typedModel.append({
                              record: {
                                  id: "col-1",
                                  title: "Sci-Fi"
                              }
                          })
        provider.pendingListResolve({
                                        cursor: "",
                                        exhausted: true
                                    })
        tryVerify(() => !typedView.busy)
        wait(0)
        verify(typedField.activeFocus || typedField.editing, "arriving rows must not steal focus after viewer typed")
        verify(!typedList.activeFocus)
    }
}
