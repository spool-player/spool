import QtQuick
import QtTest
import "ScreenshotUtils.js" as Screens
import Spool
import "../../qml/pages" as Pages
import "../../qml/shell" as Shell
import "../../qml/shell/LiveTvKeys.js" as LiveTvKeys
import "../../qml/theme" as ThemeModule

TestCase {
    id: testCase
    name: "LiveTvGuide"
    width: 1920
    height: 1080
    visible: true
    when: windowShown

    readonly property double anchorMs: Math.floor(Date.now() / (30 * 60 * 1000)) * (30 * 60 * 1000) + 10 * 60 * 1000

    function makeChannels(count, customTitles) {
        const list = []
        for (let i = 0; i < count; ++i) {
            list.push({
                          "movieId": "acct:ch-" + i,
                          "title": customTitles && customTitles[i] ? customTitles[i] : ("Channel " + (101 + i)),
                          "itemType": "TvChannel",
                          "playable": true,
                          "channelNumber": String(101 + i),
                          "favorite": i === 0,
                          "airingTitle": "Programme " + i,
                          "airingStartMs": anchorMs - 15 * 60 * 1000,
                          "airingEndMs": anchorMs + 45 * 60 * 1000
                      })
        }
        return list
    }

    function createChannelsModel(entries) {
        const model = Qt.createQmlObject(
                  'import QtQuick; ListModel { property var raw: []; function get(i) { return raw[i] || ({}) } }',
                  testCase)
        model.raw = entries
        for (let i = 0; i < entries.length; ++i)
            model.append({
                             "item": entries[i]
                         })
        return model
    }

    function createGuideModel(entries) {
        const model = Qt.createQmlObject(
                  'import QtQuick; ListModel { property var schedule; function showViewport() {} function programmeAt(row, ms) { if (schedule) return (schedule[row] || []).find(p => p.startMs <= ms && ms < p.endMs) || ({}); return ({ "id": "p-" + row, "title": "Now", "startMs": ms - 600000, "endMs": ms + 1200000, "flags": [] }) } function adjacentProgramme() { return ({}) } }',
                  testCase)
        const start = Math.floor(anchorMs / (30 * 60 * 1000)) * (30 * 60 * 1000)
        for (let i = 0; i < entries.length; ++i) {
            model.append({
                             "loaded": true,
                             "failed": false,
                             "programmes": [
                                 {
                                     "id": "p-" + i,
                                     "title": "Programme " + i,
                                     "startMs": start,
                                     "endMs": start + 60 * 60 * 1000,
                                     "flags": []
                                 }
                             ]
                         })
        }
        return model
    }

    function findAllByObjectName(item, name, out) {
        if (!item)
            return out
        if (item.objectName === name)
            out.push(item)
        const children = item.children || []
        for (let i = 0; i < children.length; ++i)
            findAllByObjectName(children[i], name, out)
        return out
    }

    function makeLiveTvMock(entries, overrides) {
        const channels = createChannelsModel(entries)
        const guide = createGuideModel(entries)
        const obj = Qt.createQmlObject(`
            import QtQuick
            QtObject {
                property var accounts: [{ "id": "acct", "name": "Demo", "server": "Demo" }]
                property string accountId: "acct"
                property var targetChannel: ({})
                function rowOfChannel(id) {
                    return channels.raw.findIndex(item => item.movieId === id && (!favoritesOnly || item.favorite))
                }
                property var channels
                property var guide
                function hiddenByFilter(id) {
                    return favoritesOnly && rowOfChannel(id) < 0 && channels.raw.some(item => item.movieId === id)
                }
                property bool waitingForChannels: false
                property bool loading: false
                property bool favoritesOnly: false
                property bool loadFailed: false
                property string loadError: ""
                property real guideEndMs: 0
                property int refreshCalls: 0
                function refresh() { ++refreshCalls }
                property int rangeChecks: 0
                function refreshGuideRangeIfStale() { ++rangeChecks }
                property int plays: 0
                property string playedId
                property int requests: 0
                property int cancels: 0
                property string requestId: ""
                property string pendingNumber: ""
                signal programmeDetailsReady(var item, bool failed)
                signal channelSelected(int row)
                signal numberNotFound(string number)
                function playChannel(row) { ++plays }
                function playChannelId(id) { playedId = id; ++plays }
                function requestProgramme(id) { requestId = id; ++requests }
                function cancelProgramme() { ++cancels }
                function cancelNumber() { pendingNumber = "" }
                function enterSeparator() { pendingNumber += "." }
                function enterDigit(digit, focusOnly) {
                    pendingNumber += digit
                    if (pendingNumber === "11.1") {
                        channelSelected(7)
                        cancelNumber()
                    } else if (pendingNumber.length === 3) {
                        if (focusOnly)
                            channelSelected(Number(pendingNumber) - 101)
                        else
                            ++plays
                        cancelNumber()
                    }
                }
            }
        `, testCase)
        obj.channels = channels
        obj.guide = guide
        if (overrides) {
            for (const key in overrides)
                obj[key] = overrides[key]
        }
        return obj
    }

    function makeCapabilitiesMock() {
        return Qt.createQmlObject('import QtQuick; QtObject { signal changed() }', testCase)
    }

    function test_nowLineMatchesRowsHeight() {
        failOnWarning(/.*/)
        const entries = makeChannels(5)
        const liveTv = makeLiveTvMock(entries)
        SurfaceFixture.install("LiveTv", liveTv)
        ThemeModule.Metrics.viewportWidth = 1440
        ThemeModule.Metrics.viewportHeight = 900
        ThemeModule.Metrics.zoomPercent = 100

        const comp = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LiveTvGuide.qml")
        compare(comp.status, Component.Ready, comp.errorString())
        const guide = createTemporaryObject(comp, testCase, {
                                                width: 1380,
                                                height: 900,
                                                channels: liveTv.channels,
                                                guideModel: liveTv.guide,
                                                nowMs: anchorMs
                                            })
        verify(guide)
        compare(guide.clockTime(new Date(2026, 0, 1, 21, 45).getTime()), "21:45")
        const rows = findChild(guide, "liveTvGuideRows")
        const nowLine = findChild(guide, "liveTvNowLine")
        verify(rows && nowLine)
        tryVerify(() => rows.count === 5 && rows.contentHeight > 0 && rows.height > rows.contentHeight)
        verify(nowLine.visible)
        compare(Math.round(nowLine.height), Math.round(rows.contentHeight))
        verify(nowLine.height < rows.height)
    }

    function test_channelNamesFit20CharsOnRegularAndWide() {
        failOnWarning(/.*/)
        const entries = makeChannels(3, ["Discovery Horizon HD", "Cinema Vault 4K Plus", "Apex Sports Live Now"])
        const liveTv = makeLiveTvMock(entries)
        SurfaceFixture.install("LiveTv", liveTv)
        ThemeModule.Metrics.zoomPercent = 100

        const comp = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LiveTvGuide.qml")
        compare(comp.status, Component.Ready, comp.errorString())
        const viewports = [[1024, 768], [1440, 900]]
        for (let v = 0; v < viewports.length; ++v) {
            const w = viewports[v][0]
            const h = viewports[v][1]
            ThemeModule.Metrics.viewportWidth = w
            ThemeModule.Metrics.viewportHeight = h
            const guide = createTemporaryObject(comp, testCase, {
                                                    width: w - 60,
                                                    height: h - 120,
                                                    channels: liveTv.channels,
                                                    guideModel: liveTv.guide,
                                                    nowMs: anchorMs
                                                })
            verify(guide)
            tryVerify(() => findAllByObjectName(guide, "liveTvGuideChannelName", []).length >= 3)
            const labels = findAllByObjectName(guide, "liveTvGuideChannelName", [])
            for (let i = 0; i < labels.length; ++i)
                verify(!labels[i].truncated, "20-char channel name '" + labels[i].text + "' should not truncate at " + w
                       + "x" + h)
            guide.destroy()
            wait(0)
        }
    }

    function test_channelRowsReserveTrailingFavoriteSlot() {
        failOnWarning(/.*/)
        const entries = makeChannels(2)
        const liveTv = makeLiveTvMock(entries)
        SurfaceFixture.install("LiveTv", liveTv)
        SurfaceFixture.install("ProviderCapabilities", makeCapabilitiesMock())
        ThemeModule.Metrics.viewportWidth = 1440
        ThemeModule.Metrics.viewportHeight = 900
        ThemeModule.Metrics.zoomPercent = 100

        const comp = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LiveTvPage.qml")
        compare(comp.status, Component.Ready, comp.errorString())
        const page = createTemporaryObject(comp, testCase, {
                                               width: 1440,
                                               height: 830,
                                               shell: {
                                                   "routeArgs": {
                                                       "tab": "channels"
                                                   }
                                               }
                                           })
        verify(page)
        tryVerify(() => findAllByObjectName(page, "liveTvChannelProgress", []).length === 2)
        const bars = findAllByObjectName(page, "liveTvChannelProgress", [])
        verify(bars[0].width > 100)
        compare(Math.round(bars[0].width), Math.round(bars[1].width))
    }

    function test_liveTvPageFailedStateShowsRetry() {
        failOnWarning(/.*/)
        const liveTv = makeLiveTvMock([], {
                                          "loadFailed": true,
                                          "loadError": "Spool could not complete this action. Try again."
                                      })
        SurfaceFixture.install("LiveTv", liveTv)
        SurfaceFixture.install("ProviderCapabilities", makeCapabilitiesMock())
        ThemeModule.Metrics.viewportWidth = 1280
        ThemeModule.Metrics.viewportHeight = 720
        ThemeModule.Metrics.zoomPercent = 100

        const comp = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LiveTvPage.qml")
        compare(comp.status, Component.Ready, comp.errorString())
        const page = createTemporaryObject(comp, testCase, {
                                               width: 1280,
                                               height: 720,
                                               shell: {
                                                   "routeArgs": {
                                                       "tab": "guide"
                                                   }
                                               }
                                           })
        verify(page)
        page.forceActiveFocus()
        const placeholder = findChild(page, "liveTvErrorPlaceholder")
        const retry = findChild(page, "liveTvRetryButton")
        const empty = findChild(page, "liveTvEmpty")
        verify(placeholder && retry && empty)
        verify(placeholder.visible)
        verify(page.loadErrorText.length > 0)
        compare(placeholder.detail, page.loadErrorText)
        verify(!empty.visible)
        tryVerify(() => retry.activeFocus)
        const before = liveTv.refreshCalls
        page.activate()
        compare(liveTv.refreshCalls, before + 1)
    }

    readonly property real evening: new Date(2026, 11, 24, 19, 10).getTime()
    readonly property real slot: 1800000
    property var source
    property var page
    property var grid
    property var rows

    Component {
        id: backdrop
        Rectangle {
            anchors.fill: parent
            z: -1
            color: ThemeModule.Theme.bg
        }
    }

    // Windows clamps a window to the display, 1024 x 768 on a runner, and a press beyond it is lost.
    readonly property var smallDesktop: ({
                                             width: 1000,
                                             height: 700,
                                             touch: false
                                         })

    function openGuide(size = {
                       width: 1440,
                       height: 900,
                       touch: false
}, waitingForLineup = false) {
        failOnWarning(/.*/)
        Screens.applySize(ThemeModule.Metrics, size, testCase)
        const entries = makeChannels(28, ["Horizon", "City News", "Arena", "World", "Cinema", "Explore", "Stage",
                                          "Culture", "Science", "Travel", "Music", "Drama"])
        source = makeLiveTvMock(entries, {
                                    guideEndMs: new Date(2026, 11, 27, 8).getTime()
                                })
        const titles = ["Ocean Giants", "Evening News", "Match Day", "The Crossing", "Northern Lights", "Wild Islands",
                        "Encore", "The Workshop", "Deep Space", "On the Road", "City Sessions", "The Signal"]
        const start = evening - 600000
        const schedule = []
        source.guide.clear()
        for (let row = 0; row < entries.length; row++) {
            const cells = []
            for (let i = 0; i < 8; ) {
                const length = row === 0 && i === 4 ? 1 : 2 + (row + i) % 2
                cells.push({
                               id: "show-" + row + "-" + i,
                               title: titles[(row + i) % titles.length],
                               startMs: start + i * slot,
                               endMs: start + (i + length) * slot,
                               episodeTitle: row === 0 ? "The Open Sea" : "",
                               season: 2,
                               episode: 3,
                               flags: []
                           })
                i += length
            }
            schedule.push(cells)
            source.guide.append({
                                    loaded: true,
                                    failed: false,
                                    programmes: cells
                                })
        }
        source.guide.schedule = schedule
        if (waitingForLineup)
            source.channels.clear()
        SurfaceFixture.install("LiveTv", source)
        SurfaceFixture.install("ProviderCapabilities", makeCapabilitiesMock())
        const comp = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LiveTvPage.qml")
        compare(comp.status, Component.Ready, comp.errorString())
        page = createTemporaryObject(comp, testCase, {
                                         width: size.width,
                                         height: size.height
                                     })
        verify(page)
        createTemporaryObject(backdrop, page)
        rows = findChild(page, "liveTvGuideRows")
        grid = findChild(page, "liveTvGuide")
        verify(grid)
        grid.nowMs = evening
        // The guide opened at today's date, perhaps days after this one ends.
        grid.browseTo(evening)
        page.forceActiveFocus()
        page.focusEntry()
        if (!waitingForLineup)
            tryVerify(() => rows.height > 0 && rows.count === entries.length)
        verify(waitForPolish(page.Window.window))
        // On a busy machine a press can come before the list has made its rows, and reaches nothing.
        if (!waitingForLineup)
            tryVerify(() => rows.itemAtIndex(0) && !isPolishScheduled(rows))
    }

    function cleanup() {
        Screens.resetMetrics(ThemeModule.Metrics, testCase)
    }

    function press(key) {
        verify(page.routeKey(key, "press", false))
    }

    function test_dragAxes() {
        openGuide(smallDesktop)
        const start = grid.windowStartMs
        const dx = Math.round(grid.pxPerMs * slot)
        mouseDrag(rows, rows.width - 100, 200, -dx, 18, Qt.LeftButton)
        tryCompare(grid, "windowStartMs", start + slot)
        compare(rows.contentY, rows.originY)
        mouseDrag(rows, rows.width - 500, 200, 2 * dx, 0, Qt.LeftButton)
        tryCompare(grid, "windowStartMs", start)
        mouseDrag(rows, rows.width - 100, 300, -50, -210, Qt.LeftButton)
        tryVerify(() => rows.contentY > rows.originY)
        compare(grid.windowStartMs, start)
        compare(source.requests, 0)
    }

    Item {
        anchors.fill: parent
        z: 1
        PointHandler {
            id: finger
            acceptedDevices: PointerDevice.TouchScreen
        }
    }

    function test_touchMovesTimeOrChannels() {
        openGuide(Screens.sizes[0])
        const start = grid.windowStartMs
        const x = rows.width - 20
        const touch = touchEvent(rows)
        const dx = Math.round(grid.pxPerMs * slot)
        touch.press(0, rows, x, 150).commit()
        touch.move(0, rows, x - dx, 155).commit()
        tryCompare(grid, "windowStartMs", start + slot)
        touch.release(0, rows, x - dx, 155).commit()
        compare(rows.contentY, rows.originY)

        touch.press(0, rows, x, 250).commit()
        // Wait for each move so Qt cannot coalesce the whole flick.
        for (let step = 1; step <= 4; ++step) {
            const y = 250 - step * 40
            touch.move(0, rows, x - step * 10, y).commit()
            const sceneY = rows.mapToItem(null, x, y).y
            tryVerify(() => Math.abs(finger.point.scenePosition.y - sceneY) <= 1)
        }
        tryVerify(() => rows.contentY > rows.originY)
        touch.release(0, rows, x - 40, 90).commit()
        compare(grid.windowStartMs, start + slot)
        compare(source.requests, 0)
    }

    function test_wheelAndButtons() {
        openGuide()
        const start = grid.windowStartMs
        mouseWheel(rows, 740, 100, -120, 0)
        tryCompare(grid, "windowStartMs", start + slot)
        mouseWheel(rows, 740, 100, 0, 120, Qt.NoButton, Qt.ShiftModifier)
        tryCompare(grid, "windowStartMs", start)
        mouseClick(findChild(page, "guideLater"))
        compare(grid.windowStartMs, start + slot)
        mouseClick(findChild(page, "guideEarlier"))
        compare(grid.windowStartMs, start)
        grid.moveWindowTo(grid.maximumStartMs)
        mouseClick(findChild(page, "guideLater"))
        compare(grid.windowStartMs, grid.maximumStartMs)
    }

    function test_daysAndRemote() {
        openGuide()
        const day = findChild(page, "guideDay")
        compare(day.text, "Today")
        grid.moveWindowTo(new Date(2026, 11, 24, 23, 30).getTime())
        mouseClick(findChild(page, "guideLater"))
        compare(day.text, "Tomorrow")
        press(Qt.Key_Up)
        verify(day.activeFocus)
        page.activate()
        const list = findChild(page, "optionPickerList")
        tryVerify(() => list.activeFocus)
        compare(list.count, 5)
        compare(list.model[0], "Now")
        press(Qt.Key_Down)
        page.activate()
        compare(new Date(grid.windowStartMs).getDate(), 26)
        press(Qt.Key_AudioRewind)
        compare(day.text, "Tomorrow")
        press(Qt.Key_AudioForward)
        compare(new Date(grid.windowStartMs).getDate(), 26)
        mouseClick(day)
        tryVerify(() => list.activeFocus)
        for (let i = 0; i < 3; ++i)
            press(Qt.Key_Up)
        page.activate()
        compare(grid.windowStartMs, grid.minimumStartMs)
        compare(grid.focusTimeMs, evening)
        verify(rows.activeFocus)
    }

    function test_edgeTapAndDetailsFailure() {
        openGuide(smallDesktop)
        const start = grid.windowStartMs
        ThemeModule.Metrics.keyboardFocusActive = false
        mouseClick(rows, rows.width - 20, 25)
        verify(grid.windowStartMs > start)
        const sheet = findChild(page, "programmeSheet")
        verify(sheet.visible)
        compare(findChild(sheet, "programmeTitle").text, "Wild Islands")
        verify(!findChild(sheet, "programmeWatch").visible)
        compare(source.requests, 1)
        compare(source.requestId, "show-0-5")
        source.programmeDetailsReady({}, true)
        verify(findChild(sheet, "programmeError").visible)
        compare(findChild(sheet, "programmeTitle").text, "Wild Islands")
        compare(source.plays, 0)
        verify(page.back())
        verify(!sheet.visible)
        compare(source.requests, 1)
    }

    function test_leavingGuideCancelsSheet() {
        openGuide()
        page.activate()
        page.visible = false
        compare(source.cancels, 1)
        page.visible = true
        verify(!findChild(page, "programmeSheet").visible)
    }

    function test_accountChangeClosesSheet() {
        openGuide()
        const first = source.channels.raw[0]
        page.activate()
        const sheet = findChild(page, "programmeSheet")
        verify(sheet.visible)
        source.channels.clear()
        source.accountId = "other"
        verify(!sheet.visible, "the last account's programme goes with its channels")
        compare(source.cancels, 1)
        source.channels.append({
                                   item: first
                               })
        tryVerify(() => rows.activeFocus, 1000, "the next account's lineup takes the focus")
    }

    function test_sheetCancelAndWatch() {
        openGuide()
        page.activate()
        compare(source.requests, 1)
        verify(page.back())
        compare(source.cancels, 1)
        verify(rows.activeFocus)
        verify(page.longPress())
        source.programmeDetailsReady({
                                         overview: "An ocean voyage."
                                     }, false)
        compare(findChild(page, "programmeOverview").text, "An ocean voyage.")
        verify(findChild(page, "programmeWatch").visible)
        page.activate()
        compare(source.plays, 1)
        compare(source.playedId, "acct:ch-0")
        verify(!findChild(page, "programmeSheet").visible)
    }

    Component {
        id: guideKeys
        Shell.KeyRouter {
            activeTarget: toast.retryActionVisible ? toast : testCase.page
            Shell.ToastLayer {
                id: toast
                fallbackTarget: testCase.page
                Component.onCompleted: {
                    showAction("The channel stopped broadcasting.", "Try again", () => testCase.source.playChannel(0))
                    playbackNotice = true
                }
            }
        }
    }

    function test_channelDigitsDuringRetryToast() {
        openGuide()
        const keys = createTemporaryObject(guideKeys, testCase)
        verify(keys.activeTarget.retryActionVisible)
        for (const key of [Qt.Key_1, Qt.Key_2, Qt.Key_5]) {
            const event = {
                key,
                modifiers: Qt.NoModifier
            }
            verify(keys.dispatch(event, "press"))
            verify(keys.dispatch(event, "release"))
        }
        compare(rows.currentIndex, 24)
        compare(keys.activeTarget, page)
        compare(source.plays, 0)
    }

    function test_digitsFocusWithoutTuning() {
        openGuide()
        for (const tab of ["guide", "channels"]) {
            page.tab = tab
            page.focusEntry()
            press(Qt.Key_1)
            compare(findChild(page, "guideNumber").text, "1–")
            press(Qt.Key_2)
            press(Qt.Key_5)
            const list = tab === "guide" ? rows : findChild(page, "liveTvChannelList")
            compare(list.currentIndex, 24)
            verify(list.activeFocus)
            compare(source.plays, 0)
        }
    }

    // Run these cases under America/Santiago, Atlantic/Azores and Australia/Sydney.
    // Check the step first, so the original non-advancing day loop cannot hang this test.
    function test_clockChanges_data() {
        return [
                    {
                        tag: "Santiago skips midnight",
                        month: 8,
                        day: 5
                    },
                    {
                        tag: "Azores repeats midnight",
                        month: 9,
                        day: 31
                    },
                    {
                        tag: "Sydney repeats 02",
                        month: 3,
                        day: 4
                    },
                    {
                        tag: "Sydney skips 02",
                        month: 9,
                        day: 3
                    }
                ]
    }

    function test_clockChanges(data) {
        openGuide()
        const before = new Date(2027, data.month, data.day - 1, 19, 30)
        const after = new Date(2027, data.month, data.day + 1, 19, 30)
        const first = grid.localDay(before.getTime(), 0)
        const next = grid.localDay(first, 1)
        verify(next > first)
        compare(new Date(next).getDate(), data.day)
        compare(grid.localDay(next, 1), grid.localDay(after.getTime(), 0))
        const midnight = new Date(2027, data.month, data.day - 1).getTime()
        grid.nowMs = midnight
        source.guideEndMs = after.getTime() + grid.spanMs
        grid.browseTo(midnight)
        press(Qt.Key_AudioForward)
        compare(new Date(grid.windowStartMs).getDate(), data.day)
        grid.nowMs = before.getTime()
        grid.browseTo(before.getTime())
        compare(grid.days.length, 4)
        press(Qt.Key_AudioForward)
        compare(new Date(grid.windowStartMs).getDate(), data.day)
        compare(new Date(grid.windowStartMs).getHours(), 19)
        press(Qt.Key_AudioForward)
        compare(grid.windowStartMs, after.getTime())
        press(Qt.Key_AudioRewind)
        press(Qt.Key_AudioRewind)
        compare(grid.windowStartMs, before.getTime())
    }

    function test_rightPastUnloadedFilm() {
        openGuide()
        const film = source.guide.schedule[0][0]
        film.endMs = film.startMs + 13 * slot
        source.guide.schedule = [[film]]
        grid.guideRevision++
        press(Qt.Key_Right)
        compare(grid.focusTimeMs, film.endMs)
        verify(grid.windowStartMs <= film.endMs && grid.windowEndMs > film.endMs)
    }

    function test_tapOverlappingProgramme() {
        openGuide()
        const shows = source.guide.schedule[0]
        shows[0].endMs = shows[1].startMs + 300000
        source.guide.set(0, {
                             programmes: shows
                         })
        mouseClick(rows, grid.channelColumnWidth + 2.1 * slot * grid.pxPerMs, 25)
        compare(source.requestId, shows[1].id)
        verify(!findChild(page, "programmeWatch").visible)
    }

    function test_navigationCancelsDigits() {
        openGuide()
        for (const tab of ["guide", "channels"]) {
            page.tab = tab
            page.focusEntry()
            for (const key of [Qt.Key_Down, Qt.Key_PageDown, Qt.Key_AudioForward]) {
                press(Qt.Key_1)
                press(Qt.Key_2)
                compare(source.pendingNumber, "12")
                page.routeKey(key, "press", false)
                compare(source.pendingNumber, "")
            }
        }
    }

    function test_returnChecksGuideRange() {
        openGuide()
        page.visible = false
        const before = source.rangeChecks
        page.visible = true
        tryCompare(source, "rangeChecks", before + 1)
    }

    function test_numberBeforeRows() {
        openGuide(Screens.sizes[2], true)
        press(Qt.Key_1)
        compare(source.pendingNumber, "1")
    }

    function test_playerSubchannel() {
        openGuide()
        for (const key of [Qt.Key_1, Qt.Key_1, Qt.Key_Minus])
            verify(LiveTvKeys.route(source, key, "press", false, Qt.NoModifier))
        compare(source.pendingNumber, "11.")
    }

    function test_subchannel() {
        openGuide()
        for (const tab of ["guide", "channels"]) {
            page.tab = tab
            page.focusEntry()
            press(Qt.Key_1)
            press(Qt.Key_1)
            press(Qt.Key_Period)
            compare(source.pendingNumber, "11.")
            source.cancelNumber()
            press(Qt.Key_1)
            press(Qt.Key_1)
            press(Qt.Key_Minus)
            compare(source.pendingNumber, "11.")
            press(Qt.Key_1)
            compare(tab === "guide" ? rows.currentIndex : findChild(page, "liveTvChannelList").currentIndex, 7)
            compare(source.plays, 0)
        }
    }

    function test_lastDayAndToday() {
        openGuide()
        source.guideEndMs = new Date(2026, 11, 27, 1).getTime()
        compare(grid.days.length, 4)
        grid.browseTo(grid.minimumStartMs + slot)
        press(Qt.Key_Up)
        page.activate()
        const list = findChild(page, "optionPickerList")
        tryVerify(() => list.activeFocus)
        compare(list.currentIndex, 1)
        page.activate()
        compare(grid.windowStartMs, grid.minimumStartMs)
        compare(grid.focusTimeMs, grid.nowMs)
        mouseClick(findChild(page, "guideDay"))
        tryVerify(() => list.activeFocus)
        compare(list.currentIndex, 1)
    }

    function test_openAtChannelAndKeepBrowsedRow() {
        openGuide()
        page.visible = false
        source.targetChannel = source.channels.raw[24]
        grid.jumpDay(1)
        page.visible = true
        tryVerify(() => grid.focusRow === 24 && rows.itemAtIndex(24))
        compare(grid.focusTimeMs, grid.nowMs)
        compare(grid.windowStartMs, grid.minimumStartMs)
        verify(rows.itemAtIndex(24).y - rows.contentY + grid.rowHeight <= rows.height)
        grid.focusChannel(20)
        page.visible = false
        page.visible = true
        tryCompare(grid, "focusRow", 20)
    }

    function test_guideFindsHiddenChannelAfterLineup() {
        openGuide()
        source.favoritesOnly = true
        source.loading = true
        source.targetChannel = source.channels.raw[22]
        page.showGuide()
        wait(0)
        verify(source.favoritesOnly)
        source.loading = false
        tryVerify(() => !source.favoritesOnly && grid.focusRow === 22 && rows.itemAtIndex(22))
    }

    function test_routeRestoresTabAfterManualSwitch() {
        openGuide()
        page.shell = {
            routeArgs: {
                tab: "guide"
            }
        }
        findChild(page, "liveTvChannelsTab").clicked()
        compare(page.tab, "channels")
        page.visible = false
        page.visible = true
        compare(page.tab, "guide")
        page.visible = false
        page.shell = {
            routeArgs: {
                tab: "channels"
            }
        }
        page.visible = true
        compare(page.tab, "channels")
    }

    function test_channelMenus() {
        openGuide()
        let opened = ""
        page.shell = {
            openItemMenu: item => {
                opened = item.movieId
                return true
            }
        }
        mouseClick(rows, 30, 20, Qt.RightButton)
        tryCompare(source, "plays", 0)
        compare(opened, "acct:ch-0")
        press(Qt.Key_Down)
        verify(page.longPress())
        compare(opened, "acct:ch-1")
        page.tab = "channels"
        page.focusEntry()
        const list = findChild(page, "liveTvChannelList")
        tryVerify(() => list.activeFocus && list.itemAtIndex(0))
        verify(page.longPress())
        compare(opened, "acct:ch-0")
        mouseClick(list.itemAtIndex(1), 40, 20, Qt.RightButton)
        compare(opened, "acct:ch-1")
        compare(source.plays, 0)
    }

    // Whatever has the focus while the menu is open, the channel it is for stays lit.
    function test_menuKeepsItsChannelLit() {
        openGuide()
        let anchor = null
        const shell = open => ({
            itemMenuOpen: open,
            openItemMenu: (item, from) => {
                anchor = from
                return true
            }
        })
        page.shell = shell(true)
        const guideTab = findChild(page, "liveTvGuideTab")
        const cell = row => findChild(rows.itemAtIndex(row), "guideChannelCell")
        press(Qt.Key_Down)
        press(Qt.Key_Left)
        verify(page.longPress())
        guideTab.forceActiveFocus()
        compare(cell(1).color, ThemeModule.Theme.accent)
        verify(cell(0).color !== ThemeModule.Theme.accent)
        compare(anchor, cell(1))
        page.shell = shell(false)
        verify(cell(1).color !== ThemeModule.Theme.accent, "until the menu closes")

        page.shell = shell(true)
        page.tab = "channels"
        page.focusEntry()
        const list = findChild(page, "liveTvChannelList")
        tryVerify(() => list.activeFocus && list.itemAtIndex(1))
        const surface = row => findChild(list.itemAtIndex(row), "channelRowSurface")
        const nameOf = row => anchor.mapToItem(list.itemAtIndex(row), 0, 0).x
        verify(page.longPress())
        guideTab.forceActiveFocus()
        verify(surface(0).focused)
        verify(nameOf(0) > ThemeModule.Metrics.scaled(64), "the menu opens at the name, not across the row")
        mouseClick(list.itemAtIndex(1), 40, 20, Qt.RightButton)
        guideTab.forceActiveFocus()
        verify(surface(1).focused && !surface(0).focused)
        verify(nameOf(1) > ThemeModule.Metrics.scaled(64))
        page.shell = shell(false)
        verify(!surface(1).focused)
    }

    QtObject {
        id: menuState
        property var menuItem: ({})
        function setMenuItem(item) {
            menuItem = item
        }
    }
    QtObject {
        id: menuSources
        signal itemActionsReady(int requestId, var actions, string problem)
        signal downloadSupportReady(string id)
        signal capabilitySupportChanged(string accountId)
        function userItemStateAvailable() {
            return true
        }
        function cancelItemActions() {
        }
    }
    QtObject {
        id: menuLibraries
        signal hiddenLibrariesChanged
        signal modelReset
    }
    Component {
        id: menuComponent
        Item {
            // Where a sheet goes, as in the shell.
            readonly property bool routesKeys: true
            readonly property alias menu: menu
            readonly property bool itemMenuOpen: menu.opened
            anchors.fill: parent
            z: 5
            function openItemMenu(item, anchor, context) {
                return menu.openForItem(item, anchor, context)
            }
            Shell.ItemContextMenu {
                id: menu
                anchors.fill: parent
            }
        }
    }

    // The page with the menu itself: which channel it is for can be seen.
    function test_menuBesideItsChannel() {
        SurfaceFixture.install("ItemState", menuState)
        SurfaceFixture.install("Sources", menuSources)
        SurfaceFixture.install("Libraries", menuLibraries)
        for (const size of [Screens.sizes[0], Screens.sizes[2]]) {
            openGuide(size)
            // The title of every sheet reports this as it opens.
            if (size.touch)
                ignoreWarning(/ItemContextMenu.*Binding loop detected for property "height"/)
            page.shell = createTemporaryObject(menuComponent, page)
            const menu = page.shell.menu
            page.tab = "channels"
            page.focusEntry()
            const list = findChild(page, "liveTvChannelList")
            tryVerify(() => list.itemAtIndex(2))
            const row = list.itemAtIndex(2)
            row.menu()
            verify(menu.opened)
            verify(findChild(row, "channelRowSurface").focused)
            const panel = findChild(menu, "itemContextMenuPanel")
            if (!size.touch)
                tryVerify(() => Math.abs(panel.mapToItem(row, 0, 0).x - row.names.x) < 60)
            wait(300)
            Screens.save(testCase, page, "channels-menu-" + size.name)
            menu.closeMenu()

            page.tab = "guide"
            page.focusEntry()
            grid.nowMs = evening
            grid.browseTo(evening)
            const cell = findChild(rows.itemAtIndex(1), "guideChannelCell")
            cell.menu()
            verify(menu.opened)
            compare(cell.color, ThemeModule.Theme.accent)
            wait(300)
            Screens.save(testCase, page, "guide-menu-" + size.name)
            menu.closeMenu()
            page.destroy()
            wait(0)
        }
    }

    function test_channelCellLooks() {
        for (const size of [Screens.sizes[0], Screens.sizes[2]]) {
            openGuide(size)
            ThemeModule.Metrics.keyboardFocusActive = !size.touch
            const row = rows.itemAtIndex(0)
            const cell = findChild(row, "guideChannelCell")
            const heart = findChild(row, "guideHeart")
            verify(heart.visible && !findChild(rows.itemAtIndex(1), "guideHeart").visible)
            compare(heart.iconSize, ThemeModule.Metrics.scaled(18))
            compare(heart.iconColor, ThemeModule.Theme.textMuted)
            const name = findChild(cell, "liveTvGuideChannelName")
            const right = name.mapToItem(cell, name.width, 0).x
            if (size.touch)
                verify(heart.y + heart.height / 2 < cell.height / 2, "in the corner of a narrow cell")
            else {
                verify(Math.abs(heart.y + heart.height / 2 - cell.height / 2) <= 1 && right <= heart.x,
                       "beside the name")
                page.focusEntry()
                press(Qt.Key_Left)
                compare(cell.color, ThemeModule.Theme.accent)
                compare(name.color, ThemeModule.Theme.accentText)
                compare(heart.iconColor, ThemeModule.Theme.accentText)
                Screens.save(testCase, page, "guide-channel-focused-tv")
            }
            page.destroy()
            wait(0)
        }
    }

    function test_focusStaysOnItsChannel() {
        openGuide()
        const row = {
            loaded: true,
            failed: false,
            programmes: []
        }
        grid.focusChannel(10)
        source.guide.remove(2)
        compare(grid.focusRow, 9)
        compare(rows.currentIndex, 9)
        source.guide.insert(2, row)
        compare(grid.focusRow, 10)
        compare(rows.currentIndex, 10)
        source.guide.append(row)
        compare(grid.focusRow, 10)
        grid.focusChannel(28)
        source.guide.remove(28)
        compare(grid.focusRow, 27)
    }

    function test_guideFindsChannelWithoutItsHeart() {
        openGuide()
        const channel = source.channels.raw[22]
        // The playing channel's own record may still have the heart.
        source.targetChannel = Object.assign({}, channel, {
                                                 favorite: true
                                             })
        source.favoritesOnly = true
        page.showGuide()
        tryVerify(() => !source.favoritesOnly && grid.focusRow === 22)
    }

    function test_numberWaitsForChannels() {
        openGuide(Screens.sizes[2])
        const label = findChild(page, "guideNumber")
        press(Qt.Key_1)
        compare(label.text, "1–")
        source.waitingForChannels = true
        compare(label.text, "1–\nLoading channels…")
        Screens.save(testCase, page, "number-waits-tv")
    }

    function test_returnToGuideRefreshesTime() {
        openGuide()
        page.visible = false
        grid.nowMs = Date.now() - 8 * slot
        grid.browseTo(grid.nowMs)
        const before = Date.now()
        page.visible = true
        tryVerify(() => grid.nowMs >= before, 1000)
        compare(grid.windowStartMs, grid.minimumStartMs)
        compare(grid.focusTimeMs, grid.nowMs)
    }

    function test_firstLineupGetsFocus() {
        openGuide(Screens.sizes[2], true)
        const first = source.channels.raw[0]
        verify(findChild(page, "liveTvGuideTab").activeFocus)
        source.channels.append({
                                   item: first
                               })
        tryVerify(() => rows.activeFocus, 1000)
        press(Qt.Key_Up)
        verify(findChild(page, "guideDay").activeFocus)
    }

    function test_emptyLoadingAndFailed() {
        openGuide()
        const title = findChild(page, "liveTvFocusedTitle")
        const status = findChild(rows.currentItem, "guideRowStatus")
        verify(!status.visible)
        source.guide.schedule = []
        source.guide.set(0, {
                             programmes: [],
                             loaded: false,
                             failed: false
                         })
        tryCompare(title, "text", "Loading guide…", 1000)
        tryVerify(() => status.visible)
        compare(status.text, title.text)
        source.guide.setProperty(0, "failed", true)
        tryCompare(title, "text", "Couldn’t load guide", 1000)
        source.guide.set(0, {
                             loaded: true,
                             failed: false
                         })
        tryCompare(title, "text", "No guide data")
    }

    function test_shortCellsAndProgress() {
        openGuide(Screens.sizes[0])
        const shows = source.guide.schedule[0]
        shows[1].endMs = shows[1].startMs + 300000
        source.guide.set(0, {
                             programmes: shows
                         })
        const labels = findAllByObjectName(page, "guideCellCopy", [])
        verify(labels.some(label => !label.visible && label.parent.width > 0))
        const bars = findAllByObjectName(page, "programmeElapsed", [])
        verify(bars.some(bar => bar.visible && Math.abs(bar.width - grid.pxPerMs * 600000) < 1))
        verify(grid.channelColumnWidth <= Math.round(grid.width * 0.32))
        mouseClick(rows, grid.channelColumnWidth + 2 * slot * grid.pxPerMs + 4, 24)
        compare(source.requestId, shows[1].id)
        verify(findChild(page, "programmeSheetHandle").visible)
        compare(findChild(page, "programmeOverview").lineHeight, 1.25)
    }

    function test_focusAndLandscape() {
        openGuide({
                      width: 915,
                      height: 412,
                      touch: true
                  })
        verify(!findChild(page, "liveTvFocusedTitle").visible)
        ThemeModule.Metrics.keyboardFocusActive = true
        page.focusEntry()
        verify(findChild(page, "liveTvFocusedTitle").visible)
        const button = findChild(page, "liveTvGuideTab")
        compare(button.background.color, ThemeModule.Theme.focusedFill)
        compare(button.foreground, ThemeModule.Theme.accent)
        press(Qt.Key_Up)
        press(Qt.Key_Up)
        verify(button.activeFocus)
        compare(button.background.color, ThemeModule.Theme.accent)
    }

    function test_guideSizes() {
        const sizes = Screens.sizes.concat([
                                               {
                                                   name: "desktop",
                                                   width: 1440,
                                                   height: 900,
                                                   touch: false
                                               },
                                               {
                                                   name: "landscape",
                                                   width: 915,
                                                   height: 412,
                                                   touch: true
                                               }
                                           ])
        for (const size of sizes) {
            openGuide(size)
            verify(rows.height >= grid.rowHeight * 2, size.name)
            Screens.save(testCase, page, "guide-" + size.name)
            if (size.name === "tv") {
                press(Qt.Key_Up)
                page.activate()
                tryVerify(() => findChild(page, "optionPickerList").activeFocus)
                tryCompare(findChild(page, "optionPickerPanel"), "opacity", 1)
                Screens.save(testCase, page, "guide-days")
                verify(page.back())
            }
            mouseClick(rows, grid.channelColumnWidth + 20, 20)
            source.programmeDetailsReady({
                                             overview: "A pod of blue whales crosses the Pacific. The crew follows a mother and her calf through a storm on their way north."
                                         }, false)
            const watchButton = findChild(page, "programmeWatch")
            verify(watchButton.visible)
            Screens.save(testCase, page, "programme-" + size.name)
            verify(page.back())
            page.tab = "channels"
            const list = findChild(page, "liveTvChannelList")
            tryVerify(() => list.itemAtIndex(0))
            Screens.save(testCase, page, "channels-" + size.name)
            page.destroy()
            wait(0)
        }
    }

    function test_selectedProgrammeProgressClearsTimeText() {
        for (const size of [
                 {
                     width: 400,
                     height: 920,
                     touch: false
                 },
                 {
                     width: 850,
                     height: 760,
                     touch: false
                 },
                 {
                     width: 1280,
                     height: 800,
                     touch: false
                 },
                 {
                     width: 1920,
                     height: 1080,
                     touch: false
                 }
             ]) {
            openGuide(size)
            ThemeModule.Metrics.keyboardFocusActive = true
            page.focusEntry()
            verify(waitForPolish(page.Window.window))
            const bars = findAllByObjectName(page, "programmeElapsed", [])
            const focusedBar = bars.find(bar => bar.visible && bar.parent && bar.color === ThemeModule.Theme.accentText)
            verify(focusedBar, "focused on-now programme bar visible at " + size.width + "x" + size.height)
            const cell = focusedBar.parent
            const copy = findChild(cell, "guideCellCopy")
            verify(copy && copy.visible && copy.children.length >= 2)
            const timeLabel = copy.children[1]
            const copyBottom = copy.mapToItem(cell, 0, copy.height).y
            const timeBottom = timeLabel.mapToItem(cell, 0, timeLabel.height).y
            verify(copyBottom <= focusedBar.y, "programme copy box overlaps progress bar at " + size.width + "x"
                   + size.height + " (copyBottom=" + copyBottom + ", barTop=" + focusedBar.y + ")")
            verify(timeBottom <= focusedBar.y, "time text overlaps progress bar at " + size.width + "x" + size.height
                   + " (timeBottom=" + timeBottom + ", barTop=" + focusedBar.y + ")")
            verify(copy.implicitHeight <= copy.height + 1, "programme copy clipped at " + size.width + "x"
                   + size.height + " (implicitHeight=" + copy.implicitHeight + ", height=" + copy.height + ")")
            page.destroy()
            wait(0)
        }
    }

    function test_expiredChannelUsesCurrentProgramme() {
        openGuide()
        const list = findChild(page, "liveTvChannelList")
        const now = Date.now()
        source.guide.schedule = [[
                                     {
                                         title: "News",
                                         startMs: now - 60000,
                                         endMs: now + 180000
                                     }
                                 ]]
        source.channels.setProperty(0, "item", Object.assign({}, source.channels.raw[0], {
                                                                 airingStartMs: now - 120000,
                                                                 airingEndMs: now - 60000
                                                             }))
        page.tab = "channels"
        tryVerify(() => list.itemAtIndex(0) !== null)
        const row = list.itemAtIndex(0)
        tryVerify(() => row.progress > 0.24 && row.progress < 0.30)
        compare(row.airingTitle, "News")
        const timer = findChild(page, "channelClock")
        verify(timer.running)
        const before = row.progress
        timer.interval = 20
        tryVerify(() => row.progress > before)
        list.currentIndex = 12
        list.positionViewAtIndex(12, GridView.Center)
        verify(waitForPolish(page.Window.window))
        const y = list.contentY
        wait(75)
        compare(list.currentIndex, 12)
        compare(list.contentY, y)
        page.visible = false
        verify(!timer.running)
    }

    function test_openPhoneShowsTwoColumnsOfChannels() {
        const size = {
            width: 850,
            height: 760,
            touch: false
        }
        openGuide(size)
        const list = findChild(page, "liveTvChannelList")
        page.tab = "channels"
        const second = () => list.itemAtIndex(1)
        tryVerify(() => second() && second().x === 0 && second().y > 0, 5000, "a desktop keeps one column")
        size.touch = true
        Screens.applySize(ThemeModule.Metrics, size)
        tryVerify(() => second() && second().x > page.width / 3 && second().y === list.itemAtIndex(0).y)
        const edge = second().mapToItem(page, second().width, 0).x
        verify(Math.abs(edge - (page.width - ThemeModule.Metrics.pageMarginPx)) <= 2,
               "the right column ends with the page")

        ThemeModule.Metrics.keyboardFocusActive = true
        page.focusEntry()
        compare(list.currentIndex, 0)
        press(Qt.Key_Right)
        press(Qt.Key_Right)
        compare(list.currentIndex, 1, "Right stays in its row")
        press(Qt.Key_Down)
        compare(list.currentIndex, 3)
        press(Qt.Key_Left)
        press(Qt.Key_Left)
        compare(list.currentIndex, 2, "Left stays in its row")
        press(Qt.Key_Right)
        press(Qt.Key_Up)
        press(Qt.Key_Up)
        verify(findChild(page, "liveTvChannelsTab").activeFocus)
    }
}
