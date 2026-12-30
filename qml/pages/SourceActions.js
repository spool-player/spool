.pragma library

// What the Accounts list and the source details page say about a source, kept
// free of QML so the rules can be read and tested in one place.
//
// A source is one profile set from the registry: one server and its people,
// or one account of an account-type provider.

function sameText(a, b) {
    return String(a || "").trim().toLowerCase() === String(b || "").trim().toLowerCase()
}

// One person's state from their registry rows, most urgent first.
function personState(person) {
    const rows = person ? person.accounts : []
    if (rows.some(account => account.removing))
        return "removing"
    if (rows.some(account => account.pending))
        return "opening"
    if (rows.some(account => account.needsSignIn))
        return "signIn"
    if (rows.some(account => account.connectionState === "failed"))
        return "failed"
    if (rows.some(account => account.running))
        return rows.some(account => account.running && account.enabled) ? "watching" : "hidden"
    if (rows.some(account => account.locked))
        return "locked"
    if (rows.some(account => account.connectionState === "choose"))
        return "choose"
    if (rows.some(account => account.enabled && account.connectionState === "starting"))
        return "connecting"
    if (rows.some(account => account.enabled && account.connectionState === "offline"))
        return "offline"
    return "available"
}

function personStateLabel(state) {
    switch (state) {
    case "removing":
        return qsTr("Removing…")
    case "opening":
        return qsTr("Opening…")
    case "signIn":
        return qsTr("Sign in needed")
    case "failed":
        return qsTr("Can’t connect")
    case "watching":
        return qsTr("Watching")
    case "hidden":
        return qsTr("Open · hidden from Home")
    case "locked":
        return qsTr("PIN needed")
    case "connecting":
        return qsTr("Connecting…")
    case "offline":
        return qsTr("Offline")
    default:
        return ""
    }
}

const severityRank = {
    error: 0,
    warning: 1,
    info: 2
}

// Issues of several rows as one list, each code once, in the registry's order.
function mergeIssues(rows) {
    const seen = {}
    const issues = []
    for (const row of rows) {
        for (const issue of row.issues || []) {
            if (seen[issue.code])
                continue
            seen[issue.code] = true
            issues.push(issue)
        }
    }
    return issues
}

// Groups registry rows into sources, in the registry's order.
function buildSources(accounts) {
    const sources = []
    for (const account of accounts || []) {
        let source = sources.find(entry => entry.key === account.profileSet)
        if (!source) {
            source = {
                key: account.profileSet,
                moduleId: account.moduleId,
                providerName: String(account.providerName || ""),
                iconUrl: account.iconUrl,
                profiles: Boolean(account.profiles),
                startupMode: String(account.startupMode || ""),
                kind: "account",
                names: [],
                addresses: [],
                accounts: [],
                people: []
            }
            sources.push(source)
        }
        source.accounts.push(account)
        if (account.kind === "server")
            source.kind = "server"
        const name = String(account.detail || "")
        if (name.length > 0 && source.names.indexOf(name) < 0)
            source.names.push(name)
        const address = String(account.address || "")
        if (address.length > 0 && source.addresses.indexOf(address) < 0)
            source.addresses.push(address)
        let person = source.people.find(entry => entry.key === account.profile)
        if (!person) {
            person = {
                key: account.profile,
                set: source.key,
                moduleId: account.moduleId,
                label: String(account.label || account.providerName || ""),
                accounts: []
            }
            source.people.push(person)
        }
        person.accounts.push(account)
    }
    for (const source of sources)
        describeSource(source)
    return sources
}

function describeSource(source) {
    if (source.kind === "server") {
        source.title = source.names.length === 1 ? source.names[0] : source.addresses.length === 1
                                                   && source.names.length === 0 ? source.addresses[0] :
                                                                                  source.providerName
        source.subtitle = [source.providerName].concat(source.addresses).join(" · ")
    } else {
        // An account-type source is named for its provider; the second line is
        // who is signed in.
        source.title = source.providerName
        const identity = source.names.length > 0 ? source.names.join(" · ") : source.people.length === 1
                                                   ? source.people[0].label : ""
        source.subtitle = sameText(identity, source.title) ? "" : identity
    }
    for (const person of source.people) {
        person.state = personState(person)
        const reason = person.state === "failed" ? mergeIssues(person.accounts).find(issue => issue.severity === "error") :
                                                   null
        person.error = reason ? reason.summary : ""
    }
    // The person the card speaks for: whoever is open, else whoever was
    // chosen, else whoever is being opened.
    source.current = source.people.find(person => person.accounts.some(account => account.running))
            || source.people.find(person => person.accounts.some(account => account.pending))
            || source.people.find(person => person.accounts.some(account => account.enabled)) || null
    source.state = source.current ? source.current.state : source.people.some(person => person.state
                                                                              === "removing") ? "removing" : "nobody"
    if (source.state === "available" || source.state === "choose")
        source.state = "nobody"
    source.issues = mergeIssues(source.current ? source.current.accounts : source.accounts)
    source.waiting = source.people.some(person => person.state === "choose")
    return source
}

