import QtQuick
import QtTest
import "theme-singletons" as Yardstick

// The layout system's contract: one continuous yardstick, no resolution
// gates. These assertions are what stops a per-device lookup table growing
// back — they fail the moment a size steps rather than flows.
TestCase {
    id: testCase
    name: "Metrics"
    visible: true
    when: windowShown
    width: 400
    height: 300

    // Android's own lists stop where these do, whatever the speed: it is one
    // curve, not one brake. TouchScroll applies it to each throw.
    function test_touchThrowsBrakeAsAndroidDoes() {
        metrics.mobileLayout = true
        for (const [speed, distance] of [[500, 58.2], [1000, 194], [2223.9, 778.3], [4000, 2157], [8000, 7188]]) {
            const travelled = speed * speed / (2 * metrics.flingDecelerationPx(speed))
            fuzzyCompare(travelled, distance, distance * 0.01, speed + " dp/s")
        }
        verify(metrics.flingDecelerationPx(4000) > metrics.flingDecelerationPx(1000), "a harder throw brakes harder")
        verify(isFinite(metrics.flingDecelerationPx(0)))
    }

    readonly property var metrics: Yardstick.Metrics

    function viewport(width, height, zoom) {
        metrics.viewportWidth = width
        metrics.viewportHeight = height
        metrics.zoomPercent = zoom === undefined ? 100 : zoom
    }

    function init() {
        viewport(1920, 1080, 100)
        metrics.coarsePointer = false
        metrics.mobileLayout = false
        metrics.baselinePx = 1440
        metrics.pixelsPerMm = 3.8
    }

    // The reference viewport every size in the app was drawn against. If this
    // drifts, every screenshot in the project is wrong.
    function test_referenceViewportIsUnscaled() {
        compare(metrics.viewportScale, 1)
        compare(metrics.cardScale, 1)
        compare(metrics.scale, 1)
        compare(metrics.topBarHeightPx, 62)
        compare(metrics.pageMarginPx, 30)
        compare(metrics.gapPx, 22)
        compare(metrics.controlHeightPx, 48)
        compare(metrics.sectionGapPx, 28)
        compare(metrics.iconSizePx, 22)
        compare(metrics.titleSizePx, 34)
        compare(metrics.bodySizePx, 16)
        compare(metrics.metaSizePx, 14)
        compare(metrics.columns(1920), 8)
        compare(metrics.detailRowPosterWidth(), 176)
    }

    // The player's chrome sat at 0.78 of the page behind it before the
    // yardstick was unified, and has to keep sitting there.
    function test_chromeKeepsItsBaseline() {
        compare(metrics.chromeScale, 0.78)
    }

    // A square inner screen and a widescreen one of the same area read at the
    // same size. This is what lets the app ship without an aspect-ratio gate.
    function test_shapeDoesNotChangeSize() {
        viewport(1920, 1080)
        const wide = metrics.scale
        viewport(1440, 1440)
        compare(metrics.scale, wide)
        viewport(1080, 1920)
        compare(metrics.scale, wide)
    }

    // Nothing may step. Sweeping a window across the old bucket boundaries
    // (1280, 1920, 3840) used to jump several pixels at once.
    function test_sizesFlowRatherThanStep() {
        const probes = ["topBarHeightPx", "gapPx", "controlHeightPx", "titleSizePx", "bodySizePx", "metaSizePx"]
        for (let width = 320; width <= 4000; width += 1) {
            viewport(width, Math.round(width * 9 / 16))
            for (const name of probes) {
                const value = metrics[name]
                if (width > 320)
                    verify(Math.abs(value - testCase.previous[name]) <= 1, name + " stepped by more than a pixel at "
                           + width)

                testCase.previous[name] = value
            }
        }
    }

    property var previous: ({})

    // Type climbs gently and artwork climbs faster, but both climb: a bigger
    // viewport never yields a smaller size.
    function test_scaleIsMonotonic() {
        let lastScale = 0
        let lastCard = 0
        for (let width = 320; width <= 4000; width += 20) {
            viewport(width, Math.round(width * 9 / 16))
            verify(metrics.scale >= lastScale, "type scale went backwards at " + width)
            verify(metrics.cardScale >= lastCard, "artwork scale went backwards at " + width)
            lastScale = metrics.scale
            lastCard = metrics.cardScale
        }
        verify(metrics.cardScale > metrics.scale, "artwork should outrun type on a large viewport")
    }

    // A phone-width container gets one column; the old floor of two produced
    // a pair of unreadably narrow cards.
    // The rail beside the page must not cost a poster: 1047 dp less the rail.
    function test_railLeavesTheColumns() {
        metrics.baselinePx = 720
        metrics.pixelsPerMm = 160 / 25.4
        metrics.coarsePointer = true
        metrics.mobileLayout = true
        viewport(1047, 790)
        compare(metrics.columns(1047 - 67), 5)
        const card = metrics.cardWidth(1047 - 67)
        verify(card >= metrics.cardScaled(190) * 0.92, "a poster " + card + " wide")
        // Upright there is no rail to make room for.
        viewport(384, 900)
        compare(metrics.columns(384), 2)
        metrics.mobileLayout = false
        metrics.baselinePx = 1440
        viewport(1920, 1080)
        compare(metrics.columns(1920), 8)
    }

    function test_columnsReachOneAndCapAtTwelve() {
        viewport(1920, 1080)
        compare(metrics.columns(430), 1)
        verify(metrics.columns(640) >= 2)
        viewport(3840, 2160)
        verify(metrics.columns(3840) <= 12)
        for (let width = 200; width <= 4000; width += 7)
            verify(metrics.columns(width) >= 1, "columns fell below one at " + width)
    }

    // Cards from one card width: a row and the grid behind it must agree, and
    // a full set of them must fit the container they were measured against.
    function test_cardsFitTheContainerTheyWereMeasuredAgainst() {
        for (let width = 320; width <= 3840; width += 13) {
            const count = metrics.columns(width)
            const used = metrics.cardWidth(width) * count + metrics.gapPx * (count - 1)
            verify(used <= width - metrics.pageMargin(width) * 2, "cards overflowed their container at " + width)
        }
    }

    // Lanes are measured in yardstick units of the container, so the same
    // pixel width lands in a different lane once the user zooms — which is
    // the point: it is about how much room there is, not how many pixels.
    function test_laneFollowsTheContainerNotTheDevice() {
        viewport(1920, 1080, 100)
        compare(metrics.lane(1920), "wide")
        compare(metrics.lane(900), "regular")
        compare(metrics.lane(430), "compact")
        // A panel inside a large window is compact even though the window is not.
        viewport(3840, 2160, 100)
        compare(metrics.lane(3840), "wide")
        compare(metrics.lane(500), "compact")
        // Zooming to television scale takes the same window down a lane.
        viewport(1920, 1080, 150)
        compare(metrics.lane(1920), "regular")
        verify(metrics.laneAtLeast(1920, "regular"))
        verify(!metrics.laneAtLeast(1920, "wide"))
    }

    // A finger needs a floor a remote does not.
    function test_coarsePointerFloorsControlHeight() {
        viewport(480, 1000, 100)
        const remote = metrics.controlHeightPx
        metrics.coarsePointer = true
        verify(metrics.controlHeightPx >= 44)
        verify(metrics.controlHeightPx >= remote)
    }

    // Everything else is a function of the viewport, which is the right
    // yardstick for reading distance. A fingertip is a fixed size, so the
    // things you touch have to grow with the panel's density rather than
    // shrink into it.
    function test_touchTargetsFollowPanelDensity() {
        viewport(1224, 924, 100)
        metrics.coarsePointer = true
        const sparse = metrics.touchTargetPx
        const sparseRing = metrics.focusRingPx
        metrics.pixelsPerMm = 6.8
        verify(metrics.touchTargetPx > sparse)
        verify(metrics.touchTargetPx >= Math.round(9 * 6.8))
        verify(metrics.focusRingPx > sparseRing)
        verify(metrics.controlHeightPx >= metrics.touchTargetPx)
    }

    function test_androidReferenceDensityAt100Percent() {
        viewport(534, 844, 100)
        metrics.baselinePx = 720
        metrics.coarsePointer = true
        metrics.mobileLayout = true
        compare(metrics.columns(534), 3, "the cover-screen reference should fit three posters at 100%")
        const contentWidth = 534 - 2 * metrics.pageMargin(534)
        compare(metrics.rowCardWidth(contentWidth), metrics.cardWidth(534),
                "home rows must not deduct the page margins twice")
        const landscapeWidth = Math.round(metrics.rowCardWidth(contentWidth) * metrics.landscapeCardRatio)
        verify(landscapeWidth < contentWidth * 0.6, "landscape artwork should not fill the whole cover screen")
        viewport(1047, 791, 100)
        verify(metrics.columns(1047) > 3, "wider displays should derive more columns, not use a fixed count")
        viewport(534, 844, 140)
        verify(metrics.columns(534) < 3, "zoom must still control density")
    }

    function handset(width, height, zoom) {
        metrics.baselinePx = 720
        metrics.pixelsPerMm = 160 / 25.4
        metrics.coarsePointer = true
        metrics.mobileLayout = true
        viewport(width, height, zoom)
    }

    // A handset's logical pixel is the system's own unit, with the size its
    // owner chose in the system's settings in it. 100% is that unit on every
    // phone and tablet, and Spool's zoom multiplies it.
    function test_handsetHundredPercentIsTheSystemUnit() {
        for (const [width, height] of [[360, 800], [412, 915], [480, 1067], [534, 844], [1047, 791], [1280, 800]]) {
            handset(width, height)
            compare(metrics.scale, 1, width + " wide")
            compare(metrics.bodySizePx, 16)
            compare(metrics.metaSizePx, 14)
            compare(metrics.topBarHeightPx, 62)
            compare(metrics.gapPx, 22)
            compare(metrics.chromeScale, 0.78)
        }
        handset(412, 915, 150)
        compare(metrics.scale, 1.5)
        compare(metrics.bodySizePx, 24)
        handset(412, 915, 80)
        compare(metrics.scale, 0.8)
    }

    // Two posters on a small phone, three on a larger one or on one set to
    // show more, by the width the system reports and nothing else.
    function test_handsetColumnsFollowTheWidth() {
        for (const [width, columns] of [[345, 2], [360, 2], [375, 2], [384, 2], [393, 2], [402, 3], [412, 3], [430, 3],
                                        [448, 3], [480, 3], [534, 3]]) {
            handset(width, Math.round(width * 20 / 9))
            compare(metrics.columns(width), columns, width + " dp")
            // The same phone lying in a split screen: the height says nothing.
            handset(width, 400)
            compare(metrics.columns(width), columns, width + " dp, half the height")
        }
        // Spool's zoom moves the limit with everything else.
        handset(393, 852, 90)
        compare(metrics.columns(393), 3)
        handset(412, 915, 130)
        compare(metrics.columns(412), 2)
        handset(360, 800, 180)
        compare(metrics.columns(360), 1, "one poster rather than two slivers")
        // Unfolded, and a tablet, beside the rail.
        handset(1047, 791)
        compare(metrics.columns(1047 - 67), 5)
        handset(1280, 800)
        compare(metrics.columns(1280 - 67), 6)
    }

    function test_foldRoundTripUpdatesWithoutRecreatingMetrics() {
        metrics.mobileLayout = true
        metrics.coarsePointer = true
        metrics.baselinePx = 720
        viewport(1047, 791, 100)
        const unfoldedCard = metrics.cardWidth(1047)
        const unfoldedColumns = metrics.columns(1047)
        viewport(534, 844, 100)
        verify(metrics.columns(534) < unfoldedColumns)
        compare(metrics.columns(534), 3)
        metrics.pixelsPerMm = 5
        const coverTarget = metrics.touchTargetPx
        metrics.pixelsPerMm = 7
        verify(metrics.touchTargetPx > coverTarget)
        viewport(1047, 791, 100)
        compare(metrics.cardWidth(1047), unfoldedCard)
        compare(metrics.columns(1047), unfoldedColumns)
    }

    // A remote and a mouse are not fingers, however dense the panel is.
    function test_densityDoesNotEnlargeRemoteTargets() {
        viewport(1920, 1080, 100)
        const ring = metrics.focusRingPx
        metrics.pixelsPerMm = 12
        compare(metrics.touchTargetPx, 0)
        compare(metrics.focusRingPx, ring)
        compare(metrics.controlHeightPx, 48)
    }

    // Zoom and viewport are independent axes and compose.
    function test_zoomComposesWithViewport() {
        viewport(1920, 1080, 100)
        const plain = metrics.bodySizePx
        viewport(1920, 1080, 150)
        compare(metrics.bodySizePx, Math.round(plain * 1.5))
        viewport(1920, 1080, 400)
        compare(metrics.uiScalePercent, 180, "zoom must stay clamped")
    }

    // The floor is a long way below the default because zooming out is how a
    // television that reports a generous density is told to fit more on.
    function test_zoomFloorReachesHalf() {
        viewport(1920, 1080, 50)
        compare(metrics.uiScalePercent, 50)
        viewport(1920, 1080, 10)
        compare(metrics.uiScalePercent, 50, "zoom must stay clamped")
    }

    function test_landscapeRowCardNeverExceedsContentWidth() {
        const scales = [100, 125, 150]
        const widths = []
        for (let w = 280; w <= 2000; w += 7)
            widths.push(w)
        for (const exact of [320, 360, 412, 600, 915, 1440, 1920]) {
            if (widths.indexOf(exact) < 0)
                widths.push(exact)
        }
        for (const scale of scales) {
            for (const width of widths) {
                const height = width < 700 ? 900 : Math.round(width * 9 / 16)
                viewport(width, height, scale)
                const contentWidth = Math.max(1, width - metrics.pageMargin(width) * 2)
                const landscape = metrics.rowLandscapeCardWidth(contentWidth)
                verify(landscape >= 1 && landscape <= contentWidth, "landscape card " + landscape
                       + " exceeded contentWidth " + contentWidth + " at " + width + "x" + height + " @" + scale + "%")
                if (metrics.contentColumns(contentWidth) === 1) {
                    compare(landscape, Math.floor(contentWidth),
                            "single-column landscape card should fill contentWidth at " + width + " @" + scale + "%")
                } else {
                    compare(landscape, Math.round(metrics.rowCardWidth(contentWidth) * metrics.landscapeCardRatio),
                            "multi-column landscape card should preserve ratio at " + width + " @" + scale + "%")
                }
            }
        }
    }
}
