// Saves an offscreen picture of an item for review when
// SPOOL_TEST_SCREENSHOT_DIR is set (QmlTestRunner exposes it as
// testScreenshotDirectory); does nothing otherwise, so CI is unaffected.
function save(testCase, item, name) {
    if (typeof testScreenshotDirectory === "undefined" || !testScreenshotDirectory)
        return
    testCase.waitForRendering(item)
    testCase.grabImage(item).save(testScreenshotDirectory + "/" + name + ".png")
}

// The three sizes a changed screen is checked at, with the input each has.
const sizes = [{
        "name": "phone",
        "width": 412,
        "height": 915,
        "touch": true
    }, {
        "name": "fold",
        "width": 768,
        "height": 884,
        "touch": true
    }, {
        "name": "tv",
        "width": 1920,
        "height": 1080,
        "touch": false
    }]

// focusOwner takes focus first: a control cannot lose its keyboard focus
// policy while it holds focus.
function applySize(metrics, size, focusOwner) {
    if (focusOwner)
        focusOwner.forceActiveFocus()
    metrics.viewportWidth = size.width
    metrics.viewportHeight = size.height
    metrics.coarsePointer = size.touch
    // As AppShell sets them for a touchscreen phone or tablet and a TV.
    metrics.mobileLayout = size.touch
    metrics.baselinePx = size.touch ? 720 : 1440
    metrics.keyboardFocusActive = !size.touch
    metrics.pixelsPerMm = size.touch ? 6.3 : 3.8
}

function resetMetrics(metrics, focusOwner) {
    applySize(metrics, sizes[2], focusOwner)
}
