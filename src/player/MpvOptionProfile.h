#pragma once

#include "../media/MediaTypes.h"
#include "../platform/MpvConfigPolicy.h"

#include <QByteArray>
#include <QSizeF>
#include <QString>
#include <QStringList>

#include <vector>

struct mpv_handle;

namespace Spool {

struct MpvOption {
    QByteArray name;
    QByteArray value;
    bool operator==(const MpvOption&) const = default;
};

struct SubtitleTextStyle {
    static constexpr int fontSize = 55;
    QByteArray fontFamily;
    QByteArray textColor;
    QByteArray outlineColor;
    QByteArray backColor;
    double outlineSize;
    int shadowOffset;
    int scalePercent;
    int verticalPosition;
    int textMargin;
    bool backgroundBox;
};

// What the window asks of the subtitles, in steps of a percent: dragging it must
// not send mpv new options for every pixel.
struct SubtitleViewport {
    SubtitleViewport() = default;
    SubtitleViewport(int width, int height, int bottomClearance, double aspect = 0, int panelWidth = 0,
        QSize backButton = {}, bool underMenu = false);

    int textScale = 100;
    int lowestPosition = 100; // the sub-pos just above the controls
    double bar = 0; // above and below the picture, exact enough to stand text against it
    double pillar = 0; // left and right of it
    int panel = 0;
    QSizeF back;
    bool menu = false; // over more than half of the window, and never over the text
    bool dual = false;

    bool operator==(const SubtitleViewport&) const = default;
};

class MpvOptionProfile final {
public:
    enum class Platform {
        Desktop,
        Android,
        WebOS,
    };

    // How much work libplacebo is asked to do per frame. Until this existed
    // the GPU path ran at libplacebo's own defaults everywhere, which a
    // desktop absorbs and a television box does not.
    enum class RenderQuality {
        Maximum,
        High,
        Balanced,
        Fast,
    };

    struct NetworkProfile {
        int ringBytes;
        int rangeBytes;
        // libcurl receive buffer per transfer; each active request holds one.
        int readBytes;
        // Ceiling for measured long-path needs, inside the shared allowance.
        qint64 maxRangeGrantBytes;
    };

    struct StreamingOptions {
        bool enabled = true;
        int maxRequests = 32;
        int fixedRequests = 0;
        bool explore = true;
        bool manualMemory = false;
        qint64 maxExtraBytes = 0;
        int httpMode = 0;
    };

    static NetworkProfile networkProfile(Platform platform);
    // Queued behind what was asked before; the GUI thread never waits for mpv.
    // The player logs what mpv refuses.
    static constexpr quint64 QueuedSetReply = 0x7173000000000000ULL;
    static bool queueProperty(mpv_handle *handle, const char *name, const QByteArray& value);
    static bool applyRequestHeaders(mpv_handle *handle, QByteArray headers, bool async = false);
    static QByteArray renderQualityName(RenderQuality quality);
    static RenderQuality renderQualityFromName(const QString& name);
    static std::vector<MpvOption> renderQualityOptions(RenderQuality quality);
    static bool isHdrPlayback(const QList<MediaStreamInfo>& streams);
    static bool isHdrTransfer(const QByteArray& transfer);
    static bool isHdrOutput(bool starfishOutput, bool hdrInput, const QByteArray& targetTransfer);
    static QByteArray preloadedSubtitleStreams(const PlaybackSession& session, const QString& preferredLanguage);
    struct Levelling {
        enum Source { Off, Server, Tags } source = Off;
        double gainDb = 0;
        bool album = false;
        QByteArray options() const;
    };
    static Levelling levelling(bool enabled, bool audio, bool albumInOrder, const Loudness& levels);
    static void guardReplayGain(mpv_handle *handle);
    static bool onlyVideoInFolder(const QString& path);
    static bool forcesHls(const PlaybackSession& session);
    static bool starfishCachePause(const PlaybackSession& session, bool starfishVideo);
    static QByteArray loadFileOptions(const PlaybackSession& session, bool starfishVideo = false);
    static bool needsVideoSurface(const PlaybackSession& session);
    static bool useWebOSSoftwareVideo(const PlaybackSession& session);

    static QByteArray certificateBundle(const QStringList& candidates);
    static QByteArray systemCertificateBundle();
    static QByteArray inputKey(int key, int modifiers, const QString& text);
    static constexpr bool fixedStereoOutput(Platform platform)
    {
        return platform == Platform::WebOS;
    }
    static QByteArray audioFilter(const QByteArray& chain, bool passthroughEnabled);
    static constexpr const char *audioFilterLabel = "@spool-night-mode";

    static std::vector<MpvOption> preInitializeOptions(const MpvConfigPolicy& policy);
    static std::vector<MpvOption> applicationOptions(Platform platform, bool needsVideoSurface,
        const QString& audioOutputMode, const QByteArray& logPath, const StreamingOptions& streaming,
        const QByteArray& demuxerMaxBytes = QByteArrayLiteral("64M"),
        const QByteArray& demuxerMaxBackBytes = QByteArrayLiteral("32M"), bool embeddedVideo = false,
        const QByteArray& shaderCachePath = {}, const QByteArray& certificateBundlePath = {},
        RenderQuality quality = RenderQuality::Balanced, int alsaBufferMs = 40);
    static std::vector<MpvOption> pictureOptions(const QString& mode);
    static SubtitleTextStyle subtitleTextStyle(const SubtitlePreferences& preferences, bool hdrPlayback = false);
    // The setting that goes by what the file marks.
    static bool choosesMarkedSubtitles(const SubtitlePreferences& preferences);
    // What depends on the window and on a second subtitle.
    static std::vector<MpvOption> subtitleLayout(
        const SubtitlePreferences& preferences, bool hdrPlayback, const SubtitleViewport& viewport);
    static bool supportsBitmapRelease();
    static std::vector<MpvOption> subtitleOptions(const SubtitlePreferences& preferences, bool subtitlesEnabled,
        bool hdrPlayback = false, bool dual = false, SubtitleViewport viewport = {});
};

} // namespace Spool
