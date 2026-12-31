import QtQuick
import QtTest
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule
import "SurfaceTestUtils.js" as Utils

TestCase {
    id: testCase
    name: "MediaInfoOverlay"
    width: 1280
    height: 900
    visible: true
    when: windowShown
    property var overlay
    Item {
        id: returnFocus
    }
    QtObject {
        id: content
        property var detailItem: ({})
        signal detailRequested(string item)
        function loadItemDetail(item) {
            detailRequested(item)
        }
    }
    Shell.KeyRouter {
        id: router
        activeTarget: testCase.overlay
    }
    Component {
        id: overlayComponent
        Shell.MediaInfoOverlay {
            visible: false
            onClosed: {
                visible = false
                returnFocus.forceActiveFocus()
            }
        }
    }
    SignalSpy {
        id: closedSpy
        signalName: "closed"
    }
    SignalSpy {
        id: detailSpy
        target: content
        signalName: "detailRequested"
    }

    function initTestCase() {
        SurfaceFixture.install("Content", content)
    }
    function init() {
        ThemeModule.Metrics.keyboardFocusActive = true
        ThemeModule.Theme.reducedMotion = true
        content.detailItem = {}
        closedSpy.clear()
        detailSpy.clear()
        overlay = createTemporaryObject(overlayComponent, testCase, {
                                            item: {
                                                movieId: "fixture-film",
                                                itemType: "Movie",
                                                title: "Fixture film",
                                                year: 2026
                                            }
                                        })
        verify(overlay)
        closedSpy.target = overlay
        overlay.visible = true
        tryCompare(detailSpy, "count", 1)
        compare(detailSpy.signalArguments[0][0], "fixture-film")
        tryVerify(() => overlay.activeFocus)
    }
    function sourceFixture() {
        return {
            name: "Original source",
            container: "mkv",
            protocol: "File",
            size: 2147483648,
            bitRate: 24000000,
            runtimeTicks: 54000000000,
            videoType: "VideoFile",
            path: "fixture/movie.mkv",
            streams: [
                {
                    type: "Video",
                    displayTitle: "4K HDR video",
                    index: 0,
                    codec: "hevc",
                    profile: "Main 10",
                    width: 3840,
                    height: 2160,
                    frameRate: 23.976,
                    bitDepth: 10,
                    videoRange: "HDR10",
                    pixelFormat: "yuv420p10le",
                    bitRate: 20000000,
                    isDefault: true
                },
                {
                    type: "Audio",
                    displayTitle: "Surround audio",
                    index: 1,
                    codec: "eac3",
                    channels: 6,
                    sampleRate: 48000,
                    language: "eng",
                    title: "Original mix",
                    bitRate: 640000,
                    isDefault: true
                },
                {
                    type: "Subtitle",
                    displayTitle: "Forced subtitles",
                    index: 2,
                    codec: "srt",
                    language: "eng",
                    isForced: true,
                    isExternal: true
                }
            ]
        }
    }
    function publish(source) {
        content.detailItem = {
            movieId: "fixture-film",
            mediaSources: [source]
        }
        tryCompare(overlay, "sources", content.detailItem.mediaSources)
        tryVerify(() => Utils.text(overlay, source.name) !== null)
    }

    function test_sourceAndStreamMetadataRendering() {
        const source = sourceFixture()
        publish(source)
        for (const value of ["Fixture film", "Original source", "Container", "MKV", "2.0 GB", "24 Mbps", "1 h 30 min",
                             "4K HDR video", "Surround audio", "Forced subtitles"])
            verify(Utils.text(overlay, value), "Rendered metadata: " + value)
        const video = "HEVC / Main 10 · 3840x2160 · 23.976 fps · 10-bit · HDR10 · yuv420p10le · 20 Mbps"
        const audio = "EAC3 · 6 channels · 48 kHz · eng · Original mix · 640 kbps"
        verify(Utils.text(overlay, video))
        verify(Utils.text(overlay, audio))
        verify(Utils.text(overlay, "Stream 0 · Default"))
        verify(Utils.text(overlay, "Stream 2 · Forced · External"))
    }

    function test_emptyAndUnrelatedDetailsNeverShowStaleStreams() {
        verify(Utils.text(overlay, "No media source data"))
        content.detailItem = {
            movieId: "different-film",
            mediaSources: [sourceFixture()]
        }
        compare(overlay.sources.length, 0)
        verify(!Utils.text(overlay, "Original source"))
        verify(Utils.text(overlay, "No media source data"))
        publish(sourceFixture())
        verify(!Utils.text(overlay, "No media source data"))
    }

    function test_longTitleAndValueWrapWithinPanel() {
        overlay.item = {
            movieId: "fixture-film",
            title: "A very long title with enough words to wrap across the narrow media information panel and stay readable"
        }
        testCase.width = 640
        testCase.height = 480
        const source = sourceFixture()
        source.path = "A long folder name with spaces/".repeat(12) + "film.mkv"
        publish(source)
        tryVerify(() => {
            const title = Utils.text(overlay, overlay.item.title)
            const path = Utils.text(overlay, source.path)
            return title && path && title.lineCount > 1 && path.lineCount > 1
        })
        for (const value of [overlay.item.title, source.path]) {
            const text = Utils.text(overlay, value)
            compare(text.wrapMode, Text.Wrap)
            compare(text.maximumLineCount, 2)
            verify(text.width > 0 && text.width < testCase.width)
            verify(text.height <= text.font.pixelSize * 3)
        }
        const scroll = findChild(overlay, "mediaInfoScrollView")
        tryVerify(() => scroll.contentHeight > scroll.height)
        overlay.routeKey(Qt.Key_End, "press", false)
        compare(scroll.contentY, scroll.originY + scroll.contentHeight - scroll.height)
        overlay.routeKey(Qt.Key_Home, "press", false)
        compare(scroll.contentY, scroll.originY)
    }
    function cleanup() {
        testCase.width = 1280
        testCase.height = 900
    }

    function test_dismissAndFocusReturn_data() {
        return [
                    {
                        tag: "escape",
                        key: Qt.Key_Escape
                    },
                    {
                        tag: "remote-back",
                        key: Qt.Key_Back
                    },
                    {
                        tag: "info-toggle",
                        key: Qt.Key_I
                    },
                    {
                        tag: "activate-close",
                        key: Qt.Key_Return
                    }
                ]
    }
    function test_dismissAndFocusReturn(data) {
        // Use the production router: Back belongs to the shell while I and
        // scrolling belong to the overlay's routeKey contract.
        router.dispatch({
                            key: data.key,
                            modifiers: 0,
                            isAutoRepeat: false,
                            text: "",
                            accepted: false
                        }, "press")
        router.dispatch({
                            key: data.key,
                            modifiers: 0,
                            isAutoRepeat: false,
                            text: "",
                            accepted: false
                        }, "release")
        compare(closedSpy.count, 1)
        verify(!overlay.visible)
        verify(returnFocus.activeFocus)
    }

    function test_multiEpisodeRangeCode() {
        const rangedOverlay = createTemporaryObject(overlayComponent, testCase, {
                                                        item: {
                                                            movieId: "ep-1-2",
                                                            itemType: "Episode",
                                                            title: "Part One / Part Two",
                                                            seasonNumber: 1,
                                                            episodeNumber: 1,
                                                            episodeNumberEnd: 2
                                                        }
                                                    })
        verify(rangedOverlay)
        compare(rangedOverlay.episodeCode(), "S01E01–E02")
        compare(rangedOverlay.titleMetadata(), "S01E01–E02")

        const fallbackOverlay = createTemporaryObject(overlayComponent, testCase, {
                                                          item: {
                                                              movieId: "ep-3-4",
                                                              itemType: "Episode",
                                                              title: "Finale",
                                                              subtitle: "S02E03–E04"
                                                          }
                                                      })
        verify(fallbackOverlay)
        compare(fallbackOverlay.episodeCode(), "S02E03–E04")
    }

    function test_streamSummaryNeverRepeatsHeading() {
        const source = {
            name: "4K HDR10 Remux",
            container: "mkv",
            streams: [
                {
                    type: "Video",
                    displayTitle: "4K HEVC HDR10",
                    title: "4K HEVC HDR10",
                    index: 0,
                    codec: "hevc",
                    width: 3840,
                    height: 2160,
                    frameRate: 23.976,
                    videoRange: "HDR",
                    bitRate: 22000000,
                    isDefault: true
                },
                {
                    type: "Audio",
                    displayTitle: "English - Dolby Digital+ 5.1",
                    title: "English - Dolby Digital+ 5.1",
                    index: 1,
                    codec: "eac3",
                    channels: 6,
                    language: "eng",
                    bitRate: 640000,
                    isDefault: true
                },
                {
                    type: "Subtitle",
                    displayTitle: "English (SDH)",
                    title: "English (SDH)",
                    index: 2,
                    codec: "subrip",
                    language: "eng",
                    isDefault: true
                }
            ]
        }
        publish(source)
        for (const stream of source.streams) {
            const heading = overlay.streamHeading(stream)
            const summary = overlay.streamSummary(stream)
            verify(summary.indexOf(heading) === -1, "summary '" + summary + "' must not repeat heading '" + heading
                   + "'")
            verify(Utils.text(overlay, heading))
            verify(Utils.text(overlay, summary))
        }
        compare(overlay.streamSummary(source.streams[0]), "HEVC · 3840x2160 · 23.976 fps · HDR · 22 Mbps")
        compare(overlay.streamSummary(source.streams[1]), "EAC3 · 6 channels · eng · 640 kbps")
        compare(overlay.streamSummary(source.streams[2]), "SUBRIP · eng")
    }
}
