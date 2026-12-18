import QtQuick
import Spool

// Saves an item as $SPOOL_TEST_SCREENSHOT_DIR/<name>.png for review, and does
// nothing when the variable is unset, so CI runs are unaffected.
QtObject {
    function save(testCase, item, name) {
        const directory = TestScreenshots.directory
        if (!directory)
            return
        let saved = null
        item.grabToImage(result => saved = result.saveToFile(directory + "/" + name + ".png"))
        testCase.tryVerify(() => saved !== null, 5000, "screenshot " + name + " was not grabbed")
        testCase.verify(saved, "screenshot " + name + " was not saved")
    }
}
