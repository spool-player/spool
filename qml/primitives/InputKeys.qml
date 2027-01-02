pragma Singleton

import QtQuick
import "../theme"

QtObject {
    readonly property real focusRecoveryVisibleThreshold: 0.7
    // Whether OK or a direction is down. The key router says so.
    property bool keyHeld: false
    // Read on press and again on completion. A model can replace a row in
    // place, without changing the delegate, its index, or the model count.
    function actionKey(item, action, allowed = true, scope = "") {
        return JSON.stringify([scope, item?.movieId || item?.itemId || item?.libraryId || item?.id || item?.name || "",
                               item?.playlistItemId || item?.entryId || "", action, allowed])
    }

    function keyFor(control) {
        if (typeof control.activationKey === "function")
            return control.activationKey()
        if (control.focusKey !== undefined)
            return actionKey(null, control.focusKey, control.enabled)
        return control.activationKey
    }

    // A page may forward OK to a row or a panel several levels below it.
    // Ask the focused control first, without binding every delegate to its model.
    function focusedControl(target) {
        const page = target.activationTarget || target
        for (let item = page.activeFocus ? page.Window.activeFocusItem : null; item && item !== page; item
                                                                                                      = item.parent) {
            if (item.activationKey !== undefined || item.focusKey !== undefined)
                return item
        }
        return page
    }

    function focus(item) {
        if (item && (Metrics.keyboardFocusActive || isTextInputItem(item)))
            item.forceActiveFocus()
    }

    // A focused parent may itself forward OK to this form.
    function focusedChild(root) {
        const item = root.Window.activeFocusItem
        for (let ancestor = item ? item.parent : null; ancestor; ancestor = ancestor.parent) {
            if (ancestor === root)
                return item
        }
        return null
    }

    function positionChild(view, item) {
        if (!view || !item)
            return
        Qt.callLater(function () {
            if (!view || !item || !view.contentItem)
                return
            const top = item.mapToItem(view.contentItem, 0, 0).y
            const bottom = top + item.height
            const maxY = Math.max(0, view.contentHeight - view.height)
            const margin = Math.min(Metrics.scaled(24), view.height * 0.1)
            if (top < view.contentY + margin)
                view.contentY = Math.max(0, top - margin)
            else if (bottom > view.contentY + view.height - margin)
                view.contentY = Math.min(maxY, bottom - view.height + margin)
        })
    }

    // At high zoom a card may exceed the outer viewport even when it fits
    // its own list. Measure against the part that could fit on screen.
    function visibleAreaLimit(rect, viewport, clipItem) {
        // A shelf header can take part of the outer viewport as well.
        const height = rect.height > clipItem.height ? Math.min(clipItem.height, viewport.y + viewport.height)
                                                       - Math.max(0, viewport.y) : Math.min(rect.height,
                                                                                            viewport.height)
        return Math.max(1, Math.min(rect.width, viewport.width, clipItem.width) * height)
    }

    function topLeftVisibleCandidate(view, clipItem) {
        if (!view || !clipItem || !Number.isFinite(Number(view.count)) || view.count <= 0)
            return null
        const clipBounds = {
            "left": 0,
            "top": 0,
            "right": Number(clipItem.width),
            "bottom": Number(clipItem.height)
        }
        const viewport = view.mapToItem(clipItem, 0, 0, view.width, view.height)
        const viewportLeft = Math.max(clipBounds.left, viewport.x)
        const viewportTop = Math.max(clipBounds.top, viewport.y)
        const viewportRight = Math.min(clipBounds.right, viewport.x + viewport.width)
        const viewportBottom = Math.min(clipBounds.bottom, viewport.y + viewport.height)
        if (viewportRight <= viewportLeft || viewportBottom <= viewportTop)
            return null

        let best = null
        for (let index = 0; index < view.count; ++index) {
            const item = view.itemAtIndex(index)
            if (!item)
                continue
            const rect = item.mapToItem(clipItem, 0, 0, item.width, item.height)
            const left = Math.max(viewportLeft, rect.x)
            const top = Math.max(viewportTop, rect.y)
            const right = Math.min(viewportRight, rect.x + rect.width)
            const bottom = Math.min(viewportBottom, rect.y + rect.height)
            if (right <= left || bottom <= top)
                continue
            const itemArea = visibleAreaLimit(rect, viewport, clipItem)
            const visibleFraction = (right - left) * (bottom - top) / itemArea
            const fullyVisible = rect.x >= viewportLeft - 0.5 && rect.y >= viewportTop - 0.5 && rect.x + rect.width
                  <= viewportRight + 0.5 && rect.y + rect.height <= viewportBottom + 0.5
            const candidate = {
                "index": index,
                "top": top,
                "left": left,
                "fullyVisible": fullyVisible,
                "visibleFraction": visibleFraction
            }
            if (!best || earlierVisibleCandidate(candidate, best))
                best = candidate
        }
        return best
    }

    function earlierVisibleCandidate(candidate, current) {
        if (!candidate)
            return false
        if (!current)
            return true
        const candidatePreferred = Boolean(candidate.fullyVisible) || Number(candidate.visibleFraction || 0)
              >= focusRecoveryVisibleThreshold

        const currentPreferred = Boolean(current.fullyVisible) || Number(current.visibleFraction || 0)
              >= focusRecoveryVisibleThreshold

        if (candidatePreferred !== currentPreferred)
            return candidatePreferred
        if (candidate.top !== current.top)
            return candidate.top < current.top
        if (candidate.left !== current.left)
            return candidate.left < current.left
        return candidate.index < current.index
    }

    function focusIndexWithoutScrolling(view, index) {
        if (!view || !Number.isFinite(Number(index)) || index < 0 || index >= view.count)
            return false
        const contentX = Number(view.contentX)
        const contentY = Number(view.contentY)
        view.currentIndex = index
        view.forceActiveFocus()
        if (Number.isFinite(contentX))
            view.contentX = contentX
        if (Number.isFinite(contentY))
            view.contentY = contentY
        return view.currentIndex === index
    }

    function selectionVisiblyUsable(view, clipItem, footer) {
        const selected = footer || view.itemAtIndex(view.currentIndex)
        if (!view.activeFocus || !selected)
            return false
        const rect = selected.mapToItem(clipItem, 0, 0, selected.width, selected.height)
        const viewport = view.mapToItem(clipItem, 0, 0, view.width, view.height)
        const width = Math.max(0, Math.min(rect.x + rect.width, viewport.x + viewport.width, clipItem.width) - Math.max(
                                   rect.x, viewport.x, 0))
        const height = Math.max(0, Math.min(rect.y + rect.height, viewport.y + viewport.height, clipItem.height) - Math.max(
                                    rect.y, viewport.y, 0))
        if (width * height / visibleAreaLimit(rect, viewport, clipItem) >= focusRecoveryVisibleThreshold)
            return true
        // Large zoom can make one control exceed the viewport. Keep the
        // existing preferred partial-candidate fallback usable in that case.
        if ((rect.height > view.height || rect.width > view.width) && width > 0 && height > 0) {
            const candidate = topLeftVisibleCandidate(view, clipItem)
            return Boolean(footer || (candidate && candidate.index === view.currentIndex))
        }
        return false
    }

    function consumeRecoveryGesture(gesture, key, phase, repeat, recovered) {
        if (phase === "release") {
            if (!repeat && gesture.key === key)
                gesture.key = 0
            return true
        }
        if (gesture.key === key)
            return true
        if (!recovered)
            return false
        gesture.key = key
        return true
    }

    function isAccept(key, includeSpace) {
        return key === Qt.Key_Return || key === Qt.Key_Enter || key === Qt.Key_Select || (includeSpace !== false && key
                                                                                          === Qt.Key_Space)
    }

    function isBack(key, includeBackspace, includeBrowserBack) {
        return key === Qt.Key_Back || key === Qt.Key_Escape || (includeBackspace !== false && key === Qt.Key_Backspace)
                || (includeBrowserBack !== false && key === Qt.Key_BrowserBack)
    }

    function hasProperty(item, name) {
        return item && typeof item[name] !== "undefined"
    }

    function isTextInputItem(item) {
        return hasProperty(item, "cursorPosition") && hasProperty(item, "selectedText") && hasProperty(item, "text") && (hasProperty(
                                                                                                                             item, "echoMode")
                                                                                                                         || hasProperty(
                                                                                                                             item, "inputMethodHints")
                                                                                                                         || hasProperty(
                                                                                                                             item, "textFormat"))
    }

    function isDirection(key) {
        return isHorizontal(key) || isVertical(key)
    }

    function isHorizontal(key) {
        return key === Qt.Key_Left || key === Qt.Key_Right
    }

    // A held arrow can reach the last row, but only a new press can leave it.
    function menuIndex(current, next, repeat) {
        return repeat && next < 0 ? current : next
    }

    function isVertical(key) {
        return key === Qt.Key_Up || key === Qt.Key_Down
    }

    function isIgnoredPlayerNoise(event) {
        const scanCode = Number(event.nativeScanCode || 0)
        return event.key === 0 && (scanCode === 1206 || scanCode === 1207)
    }
}
