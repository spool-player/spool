import QtQuick
import QtTest
import Spool

TestCase {
    id: testCase
    name: "ServerLogin"
    width: 1920
    height: 1080
    visible: true
    when: windowShown
    property var providerContext: provider
    readonly property string rejection:
        "Wrong username or password. Check your account name and enter your password again to sign in to this server."
    property var savedMetrics
    property bool savedTextEntry

    QtObject {
        id: provider
        property string moduleId: "fixture.signin"
        property bool closed: false
        property var capabilities: ({})
        property var pending: null
        property var completions: []
        property var arguments: ({})
        property var candidates
        property var probes
        property var failures
        property var credentials
        property int attempts: 0
        property int starts: 0
        property bool failNextStart: false
        property string startError: ""
        property string networkCause: ""
        property int polls: 0
        property string pollError: ""
        property var pollResult: ({
                                      authenticated: false
                                  })

        function request(operation, args) {
            if (operation === "serverCandidates")
                return Promise.resolve({
                                           servers: candidates
                                       })
            if (operation === "probe") {
                probes.push(args.server)
                if (failures.length) {
                    const result = Promise.reject(failures.shift())
                    result.networkCause = networkCause
                    return result
                }
                return Promise.resolve({
                                           name: "Test server",
                                           server: args.server,
                                           users: []
                                       })
            }
            if (operation === "start" && startError)
                return Promise.reject(startError)
            if (operation === "start" && failNextStart) {
                failNextStart = false
                return Promise.reject("network_error")
            }
            if (operation === "start")
                return Promise.resolve({
                                           code: String(++starts).padStart(6, "0"),
                                           secret: "fixture-" + starts
                                       })
            if (operation === "poll") {
                ++polls
                return pollError ? Promise.reject(pollError) : Promise.resolve(pollResult)
            }
            if (operation === "authenticate") {
                credentials = args;
                ++attempts
                const request = new Promise((resolve, reject) => pending = {
                    resolve: resolve,
                    reject: reject
                })
                request.networkCause = networkCause
                return request
            }
            return Promise.reject("unexpected_operation")
        }
        property var consent: null
        function allowOrigin(address) {
            if (address !== "http://fixture.invalid")
                return Promise.resolve({})
            return new Promise((resolve, reject) => consent = {
                resolve: resolve,
                reject: reject,
                origin: address
            })
        }
        function complete(account) {
            completions = completions.concat([account])
        }
    }

    Loader {
        id: prompt
        anchors.fill: parent
        active: !!provider.consent
        z: 1
        sourceComponent: NetworkConsentDialog {
            request: ({
                          kind: "signIn",
                          origin: provider.consent ? provider.consent.origin : ""
                      })
            onAccepted: {
                provider.consent.resolve({})
                provider.consent = null
            }
            onDismissed: {
                provider.consent.reject("origin_denied")
                provider.consent = null
            }
        }
    }

    Component {
        id: loginComponent
        ServerLogin {
            provider: testCase.providerContext
            codeStartOperation: "start"
            codePollOperation: "poll"
            errorMessages: ({
                                invalid_credentials: testCase.rejection
                            })
        }
    }

    SignalSpy {
        id: announcements
        target: accessibilityProbe
        signalName: "announcement"
    }

    function initTestCase() {
        savedMetrics = {}
        for (const key of ["viewportWidth", "viewportHeight", "mobileLayout", "baselinePx", "zoomPercent",
                           "keyboardFocusActive"])
            savedMetrics[key] = Metrics[key]
        savedTextEntry = Theme.textEntryFollowsFocus
        verify(announcements.valid)
    }

    function init() {
        provider.consent = null
        provider.arguments = {}
        provider.candidates = ["https://fixture.invalid"]
        provider.probes = []
        provider.failures = []
        provider.pending = null
        provider.attempts = 0
        provider.starts = 0
        provider.failNextStart = false
        provider.startError = ""
        provider.networkCause = ""
        provider.polls = 0
        provider.pollError = ""
        provider.pollResult = ({
                                   authenticated: false
                               })
        provider.completions = []
        announcements.clear()
        Metrics.viewportWidth = 1920
        Metrics.viewportHeight = 1080
        Metrics.mobileLayout = false
        Metrics.baselinePx = 1440
        Metrics.zoomPercent = 100
        Metrics.keyboardFocusActive = true
        Theme.textEntryFollowsFocus = true
    }

    function cleanupTestCase() {
        for (const key of Object.keys(savedMetrics))
            Metrics[key] = savedMetrics[key]
        Theme.textEntryFollowsFocus = savedTextEntry
    }

    function findItem(item, predicate) {
        if (predicate(item))
            return item
        for (const child of item.children || []) {
            const found = findItem(child, predicate)
            if (found)
                return found
        }
        return null
    }

    function accessibleItem(item, name) {
        return findItem(item, child => !child.Accessible.ignored && child.Accessible.name === name)
    }

    function field(view, name) {
        const row = findItem(view, child => child.accessibleName === name)
        verify(row, "expected text field row: " + name)
        // Qt may clear a password input's attached name when accessibility is
        // active. Locate the editor through its labelled row instead.
        const editor = findItem(row, child => child !== row && typeof child.echoMode === "number")
        verify(editor, "expected text editor: " + name)
        return editor
    }

    function form(width = 1000, height = 800) {
        const view = createTemporaryObject(loginComponent, testCase, {
                                               width: width,
                                               height: height
                                           })
        verify(view)
        view.connect("fixture.invalid")
        tryCompare(view, "step", "account")
        tryVerify(() => field(view, "Username").activeFocus || field(view, "Username").parent.activeFocus)
        return view
    }

    function rejectPassword(view) {
        const username = field(view, "Username")
        const password = field(view, "Password")
        username.text = "member"
        password.text = "incorrect-password"
        password.forceActiveFocus()
        keyClick(Qt.Key_Return)
        tryVerify(() => provider.pending !== null)
        provider.pending.reject("invalid_credentials")
        // Wait for the rejection frame before tryCompare can process it.
        // Once the form settles there need not be another frame.
        verify(waitForRendering(view))
        tryCompare(view, "error", rejection)
        tryCompare(view, "busy", false)
        verify(waitForPolish(view.Window.window))
        return {
            username: username,
            password: password,
            error: accessibleItem(view, rejection)
        }
    }

    function fullyVisible(item, view) {
        const bounds = item.mapToItem(view, 0, 0, item.width, item.height)
        return bounds.x >= -1 && bounds.y >= -1 && bounds.x + bounds.width <= view.width + 1 && bounds.y + bounds.height
                <= view.height + 1
    }

    function startProbe(candidates, failures = []) {
        provider.candidates = candidates
        provider.failures = failures
        const view = createTemporaryObject(loginComponent, testCase, {
                                               width: Metrics.viewportWidth,
                                               height: Metrics.viewportHeight
                                           })
        verify(view)
        view.connect(candidates[0])
        return view
    }

    function test_tlsStopsSearch() {
        provider.networkCause = "tls_error"
        const view = startProbe(["https://fixture.invalid", "http://fixture.invalid"], ["network_error"])
        tryCompare(view, "busy", false)
        compare(provider.probes.length, 1)
        compare(view.step, "server")
        verify(view.error.length > 0)
    }

    QtObject {
        id: decisions
        signal endpointResolved(string authority, bool trusted)
        function authority(candidate) {
            return candidate
        }
    }

    function test_trustRetriesOnlyTheSameEndpoint() {
        provider.networkCause = "tls_error"
        const secure = "https://fixture.invalid"
        const view = startProbe([secure, "http://fixture.invalid"], ["network_error"])
        view.trustController = decisions
        tryCompare(view, "busy", false)
        decisions.endpointResolved("https://another.invalid", true)
        compare(view.busy, false)
        provider.candidates = [secure]
        decisions.endpointResolved(secure, true)
        tryCompare(view, "step", "account")
        compare(provider.probes, [secure, secure])
    }

    function test_addressFocusAfterConsentFailure() {
        Theme.textEntryFollowsFocus = false
        const view = startProbe(["http://fixture.invalid"], ["network_error"])
        tryVerify(() => !!prompt.item)
        const go = findItem(prompt.item, item => item.text === "Go on without encryption" && item.clicked)
        go.forceActiveFocus()
        go.clicked()
        tryCompare(view, "busy", false)
        tryVerify(() => findItem(view, item => item.accessibleName === "Server address").activeFocus)
    }

    function test_httpConsent_data() {
        return [
                    {
                        tag: "explicit"
                    },
                    {
                        tag: "fallback",
                        fallback: true
                    },
                    {
                        tag: "phone",
                        phone: true
                    }
                ]
    }

    function test_httpConsent(data) {
        if (data.phone) {
            Metrics.mobileLayout = true
            Metrics.viewportWidth = 390
            Metrics.viewportHeight = 844
            Metrics.baselinePx = 844
        }
        const plain = "http://fixture.invalid"
        const view = data.fallback ? startProbe(["https://fixture.invalid", plain], ["network_error"]) : startProbe(
                                         [plain])
        tryVerify(() => !!prompt.item)
        compare(view.step, "server")
        compare(provider.probes.length, data.fallback ? 1 : 0)
        compare(provider.starts, 0)
        compare(provider.attempts, 0)
        tryVerify(() => !!findItem(prompt.item, item => item.text === "Cancel" && item.activeFocus))
        if (data.fallback) {
            prompt.item.activate()
            tryCompare(view, "busy", false)
            compare(view.error, "")
            compare(view.step, "server")
            compare(provider.probes.length, 1)
            return
        }
        findItem(prompt.item, item => item.text === "Go on without encryption" && item.clicked).clicked()
        tryCompare(view, "step", "account")
        compare(provider.probes.length, 1)
    }

    function test_reconnectChecksIdentityBeforeSignIn() {
        provider.arguments = {
            setupContext: {
                purpose: "reconnect",
                serverId: "original"
            }
        }
        const view = startProbe(["https://fixture.invalid"])
        tryCompare(view, "busy", false)
        compare(view.step, "server")
        verify(view.error.includes("different server"))
        verify(view.error.includes("remove this account and add it"))
        compare(provider.starts, 0)
    }

    function test_homeAddresses() {
        for (const host of ["box", "box.lan", "box.local", "box.home", "box.internal", "192.168.1.7", "[fd00::1]"]) {
            const view = startProbe(["http://" + host])
            tryCompare(view, "step", "account")
            view.destroy()
        }
    }

    function test_addressErrors_data() {
        const cases = []
        for (const code of ["301", "302", "307", "308", "401", "403"])
            cases.push({
                           tag: code,
                           code: code
                       })
        return cases
    }

    function test_addressErrors(data) {
        const view = startProbe(["https://fixture.invalid", "http://fixture.invalid"], ["http_" + data.code])
        tryCompare(view, "busy", false)
        compare(provider.probes.length, 1)
        verify(view.error.includes(data.code.startsWith("3") ? "redirects" : "its own sign-in"))
    }

    function test_trimNameOnly() {
        const view = form()
        view.signIn(" member ", " pass ")
        tryCompare(provider, "attempts", 1)
        verify(provider.credentials.username === "member" && provider.credentials.password === " pass ")
    }

    function test_placementAndWrapping_data() {
        return [
                    {
                        tag: "desktop",
                        width: 1000,
                        height: 800,
                        mobile: false,
                        zoom: 100
                    },
                    {
                        tag: "narrow-mobile",
                        width: 320,
                        height: 640,
                        mobile: true,
                        zoom: 100
                    },
                    {
                        tag: "tv",
                        width: 1920,
                        height: 1080,
                        mobile: false,
                        zoom: 100
                    },
                    {
                        tag: "mobile-large-text",
                        width: 360,
                        height: 720,
                        mobile: true,
                        zoom: 180
                    }
                ]
    }

    function test_placementAndWrapping(data) {
        Metrics.viewportWidth = data.width
        Metrics.viewportHeight = data.height
        Metrics.mobileLayout = data.mobile
        Metrics.baselinePx = data.mobile ? 720 : 1440
        Metrics.zoomPercent = data.zoom
        const view = form(data.width, data.height)
        const items = rejectPassword(view)
        const error = items.error
        verify(error)
        const submit = accessibleItem(view, "Sign in")
        verify(submit)
        const passwordRow = items.password.parent
        const icon = findItem(error, child => child.name === "error_outline")
        const caption = findItem(error, child => child.text === rejection && typeof child.lineCount === "number")
        verify(icon && caption)
        // The wrapped caption feeds its height back through the RowLayout into
        // the ColumnLayout, which can take more than one polish pass (and more
        // than one frame) after the metrics change to converge. Read geometry
        // only once the layout has settled; one that never settles still fails.
        tryVerify(() => error.height > 0 && error.y >= passwordRow.y + passwordRow.height && submit.y >= error.y
                        + error.height && caption.x >= icon.x + icon.width && caption.x + caption.width <= error.width + 1,
        5000, "account form layout settles")
        compare(error.parent, passwordRow.parent)
        compare(submit.parent, error.parent)
        const rows = error.parent.children.filter(child => child.visible && child.height > 0)
        compare(rows.indexOf(error), rows.indexOf(passwordRow) + 1, "error immediately follows Password")
        compare(rows.indexOf(submit), rows.indexOf(error) + 1, "Sign in immediately follows the error")
        verify(error.y >= passwordRow.y + passwordRow.height)
        verify(submit.y >= error.y + error.height)

        verify(icon && icon.visible && icon.width > 0 && icon.height > 0)
        verify(caption)
        compare(icon.iconSize, Metrics.scaled(24))
        compare(icon.iconColor, Theme.errorText)
        compare(caption.color, Theme.errorText)
        compare(caption.font.pixelSize, Metrics.bodySizePx)
        compare(caption.wrapMode, Text.WordWrap)
        tryVerify(() => caption.lineCount > 1)
        compare(caption.truncated, false)
        compare(caption.text, rejection)
        verify(caption.x >= icon.x + icon.width)
        verify(caption.x + caption.width <= error.width + 1)
        tryVerify(() => fullyVisible(error, view) && fullyVisible(items.password, view))
        compare(items.username.text, "member")
        verify(items.password.activeFocus)
    }

    function test_accessibilityAndAnnouncement() {
        const view = form()
        const items = rejectPassword(view)
        const error = items.error
        compare(error.Accessible.role, Accessible.AlertMessage)
        compare(error.Accessible.name, rejection)
        verify(error.Accessible.description.length > 0)
        compare(error.Accessible.focusable, false)
        compare(error.activeFocusOnTab, false)
        const output = accessibilityProbe.inspect(error)
        compare(output.role, Accessible.AlertMessage)
        compare(output.name, rejection)
        compare(output.description, error.Accessible.description)
        compare(output.focusable, false)
        compare(output.childCount, 0, "icon and caption are exposed as one alert")
        tryCompare(announcements, "count", 1)
        compare(announcements.signalArguments[0][0], error)
        compare(announcements.signalArguments[0][1], rejection)
        compare(announcements.signalArguments[0][2], Accessible.Assertive)
        verify(items.password.activeFocus, "announcing must not move focus")
    }

    function test_reducedViewportKeepsCorrectionAndErrorVisible() {
        const view = form(360, 720)
        const items = rejectPassword(view)
        // Model the available viewport as a software keyboard opens/closes.
        // The offscreen platform has no native keyboard to show.
        for (const height of [280, 420, 720, 300]) {
            view.height = height
            tryVerify(() => fullyVisible(items.password, view) && fullyVisible(items.error, view))
            verify(items.password.activeFocus)
            compare(items.username.text, "member")
        }
        keyClick(Qt.Key_Tab)
        keyClick(Qt.Key_Tab)
        const submit = accessibleItem(view, "Sign in")
        verify(submit.activeFocus)
        tryVerify(() => fullyVisible(submit, view) && fullyVisible(items.error, view))
        keyClick(Qt.Key_Tab, Qt.ShiftModifier)
        keyClick(Qt.Key_Tab, Qt.ShiftModifier)
        verify(items.password.activeFocus)
        tryVerify(() => fullyVisible(items.password, view) && fullyVisible(items.error, view))
    }

    function test_retryClearsErrorAndSuccessKeepsItCleared() {
        const view = form()
        const items = rejectPassword(view)
        tryCompare(announcements, "count", 1)
        compare(items.password.text, "incorrect-password")
        compare(items.password.selectionStart, 0)
        compare(items.password.selectionEnd, items.password.length)
        items.password.text = "corrected-password"
        keyClick(Qt.Key_Return)
        compare(provider.attempts, 2)
        compare(view.error, "")
        compare(items.error.visible, false)
        compare(items.error.Accessible.ignored, true)
        compare(items.username.text, "member")
        verify(items.password.activeFocus)
        provider.pending.resolve({
                                     account: "signed-in"
                                 })
        tryCompare(provider, "completions", [
                       {
                           account: "signed-in"
                       }
                   ])
        compare(view.error, "")
        compare(items.password.text, "", "successful sign-in clears the password")
        compare(items.error.visible, false)
        compare(announcements.count, 1)
    }

    function test_repeatedRejectionIsAnnouncedAgain() {
        const view = form()
        const items = rejectPassword(view)
        tryCompare(announcements, "count", 1)
        items.password.text = "another-attempt"
        keyClick(Qt.Key_Return)
        compare(view.error, "")
        provider.pending.reject("invalid_credentials")
        tryCompare(view, "error", rejection)
        tryCompare(announcements, "count", 2)
        verify(items.password.activeFocus)
        compare(items.username.text, "member")
    }

    function test_tvRetryNavigationSkipsAlert() {
        Theme.textEntryFollowsFocus = false
        const view = form()
        const items = rejectPassword(view)
        const passwordRow = items.password.parent
        compare(items.password.text, "incorrect-password")
        compare(items.password.selectionStart, items.password.length)
        compare(items.password.selectionEnd, items.password.length)
        passwordRow.focusRow()
        verify(passwordRow.activeFocus)
        verify(!items.password.activeFocus)
        keyClick(Qt.Key_Tab)
        verify(accessibleItem(view, "Show Password").activeFocus)
        keyClick(Qt.Key_Tab)
        const submit = accessibleItem(view, "Sign in")
        verify(submit.activeFocus, "the alert is not a keyboard/remote stop")
        tryVerify(() => fullyVisible(submit, view))
        keyClick(Qt.Key_Tab, Qt.ShiftModifier)
        keyClick(Qt.Key_Tab, Qt.ShiftModifier)
        verify(passwordRow.activeFocus)
        view.activate()
        verify(items.password.activeFocus)
        keyClick(Qt.Key_Backspace)
        compare(items.password.text, "incorrect-passwor")
        items.password.text = "corrected-password"
        keyClick(Qt.Key_Return)
        compare(provider.attempts, 2)
        compare(view.error, "")
    }

    function test_rejectionPreservesUsernameCorrectionFocus() {
        const view = form(360, 500)
        const username = field(view, "Username")
        username.text = "member"
        view.signIn(username.text, "incorrect-password")
        username.forceActiveFocus()
        provider.pending.reject("invalid_credentials")
        tryCompare(view, "error", rejection)
        const error = accessibleItem(view, rejection)
        tryVerify(() => fullyVisible(username, view) && fullyVisible(error, view))
        verify(username.activeFocus)
        compare(username.text, "member")
    }

    function test_clearedErrorIsNotAnnouncedLater() {
        const view = form()
        view.error = rejection
        verify(view.back())
        tryCompare(view, "step", "server")
        wait(20)
        compare(view.error, "")
        compare(announcements.count, 0)
        view.fail("invalid_server")
        wait(20)
        compare(announcements.count, 0, "server errors must not announce a hidden account alert")
    }

    TestScreenshot {
        id: screenshots
    }

    Component {
        id: pageBackground
        Rectangle {
            anchors.fill: parent
            color: Theme.bg
            z: -1
        }
    }

    function captureForm(view, name) {
        if (!TestScreenshots.directory)
            return
        createTemporaryObject(pageBackground, view)
        verify(waitForRendering(view))
        screenshots.save(testCase, view, name)
    }

    Component {
        id: linkComponent
        ProviderLinkScreen {
            provider: testCase.providerContext
            title: "Link your account"
        }
    }

    function test_failure_data() {
        return [
                    {
                        tag: "credentials",
                        reason: "http_401",
                        message: "Wrong username or password."
                    },
                    {
                        tag: "refused",
                        reason: "http_403",
                        message: "The server refused this account. It may be locked or limited to certain hours. Ask whoever runs the server."
                    },
                    {
                        tag: "timeout",
                        reason: "operation_timeout",
                        message: "The server took too long to respond. Check your connection and try again."
                    },
                    {
                        tag: "tls",
                        reason: "tls_error",
                        message: "Spool could not verify the server’s certificate. Check the server’s security settings."
                    },
                    {
                        tag: "dns",
                        reason: "host_not_found",
                        message: "Server not found. Check the server address and try again."
                    }
                ]
    }

    function test_failure(data) {
        const view = form()
        const submit = accessibleItem(view, "Sign in")
        const password = field(view, "Password")
        verify(!submit.enabled)
        field(view, "Username").text = "viewer"
        verify(submit.enabled)
        password.text = "sample"
        provider.networkCause = data.tag === "credentials" ? "" : data.reason
        submit.forceActiveFocus()
        submit.clicked()
        compare(password.text, "sample")
        provider.pending.reject(provider.networkCause ? "network_error" : data.reason)
        tryCompare(view, "error", data.message)
        tryCompare(password, "activeFocus", true)
        compare(password.text, "sample")
        compare(password.selectionStart, 0)
        compare(password.selectionEnd, password.length)
        const change = accessibleItem(view, "Change")
        compare(change.kind, "secondary")
        change.clicked()
        compare(password.text, "")
    }

    function test_emptyPassword() {
        const view = form()
        field(view, "Username").text = "viewer"
        keyClick(Qt.Key_Return)
        keyClick(Qt.Key_Return)
        compare(provider.attempts, 1)
        provider.pending.reject("http_401")
        tryCompare(view, "busy", false)
        const submit = accessibleItem(view, "Sign in")
        verify(submit.enabled)
        submit.clicked()
        compare(provider.attempts, 2)
    }

    function test_phoneCorrections() {
        Metrics.mobileLayout = true
        const items = rejectPassword(form(390, 780))
        keyClick(Qt.Key_Backspace)
        compare(items.password.text, "incorrect-passwor")
    }

    function test_profileAndServerChange() {
        const view = form()
        view.server = {
            server: "https://fixture.invalid",
            users: [
                {
                    name: "Bob",
                    hasPassword: true
                }
            ]
        }
        const items = rejectPassword(view)
        findItem(view, item => item.username === "Bob").accepted()
        compare(items.username.text, "Bob")
        compare(items.password.text, "")
        compare(view.error, "")
        items.password.text = "test"
        view.server = {
            server: "https://other.invalid"
        }
        compare(items.password.text, "")
    }

    function test_awayTimeout() {
        const view = form()
        const items = rejectPassword(view)
        view.applicationState = Qt.ApplicationInactive
        const timer = findChild(view, "passwordExpiry")
        verify(timer.running)
        compare(timer.interval, 300000)
        view.applicationState = Qt.ApplicationActive
        compare(items.password.text, "incorrect-password")
        compare(view.error, rejection)
        view.applicationState = Qt.ApplicationInactive
        view.awaySince -= 300001
        view.applicationState = Qt.ApplicationSuspended
        view.applicationState = Qt.ApplicationActive
        compare(items.password.text, "")
        compare(view.error, "")
        items.password.text = "test"
        timer.interval = 1
        view.visible = false
        tryCompare(items.password, "text", "")
    }

    function test_passwordTimerClearsRejection() {
        const view = form()
        const password = field(view, "Password")
        password.text = "sample"
        view.signIn("viewer", password.text)
        provider.pending.reject("http_401")
        tryCompare(view, "error", "Wrong username or password.")
        findChild(view, "passwordExpiry").interval = 1
        view.visible = false
        tryCompare(password, "text", "")
        compare(view.error, "")
    }

    function test_visibleInactiveDesktop() {
        const view = form()
        view.startCode()
        tryCompare(view, "code", "000001")
        const timer = findChild(view, "signInCodePoll")
        view.applicationState = Qt.ApplicationInactive
        verify(timer.running)
        const tv = Platform.isTV
        const mobile = Platform.isMobile
        try {
            Platform.isTV = true
            verify(!timer.running)
            Platform.isTV = false
            Platform.isMobile = true
            verify(!timer.running)
        } finally {
            Platform.isTV = tv
            Platform.isMobile = mobile
        }
        view.applicationState = Qt.ApplicationHidden
        verify(!timer.running)
    }

    function test_passwordFailureKeepsCode() {
        const view = form()
        view.startCode()
        tryCompare(view, "code", "000001")
        rejectPassword(view)
        compare(view.code, "000001")
        verify(findChild(view, "signInCodePoll").running)
    }

    function test_codeDiesTwice_data() {
        return test_linkLayout_data()
    }

    function test_codeDiesTwice(data) {
        const view = layoutForm(data)
        view.codeLabel = "Quick Connect"
        view.codeEnabledField = "enabled"
        view.server = {
            server: "https://fixture.invalid",
            enabled: true
        }
        view.startCode()
        tryCompare(view, "code", "000001")
        provider.pollError = "http_404"
        view.pollCode()
        tryCompare(view, "code", "000002")
        view.pollCode()
        tryCompare(view, "busy", false)
        tryCompare(view, "error", "The server rejected two new codes. Try again later.")
        compare(provider.starts, 2)
        compare(view.code, "")
        verify(!findChild(view, "signInCodePoll").running)
        const retry = accessibleItem(view, "Use Quick Connect")
        verify(retry.enabled && retry.visible)
        tryVerify(() => fullyVisible(retry, view))
        captureForm(view, "expired-twice-" + data.tag)
        retry.clicked()
        tryCompare(view, "code", "000003")
        view.pollCode()
        tryCompare(view, "code", "000004")
    }

    function test_expiredWhileHidden() {
        const view = form()
        // Only the polls below count, however long a round takes.
        findChild(view, "signInCodePoll").interval = 3600000
        let asked = Date.now()
        view.startCode()
        tryCompare(view, "code", "000001")
        provider.pollError = "http_404"
        // Simulate time passing while the phone browser is foregrounded.
        // A late first poll must also break a run of immediate rejections.
        for (const age of [31000, 31000, 2000, 31000, 2000]) {
            const expected = provider.starts + 1
            verify(view.firstPollUntil >= asked + 30000 && view.firstPollUntil <= Date.now() + 30000)
            view.visible = false
            asked = Date.now()
            view.firstPollUntil = asked + 30000 - age
            view.visible = true
            view.pollCode()
            tryCompare(provider, "starts", expected)
            tryCompare(view, "busy", false)
            compare(view.error, "")
        }
    }

    function test_rejectionKeepsEditingFocus_data() {
        return [
                    {
                        tag: "username",
                        label: "Username"
                    },
                    {
                        tag: "password",
                        label: "Password"
                    }
                ]
    }

    function test_rejectionKeepsEditingFocus(data) {
        const view = form()
        view.codeLabel = "Quick Connect"
        view.codeEnabledField = "enabled"
        view.server = {
            server: "https://fixture.invalid",
            enabled: true
        }
        view.startCode()
        tryCompare(view, "code", "000001")
        provider.pollError = "http_404"
        view.pollCode()
        tryCompare(view, "code", "000002")
        const editor = field(view, data.label)
        editor.forceActiveFocus()
        view.pollCode()
        tryVerify(() => !!view.error)
        verify(editor.activeFocus)
    }

    function test_restartDuringRenewal_data() {
        return [
                    {
                        tag: "recovers",
                        recovers: true
                    },
                    {
                        tag: "offline",
                        recovers: false
                    }
                ]
    }

    function test_restartDuringRenewal(data) {
        const view = form()
        view.startCode()
        tryCompare(view, "code", "000001")
        provider.pollError = "http_404"
        provider.startError = "http_404"
        view.pollCode()
        const timer = findChild(view, "signInCodePoll")
        let elapsed = 0
        for (const delay of [4000, 8000, 16000, 32000]) {
            tryCompare(view, "pollDelay", delay, 500)
            verify(timer.running)
            compare(view.error, "")
            elapsed += delay
            if (data.recovers && elapsed >= 20000) {
                provider.startError = ""
                provider.pollError = ""
            }
            timer.triggered()
            if (!provider.startError)
                break
        }
        if (data.recovers) {
            tryCompare(view, "code", "000002")
            compare(view.pollDelay, 2000)
            compare(view.error, "")
        } else {
            compare(elapsed, 60000)
            tryCompare(view, "error", "Could not get a code from the server. Try again later.")
            verify(!timer.running)
            provider.startError = ""
            view.startCode()
            tryCompare(view, "code", "000002")
        }
    }

    function test_retryFailedReplacement() {
        const view = form()
        view.startCode()
        tryCompare(view, "code", "000001")
        provider.pollError = "http_410"
        provider.failNextStart = true
        view.pollCode()
        tryVerify(() => !provider.failNextStart && !view.busy)
        view.visible = false
        const timer = findChild(view, "signInCodePoll")
        verify(!timer.running)
        view.visible = true
        verify(timer.running)
        timer.interval = 1
        provider.pollError = ""
        tryCompare(view, "code", "000002")
        tryCompare(announcements, "count", 1)
    }

    function test_returnFromChoicesIsNotExpiry() {
        const view = createTemporaryObject(linkComponent, testCase, {
                                               width: 1000,
                                               height: 800
                                           })
        view.code = "FIRST"
        view.code = ""
        view.choices = [
                    {
                        name: "Profile"
                    }
                ]
        view.choices = []
        view.code = "SECOND"
        wait(30)
        compare(announcements.count, 0)
    }

    function test_profileAndPasswordLayout() {
        const view = form()
        view.server = {
            name: "Test server",
            server: "https://fixture.invalid",
            users: [
                {
                    name: "Audit Viewer",
                    hasPassword: true
                }
            ]
        }
        const label = findItem(view, item => item.text === "Audit Viewer")
        verify(label)
        tryCompare(label, "lineCount", 2)
        verify(!label.truncated)
        compare(field(view, "Username").parent.label, "Username")
        compare(field(view, "Password").parent.label, "Password")
    }

    function test_codeRenewal_data() {
        return [
                    {
                        tag: "unknown",
                        reason: "http_404"
                    },
                    {
                        tag: "gone",
                        reason: "http_410"
                    },
                    {
                        tag: "expired",
                        reason: ""
                    }
                ]
    }

    function test_codeRenewal(data) {
        const view = form()
        view.startCode()
        tryCompare(view, "code", "000001")
        provider.pollError = data.reason
        provider.pollResult = {
            expired: true
        }
        view.pollCode()
        tryCompare(view, "code", "000002", 1000)
        tryCompare(announcements, "count", 1)
        compare(announcements.signalArguments[0][1], "New code. The last one ran out.")
        verify(findItem(view, item => item.visible && item.text === "New code. The last one ran out."))
        view.back()
        compare(view.secret, "")
    }

    function test_pollPausesAndBacksOff() {
        const view = form()
        view.startCode()
        tryCompare(view, "code", "000001")
        view.visible = false
        wait(2150)
        compare(provider.polls, 0)
        provider.pollError = "network_error"
        view.visible = true
        tryCompare(provider, "polls", 1, 3000)
        const timer = findChild(view, "signInCodePoll")
        verify(timer)
        tryCompare(timer, "interval", 4000)
        view.pollCode()
        tryCompare(timer, "interval", 8000)
        provider.pollError = ""
        view.pollCode()
        tryCompare(timer, "interval", 2000)
    }

    function test_remoteSecret_data() {
        return [
                    {
                        tag: "password",
                        label: "Password"
                    },
                    {
                        tag: "pin",
                        label: "PIN"
                    }
                ]
    }

    function test_remoteSecret(data) {
        Theme.textEntryFollowsFocus = false
        const view = data.label === "PIN" ? createTemporaryObject(linkComponent, testCase, {
                                                                      width: 900,
                                                                      height: 700,
                                                                      pinRequired: true
                                                                  }) : form()
        const editor = field(view, data.label)
        editor.text = "1234"
        editor.parent.focusRow()
        const eye = accessibleItem(view, "Show " + data.label)
        verify(!eye.activeFocus)
        keyClick(Qt.Key_Right)
        verify(eye.activeFocus)
        keyClick(Qt.Key_Return)
        compare(editor.echoMode, TextInput.Normal)
        keyClick(Qt.Key_Return)
        compare(editor.echoMode, TextInput.Password)
        keyClick(Qt.Key_Left)
        verify(editor.parent.activeFocus)
    }

    function test_linkLayout_data() {
        return [
                    {
                        tag: "tv",
                        tv: true,
                        zoom: 100
                    },
                    {
                        tag: "tv-large",
                        tv: true,
                        zoom: 150
                    },
                    {
                        tag: "phone",
                        tv: false,
                        zoom: 100
                    }
                ]
    }

    function test_signInLayout_data() {
        return test_linkLayout_data()
    }

    function layoutForm(data) {
        Metrics.mobileLayout = !data.tv
        Metrics.viewportWidth = data.tv ? 1920 : 412
        Metrics.viewportHeight = data.tv ? 1080 : 915
        Metrics.baselinePx = data.tv ? 1440 : 720
        Metrics.zoomPercent = data.zoom
        Theme.textEntryFollowsFocus = !data.tv
        return form(Metrics.viewportWidth, Metrics.viewportHeight)
    }

    function test_signInLayout(data) {
        const view = layoutForm(data)
        field(view, "Username").text = "Viewer"
        const password = field(view, "Password")
        password.text = "example"
        const signIn = accessibleItem(view, "Sign in")
        signIn.forceActiveFocus()
        signIn.clicked()
        provider.pending.reject("http_401")
        verify(waitForRendering(view))
        tryCompare(view, "error", "Wrong username or password.")
        tryVerify(() => password.activeFocus || password.parent.activeFocus)
        verify(waitForPolish(view.Window.window))
        for (const text of ["Test server", "https://fixture.invalid"]) {
            const label = findItem(view, item => item.text === text && item.visible)
            compare(label.font.pixelSize, Metrics.bodySizePx)
        }
        const alert = accessibleItem(view, view.error)
        const caption = findItem(alert, item => item.text === view.error)
        verify(Math.abs(caption.y + caption.height / 2 - alert.height / 2) <= 1)
        captureForm(view, "sign-in-" + data.tag)
    }

    function test_linkLayout(data) {
        const wasTv = Platform.isTV
        const wasAndroid = Platform.isAndroid
        try {
            Platform.isTV = data.tv
            Platform.isAndroid = !data.tv
            Metrics.mobileLayout = !data.tv
            Metrics.viewportWidth = data.tv ? 1920 : 412
            Metrics.viewportHeight = data.tv ? 1080 : 915
            Metrics.baselinePx = data.tv ? 1440 : 720
            Metrics.zoomPercent = data.zoom
            const view = createTemporaryObject(linkComponent, testCase, {
                                                   width: Metrics.viewportWidth,
                                                   height: Metrics.viewportHeight,
                                                   linkUrl: "https://fixture.invalid/pin"
                                               })
            view.code = "123456"
            verify(waitForPolish(view.Window.window))
            const retry = accessibleItem(view, "Get a new code")
            verify(retry && retry.visible && retry.enabled && fullyVisible(retry, view))
            const qr = findChild(view, "signInQr")
            if (data.tv) {
                tryCompare(retry, "activeFocus", true)
                const instruction = findItem(view, item => item.visible && item.text
                                                           === "Scan the code, or open the link on your phone or computer and enter this code.")
                const address = findItem(view, item => item.visible && item.text === "fixture.invalid/pin")
                verify(instruction && address && instruction.y + instruction.height <= address.y)
                verify(qr && qr.visible)
                tryCompare(qr, "status", Image.Ready)
                compare(String(qr.source), SignIn.qrCode(view.linkUrl))
                tryVerify(() => qr.width >= 300 && fullyVisible(qr, view))
            } else {
                verify(!qr)
            }
            compare(accessibleItem(view, "Back").kind, "secondary")
            captureForm(view, "link-" + data.tag)
            view.code = ""
            view.error = "This code has expired."
            verify(retry.visible && retry.enabled)
            view.error = ""
            view.code = "345678"
            tryCompare(announcements, "count", 1)
            compare(announcements.signalArguments[0][1], "New code. The last one ran out.")
            const notice = announcements.signalArguments[0][0]
            const digits = findItem(view, item => item.text === "345678")
            tryVerify(() => notice.visible && notice.parent === digits.parent && notice.y >= digits.y + digits.height)
            const timeout = findChild(view, "renewalTimeout")
            compare(timeout.interval, 10000)
            timeout.interval = 10
            tryCompare(notice, "visible", false)
        } finally {
            Platform.isTV = wasTv
            Platform.isAndroid = wasAndroid
        }
    }
}
