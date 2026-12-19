import QtQuick
import QtTest
import Spool
import "../../qml/pages" as Pages
import "../../qml/theme" as ThemeModule

TestCase {
    id: testCase
    name: "LiveTvGuide"
    width: 1440
    height: 900
    visible: true
    when: windowShown

    readonly property double anchorMs: Math.floor(Date.now() / (30 * 60 * 1000)) * (30 * 60 * 1000) + 10 * 60 * 1000

    function makeChannels(count, customTitles) {
        const list = []
        for (let i = 0; i < count; ++i) {
            list.push({
                          "movieId": "acct:ch-" + i,
                          "title": customTitles && customTitles[i] ? customTitles[i] : ("Channel " + (101 + i)),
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
                  'import QtQuick; ListModel { function showViewport() {} function programmeAt(row, ms) { return ({ "id": "p-" + row, "title": "Now", "startMs": ms - 600000, "endMs": ms + 1200000, "flags": [] }) } function adjacentProgramme() { return ({}) } }',
                  testCase)
        const start = Math.floor(anchorMs / (30 * 60 * 1000)) * (30 * 60 * 1000)
        for (let i = 0; i < entries.length; ++i) {
            model.append({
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
                property var channels
                property var guide
                property bool loading: false
                property bool favoritesOnly: false
                property bool loadFailed: false
                property string loadError: ""
                property real guideEndMs: 0
                property int refreshCalls: 0
                function refresh() { ++refreshCalls }
                function playChannel(row) {}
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
        verify(!empty.visible)
        tryVerify(() => retry.activeFocus)
        const before = liveTv.refreshCalls
        page.activate()
        compare(liveTv.refreshCalls, before + 1)
    }
}
