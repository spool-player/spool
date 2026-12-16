import QtQuick

// Saves a picture of an item to $SPOOL_TEST_SCREENSHOT_DIR/<name>.png for a
// person to look at. Does nothing when the variable is unset, as in CI.
QtObject {
    readonly property string directory: typeof spoolTestScreenshotDir === "string" ? spoolTestScreenshotDir : ""

    function capture(testCase, item, name) {
        if (directory.length === 0)
            return
        let saved = false
        testCase.wait(50)
        item.grabToImage(result => {
            saved = result.saveToFile(directory + "/" + name + ".png")
        })
        testCase.tryVerify(() => saved, 5000, "screenshot " + name + " saved")
    }
}
