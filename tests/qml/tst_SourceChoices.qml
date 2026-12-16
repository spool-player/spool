import QtQuick
import QtTest
import "../../qml/pages/SourceChoices.js" as SourceChoices

TestCase {
    name: "SourceChoices"

    readonly property var named: [
        {
            "itemId": "a:1",
            "name": "Den"
        },
        {
            "itemId": "b:1",
            "name": "Loft"
        },
        {
            "itemId": "c:1",
            "name": "Add-on"
        }
    ]
    readonly property var ranked: [
        {
            "itemId": "c:1",
            "name": "Add-on",
            "quality": "4K · HDR10",
            "problem": ""
        },
        {
            "itemId": "a:1",
            "name": "Den",
            "quality": "1080p",
            "problem": ""
        },
        {
            "itemId": "b:1",
            "name": "Loft",
            "quality": "",
            "problem": "Offline"
        }
    ]

    function test_highlightStaysOnItsCopyWhenRowsReorder() {
        // The cursor was on Loft when the ranked rows arrived.
        compare(SourceChoices.followHighlight(named, 1, ranked), 2)
        compare(SourceChoices.followHighlight(named, 0, ranked), 1)
        compare(SourceChoices.followHighlight(named, 2, ranked), 0)
    }

    function test_noHighlightToFollow() {
        compare(SourceChoices.followHighlight(named, -1, ranked), -1)
        compare(SourceChoices.followHighlight([], 0, ranked), -1)
        compare(SourceChoices.followHighlight(named, 1, [ranked[0]]), -1)
    }

    function test_detailReadsQualityThenReason() {
        compare(SourceChoices.detail(ranked[0]), "4K · HDR10")
        compare(SourceChoices.detail(ranked[2]), "Offline")
        compare(SourceChoices.detail({
                                         "quality": "1080p",
                                         "problem": "May buffer: 80 Mbps, link ~25 Mbps"
                                     }), "1080p · May buffer: 80 Mbps, link ~25 Mbps")
        compare(SourceChoices.detail(named[0]), "")
    }
}