// The status words beside the title, and their tone.
function statusOf(source) {
    const person = source.current
    switch (source.state) {
    case "watching":
        return {
            text: sameText(person.label, source.title) || sameText(person.label, source.providerName) || sameText(
                      person.label, source.subtitle) ? qsTr("Connected") : qsTr("Watching as %1").arg(person.label),
            tone: "accent",
            busy: false
        }
    case "hidden":
        return {
            text: qsTr("Open · hidden from Home"),
            tone: "muted",
            busy: false
        }
    case "opening":
        return {
            text: qsTr("Opening…"),
            tone: "muted",
            busy: true
        }
    case "connecting":
        return {
            text: qsTr("Connecting…"),
            tone: "muted",
            busy: true
        }
    case "offline":
        return {
            text: qsTr("Offline"),
            tone: "muted",
            busy: false
        }
    case "removing":
        return {
            text: qsTr("Removing…"),
            tone: "muted",
            busy: true
        }
    case "signIn":
        return {
            text: qsTr("Sign in needed"),
            tone: "error",
            busy: false
        }
    case "failed":
        return {
            text: qsTr("Can’t connect"),
            tone: "error",
            busy: false
        }
    case "locked":
        return {
            text: qsTr("PIN needed"),
            tone: "muted",
            busy: false
        }
    default:
        return {
            text: qsTr("Nobody watching"),
            tone: "muted",
            busy: false
        }
    }
}

// An update waits for the viewer when updates are not automatic, or when it
// needs their OK whatever the policy.
function updateNeedsViewer(entry, policy) {
    return Boolean(entry) && (entry.review === true || String(policy || "") !== "auto")
}

function updateFor(updates, moduleId) {
    return (updates || []).find(entry => entry.id === moduleId) || null
}

// The card's one labelled action; the first rule that matches wins.
//   1 opening                       Cancel
//   2 needs sign-in                 Sign in again
//   3 can't connect / stopped       Try again
//   4 an error issue with an action its label
//   5 an update waits for the viewer Update to X
//   6 a warning issue with an action its label
//   7 nobody watching, one person   Watch as X
//   8 otherwise                     Manage
// `update` is the store entry when updateNeedsViewer() holds, else null.
function primaryAction(source, update) {
    if (source.state === "opening")
        return {
            action: "cancel",
            label: qsTr("Cancel")
        }
    if (source.state === "signIn")
        return {
            action: "signIn",
            label: qsTr("Sign in again")
        }
    if (source.state === "failed")
        return {
            action: "retry",
            label: qsTr("Try again")
        }
    const actionable = severity => (source.issues || []).find(issue => issue.severity === severity && issue.action
                                                               && issue.action.length > 0)
    const error = actionable("error")
    if (error)
        return {
            action: "issue",
            label: error.actionLabel,
            issue: error
        }
    if (update)
        return {
            action: "update",
            label: qsTr("Update to %1").arg(update.version)
        }
    const warning = actionable("warning")
    if (warning)
        return {
            action: "issue",
            label: warning.actionLabel,
            issue: warning
        }
    if (source.state === "nobody" && source.people.length === 1)
        return {
            action: "watch",
            label: qsTr("Watch as %1").arg(source.people[0].label),
            person: source.people[0]
        }
    return {
        action: "manage",
        label: qsTr("Manage")
    }
}

// At most two issue lines on a card. "Sign in needed" already says the first.
function cardIssues(source) {
    const issues = (source.issues || []).filter(issue => issue.code !== "sign_in_required")
    return issues.map((issue, index) => ({
                                             issue: issue,
                                             index: index
                                         })).sort((a, b) => (severityRank[a.issue.severity] - severityRank[
                                                                 b.issue.severity]) || a.index - b.index).slice(0,
                                                                                                                2).map(
                                                                                                    entry => entry.issue)
}

function addLabel(source) {
    return source.kind === "server" ? qsTr("Add a profile") : qsTr("Add another account")
}

