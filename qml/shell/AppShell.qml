import QtQuick
import QtCore as Persist
import QtQuick.Layouts
import Spool
import "../theme"
import "../primitives"
import "DownloadStatus.js" as DownloadStatus
import "RoutePolicy.js" as RoutePolicy
import "LiveTvKeys.js" as LiveTvKeys

KeyRouter {
    id: root

    // Qt draws fallback file and folder dialogs in the window's palette.
    Binding {
        target: root.Window.window
        property: "palette"
        value: Palette {
            window: Theme.bgPanel
            windowText: Theme.textPrimary
            base: Theme.bgRaised
            text: Theme.textPrimary
            button: Theme.inputFill
            buttonText: Theme.textPrimary
            light: Theme.bgPanel
            midlight: Theme.bgHover
            mid: Theme.borderStrong
            dark: Theme.inputBorder
            shadow: Theme.bg
            highlight: Theme.accent
            highlightedText: Theme.textPrimary
            placeholderText: Theme.textMuted
            disabled.buttonText: Theme.textDisabled
            disabled.text: Theme.textDisabled
        }
    }

    readonly property string lane: Metrics.lane(width)
    // A rail across the top of a viewport this narrow is a reach rather than
    // a glance, so it moves to the bottom where a thumb already is.
    readonly property bool navBarAtBottom: lane === "compact"
    readonly property bool navBarAtSide: Platform.touchscreen && !navBarAtBottom

    // The chrome frames the page that is on screen, not the one just asked
    // for. A route change lands on `route` at once, but the page it names
    // incubates asynchronously -- and the login page is evicted every time it
    // leaves, so it is always a cold load. Sizing the bar from `route` moved
    // and resized the outgoing page in the meantime: leaving home, the whole
    // screen jumped up by the height of the bar and grew into the space it
    // left, held that for a frame or two, and only then was replaced. Coming
    // back it jumped the other way. Following the route that is actually
    // showing leaves the outgoing page alone and moves the chrome in the same
    // frame the incoming page appears.
    readonly property string chromeRoute: routeStack.activeRoute.length > 0 ? routeStack.activeRoute : route

    // The shell is the one place that knows how big the window is and what
    // the user asked the interface to be scaled to. It hands both to Metrics
    // so nothing under qml/theme has to reach for a backend singleton.
    //
    // Bindings rather than onWidthChanged handlers: a handler only runs when
    // the value changes *after* the item exists, so until the platform
    // reported real geometry every size came off the 1920x1080 fallback in
    // Metrics. On a phone or a television reporting half that in logical
    // pixels the settled scale is much smaller, so the first frames drew the
    // top-row icons visibly too large and they shrank on the first update. A
    // binding is evaluated for the first frame as well.
    Binding {
        target: Metrics
        property: "viewportWidth"
        value: root.width
        when: root.width > 0
        restoreMode: Binding.RestoreNone
    }

    Binding {
        target: Metrics
        property: "viewportHeight"
        value: root.height
        when: root.height > 0
        restoreMode: Binding.RestoreNone
    }

    Binding {
        target: Metrics
        property: "zoomPercent"
        value: Settings.uiScalePercent
        restoreMode: Binding.RestoreNone
    }

    Binding {
        target: Theme
        property: "accentIndex"
        value: Number(Settings.values["theme/accent"])
        restoreMode: Binding.RestoreNone
    }
    Binding {
        target: Theme
        property: "reducedMotion"
        value: Boolean(Settings.values["theme/reducedMotion"])
        restoreMode: Binding.RestoreNone
    }
    Binding {
        target: Theme
        property: "technicalMetadataMode"
        value: String(Settings.values["theme/technicalMetadata"])
        restoreMode: Binding.RestoreNone
    }
    Binding {
        target: Theme
        property: "antialiasedText"
        value: Boolean(Settings.values["theme/antialiasedText"])
        restoreMode: Binding.RestoreNone
    }
    Binding {
        target: Theme
        property: "normalTextRenderType"
        value: Number(Settings.values["theme/renderMode"])
        restoreMode: Binding.RestoreNone
    }

    Binding {
        target: Metrics
        property: "coarsePointer"
        value: true
        when: Boolean(Platform.touchscreen)
        restoreMode: Binding.RestoreNone
    }

    Binding {
        target: Metrics
        property: "mobileLayout"
        value: Boolean(Platform.touchscreen)
        restoreMode: Binding.RestoreNone
    }

    // Which kind of pointer last touched the app, watched rather than
    // declared: the same build runs on a television with no pointer at all,
    // a desktop with a mouse, and a phone with neither. Both handlers are
    // passive, so nothing here takes an event away from what is under it. This
    // one is on top: a control that takes the touch hides it from what is below.
    Item {
        anchors.fill: parent
        z: 1001

        PointHandler {
            acceptedDevices: PointerDevice.TouchScreen
            onActiveChanged: if (active) {
                                 Metrics.coarsePointer = true
                                 Metrics.keyboardFocusActive = false
                                 Metrics.pointerActive = false
                             }
        }
    }

    // Android dp and iOS points are distance-corrected logical pixels. Android
    // has already decided what a dp should be for the panel in front of it: a
    // handset reports a few hundred dp across because it is held at arm's
    // length, and a television reports about 960x540 because it is watched
    // from across a room. Scoring that television viewport at 1.0 is what
    // lets both Android form factors start at 100% zoom, instead of a 150%
    // default correcting a desktop-shaped yardstick.
    //
    // sqrt(960 * 540) = 720.
    Binding {
        target: Metrics
        property: "baselinePx"
        value: Platform.isAndroid || Platform.isMobile ? 720 : 1440
        restoreMode: Binding.RestoreNone
    }

    Binding {
        target: Metrics
        property: "pixelsPerMm"
        value: Screen.pixelDensity > 0 ? Screen.pixelDensity : 3.8
        restoreMode: Binding.RestoreNone
    }

    // Changed items refresh the library grid only while it is on screen; one
    // out of sight, behind the player included, refreshes once it shows again.
    Binding {
        target: Browse
        property: "showing"
        value: root.route === "libraryGrid" && !root.playerHoldsScreen
        restoreMode: Binding.RestoreNone
    }

    // Android can synthesize mouse hover around a touch sequence. It must
    // not re-enable keyboard focus or resize controls between swipes.
    trackDesktopPointer: !Platform.touchscreen
    focus: true
    backspaceNavigatesInTextInput: Platform.isTV
    webOsScanCodes: Platform.isWebOS
    tvOsRemote: Boolean(Platform.isTVOS)
    platformMayPairHolds: Platform.isAndroid && Platform.isTV

    readonly property string route: Router.route
    readonly property var routeArgs: Router.args || ({})
    // Routes that stand outside browsing: no rail, no now-playing chrome.
    readonly property bool setupRoute: chromeRoute === "addProvider" || chromeRoute === "providerScreen"
    readonly property bool signedIn: Providers.hasAccounts || Downloads.jobs.some(job => job.state === "complete")
    onRouteChanged: {
        pageBack.exitArmedAt = 0
        if (itemMenuOpen)
            itemContextMenuLoader.item.closeMenu()
    }
    // One title's page after another is the same route. A Play still on its
    // way, or why it failed, belongs to the page it was pressed on.
    readonly property string pageKey: [route, routeArgs.itemId || "", routeArgs.personId || ""].join(" ")
    onPageKeyChanged: if (!closingPlayer)
                          App.leavePage()
    // The page behind the player changes to what played last. Nobody leaves it.
    property bool closingPlayer: false

    // Back is how an Android app is left, and at the top of the stack there is
    // nowhere further to go. Nothing here ever exited, so the press did
    // nothing at all and the only way out was the launcher. Two presses leave;
    // the first says so, because back is the most-hit key on a remote and one
    // stray press should not close what someone is halfway through.
    //
    // Nowhere else asks for this. A desktop window is closed, not exited, and
    // webOS has its own way home that does not come through here.
    readonly property bool backExitsAtRoot: Platform.isAndroid
    // Nothing left for Back to close, on a handset: the system may take the
    // gesture and show the home screen behind the app. Every layer back()
    // knows is named here; one missed would close the app instead of itself.
    readonly property bool backLeavesApp: backExitsAtRoot && Platform.touchscreen && signedIn && route === "home" &&
                                          !overlayInputOwned && !shortcutsHelpOpen && !providerInstallDialog.visible &&
                                          !(fileDropDialog && fileDropDialog.visible) &&
                                          !remoteGroupConfirmationPending && !providerReviewLoader.item &&
                                          !providerOverlay && !Downloads.opened && !textInputActive && !navBar.menuOpen
                                          && !diagnosticsVisible && !itemMenuOpen && !mediaInfoVisible &&
                                          !updatePrompt.visibleNow && !playerExpanded && !routeStack.loadFailed &&
                                          !pageInputOwned && !(activePage && activePage.holdsBack) &&
                                          !App.playbackStarting && !App.playbackTransition &&
                                          !RemoteTargets.commandBusy && !toast.retryActionVisible
    onBackLeavesAppChanged: NativeWindow.setBackLeavesApp(backLeavesApp)
    PageBack {
        id: pageBack
        routes: routeStack
        signedIn: root.signedIn
        exitsAtRoot: root.backExitsAtRoot
        onHomeRequested: root.goHome()
        onPopRequested: fallback => root.popRoute(fallback)
        onExitHinted: toast.show(qsTr("Press back again to exit"), toast.briefDurationMs)
    }
    readonly property bool diagnosticsVisible: Boolean(Settings.values["shell/diagnostics"])
    property bool mediaInfoVisible: false
    property bool itemMenuLoaded: false
    property var pressedShortcutKeys: ({})
    readonly property bool desktopFilesAvailable: Platform.hasDesktopPointer && !Platform.isTV
    // Where another app, or the entry in the bar, can ask Spool to open
    // something. webOS and tvOS have no way to send it a file or link.
    readonly property bool fileIntakeAvailable: desktopFilesAvailable || Platform.isMobile || Platform.isAndroid
    readonly property var fileDropDialog: fileDropDialogLoader.item
    readonly property var activePage: routeStack.activeItem
    readonly property bool pageInputOwned: Boolean(activePage && (activePage.modalVisible || activePage.choiceVisible
                                                                  || activePage.resetVisible || activePage.editingKey))
    readonly property bool startupFailurePending: App.startupError.length > 0
    readonly property bool overlayInputOwned: otherOverlayInputOwned || conflictPrompt.active
    readonly property bool otherOverlayInputOwned: navBar.menuOpen || layerInputOwned
    // A source installed again can bring its viewers back: ask as at a start.
    readonly property bool choicePending: Providers.startupChoicePending
    onChoicePendingChanged: if (choicePending && !Providers.offline && App.initialized && Providers.restored)
                                goHome()
    // A deferred viewer choice can wait until the next visit to Accounts.
    readonly property bool choosingViewer: choicePending && route === "accounts"
    readonly property bool layerInputOwned: startupFailurePending || choosingViewer || startupSplash.visible
                                            || updateDialog.open || tlsTrustPending || networkConsentPending
                                            || browserPrompt.active || remoteGroupConfirmationPending
                                            || providerOverlay !== null || playProblemPending || Downloads.opened
                                            || itemMenuOpen || mediaInfoVisible || pageInputOwned || (
                                                videoSurface.active && videoSurface.modalInputActive) || openMenu.opened
    // Something opened from another app plays over a form; a drop waits for it.
    readonly property bool formInputOwned: shortcutsHelpOpen || (!(fileDropDialog && fileDropDialog.openingFromOutside)
                                                                 && (textInputActive || setupRoute))
    readonly property bool installInputOwned: providerInstallDialog.visible && (!fileDropDialog || fileDropDialog.phase
                                                                                !== "installing")
    readonly property bool unrelatedFileInputOwned: overlayInputOwned || formInputOwned
    readonly property bool fileInputBlocked: unrelatedFileInputOwned || installInputOwned
    // On a narrow screen Open is a row of the bar's More menu, which cannot be
    // what keeps it away. Typing in Search does not either: no form is lost.
    readonly property bool openEntryBlocked: layerInputOwned || conflictPrompt.active || (formInputOwned && (
                                                                                              shortcutsHelpOpen
                                                                                              || chromeRoute
                                                                                              !== "search"))
                                             || installInputOwned || (navBar.menuOpen && !navBar.moreMenuOpen)
    readonly property bool itemMenuOpen: itemContextMenuLoader.item ? itemContextMenuLoader.item.opened : false
    readonly property bool tlsTrustPending: TlsTrust.pending
    readonly property var networkConsent: Providers.networkConsent || ({})
    readonly property bool networkConsentPending: Boolean(networkConsent.id)
    readonly property bool remoteGroupConfirmationPending: RemoteTargets.groupLeaveConfirmationPending
    // What the viewer plays could not start or go on.
    readonly property bool playProblemPending: Boolean(App.playProblem && App.playProblem.itemId)
    shortcutsHelp: shortcutsHelpDialog
    shortcutsHelpAvailable: desktopFilesAvailable && !Platform.isMobile && !overlayInputOwned &&
                            !providerInstallDialog.visible && !(fileDropDialog && fileDropDialog.visible)
    onShortcutsHelpAvailableChanged: if (!shortcutsHelpAvailable && shortcutsHelpOpen)
                                         shortcutsHelpDialog.close()
    onActiveFocusChanged: if (!activeFocus)
                              pressedShortcutKeys = ({})

    readonly property bool remoteControlsVisible: contentLayer.visible && (chromeRoute === "remoteControl"
                                                                           || navBar.remoteMenuOpen || (
                                                                               miniPlayer.visible
                                                                               && miniPlayer.remoteShown))
    onRemoteControlsVisibleChanged: RemoteTargets.setControlsVisible(remoteControlsVisible)
    property var mediaInfoItem: ({})
    // A provider screen asked for while something plays (a release picker).
    property var providerOverlay: null
    property var downloadsReturnFocus: null
    property bool downloadsDestinationRequested: false
    property var pendingPlaybackBackItem: ({})
    textInputActive: Qt.inputMethod.visible || InputKeys.isTextInputItem(root.Window.window
                                                                         ? root.Window.window.activeFocusItem : null)
    property var navigationTarget: routeStack
    readonly property var playbackTarget: {
        if (busyOverlayLoader.item?.cancellable)
            return busyOverlayLoader.item
        if (toast.retryActionVisible && !conflictPrompt.active && !textInputActive && !providerReviewLoader.item)
            return toast
        return playerExpanded ? videoSurface : null
    }
    readonly property var consentDialog: browserPrompt.item || networkConsentLoader.item
    activeTarget: startupFailurePending ? startupFailureLoader.item : updateDialog.open ? updateDialog :
                                                                                          tlsTrustPending
                                                                                          ? tlsTrustDialog :
                                                                                            consentDialog
                                                                                            ? consentDialog :
                                                                                              providerInstallDialog.visible
                                                                                              ? providerInstallDialog :
                                                                                                fileDropDialog
                                                                                                && fileDropDialog.visible
                                                                                                ? fileDropDialog :
                                                                                                  openMenu.opened
                                                                                                  ? openMenu :
                                                                                                    playProblemPending
                                                                                                    ? playProblemLoader.item :
                                                                                                      remoteGroupConfirmationPending
                                                                                                      ? remoteGroupConfirmationLoader.item :
                                                                                                        providerOverlay
                                                                                                        ? providerOverlayLoader.item :
                                                                                                          Downloads.opened
                                                                                                          ? downloadsDialogLoader.item :
                                                                                                            itemMenuOpen
                                                                                                            ? itemContextMenuLoader.item :
                                                                                                              mediaInfoVisible
                                                                                                              ? mediaInfoOverlayLoader.item :
                                                                                                                playbackTarget
                                                                                                                || providerReviewLoader.item
                                                                                                                || conflictPrompt.item
                                                                                                                || navigationTarget
    // Back can start on the page or the busy panel and repeat over the
    // first picture. Only that burst belongs to the cancelled start.
    readonly property Timer startBack: Timer {
        interval: 300
    }

    function repeatedStartBack(target) {
        if (!Platform.isTV || (!App.playbackStarting && !startBack.running))
            return false
        if (target !== videoSurface && target !== busyOverlayLoader.item && target !== navigationTarget)
            return false
        const repeated = startBack.running
        startBack.restart()
        return repeated
    }

    backFirst: function (target) {
        if (repeatedStartBack(target))
            return true
        return target === navigationTarget && !textInputActive && !navBar.menuOpen && (App.callOffPlay()
                                                                                       || root.callOffNextItem())
    }
    backHandler: function (asked) {
        return root.back(asked === routeStack)
    }
    globalHandler: function (key, phase, repeat, modifiers) {
        if (phase === "press" && !repeat) {
            lastLostFocus = null
            restoreInputFocus()
        }
        // Between live streams the busy overlay owns input. A channel
        // change still supersedes the pending rejoin, even in its grace period.
        // Minimised, the player leaves these keys to the page.
        if ((App.reconnectingLive || App.changingChannel) && playerHoldsScreen && (activeTarget
                                                                                   === busyOverlayLoader.item
                                                                                   || activeTarget
                                                                                   === navigationTarget)
                && LiveTvKeys.route(LiveTv, key, phase, repeat, modifiers))
            return true
        return root.globalShortcut(key, phase, repeat, modifiers)
    }
    readonly property var player: Player
    readonly property bool playerSessionActive: player.sessionActive
    readonly property bool playerExpanded: miniPlayer.playerExpanded
    readonly property bool videoExpanded: player.visible && player.mediaKind === "video"
    onVideoExpandedChanged: Art.setVideoExpanded(videoExpanded)
    // The player owns the screen for a whole queue step, not only while a file
    // is decoding. mpv drops the surface the instant it reports end-of-file and
    // the next item takes most of a second to negotiate, so keying the shell on
    // player.visible alone flashed the details page between every two tracks.
    readonly property bool playerHoldsScreen: playerExpanded || (App.playbackTransition && !miniPlayer.localMinimized)
    readonly property string errorTextValue: App.errorText
    readonly property bool busyValue: App.busy
    readonly property bool startPanelVisible: Boolean(busyOverlayLoader.item)
    // Let a second quick OK land on the original action, never on Cancel.
    Timer {
        id: startGrace
        running: App.playbackStarting
        interval: 1000
    }
    readonly property string busyTextValue: App.busyText
    property real keyboardAvoidance: 0

    // The room the system's own furniture takes: the clock and notifications
    // at the top, the gesture bar at the bottom, a cutout at either side.
    // Read from the shell rather than from the layer it insets, because an
    // item that moves itself by its own safe area never settles.
    readonly property bool interfaceSharesScreen: !root.playerHoldsScreen
    readonly property real safeTopPx: interfaceSharesScreen ? root.SafeArea.margins.top : 0
    readonly property real safeBottomPx: interfaceSharesScreen ? root.SafeArea.margins.bottom : 0
    readonly property real safeLeftPx: interfaceSharesScreen ? root.SafeArea.margins.left : 0
    readonly property real safeRightPx: interfaceSharesScreen ? root.SafeArea.margins.right : 0

    // Playback takes the whole panel; everything else leaves the system's
    // bars visible and stays clear of them.
    onInterfaceSharesScreenChanged: {
        NativeWindow.setImmersive(!interfaceSharesScreen)
        // A brightness set with a finger was for the picture.
        if (interfaceSharesScreen)
            NativeWindow.setScreenBrightness(-1)
    }

    function refreshKeyboardAvoidance() {
        if (!Qt.inputMethod.visible) {
            keyboardAvoidance = 0
            return
        }
        const window = root.Window.window
        const focusItem = window ? window.activeFocusItem : null
        if (!InputKeys.isTextInputItem(focusItem) || !focusItem.mapToItem) {
            keyboardAvoidance = 0
            return
        }
        const keyboardRect = Qt.inputMethod.keyboardRectangle
        const keyboardTop = keyboardRect && keyboardRect.height > 0 ? keyboardRect.y : root.height
        const focusPos = focusItem.mapToItem(root, 0, 0)
        const focusBottom = focusPos.y + focusItem.height + keyboardAvoidance
        const overlap = focusBottom + Metrics.scaled(24) - keyboardTop
        keyboardAvoidance = Math.max(0, Math.min(overlap, root.height * 0.45))
    }

    Behavior on keyboardAvoidance {
        enabled: !Theme.reducedMotion
        NumberAnimation {
            duration: 120
            easing.type: Easing.OutCubic
        }
    }

    Connections {
        target: Qt.inputMethod
        function onVisibleChanged() {
            root.refreshKeyboardAvoidance()
        }

        function onKeyboardRectangleChanged() {
            root.refreshKeyboardAvoidance()
        }
        function onAnchorRectangleChanged() {
            root.refreshKeyboardAvoidance()
        }
    }

    Connections {
        target: NativeWindow
        function onPointerBackRequested() {
            if (!root.repeatedStartBack(root.inputTarget))
                root.back()
        }
        function onPointerForwardRequested() {
            root.forward()
        }
        function onPlatformSurfaceExposed(exposed) {
            if (exposed)
                root.restoreInputFocus()
        }
    }

    function usableFocus(item) {
        if (!item || !item.visible || !item.enabled || item.width <= 0 || item.height <= 0)
            return false
        return !(item instanceof Loader) || !!item.item
    }

    readonly property bool navigationInput: inputTarget === routeStack || inputTarget === navBar || inputTarget
                                            === miniPlayer

    // A focused control can disappear without the window changing its focus
    // item. Watch the control too, including empty lists and unfilled loaders.
    readonly property Item lostInputFocus: {
        const item = root.Window.window ? root.Window.window.activeFocusItem : null
        if (!item)
            return root
        // A popup can leave focus above the shell when it closes. While open,
        // its own controls (including Qt's file picker) are none of ours.
        if (!activeFocus) {
            for (let above = root.parent; above; above = above.parent) {
                if (above === item)
                    return item
            }
            return null
        }
        if (!usableFocus(item) || item === miniPlayer)
            return item
        if (routeStack.activeFocus && activePage && !activePage.activeFocus)
            return item
        // A page with its own start can recover from a disabled child or an
        // empty list. Other pages keep their grid focused while it fills.
        if (activePage?.activeFocus && activePage.focusInitial && (item === activePage || item.count === 0))
            return item
        return item === inputTarget && !navigationInput ? item : null
    }
    // A page being swapped out drops focus for the rest of the turn.
    onLostInputFocusChanged: if (lostInputFocus)
                                 Qt.callLater(restoreInputFocus)
    property Item lastLostFocus: null

    // Coming back from the background can leave the scene with nothing
    // focused as well: the window has the remote's keys again, but no item
    // takes them. Put focus back where the shell already says input belongs.
    function restoreInputFocus() {
        const window = root.Window.window
        if (!window || !lostInputFocus)
            return
        // Without the window's own focus nobody has any. An on-screen keyboard
        // may only be borrowing it, and a file dialog keeps its place.
        if (!window.activeFocusItem && (Qt.inputMethod.visible || !root.parent.focus))
            return
        // A layout may still owe a row its width, or a view may not yet
        // have published the count that makes it visible.
        if (lostInputFocus.width <= 0 || lostInputFocus.height <= 0)
            lostInputFocus.parent?.ensurePolished()
        lostInputFocus?.ensurePolished()
        if (!lostInputFocus)
            return
        // Something hidden still passes its keys on to the shell. Once per key
        // is enough there, should it insist on having the focus.
        if (activeFocus) {
            if (lastLostFocus === lostInputFocus)
                return
            lastLostFocus = lostInputFocus
        }
        // A focus scope remembers its last child, even a list that has since
        // emptied and disappeared. Check where focus actually landed.
        const owner = inputTarget
        // A queue step can disable the button just pressed.
        if (owner === miniPlayer && miniPlayer.visible) {
            miniPlayer.focusTitle()
            return
        }
        const target = owner === routeStack ? activePage : owner
        if (usableFocus(target))
            InputKeys.focus(target)
        // Touch leaves the route selected. Back and shortcuts need only the shell.
        if (!activeFocus)
            root.forceActiveFocus()
        if (!Metrics.keyboardFocusActive || !lostInputFocus)
            return
        if (!navigationInput) {
            if (usableFocus(owner))
                focusFirstControl(owner)
            return
        }
        if (navBar.menuOpen || pageInputOwned || routeStack.pendingLoader)
            return
        if (usableFocus(activePage)) {
            if (activePage.focusInitial)
                activePage.focusInitial()
            else if (target !== activePage)
                InputKeys.focus(activePage)
        }
        if (lostInputFocus && navBar.enabled)
            focusNavBar()
    }

    // The tab chain can leave a dialog. Only take a stop inside it.
    function focusFirstControl(dialog) {
        if (dialog.focusInitial) {
            dialog.focusInitial()
            return
        }
        const first = dialog.nextItemInFocusChain()
        let item = first
        do {
            let up = item.parent
            while (up && up !== dialog)
                up = up.parent
            if (!up)
                return
            if (usableFocus(item)) {
                InputKeys.focus(item)
                return
            }
            item = item.nextItemInFocusChain()
        } while (item !== first)
    }

    Connections {
        target: root.Window.window
        function onActiveFocusItemChanged() {
            root.refreshKeyboardAvoidance()
        }
    }

    Connections {
        target: App
        function onExpandPlayerRequested() {
            miniPlayer.localMinimized = false
        }
        function onInitializedChanged() {
            if (App.initialized)
                root.applyInitializedRoute()
        }
        function onAggressiveMemoryPressure() {
            if (!root.itemMenuOpen)
                root.itemMenuLoaded = false
            routeStack.trim()
        }
        function onToastMessage(message, isError) {
            toast.show(message, 0, isError)
        }
        function onStorageNotice(message, shown) {
            if (shown)
                toast.show(message, toast.actionDurationMs)
            else
                toast.dismissErrors(entry => entry.text === message)
        }
        function onRemoteUiActionRequested(action) {
            root.handleRemoteUiAction(action)
        }
        function onRemoteMessageRequested(message) {
            remoteMessageText.text = message
            remoteMessage.visible = true
            remoteMessageTimer.restart()
        }
        function onRemoteContentRequested(itemId, itemType, title) {
            root.exitPlaybackForRemoteNavigation("remote-content")
            root.pushRoute("itemDetails", {
                               "itemId": itemId,
                               "itemType": itemType || "Video",
                               "title": title || qsTr("Selected item"),
                               "returnRoute": root.route
                           })
        }
    }

    Connections {
        target: Providers
        function onRestoredChanged() {
            if (App.initialized)
                root.applyInitializedRoute()
        }
        function onAccountSetupStarted(accountId) {
            // The accounts page shows the new profile connecting, and keeps
            // any failure beside it; success needs nothing from the viewer.
            root.linkingAccountId = accountId
            Router.reset("accounts", {
                             "onboarding": accountId
                         })
            root.navigationTarget = routeStack
            InputKeys.focus(routeStack)
        }
        // A new sign-in opens straight into its library. The profile just
        // signed in to is what Spool opens with from now on, unless this
        // server was already set to ask who is watching; both are changed on
        // the accounts page, not asked about after every sign-in.
        function onAccountSelectionFinished(accountId, selected) {
            if (accountId !== root.linkingAccountId)
                return
            root.linkingAccountId = ""
            if (!selected) {
                App.playAfterSignIn(accountId, false)
                return
            }
            const account = Providers.accounts.find(entry => entry.id === accountId)
            if (!account || String(account.startupMode || "") !== "ask")
                Providers.setStartupChoice(accountId, "always")
            Providers.finishOnboarding(accountId)
            root.goHome()
            // A sign-in asked for by a Play that failed goes on with it.
            App.playAfterSignIn(accountId, true)
            if (account)
                toast.show(account.detail ? qsTr("Signed in to %1").arg(account.detail) : qsTr("Signed in"))
        }
        function onComponentRequested(context) {
            root.providerOverlay = context
        }
    }

    // An update that asks for more access waits for the viewer's OK.
    property string providerReviewId: ""

    Connections {
        target: Store
        function onReviewRequested(id) {
            root.providerReviewId = id
        }
        function onUpdateWaiting(id, name) {
            toast.show(qsTr("%1 will update when playback ends.").arg(name))
        }
    }

    ProviderUpdateNotices {
        held: root.playerHoldsScreen
        onNotify: (message, detailsId) => {
            if (detailsId.length === 0) {
                toast.show(message, toast.actionDurationMs)
                return
            }
            toast.showAction(message, "What's new", function () {
                root.pushRoute("providerDetails", {
                                   "moduleId": detailsId
                               })
            }, toast.actionDurationMs, true)
        }
    }

    function closeProviderReview() {
        providerReviewId = ""
        Qt.callLater(function () {
            if (root.activeTarget)
                InputKeys.focus(root.activeTarget)
        })
    }

    function resolveNetworkConsent(approved) {
        if (networkConsentPending)
            Providers.resolveNetworkConsent(String(networkConsent.id), approved)
        Qt.callLater(function () {
            if (root.activeTarget)
                InputKeys.focus(root.activeTarget)
        })
    }

    Component.onDestruction: {
        if (root.networkConsentPending)
            Providers.resolveNetworkConsent(String(root.networkConsent.id), false)
    }
    // The account whose sign-in has just finished and is still connecting.
    property string linkingAccountId: ""

    function showToastAction(message, actionText, callback) {
        toast.showAction(message, actionText, callback)
    }

    function defaultRoute() {
        if (!root.signedIn)
            return Providers.waitingAccounts.length > 0 ? "accounts" : "addProvider"
        return "home"
    }

    // The page an earlier run was ended on. Nothing is shown before its source
    // is there, so it opens the way any page does.
    function restoreRecoveredRoute() {
        if (!Router.recoveryPending || !App.initialized || !Providers.restored || Providers.startupChoicePending)
            return
        const itemId = String(root.routeArgs.itemId || root.routeArgs.personId || "")
        if (itemId.length > 0) {
            const account = Sources.accountOf(itemId)
            if (!account || Providers.accounts.some(source => source.id === account && source.needsSignIn))
                return
        }
        if (root.route === "libraryGrid") {
            if (Libraries.catalogCount === 0 || !App.returnToBrowse(root.routeArgs))
                return
            showGridPlace()
        }
        Router.finishRecovery()
    }

    // A page that does not come back soon gives way to Home.
    Timer {
        interval: 4000
        running: Router.recoveryPending && App.initialized
        onTriggered: Router.reset("home")
    }

    Connections {
        target: Sources
        function onConfirmBrowserDownload() {
            browserPrompt.active = true
            InputKeys.focus(browserPrompt.item)
        }
        function onSourceAvailable() {
            root.restoreRecoveredRoute()
        }
    }

    function applyInitializedRoute() {
        if (!Providers.restored)
            return
        // A recovered page must never bypass a server's startup viewer choice.
        if (Providers.offline && root.signedIn)
            Router.reset("home")
        else if (Providers.startupChoicePending)
            Router.reset("accounts", {
                             "startup": true
                         })
        else if (Router.recoveryPending && root.signedIn)
            root.restoreRecoveredRoute()
        else
            Router.reset(root.defaultRoute())
    }

    // Every platform states its own text rendering rather than inheriting a
    // default, so that tuning one cannot quietly move another.
    //
    // A television draws a 1080p scene that the panel upscales to 4K over an
    // RGBW subpixel layout: there is no subpixel geometry worth rendering for,
    // and anything soft at 1080p is softer again by the time it reaches the
    // screen. It takes the platform rasterizer with full hinting, which is
    // what keeps stems on whole pixels and glyphs crisp through the upscale.
    //
    // Linux native rendering goes through the platform FreeType/fontconfig
    // path, including the user's antialiasing and subpixel policy. Light
    // hinting keeps baselines aligned without snapping stems to whole pixels.
    // The durable render-mode setting owns the text rasterizer.
    Component.onCompleted: {
        // A phone is a finger until something says otherwise. The pointer
        // handlers above only fire once the app has been touched, so without
        // this the first frame is laid out to a mouse's sizes.
        if (!Platform.hasDesktopPointer && !Platform.isTV) {
            Metrics.coarsePointer = true
            Metrics.keyboardFocusActive = false
        }
        if (Platform.isTV) {
            // Full hinting snaps stems to whole pixels, which is what makes
            // the television's text look chiselled at a viewing distance.
            // Hinting the vertical metrics alone keeps the weight and the
            // baseline crisp while curves antialias smoothly.
            Typography.sansHinting = Font.PreferVerticalHinting
        } else if (Qt.platform.os === "linux") {
            Typography.sansHinting = Font.PreferVerticalHinting
        }
        // The TV keeps its two-step text entry: there the field taking focus
        // is what raises the on-screen keyboard, so the row stays the D-pad
        // target until Select is pressed.
        Theme.textEntryFollowsFocus = !Platform.isTV
        if (App.initialized)
            root.applyInitializedRoute()
    }

    // The catalog, not the visible rows: a viewer whose libraries are all
    // hidden or Home-only has none, yet can be restored to one of them.
    Connections {
        target: Libraries
        function onCatalogCountChanged() {
            root.restoreRecoveredRoute()
        }
    }

    Binding {
        target: App
        property: "playerMinimized"
        value: miniPlayer.localMinimized
    }

    onPlayerExpandedChanged: {
        if (playerExpanded) {
            preparePlaybackBackNavigation(PlayQueue.currentEntry)
            focusPlayerInput()
        } else if (!player.visible && !miniPlayer.localMinimized && !App.playbackTransition) {
            playerClosed()
        }
    }

    function playerClosed() {
        closingPlayer = true
        finishPlaybackBackNavigation()
        closingPlayer = false
        navigationTarget = routeStack
        InputKeys.focus(routeStack)
    }

    // The next item covers the screen while it loads, and so does what a group
    // starts here. Back is about that one, not about the page nobody sees, and
    // closes the player as it always does: music goes on in the mini player.
    // Where the channel keys have got to while the player has no picture.
    function channelStepText() {
        const channel = LiveTv.targetChannel
        return LiveTv.waitingForChannels ? qsTr("Loading channels…") : [channel.channelNumber, channel.title].filter(
                                               Boolean).join(" · ")
    }

    function callOffNextItem() {
        const betweenItems = App.playbackTransition
        if (playerExpanded || miniPlayer.localMinimized || !(betweenItems || App.playbackStarting && busyValue))
            return false
        if (miniPlayer.canMinimize) {
            minimizePlayback()
            return true
        }
        if (!App.cancelPendingPlayback())
            return false
        if (betweenItems) {
            preparePlaybackBackNavigation(PlayQueue.currentEntry)
            playerClosed()
        }
        return true
    }

    function focusPlayerInput() {
        videoSurface.focusInput()
    }

    property bool miniPlayerHintShown: false

    function minimizePlayback(forGuide = false) {
        if (!miniPlayer.minimizeLocal(forGuide))
            return false
        if (Platform.isTV && !miniPlayerHintShown) {
            miniPlayerHintShown = true
            toast.show(qsTr("Still playing. Press Up past the menu for the controls."))
        }
        pendingPlaybackBackItem = ({})
        focusContent()
        return true
    }

    function preparePlaybackBackNavigation(item) {
        if (RoutePolicy.itemIdFor(item).length <= 0) {
            pendingPlaybackBackItem = ({})
            return
        }
        pendingPlaybackBackItem = item
        routeStack.preloadRoute("itemDetails")
    }

    function finishPlaybackBackNavigation() {
        const item = pendingPlaybackBackItem
        pendingPlaybackBackItem = ({})
        const itemId = RoutePolicy.itemIdFor(item)
        if (itemId.length <= 0)
            return false
        if (route === "itemDetails" && activePage && activePage.returnFromPlayback && activePage.returnFromPlayback(
                    itemId))
            return true
        const returnRoute = route === "itemDetails" ? String(routeArgs.returnRoute || "home") : route
        return openDetailsRoute({
                                    "model": PlayQueue,
                                    "itemId": itemId,
                                    "itemType": RoutePolicy.itemTypeFor(item),
                                    "source": "playback",
                                    "returnRoute": returnRoute,
                                    "focusIndex": Math.max(0, PlayQueue.currentIndex)
                                })
    }

    // Pages serve one route after another, so a route records where it was
    // left, and shows that again on return. Every listing shares one grid and
    // one browse session, so a grid route records what it showed as well.
    function rememberPlace() {
        const page = routeStack.activeItem
        if (routeStack.activeRoute === route && page && page.rememberPlace)
            page.rememberPlace()
    }

    function returnToGrid() {
        if (route === "libraryGrid" && App.returnToBrowse(routeArgs))
            showGridPlace()
    }

    function showGridPlace() {
        const page = routeStack.activeItem
        if (page && page.returnToPlace)
            page.returnToPlace(Number(routeArgs.focusIndex || 0), routeArgs.rowKey)
    }

    function popRoute(fallback) {
        rememberPlace()
        Router.pop(fallback)
        returnToGrid()
        InputKeys.focus(routeStack)
    }

    // A grid's route says what it shows from the start.
    function argsFor(nextRoute, args) {
        return Object.assign({}, args, nextRoute === "libraryGrid" ? App.browsePlace() : null)
    }

    function pushRoute(nextRoute, args) {
        rememberPlace()
        Router.push(nextRoute, argsFor(nextRoute, args))
        navigationTarget = routeStack
        InputKeys.focus(routeStack)
    }

    // `open` can put a folder in place of the list on screen, which is then a
    // place of its own for Back.
    function openFromGrid(open) {
        rememberPlace()
        const visit = Browse.visit
        open()
        if (Browse.visit === visit)
            return
        Router.push("libraryGrid", argsFor("libraryGrid"))
        InputKeys.focus(routeStack)
    }

    function commitDetailsRoute(args, source, focusIndex) {
        if (!args) {
            console.warn("details route ignored: missing item id", source || "", Math.max(0, Number(focusIndex || 0)))
            return false
        }
        if (RoutePolicy.detailsNavigationMode(route, routeArgs, args, source) === "replace") {
            Router.replace("itemDetails", args)
            InputKeys.focus(routeStack)
        } else {
            pushRoute("itemDetails", args)
        }
        return true
    }

    function openDetailsRoute(request) {
        return commitDetailsRoute(RoutePolicy.normalizeDetailsRoute(request, Browse, route), request ? request.source : "",
                                  request ? request.focusIndex : 0)
    }

    function openDetailsAt(model, index, source, returnRoute, parent) {
        const nextModel = model || (Browse.items)
        return commitDetailsRoute(RoutePolicy.detailsRouteAt(nextModel, index, source, returnRoute, route, parent,
                                                             Browse), source, index)
    }

    // Details pages remember, per account and item type, how much overview
    // and credit space their last fully loaded page took, so the next first
    // load holds the right space. Kept here and on disk, so it outlives a
    // trimmed page and a restart; keys are opaque account prefixes and types.
    readonly property var detailLayoutMemory: {
        try {
            return JSON.parse(detailLayoutStore.memory)
        } catch (error) {
            return ({})
        }
    }
    function rememberDetailLayout(key, layout) {
        const memory = Object.assign({}, detailLayoutMemory)
        if (JSON.stringify(memory[key]) === JSON.stringify(layout))
            return
        memory[key] = layout
        detailLayoutStore.memory = JSON.stringify(memory)
    }
    Persist.Settings {
        id: detailLayoutStore
        category: "detailLayout"
        property string memory: "{}"
    }

    // spoolet open: select an item the way a person would, so automation
    // exercises the same route, model and snapshot as a real selection.
    function automationOpen(source, index) {
        const page = activePage
        const onDetails = route === "itemDetails" && page
        if (source === "context" && onDetails && page.openContextItem) {
            if (index < 0 || index >= Content.detailSeasons.count)
                return false
            page.openContextItem(index)
            return true
        }
        if (source === "similar" && onDetails && page.openSimilarItem) {
            if (index < 0 || index >= Content.detailSimilarItems.count)
                return false
            page.openSimilarItem(index)
            return true
        }
        const model = source === "browse" ? Browse.items : source === "resume" ? Home.resumeItems : source === "next-up"
                                                                                 ? Home.nextUpItems : null
        if (!model || index < 0 || index >= model.count)
            return false
        return openDetailsAt(model, index, source === "browse" ? "movies" : source, route)
    }

    function openSeriesDetails(seriesId, seriesName, returnRoute) {
        const id = String(seriesId || "")
        if (id.length <= 0)
            return false
        const title = String(seriesName || "Series")
        Content.prepareLinkedItem(id, title, "Series", "", title, "")
        return openDetailsAt(Content.linkedItems, 0, "series-link", returnRoute || route)
    }

    function openSeasonDetails(seriesId, seasonId, seasonName, seriesName, returnRoute) {
        const showId = String(seriesId || "")
        const id = String(seasonId || "")
        if (showId.length <= 0 || id.length <= 0)
            return false
        Content.prepareLinkedItem(id, String(seasonName || "Season"), "Season", showId, String(seriesName || ""), id)
        return openDetailsAt(Content.linkedItems, 0, "season-link", returnRoute || route)
    }

    function replaceRoute(nextRoute, args) {
        Router.replace(nextRoute, argsFor(nextRoute, args))
        navigationTarget = routeStack
        InputKeys.focus(routeStack)
    }

    function goHome() {
        if (Providers.startupChoicePending && !Providers.offline) {
            Router.reset("accounts", {
                             "startup": true
                         })
            navigationTarget = routeStack
            InputKeys.focus(routeStack)
            return
        }
        Router.reset("home")
        App.goHome()
        navigationTarget = routeStack
        InputKeys.focus(routeStack)
    }

    function exitPlaybackForRemoteNavigation(reason) {
        if (!playerSessionActive)
            return
        pendingPlaybackBackItem = ({})
        player.stopWithReason(reason, true)
    }

    function handleRemoteUiAction(action) {
        if (action === "toggle-osd") {
            if (playerExpanded)
                videoSurface.toggleOsd()
            return
        }
        if (action === "fullscreen") {
            if (!Platform.isTV && Platform.hasDesktopPointer)
                NativeWindow.toggleFullScreen()
            return
        }
        if (action === "context-menu") {
            if (playerExpanded)
                videoSurface.openPlaybackSettings()
            else
                openContextMenu()
            return
        }
        if (action === "settings") {
            if (playerExpanded)
                videoSurface.openPlaybackSettings()
            else
                pushRoute("settings")
            return
        }
        if (action === "search") {
            exitPlaybackForRemoteNavigation("remote-search")
            pushRoute("search")
            return
        }
        if (action === "home") {
            exitPlaybackForRemoteNavigation("remote-home")
            goHome()
            return
        }
        if (action === "guide" && ProviderCapabilities.liveTv) {
            if (!minimizePlayback(true))
                exitPlaybackForRemoteNavigation("remote-guide")
            if (chromeRoute === "liveTv" && activePage?.showGuide) {
                activePage.showGuide()
                return
            }
            pushRoute("liveTv", {
                          "tab": "guide"
                      })
        }
    }

    function reconnectAccount(accountId) {
        const account = (Providers.accounts || []).find(entry => entry.id === accountId)
        return account ? Providers.beginSetup(account.moduleId, accountId, "reconnect") : null
    }

    // The fix a play problem offers: the account's settings or its reconnect.
    function runPlayIssue(action, accountId) {
        if (action === "settings") {
            const context = Providers.openSettings(accountId)
            if (context)
                openProviderScreen(context)
            else
                App.showErrorToast(qsTr("This account’s settings aren’t available until it’s open."))
        } else if (action === "signIn") {
            const context = reconnectAccount(accountId)
            if (context) {
                // Leaving the sign-in leaves the Play waiting on it too.
                context.finished.connect((result, cancelled) => {
                    if (cancelled)
                        App.playAfterSignIn(accountId, false)
                })
                openProviderScreen(context)
            } else {
                App.playAfterSignIn(accountId, false)
            }
        }
    }

    function openProviderScreen(context) {
        if (context)
            pushRoute("providerScreen", {
                          "context": context
                      })
    }

    function openCollectionEditor(containerId, title) {
        if (!containerId || !Sources.collectionEditingAvailable(containerId))
            return false
        pushRoute("collectionEditor", {
                      containerId: containerId,
                      title: title
                  })
        return true
    }

    function openFiles() {
        if (!fileIntakeAvailable || !fileDropDialog || fileInputBlocked || fileDropDialog.opened)
            return false
        fileDropDialog.openFiles()
        return true
    }

    // What the system asked Spool to open. A menu left open would keep it
    // waiting; a question that needs an answer still does.
    function takeOpenRequests() {
        const urls = fileDropDialog ? OpenRequests.take() : []
        if (urls.length === 0)
            return
        if (shortcutsHelpOpen)
            shortcutsHelpDialog.close()
        if (itemMenuOpen)
            itemContextMenuLoader.item.closeMenu()
        if (mediaInfoVisible)
            closeMediaInfo()
        if (navBar.menuOpen)
            navBar.back()
        if (openMenu.opened)
            openMenu.close()
        if (textInputActive && !releaseTextInput()) {
            Qt.inputMethod.hide()
            InputKeys.focus(routeStack)
        }
        fileDropDialog.submitUrls(urls, true)
    }

    Connections {
        target: OpenRequests
        function onArrived() {
            root.takeOpenRequests()
        }
    }

    function openPlaybackSetting(key) {
        if (conflictPrompt.active || textInputActive || updateDialog.open || tlsTrustPending || networkConsentPending
                || providerInstallDialog.visible || remoteGroupConfirmationPending || providerOverlay
                || playProblemPending || Downloads.opened || itemMenuOpen || mediaInfoVisible || (fileDropDialog
                                                                                                  && fileDropDialog.opened)
                || pageInputOwned)
            return false
        return videoSurface.openPlaybackSetting(key)
    }

    // Whether there was an input to leave. A field that is no focus stop of its
    // own has nothing to step back to, so Back goes on to the page.
    function releaseTextInput() {
        let item = root.Window.window ? root.Window.window.activeFocusItem : null
        while (item && item !== root) {
            if (item.releaseTextInput && item.releaseTextInput())
                return true
            item = item.parent
        }
        const keyboardOpen = Qt.inputMethod.visible
        Qt.inputMethod.hide()
        return keyboardOpen
    }

    function back(pageAsked = false) {
        if (conflictPrompt.item)
            return conflictPrompt.item.back()
        if (updateDialog.open)
            return updateDialog.back()
        if (tlsTrustPending)
            return tlsTrustDialog.back()
        if (browserPrompt.active) {
            browserPrompt.answer(false)
            return true
        }
        if (networkConsentPending) {
            resolveNetworkConsent(false)
            return true
        }
        if (shortcutsHelpOpen)
            return shortcutsHelpDialog.back()
        if (providerInstallDialog.visible)
            return true
        if (fileDropDialog && fileDropDialog.visible)
            return fileDropDialog.back()
        if (openMenu.opened)
            return openMenu.back()
        if (playProblemPending) {
            App.dismissPlayProblem()
            return true
        }
        if (remoteGroupConfirmationPending) {
            RemoteTargets.confirmLeaveGroup(false)
            return true
        }
        if (providerReviewLoader.item)
            return providerReviewLoader.item.back()
        if (providerOverlay) {
            providerOverlay.close()
            return true
        }
        if (Downloads.opened) {
            if (downloadsDialogLoader.item)
                return downloadsDialogLoader.item.back()
            Downloads.close()
            return true
        }
        if (textInputActive && releaseTextInput())
            return true
        if (navBar.visible && navBar.menuOpen) {
            navBar.back()
            return true
        }
        if (diagnosticsVisible) {
            Settings.setValue("shell/diagnostics", false)
            return true
        }
        if (itemMenuOpen && itemContextMenuLoader.item) {
            itemContextMenuLoader.item.closeMenu()
            return true
        }
        if (mediaInfoVisible) {
            closeMediaInfo()
            return true
        }
        if (navigationTarget === updatePrompt && updatePrompt.visibleNow)
            return updatePrompt.back()
        if (root.playerExpanded) {
            if (miniPlayer.canMinimize) {
                root.minimizePlayback()
                return true
            }
            if (root.player.backAllowed || Platform.touchscreen || Platform.isTV) {
                root.preparePlaybackBackNavigation(PlayQueue.currentIndex >= 0 ? PlayQueue.get(PlayQueue.currentIndex) :
                                                                                 ({}))
                root.player.stopWithReason("shell-back-fallback", true)
            }
            return true
        }
        if (miniPlayer.localMinimized && miniPlayer.liveVideo && chromeRoute === "liveTv") {
            if (!pageAsked && routeStack.back())
                return true
            miniPlayer.expand()
            return true
        }
        return callOffNextItem() || pageBack.back(pageAsked)
    }

    function forward() {
        if (consentDialog || tlsTrustPending || textInputActive || (navBar.visible && navBar.menuOpen)
                || diagnosticsVisible || itemMenuOpen || providerOverlay || Downloads.opened || mediaInfoVisible
                || playerHoldsScreen)
            return true
        if (!Router.canForward)
            return false
        rememberPlace()
        if (!Router.forward())
            return false
        returnToGrid()
        navigationTarget = routeStack
        InputKeys.focus(routeStack)
        return true
    }

    function openContextMenu() {
        if (navigationTarget !== routeStack)
            return false
        if (activePage?.channelMenu)
            return activePage.channelMenu()
        return routeStack.longPress()
    }

    function openItemMenu(item, anchorItem, context) {
        if (Metrics.coarsePointer)
            NativeWindow.hapticLongPress()
        itemMenuLoaded = true
        return itemContextMenuLoader.item ? itemContextMenuLoader.item.openForItem(item || ({}), anchorItem || null,
                                                                                   context || ({})) : false
    }

    // For the cards, which know no service: see MediaItemCard.downloadMark.
    function downloadMark(itemId) {
        void Downloads.marksRevision
        return Downloads.markFor(String(itemId || ""))
    }

    function openDownloads(itemId, returnFocus, destination, item) {
        downloadsReturnFocus = returnFocus || navigationTarget
        downloadsDestinationRequested = Boolean(destination)
        Downloads.open(itemId || "", DownloadStatus.about(item))
    }

    readonly property var viewDownloads: () => openDownloads("")

    Connections {
        target: Downloads
        function onAnnounced(message) {
            // The open list says it itself.
            if (!Downloads.opened)
                toast.showAction(message, qsTr("View"), root.viewDownloads, toast.actionDurationMs, true)
        }
        function onOpenedChanged() {
            if (Downloads.opened) {
                toast.withdraw(root.viewDownloads)
                if (!root.downloadsReturnFocus)
                    root.downloadsReturnFocus = root.navigationTarget
            } else {
                const target = root.downloadsReturnFocus
                root.downloadsReturnFocus = null
                root.downloadsDestinationRequested = false
                Qt.callLater(() => InputKeys.focus(root.providerOverlay || root.itemMenuOpen ? root.activeTarget :
                                                                                               target && target.visible
                                                                                               ? target :
                                                                                                 root.activeTarget))
            }
        }
    }

    function openLibraryMenu(library, anchorItem, context) {
        const options = Object.assign({}, context || ({}), {
                                          "library": true
                                      })
        return openItemMenu(library || ({}), anchorItem, options)
    }

    function finishItemMenuOpeningGesture() {
        if (itemContextMenuLoader.item)
            itemContextMenuLoader.item.finishOpeningGesture()
    }

    function restoreFocusAfterItemMenu() {
        if (providerOverlay || Downloads.opened || mediaInfoVisible || diagnosticsVisible || playerExpanded)
            return
        navigationTarget = routeStack
        InputKeys.focus(routeStack)
    }

    function mediaInfoAvailable(item) {
        const type = String(item && item.itemType || "")
        return Boolean(item && item.movieId && type !== "Series" && type !== "Season")
    }

    function openMediaInfo(item) {
        if (!mediaInfoAvailable(item))
            return false
        mediaInfoItem = item || ({})
        if (mediaInfoItem.movieId)
            Content.loadItemDetail(mediaInfoItem.movieId)
        mediaInfoVisible = true
        return true
    }

    function closeMediaInfo() {
        mediaInfoVisible = false
        mediaInfoItem = ({})
        InputKeys.focus(routeStack)
    }

    function openPerson(person) {
        const personId = String(person && person.id || "")
        if (personId.length <= 0)
            return false
        const args = {
            personId: personId,
            personName: String(person.name || "Person"),
            personRole: String(person.role || ""),
            personType: String(person.type || "Person"),
            personImageTag: String(person.imageTag || "")
        }
        if (route === "personDetails" && String(routeArgs.personId || "") === personId)
            replaceRoute("personDetails", args)
        else
            pushRoute("personDetails", args)
        return true
    }

    function currentMediaItem() {
        const page = routeStack.activeItem
        const item = page && page.currentMediaItem ? page.currentMediaItem() : null
        return item || ({})
    }

    function focusNavBar() {
        if (setupRoute || root.choosingViewer || !navBar.visible)
            return
        const page = routeStack.activeItem
        if (page && page.revealHeader)
            page.revealHeader()
        navigationTarget = navBar
        // Focus the button directly. Focusing the bar first can restore Open
        // just as leaving a text field is re-enabling it.
        navBar.focusCurrent()
    }

    // Up past navigation or Down past the last row on a TV.
    function focusMiniPlayer(repeat = false) {
        if (repeat || !Platform.isTV || !miniPlayer.visible)
            return false
        miniPlayer.focusTitle()
        return true
    }

    // Down from the end of Home: the way back to a prompt left with Up.
    function focusUpdatePrompt() {
        if (!updatePrompt.visibleNow)
            return focusMiniPlayer()
        navigationTarget = updatePrompt
        InputKeys.focus(updatePrompt)
        return true
    }

    function focusContent() {
        if (root.playerExpanded)
            return
        navigationTarget = routeStack
        InputKeys.focus(routeStack)
    }

    function setUiScale(percent) {
        Settings.setUiScalePercent(Math.max(50, Math.min(180, Math.round(Number(percent || 100) / 5) * 5)))
    }

    property int lastVerticalKey: 0
    property double lastVerticalAt: 0

    function globalShortcut(key, phase, repeat, modifiers) {
        // webOS can send a held direction as separate clicks across a focus change.
        if (phase === "press" && (key === Qt.Key_Up || key === Qt.Key_Down)) {
            const now = Date.now()
            const held = key === lastVerticalKey && now - lastVerticalAt <= releaseGrace
            lastVerticalKey = key
            lastVerticalAt = now
            if (held && inputTarget === miniPlayer)
                return true
            repeat = repeat || held && key === Qt.Key_Up && inputTarget === navBar
        }
        if (pressedShortcutKeys[key]) {
            if (phase === "release" && !repeat)
                delete pressedShortcutKeys[key]
            return true
        }
        if (repeat || consentDialog || shortcutsHelpOpen || conflictPrompt.active || playProblemPending
                || busyOverlayLoader.item?.cancellable)
            return false
        const action = Shortcuts.action(Shortcuts.Shell, key, modifiers)
        if (phase === "press") {
            // A page may use these for navigation. Give it the press before
            // a seekable mini-player claims it and the matching release.
            if ((key === Qt.Key_AudioRewind || key === Qt.Key_AudioForward) && miniPlayer.localMinimized
                    && miniPlayer.canSeek && deliver(inputTarget, key, phase, repeat, modifiers))
                return true
            const handled = pressGlobalShortcut(action, key, modifiers)
            // What the key opened may have the keyboard now, and its release.
            if (handled && action !== Shortcuts.ContextMenu && activeFocus)
                pressedShortcutKeys[key] = true
            return handled
        }
        if (textInputActive)
            return false
        switch (action) {
        case Shortcuts.Diagnostics:
            Settings.setValue("shell/diagnostics", !diagnosticsVisible)
            return true
        case Shortcuts.OpenSearch:
            pushRoute("search")
            return true
        case Shortcuts.MediaInfo:
            if (!mediaInfoVisible)
                return openMediaInfo(currentMediaItem())
            closeMediaInfo()
            return true
        case Shortcuts.ContextMenu:
            openContextMenu()
            return true
        case Shortcuts.MoveLeft:
            return deliver(activeTarget, Qt.Key_Left, "press", false)
        case Shortcuts.MoveRight:
            return deliver(activeTarget, Qt.Key_Right, "press", false)
        default:
            if ((playerSessionActive || miniPlayer.localMinimized) && Shortcuts.action(Shortcuts.Playback, key)
                    === Shortcuts.Stop) {
                player.stopWithReason("shortcut-q", true)
                return true
            }
            return false
        }
    }

    function pressGlobalShortcut(action, key, modifiers) {
        if (miniPlayer.mediaKey(key))
            return true
        if (key === Qt.Key_Up && activeTarget === navBar && !navBar.menuOpen && focusMiniPlayer())
            return true
        switch (action) {
        case Shortcuts.Search:
            if (chromeRoute === "settings" && activePage && activePage.visible && Shortcuts.action(Shortcuts.InSettings,
                                                                                                   key, modifiers)
                    === Shortcuts.SearchSettings) {
                if (activeTarget !== navigationTarget || textInputActive || pageInputOwned || playerHoldsScreen)
                    return false
                return Boolean(activePage.unhandledKey && activePage.unhandledKey(key, "press", false, modifiers))
            }
            // Fall through to the common route shortcut.
        case Shortcuts.OpenSettings:
            if (playerHoldsScreen)
                return true
            const shortcutRoute = action === Shortcuts.Search ? "search" : "settings"
            if (route === shortcutRoute) {
                navigationTarget = routeStack
                InputKeys.focus(routeStack)
            } else {
                pushRoute(shortcutRoute)
            }
            return true
        case Shortcuts.OpenFiles:
            return root.openFiles()
        case Shortcuts.ZoomIn:
        case Shortcuts.ZoomOut:
        case Shortcuts.ResetZoom:
            setUiScale(action === Shortcuts.ResetZoom ? 100 : Settings.uiScalePercent + (action === Shortcuts.ZoomIn
                                                                                         ? 5 : -5))
            return true
        case Shortcuts.ContextMenu:
            // Keep focus stable until the physical Menu key is released.
            return !textInputActive
        default:
            return false
        }
    }

    Item {
        anchors.fill: parent
        z: 1000

        PointHandler {
            // The bar shields the page from a finger while a menu is open.
            enabled: !Metrics.coarsePointer
            acceptedButtons: Qt.LeftButton
            onActiveChanged: if (active) {
                                 if (navBar.moreMenuOpen && !navBar.containsMorePoint(root, point.position.x,
                                                                                      point.position.y))
                                     navBar.closeMoreMenu(false)
                                 if (navBar.remoteMenuOpen && !navBar.containsRemotePoint(root, point.position.x,
                                                                                          point.position.y))
                                     navBar.closeRemoteMenu(false)
                                 if (navBar.groupMenuOpen && !navBar.containsGroupPoint(root, point.position.x,
                                                                                        point.position.y))
                                     navBar.closeGroupMenu(false)
                             }
        }
    }

    // Browsing stays below the z=19 video surface. Capturing the entire shell
    // would also capture (and convert a second time) mpv's linear HDR output.
    HdrUiLayer {
        anchors.fill: parent
        hdrOutput: NativeWindow.hdrOutput
        hdrSdrWhiteNits: NativeWindow.hdrSdrWhiteNits

        Rectangle {
            anchors.fill: parent
            color: Theme.bg
            visible: !root.playerHoldsScreen
        }

        Item {
            id: contentLayer
            objectName: "shellContentLayer"
            anchors.fill: parent
            anchors.topMargin: -root.keyboardAvoidance + root.safeTopPx
            anchors.bottomMargin: root.keyboardAvoidance + root.safeBottomPx
            anchors.leftMargin: root.safeLeftPx
            anchors.rightMargin: root.safeRightPx
            visible: App.initialized && !root.playerHoldsScreen
            enabled: visible

            TopBar {
                id: navBar
                openFilesAvailable: openMenu.available && !root.playerHoldsScreen
                downloadsAvailable: !Downloads.empty
                onDownloadsRequested: root.openDownloads("", navBar)
                openFilesEnabled: !root.openEntryBlocked && !(root.fileDropDialog && root.fileDropDialog.opened)
                objectName: "shellNavigationBar"
                anchors.left: parent.left
                width: !root.navBarAtSide ? parent.width : root.setupRoute || root.choosingViewer ? 0 : Math.max(
                                                                                                        Metrics.topBarHeightPx,
                                                                                                        Metrics.touchTargetPx
                                                                                                        + Metrics.scaled(
                                                                                                            10))
                // Keep this as ordinary geometry. Conditional anchor bindings are
                // not ordered when the initial compact lane settles to the real
                // window lane; top and bottom can briefly coexist and leave the
                // bar stretched across the viewport.
                y: root.navBarAtBottom ? Math.max(0, parent.height - height) : 0
                height: root.setupRoute || root.choosingViewer ? 0 : root.navBarAtSide ? parent.height :
                                                                                         Metrics.topBarHeightPx
                edge: root.navBarAtSide ? "left" : root.navBarAtBottom ? "bottom" : "top"
                visible: !root.setupRoute && !root.choosingViewer
                z: 1
                // Same reason as the height above: the rail marks where you are,
                // not where you are going, so it does not blink its selection off
                // for the frames a page takes to arrive.
                shell: root
                currentRoute: root.chromeRoute
                onActiveFocusChanged: if (activeFocus)
                                          root.navigationTarget = navBar
                onNavigate: r => {
                    if (r === "home")
                        root.goHome()
                    else if (r === "settings")
                        root.pushRoute("settings")
                    else
                        root.pushRoute(r)
                }
                onOpenFilesRequested: if (navBar.openFilesEnabled) {
                                          // A search field would hold back what is picked.
                                          navBar.forceActiveFocus()
                                          openMenu.open()
                                      }
                onContentRequested: root.focusContent()
            }

            RouteStack {
                id: routeStack
                objectName: "shellRouteStack"
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.leftMargin: root.navBarAtSide ? navBar.width : 0
                y: root.navBarAtBottom || root.navBarAtSide ? 0 : navBar.height
                height: Math.max(0, parent.height - (root.navBarAtSide ? 0 : navBar.height) - miniPlayer.height)
                route: root.route
                shell: root
                startupReady: App.initialized && !Router.recoveryPending
                focus: !root.playerHoldsScreen
                onActiveFocusChanged: if (activeFocus)
                                          root.navigationTarget = routeStack
            }

            MiniPlayerBar {
                id: miniPlayer
                objectName: "shellMiniPlayer"
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.leftMargin: root.navBarAtSide ? navBar.width : 0
                bottomInset: root.navBarAtBottom ? navBar.height : 0
                player: root.player
                remote: RemoteTargets
                queue: PlayQueue
                group: ProviderCapabilities.groupPlayback && Group.enabled ? Group : null
                localItem: PlayQueue.currentEntry
                isTV: Platform.isTV
                browsing: !root.setupRoute && !root.choosingViewer
                keyboardVisible: Qt.inputMethod.visible
                playbackTransition: App.playbackTransition
                remoteControlsOpen: root.chromeRoute === "remoteControl" || navBar.remoteMenuOpen
                onExpandRemoteRequested: root.pushRoute("remoteControl")
                onToggleLocalRequested: videoSurface.togglePlayback()
                onStepLocalRequested: direction => App.stepLocalPlaybackQueue(direction)
                onSkipLocalRequested: seconds => {
                    if (group)
                        group.requestRelativeSeek(seconds)
                    else if (seconds < 0)
                        root.player.seekBack()
                    else
                        root.player.seekForward()
                }
                onStopLocalRequested: root.player.stopWithReason("mini-player-stop", true)
                onMoveFocusRequested: key => {
                    if (key === Qt.Key_Down && root.navBarAtBottom)
                        root.focusNavBar()
                    else
                        root.focusContent()
                }
                onContentRequested: root.focusContent()
                onActiveFocusChanged: if (activeFocus)
                                          root.navigationTarget = miniPlayer
                onVisibleChanged: {
                    if (!visible && root.navigationTarget === miniPlayer) {
                        root.navigationTarget = routeStack
                        if (!root.textInputActive)
                            root.focusContent()
                    }
                }
            }
        }
    }

    // The player is not part of the first screen, so it is built behind it.
    Timer {
        interval: 1000
        running: routeStack.startupSettled
        onTriggered: videoSurface.preload()
    }

    VideoSurface {
        id: videoSurface
        anchors.fill: parent
        active: root.playerExpanded
        miniPicture: miniPlayer.showVideo ? Qt.rect(contentLayer.x + miniPlayer.x + Metrics.scaled(16), contentLayer.y
                                                    + miniPlayer.y + Metrics.scaled(8), miniPlayer.pictureWidth,
                                                    miniPlayer.pictureHeight) : Qt.rect(0, 0, 0, 0)
        notice: toast.playerNotice
        canMinimize: miniPlayer.canMinimize
        shellFocused: root.activeFocus
        dialogOpen: root.overlayInputOwned || root.shortcutsHelpOpen || providerInstallDialog.visible || Boolean(
                        root.fileDropDialog && root.fileDropDialog.visible)
        mediaInfoVisible: root.mediaInfoVisible
        diagnosticsVisible: root.diagnosticsVisible
        onPlaybackBackRequested: item => root.preparePlaybackBackNavigation(item)
        onMinimizeRequested: root.minimizePlayback()
        onGuideRequested: root.handleRemoteUiAction("guide")
        z: 19
    }

    DropArea {
        id: desktopDropArea
        objectName: "shellDesktopDropArea"
        property var enteredUrls: []
        function copyUrls(urls) {
            return Array.from(urls, url => String(url))
        }
        onEntered: drag => {
            // Native MIME data can expire before drop. Own values, never the event wrapper.
            const urls = copyUrls(drag.urls)
            enteredUrls = drag.hasUrls ? urls : []
        }
        onExited: enteredUrls = []
        anchors.fill: parent
        enabled: root.desktopFilesAvailable
        onDropped: drop => {
            // Read the native getter once while this event is alive; do no work until drop.
            const freshUrls = copyUrls(drop.urls)
            const urls = drop.hasUrls ? (freshUrls.length > 0 ? freshUrls : enteredUrls.slice()) : []
            enteredUrls = []
            if (urls.length > 0 && root.fileDropDialog) {
                root.fileDropDialog.submitUrls(urls)
                drop.acceptProposedAction()
            }
        }
    }

    // All of these surfaces already lived above video. Keep their individual
    // z values and declaration order, including splash/toast's shared z=70.
    HdrUiLayer {
        anchors.fill: parent
        hdrOutput: NativeWindow.hdrOutput
        hdrSdrWhiteNits: NativeWindow.hdrSdrWhiteNits
        z: 20

        // The launch screen, held until the first page has something to show.
        //
        // The bar is the page being settled, not merely created: startup should be
        // the system's launch frame, then this same picture, then a home screen
        // that has already been painted. It is deliberately not artwork -- the
        // first row's delegates existing is enough, and waiting for every visible
        // poster would hold a black screen over a usable page.
        Item {
            id: startupSplash

            readonly property bool contentSettled: routeStack.startupSettled
            property bool dismissed: false
            // A start that is taking this long is a server that is not answering,
            // not a slow machine, so say so and offer the way out rather than
            // leaving a still picture up.
            readonly property bool slow: slowStart.triggered && !dismissed

            anchors.fill: parent
            visible: !dismissed
            enabled: visible
            z: 70

            onContentSettledChanged: if (contentSettled)
                                         dismissed = true

            Timer {
                id: slowStart
                property bool triggered: false
                interval: 1000
                running: !startupSplash.dismissed && !root.startupFailurePending
                onTriggered: triggered = true
            }

            // The overlay covers the shell, so while it is asking a question the
            // one control on it is where a remote has to land.
            onSlowChanged: if (slow)
                               InputKeys.focus(switchServerButton)
            onDismissedChanged: if (dismissed)
                                    InputKeys.focus(routeStack)

            Loader {
                id: splashContent
                anchors.fill: parent
                // The same file the pre-shell frame draws, drawn the same way, so
                // replacing that frame with this one changes nothing on screen.
                // setSource with initial properties, not source + assignment:
                // the values are in place before the component completes, and
                // they come from the singleton rather than the view context,
                // which is what resolves from a component the shell loads.
                Component.onCompleted: setSource("qrc:/startup/SplashContent.qml", {
                                                     "pixelsPerDp": Platform.splashPixelsPerDp,
                                                     "coreWidthDp": Platform.splashCoreWidthDp,
                                                     "coreWidthFraction": Platform.splashCoreWidthFraction,
                                                     "coreAspect": Platform.splashCoreAspect,
                                                     "coreSource": Platform.splashImageUrl
                                                 })
            }

            // Grows out of the launch screen rather than replacing it: the mark
            // stays exactly where it was and the waiting appears underneath.
            ColumnLayout {
                anchors.horizontalCenter: parent.horizontalCenter
                y: (splashContent.item ? splashContent.item.markBottomY : parent.height / 2) + Metrics.scaled(36)
                spacing: Metrics.scaled(22)
                opacity: startupSplash.slow ? 1 : 0
                visible: opacity > 0

                Behavior on opacity {
                    NumberAnimation {
                        duration: Theme.reducedMotion ? 0 : 180
                    }
                }

                BusySpinner {
                    Layout.alignment: Qt.AlignHCenter
                    Layout.preferredWidth: Metrics.scaled(34)
                    Layout.preferredHeight: Metrics.scaled(34)
                    running: startupSplash.slow
                    color: Theme.textMuted
                }

                ActionButton {
                    id: switchServerButton
                    Layout.alignment: Qt.AlignHCenter
                    text: qsTr("Accounts")
                    kind: "secondary"
                    onClicked: {
                        startupSplash.dismissed = true
                        Router.reset("accounts")
                    }
                }
            }
        }

        Loader {
            id: busyOverlayLoader
            objectName: "shellBusyOverlay"
            anchors.fill: parent
            z: 40
            // Stepping to the next item is the one case where the busy state should
            // show over the player: the surface is being held deliberately and
            // would otherwise be a frozen last frame with no sign of progress.
            // The mini player has its own word for it and leaves the page alone.
            active: !startGrace.running && (App.playbackTransition ? root.playerHoldsScreen : root.busyValue &&
                                                                     !root.playerHoldsScreen)

            asynchronous: true
            sourceComponent: BusyOverlay {
                text: App.changingChannel ? root.channelStepText() : App.playbackTransition && !App.reconnectingLive
                                            ? qsTr("Loading next item…") : root.busyTextValue
                // Between songs Back minimizes playback, leaving the queue running.
                cancellable: (App.playbackStarting || App.changingChannel) && !(App.playbackTransition
                                                                                && miniPlayer.canMinimize)
                onCancelled: {
                    if (!root.callOffNextItem())
                        App.cancelPendingPlayback()
                    InputKeys.focus(root.activeTarget)
                }
            }
        }

        // A provider's own screen over whatever is showing, such as the release
        // picker a provider raises while resolving playback.
        Loader {
            id: providerOverlayLoader
            anchors.fill: parent
            z: 59
            active: root.providerOverlay !== null
            sourceComponent: ProviderSurface {
                context: root.providerOverlay
                overlay: true
                onFinished: {
                    root.providerOverlay = null
                    InputKeys.focus(root.activeTarget)
                }
            }
        }

        Loader {
            id: playProblemLoader
            anchors.fill: parent
            z: 61
            active: root.playProblemPending
            sourceComponent: PlayProblemDialog {
                problem: App.playProblem
                onIssueAction: (action, accountId) => {
                    if (action === "signIn")
                        App.keepPlayForSignIn()
                    root.runPlayIssue(action, accountId)
                }
            }
            onActiveChanged: if (!active && !root.overlayInputOwned)
                                 Qt.callLater(root.focusContent)
        }

        Loader {
            id: remoteGroupConfirmationLoader
            anchors.fill: parent
            z: 60
            active: root.remoteGroupConfirmationPending
            sourceComponent: ConfirmationDialog {
                title: qsTr("Leave Watch together?")
                message: qsTr(
                             "Controlling another device takes you out of your group. Selecting the device does not transfer or start playback.")
                confirmText: qsTr("Leave and select device")
                onAccepted: {
                    RemoteTargets.confirmLeaveGroup(true)
                    root.focusContent()
                }
                onDismissed: {
                    RemoteTargets.confirmLeaveGroup(false)
                    root.focusContent()
                }
            }
        }

        readonly property real bottomChromeInset: root.playerHoldsScreen ? 0 : Math.max(0, contentLayer.height
                                                                                        - routeStack.y
                                                                                        - routeStack.height)

        ProviderUpdatePrompt {
            id: updatePrompt
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            // Above whatever bars share the bottom edge with the page.
            anchors.bottomMargin: root.safeBottomPx + parent.bottomChromeInset + Metrics.scaled(24)
            // Out of the way while its own question is asked in full.
            shown: root.chromeRoute === "home" && !root.playerHoldsScreen && App.initialized
                   && root.providerReviewId.length === 0
            z: 65
            // A remote can only answer what has focus. Touch leaves it alone.
            onFocusRequested: {
                if (!visibleNow || !Metrics.keyboardFocusActive || root.textInputActive || root.activeTarget
                        !== root.navigationTarget || root.navigationTarget !== routeStack)
                    return
                root.navigationTarget = updatePrompt
                InputKeys.focus(updatePrompt)
            }
            onLeaveRequested: if (root.navigationTarget === updatePrompt)
                                  root.focusContent()
            onVisibleNowChanged: if (!visibleNow && root.navigationTarget === updatePrompt)
                                     root.focusContent()
        }

        Loader {
            id: providerReviewLoader
            anchors.fill: parent
            z: 60
            active: root.providerReviewId.length > 0
            sourceComponent: ProviderReviewDialog {
                readonly property var entry: Store.updateInfo[root.providerReviewId] || ({})
                readonly property var module: Providers.modules.find(candidate => candidate.id
                                                                                  === root.providerReviewId) || null
                providerName: module ? module.name : root.providerReviewId
                version: String(entry.version || "")
                changes: entry.changes || []
                notes: String(entry.notes || "")
                // The offer can be withdrawn while the question is open.
                onVersionChanged: if (version.length === 0)
                                      Qt.callLater(root.closeProviderReview)
                onAccepted: {
                    Store.approveUpdate(root.providerReviewId)
                    root.closeProviderReview()
                }
                onDismissed: root.closeProviderReview()
            }
        }

        Loader {
            id: itemContextMenuLoader
            anchors.fill: parent
            z: 58
            active: root.itemMenuLoaded
            sourceComponent: ItemContextMenu {
                shell: root
                onClosed: Qt.callLater(root.restoreFocusAfterItemMenu)
            }
        }

        Loader {
            id: downloadsDialogLoader
            anchors.fill: parent
            z: 58.5
            active: Downloads.opened
            sourceComponent: DownloadsDialog {
                onSignIn: accountId => {
                    const context = root.reconnectAccount(accountId)
                    if (context) {
                        Downloads.close()
                        root.openProviderScreen(context)
                    }
                }
                destinationExpanded: root.downloadsDestinationRequested
                inputActive: root.activeTarget === downloadsDialogLoader.item
            }
        }

        Loader {
            id: mediaInfoOverlayLoader
            anchors.fill: parent
            z: 59
            active: root.mediaInfoVisible
            sourceComponent: MediaInfoOverlay {
                visible: root.mediaInfoVisible
                item: visible ? (root.mediaInfoItem && Object.keys(root.mediaInfoItem).length > 0 ? root.mediaInfoItem :
                                                                                                    root.currentMediaItem(
                                                                                                        )) : ({})
                shell: root
                onClosed: root.closeMediaInfo()
            }
        }

        ShortcutsHelpDialog {
            id: shortcutsHelpDialog
            focusFallback: root.activeTarget
            z: 85
        }

        Loader {
            anchors.fill: parent
            z: 61
            active: root.diagnosticsVisible && !root.playerHoldsScreen
            sourceComponent: DiagnosticsOverlay {
                route: root.route
                focusedItemId: RoutePolicy.itemIdFor(root.currentMediaItem())
                topInset: !root.navBarAtBottom && !root.navBarAtSide && navBar.visible ? navBar.height + root.safeTopPx :
                                                                                         root.safeTopPx
            }
        }
        Rectangle {
            id: remoteMessage
            anchors.horizontalCenter: parent.horizontalCenter
            y: Math.round(parent.height * 0.75 - height / 2)
            width: Math.min(parent.width * 0.72, Metrics.scaled(960))
            height: remoteMessageText.implicitHeight + Metrics.scaled(30)
            visible: false
            radius: Theme.radiusMedium
            color: Theme.bgRaised
            z: 69

            AppText {
                id: remoteMessageText
                anchors.centerIn: parent
                width: Math.max(0, parent.width - Metrics.scaled(32))
                color: Theme.textPrimary
                font.pixelSize: Metrics.bodySizePx + Metrics.scaled(1)
                font.weight: Font.Normal
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }

            Timer {
                id: remoteMessageTimer
                interval: 10000
                onTriggered: remoteMessage.visible = false
            }
        }

        ToastLayer {
            id: toast
            app: App
            retryInPlayer: root.playerExpanded && root.player.errorText.length > 0
            page: root.activePage
            pageCovered: root.playerExpanded
            atTop: pageCovered && !videoSurface.modalInputActive
            anchors.topMargin: atTop && videoSurface.overlay ? videoSurface.overlay.noticeTop : 0
            anchors.leftMargin: atTop && videoSurface.overlay ? videoSurface.overlay.noticeLeft : 0
            anchors.rightMargin: atTop && videoSurface.overlay ? videoSurface.overlay.noticeRight : 0
            fallbackTarget: root.playerExpanded ? videoSurface : root.navigationTarget
            actionFocused: root.inputTarget === toast
            anchors.fill: parent
            // Toasts sit above the gesture bar, bottom navigation bar / mini
            // player, and Home's update prompt so they never overlap them.
            anchors.bottomMargin: root.safeBottomPx
            chromeInset: root.playerHoldsScreen ? 0 : parent.bottomChromeInset
            cardTop: !root.playerHoldsScreen && updatePrompt.visible ? parent.bottomChromeInset + Metrics.scaled(24)
                                                                       + updatePrompt.height : 0
            menuTop: !root.playerHoldsScreen && root.navBarAtBottom && navBar.moreMenuOpen ? parent.bottomChromeInset
                                                                                             + navBar.moreMenuHeight : 0
            z: 70
        }

        Surface {
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            anchors.bottomMargin: root.safeBottomPx + (parent.bottomChromeInset > 0 ? parent.bottomChromeInset
                                                                                      + Metrics.scaled(16) :
                                                                                      Metrics.scaled(32))
            width: Math.min(parent.width * 0.72, Metrics.scaled(960))
            height: root.errorTextValue.length > 0 ? errorText.implicitHeight + Metrics.scaled(28) : 0
            visible: root.errorTextValue.length > 0
            baseColor: Theme.errorPanel
            z: 80
            AppText {
                id: errorText
                anchors.centerIn: parent
                width: Math.max(0, parent.width - Metrics.scaled(28))
                text: root.errorTextValue
                color: Theme.errorText
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
            MouseArea {
                anchors.fill: parent
                onClicked: App.clearError()
            }
        }
        Loader {
            id: fileDropDialogLoader
            anchors.fill: parent
            z: 90
            active: root.fileIntakeAvailable
            // Start-up may have been handed something before there was a shell.
            onLoaded: root.takeOpenRequests()
            function loadDialog() {
                if (active && status === Loader.Null)
                    setSource(Qt.resolvedUrl("FileDropDialog.qml"), {
                                  "shell": root,
                                  "blocked": Qt.binding(() => root.fileInputBlocked)
                              })
            }
            onActiveChanged: {
                if (active)
                    loadDialog()
                else
                    source = ""
            }
            Component.onCompleted: loadDialog()
        }
        OpenMenu {
            id: openMenu
            z: 90
            anchorItem: navBar.openFilesAnchor
            onFilesRequested: root.openFiles()
            onLinkRequested: link => root.fileDropDialog.submitUrls([link])
            onClosed: InputKeys.focus(root.navigationTarget)
        }
        ProviderInstallDialog {
            id: providerInstallDialog
            transfers: Store.transfers
            suspendLocalTransfers: root.unrelatedFileInputOwned
            z: 100
        }

        UpdateDialog {
            id: updateDialog
            updater: Platform.updateController
            z: 260
        }
        TlsTrustDialog {
            id: tlsTrustDialog
            visible: root.tlsTrustPending
            trustController: TlsTrust
            inputKeys: InputKeys
            z: 250
        }
        SettingsConflictPrompt {
            id: conflictPrompt
            z: 230
            syncController: SettingsSync
            available: !root.otherOverlayInputOwned && !root.playerHoldsScreen && !root.textInputActive &&
                       !root.setupRoute && !root.shortcutsHelpOpen && !providerInstallDialog.visible &&
                       !providerReviewLoader.item && !(root.fileDropDialog && root.fileDropDialog.visible)
            onFinished: root.focusContent()
        }
        Loader {
            id: browserPrompt
            anchors.fill: parent
            z: 241
            active: false
            function answer(accepted) {
                active = false
                Sources.answerBrowserDownload(accepted)
                root.focusContent()
            }
            sourceComponent: ConfirmationDialog {
                title: qsTr("Download in browser")
                message: qsTr("Your browser history may keep a link that signs you in.")
                confirmText: qsTr("Open")
                cancelText: qsTr("Cancel")
                focusConfirm: false
                onAccepted: browserPrompt.answer(true)
                onDismissed: browserPrompt.answer(false)
            }
        }
        Loader {
            id: networkConsentLoader
            anchors.fill: parent
            z: 240
            active: root.networkConsentPending
            sourceComponent: ConfirmationDialog {
                title: {
                    const kind = root.networkConsent.kind
                    if (kind === "lan")
                        return qsTr("Search local network?")
                    if (kind === "domain")
                        return qsTr("Allow %1 and its servers?").arg(String(root.networkConsent.domain || ""))
                    return qsTr("Allow provider connection?")
                }
                message: {
                    const consent = root.networkConsent
                    const owner = String(consent.provider || "") + (consent.account ? " — " + consent.account : "")
                    if (consent.kind === "lan")
                        return qsTr(
                                    "%1 wants to search nearby private networks for servers.\n\nThis sends bounded, unauthenticated HTTP requests. It does not sign in or allow authenticated connections to discovered servers.").arg(
                                    owner)
                    if (consent.kind === "domain")
                        return qsTr(
                                    "%1 wants permission to connect to %2 and every server under it, over HTTPS, for this account.\n\nAllow only if you trust this destination.").arg(
                                    owner).arg(String(consent.domain || ""))
                    const request = qsTr("%1 wants permission to connect to this address:\n\n%2").arg(owner).arg(String(
                                                                                                                     consent.origin
                                                                                                                     || ""))
                    const warning = consent.unencrypted ? "\n\n" + qsTr(
                                                              "This connection is unencrypted. Other people on the network may be able to read or change its traffic.") :
                                                          ""
                    const home = consent.leadsHome ? "\n\n" + qsTr(
                                                         "This address points to a device on the same network as you.") :
                                                     ""
                    return request + warning + home + "\n\n" + qsTr("Allow only if you trust this destination.")
                }
                confirmText: root.networkConsent.kind === "lan" ? qsTr("Search") : qsTr("Allow")
                onAccepted: root.resolveNetworkConsent(true)
                onDismissed: root.resolveNetworkConsent(false)
            }
        }
        Loader {
            id: startupFailureLoader
            anchors.fill: parent
            z: 300
            active: root.startupFailurePending
            sourceComponent: ConfirmationDialog {
                title: qsTr("Unable to start Spool")
                message: App.startupError
                confirmText: qsTr("Quit")
                cancelText: ""
                focusConfirm: true
                onAccepted: App.quitWithFailure()
                onDismissed: App.quitWithFailure()
            }
        }
        InputLatencyWarning {
            anchors.fill: parent
            z: 90
            monitor: InputLatency
        }
    }
}
