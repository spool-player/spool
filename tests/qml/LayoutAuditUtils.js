.pragma library

// Shared viewport x UI scale matrix and geometry checks for narrow-layout tests.
const MATRIX = [
    { w: 320, h: 700, s: 100 },
    { w: 320, h: 700, s: 125 },
    { w: 320, h: 700, s: 150 },
    { w: 360, h: 780, s: 100 },
    { w: 360, h: 780, s: 125 },
    { w: 360, h: 780, s: 150 },
    { w: 412, h: 915, s: 100 },
    { w: 412, h: 915, s: 125 },
    { w: 412, h: 915, s: 150 },
    { w: 600, h: 900, s: 100 },
    { w: 600, h: 900, s: 125 },
    { w: 600, h: 900, s: 150 },
    { w: 915, h: 412, s: 100 },
    { w: 915, h: 412, s: 150 },
    { w: 1440, h: 900, s: 100 },
    { w: 1920, h: 1080, s: 100 },
    { w: 540, h: 900, s: 100 },
    { w: 768, h: 1024, s: 150 },
    { w: 1440, h: 900, s: 100 },
    { w: 1280, h: 720, s: 150 },
    { w: 320, h: 700, s: 150 }
]

function applyViewport(metrics, w, h, scalePercent, coarsePointer) {
    metrics.viewportWidth = w
    metrics.viewportHeight = h
    metrics.zoomPercent = scalePercent
    metrics.coarsePointer = Boolean(coarsePointer)
    metrics.mobileLayout = false
    metrics.baselinePx = 1440
    metrics.pixelsPerMm = 3.8
}

function itemRect(item, relativeTo) {
    const tl = item.mapToItem(relativeTo, 0, 0)
    return {
        x: tl.x,
        y: tl.y,
        right: tl.x + item.width,
        bottom: tl.y + item.height,
        width: item.width,
        height: item.height
    }
}

function rectsIntersect(a, b, tolerance) {
    const eps = tolerance === undefined ? 1.0 : tolerance
    return a.x < b.right - eps && a.right > b.x + eps && a.y < b.bottom - eps && a.bottom > b.y + eps
}

function isInteractive(item) {
    if (!item || !item.visible || !item.enabled)
        return false
    if (item.width <= 0 || item.height <= 0)
        return false
    if (item.Accessible && item.Accessible.role !== 0) {
        // Accessible.Button = 43, CheckBox = 44, MenuItem = 12, Slider = 51, EditableText = 42
        const role = item.Accessible.role
        if (role === 43 || role === 44 || role === 12 || role === 51 || role === 42)
            return true
    }
    if (item.objectName && (item.objectName.indexOf("Button") >= 0 || item.objectName.indexOf("Tab") >= 0))
        return true
    return false
}

function describeItem(item) {
    const name = item.objectName || (item.Accessible && item.Accessible.name) || item.text || ""
    const parentName = item.parent ? (item.parent.objectName || String(item.parent)) : ""
    return String(item) + (name ? " (" + name + ")" : "") + (parentName ? " in " + parentName : "")
}

// Walks every visible descendant of `root` and verifies:
// 1. None lies outside `boundsItem` (unless clipped inside a clipping ancestor
//    that itself lies inside `boundsItem`).
// 2. No two visible interactive siblings (under the same layout/parent, or in
//    `options.interactiveItems`) intersect.
function auditTree(root, boundsItem, options) {
    const opts = options || ({})
    const eps = opts.tolerance === undefined ? 1.5 : opts.tolerance
    const ignoreNames = opts.ignoreObjectNames || []
    const checkVertical = opts.checkVertical !== false
    const boundsW = boundsItem.width
    const boundsH = boundsItem.height

    function ignored(item) {
        if (!item)
            return true
        if (item.objectName && ignoreNames.indexOf(item.objectName) >= 0)
            return true
        if (opts.ignorePredicate && opts.ignorePredicate(item))
            return true
        return false
    }

    function walk(node, insideClip) {
        if (!node || !node.visible || node.opacity <= 0 || ignored(node))
            return null

        const hasSize = node.width > 0 && node.height > 0
        if (hasSize && !insideClip) {
            const r = itemRect(node, boundsItem)
            if (r.x < -eps || r.right > boundsW + eps) {
                return "Horizontal overflow on " + describeItem(node)
                        + ": [" + r.x.toFixed(1) + ", " + r.right.toFixed(1)
                        + "] outside [0, " + boundsW.toFixed(1) + "]"
            }
            if (checkVertical && (r.y < -eps || r.bottom > boundsH + eps)) {
                return "Vertical overflow on " + describeItem(node)
                        + ": [" + r.y.toFixed(1) + ", " + r.bottom.toFixed(1)
                        + "] outside [0, " + boundsH.toFixed(1) + "]"
            }
        }

        const children = node.children || []
        const interactiveKids = []
        const nextClip = insideClip || (Boolean(node.clip) && typeof node.contentX === "number")
        for (let i = 0; i < children.length; ++i) {
            const child = children[i]
            if (!child || !child.visible || child.opacity <= 0 || ignored(child))
                continue
            if (isInteractive(child))
                interactiveKids.push(child)
            const err = walk(child, nextClip)
            if (err)
                return err
        }

        for (let i = 0; i < interactiveKids.length; ++i) {
            const a = itemRect(interactiveKids[i], boundsItem)
            for (let j = i + 1; j < interactiveKids.length; ++j) {
                const b = itemRect(interactiveKids[j], boundsItem)
                if (rectsIntersect(a, b, eps)) {
                    return "Interactive siblings overlap: "
                            + describeItem(interactiveKids[i]) + " [" + a.x.toFixed(1) + "," + a.y.toFixed(1) + ","
                            + a.right.toFixed(1) + "," + a.bottom.toFixed(1) + "] and "
                            + describeItem(interactiveKids[j]) + " [" + b.x.toFixed(1) + "," + b.y.toFixed(1) + ","
                            + b.right.toFixed(1) + "," + b.bottom.toFixed(1) + "]"
                }
            }
        }
        return null
    }

    const err = walk(root, false)
    if (err)
        return err

    if (opts.interactiveItems) {
        const items = opts.interactiveItems.filter(it => it && it.visible && it.opacity > 0 && it.width > 0 && it.height > 0)
        for (let i = 0; i < items.length; ++i) {
            const a = itemRect(items[i], boundsItem)
            for (let j = i + 1; j < items.length; ++j) {
                const b = itemRect(items[j], boundsItem)
                if (rectsIntersect(a, b, eps)) {
                    return "Interactive items overlap: "
                            + describeItem(items[i]) + " and " + describeItem(items[j])
                }
            }
        }
    }
    return ""
}