// The account the source's settings belong to: the open person's, else the
// first one.
function settingsAccount(source) {
    const person = source.current || source.people[0]
    const rows = person ? person.accounts : []
    return rows.find(account => account.running) || rows[0] || null
}

function missingCredentials(account) {
    return account && (account.issues || []).some(issue => issue.code === "credentials_unavailable")
}

// The card's More menu, in order.
function moreActions(source) {
    const account = settingsAccount(source)
    const running = Boolean(account && account.running)
    const actions = [{
                         label: qsTr("Manage"),
                         value: "manage"
                     }]
    if (source.state === "failed" && account && account.canChangeAddress)
        actions.push({
                         label: qsTr("Change address"),
                         value: "reconnect"
                     })
    if (source.state === "failed" && missingCredentials(account))
        actions.push({
                         label: qsTr("Sign in again"),
                         value: "reconnect"
                     })
    if (running && account.hasSettings)
        actions.push({
                         label: qsTr("Account settings"),
                         value: "settings"
                     })
    if (account)
        actions.push({
                         label: qsTr("Playback settings"),
                         value: "playback"
                     })
    if (running)
        actions.push(account.enabled ? {
                                           label: qsTr("Hide from Home"),
                                           value: "hide"
                                       } : {
                                           label: qsTr("Show on Home"),
                                           value: "show"
                                       })
    if (source.profiles)
        actions.push({
                         label: addLabel(source),
                         value: "add"
                     })
    actions.push({
                     label: qsTr("Remove from this device…"),
                     value: "remove"
                 })
    return actions
}

// One person's tile menu.
function personActions(person) {
    const actions = []
    if (person.state === "failed" && person.accounts[0].canChangeAddress)
        actions.push({
                         label: qsTr("Change address"),
                         value: "reconnect"
                     })
    if (person.state === "signIn" || (person.state === "failed" && missingCredentials(person.accounts[0])))
        actions.push({
                         label: qsTr("Sign in again"),
                         value: "signIn"
                     })
    if (person.state !== "removing")
        actions.push({
                         label: qsTr("Remove from this device…"),
                         value: "remove"
                     })
    return actions
}

// What to call one person: an account-type source's only person is often
// named for the provider, so the account's identity says more.
function personName(source, person) {
    if (!source || !person)
        return person ? person.label : ""
    return sameText(person.label, source.providerName) && String(source.subtitle || "").length > 0 ? source.subtitle :
                                                                                                    person.label
}

// What removing from this device leaves alone: the server's data, or the
// account at the provider.
function keptNote(kind, providerName) {
    return kind === "account" ? qsTr("Your %1 account itself is not deleted.").arg(providerName) :
                                qsTr("Nothing is deleted from the server.")
}

function removeSourceMessage(source) {
    const count = source.people.length
    const kept = keptNote(source.kind, source.providerName)
    if (count > 1) {
        return source.kind === "server"
                ? qsTr("Remove %1 and its %n profiles from Spool on this device? %2", "", count).arg(source.title).arg(kept)
                : qsTr("Remove %1 and its %n accounts from Spool on this device? %2", "", count).arg(source.title).arg(kept)
    }
    return qsTr("Remove %1 from Spool on this device? %2").arg(source.title).arg(kept)
}

function removePersonMessage(source, person) {
    const kind = source ? source.kind : person && person.kind
    const provider = source ? source.providerName : person && person.providerName
    return qsTr("Remove %1 from Spool on this device? %2").arg(personName(source, person)).arg(keptNote(kind, provider))
}

// Removing a provider signs out every account it has; account-type
// providers keep the account itself, server-type ones the server's data.
function removeProviderMessage(providerName, accounts) {
    const count = (accounts || []).length
    const accountType = count > 0 && accounts.every(account => account.kind === "account")
    const kept = keptNote(accountType ? "account" : "server", providerName)
    if (count > 0) {
        return qsTr("Remove %1 from Spool on this device? This signs out %n accounts. %2", "", count).arg(providerName).arg(kept)
    }
    return qsTr("Remove %1 from Spool on this device? %2").arg(providerName).arg(kept)
}

// Whether the nav bar's Accounts item wears its dot.
function needsAttention(accounts, updates, policy) {
    for (const account of accounts || []) {
        if (account.needsSignIn)
            return true
        if ((account.issues || []).some(issue => issue.severity === "error" || issue.severity === "warning"))
            return true
    }
    // An update the viewer put off ("Not now") stops calling for attention,
    // though its card still offers it.
    return (updates || []).some(entry => entry.dismissed !== true && updateNeedsViewer(entry, policy))
}
