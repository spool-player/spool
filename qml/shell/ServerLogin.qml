pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import Spool

// Provider operations supply data; layout, focus, cancellation and forms are
// compiled with Spool. Service-specific linking can occupy the alternate slot.
FocusScope {
    id: root
    property var provider
    readonly property var installedModule: provider ? Providers.modules.find(module => module.id === provider.moduleId) :
                                                      null
    property string serviceName: ""
    property var errorMessages: ({})
    // A provider can resolve its private saved server to public login context.
    property string setupContextOperation: ""
    property string codeLabel: ""
    property string codeStartOperation: ""
    property string codePollOperation: ""
    property string codeInstructions: ""
    property string codeEnabledField: ""
    property string codeAvailableField: ""
    property string alternateLabel: ""
    property Component alternateScreen: null
    property bool alternateActive: false
    property string step: "server"
    property string tlsCandidate: ""
    property string consentHost: ""
    property var answerConsent
    property var trustController: typeof TlsTrust !== "undefined" ? TlsTrust : null

    Connections {
        target: root.trustController
        function onEndpointResolved(authority, trusted) {
            const candidate = root.tlsCandidate
            if (!candidate || root.closed || authority !== root.trustController.authority(candidate))
                return
            root.tlsCandidate = ""
            if (trusted) {
                root.busy = false
                root.connect(candidate)
            }
        }
    }

    function approveServer(candidate) {
        const host = SignIn.unencryptedHost(candidate)
        if (!host || host === consentHost)
            return provider.allowOrigin(candidate)
        consentHost = host
        step = "consent"
        Qt.callLater(() => {
            if (step === "consent")
                cancelConsent.forceActiveFocus()
        })
        return new Promise((resolve, reject) => {
            answerConsent = accepted => {
                answerConsent = null
                step = "server"
                if (accepted && !closed)
                    resolve(provider.allowOrigin(candidate))
                else {
                    consentHost = ""
                    reject("cancelled")
                }
            }
        })
    }
    property var server: ({})
    property var servers: []
    property bool busy: false
    property bool discovering: false
    property bool validAddress: false
    readonly property bool lanAvailable: !closed && provider.capabilities.lanProbe === true
    property bool lanSearching: false
    property string error: ""
    property bool passwordRejected: false
    property string code: ""
    property string secret: ""
    property int generation: 0
    property int validationGeneration: 0
    property int discoveryGeneration: 0
    property int codeGeneration: 0
    property bool polling: false
    property int pollDelay: 2000
    property double firstPollUntil: 0
    property bool previousCodeFailed: false
    property int renewalRetries: 0
    property int applicationState: Qt.application.state
    readonly property bool onScreen: visible && (!Window.window || (Window.window.visible && Window.window.visibility
                                                                    !== Window.Minimized))
    readonly property bool codeActive: onScreen && !alternateActive && !closed && step === "account" && (
                                           applicationState === Qt.ApplicationActive || (applicationState
                                                                                         === Qt.ApplicationInactive &&
                                                                                         !Platform.isTV &&
                                                                                         !Platform.isMobile))
    readonly property string serverAddress: server.server || ""
    onServerAddressChanged: password.text = ""

    // Timers can be suspended with the app. Check the elapsed time again
    // on return, even if the expiry timer never got to run.
    property double awaySince: 0
    readonly property bool away: !onScreen || applicationState !== Qt.ApplicationActive
    onAwayChanged: {
        if (away) {
            password.secretVisible = false
            awaySince = Date.now()
        } else {
            if (awaySince && Date.now() - awaySince >= passwordExpiry.interval)
                password.text = ""
            awaySince = 0
        }
    }
    Timer {
        id: passwordExpiry
        objectName: "passwordExpiry"
        interval: 5 * 60 * 1000
        running: root.away && !!password.text
        onTriggered: password.text = ""
    }

    onClosedChanged: if (closed) {
                         password.text = ""
                         cancelCode()
                     }
    readonly property bool closed: !provider || provider.closed
    readonly property real keyboardInset: {
        if (!Qt.inputMethod.visible)
            return 0
        const keyboard = Qt.inputMethod.keyboardRectangle
        if (keyboard.height <= 0)
            return 0
        const pageBottom = root.mapToItem(null, 0, root.height).y
        return Math.max(0, Math.min(root.height, pageBottom - keyboard.y))
    }

    function revealAccountError() {
        if (!accountError.visible || viewport.height <= 0)
            return
        const margin = Metrics.scaled(12)
        const hiddenTop = Math.max(0, -viewport.mapToItem(null, 0, 0).y)
        const errorBounds = accountError.mapToItem(viewport.contentItem, 0, 0, accountError.width, accountError.height)
        let top = errorBounds.y
        let bottom = errorBounds.y + errorBounds.height
        const focused = InputKeys.focusedChild(root)
        if (focused) {
            const focusBounds = focused.mapToItem(viewport.contentItem, 0, 0, focused.width, focused.height)
            top = Math.min(top, focusBounds.y)
            bottom = Math.max(bottom, focusBounds.y + focusBounds.height)
        }
        let offset = viewport.contentY
        if (bottom > offset + viewport.height - margin)
            offset = bottom - viewport.height + margin
        if (top < offset + hiddenTop + margin)
            offset = top - hiddenTop - margin
        viewport.contentY = Math.max(0, Math.min(viewport.contentHeight - viewport.height, offset))
    }

    onErrorChanged: {
        passwordRejected = false
        if (root.step !== "account" || !root.error.length)
            return
        Qt.callLater(() => {
            if (accountError.visible) {
                accountError.Accessible.announce(root.error, Accessible.Assertive)
                root.revealAccountError()
            }
        })
    }

    Connections {
        target: Qt.inputMethod
        function onVisibleChanged() {
            Qt.callLater(root.revealAccountError)
        }
        function onKeyboardRectangleChanged() {
            Qt.callLater(root.revealAccountError)
        }
        function onAnchorRectangleChanged() {
            Qt.callLater(root.revealAccountError)
        }
    }
    Connections {
        target: root.Window.window
        function onActiveFocusItemChanged() {
            Qt.callLater(root.revealAccountError)
        }
    }

    function validateAddress(input) {
        const stamp = ++validationGeneration
        validAddress = false
        if (!input.trim() || closed)
            return
        provider.request("serverCandidates", {
                             server: input
                         }).then(result => {
                             if (stamp === validationGeneration && !closed)
                                 validAddress = !!result.servers.length
                         }, () => {})
    }
    property bool autoChosen: false
    function mergeServers(found) {
        const merged = servers.slice()
        for (const entry of found) {
            // Only nonempty IDs establish identity; ID-less entries match by
            // address, so unrelated servers never collapse into one row.
            const index = merged.findIndex(row => (entry.id && row.id === entry.id) || (!!entry.address && row.address
                                                                                        === entry.address))
            if (index < 0) {
                merged.push(entry)
                continue
            }
            const row = merged[index]
            // Address matching must retain a server ID learned by an earlier probe.
            if ((!entry.id || entry.id === entry.address) && row.id)
                merged[index] = Object.assign({}, entry, {
                                                  id: row.id
                                              })
            else
                merged[index] = entry
        }
        servers = merged
    }
    function discoverServers() {
        if (discovering || closed || provider.capabilities.discovery !== true || alternateActive || step !== "server")
            return
        discovering = true
        const stamp = discoveryGeneration
        provider.request("discover").then(result => {
            discovering = false
            if (stamp !== discoveryGeneration || closed)
                return
            mergeServers(result.servers || [])
            // One server answering at home is almost always the one; open it
            // unless the viewer has started typing another. Only once, so
            // Back from its sign-in stays on the server list.
            if (!autoChosen && servers.length === 1 && address.text.length === 0 && step === "server" && !busy
                    && servers[0].address) {
                autoChosen = true
                connect(String(servers[0].address))
            }
        }, () => {
            discovering = false
        })
    }
    function cancelLocalSearch() {
        ++discoveryGeneration
        if (lanSearching && !closed)
            provider.cancelLanDiscovery()
        lanSearching = false
    }
    function searchLocalNetwork() {
        if (lanSearching) {
            cancelLocalSearch()
            return
        }
        if (busy || closed)
            return
        const stamp = ++discoveryGeneration
        lanSearching = true
        const cursors = new Set()
        function next(cursor) {
            if (stamp !== discoveryGeneration || closed)
                return
            return provider.request("discoverMore", cursor ? {
                                                                 cursor: cursor
                                                             } : {}).then(result => {
                                                                 if (stamp !== discoveryGeneration || closed)
                                                                     return
                                                                 mergeServers(result.servers || [])
                                                                 if (result.exhausted) {
                                                                     lanSearching = false
                                                                     return
                                                                 }
                                                                 if (!result.cursor || cursors.has(result.cursor)
                                                                         || cursors.size >= 512)
                                                                     throw "invalid_pagination"
                                                                 cursors.add(result.cursor)
                                                                 return next(result.cursor)
                                                             })
        }
        provider.allowLanDiscovery().then(() => next(null)).catch(() => {
            if (stamp === discoveryGeneration) {
                cancelLocalSearch()
                error = qsTr("Local search did not finish. Enter a server address or try again.")
            }
        })
    }
    // A provider still rejects with its stable code. Use the per-request
    // cause only when presenting the final failure to the viewer.
    function request(operation, args) {
        const pending = provider.request(operation, args)
        return pending.catch(reason => {
            throw reason === "network_error" && pending.networkCause ? pending.networkCause : reason
        })
    }
    function fail(value) {
        busy = false
        error = errorMessages[value] || SignIn.errorMessage(value)
    }
    function connect(input) {
        if (busy || closed || !String(input).trim())
            return
        cancelLocalSearch()
        tlsCandidate = ""
        consentHost = ""
        const stamp = ++generation
        busy = true
        error = ""
        function current() {
            return stamp === generation && !closed
        }
        function attempt(candidates, index) {
            if (!current())
                return null
            if (!candidates || index >= candidates.length)
                throw "invalid_server"
            const candidate = candidates[index]
            return approveServer(candidate).then(() => {
                if (!current())
                    return null
                tlsCandidate = candidate.startsWith("https://") ? candidate : ""
                return request("probe", {
                                   server: candidate
                               }).catch(reason => {
                                   if (!current())
                                       return null
                                   if (["http_301", "http_302", "http_307", "http_308"].includes(reason))
                                       return {
                                           redirect: ""
                                       }
                                   if (reason === "http_401" || reason === "http_403")
                                       throw reason
                                   if (reason === "tls_error")
                                       throw reason
                                   tlsCandidate = ""
                                   if (reason !== "cancelled" && reason !== "origin_denied" && index + 1
                                           < candidates.length)
                                       return attempt(candidates, index + 1)
                                   throw reason
                               })
            })
        }
        provider.request("serverCandidates", {
                             server: input
                         }).then(result => attempt(result.servers, 0)).then(result => {
                             if (!current() || !result)
                                 return
                             if (result.redirect !== undefined) {
                                 error = SignIn.redirectMessage(tlsCandidate || input, result.redirect)
                                 tlsCandidate = ""
                                 busy = false
                                 return
                             }
                             tlsCandidate = ""
                             const context = provider.arguments && provider.arguments.setupContext
                             if (context && context.purpose === "reconnect" && context.serverId !== result.id) {
                                 busy = false
                                 error = qsTr(
                                             "This address belongs to a different server. Enter the original server’s address.")
                                 return
                             }
                             server = result
                             busy = false
                             step = "account"
                             usernameField.text = ""
                             password.text = ""
                             Qt.callLater(() => {
                                 if (step === "account" && !alternateActive && !closed && !password.activeFocus &&
                                         !usernameField.activeFocus)
                                     usernameField.focusRow()
                             })
                         }, reason => {
                             if (!current())
                                 return
                             if (reason === "http_401" || reason === "http_403") {
                                 tlsCandidate = ""
                                 busy = false
                                 error = qsTr("Something in front of the server requires its own sign-in.")
                             } else if (reason === "cancelled") {
                                 busy = false
                                 address.focusRow()
                             } else
                                 fail(reason)
                         })
    }
    function signIn(name, value) {
        if (busy || closed)
            return
        const stamp = generation
        busy = true
        error = ""
        // Pause linking while a password is being tried. A pending poll
        // must not complete a second sign-in or replace the code mid-try.
        if (polling) {
            ++codeGeneration
            polling = false
        }
        password.secretVisible = false
        request("authenticate", {
                    server: server.server,
                    username: name.trim(),
                    password: value
                }).then(account => {
                    if (stamp === generation && !closed) {
                        cancelCode()
                        password.text = ""
                        provider.complete(account)
                    }
                }, reason => {
                    if (stamp !== generation || closed)
                        return
                    fail(reason)
                    passwordRejected = reason === "http_401" || reason === "invalid_credentials"
                    // Respect someone already correcting the name during the request.
                    if (visible && step === "account" && !alternateActive) {
                        if (!usernameField.text.trim())
                            usernameField.focusForCorrection()
                        else if (!usernameField.editing)
                            password.focusForCorrection()
                    }
                })
    }
    function cancelCode(renewing = false) {
        if (!renewing) {
            codePanel.resetNotice()
            previousCodeFailed = false
            renewalRetries = 0
        }
        ++codeGeneration
        polling = false
        pollDelay = 2000
        code = ""
        secret = ""
    }
    function startCode(renewing = false) {
        if (busy || closed)
            return
        cancelCode(renewing)
        const stamp = codeGeneration
        busy = true
        error = ""
        request(codeStartOperation, {
                    server: server.server
                }).then(result => {
                    if (stamp !== codeGeneration || closed)
                        return
                    code = result.code
                    secret = result.secret
                    // The first poll may be minutes late after switching apps.
                    firstPollUntil = Date.now() + 30000
                    renewalRetries = 0
                    busy = false
                }, reason => {
                    if (stamp !== codeGeneration || closed)
                        return
                    // A restarting server can briefly return a proxy's 404.
                    // Wait 4, 8, 16 and 32 seconds before giving up.
                    if (renewing && renewalRetries < 4) {
                        pollDelay = 4000 * Math.pow(2, renewalRetries);
                        ++renewalRetries
                        busy = false
                        return
                    }
                    renewalRetries = 0
                    if (reason === "http_404") {
                        busy = false
                        error = qsTr("Could not get a code from the server. Try again later.")
                    } else {
                        fail(reason)
                    }
                })
    }
    function expiredCode() {
        const immediate = Date.now() < firstPollUntil
        if (immediate && previousCodeFailed) {
            cancelCode()
            error = qsTr("The server rejected two new codes. Try again later.")
            if (!usernameField.editing && !password.editing)
                InputKeys.focus(codeButton)
            return
        }
        previousCodeFailed = immediate
        startCode(true)
    }
    function pollCode() {
        if (!codeActive || busy || polling || !secret)
            return
        polling = true
        const stamp = codeGeneration
        provider.request(codePollOperation, {
                             server: server.server,
                             secret: secret
                         }).then(result => {
                             if (stamp !== codeGeneration || closed)
                                 return
                             if (result.authenticated) {
                                 cancelCode()
                                 password.text = ""
                                 provider.complete(result.account)
                             } else if (result.expired) {
                                 expiredCode()
                             } else {
                                 firstPollUntil = 0
                                 pollDelay = 2000
                                 polling = false
                             }
                         }, reason => {
                             if (stamp !== codeGeneration || closed)
                                 return
                             if (reason === "http_404" || reason === "http_410") {
                                 expiredCode()
                             } else {
                                 firstPollUntil = 0
                                 pollDelay = Math.min(30000, pollDelay * 2)
                                 polling = false
                             }
                         })
    }
    function retryAvailability() {
        const stamp = generation
        busy = true
        request("probe", {
                    server: server.server
                }).then(result => {
                    if (stamp === generation && !closed) {
                        server = result
                        busy = false
                    }
                }, reason => {
                    if (stamp === generation && !closed)
                        fail(reason)
                })
    }
    function back() {
        if (step === "consent") {
            answerConsent(false)
            return true
        }
        tlsCandidate = ""
        if (alternateActive) {
            alternateActive = false
            return true
        }
        if (lanSearching) {
            cancelLocalSearch()
            return true
        }
        if (step === "server" && !busy)
            return false
        ++generation
        cancelCode()
        busy = false
        error = ""
        step = "server"
        password.text = ""
        Qt.callLater(() => {
            if (step === "server" && !alternateActive && !closed)
                address.focusRow()
        })
        return true
    }
    function activate() {
        const item = InputKeys.focusedChild(root)
        if (item && typeof item.activate === "function")
            item.activate()
        else if (item && typeof item.clicked === "function")
            item.clicked()
        else if (item && typeof item.accepted === "function")
            item.accepted()
    }
    Component.onCompleted: {
        const context = provider && provider.arguments ? provider.arguments.setupContext : null
        // Adding another server starts blank; adding a profile or signing in
        // again starts from the saved one.
        if (context && context.accountId && context.purpose !== "addServer" && setupContextOperation.length > 0) {
            provider.request(setupContextOperation).then(result => {
                if (!closed && result.server) {
                    address.text = String(result.server)
                    if (context.purpose === "reconnect" && context.changeAddress)
                        address.focusRow()
                    else
                        connect(String(result.server))
                }
            }, fail)
        } else {
            discoverServers()
            Qt.callLater(() => {
                if (step === "server" && !alternateActive && !closed && !address.activeFocus)
                    address.focusRow()
            })
        }
    }
    Component.onDestruction: {
        ++generation
        cancelCode()
        cancelLocalSearch()
    }
    Timer {
        interval: 4000
        repeat: true
        running: !root.closed && root.step === "server" && !root.alternateActive
        onTriggered: root.discoverServers()
    }
    Timer {
        id: validation
        interval: 150
        onTriggered: root.validateAddress(address.text)
    }
    Timer {
        id: codePoll
        objectName: "signInCodePoll"
        running: root.codeActive && !root.busy && !root.polling && (!!root.secret || root.renewalRetries > 0)
        interval: root.pollDelay
        onTriggered: root.renewalRetries > 0 ? root.startCode(true) : root.pollCode()
    }

    Flickable {
        id: viewport
        anchors.fill: parent
        anchors.bottomMargin: accountError.visible ? root.keyboardInset : 0
        visible: !root.alternateActive || root.step === "consent"
        contentHeight: Math.max(height, column.implicitHeight + Metrics.pageMarginPx * 2)
        boundsBehavior: Flickable.StopAtBounds
        clip: true
        onHeightChanged: Qt.callLater(root.revealAccountError)
        ColumnLayout {
            id: column
            width: Math.min(parent.width - Metrics.pageMarginPx * 2, Metrics.scaled(680))
            x: (parent.width - width) / 2
            y: Math.max(Metrics.pageMarginPx, (parent.height - implicitHeight) / 2)
            spacing: Metrics.scaled(14)
            // The page header already names the provider; this says what to do.
            AppText {
                Layout.fillWidth: true
                text: root.step === "consent" ? qsTr("Unencrypted connection") : root.step === "server" ? qsTr(
                                                                                                              "Choose a server") :
                                                                                                          qsTr("Sign in")
                font.pixelSize: Metrics.scaled(40)
                font.weight: Font.DemiBold
                wrapMode: Text.WordWrap
            }
            AppText {
                Layout.fillWidth: true
                Layout.bottomMargin: Metrics.scaled(10)
                text: root.step === "consent" ? qsTr(
                                                    "Anyone on the network could read your sign-in details and what you watch on %1.").arg(
                                                    root.consentHost) : root.step === "server" ? qsTr(
                                                                                                     "Choose a server found on your network, or enter its address.") :
                                                                                                 qsTr("Sign in with your %1 account.").arg(
                                                                                                     root.serviceName
                                                                                                     || qsTr("server"))
                color: Theme.textSecondary
                font.pixelSize: Metrics.scaled(20)
                wrapMode: Text.WordWrap
            }
            ActionButton {
                id: cancelConsent
                Layout.fillWidth: true
                visible: root.step === "consent"
                text: qsTr("Cancel")
                onClicked: root.back()
            }
            ActionButton {
                Layout.fillWidth: true
                visible: root.step === "consent"
                text: qsTr("Go on without encryption")
                onClicked: root.answerConsent(true)
            }
            Repeater {
                model: root.step === "server" ? root.servers : []
                delegate: ServerCard {
                    required property var modelData
                    Layout.fillWidth: true
                    title: modelData.name
                    serverAddress: modelData.address
                    onAccepted: root.connect(modelData.address)
                }
            }
            SecondaryText {
                Layout.fillWidth: true
                visible: root.step === "server" && !root.servers.length
                text: root.discovering ? qsTr("Looking for servers on your network…") : qsTr(
                                             "No servers found. Enter your server address below.")
                wrapMode: Text.WordWrap
            }
            TextFieldRow {
                id: address
                Layout.fillWidth: true
                visible: root.step === "server"
                label: qsTr("Server address")
                placeholderText: "192.168.1.20"
                inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                onTextChanged: {
                    root.validAddress = false
                    validation.restart()
                }
                onAccepted: root.connect(text)
            }
            ActionButton {
                Layout.fillWidth: true
                Layout.preferredHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(56))
                visible: root.step === "server"
                text: root.busy ? qsTr("Connecting…") : qsTr("Connect")
                iconName: "arrow_forward"
                kind: "primary"
                enabled: root.validAddress && !root.busy
                onClicked: root.connect(address.text)
            }
            SecondaryText {
                Layout.fillWidth: true
                font.pixelSize: Metrics.bodySizePx
                visible: root.step === "server" && address.text.length > 0 && !root.validAddress && !root.busy
                text: qsTr("Enter a server address, such as https://media.example.com or 192.168.1.20.")
                wrapMode: Text.WordWrap
            }
            SecondaryText {
                Layout.fillWidth: true
                font.pixelSize: Metrics.bodySizePx
                visible: root.step === "server" && root.error.length > 0
                text: root.error
                color: Theme.errorText
                wrapMode: Text.WordWrap
            }
            ActionButton {
                kind: "secondary"
                Layout.fillWidth: true
                visible: root.step === "server" && root.lanAvailable
                iconName: root.lanSearching ? "close" : "search"
                text: root.lanSearching ? qsTr("Cancel local search") : qsTr("Search local network")
                onClicked: root.searchLocalNetwork()
            }
            ActionButton {
                kind: "secondary"
                Layout.fillWidth: true
                visible: root.step === "server" && !!root.alternateScreen
                text: root.alternateLabel
                enabled: !root.busy
                onClicked: {
                    root.cancelLocalSearch()
                    root.alternateActive = true
                }
            }
            ServerIdentityRow {
                Layout.fillWidth: true
                visible: root.step === "account"
                serverName: root.server.name || root.serviceName
                serverAddress: root.server.server || ""
                onChangeRequested: root.back()
            }
            Flow {
                Layout.fillWidth: true
                visible: root.step === "account" && (root.server.users || []).length > 0
                spacing: Metrics.scaled(12)
                Repeater {
                    model: root.step === "account" ? root.server.users || [] : []
                    delegate: ProfileTile {
                        required property var modelData
                        tileSize: Metrics.scaled(80)
                        username: modelData.name
                        providerName: root.installedModule ? root.installedModule.name : ""
                        providerId: root.provider ? root.provider.moduleId : ""
                        providerIcon: root.installedModule ? root.installedModule.iconUrl : ""
                        badgeIcon: modelData.hasPassword ? "lock" : ""
                        onAccepted: {
                            if (usernameField.text !== modelData.name)
                                password.text = ""
                            usernameField.text = modelData.name
                            if (modelData.hasPassword)
                                password.focusRow()
                            else
                                root.signIn(modelData.name, "")
                        }
                    }
                }
            }
            TextFieldRow {
                id: usernameField
                Layout.fillWidth: true
                visible: root.step === "account"
                label: qsTr("Username")
                inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                enterKeyType: Qt.EnterKeyNext
                onAccepted: password.focusRow()
            }
            TextFieldRow {
                id: password
                objectName: "signInPassword"
                onTextChanged: if (!text && root.passwordRejected)
                                   root.error = ""
                Layout.fillWidth: true
                visible: root.step === "account"
                label: qsTr("Password")
                echoMode: TextInput.Password
                inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText
                enterKeyType: Qt.EnterKeyGo
                onAccepted: {
                    if (!usernameField.text.trim())
                        usernameField.focusRow()
                    else if (submit.enabled)
                        submit.clicked()
                }
            }
            Rectangle {
                id: accountError
                Layout.fillWidth: true
                visible: root.step === "account" && root.error.length > 0
                color: Theme.errorPanel
                radius: Theme.radiusMedium
                implicitHeight: Math.max(errorIcon.height, errorCaption.implicitHeight) + Metrics.scaled(16)
                Accessible.role: Accessible.AlertMessage
                Accessible.name: root.error
                Accessible.description: qsTr("Sign-in failed. Review the message and try again.")
                Accessible.ignored: !visible
                Accessible.focusable: false
                onHeightChanged: Qt.callLater(root.revealAccountError)
                onYChanged: Qt.callLater(root.revealAccountError)
                MaterialIcon {
                    id: errorIcon
                    anchors.left: parent.left
                    anchors.top: parent.top
                    anchors.margins: Metrics.scaled(8)
                    name: "error_outline"
                    iconSize: Metrics.scaled(24)
                    iconColor: Theme.errorText
                    Accessible.ignored: true
                }
                SecondaryText {
                    id: errorCaption
                    anchors.left: errorIcon.right
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.margins: Metrics.scaled(8)
                    font.pixelSize: Metrics.bodySizePx
                    text: root.error
                    color: Theme.errorText
                    wrapMode: Text.WordWrap
                    Accessible.ignored: true
                }
            }
            ActionButton {
                id: submit
                Layout.fillWidth: true
                Layout.preferredHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(56))
                visible: root.step === "account"
                text: root.busy ? qsTr("Signing in…") : qsTr("Sign in")
                iconName: "login"
                kind: "primary"
                enabled: !root.busy && !!usernameField.text.trim()
                onClicked: root.signIn(usernameField.text, password.text)
            }
            ActionButton {
                kind: "secondary"
                Layout.fillWidth: true
                visible: root.step === "account" && !!root.codeLabel && root.server[root.codeAvailableField] === false
                text: qsTr("Check %1 availability again").arg(root.codeLabel)
                enabled: !root.busy
                onClicked: root.retryAvailability()
            }
            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(6)
                visible: root.step === "account" && !!root.codeLabel && root.server[root.codeEnabledField] === true
                Rectangle {
                    Layout.fillWidth: true
                    implicitHeight: 1
                    color: Theme.border
                }
                SecondaryText {
                    text: qsTr("or")
                }
                Rectangle {
                    Layout.fillWidth: true
                    implicitHeight: 1
                    color: Theme.border
                }
            }
            ActionButton {
                id: codeButton
                kind: "secondary"
                Layout.fillWidth: true
                visible: root.step === "account" && !!root.codeLabel && root.server[root.codeEnabledField] === true
                text: root.code ? qsTr("Cancel %1").arg(root.codeLabel) : qsTr("Use %1").arg(root.codeLabel)
                iconName: root.code ? "close" : "bolt"
                enabled: !root.busy
                onClicked: root.code ? root.cancelCode() : root.startCode()
            }
            ProviderCodePanel {
                id: codePanel
                Layout.fillWidth: true
                visible: !!root.code
                code: root.code
                instructions: root.codeInstructions
            }
            BusySpinner {
                Layout.alignment: Qt.AlignHCenter
                Layout.preferredWidth: Metrics.scaled(24)
                Layout.preferredHeight: Metrics.scaled(24)
                running: root.busy && root.step !== "consent"
                visible: running
            }
        }

        TouchScroll {
            view: viewport
        }
    }
    Loader {
        anchors.fill: parent
        visible: root.step !== "consent"
        active: root.alternateActive
        sourceComponent: root.alternateScreen
    }
}
