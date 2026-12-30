import QtQuick
import Spool

// What Back does once no dialog, menu or player is in front of the page.
QtObject {
    id: root

    required property var routes
    property bool signedIn: false
    // Android apps are left with Back; see AppShell.
    property bool exitsAtRoot: false
    readonly property int confirmWindowMs: 3000
    property double exitArmedAt: 0

    signal homeRequested
    signal popRequested(string fallback)
    signal exitHinted

    // `pageAsked`: the page has already had this one and did not want it.
    function back(pageAsked = false) {
        // A Play still on its way would start over whatever Back went to, the
        // home screen included.
        if (App.callOffPlay())
            return true
        if (!pageAsked && routes.back())
            return true
        const route = Router.route
        if (route === "itemDetails") {
            popRequested(String((Router.args || ({})).returnRoute || "libraryGrid"))
            return true
        }
        if (route === "libraryGrid") {
            // A genre, studio or search kind opened from another page goes back
            // to it, and a folder to the list it is in.
            const below = Router.stack[Router.stack.length - 1]
            if (below && ["itemDetails", "search", "libraryGrid"].includes(below.route))
                popRequested("home")
            else
                homeRequested()
            return true
        }
        if (route === "home" || (!signedIn && !Router.canPop && (route === "addProvider" || route === "accounts")))
            return backAtRoot()
        if (Router.canPop) {
            popRequested(route === "personDetails" ? "itemDetails" : "home")
            return true
        }
        // Nothing came before this page: Accounts begins anew when the last
        // viewer leaves. Home comes before leaving Spool.
        homeRequested()
        return true
    }

    function backAtRoot() {
        if (!exitsAtRoot)
            return false
        // A handset's apps go behind the home screen on the first Back and are
        // found again as they were.
        if (Platform.touchscreen) {
            NativeWindow.leaveApp()
            return true
        }
        if (exitArmedAt > 0 && Date.now() - exitArmedAt <= confirmWindowMs) {
            exitArmedAt = 0
            NativeWindow.exitToLauncher()
            return true
        }
        exitArmedAt = Date.now()
        exitHinted()
        return true
    }
}
