import QtQuick

// Stand-ins for the registry, the provider store, settings and the shell, for
// the Accounts list and source details page tests. Every name is invented.
Item {
    id: fixture

    property var calls: []
    function record(name, value) {
        calls = calls.concat([[name, value]])
    }
    function called(name) {
        return calls.filter(call => call[0] === name).map(call => call[1])
    }

    readonly property QtObject providers: QtObject {
        property var accounts: []
        property var modules: []
        property bool offline: false
        property bool startupChoicePending: false
        property bool hasAccounts: false
        property bool restored: true
        signal accountSetupStarted(string accountId)
        signal componentRequested(var context)
        property string keptAccountsNotice: ""
        property var waitingAccounts: []
        signal accountSelectionFinished(string accountId, bool selected)
        function useAccount(id) {
            fixture.record("useAccount", id)
        }
        function cancelActivation(id) {
            fixture.record("cancelActivation", id)
        }
        function beginSetup(moduleId, accountId, purpose) {
            fixture.record("beginSetup", [moduleId, accountId || "", purpose || "addProfile"])
            return null
        }
        function openSettings(id) {
            fixture.record("openSettings", id)
            return null
        }
        function setAccountEnabled(id, enabled) {
            fixture.record("setAccountEnabled", [id, enabled])
        }
        function removeAccount(id) {
            fixture.record("removeAccount", id)
        }
        function setStartupChoice(id, mode) {
            fixture.record("setStartupChoice", [id, mode])
            return true
        }
        function finishOnboarding(id) {
            fixture.record("finishOnboarding", id)
        }
        function retryAccount(id) {
            fixture.record("retryAccount", id)
        }
    }

    readonly property QtObject store: QtObject {
        property var installedProviders: []
        property var updates: []
        property var updateInfo: ({})
        property bool checking: false
        property var official: []
        property var community: []
        property var busy: ({})
        property bool storeAvailable: true
        property bool linksAllowed: false
        property bool loading: false
        property string error: ""
        signal installed(string id)
        signal setupReady(string id)
        signal problem(string message)
        function refresh(force) {
            fixture.record("refresh", force)
        }
        function update(id) {
            fixture.record("update", id)
        }
        function checkNow() {
            fixture.record("checkNow", true)
        }
        function uninstall(id) {
            fixture.record("uninstall", id)
        }
    }

    readonly property QtObject settings: QtObject {
        property var values: ({
                                  "providers/updates": "auto"
                              })
        property var serverOverrides: ({})
        function value(key) {
            return values[key]
        }
        function setValue(key, value) {
            values = Object.assign({}, values, {
                                       [key]: value
                                   })
        }
        function serverPlaybackSummary(id) {
            return "Using your defaults"
        }
    }

    readonly property QtObject router: QtObject {
        function pop(route) {
            fixture.record("pop", route)
        }
        function checkpoint(args) {
            fixture.record("checkpoint", args)
        }
    }

    property var routeArgs: ({})
    readonly property QtObject shell: QtObject {
        readonly property var routeArgs: fixture.routeArgs
        function pushRoute(route, args) {
            fixture.record("pushRoute", [route, args || {}])
        }
        function openProviderScreen(context) {
            fixture.record("openProviderScreen", context)
        }
        function goHome() {
            fixture.record("goHome", true)
        }
        function focusNavBar() {
            fixture.record("focusNavBar", true)
        }
    }

    function install(surface) {
        surface.install("Providers", providers)
        surface.install("Store", store)
        surface.install("Settings", settings)
        surface.install("Router", router)
    }

    function module(id, name, extra) {
        return Object.assign({
                                 id: id,
                                 name: name,
                                 summary: "",
                                 version: "1.0.0",
                                 publisher: "Spool",
                                 iconUrl: "",
                                 bundled: true,
                                 removable: false,
                                 needsAccount: true,
                                 accountCount: 1,
                                 failed: false
                             }, extra || {})
    }

    // One registry row, as Providers.accounts gives it.
    function account(id, extra) {
        const row = Object.assign({
                                      id: id,
                                      moduleId: "example.server",
                                      address: "",
                                      profileSet: "set-" + id,
                                      profile: id,
                                      profiles: true,
                                      startupMode: "",
                                      startupDefault: false,
                                      onboarding: false,
                                      pending: false,
                                      removing: false,
                                      locked: false,
                                      providerName: "Jellyfin",
                                      iconUrl: "",
                                      label: "SachK",
                                      detail: "",
                                      group: "",
                                      enabled: true,
                                      running: true,
                                      pendingEnabled: false,
                                      connectionState: "active",
                                      capabilities: ({}),
                                      needsSignIn: false,
                                      errorText: "",
                                      hasSettings: true,
                                      issues: []
                                  }, extra || {})
        if (row.kind === undefined)
            row.kind = row.address.length > 0 ? "server" : "account"
        return row
    }

    // Two servers with one person each, then an account-type source whose
    // detail still carries the old status sentence.
    function threeSources() {
        providers.modules = [module("example.server", "Jellyfin"), module("example.plex", "Plex"), module("example.addons",
                                                                                                          "Stremio", {
                                                                                                              removable:
                                                                                                              true,
                                                                                                              bundled: false
                                                                                                          })]
        providers.accounts = [account("a1", {
                                          address: "media.lan:8096",
                                          detail: "media"
                                      }), account("a2", {
                                                      moduleId: "example.plex",
                                                      providerName: "Plex",
                                                      address: "plex.example:32400",
                                                      detail: "Den Plex",
                                                      label: "Luke"
                                                  }), account("a3", {
                                                                  moduleId: "example.addons",
                                                                  providerName: "Stremio",
                                                                  label: "Stremio",
                                                                  profiles: false,
                                                                  detail: "alex@example.com · 2 add-ons (2 skipped)"
                                                              })]
    }

    function reset() {
        calls = []
        routeArgs = ({})
        providers.accounts = []
        providers.waitingAccounts = []
        providers.keptAccountsNotice = ""
        providers.modules = []
        providers.startupChoicePending = false
        store.installedProviders = []
        store.updates = []
        store.official = []
        store.community = []
        store.linksAllowed = false
        store.busy = ({})
        settings.values = ({
                               "providers/updates": "auto"
                           })
    }
}
