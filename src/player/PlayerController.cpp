#include "PlayerController.h"
#include "../app/TrickplayService.h"

#include "../common/AsyncTask.h"
#include "../common/DriveTask.h"
#include "../common/HomeNetwork.h"
#include "../common/TlsTrust.h"
#include "../common/TrimHeap.h"
#include "../diagnostics/Diagnostics.h"
#include "../media/MediaTypes.h"
#include "../platform/MpvConfigPolicy.h"
#include "../platform/NativeAppWindow.h"
#include "../platform/PlatformPaths.h"
#include "../platform/PlatformPerformanceSampler.h"
#include "../platform/PlatformPlaybackSurface.h"
#include "../platform/PlatformSystemProbes.h"
#include "../provider/PlaybackSource.h"
#include "MpvOptionProfile.h"
#include "MpvPath.h"
#include "MpvTransport.h"
#include "MpvVideoItem.h"
#include "PlaybackFailurePolicy.h"
#include "PlaybackTrackParser.h"

extern "C" {
#include <mpv/client.h>
}

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QMetaObject>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QScopeGuard>
#include <QSet>
#include <QStandardPaths>
#include <QThread>
#include <QThreadPool>
#include <QUrl>
#include <QtGlobal>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <utility>

#ifdef Q_OS_ANDROID
#include <unistd.h>
#endif

namespace Spool {

namespace {

    // The webOS playback trace uses informational Starfish milestones.
    QByteArray defaultMpvLogLevel()
    {
#ifdef SPOOL_WEBOS
        constexpr auto defaultLevel = "info";
#else
        constexpr auto defaultLevel = "warn";
#endif
        static const QByteArray level = qEnvironmentVariableIsSet("SPOOL_MPV_LOG_LEVEL")
            ? qgetenv("SPOOL_MPV_LOG_LEVEL")
            : QByteArray(defaultLevel);
        return level;
    }

    constexpr int kPlayingReportMs = 5000;
    // A paused player keeps reporting, as first-party clients do: Jellyfin
    // ends a paused transcode after 60 s without word and the session after
    // five minutes.
    constexpr int kPausedReportMs = 10000;
    // A pause lands a little after it was asked for. Positions this close are
    // the same pause.
    constexpr double kSamePauseSeconds = 0.5;
    constexpr qint64 kStallMemoryMs = 120'000;
    // Counted rather than timed, so that an app that was itself frozen meanwhile
    // hears mpv's answer first.
    constexpr int kAliveMs = 2000;
    constexpr int kAliveMisses = 15;
    // Servers close an idle connection after a minute or so, some much sooner.
    constexpr int kMediaConnectionFreshMs = 30000;
    // Past the five seconds mpv itself gives a plain file.
    constexpr int kOpeningRefusalMs = 6000;

    bool isHttpUrl(const QString& url)
    {
        return url.startsWith(QLatin1String("http://"), Qt::CaseInsensitive)
            || url.startsWith(QLatin1String("https://"), Qt::CaseInsensitive);
    }

    int mpvLogLevelRank(const QByteArray& level)
    {
        struct Entry {
            const char *name;
            int rank;
        };
        static constexpr Entry kLevels[] = {
            { "no", MPV_LOG_LEVEL_NONE },
            { "fatal", MPV_LOG_LEVEL_FATAL },
            { "error", MPV_LOG_LEVEL_ERROR },
            { "warn", MPV_LOG_LEVEL_WARN },
            { "info", MPV_LOG_LEVEL_INFO },
            { "v", MPV_LOG_LEVEL_V },
            { "debug", MPV_LOG_LEVEL_DEBUG },
            { "trace", MPV_LOG_LEVEL_TRACE },
        };
        for (const Entry& entry : kLevels) {
            if (level == entry.name)
                return entry.rank;
        }
        return MPV_LOG_LEVEL_WARN;
    }

    const char *mpvLogSubscriptionLevel(const QByteArray& level)
    {
        // Curl reports the server's status in retry warnings. Playback recovery
        // needs it even when the viewer suppresses logging.
        return mpvLogLevelRank(level) < MPV_LOG_LEVEL_WARN ? "warn" : level.constData();
    }

    constexpr uint64_t kTimePosRefreshReply = 0x6a66000000000000ULL;
    constexpr uint64_t kInitialTrackListReply = 0x747261636b730001ULL;
    constexpr uint64_t kInitialSubtitleAddReply = 0x747261636b730002ULL;
    constexpr uint64_t kNetworkMetricsReply = 0x6375726c73746174ULL;

    constexpr uint64_t kTransportConfigureReply = 0x7463000000000000ULL;
    constexpr uint64_t kTransportLoadReply = 0x746c000000000000ULL;

} // namespace

namespace MpvTransport {

    // The acknowledgement, not submission order, authorizes the pending load.
    int configure(mpv_handle *handle, const PlaybackSession& session, const MpvOptionProfile::StreamingOptions& options,
        const QUrl& origin, const QVariantList& samples, qint64 epoch, uint64_t replyId,
        decltype(&mpv_set_property_async) writeProperty)
    {
        char *keys[24];
        mpv_node values[24] {};
        int count = 0;
        const auto integer = [&](const char *key, qint64 value) {
            keys[count] = const_cast<char *>(key);
            values[count].format = MPV_FORMAT_INT64;
            values[count++].u.int64 = value;
        };
        const auto number = [&](const char *key, double value) {
            keys[count] = const_cast<char *>(key);
            values[count].format = MPV_FORMAT_DOUBLE;
            values[count++].u.double_ = value;
        };
        integer("format", 2);
        integer("op", 0);
        integer("playback-epoch", epoch);
        integer("max-requests", options.maxRequests);
        integer("fixed-requests", options.fixedRequests);
        integer("http-mode", options.httpMode);
        keys[count] = const_cast<char *>("explore");
        values[count].format = MPV_FORMAT_FLAG;
        values[count++].u.flag = options.explore;
        QUrl canonicalOrigin;
        canonicalOrigin.setScheme(origin.scheme());
        canonicalOrigin.setHost(origin.host());
        canonicalOrigin.setPort(origin.port());
        const QByteArray originBytes = canonicalOrigin.toEncoded();
        if (!originBytes.isEmpty()) {
            keys[count] = const_cast<char *>("primary-origin");
            values[count].format = MPV_FORMAT_STRING;
            values[count++].u.string = const_cast<char *>(originBytes.constData());
        }
        // The property call copies the complete node synchronously before returning.
        const char *priorFields[] = { "requests", "http-version", "range-bytes", "ordered-bytes-per-second", "ttfb-ms",
            "updated-at-ms", "source", "samples", "demand-bps", "winner", "path-rtt-ms" };
        constexpr int fieldCount = std::size(priorFields);
        struct Prior {
            char *keys[fieldCount];
            mpv_node values[fieldCount] {};
            mpv_node_list list {};
        };
        std::array<Prior, 64> priors {};
        std::array<mpv_node, 64> rows {};
        int priorCount = 0;
        for (const auto& entry : samples) {
            if (priorCount == 64)
                break;
            const auto sample = entry.toMap();
            if (sample.value(QStringLiteral("source")).toInt() != 2
                || (!sample.value(QStringLiteral("winner")).toInt()
                    && !(sample.value(QStringLiteral("path-rtt-ms")).toDouble() > 0)))
                continue;
            auto& prior = priors[priorCount];
            for (int field = 0; field < fieldCount; ++field) {
                prior.keys[field] = const_cast<char *>(priorFields[field]);
                const auto value = sample.value(QString::fromLatin1(priorFields[field]));
                const bool real = field == 4 || field == 10;
                prior.values[field].format = real ? MPV_FORMAT_DOUBLE : MPV_FORMAT_INT64;
                if (real)
                    prior.values[field].u.double_ = value.toDouble();
                else
                    prior.values[field].u.int64 = value.toLongLong();
            }
            prior.list = { fieldCount, prior.values, prior.keys };
            rows[priorCount].format = MPV_FORMAT_NODE_MAP;
            rows[priorCount++].u.list = &prior.list;
        }
        mpv_node_list priorList { priorCount, rows.data(), nullptr };
        keys[count] = const_cast<char *>("transport-samples");
        values[count].format = MPV_FORMAT_NODE_ARRAY;
        values[count++].u.list = &priorList;
        if (session.sourceBitrate > 0)
            number("source-bitrate", static_cast<double>(session.sourceBitrate));
        // A catalogue runtime may describe a different cut. Send only an
        // opening estimate so mpv can replace it with the file's own rate.
        const bool estimated = session.openingBitrate > 0 && !session.deliveryBitrate;
        if (estimated || session.deliveryBitrate > 0)
            number(
                "delivery-bitrate", static_cast<double>(estimated ? session.openingBitrate : session.deliveryBitrate));
        if (session.sourceSizeBytes > 0)
            integer("source-size-bytes", session.sourceSizeBytes);
        if (!estimated && session.deliverySizeBytes > 0)
            integer("delivery-size-bytes", session.deliverySizeBytes);
        if (session.sourceRuntimeTicks > 0)
            number("source-duration-seconds", session.sourceRuntimeTicks / 1e7);
        if (!estimated && session.deliveryRuntimeTicks > 0)
            number("delivery-duration-seconds", session.deliveryRuntimeTicks / 1e7);
        if (!estimated) {
            keys[count] = const_cast<char *>("direct-file");
            values[count].format = MPV_FORMAT_FLAG;
            values[count++].u.flag = session.playMethod.compare(QStringLiteral("DirectPlay"), Qt::CaseInsensitive) == 0;
        }
        mpv_node_list list { count, values, keys };
        mpv_node control {};
        control.format = MPV_FORMAT_NODE_MAP;
        control.u.list = &list;
        return writeProperty(handle, replyId, "curl-transport-control", MPV_FORMAT_NODE, &control);
    }

} // namespace MpvTransport

namespace {

    constexpr uint64_t kCacheSpeedReply = 0x6375726c73706565ULL;
    constexpr uint64_t kPauseSetReply = 0x7073000000000000ULL;
    constexpr uint64_t kPauseReadReply = 0x7072000000000000ULL;
    constexpr uint64_t kInitialPauseReply = 0x7069000000000000ULL;
    constexpr uint64_t kDemuxerCacheReply = 0x6463000000000000ULL;
    constexpr uint64_t kDemuxerUsageReply = 0x6475000000000000ULL;
    constexpr uint64_t kColorDiagnosticReply = 0x636f000000000000ULL;
    constexpr uint64_t kFullscreenSetReply = 0x6673000000000000ULL;
    constexpr uint64_t kSeekReply = 0x736b000000000000ULL;
    constexpr uint64_t kQueuedSetReply = MpvOptionProfile::QueuedSetReply;
    constexpr uint64_t kAudioFilterReply = 0x6166000000000000ULL;
    constexpr uint64_t kAudioDriversReply = 0x616f000000000000ULL;
    constexpr uint64_t kAudioTrackReply = 0x6174000000000000ULL;
    constexpr uint64_t kSpeedReply = 0x7370000000000000ULL;
    constexpr uint64_t kSubtitleLayoutReply = 0x736c000000000000ULL;
    constexpr uint64_t kStatsPageReply = 0x7374000000000000ULL;
    constexpr uint64_t kCatchUpReply = 0x6c61000000000000ULL;
    constexpr uint64_t kPlaylistEditReply = 0x7065000000000000ULL;
    constexpr uint64_t kPlaylistReply = 0x706c000000000000ULL;
    constexpr uint64_t kVolumeSetReply = 0x766f000000000000ULL;
    constexpr uint64_t kTrackSetReply = 0x7473000000000000ULL;
    constexpr uint64_t kFullscreenObservation = 0x666f000000000000ULL;
    constexpr uint64_t kOutputDiagnosticObservation = 0x6f64000000000000ULL;
    constexpr uint64_t kPictureReply = 0x7063000000000000ULL;
    constexpr uint64_t kMpvReplyKindMask = 0xffff000000000000ULL;
    constexpr uint64_t kMpvReplySerialMask = ~kMpvReplyKindMask;

    // Any header may be what a server knows the viewer by, and mpv prints them all.
    QByteArray withoutHeaders(QByteArray text, const QByteArray& headers)
    {
        // As an option they are printed escaped, so all of them go.
        if (const qsizetype option = text.indexOf("http-header-fields"); option >= 0)
            return text.first(option) + "http-header-fields=<redacted:credential>";
        if (const qsizetype option = text.indexOf("http-proxy"); option >= 0)
            return text.first(option) + "http-proxy=<redacted:credential>";
        for (const QByteArray& header : headers.split('\n')) {
            if (!header.trimmed().isEmpty())
                text.replace(header.trimmed(), "<redacted:credential>");
        }
        return text;
    }

    QList<QPointF> seekableRanges(const mpv_node_list& list)
    {
        QList<QPointF> ranges;
        for (int i = 0; i < list.num; ++i) {
            const auto& entry = list.values[i];
            if (entry.format != MPV_FORMAT_NODE_MAP || !entry.u.list)
                continue;
            std::optional<double> start, end;
            for (int field = 0; field < entry.u.list->num; ++field) {
                const auto& value = entry.u.list->values[field];
                if (value.format != MPV_FORMAT_DOUBLE || !std::isfinite(value.u.double_))
                    continue;
                const auto key = QLatin1String(entry.u.list->keys[field]);
                if (key == "start")
                    start = value.u.double_;
                else if (key == "end")
                    end = value.u.double_;
            }
            if (start && end && *end > *start)
                ranges.emplaceBack(*start, *end);
        }
        return ranges;
    }

    QVariantList localPlaylistRows(const mpv_node& node)
    {
        QVariantList entries;
        if (node.format != MPV_FORMAT_NODE_ARRAY || !node.u.list)
            return entries;
        for (int index = 0; index < node.u.list->num; ++index) {
            const mpv_node& entry = node.u.list->values[index];
            if (entry.format != MPV_FORMAT_NODE_MAP || !entry.u.list)
                continue;
            QVariantMap row;
            for (int field = 0; field < entry.u.list->num; ++field) {
                const QString key = QString::fromUtf8(entry.u.list->keys[field]);
                const mpv_node& value = entry.u.list->values[field];
                if (key == QStringLiteral("id") && value.format == MPV_FORMAT_INT64)
                    row.insert(key, QString::number(value.u.int64));
                else if (key == QStringLiteral("playlist-path") && value.format == MPV_FORMAT_STRING)
                    row.insert(key, true);
                else if ((key == QStringLiteral("filename") || key == QStringLiteral("title"))
                    && value.format == MPV_FORMAT_STRING)
                    row.insert(key, QString::fromUtf8(value.u.string));
            }
            entries.append(row);
        }
        return entries;
    }

    const char *endFileReasonName(int reason)
    {
        switch (reason) {
        case MPV_END_FILE_REASON_EOF:
            return "eof";
        case MPV_END_FILE_REASON_STOP:
            return "stop";
        case MPV_END_FILE_REASON_QUIT:
            return "quit";
        case MPV_END_FILE_REASON_ERROR:
            return "error";
        case MPV_END_FILE_REASON_REDIRECT:
            return "redirect";
        default:
            return "unknown";
        }
    }

    QByteArray mpvShaderCachePath()
    {
        const QString cacheDirectory = QDir(startupCacheRoot({})).filePath(QStringLiteral("mpv-shaders"));
        return cacheDirectory.toUtf8();
    }

    bool setOption(mpv_handle *handle, const char *name, const char *value)
    {
        const int error = mpv_set_option_string(handle, name, value);
        if (error >= 0 || error == MPV_ERROR_OPTION_NOT_FOUND)
            return true;
        qWarning() << "player: failed to set mpv option" << name << "=" << value << mpv_error_string(error);
        return false;
    }

    bool applyOptions(mpv_handle *handle, const std::vector<MpvOption>& options)
    {
        bool ok = true;
        for (const MpvOption& option : options)
            ok &= setOption(handle, option.name.constData(), option.value.constData());
        return ok;
    }
    void destroyMpvOffThread(mpv_handle *handle)
    {
        if (handle)
            MpvCore::own(handle);
    }
    bool setMpvProperty(mpv_handle *handle, const char *name, const char *value)
    {
        const int error = mpv_set_property_string(handle, name, value);
        return error >= 0 || error == MPV_ERROR_OPTION_NOT_FOUND;
    }

    // Only where the core has not been handed over yet, or on a thread that may wait.
    QByteArray mpvString(mpv_handle *handle, const char *name)
    {
        char *value = mpv_get_property_string(handle, name);
        const QByteArray copy(value);
        mpv_free(value);
        return copy;
    }

    constexpr auto setAsyncMpvProperty = &MpvOptionProfile::queueProperty;

    bool setAsyncMpvDoubleProperty(mpv_handle *handle, const char *name, double value)
    {
        const int error = mpv_set_property_async(handle, kQueuedSetReply, name, MPV_FORMAT_DOUBLE, &value);
        if (error >= 0)
            return true;
        qWarning() << "player: failed to queue mpv double property" << name << "=" << value << mpv_error_string(error);
        return false;
    }

    bool applyAsyncOptions(mpv_handle *handle, const std::vector<MpvOption>& options)
    {
        bool ok = true;
        for (const MpvOption& option : options) {
            ok = setAsyncMpvProperty(handle, option.name.constData(), option.value) && ok;
        }
        return ok;
    }

    QByteArray mpvBool(bool value)
    {
        return value ? QByteArrayLiteral("yes") : QByteArrayLiteral("no");
    }

    // Deliberate diagnostic schema: neither new numeric fields nor arbitrary
    // strings from a future mpv build may silently enter CLI/support reports.
    bool networkMetricKeyAllowed(const QString& key)
    {
        static const QSet<QString> keys { QStringLiteral("active-requests"), QStringLiteral("peak-active-requests"),
            QStringLiteral("active-streams"), QStringLiteral("peak-active-streams"),
            QStringLiteral("requests-per-stream"), QStringLiteral("range-bytes"), QStringLiteral("ring-bytes"),
            QStringLiteral("started-requests"), QStringLiteral("finished-requests"), QStringLiteral("failed-requests"),
            QStringLiteral("retry-attempts"), QStringLiteral("received-bytes"),
            QStringLiteral("ordered-available-bytes"), QStringLiteral("consumer-delivered-bytes"),
            QStringLiteral("readable-bytes"), QStringLiteral("retained-bytes"), QStringLiteral("reorder-bytes"),
            QStringLiteral("prefix-publication-available"), QStringLiteral("copy-in-bytes"),
            QStringLiteral("copy-out-bytes"), QStringLiteral("reorder-copy-bytes"), QStringLiteral("body-callbacks"),
            QStringLiteral("worker-iterations"), QStringLiteral("coalesced-wakeups"),
            QStringLiteral("head-of-line-events"), QStringLiteral("reorder-wait-seconds"),
            QStringLiteral("oldest-gap-seconds"), QStringLiteral("perform-wall-seconds"),
            QStringLiteral("dispatch-wall-seconds"), QStringLiteral("poll-wall-seconds"),
            QStringLiteral("callback-time-included"), QStringLiteral("snapshot-truncated"),
            QStringLiteral("average-received-bytes-per-second"), QStringLiteral("peak-received-bytes-per-second"),
            QStringLiteral("current-received-bytes-per-second"), QStringLiteral("elapsed-seconds"),
            QStringLiteral("curl-thread-cpu-seconds"), QStringLiteral("curl-thread-wall-seconds"),
            QStringLiteral("consumer-thread-cpu-seconds"), QStringLiteral("consumer-thread-cpu-available"),
            QStringLiteral("curl-thread-cpu-available"), QStringLiteral("ring-wait-seconds"),
            QStringLiteral("consumer-wait-seconds"), QStringLiteral("head-of-line-seconds"),
            QStringLiteral("peak-reorder-bytes"), QStringLiteral("physical-connections"),
            QStringLiteral("streams-per-connection"), QStringLiteral("recent-scheduling-lateness-ms"),
            QStringLiteral("peak-scheduling-lateness-ms"), QStringLiteral("open-sockets"),
            QStringLiteral("scheduling-lateness-p50-ms"), QStringLiteral("scheduling-lateness-p99-ms"),
            QStringLiteral("scheduling-lateness-available"), QStringLiteral("sockets-opened"),
            QStringLiteral("tcp-rtt-min-ms"), QStringLiteral("tcp-rtt-max-ms"),
            QStringLiteral("max-socket-receive-buffer-bytes"), QStringLiteral("host-rmem-max-bytes"),
            QStringLiteral("host-receive-autotune-max-bytes"), QStringLiteral("hw-aes"),
            QStringLiteral("playback-epoch"), QStringLiteral("stale-controls"), QStringLiteral("rejected-controls"),
            QStringLiteral("background-network"), QStringLiteral("declared-bits-per-second"),
            QStringLiteral("playback-state-updates"), QStringLiteral("playback-buffer-seconds"),
            QStringLiteral("playback-demand-bits-per-second"), QStringLiteral("playback-user-paused"),
            QStringLiteral("selected-requests"), QStringLiteral("ttfb-ms"), QStringLiteral("capacity-bytes-per-second"),
            QStringLiteral("capacity-samples"), QStringLiteral("stream-id"), QStringLiteral("lane-samples"),
            QStringLiteral("concurrency-samples"), QStringLiteral("streams"), QStringLiteral("connections"),
            QStringLiteral("protocol-samples"), QStringLiteral("connection-id"), QStringLiteral("socket-generation"),
            QStringLiteral("http-version"), QStringLiteral("transport"), QStringLiteral("socket-receive-buffer-bytes"),
            QStringLiteral("socket-receive-buffer-available"), QStringLiteral("receive-window-bytes"),
            QStringLiteral("receive-window-available"), QStringLiteral("tcp-rtt-ms"), QStringLiteral("unread-bytes"),
            QStringLiteral("tcp-bytes-received"), QStringLiteral("tcp-out-of-order-packets"),
            QStringLiteral("idle-reason"), QStringLiteral("tcp-rtt-available"),
            QStringLiteral("cpu-ns-per-ordered-byte"), QStringLiteral("lane"), QStringLiteral("active-seconds"),
            QStringLiteral("average-bytes-per-second"), QStringLiteral("current-bytes-per-second"),
            QStringLiteral("peak-bytes-per-second"), QStringLiteral("samples"), QStringLiteral("requests"),
            QStringLiteral("transport-samples"), QStringLiteral("range-bytes"), QStringLiteral("demand-bps"),
            QStringLiteral("path-rtt-ms"), QStringLiteral("winner"), QStringLiteral("ordered-bytes-per-second"),
            QStringLiteral("updated-at-ms"), QStringLiteral("source"), QStringLiteral("effective-http-version"),
            QStringLiteral("http-fallbacks"), QStringLiteral("origins"), QStringLiteral("primary-origin-match"),
            QStringLiteral("origin-id"), QStringLiteral("h2-state"), QStringLiteral("h3-state"),
            QStringLiteral("cooldown-remaining-ms"), QStringLiteral("receive-requested-bytes"),
            QStringLiteral("receive-effective-bytes"), QStringLiteral("receive-status"),
            QStringLiteral("udp-rcvbuf-requested"), QStringLiteral("udp-rcvbuf-effective"), QStringLiteral("udp-drops"),
            QStringLiteral("urgency"), QStringLiteral("state"), QStringLiteral("last-reason"),
            QStringLiteral("joint-extra-grant-bytes"), QStringLiteral("baseline-raw-bytes"),
            QStringLiteral("allocated-raw-bytes"), QStringLiteral("reserved-manual-socket-bytes"),
            QStringLiteral("desired-joint-extra-grant-bytes"), QStringLiteral("committed-joint-extra-grant-bytes"),
            QStringLiteral("competing-requests"), QStringLiteral("rescues-won"), QStringLiteral("rescues-lost"),
            QStringLiteral("requested-range-grant-bytes") };
        if (keys.contains(key))
            return true;
        constexpr QLatin1String available("-available");
        return key.endsWith(available) && keys.contains(key.chopped(available.size()));
    }

    bool solePrimaryStream(const QVariantMap& metrics)
    {
        return metrics.value(QStringLiteral("active-streams")).toInt() == 1
            && metrics.value(QStringLiteral("primary-origin-match")).toBool();
    }

    QVariant networkMetricValue(const mpv_node& node, int depth = 0)
    {
        if (depth > 4)
            return {};
        switch (node.format) {
        case MPV_FORMAT_INT64:
            return QVariant::fromValue<qint64>(node.u.int64);
        case MPV_FORMAT_DOUBLE:
            return std::isfinite(node.u.double_) ? QVariant(node.u.double_) : QVariant();
        case MPV_FORMAT_FLAG:
            return bool(node.u.flag);
        case MPV_FORMAT_NODE_MAP: {
            QVariantMap result;
            if (node.u.list) {
                for (int i = 0; i < node.u.list->num; ++i) {
                    if (!node.u.list->keys[i])
                        continue;
                    const QString key = QString::fromUtf8(node.u.list->keys[i]);
                    if (!networkMetricKeyAllowed(key))
                        continue;
                    const QVariant value = networkMetricValue(node.u.list->values[i], depth + 1);
                    if (value.isValid())
                        result.insert(key, value);
                }
            }
            return result;
        }
        case MPV_FORMAT_NODE_ARRAY: {
            QVariantList result;
            if (node.u.list) {
                const int count = std::min(node.u.list->num, 64);
                result.reserve(count);
                for (int i = 0; i < count; ++i)
                    result.append(networkMetricValue(node.u.list->values[i], depth + 1));
            }
            return result;
        }
        default:
            return {};
        }
    }

    void logMemoryStats()
    {
        const QString diagnostics = platformProcessMemoryDiagnostics();
        if (!diagnostics.isEmpty())
            qInfo().noquote() << "player: memstats" << diagnostics;
    }

    // What a waiting core can do for a play before it has the URL. It opens
    // the connection a load from this origin will find made. Then it lists
    // the audio devices: that starts each audio backend's device watcher and
    // blocks the core meanwhile, and the player asks for the list as soon as
    // it adopts the core, ahead of the load.
    void warmForPlay(mpv_handle *core, const QUrl& origin)
    {
        const QByteArray url = origin.toEncoded();
        const char *command[] = { "curl-preconnect", url.constData(), nullptr };
        mpv_command_async(core, 0, command);
        mpv_get_property_async(core, 0, "audio-device-list", MPV_FORMAT_NODE);
    }

    QVariantMap audioDevices(const mpv_node& list)
    {
        QVariantMap devices;
        if (list.format != MPV_FORMAT_NODE_ARRAY)
            return devices;
        for (int i = 0; i < list.u.list->num; ++i) {
            const auto& item = list.u.list->values[i];
            if (item.format != MPV_FORMAT_NODE_MAP)
                continue;
            QString name;
            QString description;
            for (int j = 0; j < item.u.list->num; ++j) {
                const auto& field = item.u.list->values[j];
                if (field.format != MPV_FORMAT_STRING)
                    continue;
                if (strcmp(item.u.list->keys[j], "name") == 0)
                    name = QString::fromUtf8(field.u.string);
                if (strcmp(item.u.list->keys[j], "description") == 0)
                    description = QString::fromUtf8(field.u.string);
            }
            if (!name.isEmpty() && name != QLatin1String("auto"))
                devices.insert(name, description.isEmpty() ? name : description);
        }
        return devices;
    }

    // What to call a loose file or link that came without a title. A link may
    // carry a credential in its query or its path, so only a last part that
    // reads like a file's name is shown; any other link goes by its host.
    QString looseTitle(const QUrl& url)
    {
        const QString name = url.fileName();
        const qsizetype suffix = QFileInfo(name).suffix().size();
        return url.host().isEmpty() || url.isLocalFile() || (suffix >= 2 && suffix <= 5) ? name : url.host();
    }

    // Whether a file goes by the name of an audio file. A guess until its
    // tracks are known, good enough to open the right page on.
    bool namesAudio(const QString& name)
    {
        static const QSet<QString> suffixes { QStringLiteral("aac"), QStringLiteral("ac3"), QStringLiteral("aif"),
            QStringLiteral("aiff"), QStringLiteral("alac"), QStringLiteral("ape"), QStringLiteral("dff"),
            QStringLiteral("dsf"), QStringLiteral("dts"), QStringLiteral("eac3"), QStringLiteral("flac"),
            QStringLiteral("m4a"), QStringLiteral("m4b"), QStringLiteral("mka"), QStringLiteral("mp2"),
            QStringLiteral("mp3"), QStringLiteral("oga"), QStringLiteral("ogg"), QStringLiteral("opus"),
            QStringLiteral("wav"), QStringLiteral("wma"), QStringLiteral("wv") };
        return suffixes.contains(QFileInfo(name).suffix().toLower());
    }

    // Why a loose file or link did not play. Nobody published it, so there is no
    // server to blame and no other version to suggest.
    QString localPlaybackProblem(int error, const QString& url)
    {
        switch (error) {
        case MPV_ERROR_UNKNOWN_FORMAT:
        case MPV_ERROR_NOTHING_TO_PLAY:
            return PlayerController::tr("This isn’t a video or audio file that Spool can play.");
        case MPV_ERROR_NETWORK:
        case MPV_ERROR_LOADING_FAILED:
            return url.startsWith(QLatin1String("http"), Qt::CaseInsensitive)
                ? PlayerController::tr("Spool couldn’t open that link. Check the address and your connection.")
                : PlayerController::tr("Spool couldn’t read that file.");
        default:
            return PlayerController::tr("Playback failed: %1").arg(QString::fromUtf8(mpv_error_string(error)));
        }
    }

} // namespace
// This is a value snapshot, not a worker-side view of the controller. The
// worker and its queued completion own it until initialization finishes.
struct PlayerController::MpvPreparation {
    std::vector<MpvOption> options;
    std::vector<MpvOption> runtimeOptions;
    MpvOptionProfile::Platform platform = MpvOptionProfile::Platform::Desktop;
    QByteArray logLevel;
    QString trustBundleDirectory;
    QList<QByteArray> rememberedCertificatePems;
    MpvConfigPolicy configPolicy;
    MpvOptionProfile::StreamingOptions streamingOptions;
    QByteArray shaderCachePath;
    QByteArray subtitleFontsPath;
    QString audioOutputMode;
    MpvOptionProfile::RenderQuality renderQuality = MpvOptionProfile::RenderQuality::Balanced;
    int alsaBufferMs = 40;
    bool needsVideoSurface = true;
    bool embeddedVideo = false;
    bool hardwareDecoding = true;
    bool userConfig = false;
    PreparedMpvMetadata metadata;
    std::shared_future<void> retiringCore;
    QDeadlineTimer retiringLimit;
    // Nobody wants its core any more.
    std::atomic<bool> dropped = false;
    // One more part of it is done.
    std::atomic<bool> stepped = false;
    mpv_handle *handle = nullptr;
    qint64 elapsedMs = 0;

    ~MpvPreparation()
    {
        destroyMpvOffThread(handle);
    }
};

PlayerController::PlayerController(NativeAppWindow *window, PlaybackSource *api, TlsTrustController *tlsTrust,
    const QString& subtitleFontsPath, QObject *parent)
    : QObject(parent)
    , m_window(window)
    , m_api(api)
    , m_reporter(api, this)
    , m_mpvLogLevel(defaultMpvLogLevel())
    , m_mpvLogLevelRank(mpvLogLevelRank(m_mpvLogLevel))
    , m_mpvOptionPlatform(platformMpvOptionProfile())
    , m_tlsTrust(tlsTrust)
    , m_subtitleFontsPath(subtitleFontsPath.toUtf8())
{
    if (m_window) {
        connect(m_window, &NativeAppWindow::hdrOutputChanged, this, &PlayerController::updateRenderTarget);
        connect(
            m_window, &QQuickWindow::frameSwapped, this,
            [this] {
                if (!m_firstFramePresented) {
                    m_firstFramePresented = true;
                    scheduleIdleMpvPreparation();
                }
            },
            Qt::QueuedConnection);
        connect(m_window, &QWindow::activeChanged, this, [this]() {
            if (!m_window->isActive())
                releaseMpvKeys();
        });
        connect(m_window, &NativeAppWindow::fullScreenChanged, this, [this]() {
            if (auto *handle = m_mpvLifecycle.handle())
                synchronizeWindowFullscreen(handle);
        });
        connect(m_window, &QWindow::widthChanged, this, &PlayerController::updateSubtitleViewport);
        connect(m_window, &QWindow::heightChanged, this, &PlayerController::updateSubtitleViewport);
    }
    if (m_api) {
        connect(m_api, &PlaybackSource::credentialsChanged, this, [this]() {
            m_sessionRequestHeaders.clear();
            if (m_trickplay)
                m_trickplay->clear();
            if (auto *handle = m_mpvLifecycle.handle())
                setAsyncMpvProperty(handle, "http-header-fields", "");
        });
    }
    m_idleMpvPreparationEnabled = platformIdleMpvPreparationEnabled();
    m_progressTimer.setInterval(kPlayingReportMs);
    m_playerStatsTimer.setInterval(5000);
    m_uiPositionTimer.setInterval(250);
    m_backGuardTimer.setSingleShot(true);
    m_backGuardTimer.setInterval(1500);
    m_seekWatchdogTimer.setSingleShot(true);
    m_seekWatchdogTimer.setInterval(2500);
    m_mpvTeardownTimer.setSingleShot(true);
    m_mpvTeardownTimer.setInterval(1000);
    connect(&m_mpvTeardownTimer, &QTimer::timeout, this, [this] {
        qInfo() << "player: deferred mpv teardown";
        teardownMpv(MpvCore::Retirement::TrimHeap);
    });
    m_aliveTimer.setInterval(kAliveMs);
    connect(&m_aliveTimer, &QTimer::timeout, this, &PlayerController::checkMpvAnswers);
    m_backgroundTeardownTimer.setSingleShot(true);
    m_backgroundTeardownTimer.setInterval(750);
    // A source that takes longer than this to resolve a play has more to
    // wait for than a core.
    m_unclaimedCoreTimer.setSingleShot(true);
    m_unclaimedCoreTimer.setInterval(10000);
    connect(&m_unclaimedCoreTimer, &QTimer::timeout, this, [this] {
        if (!m_mpvPreparationContinuation)
            destroyIdleMpv("the play it was built for did not start");
    });
    m_networkTimer.setInterval(1000);
    connect(&m_networkTimer, &QTimer::timeout, this, &PlayerController::updateNetworkTransport);
    connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, &PlayerController::updateBackgroundNetwork);
    connect(&m_streamingMemoryTimer, &QTimer::timeout, this, &PlayerController::sampleStreamingMemory);
    // Measure spare headroom before playback as well: the startup sample can
    // confirm an idle observation before any fixed socket profile connects.
    m_idleStreamingMemoryTimer.setInterval(5000);
    if (m_window) {
        const auto updateIdleSampling = [this] {
            if (m_memorySamplingStopped || m_sessionActive
                || QGuiApplication::applicationState() != Qt::ApplicationActive || !m_window->isVisible()
                || m_window->visibility() == QWindow::Minimized) {
                m_idleStreamingMemoryTimer.stop();
            } else if (!m_idleStreamingMemoryTimer.isActive()) {
                m_idleStreamingMemoryTimer.start();
                sampleStreamingMemory();
            }
        };
        connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, updateIdleSampling);
        connect(m_window, &QWindow::visibilityChanged, this, updateIdleSampling);
        connect(this, &PlayerController::sessionActiveChanged, this, updateIdleSampling);
        connect(&m_idleStreamingMemoryTimer, &QTimer::timeout, this, &PlayerController::sampleStreamingMemory);
        updateIdleSampling();
    }
    connect(&m_backgroundTeardownTimer, &QTimer::timeout, this, [this]() {
        if (!m_sessionActive)
            return;
        const quint64 generation = m_mpvEventGeneration;
        stopWithReason(QStringLiteral("background"));
        if (generation == m_mpvEventGeneration)
            teardownMpv(MpvCore::Retirement::TrimHeap);
    });
    // Five seconds of real playback is enough to tell a device that cannot
    // keep up from one that merely stuttered while the cache filled, and it
    // is short enough that the viewer is still watching the opening titles
    // when the answer arrives.
    m_openingTimer.setSingleShot(true);
    m_openingTimer.setInterval(5000);
    connect(&m_openingTimer, &QTimer::timeout, this, [this]() {
        if (!m_sessionActive || !playbackStarted())
            return;
        if (!positionAdvancing()) {
            m_openingTimer.start();
            return;
        }
        // A run of episodes may never return to idle. Let the new decoder
        // open and fill its buffers before taking any arena locks.
        if (std::exchange(m_trimAfterStart, false)) {
            qInfo() << "player: trimming after replacement";
            MpvCore::threads().start(trimHeap);
        }
        if (m_renderStrainReported || !m_embeddedVideoOutput || m_mediaKind != QStringLiteral("video"))
            return;
        // Counting dropped frames was not enough, and the Chromecast proved
        // it: a 4K HDR file played visibly slow, the picture dragging behind
        // the sound, while both drop counters sat at zero. With video synced
        // to audio, a renderer that cannot keep up does not drop frames -- it
        // presents them late and simply runs slow. So the question asked here
        // is whether the picture is actually arriving at the rate the file
        // says it should.
        constexpr qint64 tolerableDrops = 50;
        constexpr qint64 tolerableDelays = 50;
        constexpr double sustainedFraction = 0.85;
        const bool tooSlow
            = m_containerFps > 0.0 && m_outputFps > 0.0 && m_outputFps < m_containerFps * sustainedFraction;
        // Decoder drops are a different illness -- a stream the hardware
        // cannot decode -- and no amount of cheaper rendering helps them, so
        // they are reported but never acted on.
        const bool strained = tooSlow || m_outputDroppedFrames > tolerableDrops || m_delayedFrames > tolerableDelays;
        qInfo() << "player: opening-seconds render check output-drops=" << m_outputDroppedFrames
                << "decoder-drops=" << m_decoderDroppedFrames << "late=" << m_delayedFrames << "fps=" << m_outputFps
                << "of" << m_containerFps
                << "quality=" << MpvOptionProfile::renderQualityName(m_renderQuality).constData()
                << "strained=" << strained;
        if (!strained)
            return;
        m_renderStrainReported = true;
        emit renderQualityStrained(m_outputDroppedFrames + m_delayedFrames);
    });
    m_bufferingNoticeTimer.setSingleShot(true);
    connect(&m_bufferingNoticeTimer, &QTimer::timeout, this, &PlayerController::playbackStateChanged);
    connect(&m_backGuardTimer, &QTimer::timeout, this, [this]() {
        if (!m_sessionActive || m_backAllowed)
            return;
        m_backAllowed = true;
        qInfo() << "player: startup back guard released";
        emit playbackStateChanged();
    });
    connect(&m_uiPositionTimer, &QTimer::timeout, this, [this]() {
        if (positionAdvancing())
            notifyPositionChanged();
    });
    connect(&m_seekWatchdogTimer, &QTimer::timeout, this, [this]() {
        if (!m_sessionActive || !(m_seeking || m_positionTracker.seekInFlight()))
            return;

        // Still on its way: the place it goes to has no data yet. With data
        // there and the film paused, mpv may only finish it on resuming, as it
        // does at the very start of a film, and a group waits for us to be done.
        if (m_mpvSeeking && !(m_paused && m_networkBufferSeconds > 0)) {
            m_seekWatchdogTimer.start();
            return;
        }

        // mpv coalesces seeks queued in the same iteration into one restart, so
        // a seek can be waiting for a confirmation that will never arrive. Give
        // its position back to mpv rather than leaving the seek bar pinned to a
        // target nothing is going to confirm.
        qInfo() << "player: clearing stale seek state";
        m_seeking = false;
        m_positionTracker.abandonSeeks();
        m_seekReportPending = !m_scrubbing;
        refreshPositionThenReport("seek watchdog");
        notifyPlaybackStateChanged();
    });
    connect(&m_progressTimer, &QTimer::timeout, this, [this]() {
        // The pending read will report the frozen clock and checkpoint it.
        if (m_sessionActive && !(m_paused && m_pauseReportPending))
            sendProgressReport(m_paused, QStringLiteral("tick"));
    });
    connect(&m_playerStatsTimer, &QTimer::timeout, this, [this] {
        qInfo() << "player: stats" << "positionSeconds=" << m_positionTracker.position() << "paused=" << m_paused
                << "buffering=" << m_buffering << "outputFps=" << m_outputFps
                << "decoderDroppedFrames=" << m_decoderDroppedFrames << "outputDroppedFrames=" << m_outputDroppedFrames
                << "delayedFrames=" << m_delayedFrames;
        logMemoryStats();
    });
    connect(&m_reporter, &PlaybackReporter::reportFailed, this, [](const QString& operation, const QString& message) {
        Diagnostics::logEvent(QStringLiteral("player"), QStringLiteral("report_failed"),
            { { QStringLiteral("operation"), operation }, { QStringLiteral("message"), message } });
    });
    connect(&m_reporter, &PlaybackReporter::watchedPersistenceRequested, this,
        &PlayerController::watchedPersistenceRequested, Qt::QueuedConnection);
    // Queued, so a stop that settles at once still reaches a waiter.
    connect(&m_reporter, &PlaybackReporter::stopSettled, this, &PlayerController::playbackStopSettled,
        Qt::QueuedConnection);
    connect(this, &PlayerController::playbackStopSettled, this, [this](quint64 reportId) {
        if (m_liveStopReport == reportId)
            m_liveStopReport = 0;
    });
    connect(&m_reporter, &PlaybackReporter::stopAccepted, this, &PlayerController::playbackStopAccepted,
        Qt::QueuedConnection);
    connect(&m_reporter, &PlaybackReporter::sessionClosed, this, &PlayerController::noteConversionEnded);
    connect(&m_reporter, &PlaybackReporter::endedBySource, this, [this](const QVariantMap& issue) {
        const QPointer<PlayerController> guard(this);
        stopWithReason(QStringLiteral("ended-by-source"));
        if (guard)
            emit playbackEndedBySource(issue);
    });
    if (m_api) {
        connect(m_api, &PlaybackSource::mediaOriginWanted, this, &PlayerController::preconnectMedia);
        connect(m_api, &PlaybackSource::mediaOriginsDropped, this, [this] {
            // A play that waits for this core connects by itself, if it may.
            if (!m_wantedMediaOrigin.isEmpty() && !m_mpvPreparationContinuation)
                destroyIdleMpv("an account it may have connected for is gone");
        });
    }
    scheduleIdleMpvPreparation();
}

PlayerController::~PlayerController()
{
    teardownMpv(MpvCore::Retirement::SkipTrim);
}

void PlayerController::prepareForShutdown()
{
    m_memorySamplingStopped = true;
    m_idleStreamingMemoryTimer.stop();
    m_streamingMemoryTimer.stop();
    delete std::exchange(m_memorySamplePending, nullptr);
    m_trimAfterStart = false;
    m_openingTimer.stop();
    ++m_playGeneration;
    m_pendingTransportLoads.clear();
    m_idleMpvPreparationEnabled = false;
    m_idleMpvPreparationScheduled = false;
    m_mpvPreparationContinuation = {};
    destroyIdleMpv("shutdown");
    if (!m_mpvLifecycle.handle() && !(m_sessionActive && m_session.live))
        return;

    if (auto *item = MpvVideoItem::instance(); m_embeddedVideoOutput && item && item->window() == m_window)
        item->prepareForShutdown();

    // Silence first: reporting shutdown may cancel network work, but it must
    // never keep audible playback alive while the application is closing.
    mpvCommand(
        { QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("mute"), QByteArrayLiteral("yes") });
    if (m_sessionActive)
        stopWithReason(QStringLiteral("app-shutdown"));
    else
        mpvCommand({ QByteArrayLiteral("stop") });
    // Shutdown owns teardown, even if a provider dispatches events as it quits.
    m_mpvTeardownTimer.stop();
}

void PlayerController::teardownMpv(MpvCore::Retirement reason)
{
    m_openingTimer.stop();
#if defined(__GLIBC__) && !defined(SPOOL_WEBOS)
    m_trimAfterStart = reason == MpvCore::Retirement::Replace && m_mpvLifecycle.handle();
#endif
    releaseMpvKeys();
    Diagnostics::Phase phase(QStringLiteral("shutdown"), QStringLiteral("player_teardown_mpv"));
    m_mpvTeardownTimer.stop();
    m_idleMpvPreparationEnabled = false;
    m_idleMpvPreparationScheduled = false;
    m_mpvPreparationContinuation = {};
    destroyIdleMpv("teardown");
    // From here on nothing finds this core, and nothing it still says counts:
    // releasing its surface below runs GUI events, among them perhaps its end
    // or the next play.
    ++m_mpvEventGeneration;
    // mpv reads a lent file until its core is gone, so the files go along.
    auto lent = std::make_shared<std::vector<LentFile>>(std::exchange(m_lentFiles, {}));
    if (const auto& core = m_mpvLifecycle.core())
        core->keep(std::move(lent));
    // The next core's preparation waits for this one, so that they never
    // compete for media resources. The GUI thread never does.
    if (const auto unloaded = m_mpvLifecycle.retire(reason); unloaded.valid()) {
        m_retiringMpv = unloaded;
        // On a TV a core that wakes up late would take the next film's picture.
        m_retiringLimit = m_mpvOptionPlatform == MpvOptionProfile::Platform::WebOS
            ? QDeadlineTimer(QDeadlineTimer::Forever)
            : QDeadlineTimer(MpvCore::kUnloadLimitMs);
    }
    if (m_starfishSpeed) {
        m_starfishSpeed.reset();
        emit effectivePlaybackSpeedChanged();
    }
    m_aliveTimer.stop();
    m_playlistEdits.clear();
    m_mpvPlaylist.clear();
    m_mpvStatsPage.clear();
    m_mpvDurationKnown = false;
    ++m_demuxerCacheSerial;
    m_demuxerCacheReplies = 0;
    m_appliedDemuxerTarget.reset();
    m_demuxerUsageKnown = false;
    m_demuxerUsagePending = false;
    m_committedDemuxerBytes = 0;
    m_streamingMemoryTimer.stop();
    m_pendingTransportLoads.clear();
    m_previewSubtitlePreferences.reset();
    m_adoptedMpvMetadata.reset();
    m_appliedRequestHeaders.clear();
    m_pendingAudioFilter.reset();
    m_appliedAudioFilter.clear();
    setRejectedAudioFilter({});
    m_restoreAudioTrackAfterFilterFailure = false;
    m_audioFilterRetryEntry = -1;
    m_audioFilterOutputLayout.reset();
    if (std::exchange(m_audioPassthroughEnabled, false))
        emit audioPassthroughEnabledChanged();
    m_videoWidth = 0;
    m_videoHeight = 0;
    m_videoRotation = 0;
    releasePlatformMpvSurface(std::exchange(m_embeddedVideoOutput, false));
}

void PlayerController::scheduleIdleMpvPreparation()
{
    if (!m_firstFramePresented || !m_idleMpvPreparationEnabled || m_idleMpvPreparationScheduled || m_idleMpvHandle
        || m_mpvPreparation || m_mpvLifecycle.handle())
        return;

    m_idleMpvPreparationScheduled = true;
    // frameSwapped has already crossed the first-frame boundary. Starting the
    // delay here (rather than after dlopen) also keeps library loading cold.
    QTimer::singleShot(3000, this, [this] {
        if (m_idleMpvPreparationScheduled)
            prepareIdleMpv();
    });
}

void PlayerController::prepareIdleMpv()
{
    m_idleMpvPreparationScheduled = false;
    if (!m_idleMpvPreparationEnabled || m_idleMpvHandle || m_mpvPreparation || m_mpvLifecycle.handle()
        || m_sessionActive)
        return;
    if (usesUserMpvConfig()) {
        // User scripts may load media or open audio during initialize. They
        // belong to an explicit play, never a speculative background core.
        return;
    }
    PlaybackSession video;
    prepareMpvAsync(true, platformUsesEmbeddedVideo(video, m_directVideoOutput));
}

bool PlayerController::prepareMpvAsync(bool needsVideoSurface, bool embeddedVideo)
{
    if (m_mpvPreparation && m_mpvPreparation->needsVideoSurface == needsVideoSurface
        && m_mpvPreparation->embeddedVideo == embeddedVideo)
        return false;
    destroyIdleMpv("output profile change");
    auto preparation = std::make_shared<MpvPreparation>();
    preparation->platform = m_mpvOptionPlatform;
    preparation->logLevel = m_mpvLogLevel;
    preparation->retiringCore = m_retiringMpv;
    preparation->retiringLimit = m_retiringLimit;
    preparation->trustBundleDirectory = appStorageLocation(QStandardPaths::AppLocalDataLocation);
    if (m_tlsTrust)
        preparation->rememberedCertificatePems = m_tlsTrust->rememberedCertificatePems();
    preparation->configPolicy = m_mpvConfigPolicy;
    preparation->streamingOptions = m_streamingOptions;
    preparation->shaderCachePath = mpvShaderCachePath();
    preparation->subtitleFontsPath = m_subtitleFontsPath;
    preparation->audioOutputMode = m_audioOutputMode;
    preparation->renderQuality = m_renderQuality;
    preparation->alsaBufferMs = m_alsaBufferMs;
    preparation->needsVideoSurface = needsVideoSurface;
    preparation->embeddedVideo = embeddedVideo;
    preparation->hardwareDecoding = m_hardwareDecoding;
    preparation->userConfig = usesUserMpvConfig();
    const auto network = MpvOptionProfile::networkProfile(preparation->platform);
    qInfo().nospace() << "player: curl profile source=MpvOptionProfile platform="
                      << platformPlaybackBackendName(embeddedVideo) << " maxRequests=" << m_streamingOptions.maxRequests
                      << " rangeBytes=" << network.rangeBytes << " ringBytes=" << network.ringBytes
                      << " enabled=" << m_streamingOptions.enabled
                      << " forced=" << (m_streamingOptions.fixedRequests > 0);
    const StreamingCacheTarget cacheTarget = m_activeDemuxerTarget;
    const int effectiveAudioDelay = effectiveAudioDelayMs();
    const double speed = effectivePlaybackSpeed();
    const bool toneMapping = m_toneMappingVisualizationEnabled.load();
    const int subtitleDelay = m_subtitleDelayMs.load();
    const bool subtitlesEnabled = m_tracks.subtitlesEnabled();
    const QString preparedAudioOutput = audioFilterOutput();
    const AudioFilters::ActiveChain preparedAudioChain = m_audioFilterChain;
    const QByteArray audioFilter = MpvOptionProfile::fixedStereoOutput(preparation->platform)
        ? MpvOptionProfile::audioFilter(
              preparedAudioChain.graph(QStringLiteral("stereo")).toLatin1(), !m_audioSpdifCodecs.isEmpty())
        : QByteArray();
    const int volume = m_volume.load();
    const bool muted = m_muted.load();
    // A user's mpv.conf is parsed during initialization and overrides
    // anything set before it, so with user config the app's volume and mute
    // are written after initialization instead (ensureMpv), as they win.
    const bool volumeApplied = !preparation->userConfig;
    const bool muteApplied = !preparation->userConfig;

    SubtitleViewport viewport = subtitleViewport();
    viewport.dual = false;
    preparation->metadata = PreparedMpvMetadata {
        .demuxerTarget = cacheTarget,
        .volume = volume,
        .muted = muted,
        .volumeApplied = volumeApplied,
        .muteApplied = muteApplied,
        .audioFilter = preparation->userConfig ? QByteArray() : audioFilter,
        .audioFilterOutput = preparedAudioOutput,
        .audioFilterChain = preparedAudioChain,
        .audioSpdifCodecs = m_audioSpdifCodecs,
        .toneMappingVisualization = toneMapping,
        .audioDelayMs = effectiveAudioDelay,
        .subtitleDelayMs = subtitleDelay,
        .playbackSpeed = speed,
        .subtitlePreferences = m_subtitlePreferences,
        .subtitleViewport = viewport,
        .subtitlesEnabled = subtitlesEnabled,
        .hdrPlayback = m_hdrPlayback,
        .userConfig = preparation->userConfig,
    };

    preparation->runtimeOptions = {
        { "tone-mapping-visualize", mpvBool(toneMapping) },
        { "audio-delay", QByteArray::number(static_cast<double>(effectiveAudioDelay) / 1000.0, 'f', 3) },
        { "sub-delay", QByteArray::number(static_cast<double>(subtitleDelay) / 1000.0, 'f', 3) },
        { "speed", QByteArray::number(speed, 'f', 3) },
        { "audio-spdif", m_audioSpdifCodecs },
    };
    if (volumeApplied)
        preparation->runtimeOptions.push_back({ "volume", QByteArray::number(volume) });
    if (muteApplied)
        preparation->runtimeOptions.push_back({ "mute", mpvBool(muted) });
    for (auto& option :
        MpvOptionProfile::subtitleOptions(m_subtitlePreferences, subtitlesEnabled, m_hdrPlayback, false, viewport))
        preparation->runtimeOptions.push_back(std::move(option));
    m_mpvPreparation = preparation;
    auto prepared = Async::background(
        [preparation] {
            QThread::currentThread()->setPriority(QThread::LowPriority);
            // The pool uses this thread again.
            const auto restore = qScopeGuard([] { QThread::currentThread()->setPriority(QThread::NormalPriority); });
            QElapsedTimer timer;
            timer.start();
            QByteArray certificateBundle
                = writeTrustBundle(preparation->trustBundleDirectory, preparation->rememberedCertificatePems).toUtf8();
            if (certificateBundle.isEmpty())
                certificateBundle = MpvOptionProfile::systemCertificateBundle();
            preparation->options = MpvOptionProfile::preInitializeOptions(preparation->configPolicy);
            auto applicationOptions = MpvOptionProfile::applicationOptions(preparation->platform,
                preparation->needsVideoSurface, preparation->audioOutputMode, {}, preparation->streamingOptions,
                QByteArray::number(preparation->metadata.demuxerTarget.forwardBytes),
                QByteArray::number(preparation->metadata.demuxerTarget.backBytes), preparation->embeddedVideo,
                preparation->shaderCachePath, certificateBundle, preparation->renderQuality, preparation->alsaBufferMs);
            applicationOptions.push_back({ "sub-fonts-dir", preparation->subtitleFontsPath });
            applicationOptions.push_back({ "osd-fonts-dir", preparation->subtitleFontsPath });
            applicationOptions.push_back({ "osd-font", QByteArrayLiteral("IBM Plex Sans Var") });
            for (auto& option : applicationOptions)
                preparation->options.push_back(std::move(option));
            preparation->stepped = true;
            // The last core may still hold the audio output or a hardware decoder.
            // The next one starts once it has given them back. An app that quits
            // meanwhile must not wait for a core that nobody will use.
            const auto& last = preparation->retiringCore;
            // One that hangs is not waited for, though a sound device may stay taken.
            while (last.valid() && !preparation->dropped && !preparation->retiringLimit.hasExpired()
                && last.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) {
            }
            if (preparation->dropped)
                return;
            preparation->stepped = true;
            preparation->handle = mpv_create();
            if (preparation->handle && !configureAndInitializeMpv(preparation->handle, *preparation)) {
                mpv_terminate_destroy(std::exchange(preparation->handle, nullptr));
            } else if (preparation->handle) {
                preparation->metadata.explicitProxy = !mpvString(preparation->handle, "options/http-proxy").isEmpty();
                preparation->metadata.audioDevice = mpvString(preparation->handle, "audio-device");
                preparation->metadata.audioSpdif = mpvString(preparation->handle, "audio-spdif");
            }
            preparation->elapsedMs = timer.elapsed();
        },
        &MpvCore::threads());
    auto *watcher = new QFutureWatcher<void>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, preparation] {
        watcher->deleteLater();
        if (m_mpvPreparation != preparation)
            return; // The snapshot owns and disposes of stale cores off-thread.
        m_mpvPreparation.reset();
        if (!preparation->handle) {
            qWarning() << "player: background mpv initialization failed";
            m_wantedMediaOrigin.clear();
            if (m_mpvPreparationContinuation) {
                m_mpvPreparationContinuation = {};
                m_errorText = tr("Failed to initialize libmpv.");
                stopProgressReporting(true);
            }
            return;
        }
        m_idleMpvHandle = std::exchange(preparation->handle, nullptr);
        m_idleMpvMetadata = preparation->metadata;
        m_idleMpvNeedsVideoSurface = preparation->needsVideoSurface;
        m_idleMpvEmbeddedVideo = preparation->embeddedVideo;
        qInfo() << "player: idle-prepared mpv initialized in" << preparation->elapsedMs << "ms";
        auto continuation = std::move(m_mpvPreparationContinuation);
        m_mpvPreparationContinuation = {};
        // A play that is already waiting loads at once; a connection
        // opened now would only stand in its way.
        if (continuation)
            continuation();
        else if (!m_wantedMediaOrigin.isEmpty())
            connectIdleCore();
    });
    watcher->setFuture(std::move(prepared));
    return true;
}

void PlayerController::destroyIdleMpv(const char *reason)
{
    if (const auto preparation = std::exchange(m_mpvPreparation, nullptr))
        preparation->dropped = true;
    m_wantedMediaOrigin.clear();
    m_unclaimedCoreTimer.stop();
    m_idleMpvMetadata.reset();
    if (auto *handle = std::exchange(m_idleMpvHandle, nullptr)) {
        qInfo() << "player: destroying idle-prepared mpv" << (reason ? reason : "unspecified");
        destroyMpvOffThread(handle);
    }
}

void PlayerController::preconnectMedia(const QUrl& origin, const QString& itemType)
{
    // The play adopts the waiting core together with its connections, so the
    // name lookup and handshakes run while the source resolves the file. A
    // server with a remembered certificate is verified against a file only
    // the load installs: a connection made before it is not reused.
    const QString scheme = origin.scheme();
    if ((scheme != QLatin1String("http") && scheme != QLatin1String("https"))
        || (m_tlsTrust && !m_tlsTrust->trustedCertificate(origin).isNull()))
        return;
    // The play keeps a waiting core only if it is the kind it will ask for.
    // The item's type is all there is to tell that by before the play is
    // resolved, and the file can ask for another kind: a codec the TV decodes
    // in software, say. That play builds its own core, as it always did, next
    // to the one built here.
    PlaybackSession coming;
    coming.itemType = itemType;
    const bool surface = MpvOptionProfile::needsVideoSurface(coming);
    const bool embedded = surface && platformUsesEmbeddedVideo(coming, m_directVideoOutput);
    // A core this timer would retire is wanted again.
    if (m_unclaimedCoreTimer.isActive())
        m_unclaimedCoreTimer.start();
    if (m_idleMpvHandle && m_idleMpvNeedsVideoSurface == surface && m_idleMpvEmbeddedVideo == embedded) {
        // The details page and Play both name the origin, and one HEAD does
        // for the two. The core that waits since launch can outlast many
        // pages, so another server or an old connection needs a new one.
        if (m_wantedMediaOrigin != origin || m_mediaConnectionFresh.hasExpired()) {
            m_wantedMediaOrigin = origin;
            connectIdleCore();
        }
        return;
    }
    // Only the first play of a launch finds a core waiting: idle preparation
    // ends with the first teardown. Build the one this play is about to ask
    // for, and connect from it when it is up. A play already waiting for its
    // core loads the moment it has one.
    if (m_mpvPreparationContinuation || m_mpvLifecycle.handle() || m_sessionActive || usesUserMpvConfig()
        || !platformIdleMpvPreparationEnabled())
        return;
    // The play may never start: its source can fail to resolve it, and the
    // viewer can leave. Between plays the player holds no core, so one built
    // here is given up if no play claims it. One that was being built anyway
    // stays, as the launch's waiting core does.
    if (prepareMpvAsync(surface, embedded))
        m_unclaimedCoreTimer.start();
    m_wantedMediaOrigin = origin;
}

void PlayerController::connectIdleCore()
{
    m_mediaConnectionFresh.setRemainingTime(kMediaConnectionFreshMs);
    const QUrl origin = m_wantedMediaOrigin;
    // mpv checks the address only for a load, so the same rule is asked here:
    // a name that could lead home unasked waits for the load.
    const auto warm = [this, origin](bool proxied) {
        HomeNetwork::playbackHome(origin, proxied, this, [this, origin](HomeNetwork::Place place) {
            if (m_idleMpvHandle && m_wantedMediaOrigin == origin && place != HomeNetwork::Place::Unknown)
                warmForPlay(m_idleMpvHandle, origin);
        });
    };
    if (m_idleMpvMetadata && m_idleMpvMetadata->explicitProxy)
        return warm(true);
    // curl-preconnect takes only an origin. Never send a speculative direct
    // HEAD when this address needs a proxy, or change a waiting core globally.
    HomeNetwork::playbackProxy(origin, this, [this, origin, warm](const QNetworkProxy& proxy) {
        if (m_idleMpvHandle && m_wantedMediaOrigin == origin && proxy.type() == QNetworkProxy::NoProxy)
            warm(false);
    });
}

mpv_handle *PlayerController::takeIdleMpvHandle()
{
    mpv_handle *handle = m_idleMpvHandle;
    m_idleMpvHandle = nullptr;
    m_wantedMediaOrigin.clear();
    m_unclaimedCoreTimer.stop();
    m_adoptedMpvMetadata = std::exchange(m_idleMpvMetadata, std::nullopt);
    if (handle)
        qInfo() << "player: adopting idle-prepared mpv handle";
    return handle;
}

bool PlayerController::configureAndInitializeMpv(mpv_handle *handle, MpvPreparation& preparation)
{
    if (!handle)
        return false;
    mpv_request_log_messages(handle, mpvLogSubscriptionLevel(preparation.logLevel));
    if (!applyOptions(handle, preparation.options)
        || (preparation.userConfig && !applyOptions(handle, preparation.runtimeOptions)))
        return false;
    int initializeResult;
#if !defined(SPOOL_WEBOS) && !defined(Q_OS_ANDROID)
    // Command-line precedence is applied by mpv after its own config parser,
    // before scripts or force-window can create a native player window.
    char embeddingOptions[][40] = {
        "--vo=libmpv",
        "--gpu-api=auto",
        "--gpu-context=auto",
        "--wid=-1",
        "--force-window=no",
        "--idle=yes",
        "--keep-open=no",
        "--input-vo-keyboard=no",
        "--input-cursor=no",
        "--terminal=no",
        // A user's mpv.conf cannot lower certificate verification either.
        "--tls-verify=yes",
    };
    char *embeddingArguments[std::size(embeddingOptions) + 5] {};
    size_t argumentCount = 0;
    for (size_t i = 0; i < std::size(embeddingOptions); ++i)
        embeddingArguments[argumentCount++] = embeddingOptions[i];
    // --gpu-api picks one of mpv's own ra_ctx backends: a native context and
    // swapchain of its own. Video and idle handles use --vo=libmpv, while
    // audio uses --vo=null below. None owns a desktop surface. The embedded
    // handle renders into Qt's texture; its render API chooses libplacebo's
    // backend, not this option.
    //
    // Naming an API would only constrain contexts that are never created, and
    // would name one this build may not have. Windows builds libmpv without its
    // D3D11 and Vulkan contexts -- libplacebo carries both instead -- so
    // --gpu-api=d3d11 is an unknown value there and mpv_initialize_opts fails
    // on it. That is not hypothetical: keying this off embeddedVideo left the
    // idle handle, which passes false, naming d3d11 on Windows and failing to
    // initialise, losing the pre-warm silently for want of an option that had
    // nothing to constrain. The option stays at auto for both.
    QByteArray softwareDecodeOption = QByteArrayLiteral("--hwdec=no");
    if (!preparation.hardwareDecoding)
        embeddingArguments[argumentCount++] = softwareDecodeOption.data();
    char audioVideoOutputOption[] = "--vo=null";
    char audioVideoTrackOption[] = "--vid=no";
    char audioDisplayOption[] = "--audio-display=no";
    if (!preparation.needsVideoSurface) {
        embeddingArguments[0] = audioVideoOutputOption;
        embeddingArguments[argumentCount++] = audioVideoTrackOption;
        embeddingArguments[argumentCount++] = audioDisplayOption;
    }
    char oscOption[] = "--osc=no";
    // Builds without Lua (such as iOS and tvOS) omit the osc option entirely,
    // and mpv_initialize_opts rejects unknown command-line options.
    if (mpv_set_option_string(handle, "osc", "no") != MPV_ERROR_OPTION_NOT_FOUND)
        embeddingArguments[argumentCount++] = oscOption;
    if (preparation.userConfig)
        qInfo() << "player: user mpv config enabled; embedding overrides vo, gpu-api, gpu-context,"
                   " wid, force-window, idle, keep-open, input-vo-keyboard, input-cursor, terminal, osc and tls-verify";
    initializeResult = mpv_initialize_opts(handle, embeddingArguments);
#else
    initializeResult = mpv_initialize(handle);
#endif
    preparation.stepped = true;
    logColorDiagnostics(handle);
    if (initializeResult < 0) {
        // This runs before log messages are requested below, so a failure here
        // reaches neither log on its own and reads as a silent retry loop.
        qWarning() << "player: mpv initialization failed:" << mpv_error_string(initializeResult);
        return false;
    }
    if (preparation.platform == MpvOptionProfile::Platform::Desktop) {
        for (const char *name : { "mpv-version", "ffmpeg-version", "hwdec", "gpu-api", "gpu-context" }) {
            char *value = mpv_get_property_string(handle, name);
            qInfo() << "player: initialized mpv" << name << (value ? value : "unavailable");
            mpv_free(value);
        }
    }
    if (!preparation.userConfig) {
        for (const MpvOption& option : preparation.runtimeOptions) {
            if (!setMpvProperty(handle, option.name.constData(), option.value.constData()))
                return false;
        }
        if (!preparation.metadata.audioFilter.isEmpty()) {
            const char *command[] = { "af", "add", preparation.metadata.audioFilter.constData(), nullptr };
            if (mpv_command(handle, command) < 0) {
                qWarning() << "player: failed to initialize audio filters, falling back to unfiltered audio";
                const char *remove[] = { "af", "remove", MpvOptionProfile::audioFilterLabel, nullptr };
                mpv_command(handle, remove);
                preparation.metadata.audioFilter.clear();
            }
        }
    }
    return true;
}

// When negotiating the next stream, a surviving core still has the old policy.
static bool personalConfig(const MpvConfigPolicy& policy)
{
    return platformMpvOptionProfile() == MpvOptionProfile::Platform::Desktop
        && policy.mode != MpvConfigPolicy::Mode::Disabled;
}

bool PlayerController::usesUserMpvConfig() const
{
    return m_mpvLifecycle.handle() ? m_activeUserMpvConfig : personalConfig(m_mpvConfigPolicy);
}

static const char *const kColorDiagnosticProperties[] = {
    "current-vo",
    "current-gpu-context",
    "current-render-api",
    "current-render-backend",
    "video-dec-params/pixelformat",
    "video-params/colormatrix",
    "video-params/primaries",
    "video-params/gamma",
    "video-params/colorlevels",
    "video-params/sig-peak",
    "video-params/max-cll",
    "video-params/max-fall",
    "video-target-params/pixelformat",
    "video-target-params/colormatrix",
    "video-target-params/primaries",
    "video-target-params/gamma",
    "video-target-params/colorlevels",
    "video-target-params/min-luma",
    "video-target-params/max-luma",
    "video-target-params/max-cll",
    "target-trc",
    "target-prim",
    "target-peak",
    "target-contrast",
    "hdr-reference-white",
    "tone-mapping",
};

void PlayerController::logColorDiagnostics(mpv_handle *handle)
{
    if (!handle)
        return;
    QStringList details;
    for (const char *prop : kColorDiagnosticProperties) {
        char *val = mpv_get_property_string(handle, prop);
        if (val) {
            details.push_back(QStringLiteral("%1=%2").arg(QString::fromLatin1(prop), QString::fromUtf8(val)));
            mpv_free(val);
        }
    }
    qInfo().noquote() << "player: color diagnostics ->" << details.join(QStringLiteral(", "));
}

bool PlayerController::forwardMpvKey(int key, int modifiers, const QString& text, bool pressed, bool repeat)
{
    auto *handle = m_mpvLifecycle.handle();
    if (platformMpvOptionProfile() != MpvOptionProfile::Platform::Desktop || !handle || !m_sessionActive)
        return false;
    if (repeat)
        return m_mpvKeys.contains(key); // mpv owns repeat timing; Qt repeat releases are synthetic.
    if (pressed && m_mpvKeys.contains(key))
        return true;
    QByteArray name = pressed ? MpvOptionProfile::inputKey(key, modifiers, text) : m_mpvKeys.value(key);
    if (name.isEmpty())
        return false;
    const char *command[] = { pressed ? "keydown" : "keyup", name.constData(), nullptr };
    if (mpv_command_async(handle, 0, command) < 0)
        return false;
    if (pressed)
        m_mpvKeys.insert(key, name);
    else
        m_mpvKeys.remove(key);
    return true;
}

void PlayerController::releaseMpvKeys()
{
    if (m_mpvKeys.isEmpty())
        return;
    if (auto *handle = m_mpvLifecycle.handle()) {
        const char *command[] = { "keyup", nullptr };
        mpv_command_async(handle, 0, command);
    }
    m_mpvKeys.clear();
}

void PlayerController::synchronizeWindowFullscreen(mpv_handle *handle)
{
    if (!m_window || platformMpvOptionProfile() != MpvOptionProfile::Platform::Desktop)
        return;
    // Qt's render thread needs GUI synchronization and mpv's queued update.
    // A synchronous property write here can wait on that same render thread
    // until the VO's timeout, even though the native fullscreen request is fast.
    mpv_unobserve_property(handle, kFullscreenObservation | m_fullscreenSyncSerial);
    m_fullscreenSyncSerial = (m_fullscreenSyncSerial + 1) & kMpvReplySerialMask;
    int fullscreen = m_window->fullScreen();
    const int error = mpv_set_property_async(
        handle, kFullscreenSetReply | m_fullscreenSyncSerial, "fullscreen", MPV_FORMAT_FLAG, &fullscreen);
    if (error < 0) {
        qWarning() << "player: failed to queue fullscreen state" << mpv_error_string(error);
        mpv_observe_property(handle, kFullscreenObservation | m_fullscreenSyncSerial, "fullscreen", MPV_FORMAT_FLAG);
    }
}

void PlayerController::observeMpvProperties(mpv_handle *handle)
{
    mpv_observe_property(handle, 0, "pause", MPV_FORMAT_FLAG);
    mpv_observe_property(handle, 0, "paused-for-cache", MPV_FORMAT_FLAG);
    mpv_observe_property(handle, 0, "seeking", MPV_FORMAT_FLAG);
    mpv_observe_property(handle, 0, "seekable", MPV_FORMAT_FLAG);
    mpv_observe_property(handle, 0, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(handle, 0, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(handle, 0, "volume", MPV_FORMAT_DOUBLE);
    mpv_observe_property(handle, 0, "audio-spdif", MPV_FORMAT_STRING);
    mpv_observe_property(handle, 0, "audio-device", MPV_FORMAT_STRING);
    mpv_observe_property(handle, 0, "audio-device-list", MPV_FORMAT_NODE);
    mpv_observe_property(handle, 0, "current-ao", MPV_FORMAT_STRING);
    mpv_observe_property(handle, 0, "audio-out-params/hr-channels", MPV_FORMAT_STRING);
    mpv_observe_property(handle, 0, "track-list", MPV_FORMAT_NODE);
    mpv_observe_property(handle, 0, "current-tracks/video/id", MPV_FORMAT_INT64);
    mpv_observe_property(handle, 0, "chapter-list", MPV_FORMAT_NODE);
    mpv_observe_property(handle, 0, "chapter", MPV_FORMAT_INT64);
    mpv_observe_property(handle, 0, "playlist", MPV_FORMAT_NODE);
    mpv_observe_property(handle, 0, "idle-active", MPV_FORMAT_FLAG);
    mpv_observe_property(handle, 0, "video-params/transfer", MPV_FORMAT_STRING);
    mpv_observe_property(handle, 0, "video-target-params/transfer", MPV_FORMAT_STRING);
    mpv_observe_property(handle, 0, "hwdec-current", MPV_FORMAT_STRING);
    mpv_observe_property(handle, 0, "demuxer-cache-duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(handle, 0, "demuxer-cache-time", MPV_FORMAT_DOUBLE);
    mpv_observe_property(handle, 0, "video-bitrate", MPV_FORMAT_DOUBLE);
    mpv_observe_property(handle, 0, "audio-bitrate", MPV_FORMAT_DOUBLE);
    // current-ao is observed once, above: refreshAudioFilterOutputs logs it.
    for (const char *name : { "current-vo", "video-codec", "video-dec-params/pixelformat" })
        mpv_observe_property(handle, kOutputDiagnosticObservation, name, MPV_FORMAT_STRING);
    if (platformMpvOptionProfile() == MpvOptionProfile::Platform::Desktop) {
        mpv_observe_property(handle, kOutputDiagnosticObservation, "current-gpu-context", MPV_FORMAT_STRING);
        synchronizeWindowFullscreen(handle);
        mpv_observe_property(handle, 0, "mute", MPV_FORMAT_FLAG);
    }
    if (m_mpvOptionPlatform == MpvOptionProfile::Platform::Desktop
        || m_mpvOptionPlatform == MpvOptionProfile::Platform::WebOS)
        mpv_observe_property(handle, 0, "speed", MPV_FORMAT_DOUBLE);
    mpv_observe_property(handle, 0, "decoder-frame-drop-count", MPV_FORMAT_INT64);
    mpv_observe_property(handle, 0, "frame-drop-count", MPV_FORMAT_INT64);
    mpv_observe_property(handle, 0, "vo-delayed-frame-count", MPV_FORMAT_INT64);
    mpv_observe_property(handle, 0, "estimated-vf-fps", MPV_FORMAT_DOUBLE);
    mpv_observe_property(handle, 0, "container-fps", MPV_FORMAT_DOUBLE);
    // Display size rather than storage size: it is already through the
    // aspect-ratio correction, which is what a video plane has to match.
    mpv_observe_property(handle, 0, "dwidth", MPV_FORMAT_INT64);
    mpv_observe_property(handle, 0, "video-out-params/rotate", MPV_FORMAT_INT64);
    mpv_observe_property(handle, 0, "dheight", MPV_FORMAT_INT64);
}

void PlayerController::scheduleMpvTeardown()
{
    if (m_mpvLifecycle.handle())
        m_mpvTeardownTimer.start();
}

bool PlayerController::visible() const
{
    return m_visible;
}

bool PlayerController::sessionActive() const
{
    return m_sessionActive;
}

bool PlayerController::fileLoaded() const
{
    return m_fileLoaded;
}
bool PlayerController::hdrPlayback() const
{
    return m_hdrPlayback;
}
// The surface encoding is fixed at startup; settings changes apply next launch.
// Read the GUI-thread snapshot, never QRhi resources from the player thread.
void PlayerController::updateRenderTarget()
{
    if (platformMpvOptionProfile() != MpvOptionProfile::Platform::Desktop)
        return;
    DisplayOutputCapabilities display;
    if (m_window) {
        display.hdrAvailable = m_window->hdrOutput();
        display.desktopHdrEnabled = m_window->hdrOutput();
        display.preferredFormat
            = display.hdrAvailable ? RenderTargetProfile::Format::ExtendedSrgbLinear : RenderTargetProfile::Format::Sdr;
        display.sdrWhiteNits = m_window->hdrSdrWhiteNits();
        display.maxLuminanceNits = m_window->hdrPeakNits();
        display.luminanceMeasured = display.maxLuminanceNits > 0.0f;
    }
    const RenderTargetProfile resolved
        = RenderTargetPolicy::resolve(display, HdrOutputPreference::Auto, m_renderTargetOverrides);
    if (resolved != m_renderTarget) {
        m_renderTarget = resolved;
        qInfo() << "player: render target" << (m_renderTarget.isHdr() ? "scRGB" : "SDR")
                << "sdrWhite=" << m_renderTarget.sdrWhiteNits << "peak=" << m_renderTarget.maxLuminanceNits;
    }
    // Apply for every new mpv handle, even when the window profile is unchanged.
    // Encoding is an embedding invariant; user shaders/tone mapping remain theirs.
    if (auto *handle = m_mpvLifecycle.handle()) {
        if (!applyAsyncOptions(handle, RenderTargetPolicy::targetOptions(m_renderTarget)))
            qWarning() << "player: failed to apply the embedded output target";
    }
    updateHdrOutput(true);
}

void PlayerController::setHdrOutputPreference(const QString& name)
{
    const HdrOutputPreference preference = RenderTargetPolicy::preferenceFromName(name);
    if (m_hdrPreference == preference)
        return;
    m_hdrPreference = preference;
    // The current surface keeps its encoding until restart.
}

void PlayerController::setHdrPeakNits(int nits)
{
    const float peak = std::max(0, nits);
    if (qFuzzyCompare(m_renderTargetOverrides.maxLuminanceNits + 1.0f, peak + 1.0f))
        return;
    m_renderTargetOverrides.maxLuminanceNits = peak;
    updateRenderTarget();
}

void PlayerController::updateHdrOutput(bool applySubtitleOptions)
{
    // On an embedded target the transfer function mpv reports is the one Spool
    // asked for, so the profile is the more direct answer and the only one
    // available before the first frame.
    const bool hdrOutput = platformMpvOptionProfile() == MpvOptionProfile::Platform::Desktop
        ? m_renderTarget.isHdr()
        : MpvOptionProfile::isHdrOutput(m_starfishVideoOutput, m_hdrInput, m_targetTransfer);
    if (m_hdrPlayback == hdrOutput)
        return;
    m_hdrPlayback = hdrOutput;
    emit hdrPlaybackChanged();
    if (applySubtitleOptions && !usesUserMpvConfig()) {
        if (auto *handle = m_mpvLifecycle.handle())
            applyMpvSubtitleOptions(MpvOptionApplyMode::Runtime, handle, true);
    }
    qInfo() << "player: HDR paperwhite" << (m_hdrPlayback ? "enabled" : "disabled") << "inputHdr=" << m_hdrInput
            << "starfish=" << m_starfishVideoOutput << "targetTransfer=" << m_targetTransfer;
}

QString PlayerController::mediaKind() const
{
    return m_mediaKind;
}

bool PlayerController::paused() const
{
    return m_paused;
}

QString PlayerController::title() const
{
    return m_title;
}

QString PlayerController::errorText() const
{
    return m_errorText;
}

bool PlayerController::buffering() const
{
    return m_buffering;
}

bool PlayerController::seeking() const
{
    return m_seeking;
}

bool PlayerController::debugOsdVisible() const
{
    return m_debugOsdVisible;
}

bool PlayerController::embeddedVideoOutput() const
{
    return m_embeddedVideoOutput;
}

qint64 PlayerController::decoderDroppedFrames() const
{
    return m_decoderDroppedFrames;
}

qint64 PlayerController::outputDroppedFrames() const
{
    return m_outputDroppedFrames;
}

QStringList PlayerController::subtitleTracks() const
{
    return m_tracks.subtitleTracks();
}

int PlayerController::selectedSubtitleIndex() const
{
    return m_tracks.selectedSubtitleIndex();
}

QStringList PlayerController::audioTracks() const
{
    return m_tracks.audioTracks();
}

int PlayerController::selectedAudioIndex() const
{
    return m_tracks.selectedAudioIndex();
}

SeriesTrackPreferences PlayerController::selectedTrackPreferences() const
{
    return m_tracks.selectedTrackPreferences();
}

bool PlayerController::backAllowed() const
{
    return m_backAllowed;
}

double PlayerController::positionSeconds() const
{
    return estimatedPositionSeconds();
}

double PlayerController::estimatedPositionSeconds() const
{
    return m_positionTracker.estimatedPosition(effectivePlaybackSpeed(), positionAdvancing());
}

double PlayerController::durationSeconds() const
{
    return m_positionTracker.duration();
}

QVariantList PlayerController::chapters() const
{
    return m_tracks.chapters();
}

bool PlayerController::hasChapters() const
{
    return m_tracks.hasChapters();
}

int PlayerController::currentChapter() const
{
    return m_tracks.currentChapter();
}

bool PlayerController::toneMappingVisualizationEnabled() const
{
    return m_toneMappingVisualizationEnabled.load();
}

int PlayerController::audioDelayMs() const
{
    return m_audioDelayMs.load();
}

int PlayerController::fileAudioDelayMs() const
{
    return m_fileAudioDelayMs.load();
}

int PlayerController::effectiveAudioDelayMs() const
{
    return qBound(-4000, m_audioDelayMs.load() + m_fileAudioDelayMs.load(), 4000);
}

int PlayerController::subtitleDelayMs() const
{
    return m_subtitleDelayMs.load();
}

QString PlayerController::audioOutputMode() const
{
    return m_audioOutputMode;
}

int PlayerController::volume() const
{
    return m_volume.load();
}
bool PlayerController::muted() const
{
    return m_muted.load();
}

double PlayerController::playbackSpeed() const
{
    return m_playbackSpeed;
}

double PlayerController::effectivePlaybackSpeed() const
{
    return m_syncPlaybackSpeedActive ? m_syncPlaybackSpeed : m_starfishSpeed.value_or(m_playbackSpeed);
}

bool PlayerController::applyMpvRuntimeOption(MpvRuntimeOption option, MpvOptionApplyMode mode, mpv_handle *handle)
{
    if (!handle)
        return false;

    const char *name = nullptr;
    QByteArray value;
    double doubleValue = 0.0;
    switch (option) {
    case MpvRuntimeOption::ToneMappingVisualization:
        name = "tone-mapping-visualize";
        value = mpvBool(m_toneMappingVisualizationEnabled.load());
        break;
    case MpvRuntimeOption::AudioDelay:
        name = "audio-delay";
        doubleValue = static_cast<double>(effectiveAudioDelayMs()) / 1000.0;
        value = QByteArray::number(doubleValue, 'f', 3);
        break;
    case MpvRuntimeOption::SubtitleDelay:
        name = "sub-delay";
        doubleValue = static_cast<double>(m_subtitleDelayMs.load()) / 1000.0;
        value = QByteArray::number(doubleValue, 'f', 3);
        break;
    case MpvRuntimeOption::PlaybackSpeed:
        name = "speed";
        m_speedSerial = (m_speedSerial + 1) & kMpvReplySerialMask;
        doubleValue = effectivePlaybackSpeed();
        value = QByteArray::number(doubleValue, 'f', 3);
        break;
    }

    // Whether or not a second subtitle is known: a late track list can hide one
    // that is on screen, and the value is harmless without one.
    if (option == MpvRuntimeOption::SubtitleDelay && mode == MpvOptionApplyMode::Runtime)
        setAsyncMpvDoubleProperty(handle, "secondary-sub-delay", doubleValue);
    const bool numericOption = option == MpvRuntimeOption::AudioDelay || option == MpvRuntimeOption::SubtitleDelay
        || option == MpvRuntimeOption::PlaybackSpeed;
    const bool ok = mode == MpvOptionApplyMode::Initial ? setOption(handle, name, value.constData())
        : numericOption                                 ? setAsyncMpvDoubleProperty(handle, name, doubleValue)
                                                        : setAsyncMpvProperty(handle, name, value.constData());
    if (!ok) {
        qWarning() << "player: failed to apply mpv runtime option" << name
                   << "mode=" << (mode == MpvOptionApplyMode::Initial ? "initial" : "runtime");
    } else if (numericOption) {
        qInfo() << "player: applied numeric playback option" << name
                << "mode=" << (mode == MpvOptionApplyMode::Initial ? "initial" : "runtime")
                << "requested=" << doubleValue << "applied=" << doubleValue;
    }
    return ok;
}

bool PlayerController::applyMpvRuntimeOptions(MpvOptionApplyMode mode, mpv_handle *handle)
{
    return applyMpvRuntimeOption(MpvRuntimeOption::ToneMappingVisualization, mode, handle)
        && applyMpvRuntimeOption(MpvRuntimeOption::AudioDelay, mode, handle)
        && applyMpvRuntimeOption(MpvRuntimeOption::SubtitleDelay, mode, handle)
        && applyMpvRuntimeOption(MpvRuntimeOption::PlaybackSpeed, mode, handle)
        && applyMpvSubtitleOptions(mode, handle);
}

void PlayerController::discardPreparedMpvForOptionChange(const char *reason)
{
    if (m_mpvLifecycle.handle())
        return;

    const bool pendingPlay = static_cast<bool>(m_mpvPreparationContinuation);
    destroyIdleMpv(reason);
    if (pendingPlay) {
        auto continuation = std::move(m_mpvPreparationContinuation);
        m_mpvPreparationContinuation = {};
        continuation();
    } else {
        scheduleIdleMpvPreparation();
    }
}

void PlayerController::discardPreparedMpvForRuntimeOptionChange(const char *reason)
{
    // Adoption compares these options with the prepared core's snapshot and
    // re-applies any that changed before it loads (completePlaySessionLoad),
    // so the prepared core stays. A user's mpv.conf is parsed after options
    // set before initialization and adoption leaves them to it: that core is
    // built again with the new value.
    if (usesUserMpvConfig())
        discardPreparedMpvForOptionChange(reason);
}

bool PlayerController::applyMpvSubtitleOptions(MpvOptionApplyMode mode, mpv_handle *handle, bool preserveTrackSelection,
    const SubtitlePreferences *previousPreferences)
{
    if (!handle)
        return false;

    auto applyString = [mode, handle](const char *name, const QByteArray& value) {
        if (mode == MpvOptionApplyMode::Initial)
            return setOption(handle, name, value.constData());
        return setAsyncMpvProperty(handle, name, value.constData());
    };

    bool ok = true;
    const auto& preferences = mode == MpvOptionApplyMode::Runtime && m_previewSubtitlePreferences
        ? *m_previewSubtitlePreferences
        : m_subtitlePreferences;
    const SubtitleViewport viewport = subtitleViewport();
    const auto profile = [&](const SubtitlePreferences& prefs) {
        return MpvOptionProfile::subtitleOptions(
            prefs, m_tracks.subtitlesEnabled(), m_hdrPlayback, viewport.dual, viewport);
    };
    const auto options = profile(preferences);
    const auto previousOptions = previousPreferences ? profile(*previousPreferences) : std::vector<MpvOption> {};
    for (const MpvOption& option : options) {
        if (std::ranges::find(previousOptions, option) != previousOptions.end())
            continue;
        const bool selectsTrack = option.name == QByteArrayLiteral("sid") || option.name == QByteArrayLiteral("slang")
            || option.name == QByteArrayLiteral("alang") || option.name == QByteArrayLiteral("sub-auto")
            || option.name == QByteArrayLiteral("sub-visibility")
            || option.name == QByteArrayLiteral("sub-forced-events-only")
            || option.name == QByteArrayLiteral("subs-with-matching-audio")
            || option.name == QByteArrayLiteral("subs-fallback")
            || option.name == QByteArrayLiteral("subs-fallback-forced");
        if (!preserveTrackSelection || !selectsTrack)
            ok &= applyString(option.name.constData(), option.value);
    }
    m_appliedSubtitleViewport = viewport;

    if (!ok) {
        qWarning() << "player: failed to apply subtitle preferences"
                   << "mode=" << (mode == MpvOptionApplyMode::Initial ? "initial" : "runtime");
    } else if (!m_previewSubtitlePreferences) {
        qInfo() << (mode == MpvOptionApplyMode::Runtime && preserveTrackSelection
                ? "player: subtitle appearance queued"
                : "player: subtitle appearance applied")
                << "mode=" << (mode == MpvOptionApplyMode::Initial ? "initial" : "runtime")
                << "preserveTrack=" << preserveTrackSelection << "hdr=" << m_hdrPlayback
                << "brightnessPercent=" << m_subtitlePreferences.hdrBrightnessPercent;
    }
    return ok;
}

bool PlayerController::ensureMpv(bool needsVideoSurface, bool embeddedVideo)
{
    QElapsedTimer startupTimer;
    startupTimer.start();

    mpv_handle *handle = takeIdleMpvHandle();
    if (!handle)
        return false;
    const auto core = MpvCore::own(handle);
    const bool idlePrepared = true;
    const auto fail = [this](const QString& message) {
        m_adoptedMpvMetadata.reset();
        m_appliedRequestHeaders.clear();
        m_errorText = message;
        emit playbackStateChanged();
        return false;
    };

    // The preparation worker owns its snapshot until this handoff. Reuse
    // matching pre-initialized options and queue only what changed.
    const bool userConfig = usesUserMpvConfig();
    const auto& adopted = m_adoptedMpvMetadata;
    const bool matchesPreparedBase = !userConfig && adopted.has_value() && !adopted->userConfig;

    if (!userConfig) {
        if (matchesPreparedBase && adopted->demuxerTarget == m_activeDemuxerTarget) {
            ++m_demuxerCacheSerial;
            m_demuxerCacheReplies = 0;
            m_appliedDemuxerTarget = m_activeDemuxerTarget;
        } else {
            m_appliedDemuxerTarget.reset();
            writeDemuxerCacheTarget(handle);
        }
    }

    const int currentVolume = m_volume.load();
    const bool currentMuted = m_muted.load();
    const bool needVolumeUpdate = (m_volumeKnown || !userConfig)
        && (!adopted.has_value() || adopted->userConfig != userConfig || !adopted->volumeApplied
            || adopted->volume != currentVolume);
    const bool needMuteUpdate = (m_muteKnown || !userConfig)
        && (!adopted.has_value() || adopted->userConfig != userConfig || !adopted->muteApplied
            || adopted->muted != currentMuted);
    if ((needVolumeUpdate && !setAsyncMpvProperty(handle, "volume", QByteArray::number(currentVolume).constData()))
        || (needMuteUpdate && !setAsyncMpvProperty(handle, "mute", currentMuted ? "yes" : "no")))
        return fail(tr("Failed to restore the playback volume."));

    QString surfaceError;
    if (!configurePlatformMpvSurface(*core, *m_window, needsVideoSurface, embeddedVideo, surfaceError))
        return fail(surfaceError);

    // A runtime change can arrive while the idle core is being prepared.
    mpv_request_log_messages(handle, mpvLogSubscriptionLevel(m_mpvLogLevel));
    observeMpvProperties(handle);

    qInfo() << "player: mpv initialized in" << startupTimer.elapsed() << "ms"
            << "idlePrepared=" << idlePrepared;

    if (needsVideoSurface && embeddedVideo) {
        if (auto *item = MpvVideoItem::instance()) {
            item->setRenderBackend(m_softwareRenderer);
            connect(
                item, &MpvVideoItem::renderContextLost, this, &PlayerController::rendererLost, Qt::UniqueConnection);
        }
    }

    QString attachmentError;
    if (!attachPlatformMpvSurface(
            core, needsVideoSurface, embeddedVideo, *this,
            [this, embeddedVideo, output = std::weak_ptr(core)](const QString& message) {
                if (embeddedVideo)
                    handleVideoRenderError(message);
                else if (const auto mine = output.lock(); mine && mine->handle() == m_mpvLifecycle.handle())
                    message.isEmpty() ? checkPicture() : losePicture();
            },
            attachmentError)) {
        return fail(attachmentError);
    }

    const bool embeddedVideoOutput = needsVideoSurface && embeddedVideo;
    const bool embeddedChanged = std::exchange(m_embeddedVideoOutput, embeddedVideoOutput) != embeddedVideoOutput;
    m_activeUserMpvConfig = userConfig;
    m_appliedSubtitleViewport = adopted ? adopted->subtitleViewport : SubtitleViewport {};
    m_appliedRequestHeaders.clear();
    const quint64 generation = ++m_mpvEventGeneration;
    if (!m_mpvLifecycle.adopt(core, [this, generation, handle, headers = m_sessionRequestHeaders](mpv_event *event) {
            handleMpvEvent(event, generation, handle, headers);
        })) {
        MpvCore::retire(core, MpvCore::Retirement::SkipTrim);
        if (needsVideoSurface)
            releasePlatformMpvSurface(m_embeddedVideoOutput);
        m_embeddedVideoOutput = false;
        return fail(tr("Failed to start the libmpv event loop."));
    }
    if (embeddedChanged)
        emit playbackStateChanged();
    m_appliedAudioFilter = adopted && !adopted->userConfig ? adopted->audioFilter : QByteArray();
    setRejectedAudioFilter({});
    m_restoreAudioTrackAfterFilterFailure = false;
    // A new core has no sound output yet. What changes from here it reports.
    noteAudioOutput(adopted ? adopted->audioDevice : QByteArray(), {}, QVariantMap(m_mpvAudioDevices));
    m_mpvAudioSpdif = adopted ? adopted->audioSpdif : QByteArray();
    m_aliveMisses = 0;
    m_aliveTimer.start();
    const bool passthroughEnabled = !m_audioSpdifCodecs.isEmpty();
    const QByteArray desiredFilter = desiredAudioFilter(passthroughEnabled);
    if (matchesPreparedBase && adopted->audioFilter == desiredFilter && m_appliedAudioFilter == desiredFilter
        && adopted->audioFilterOutput == audioFilterOutput() && adopted->audioFilterChain == m_audioFilterChain
        && adopted->audioSpdifCodecs == m_audioSpdifCodecs) {
        const bool passthroughChanged
            = std::exchange(m_audioPassthroughEnabled, passthroughEnabled) != passthroughEnabled;
        if (passthroughChanged)
            emit audioPassthroughEnabledChanged();
    } else {
        refreshAudioFilters();
    }
    return true;
}

void PlayerController::handleVideoRenderError(const QString& message)
{
    m_errorText = message;
    emit playbackStateChanged();
}

// mpv gives a film up only when neither picture nor sound is left. If its video
// output or decoder does not open, it plays the sound on over black. Asks
// whether the film still has its picture, whether the viewer wants one, and
// where it goes.
void PlayerController::checkPicture()
{
    if (m_mediaKind != QStringLiteral("video"))
        return;
    const char *question[] = { "expand-text",
        "${=options/vid} ${=vid} ${=current-tracks/video/id:no} ${=options/vo} ${=vo-configured}", nullptr };
    mpv_command_async(m_mpvLifecycle.handle(), kPictureReply, question);
}

void PlayerController::judgePicture(const QByteArray& answer)
{
    const QByteArrayList parts = answer.split(' ');
    if (parts.size() != 5 || parts[0] == "no")
        return;
    // Without a surface a film goes to mpv's null output. Whatever happens to
    // it there is looked at once the surface is back.
    const bool away = parts[3] == "null" || !platformVideoSurfaceThere();
    // While nothing is loaded only the ID is missing, and the last output may
    // still be there. A track in a filter graph has only the ID.
    if (parts[2] != "no") {
        if (parts[4] == "yes" && !(away && m_picture == Picture::Retried))
            m_picture = Picture::Shown;
    } else if (parts[1] == "no" && !away && m_picture != Picture::None) {
        losePicture();
    }
}

void PlayerController::rendererLost(const std::shared_ptr<MpvCore>& core)
{
    if (core != m_mpvLifecycle.core())
        return;
    if (m_localPlaylist && m_mediaKind == QStringLiteral("audio")) {
        // releaseVideo disabled a wanted track on this core. Music can
        // continue without a renderer until the list reaches a film.
        m_withoutRenderer = core;
        return;
    }
    if (m_mediaKind != QStringLiteral("video"))
        return;
    // Losing another renderer says nothing about whether the film can play.
    if (m_picture == Picture::Retried)
        m_picture = Picture::None;
    losePicture();
}

// Starts the film anew where it was, once. If its picture does not come then
// either, playback ends with an error.
void PlayerController::losePicture()
{
    if (!m_sessionActive)
        return;
    const bool again = m_picture != Picture::Retried && !m_localPlaylist;
    m_picture = again ? Picture::Retried : Picture::Failed;
    if (!again)
        m_errorText = tr("The picture did not come back. Play it again to retry.");
    qWarning() << "player: the film lost its picture; starting it anew=" << again;
    const QString itemId = m_session.itemId;
    const qint64 positionTicks = m_session.live ? 0 : m_fileLoaded ? resumeTicks() : m_session.startTimeTicks;
    const auto retryMute = m_restoreMute ? std::optional(m_muted.load()) : std::nullopt;
    const bool paused = pauseRequested();
    const quint64 generation = m_mpvEventGeneration;
    scheduleMpvTeardown();
    stopProgressReporting(!again);
    if (again && generation == m_mpvEventGeneration)
        emit playbackInterrupted(itemId, positionTicks, true, retryMute, paused);
}

void PlayerController::reportStartFailure(const QString& message)
{
    if (!m_sessionActive)
        handleVideoRenderError(message);
}

void PlayerController::play(const PlaybackSession& session, bool startPaused, bool restart, bool parkedSeek)
{
    playSession(session, startPaused, {}, restart, parkedSeek);
}

void PlayerController::playLocalFiles(const QList<QUrl>& urls, qint64 startTicks, bool muted)
{
    if (urls.isEmpty())
        return;
    const QList<LocalFile> files = localFiles(urls);
    PlaybackSession session;
    session.url = urls.first().toString(QUrl::FullyEncoded);
    session.title = files.first().lent ? files.first().lent.name : looseTitle(urls.first());
    session.playMethod = QStringLiteral("DirectPlay");
    session.startTimeTicks = startTicks;
    if (muted)
        session.initialMute = true;
    playSession(session, false, files, false, false);
}

QList<PlayerController::LocalFile> PlayerController::localFiles(const QList<QUrl>& urls) const
{
    QList<LocalFile> files;
    files.reserve(urls.size());
    for (const QUrl& url : urls) {
        LentFile lent = m_takeLentFile && LentFile::is(url) ? m_takeLentFile(url) : LentFile {};
        // On iOS any path may be lent; one nobody opened yet is Spool's own.
        if (!lent && LentFile::is(url) && url.isLocalFile())
            lent = LentFile::open(url);
        files.append({ url, std::move(lent) });
    }
    return files;
}

void PlayerController::playSession(
    const PlaybackSession& session, bool startPaused, const QList<LocalFile>& localFiles, bool restart, bool parkedSeek)
{
    const quint64 generation = ++m_playGeneration;
    m_liveStreamReleased = m_conversionEnded = m_replacingConversion = false;
    m_usingSystemProxy = false;
    // Run any PAC script alongside core and surface preparation.
    if (isHttpUrl(session.url) && !usesUserMpvConfig())
        HomeNetwork::playbackProxy(QUrl(session.url), this, [](const QNetworkProxy&) { });
    m_pendingTransportLoads.clear();
    m_mpvPreparationContinuation = {};
    const bool needsVideoSurface = MpvOptionProfile::needsVideoSurface(session);
    // Loose files say what they hold only once they are open, and one list may
    // hold both, so they always get a core that can show video.
    const bool audio = localFiles.isEmpty() ? !needsVideoSurface : namesAudio(session.title);
    const QString nextMediaKind = audio ? QStringLiteral("audio") : QStringLiteral("video");
    const bool embeddedVideo = needsVideoSurface && platformUsesEmbeddedVideo(session, m_directVideoOutput);
    Diagnostics::Task task(QStringLiteral("player_play"),
        { { QStringLiteral("itemId"), session.itemId }, { QStringLiteral("mediaKind"), nextMediaKind } });
    qInfo() << "player: play requested itemId=" << session.itemId << "method=" << session.playMethod
            << "mediaKind=" << nextMediaKind << "startTimeTicks=" << session.startTimeTicks
            << "startPaused=" << startPaused;

    const bool continuing = restart && !session.itemId.isEmpty() && m_session.itemId == session.itemId;
    const bool landed = readLanding();
    if (!continuing && sampledPositionSeconds())
        m_positionTracker.accept();
    m_progressTimer.stop();
    m_uiPositionTimer.stop();
    m_seekWatchdogTimer.stop();
    m_backgroundTeardownTimer.stop();
    if (m_sessionActive && !m_localPlaylist) {
        const auto previous = m_session;
        const qint64 position = playbackPositionTicks(m_positionTracker.confirmedPosition());
        const bool watched = !previous.live && !session.switchingSource && watchedOnStop(!continuing && landed, false);
        emitPlaybackCheckpoint(position, watched);
        const QString transition = continuing ? QStringLiteral("restart")
            : session.autoAdvance             ? QStringLiteral("advance")
                                              : QString();
        const quint64 reportId = m_reporter.stop(position, false, effectivePlaybackSpeed(), watched, transition);
        emit playbackStopped(previous.itemId, position, watched, false, reportId, false);
    } else if (m_localPlaylist && m_localEntryId >= 0) {
        emit localEntryEnded(
            QString::number(m_localEntryId), playbackPositionTicks(m_positionTracker.confirmedPosition()), false);
    }
    if (generation != m_playGeneration)
        return;

    if (m_mpvLifecycle.handle()) {
        qInfo() << "player: retiring stale mpv before play";
        teardownMpv(MpvCore::Retirement::Replace);
        if (generation != m_playGeneration)
            return;
    }
    const bool restartingSession = continuing && m_sessionActive;
    if (m_picture != Picture::Retried || m_session.itemId != session.itemId)
        m_picture = Picture::None;
    if (!continuing)
        m_pictureMode = QStringLiteral("fit");
    if (restartingSession) {
        // A pause can arrive while the old render context is being released.
        // Carry the latest intent into the replacement's initial property.
        startPaused = pauseRequested();
    }
    m_pauseCommandSerial = (m_pauseCommandSerial + 1) & kMpvReplySerialMask;
    m_pauseCommandState.clear();
    resetRenderStrain();

    const bool hadFileAudioDelay = m_fileAudioDelayMs.exchange(0) != 0;
    const bool hadSubtitleDelay = m_subtitleDelayMs.exchange(0) != 0;
    if (hadFileAudioDelay) {
        emit fileAudioDelayMsChanged();
        emit effectiveAudioDelayMsChanged();
    }
    if (hadSubtitleDelay)
        emit subtitleDelayMsChanged();
    if (generation != m_playGeneration)
        return;

    m_hdrInput = MpvOptionProfile::isHdrPlayback(session.mediaStreams);
    m_starfishVideoOutput
        = needsVideoSurface && !embeddedVideo && platformMpvOptionProfile() == MpvOptionProfile::Platform::WebOS;
    m_targetTransfer.clear();
    updateHdrOutput(false);
    qInfo() << "player: HDR input metadata" << m_hdrInput
            << "outputPolicy=" << (m_starfishVideoOutput ? "starfish-assumed" : "detected");
    m_window->clearOverlay();
    if (needsVideoSurface && !embeddedVideo) {
        QElapsedTimer playbackSurfaceTimer;
        playbackSurfaceTimer.start();
        const bool prepared = m_window->prepareForPlaybackSurface();
        if (generation != m_playGeneration)
            return;
        if (!prepared) {
            m_errorText = tr("Failed to prepare the native playback surface.");
            qWarning() << "player: prepareForPlaybackSurface failed after" << playbackSurfaceTimer.elapsed() << "ms";
            emit playbackStateChanged();
            return;
        }
        qInfo() << "player: prepareForPlaybackSurface completed in" << playbackSurfaceTimer.elapsed() << "ms";
    } else if (embeddedVideo) {
        qInfo() << "player: using the embedded video surface on"
                << (QQuickWindow::graphicsApi() == QSGRendererInterface::Vulkan              ? "Vulkan"
                           : QQuickWindow::graphicsApi() == QSGRendererInterface::Direct3D11 ? "Direct3D 11"
                           : QQuickWindow::graphicsApi() == QSGRendererInterface::Software   ? "software"
                                                                                             : "OpenGL");
    } else {
        qInfo() << "player: audio-only playback does not request a video surface";
    }

    // A replacement for the active item (quality change, restart) continues
    // its session, so a session mute override survives the new core.
    const bool sameItem = m_sessionActive && !session.itemId.isEmpty() && m_session.itemId == session.itemId;
    if (!sameItem)
        restoreSessionMute();
    if (generation != m_playGeneration)
        return;
    if (session.initialMute && !m_restoreMute) {
        m_restoreMute = MuteState { m_muted.load(), m_muteKnown };
        applyMuted(*session.initialMute);
    }
    if (generation != m_playGeneration)
        return;

    if (!sameItem) {
        m_segmentTracker.reset();
        emit titleReplaced();
        if (generation != m_playGeneration)
            return;
    }
    // Another version of the film has markers of its own, or none.
    auto previousSegments = sameItem && m_session.mediaSourceId == session.mediaSourceId ? std::move(m_session.segments)
                                                                                         : std::vector<MediaSegment>();
    // A speed chosen during an album lasts for that list, including additions.
    const bool music = session.itemType == u"Audio" || (!localFiles.isEmpty() && audio);
    const bool wasMusic = m_session.itemType == u"Audio" || (m_localPlaylist && m_mediaKind == u"audio");
    const bool changingBook = (session.itemType == u"AudioBook") != (m_session.itemType == u"AudioBook");
    // One that keeps its place also keeps its speed when it is opened again.
    const bool reopened = !session.itemId.isEmpty() && session.itemId == m_session.itemId
        && keepsPlace(
            session.itemType, std::max(session.runtimeTicks, m_session.report.runtimeTicks), session.startTimeTicks);
    const bool newMusicList = music && !reopened && (!session.listId || session.listId != m_session.listId);
    if (session.live || (!continuing && (music != wasMusic || newMusicList || changingBook))) {
        setPlaybackSpeed(1.0);
        if (generation != m_playGeneration)
            return;
    }
    m_session = session;
    m_session.report.transition = continuing ? QStringLiteral("restart") : QString();
    if (m_session.segments.empty())
        m_session.segments = std::move(previousSegments);
    m_segmentTracker.setSegments(m_session.segments);
    m_segmentPrompt.reset();
    m_segmentSeekFrom.reset();
    m_forwardClickFrom.reset();
    m_seriesTrackSource
        = m_api && session.seriesTrackScope.isValid() ? m_api->reportingContext(session.itemId) : nullptr;
    m_networkMetrics.clear();
    m_seekRanges.clear();
    m_keyframeInterval = 0;
    m_streamingPerformanceMetrics.clear();
    m_networkQueryPending = false;
    m_linkMeter.reset();
    m_cacheSpeedQueryPending = false;
    m_sessionThreadedStreaming = m_streamingOptions.enabled;
    m_sessionStreamingOptions = m_streamingOptions;
    // A second request would open, and hold, a second tuner stream. What the
    // transport control says replaces the limit that comes with the load.
    if (m_session.live) {
        m_sessionStreamingOptions.maxRequests = 1;
        m_sessionStreamingOptions.fixedRequests = std::min(m_sessionStreamingOptions.fixedRequests, 1);
    }
    m_jointExtraGrantBytes = 0;
    m_previousRangeRequest = 0;
    m_distantFilm = false;
    m_extraMemoryAllowanceBytes = 0;
    m_pressureSample.start();
    m_tvMemoryPolicy = {};
    m_streamingMemoryTimer.stop();
    m_networkVideoBitrate = 0;
    m_networkAudioBitrate = 0;
    m_loggedDemuxerTarget.reset();
    m_streamingPerformanceSampler.reset();
    m_previousCurlCpuSeconds = -1;
    m_previousCurlWallSeconds = -1;
    m_networkBufferSeconds = m_demuxedUntilSeconds = 0;
    m_networkOrigin = localFiles.isEmpty() && m_api ? m_api->mediaOrigin() : QUrl();
    m_sessionRequestHeaders = localFiles.isEmpty() && m_api ? m_api->mediaRequestHeaders() : QByteArray();
    m_sessionNetworkProfile = localFiles.isEmpty() && m_api ? m_api->playbackNetworkProfile() : QVariantMap();
    m_sessionTrustCertificate = m_tlsTrust ? m_tlsTrust->trustedCertificate(m_networkOrigin) : QSslCertificate();
    const bool wasLocalPlaylist = std::exchange(m_localPlaylist, !localFiles.isEmpty());
    m_localEntryStarted = false;
    m_localEntryId = -1;
    m_localPlaylistEntries.clear();
    m_grabbedOrder.clear();
    m_playlistEdits.clear();
    m_addedFiles.clear();
    m_refusedFiles.clear();
    m_timeline.setSession(session);
    m_title = session.title;
    m_mediaKind = nextMediaKind;
    m_errorText.clear();
    m_mpvEndReason = -1;
    m_mpvEndError = 0;
    const double startSeconds
        = session.startTimeTicks > 0 ? static_cast<double>(session.startTimeTicks) / 10000000.0 : 0.0;
    if (m_localPlaylist)
        loadLocalFiles(localFiles, m_timeline.streamSeconds(startSeconds));
    if (m_localPlaylist || wasLocalPlaylist)
        emit localPlaylistChanged();
    if (m_trickplay)
        m_trickplay->setSession(session.trickplay, startSeconds);
    // Seed the position and runtime from the session so a restart, such as a
    // quality change, never shows a seek bar snapped to zero on its way back
    // to where the viewer was.
    if (continuing && !session.live)
        m_positionTracker.restart(startSeconds, parkedSeek);
    else
        m_positionTracker.reset(startSeconds);
    if (session.runtimeTicks > 0)
        m_positionTracker.setDuration(static_cast<double>(session.runtimeTicks) / 10000000.0);
    m_paused = m_pausedSinceOpen = startPaused;
    m_fileLoaded = false;
    setBufferedRange({});
    m_seekable = false;
    m_seekDispatchReady = false;
    m_buffering = false;
    m_seeking = m_mpvSeeking = false;
    m_pendingSeek = false;
    m_pendingSeekFlags.clear();
    m_initialSubtitleAdds = 0;
    const bool carrySecondary = (continuing || session.switchingSource) && secondarySubtitleIndex() > 0;
    m_playingStreams = session.restoreStreams;
    m_initialTrackSelectionPending = session.restoreStreams.any() || session.seriesTrackPreferences.audio
        || session.seriesTrackPreferences.subtitle || carrySecondary || m_tracks.awaited().any();
    m_tracks.resetForPlayback(session.seriesTrackPreferences, carrySecondary, restartingSession);
    m_savedSubtitleLayout.clear();
    m_subtitleLayoutReads = 0;
    m_backAllowed = false;
    m_backGuardTimer.start();
    const bool wasVisible = m_visible;
    const bool wasSessionActive = m_sessionActive;
    // Audio has no video surface but still owns the screen: it gets the same
    // transport chrome over a now playing stage instead of playing unseen.
    m_visible = true;
    m_sessionActive = true;
    // The sample before a film loads counts at once. Later growth waits for a second.
    m_previousMemoryCandidate = std::numeric_limits<qint64>::max();
    updateStreamingMemoryGrant();
    updateStreamingMemoryInterval();
    m_streamingMemoryTimer.start();
    if (!m_localPlaylist)
        m_reporter.hold(m_session, startPaused);
    if (m_logPlayerStats)
        m_playerStatsTimer.start();
    updateUiPositionTimer();
    if (wasVisible != m_visible)
        emit visibleChanged();
    if (wasSessionActive != m_sessionActive)
        emit sessionActiveChanged();
    notifyPositionChanged();
    emit playbackStateChanged();
    emit tracksChanged();
    if (!restartingSession)
        emit chaptersChanged();
    emit segmentsChanged();
    emit trickplayChanged();
    if (generation != m_playGeneration)
        return;
    if (m_inBackground)
        m_backgroundTeardownTimer.start();
    finishPlaySession(session, startPaused, generation);
}

void PlayerController::finishPlaySession(const PlaybackSession& session, bool startPaused, quint64 generation)
{
    if (generation != m_playGeneration)
        return;
    const bool needsVideoSurface = MpvOptionProfile::needsVideoSurface(session);
    const bool embeddedVideo = needsVideoSurface && platformUsesEmbeddedVideo(session, m_directVideoOutput);
    if (!m_idleMpvHandle || m_idleMpvNeedsVideoSurface != needsVideoSurface
        || m_idleMpvEmbeddedVideo != embeddedVideo) {
        m_mpvPreparationContinuation
            = [this, session, startPaused, generation] { finishPlaySession(session, startPaused, generation); };
        prepareMpvAsync(needsVideoSurface, embeddedVideo);
        m_aliveMisses = 0;
        m_aliveTimer.start();
        return;
    }
    const bool coreReady = ensureMpv(needsVideoSurface, embeddedVideo);
    if (generation != m_playGeneration)
        return;
    if (!coreReady) {
        stopProgressReporting(true);
        return;
    }

    whenPlatformMpvSurfaceReady(needsVideoSurface, embeddedVideo, this,
        [this, session, startPaused, generation](bool surfaceReady, const QString& surfaceReadyError) {
            if (generation != m_playGeneration)
                return;
            if (!surfaceReady) {
                // hide() can destroy the renderer before the unexpose event arrives.
                if (!m_window->isVisible() || !m_window->isExposed())
                    return losePicture();
                m_errorText = surfaceReadyError;
                teardownMpv(MpvCore::Retirement::SkipTrim);
                if (generation == m_playGeneration)
                    stopProgressReporting(true);
                return;
            }
            completePlaySessionLoad(session, generation);
        });
}

void PlayerController::completePlaySessionLoad(const PlaybackSession& session, quint64 generation)
{
    if (generation != m_playGeneration)
        return;
    auto *handle = m_mpvLifecycle.handle();
    if (!handle)
        return;
    // The scene graph has a swapchain by now, which it does not when mpv is
    // first configured, so this is the first moment the target can be asked
    // about at all.
    updateRenderTarget();

    // Session-specific HDR and per-file delays may have changed since an idle
    // core's snapshot. Restore current runtime settings before loading media.
    if (!usesUserMpvConfig()) {
        const auto& adopted = m_adoptedMpvMetadata;
        const bool runtimeMatches = adopted.has_value() && !adopted->userConfig
            && adopted->toneMappingVisualization == m_toneMappingVisualizationEnabled.load()
            && adopted->audioDelayMs == effectiveAudioDelayMs() && adopted->subtitleDelayMs == m_subtitleDelayMs.load()
            && qFuzzyCompare(adopted->playbackSpeed + 1.0, effectivePlaybackSpeed() + 1.0)
            && adopted->subtitlePreferences == m_subtitlePreferences
            && adopted->subtitlesEnabled == m_tracks.subtitlesEnabled() && adopted->hdrPlayback == m_hdrPlayback;
        if (!runtimeMatches && !applyMpvRuntimeOptions(MpvOptionApplyMode::Runtime, handle))
            return failLoad(tr("libmpv rejected the playback settings."));
        updateSubtitleViewport();
    }

    if (pictureModeAvailable() && m_pictureMode != QLatin1String("fit"))
        setPictureMode(m_pictureMode);
    m_mpvLifecycle.beginFileLoad();

    // SyncPlay queue preparation must never emit audio or advance the
    // timeline before the server's scheduled Unpause command. Set pause on
    // the idle mpv core before loadfile so even the first decoded frame is
    // held. Ordinary playback explicitly clears any inherited pause state.
    if (!setAsyncMpvProperty(handle, "pause", m_paused ? "yes" : "no"))
        return failLoad(tr("libmpv rejected the initial playback state."));

    QString subtitlePreloadError;
    if (!applyPlatformSubtitlePreload(handle, session, m_subtitlePreferences.language, subtitlePreloadError))
        return failLoad(subtitlePreloadError);

    QByteArray urlBytes = mpvPath(session.url).toUtf8();
    if (usesUserMpvConfig() || m_sessionRequestHeaders != m_appliedRequestHeaders) {
        if (!MpvOptionProfile::applyRequestHeaders(handle, m_sessionRequestHeaders, true))
            return failLoad(tr("libmpv rejected the authenticated media request."));
        m_appliedRequestHeaders = m_sessionRequestHeaders;
    }
    // The core was prepared with tls-verify=yes, ahead of any user config.
    // This re-asserts it against a user script that lowered it since.
    if (!setAsyncMpvProperty(handle, "tls-verify", "yes"))
        return failLoad(tr("libmpv could not enable secure certificate verification."));
    if (!m_localPlaylist && m_api && m_tlsTrust) {
        const QSslCertificate& certificate = m_sessionTrustCertificate;
        if (!certificate.isNull()) {
            const QString trustDirectory = QDir(startupCacheRoot({})).filePath(QStringLiteral("tls"));
            const QString trustPath = trustDirectory + QLatin1Char('/')
                + QString::fromLatin1(TlsTrustController::fingerprint(certificate)) + QStringLiteral(".pem");
            const QByteArray certificatePem = certificate.toPem();
            QDir().mkpath(trustDirectory);
            QFile trustFile(trustPath);
            if ((!trustFile.exists() || trustFile.size() == 0)
                && (!trustFile.open(QIODevice::WriteOnly | QIODevice::Truncate)
                    || trustFile.write(certificatePem) != certificatePem.size()))
                return failLoad(tr("The trusted server certificate could not be prepared for playback."));
            trustFile.close();
            const QByteArray encodedTrustPath = trustPath.toUtf8();
            if (!setAsyncMpvProperty(handle, "tls-ca-file", encodedTrustPath.constData()))
                return failLoad(tr("libmpv rejected the trusted server certificate."));
        }
    }
    const double startSeconds
        = session.startTimeTicks > 0 ? static_cast<double>(session.startTimeTicks) / 10000000.0 : 0.0;
    const double streamStartSeconds = m_timeline.streamSeconds(startSeconds);
    if (!m_localPlaylist && streamStartSeconds >= 0.001) {
        const QByteArray startValue = QByteArray::number(streamStartSeconds, 'f', 3);
        if (!setAsyncMpvProperty(handle, "start", startValue.constData()))
            return failLoad(tr("libmpv rejected the resume position."));
        qInfo() << "player: resume source seconds=" << startSeconds << "stream seconds=" << streamStartSeconds;
    }
#ifdef Q_OS_ANDROID
    const QUrl contentUrl(session.url);
    if (!m_localPlaylist && contentUrl.scheme() == QLatin1String("content")) {
        const LentFile lent = LentFile::open(contentUrl);
        if (!lent || lseek(lent.file->handle(), 0, SEEK_SET) == static_cast<off_t>(-1))
            return failLoad(tr("The downloaded file could not be opened for seekable playback. Check folder access."));
        urlBytes = lent.location();
        m_lentFiles.push_back(lent);
    }
#endif
    m_levelling = {};
    m_replayGain = {};
    if (m_volumeLevelling && (m_localPlaylist || m_mediaKind == QLatin1String("audio"))
        && mpv_hook_add(handle, 0, "on_loaded", 0) < 0)
        return failLoad(tr("libmpv rejected the playback settings."));
    if (m_localPlaylist) {
        // A cover is artwork, not a picture to open a video output for.
        if (!setAsyncMpvProperty(handle, "audio-display", "no"))
            return failLoad(tr("libmpv rejected the playback settings."));
        // Hold mpv before it advances to the next entry so a failed audio
        // filter can restart this one without skipping or stopping its successor.
        if (mpv_hook_add(handle, 0, "on_after_end_file", 0) < 0)
            return failLoad(tr("mpv could not open the local playlist or files."));
        // A link plays over the same transport, which takes later news only
        // for a play it was told of. mpv answers both in order.
        if (m_sessionThreadedStreaming) {
            m_transportCore = m_mpvEventGeneration;
            if (MpvTransport::configure(
                    handle, m_session, m_sessionStreamingOptions, {}, {}, ++m_transportEpoch, kQueuedSetReply)
                < 0)
                return failTransportLoad(true);
            updateBackgroundNetwork();
        }
        return sendPlaylistEdit();
    }
    if (MpvOptionProfile::forcesHls(session) && mpv_hook_add(handle, 0, "on_preloaded", 0) < 0)
        return failLoad(tr("libmpv rejected the playback settings."));
    QByteArray loadFileOptions = MpvOptionProfile::loadFileOptions(session, m_starfishVideoOutput);
    m_levelling = MpvOptionProfile::levelling(
        m_volumeLevelling, m_mediaKind == QLatin1String("audio"), session.albumInOrder, session.loudness);
    if (m_levelling.source != MpvOptionProfile::Levelling::Off) {
        if (!loadFileOptions.isEmpty())
            loadFileOptions += ',';
        loadFileOptions += m_levelling.options();
    }
    m_networkTimer.start();
    QByteArrayList loadCommand { QByteArrayLiteral("loadfile"), urlBytes, QByteArrayLiteral("replace"),
        QByteArrayLiteral("-1") };
    if (!loadFileOptions.isEmpty())
        loadCommand.append(loadFileOptions);
    routeLoad(
        std::move(loadCommand), [this](QByteArrayList command) { configureTransportForLoad(std::move(command)); });
}

void PlayerController::routeLoad(QByteArrayList command, std::function<void(QByteArrayList)> submit)
{
    if (command.first() != "loadfile")
        return submit(std::move(command));
    const auto path = QString::fromUtf8(command.at(1));
    const bool local = !usesUserMpvConfig() && !namesAudio(path) && QUrl(path).scheme().size() < 2
        && (!m_localPlaylist || !m_playlistEdits.first().file.lent);
    if (!local && !isHttpUrl(path))
        return submit(std::move(command));
    const auto appendOption = [](QByteArrayList& args, const QByteArray& option) {
        if (args.size() == 3)
            args.append("-1");
        if (args.size() == 4)
            args.append(QByteArray());
        if (!args.last().isEmpty())
            args.last() += ',';
        args.last() += option;
    };
    const auto current = [this, generation = m_playGeneration] {
        return generation == m_playGeneration && m_sessionActive && m_mpvLifecycle.handle();
    };
    const QUrl url = QUrl::fromEncoded(command.at(1));
    // A restriction forces mpv to use curl. With Optimized streaming off,
    // leave standard mpv networking unchanged, including its redirects.
    const bool checkHome = !local && m_sessionThreadedStreaming;
    const auto load = [this, url, current, appendOption, checkHome, submit](QByteArrayList args, bool proxied) {
        if (!checkHome)
            return submit(std::move(args));
        HomeNetwork::playbackHome(url, proxied, this,
            [current, appendOption, submit, args = std::move(args)](HomeNetwork::Place place) mutable {
                if (!current())
                    return;
                appendOption(args, place == HomeNetwork::Place::Home ? "curl-allow-home=yes" : "curl-allow-home=no");
                submit(std::move(args));
            });
    };
    if (!local && m_adoptedMpvMetadata && m_adoptedMpvMetadata->explicitProxy)
        return load(std::move(command), true);
    const auto reject = [this](const QString& reason) {
        if (m_localPlaylist && !m_playlistEdits.isEmpty() && !m_playlistEdits.first().opening)
            return playlistEditAnswered(false);
        failLoad(reason);
    };
    // A blocked system lookup cannot be cancelled. Resume the original
    // load without a proxy and ignore any answer that arrives afterwards.
    auto *deadline = new QTimer(this);
    deadline->setSingleShot(true);
    deadline->setTimerType(Qt::PreciseTimer);
    connect(deadline, &QTimer::timeout, this, [deadline, current, command, load] {
        deadline->deleteLater();
        if (current())
            load(command, false);
    });
    if (local) {
        // A network folder may never answer. Keep fuzzy matching on timeout.
        deadline->start(300);
        auto *scan = new QFutureWatcher<bool>(deadline);
        connect(scan, &QFutureWatcherBase::finished, deadline,
            [scan, deadline, current, appendOption, command = std::move(command),
                submit = std::move(submit)]() mutable {
                if (!deadline->isActive())
                    return;
                deadline->stop();
                deadline->deleteLater();
                if (!current())
                    return;
                if (scan->result())
                    appendOption(command, "sub-auto=all");
                submit(std::move(command));
            });
        scan->setFuture(Async::driveTask([path] { return MpvOptionProfile::onlyVideoInFolder(path); }));
        return;
    }
    deadline->start(HomeNetwork::proxyWaitMs);
    HomeNetwork::playbackProxy(url, deadline,
        [this, deadline, current, reject, appendOption, load, command = std::move(command)](
            const QNetworkProxy& proxy) mutable {
            if (!deadline->isActive())
                return;
            deadline->stop();
            deadline->deleteLater();
            if (!current())
                return;
            if (proxy.type() != QNetworkProxy::NoProxy) {
                QUrl endpoint;
                const bool socks = proxy.type() == QNetworkProxy::Socks5Proxy;
                endpoint.setScheme(socks ? QStringLiteral("socks5h") : QStringLiteral("http"));
                endpoint.setHost(proxy.hostName());
                endpoint.setPort(proxy.port());
                if ((!socks && proxy.type() != QNetworkProxy::HttpProxy
                        && proxy.type() != QNetworkProxy::HttpCachingProxy)
                    || !endpoint.isValid() || endpoint.host().isEmpty() || !proxy.port()) {
                    return reject(tr("Playback needs an HTTP or SOCKS5 proxy that does not require a password."));
                }
                appendOption(command, "http-proxy=" + endpoint.toEncoded());
                m_usingSystemProxy = true;
            }
            load(std::move(command), proxy.type() != QNetworkProxy::NoProxy);
        });
}

void PlayerController::configureTransportForLoad(QByteArrayList loadCommand)
{
    auto *handle = m_mpvLifecycle.handle();
    if (!handle)
        return;
    const quint64 serial = ++m_transportReplySerial;
    Q_ASSERT((serial & kMpvReplyKindMask) == 0);
    const qint64 epoch = m_sessionThreadedStreaming ? ++m_transportEpoch : 0;
    m_pendingTransportLoads.insert(serial, { m_mpvEventGeneration, m_playGeneration, epoch, std::move(loadCommand) });
    if (!m_sessionThreadedStreaming) {
        submitTransportLoad(serial);
        return;
    }
    m_transportCore = m_mpvEventGeneration;
    if (MpvTransport::configure(handle, m_session, m_sessionStreamingOptions, m_networkOrigin,
            m_sessionNetworkProfile.value(QStringLiteral("transport-samples")).toList(), epoch,
            kTransportConfigureReply | serial)
        < 0) {
        m_pendingTransportLoads.remove(serial);
        failTransportLoad(true);
    }
}

void PlayerController::submitTransportLoad(quint64 serial)
{
    auto pending = m_pendingTransportLoads.find(serial);
    if (pending == m_pendingTransportLoads.end())
        return;
    if (pending->coreGeneration != m_mpvEventGeneration || pending->playGeneration != m_playGeneration
        || (pending->epoch && pending->epoch != m_transportEpoch)) {
        m_pendingTransportLoads.erase(pending);
        return;
    }
    QList<const char *> args;
    args.reserve(pending->command.size() + 1);
    for (const QByteArray& arg : std::as_const(pending->command))
        args.append(arg.constData());
    args.append(nullptr);
    const int error = mpv_command_async(m_mpvLifecycle.handle(), kTransportLoadReply | serial, args.data());
    pending->command.clear();
    if (error < 0) {
        m_pendingTransportLoads.erase(pending);
        failTransportLoad(false);
    }
}

void PlayerController::failTransportLoad(bool configuration)
{
    failLoad(configuration ? tr("libmpv rejected the streaming policy.") : tr("libmpv rejected the playback URL."));
}

void PlayerController::failLoad(const QString& message)
{
    m_mpvLifecycle.cancelFileLoad();
    m_errorText = message;
    // The END_FILE order: the stop report may synchronously start a successor,
    // so the teardown is scheduled against this core before it goes out. A
    // successor retires the core itself, and the timer then finds it gone.
    scheduleMpvTeardown();
    stopProgressReporting(true);
}

QString PlayerController::streamProblem() const
{
    return m_usingSystemProxy
        ? tr("The film could not open through the system proxy. Check whether it requires a password.")
        : QString::fromLatin1(PlaybackFailurePolicy::kBrokenStreamMessage);
}

// mpv gives a file that will not open five seconds, but a piece of a stream
// fifteen, as if earlier pieces still played. Before the first picture nothing
// does, and a fresh stream from the server may be what helps.
void PlayerController::refuseOpening(int status)
{
    if (!m_sessionActive || m_fileLoaded || m_localPlaylist || m_conversionEnded || m_session.live
        || !isHttpUrl(m_session.url))
        return;
    qWarning() << "player: the stream does not open, the server answers" << status;
    m_mpvLifecycle.cancelFileLoad();
    m_errorText = streamProblem();
    scheduleMpvTeardown();
    stopProgressReporting(true, false, false, status);
}

// A film whose core no longer answers, or never gets ready, ends like any other
// that cannot play. The limit is longer than a sleeping disk needs, and counts
// only while mpv owes an answer: a question it refused is asked again. It begins
// anew with whatever mpv does, and once the app or the computer has been away.
void PlayerController::checkMpvAnswers()
{
    auto *handle = m_mpvLifecycle.handle();
    if (!m_sessionActive || (!handle && !m_mpvPreparationContinuation))
        return m_aliveTimer.stop();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool hidden = QGuiApplication::applicationState() <= Qt::ApplicationHidden;
    if (std::abs(now - std::exchange(m_aliveCheckedMs, now)) > 2 * kAliveMs || hidden
        || (m_mpvPreparation && m_mpvPreparation->stepped.exchange(false)))
        m_aliveMisses = 0;
    if (hidden)
        return;
    if (m_aliveMisses > 0 || !handle || mpv_get_property_async(handle, 0, "pause", MPV_FORMAT_FLAG) >= 0)
        ++m_aliveMisses;
    if (m_aliveMisses <= kAliveMisses)
        return;
    m_mpvPreparationContinuation = {};
    destroyIdleMpv("it never got ready");
    failLoad(tr("The video player stopped responding."));
}

void PlayerController::loadLocalFiles(const QList<LocalFile>& files, std::optional<double> start)
{
    double startSeconds = start.value_or(0);
    for (const LocalFile& entry : files) {
        const QUrl& url = entry.url;
        QByteArray path;
        QByteArrayList options;
        bool playlist = false;
        if (LentFile::is(url)) {
            // Only this file was lent. A list or an index inside it could name
            // anything else Spool may read, so mpv follows nothing it names.
            path = entry.lent.location();
            options.append("access-references=no");
        } else {
            path = (url.isLocalFile() ? url.toLocalFile() : url.toString(QUrl::FullyEncoded)).toUtf8();
            // A live link is one stream, even if it ends in .m3u8.
            const QString suffix = QFileInfo(url.path()).suffix().toLower();
            playlist = url.isLocalFile()
                && (suffix == QStringLiteral("m3u") || suffix == QStringLiteral("m3u8")
                    || suffix == QStringLiteral("pls"));
        }
        // mpv advances on its own. Resume and levelling must belong to the entry.
        if (!playlist && startSeconds >= 0.001)
            options.append("start=" + QByteArray::number(startSeconds, 'f', 3));
        startSeconds = 0;
        const bool audio = namesAudio(entry.lent ? entry.lent.name : looseTitle(url));
        // Links go straight to the playlist, bypassing the provider load.
        // Keep the wait on each network film, including later appends.
        if (m_starfishVideoOutput && !audio && !entry.lent && !url.isLocalFile()) {
            PlaybackSession link;
            link.url = url.toString(QUrl::FullyEncoded);
            const auto wait = MpvOptionProfile::loadFileOptions(link, true);
            if (!wait.isEmpty())
                options.append(wait);
        }
        const auto level = MpvOptionProfile::levelling(m_volumeLevelling, audio, false, {});
        if (level.source != MpvOptionProfile::Levelling::Off)
            options.append(level.options());
        QByteArrayList command { playlist ? "loadlist" : "loadfile", path, "append" };
        if (!options.isEmpty())
            command += { "-1", options.join(',') };
        m_playlistEdits.append({ .command = std::move(command), .file = entry, .opening = start.has_value() });
    }
    m_playlistEdits.last().endsBatch = true;
    if (start)
        m_playlistEdits.append({ .command = { "playlist-play-index", "0" }, .opening = true });
}

bool PlayerController::appendLocalFiles(const QList<QUrl>& urls)
{
    if (!m_localPlaylist || !m_sessionActive || urls.isEmpty())
        return false;
    const bool idle = m_playlistEdits.isEmpty();
    loadLocalFiles(localFiles(urls));
    if (idle)
        readLocalPlaylist();
    return true;
}

void PlayerController::queuePlaylistEdit(PlaylistEdit edit)
{
    if (!m_localPlaylist || !m_sessionActive)
        return;
    m_playlistEdits.append(std::move(edit));
    if (m_playlistEdits.size() == 1)
        readLocalPlaylist();
}

// loadlist can finish after commands submitted behind it. Only its reply
// lets the next edit resolve the viewer's rows against mpv's new list.
void PlayerController::sendPlaylistEdit()
{
    ++m_playlistSerial;
    const auto& edit = m_playlistEdits.first();
    auto command = edit.command;
    const auto indexOf = [this](const QString& id) {
        for (qsizetype i = 0; i < m_mpvPlaylist.size(); ++i) {
            if (m_mpvPlaylist[i].toMap().value("id").toString() == id)
                return i;
        }
        return qsizetype(-1);
    };
    if (command.size() == 1) { // The index still needs filling in.
        const auto index = indexOf(edit.entryId);
        const auto beside = edit.beside.isEmpty() ? 0 : indexOf(edit.beside);
        if (index < 0 || beside < 0)
            return playlistEditAnswered(false);
        command.append(QByteArray::number(index));
        if (!edit.beside.isEmpty())
            command.append(QByteArray::number(beside + edit.after));
    } else if (edit.file.lent)
        m_lentFiles.push_back(edit.file.lent);
    else if (LentFile::is(edit.file.url))
        return playlistEditAnswered(false);
    else if (edit.opening && edit.file.url.isEmpty()) {
        if (m_mpvPlaylist.isEmpty())
            return failLoad(tr("The local playlist contains no playable entries."));
        m_networkTimer.start();
    }
    routeLoad(std::move(command), [this](const QByteArrayList& routed) {
        if (!mpvCommand(routed, kPlaylistEditReply))
            playlistEditAnswered(false);
    });
}

void PlayerController::playlistEditAnswered(bool accepted)
{
    const auto edit = m_playlistEdits.takeFirst();
    if (!edit.file.url.isEmpty()) {
        if (accepted)
            m_addedFiles.append(edit.file.url);
        else
            m_refusedFiles.append(edit.file.lent.name.isEmpty() ? looseTitle(edit.file.url) : edit.file.lent.name);
        // Avoid reading the growing list once per file. Publish what
        // succeeded before a list that could take a long time to open.
        if (accepted && !edit.endsBatch && m_playlistEdits.first().command.first() != "loadlist")
            return sendPlaylistEdit();
    } else if (edit.opening && !accepted)
        return failLoad(tr("mpv could not start the local playlist."));
    readLocalPlaylist();
    if (edit.endsBatch)
        emit localFilesLoaded(std::exchange(m_addedFiles, {}), std::exchange(m_refusedFiles, {}), edit.opening);
}

void PlayerController::readLocalPlaylist()
{
    // Releasing the picture of a core that is gone runs events, such as a media key.
    auto *handle = m_mpvLifecycle.handle();
    if (!handle)
        return;
    const auto serial = ++m_playlistSerial;
    if (mpv_get_property_async(handle, kPlaylistReply | serial, "playlist", MPV_FORMAT_NODE) < 0)
        // A full event queue can accept the question once it drains.
        QTimer::singleShot(kAliveMs, this, [this, serial, generation = m_mpvEventGeneration] {
            if (generation == m_mpvEventGeneration && m_sessionActive && serial == m_playlistSerial)
                readLocalPlaylist();
        });
}

void PlayerController::setLocalPlaylist(const QVariantList& playlist)
{
    m_mpvPlaylist = playlist;
    releaseLentFiles();
    if (!m_playlistEdits.isEmpty())
        sendPlaylistEdit();
    // Drawing a long list takes longer than a held key waits. Its next step
    // brings the list again.
    if (m_playlistEdits.isEmpty() || m_playlistEdits.first().command.first() != "playlist-move")
        refreshLocalPlaylist();
}

// The list as the viewer sees it, from mpv's own as it was last read.
void PlayerController::refreshLocalPlaylist()
{
    if (!m_localPlaylist)
        return;
    QVariantList entries;
    for (const QVariant& value : std::as_const(m_mpvPlaylist)) {
        QVariantMap row = value.toMap();
        const QString filename = row.value(QStringLiteral("filename")).toString();
        const bool current = row.value(QStringLiteral("id")).toString() == QString::number(m_localEntryId);
        const bool fromList = row.remove(QStringLiteral("playlist-path"));
        if (current)
            m_localEntryFromList = fromList;
        row.insert(QStringLiteral("current"), current);
        if (!row.contains(QStringLiteral("title"))) {
            const QUrl link(filename);
            QString title = link.host().isEmpty() ? QFileInfo(filename).fileName() : looseTitle(link);
            for (const LentFile& lent : m_lentFiles) {
                if (filename == QString::fromUtf8(lent.location()))
                    title = lent.name;
            }
            row.insert(QStringLiteral("title"), title);
        }
        row.insert(QStringLiteral("audio"),
            current ? m_mediaKind == QLatin1String("audio")
                    : namesAudio(row.value(QStringLiteral("title")).toString()));
        entries.append(row);
        // An entry that a list brought along can begin before the list is read.
        if (current && m_session.url != filename) {
            m_session.url = filename;
            updateStreamingMemoryInterval();
            m_title = row.value(QStringLiteral("title")).toString();
            emit playbackStateChanged();
        }
    }
    if (entries != m_localPlaylistEntries) {
        m_localPlaylistEntries = entries;
        emit localPlaylistChanged();
    }
}

// Gives back the lent files that mpv no longer lists and does not play.
void PlayerController::releaseLentFiles()
{
    const auto unlisted = [this](const LentFile& lent) {
        return std::none_of(m_mpvPlaylist.cbegin(), m_mpvPlaylist.cend(), [&](const QVariant& entry) {
            return entry.toMap().value(QStringLiteral("filename")).toString().toUtf8() == lent.location();
        });
    };
    // START_FILE and END_FILE arrive in order with the list replies. A
    // removed entry may still be playing until its END_FILE arrives.
    const QByteArray playing = m_localEntryId >= 0 ? m_session.url.toUtf8() : QByteArray();
    std::erase_if(m_lentFiles, [&](const LentFile& lent) { return unlisted(lent) && lent.location() != playing; });
}

// What a loose file turned out to hold.
void PlayerController::setMediaKind(const QString& kind)
{
    if (m_mediaKind == kind)
        return;
    m_mediaKind = kind;
    updateStreamingMemoryInterval();
    // Only video can strain the renderer.
    if (kind == QLatin1String("audio"))
        resetRenderStrain();
    else if (const auto core = m_withoutRenderer.lock(); core && core == m_mpvLifecycle.core()) {
        m_withoutRenderer.reset();
        auto *item = MpvVideoItem::instance();
        if (!item)
            return losePicture();
        item->setMpvHandle(core);
        item->whenRenderContextReady(this, 5000, [this, generation = m_mpvEventGeneration](bool ready) {
            if (generation != m_mpvEventGeneration || !m_sessionActive)
                return;
            if (!ready || !setAsyncMpvProperty(m_mpvLifecycle.handle(), "vid", "auto"))
                losePicture();
        });
    }
    refreshLocalPlaylist();
    emit playbackStateChanged();
}

void PlayerController::beginLocalEntry(qint64 entryId)
{
    // Only an internal retry suppresses END_FILE and keeps the current id.
    if (entryId != m_localEntryId)
        m_audioFilterRetryEntry = -1;
    const qint64 startTicks = m_localEntryStarted && entryId != m_localEntryId ? 0 : m_session.startTimeTicks;
    m_localEntryStarted = true;
    if (entryId != m_localEntryId)
        emit titleReplaced();
    m_localEntryId = entryId;
    m_localEntryFromList = false;
    refreshLocalPlaylist();
    m_session = {};
    m_session.itemId = QStringLiteral("local-playlist:") + QString::number(entryId);
    m_session.startTimeTicks = startTicks;
    for (const QVariant& value : std::as_const(m_localPlaylistEntries)) {
        const QVariantMap entry = value.toMap();
        if (entry.value(QStringLiteral("id")).toString() != QString::number(entryId))
            continue;
        m_session.url = entry.value(QStringLiteral("filename")).toString();
        m_title = entry.value(QStringLiteral("title")).toString();
        break;
    }
    updateStreamingMemoryInterval();
    m_timeline.setSession(m_session);
    m_segmentTracker.reset();
    setSegmentPrompt({});
    m_segmentSeekFrom.reset();
    m_forwardClickFrom.reset();
    m_positionTracker.reset(static_cast<double>(startTicks) / 10000000.0);
    m_fileLoaded = false;
    setBufferedRange({});
    m_seekable = false;
    m_seekDispatchReady = false;
    m_pendingSeek = false;
    m_pendingSeekFlags.clear();
    m_initialTrackSelectionPending = false;
    m_initialSubtitleAdds = 0;
    m_seeking = m_mpvSeeking = false;
    m_buffering = false;
    m_errorText.clear();
    if (secondarySubtitleIndex() > 0)
        selectSecondarySubtitle(0);
    m_tracks.resetForPlayback();
    m_fileAudioDelayMs = 0;
    m_subtitleDelayMs = 0;
    applyMpvRuntimeOption(MpvRuntimeOption::AudioDelay, MpvOptionApplyMode::Runtime, m_mpvLifecycle.handle());
    applyMpvRuntimeOption(MpvRuntimeOption::SubtitleDelay, MpvOptionApplyMode::Runtime, m_mpvLifecycle.handle());
    resetRenderStrain();
    emit fileAudioDelayMsChanged();
    emit effectiveAudioDelayMsChanged();
    emit subtitleDelayMsChanged();
    notifyPositionChanged();
    emit tracksChanged();
    emit chaptersChanged();
    emit playbackStateChanged();
}

void PlayerController::selectLocalPlaylistEntry(const QString& entryId)
{
    queuePlaylistEdit({ .command = { "playlist-play-index" }, .entryId = entryId });
}

void PlayerController::stepLocalPlaylist(int direction)
{
    queuePlaylistEdit({ .command = { direction > 0 ? "playlist-next" : "playlist-prev", "weak" } });
}

bool PlayerController::moveLocalPlaylistRange(int from, int count, int to, bool continuing)
{
    // A drag or held key can take another step before mpv has answered
    // the first. Its row numbers follow the grab, not the last reply.
    if (!continuing)
        m_grabbedOrder = m_localPlaylistEntries;
    if (!m_localPlaylist || count <= 0 || from < 0 || to < 0 || from + count > m_grabbedOrder.size()
        || to + count > m_grabbedOrder.size())
        return false;
    const auto id = [this](int index) { return m_grabbedOrder[index].toMap().value("id").toString(); };
    // Working back to front when moving down keeps the block in order
    // around the same neighbour, even if other rows appeared in the meantime.
    const bool after = from < to;
    const QString beside = id(after ? to + count - 1 : to);
    for (int offset = 0; from != to && offset < count; ++offset)
        queuePlaylistEdit({ .command = { "playlist-move" },
            .entryId = id(from + (after ? count - 1 - offset : offset)),
            .beside = beside,
            .after = after });
    auto first = m_grabbedOrder.begin();
    std::rotate(first + std::min(from, to), first + (after ? from + count : from), first + std::max(from, to) + count);
    return true;
}

void PlayerController::removeLocalPlaylistEntry(const QString& entryId)
{
    queuePlaylistEdit({ .command = { "playlist-remove" }, .entryId = entryId });
}

void PlayerController::setMediaSegments(const QString& itemId, const std::vector<MediaSegment>& segments)
{
    if (!m_sessionActive || itemId != m_session.itemId)
        return;

    m_session.segments = segments;
    m_segmentTracker.setSegments(m_session.segments);
    updateMediaSegment();
}

void PlayerController::setAutoSkipSegments(bool intro, bool credits)
{
    m_segmentTracker.setAutoSkip(intro, credits);
    updateMediaSegment();
}

void PlayerController::setGroupPlaybackActive(bool active)
{
    if (m_groupPlaybackActive == active)
        return;
    m_groupPlaybackActive = active;
    updateMediaSegment();
}

void PlayerController::togglePause()
{
    qInfo() << "player: toggle pause requested";
    if ((!m_mpvLifecycle.handle() || m_conversionEnded) && m_sessionActive) {
        setPaused(!pauseRequested());
        return;
    }
    m_pauseCommandSerial = (m_pauseCommandSerial + 1) & kMpvReplySerialMask;
    m_pauseCommandState.clear();
    mpvCommand({ QByteArrayLiteral("no-osd"), QByteArrayLiteral("cycle"), QByteArrayLiteral("pause") });
}

void PlayerController::pauseForInterruption()
{
    const bool playing = sessionActive() && !pauseRequested();
    setPaused(true);
    m_interruptedPause.reset();
    if (playing)
        m_interruptedPause.emplace(m_playGeneration, m_pauseCommandSerial);
}

bool PlayerController::pausedForInterruption() const
{
    // Even another Pause while already paused (Siri or route loss) replaces
    // the interruption's request. A new play or a stop replaces the session.
    return sessionActive() && m_interruptedPause == std::pair { m_playGeneration, m_pauseCommandSerial };
}

bool PlayerController::takeInterruptionResume(bool permitted, bool foreground)
{
    const bool resume = permitted && pausedForInterruption() && (foreground || mediaKind() == QStringLiteral("audio"));
    m_interruptedPause.reset();
    return resume;
}

void PlayerController::setPaused(bool paused)
{
    if (!m_sessionActive)
        return;
    m_pauseRequestClock.restart();
    qInfo() << "player: pause requested" << paused;
    const bool wasPaused = pauseRequested();
    m_pauseCommandSerial = (m_pauseCommandSerial + 1) & kMpvReplySerialMask;
    m_pauseCommandTarget = paused;
    m_pauseCommandRetried = false;
    m_pauseCommandState.clear();
    if (m_conversionEnded) {
        // The old stream stays still. The new one takes this over.
        m_pauseCommandState = QStringLiteral("queued");
        if (wasPaused && !paused && !m_replacingConversion) {
            m_replacingConversion = true;
            emit playbackSeekOutsideStream(m_session.itemId, resumeTicks());
        }
        return;
    }
    if (m_mpvLifecycle.handle()) {
        sendMpvPauseRequest();
        QTimer::singleShot(2000, this, [this, serial = m_pauseCommandSerial, generation = m_mpvEventGeneration] {
            if (generation != m_mpvEventGeneration || serial != m_pauseCommandSerial || !m_sessionActive
                || m_pauseCommandRetried || m_paused == m_pauseCommandTarget || !mpvPauseRequestPending())
                return;
            // Reassert the latest idempotent intent if neither observation nor
            // the asynchronous reply settled it. Ignore replies to the old write.
            m_pauseCommandSerial = (m_pauseCommandSerial + 1) & kMpvReplySerialMask;
            m_pauseCommandRetried = true;
            sendMpvPauseRequest();
        });
    }
    // File loading applies the current initial pause on the adopted core.
    if ((!m_mpvLifecycle.handle() || !m_fileLoaded) && m_paused != paused) {
        m_paused = paused;
        notifyPlaybackStateChanged();
    }
}

// None of the pieces still to come exist any more, and mpv would skip them all
// to the end. While paused, the picture can stay until the viewer goes on.
void PlayerController::noteConversionEnded()
{
    if (!m_sessionActive || m_session.live || !m_session.converted() || std::exchange(m_conversionEnded, true))
        return;
    qInfo() << "player: the server ended the conversion";
    // mpv can clear seeking before the viewer's jump has landed.
    if (pauseRequested() && !m_seeking && !m_positionTracker.seekInFlight())
        return;
    m_replacingConversion = true;
    const qint64 positionTicks = resumeTicks();
    mpvCommand({ QByteArrayLiteral("stop") });
    emit playbackSeekOutsideStream(m_session.itemId, positionTicks);
}

bool PlayerController::mpvPauseRequestPending() const
{
    return m_pauseCommandState == QStringLiteral("queued") || m_pauseCommandState == QStringLiteral("reading")
        || m_pauseCommandState == QStringLiteral("requeued");
}

void PlayerController::sendMpvPauseRequest()
{
    int pauseFlag = m_pauseCommandTarget;
    const int error = mpv_set_property_async(
        m_mpvLifecycle.handle(), kPauseSetReply | m_pauseCommandSerial, "pause", MPV_FORMAT_FLAG, &pauseFlag);
    m_pauseCommandState = error < 0 ? QStringLiteral("queue-error")
        : m_pauseCommandRetried     ? QStringLiteral("requeued")
                                    : QStringLiteral("queued");
    if (error < 0)
        qWarning() << "player: could not queue pause property update:" << mpv_error_string(error);
}

void PlayerController::applyMpvPauseState(bool paused)
{
    // The idle core can report its initial pause while setup waits for the
    // surface. The file-loaded event reads the actual state of the new file.
    if (!m_fileLoaded || m_paused == paused)
        return;
    qInfo() << "player: pause state changed" << paused;
    m_paused = paused;
    m_pausedSinceOpen = true;
    if (!paused)
        m_checkpointSeconds.reset();
    if (m_progressTimer.isActive())
        m_progressTimer.start(paused ? kPausedReportMs : kPlayingReportMs);
    // A pause freezes the UI estimate. Read the final playback position even
    // when mpv has no later frames to trigger a time-pos observation.
    m_pauseReportPending = true;
    refreshPositionThenReport(paused ? "pause" : "unpause");
    notifyPlaybackStateChanged();
}

void PlayerController::reportForBackground()
{
    // A pause asked for on the way out may not have reached mpv yet.
    reportProgressNow(pauseRequested(), true, QStringLiteral("background"));
    m_reporter.keepPlace();
}

void PlayerController::prepareForBackground()
{
    if (!platformUsesBackgroundPlaybackPolicy())
        return;
    if (!m_sessionActive) {
        m_idleMpvPreparationEnabled = false;
        m_idleMpvPreparationScheduled = false;
        destroyIdleMpv("background");
        return;
    }
    qInfo() << "player: playback position snapshot background"
            << "position=" << m_positionTracker.position();
}

void PlayerController::teardownForBackground()
{
    m_inBackground = true;
    prepareForBackground();
    if (!m_sessionActive)
        return;
    // A transient hidden state during surface handoff must not tear down
    // ordinary playback. A real background transition outlasts this timer,
    // at which point Starfish must release the system media pipeline.
    qInfo() << "player: scheduling teardown for background/hidden app state";
    m_backgroundTeardownTimer.start();
}

void PlayerController::resyncForForeground()
{
    if (!m_inBackground && !platformUsesBackgroundPlaybackPolicy())
        return;
    m_inBackground = false;
    m_idleMpvPreparationEnabled = platformIdleMpvPreparationEnabled();
    scheduleIdleMpvPreparation();
    if (m_backgroundTeardownTimer.isActive()) {
        m_backgroundTeardownTimer.stop();
        qInfo() << "player: cancelled transient background teardown";
    }
    if (!m_visible)
        return;

    qInfo() << "player: foreground position resync requested";
    requestMpvPositionRefresh("foreground");

    for (int delayMs : { 250, 1000, 2500 }) {
        QTimer::singleShot(delayMs, this, [this]() {
            if (!m_visible)
                return;
            requestMpvPositionRefresh("foreground-delayed");
        });
    }
}

void PlayerController::seekBack()
{
    beginRelativeSeekCommand(-kSeekStepSeconds);
}

void PlayerController::seekForward()
{
    beginRelativeSeekCommand(kSeekStepSeconds);
}

void PlayerController::seek(double seconds)
{
    if (!std::isfinite(seconds))
        return;
    if (m_sessionActive)
        emit seekRequested();
    keepInStep(seconds);
}

void PlayerController::seekTimeline(double seconds)
{
    if (!std::isfinite(seconds))
        return;
    const double target = m_positionTracker.clamp(seconds);
    const double from = positionSeconds();
    // mpv stamps every profile in a snapshot with the current path's
    // shortest round trip. A saved profile may be from a different line.
    const auto samples = m_networkMetrics.value(QStringLiteral("transport-samples")).toList();
    const double delay = samples.value(0).toMap().value(QStringLiteral("path-rtt-ms")).toDouble();
    if (!(delay >= 100) || (target >= from && target - from <= m_keyframeInterval))
        return seek(seconds);
    const bool cached = std::any_of(m_seekRanges.cbegin(), m_seekRanges.cend(), [&](const QPointF& range) {
        return m_timeline.sourceSeconds(range.x()) <= target && target <= m_timeline.sourceSeconds(range.y());
    });
    double rate = m_networkMetrics.value(QStringLiteral("capacity-bytes-per-second")).toDouble();
    const double bitrate
        = m_session.sourceBitrate > 0 ? m_session.sourceBitrate : m_networkVideoBitrate + m_networkAudioBitrate;
    if (!(rate > 0)) {
        qint64 newest = 0;
        const auto samples = m_sessionNetworkProfile.value(QStringLiteral("transport-samples")).toList();
        for (const auto& value : samples) {
            const auto sample = value.toMap();
            const auto date = sample.value(QStringLiteral("updated-at-ms")).toLongLong();
            const auto demand = sample.value(QStringLiteral("demand-bps")).toDouble();
            if (sample.value(QStringLiteral("winner")).toBool() && date > newest && bitrate >= .67 * demand
                && bitrate <= 1.5 * demand) {
                rate = sample.value(QStringLiteral("ordered-bytes-per-second")).toDouble();
                newest = date;
            }
        }
    }
    if (!m_sessionActive || m_session.live || m_session.playMethod == QLatin1String("Transcode")
        || !isHttpUrl(m_session.url) || m_seekRanges.isEmpty()
        || !seekTimelineByKeyframe(cached, m_keyframeInterval, bitrate, rate))
        return seek(seconds);
    emit seekRequested();
    if (beginSeekCommand(target, QByteArrayLiteral("absolute+keyframes")) && target > from)
        m_forwardClickFrom = from;
}

void PlayerController::keepInStep(double seconds)
{
    if (!std::isfinite(seconds))
        return;

    const double clampedSeconds = m_positionTracker.clamp(seconds);
    qInfo() << "player: absolute exact seek" << clampedSeconds;
    beginSeekCommand(clampedSeconds, QByteArray("absolute+exact"));
}

void PlayerController::previewSeekBy(double deltaSeconds)
{
    beginRelativeSeekCommand(deltaSeconds);
}

namespace {

    // mpv's own stats page, laid out the way its stats script lays it out and
    // formatted by mpv's property expansion, so the readings are mpv's rather
    // than a re-derivation of them. Audio playback runs without a video output
    // and so without an OSD to draw the real page on; this is how it reaches a
    // window that has to paint the page itself.
    constexpr const char *kStatsTemplate = "${?filename:File: ${filename}\n}"
                                           "${?file-format:Format: ${file-format}}"
                                           "${?file-size:   Size: ${file-size}}"
                                           "${?duration:   Length: ${duration}}\n"
                                           "${?time-pos:Position: ${time-pos}"
                                           "${?percent-pos:   ${percent-pos}%}\n}"
                                           "${?video-codec:Video: ${video-codec}"
                                           "${?video-params/w:   ${video-params/w}x${video-params/h}}"
                                           "${?container-fps:   ${container-fps} fps}"
                                           "${?hwdec-current:   hwdec ${hwdec-current}}\n}"
                                           "${?audio-codec:Audio: ${audio-codec}\n}"
                                           "${?audio-params/format:   Decoded: ${audio-params/format}"
                                           "   ${audio-params/samplerate} Hz   ${audio-params/hr-channels}\n}"
                                           "${?current-ao:   Output: ${current-ao}}"
                                           "${?audio-out-params/format:   ${audio-out-params/format}"
                                           "   ${audio-out-params/samplerate} Hz   ${audio-out-params/hr-channels}}\n"
                                           "${?audio-bitrate:   Bitrate: ${audio-bitrate}}"
                                           "${?avsync:   A-V: ${avsync}}"
                                           "${?speed:   Speed: ${speed}x}\n"
                                           "${?demuxer-cache-duration:Cache: ${demuxer-cache-duration} s}"
                                           "${?demuxer-cache-state/fw-bytes:   ${demuxer-cache-state/fw-bytes} ahead}"
                                           "${?cache-speed:   ${cache-speed}}\n"
                                           "${?decoder-frame-drop-count:Dropped: ${decoder-frame-drop-count} decoder}"
                                           "${?frame-drop-count:   ${frame-drop-count} output}";

} // namespace

void PlayerController::requestMpvStatsPage()
{
    if (m_sessionActive)
        mpvCommand({ "expand-text", kStatsTemplate }, kStatsPageReply);
}

void PlayerController::toggleDebugOsd()
{
    // mpv's stats page is drawn by the video output. Audio playback has none,
    // so the flag alone is what matters there: the UI draws the page instead.
    const bool mpvDrawsStats = m_mediaKind == QStringLiteral("video");
    if (mpvDrawsStats) {
        if (!mpvCommand({ QByteArrayLiteral("script-binding"), QByteArrayLiteral("stats/display-stats-toggle") }))
            return;
    } else if (!m_sessionActive) {
        return;
    }
    m_debugOsdVisible = !m_debugOsdVisible;
    emit playbackStateChanged();
}

void PlayerController::toggleSubtitles()
{
    if (const auto target = m_tracks.toggleSubtitleTarget(m_subtitlePreferences.language))
        selectTrack(TrackKind::Subtitle, *target, *target == 0 || m_tracks.lastSubtitleChosen());
}

void PlayerController::cycleSubtitles()
{
    // Off (index 0) -> first track -> second -> ... -> last -> Off.
    if (const auto target = m_tracks.cycleSubtitleTarget())
        selectSubtitle(*target);
}

void PlayerController::enableSubtitles()
{
    if (const auto target = m_tracks.enableSubtitleTarget(m_subtitlePreferences.language))
        selectTrack(TrackKind::Subtitle, *target, false);
}

void PlayerController::cycleAudio()
{
    if (const auto target = m_tracks.cycleAudioTarget())
        selectAudio(*target);
}

QString PlayerController::playbackMethod() const
{
    return m_session.converted() ? conversionExplanation() : tr("Playing directly");
}

QString PlayerController::conversionExplanation() const
{
    const bool remux = m_session.playMethod == QLatin1String("DirectStream");
    if (!remux && m_session.playMethod != QLatin1String("Transcode"))
        return {};

    QString label = remux ? tr("Repackaged: %1") : tr("Converted: %1");
    if (m_session.codecFallback)
        return label.arg(tr("original didn’t play"));
    for (const auto& name : m_session.conversionReasons) {
        if (remux && (name == "audioCodec" || name == "audioChannels"))
            label = tr("Audio converted: %1");
        if (name == "videoCodec")
            return label.arg(tr("can’t play this video"));
        if (name == "audioCodec") {
            const auto sent = m_session.deliveredStreams.audio;
            const MediaStreamInfo *audio = nullptr;
            for (const auto& stream : m_session.mediaStreams) {
                if (stream.type != "Audio" || (sent && stream.index != *sent))
                    continue;
                if (audio)
                    return label.arg(tr("can’t play this audio"));
                audio = &stream;
            }
            static const QHash<QString, QString> formats { { "AAC", "AAC" }, { "AC3", "Dolby Digital" },
                { "EAC3", "Dolby Digital Plus" }, { "DTS", "DTS" }, { "FLAC", "FLAC" }, { "MP3", "MP3" },
                { "OPUS", "Opus" }, { "TRUEHD", "Dolby TrueHD" } };
            const auto format = audio ? formats.value(audio->codec.toUpper()) : QString {};
            return label.arg(format.isEmpty() ? tr("can’t play this audio") : tr("can’t play %1 audio").arg(format));
        }
        if (name == "container")
            return label.arg(tr("unsupported file type"));
        if (name == "bitrateLimit")
            return label.arg(tr("quality limit"));
        if (name == "resolution")
            return label.arg(tr("picture size limit"));
        if (name == "subtitlesBurnedIn")
            return label.arg(tr("subtitles added to video"));
        if (name == "audioChannels")
            return label.arg(tr("too many audio channels"));
        if (name == "hdrFormat")
            return label.arg(tr("can’t play this HDR"));
    }
    return remux ? tr("Repackaged") : tr("Converted");
}

bool PlayerController::pictureModeAvailable() const
{
    // Starfish forwards mpv's source and destination rectangles to the plane.
    // MediaCodec's direct Surface only uses those rectangles for the OSD.
    return m_mediaKind == QLatin1String("video") && (m_embeddedVideoOutput || m_starfishVideoOutput);
}

double PlayerController::videoAspect() const
{
    const bool fills = m_pictureMode == QLatin1String("fill") || m_pictureMode == QLatin1String("stretch");
    if (fills || m_videoWidth <= 0 || m_videoHeight <= 0)
        return 0;
    // mpv reports the size as it is stored, before a quarter turn.
    const double stored = double(m_videoWidth) / m_videoHeight;
    return m_videoRotation % 180 == 90 ? 1 / stored : stored;
}

void PlayerController::setPictureMode(const QString& mode)
{
    auto *handle = m_mpvLifecycle.handle();
    if (!handle || !pictureModeAvailable())
        return;
    const auto options = MpvOptionProfile::pictureOptions(mode);
    if (options.empty() || !applyAsyncOptions(handle, options))
        return;
    if (m_pictureMode != mode) {
        m_pictureMode = mode;
        updateSubtitleViewport();
        emit playbackStateChanged();
    }
}

void PlayerController::selectSecondarySubtitle(int index)
{
    const auto command = m_tracks.secondarySubtitleCommand(index);
    if (!command || !mpvCommand(*command, kTrackSetReply | ++m_trackSetSerial))
        return;
    m_tracks.applySecondarySubtitleSelection(index, m_trackSetSerial);
    updateSubtitleViewport();
    if (index > 0) {
        setAsyncMpvProperty(m_mpvLifecycle.handle(), "secondary-sub-visibility", "yes");
        setAsyncMpvDoubleProperty(m_mpvLifecycle.handle(), "secondary-sub-delay", subtitleDelayMs() / 1000.0);
    }
    emit tracksChanged();
}

// Once all of it is known: it can be switched off before the answers come.
void PlayerController::restoreSubtitleLayout()
{
    if (m_subtitleLayoutReads > 0 || secondarySubtitleIndex() > 0)
        return;
    applyAsyncOptions(m_mpvLifecycle.handle(), m_savedSubtitleLayout);
    m_savedSubtitleLayout.clear();
}

void PlayerController::selectSubtitle(int index)
{
    selectTrack(TrackKind::Subtitle, index);
}

void PlayerController::selectSubtitleStreamIndex(int streamIndex)
{
    selectStream(TrackKind::Subtitle, std::max(-1, streamIndex));
}

void PlayerController::selectAudio(int index)
{
    selectTrack(TrackKind::Audio, index);
}

void PlayerController::selectAudioStreamIndex(int streamIndex)
{
    selectStream(TrackKind::Audio, streamIndex);
}

void PlayerController::selectStream(TrackKind kind, int streamIndex)
{
    if (!m_sessionActive)
        return;
    const int row = m_tracks.rowForStream(kind, streamIndex);
    // Its row may still be on the way: the film, or its subtitle files, load.
    if (!m_fileLoaded || m_initialTrackSelectionPending || (row < 0 && m_initialSubtitleAdds > 0)) {
        awaitTrack(kind, streamIndex);
        m_initialTrackSelectionPending = true;
        return;
    }
    qInfo() << "player: selecting source stream" << streamIndex << "row" << row;
    if (row >= 0)
        selectTrack(kind, row);
}

void PlayerController::awaitTrack(TrackKind kind, int streamIndex)
{
    if (kind == TrackKind::Subtitle)
        m_rememberAwaitedSubtitle = true;
    m_tracks.awaited().of(kind) = streamIndex;
}

bool PlayerController::hasSeriesTrackContext() const
{
    return m_session.seriesTrackScope.isValid() && m_seriesTrackSource && m_api
        && m_api->reportingContext(m_session.itemId) == m_seriesTrackSource;
}

void PlayerController::noteChosenTrack(TrackKind kind, int index, bool remember)
{
    const auto preference = m_tracks.explicitTrackPreference(kind, index, remember);
    if (remember && m_sessionActive && hasSeriesTrackContext())
        emit seriesTrackPreferenceChanged(m_session.seriesTrackScope, kind, preference);
}

void PlayerController::selectTrack(TrackKind kind, int index, bool remember)
{
    auto& awaited = m_tracks.awaited().of(kind);
    const int selected = kind == TrackKind::Audio ? selectedAudioIndex() : selectedSubtitleIndex();
    if (m_sessionActive && m_tracks.needsNewStream(kind, index) && !(awaited && index == selected)) {
        const int stream = m_tracks.streamIndex(kind, index);
        if (awaited == stream)
            return;
        qInfo() << "player: the chosen track needs another stream" << stream;
        if (kind == TrackKind::Subtitle)
            m_rememberAwaitedSubtitle = remember;
        awaited = stream;
        emit awaitedTracksChanged(kind);
        return;
    }
    if (std::exchange(awaited, std::nullopt))
        emit awaitedTracksChanged(kind);
    if (!applyTrackSelection(kind, index, true))
        return;
    noteChosenTrack(kind, index, remember);
    if (!m_initialTrackSelectionPending)
        updateReportedStreamSelection(true);
    emit tracksChanged();
}

// The film's tracks are known: a choice made before that, or that this stream
// was asked for, now plays, needs another stream, or cannot be had.
void PlayerController::settleAwaitedTrack(TrackKind kind)
{
    auto& awaited = m_tracks.awaited().of(kind);
    if (!awaited)
        return;
    const int stream = *awaited;
    const int row = m_tracks.rowForStream(kind, stream);
    if (row >= 0 && !m_tracks.needsNewStream(kind, row)) {
        awaited.reset();
        if (applyTrackSelection(kind, row, true))
            noteChosenTrack(kind, row, kind != TrackKind::Subtitle || m_rememberAwaitedSubtitle);
        return;
    }
    if (row >= 0 && m_session.requestedStreams.of(kind) != stream) {
        emit awaitedTracksChanged(kind);
        return;
    }
    awaited.reset();
    const auto playing = m_tracks.playingStreams().of(kind);
    qInfo() << "player: the chosen stream did not come" << stream << "playing" << playing.value_or(-1);
    if (playing && playing != stream)
        emit trackUnavailable();
}

bool PlayerController::applyTrackSelection(TrackKind kind, int index, bool overrideSubtitleDefaults)
{
    if (kind == TrackKind::Subtitle && secondarySubtitleIndex() > 0
        && (index == 0 || index == secondarySubtitleIndex()))
        selectSecondarySubtitle(0);
    const auto command = kind == TrackKind::Audio ? m_tracks.audioCommand(index) : m_tracks.subtitleCommand(index);
    if (!command || !mpvCommand(*command, kTrackSetReply | ++m_trackSetSerial))
        return false;
    if (kind == TrackKind::Audio) {
        m_tracks.applyAudioSelection(index, m_trackSetSerial);
        platformAudioTrackChanged(index);
    } else {
        m_tracks.applySubtitleSelection(index, m_trackSetSerial);
        if (!m_tracks.subtitlesEnabled()) {
            m_window->clearOverlay();
        } else {
            // An explicit track must be visible even under global None/OnlyForced.
            if (overrideSubtitleDefaults)
                mpvCommand({ "no-osd", "set", "sub-visibility", "yes" });
            // All of a forced track is meant to be seen. Within one, mpv only knows forced pictures, and no text.
            if (overrideSubtitleDefaults || m_tracks.isForcedSubtitle(index))
                mpvCommand({ "no-osd", "set", "sub-forced-events-only", "no" });
        }
    }
    return true;
}

void PlayerController::requestInitialTrackList()
{
    // sub-add completes asynchronously. Take the inventory after all added
    // sidecars have either appeared or failed, not after merely queuing them.
    auto *handle = m_mpvLifecycle.handle();
    if (!handle || mpv_get_property_async(handle, kInitialTrackListReply, "track-list", MPV_FORMAT_NODE) < 0) {
        m_initialTrackSelectionPending = false;
        forgetAwaitedTracks();
        updateReportedStreamSelection(true);
    }
}

void PlayerController::applyParsedTracks(ParsedPlaybackTracks tracks)
{
    PlaybackTrackParser::addSourceStreams(tracks, m_session);
    m_tracks.applyParsedTracks(tracks);
    m_replayGain = tracks.replayGain;
    if (m_localPlaylist)
        m_levelling
            = MpvOptionProfile::levelling(m_volumeLevelling, !tracks.hasVideo && !tracks.audioIds.isEmpty(), false, {});
    m_imageSubtitle = tracks.imageSubtitle;
    m_anyImageSubtitle = tracks.anyImageSubtitle;
    if (selectedSubtitleIndex() <= 0 && secondarySubtitleIndex() > 0)
        selectSecondarySubtitle(0);
    updateSubtitleViewport();
}

std::optional<int> PlayerController::audioBySetting(
    const QList<MediaStreamInfo>& streams, std::optional<int> delivered) const
{
    if (personalConfig(m_mpvConfigPolicy))
        return std::nullopt;
    return PlaybackTrackParser::automaticAudioStream(streams, m_subtitlePreferences, delivered);
}

void PlayerController::chooseAudio(int row)
{
    if (!usesUserMpvConfig() && !m_tracks.explicitlySelected(TrackKind::Audio) && !m_tracks.awaited().audio && row >= 0
        && row != selectedAudioIndex() && !m_tracks.needsNewStream(TrackKind::Audio, row))
        applyTrackSelection(TrackKind::Audio, row, false);
}

void PlayerController::restoreInitialTrackSelection(int automaticAudio)
{
    m_initialTrackSelectionPending = false;
    // Stream indexes restore a selection on a restart of the SAME episode.
    // Across episodes use the remembered identity in the actual mpv inventory.
    const bool restoreByIdentity = m_session.switchingSource || hasSeriesTrackContext();
    const auto rememberedSubtitle
        = restoreByIdentity ? m_tracks.takeRememberedTrackTarget(TrackKind::Subtitle) : std::nullopt;
    if (const auto stream = m_session.restoreStreams.audio) {
        if (!m_tracks.explicitlySelected(TrackKind::Audio))
            applyTrackSelection(TrackKind::Audio, m_tracks.rowForStream(TrackKind::Audio, *stream), false);
    } else {
        const auto audio = restoreByIdentity ? m_tracks.takeRememberedTrackTarget(TrackKind::Audio) : std::nullopt;
        if (!audio || !applyTrackSelection(TrackKind::Audio, *audio, false))
            chooseAudio(automaticAudio);
    }
    if (const auto stream = m_session.restoreStreams.subtitle) {
        const int subtitle = m_tracks.rowForStream(TrackKind::Subtitle, *stream);
        if (!m_tracks.explicitlySelected(TrackKind::Subtitle))
            restoreSubtitleRow(subtitle, rememberedSubtitle == subtitle);
    } else if (rememberedSubtitle) {
        restoreSubtitleRow(*rememberedSubtitle, true);
    } else {
        chooseSubtitle();
    }
    // A new stream asked for below keeps what this one really brought.
    notePlayingStreams();
    settleAwaitedTrack(TrackKind::Audio);
    settleAwaitedTrack(TrackKind::Subtitle);
    const int secondary = m_tracks.takeSecondarySubtitleTarget();
    if (secondary > 0)
        selectSecondarySubtitle(secondary);
}

// Whether mpv's options alone cannot say which subtitle the setting means.
bool PlayerController::choosesSubtitle() const
{
    return !usesUserMpvConfig() && m_subtitlePreferences.mode != QLatin1String("None");
}

// The row the setting shows by itself, if that differs from what mpv does.
std::optional<int> PlayerController::subtitleBySetting(const PlaybackTrackState& tracks) const
{
    const auto& preferences = m_subtitlePreferences;
    if (MpvOptionProfile::choosesMarkedSubtitles(preferences))
        return tracks.markedSubtitleTarget(preferences.language);
    if (preferences.mode == QLatin1String("OnlyForced"))
        return tracks.forcedSubtitleTarget(preferences.language);
    return tracks.automaticSubtitleTarget(preferences);
}

std::optional<int> PlayerController::subtitleBySetting(
    const QList<MediaStreamInfo>& streams, std::optional<int> audio) const
{
    if (personalConfig(m_mpvConfigPolicy) || m_subtitlePreferences.mode == QLatin1String("None"))
        return std::nullopt;
    PlaybackSession source;
    source.playMethod = QStringLiteral("Transcode");
    source.mediaStreams = streams;
    ParsedPlaybackTracks parsed;
    parsed.hasVideo = true;
    for (const MediaStreamInfo& stream : streams) {
        if (stream.index == audio) {
            parsed.audioPreferences = { { PlaybackTrackParser::languageKey(stream.language), 1, false } };
            parsed.selectedAudioIndex = 0;
        }
    }
    PlaybackTrackParser::addSourceStreams(parsed, source);
    PlaybackTrackState tracks;
    tracks.applyParsedTracks(parsed);
    const int row = subtitleBySetting(tracks).value_or(0);
    return row > 0 ? std::optional(tracks.streamIndex(TrackKind::Subtitle, row)) : std::nullopt;
}

void PlayerController::chooseSubtitle()
{
    if (!choosesSubtitle() || m_tracks.explicitlySelected(TrackKind::Subtitle))
        return;
    const bool onlyForced = m_subtitlePreferences.mode == QLatin1String("OnlyForced");
    const auto target = subtitleBySetting(m_tracks);
    // The film before may have shown a forced track.
    if (onlyForced)
        setAsyncMpvProperty(m_mpvLifecycle.handle(), "sub-forced-events-only", "yes");
    // One this stream lacks was asked for before it played.
    if (target && !m_tracks.needsNewStream(TrackKind::Subtitle, *target)
        && (onlyForced || *target != selectedSubtitleIndex()))
        applyTrackSelection(TrackKind::Subtitle, *target, false);
}

// The same rule as for a press: while a subtitle may be drawn into the picture,
// text does not go over it and Off does not hide it. Either needs a stream of
// its own, unless this one was already asked for it.
void PlayerController::restoreSubtitleRow(int row, bool overrideSubtitleDefaults)
{
    if (!m_tracks.needsNewStream(TrackKind::Subtitle, row) || !m_tracks.subtitleCommand(row)) {
        applyTrackSelection(TrackKind::Subtitle, row, overrideSubtitleDefaults);
        return;
    }
    applyTrackSelection(TrackKind::Subtitle, 0, false);
    const int stream = m_tracks.streamIndex(TrackKind::Subtitle, row);
    if (m_session.requestedStreams.subtitle != stream && !m_tracks.awaited().subtitle) {
        m_rememberAwaitedSubtitle = false;
        m_tracks.awaited().subtitle = stream;
    }
}

void PlayerController::notePlayingStreams()
{
    // Before a file loads and after it ends there are no tracks to go by.
    if (!m_tracks.audioTracks().isEmpty() || m_tracks.subtitleTracks().size() > 1)
        m_playingStreams = m_tracks.playingStreams();
}

void PlayerController::updateReportedStreamSelection(bool sendProgress)
{
    if (m_localPlaylist)
        return;
    const StreamChoice playing = m_tracks.playingStreams();
    m_session.audioStreamIndex = playing.audio.value_or(-1);
    m_session.subtitleStreamIndex = playing.subtitle.value_or(-1);
    notePlayingStreams();
    const bool reportChanged = m_reporter.setStreamIndexes(m_session.audioStreamIndex, m_session.subtitleStreamIndex);
    if (reportChanged && sendProgress && m_sessionActive)
        sendProgressReport(m_paused, QStringLiteral("track"));
}

void PlayerController::setQueueState(
    const std::vector<PlaybackQueueItem>& queue, const QString& repeatMode, bool shuffled)
{
    m_reporter.setQueue(queue, repeatMode, shuffled);
}

void PlayerController::stepChapter(int delta)
{
    if (!m_tracks.hasChapters())
        return;
    // Where a chapter step lands is mpv's to say, so the position stands until
    // it says so -- but it is still a seek, and the samples on the way to it
    // belong to where playback was, not to where it is going.
    m_segmentSeekFrom = m_positionTracker.position();
    m_forwardClickFrom.reset();
    m_positionTracker.beginBlindSeek(m_session.live || pauseRequested());
    setSegmentPrompt({});
    updateUiPositionTimer();
    m_seekWatchdogTimer.start();
    if (mpvCommand({ QByteArrayLiteral("add"), QByteArrayLiteral("chapter"), QByteArray::number(delta) },
            kSeekReply | m_positionTracker.issuedSeeks()))
        return;
    m_seekWatchdogTimer.stop();
    m_positionTracker.abandonSeeks();
    m_segmentSeekFrom.reset();
}

void PlayerController::nextChapter()
{
    stepChapter(1);
}

void PlayerController::previousChapter()
{
    stepChapter(-1);
}

void PlayerController::stop()
{
    stopWithReason(QStringLiteral("explicit-stop"), true);
}

// Whether mpv has done, within the limit, all it was asked before.
bool PlayerController::catchUp(int limitMs)
{
    auto *handle = m_mpvLifecycle.handle();
    const uint64_t serial = ++m_catchUpSerial;
    m_caughtUp.tryAcquire(m_caughtUp.available());
    return handle && mpv_get_property_async(handle, kCatchUpReply | serial, "time-pos", MPV_FORMAT_DOUBLE) >= 0
        && m_caughtUp.tryAcquire(1, limitMs);
}

// Whether the position is one mpv reported. Whoever leaves right after a jump
// left from where it landed, though mpv's clock has yet to say so.
bool PlayerController::readLanding()
{
    if (!m_fileLoaded || !m_seekDispatchReady || m_pendingSeek || m_seeking || m_positionTracker.seekInFlight())
        return false;
    // Loose files send no stop report. Leaving one must not wait for a playlist read.
    if (!m_localPlaylist && !m_positionTracker.hasPlaybackPosition() && catchUp(250))
        m_positionTracker.update(m_timeline.sourceSeconds(m_mpvSeconds));
    return m_mpvDurationKnown && m_positionTracker.hasPlaybackPosition();
}

quint64 PlayerController::releaseLiveStream()
{
    // A dropped stream already sent its stop before the app heard about
    // the interruption. The next open still needs to wait for that tuner.
    if (!m_sessionActive || m_liveStreamReleased)
        return m_liveStopReport;
    if (!m_session.live || m_localPlaylist)
        return 0;
    qInfo() << "player: releasing the live stream before the next channel";
    ++m_playGeneration;
    m_liveStreamReleased = true;
    m_progressTimer.stop();
    m_playerStatsTimer.stop();
    m_uiPositionTimer.stop();
    m_seekWatchdogTimer.stop();
    m_networkTimer.stop();
    m_liveStopReport = m_reporter.stop(
        playbackPositionTicks(m_positionTracker.confirmedPosition()), false, effectivePlaybackSpeed());
    // It may still wait for its core.
    m_mpvPreparationContinuation = {};
    // The old core's events retire with it, so its end of file is not read
    // as the channel dropping.
    if (m_mpvLifecycle.handle())
        teardownMpv(MpvCore::Retirement::Replace);
    return m_liveStopReport;
}

bool PlayerController::watchedOnStop(bool explicitStop, bool failed) const
{
    return PlaybackFailurePolicy::watchedOnStop(explicitStop, failed || !m_errorText.isEmpty(), m_fileLoaded,
        m_positionTracker.hasPlaybackPosition() && !m_pendingSeek && !m_seeking, m_positionTracker.position(),
        m_positionTracker.duration(), m_watchedThresholdPercent);
}

void PlayerController::stopWithReason(const QString& reason, bool explicitStop)
{
    const quint64 stopGeneration = ++m_playGeneration;
    Diagnostics::Task task(QStringLiteral("player_stop"),
        { { QStringLiteral("reason"), reason }, { QStringLiteral("sessionActive"), m_sessionActive } });
    qInfo() << "player: stop requested" << reason << "sessionActive" << m_sessionActive;
    emit stopRequested(reason);
    if (stopGeneration != m_playGeneration)
        return;
    m_mpvPreparationContinuation = {};
    destroyIdleMpv("stop");
    if (!m_sessionActive)
        return;

    // A paused resume may still show its seed. Completion uses the last
    // position mpv reported, never a requested seek or an estimated one.
    const bool landed = readLanding();
    // Only completion needs mpv's length, which can come late or never.
    if (explicitStop && sampledPositionSeconds())
        m_positionTracker.accept();
    explicitStop = landed && explicitStop;

    // Drop the UI synchronously so navigation never waits for backend unload.
    const quint64 generation = m_mpvEventGeneration;
    stopProgressReporting(false, false, explicitStop);
    if (generation != m_mpvEventGeneration)
        return;

    if (auto *handle = m_mpvLifecycle.handle())
        setAsyncMpvProperty(handle, "http-header-fields", "");
    mpvCommand({ QByteArrayLiteral("stop") });
    scheduleMpvTeardown();
}

void PlayerController::finishForUpNext()
{
    if (!positionAdvancing() || m_scrubbing || m_localPlaylist)
        return;

    mpvCommand({ QByteArrayLiteral("stop") });
    scheduleMpvTeardown();
    stopProgressReporting(false, true);
}

void PlayerController::setWatchedThresholdPercent(int percent)
{
    m_watchedThresholdPercent = std::clamp(percent, 50, 100);
}

void PlayerController::setAudioFilterChain(AudioFilters::ActiveChain chain)
{
    if (m_audioFilterChain == chain)
        return;

    m_audioFilterChain = std::move(chain);
    setRejectedAudioFilter({});
    refreshAudioFilters();
}

void PlayerController::setPlatformAudioRoute(
    QString id, QString description, bool defaultOnly, QMap<QString, QString> mixerLayouts)
{
    const bool routeChanged = id != m_platformAudioRoute || defaultOnly != m_followPlatformDefaultAudioRoute
        || (!id.isEmpty() && m_platformAudioRoutes.value(id) != description);
    if (!routeChanged && m_platformMixerLayouts == mixerLayouts)
        return;
    // WASAPI can follow a device change, but mpv's null fallback cannot.
    // Ask once on the missing-to-present edge, never on each route poll.
    if (m_followPlatformDefaultAudioRoute && defaultOnly && m_platformAudioRoute.isEmpty()
        && id.startsWith(QLatin1String("wasapi/")) && m_sessionActive && m_mpvAudioDriver == QLatin1String("null")) {
        if (auto *handle = m_mpvLifecycle.handle())
            mpv_get_property_async(handle, kAudioDriversReply, "options/ao", MPV_FORMAT_STRING);
    }
    m_followPlatformDefaultAudioRoute = defaultOnly;
    m_platformAudioRoute = std::move(id);
    m_platformMixerLayouts = std::move(mixerLayouts);
    if (!m_platformAudioRoute.isEmpty())
        m_platformAudioRoutes.insert(m_platformAudioRoute, std::move(description));
    if (routeChanged)
        emit audioFilterOutputChanged();
    refreshAudioFilters();
}

QString PlayerController::audioFilterOutput() const
{
    if (!m_followPlatformDefaultAudioRoute)
        return AudioFilters::outputKey(m_platformAudioRoute.isEmpty() ? m_mpvAudioDevice : m_platformAudioRoute);
    if (!m_mpvAudioDevice.isEmpty() || m_platformAudioRoute.isEmpty())
        return AudioFilters::outputKey(m_mpvAudioDevice);
    // Use the platform's default-sink notification for both PipeWire AOs,
    // even while opening the device and before mpv has refreshed its list.
    const auto driverPrefix = AudioFilters::outputKey(m_mpvAudioDriver + u'/');
    const auto route = AudioFilters::outputKey(m_platformAudioRoute);
    return m_mpvAudioDriver.isEmpty() || route.startsWith(driverPrefix) ? route : QString();
}

QVariantMap PlayerController::audioFilterOutputs() const
{
    QVariantMap outputs;
    for (const auto& devices : { &m_platformAudioRoutes, &m_mpvAudioDevices }) {
        for (auto it = devices->cbegin(); it != devices->cend(); ++it)
            outputs.insert(AudioFilters::outputKey(it.key()), it.value());
    }
    return outputs;
}

void PlayerController::noteAudioOutput(const QByteArray& option, const QString& driver, const QVariantMap& devices)
{
    m_mpvAudioDeviceOption = option;
    QString device = QString::fromUtf8(option);
    if (device == QLatin1String("auto") || device == driver || (!driver.isEmpty() && !device.startsWith(driver + u'/')))
        device.clear();
    if (m_mpvAudioDriver != driver)
        qInfo().noquote() << "player: output diagnostic current-ao"
                          << (driver.isEmpty() ? QStringLiteral("unavailable") : driver);
    if (m_mpvAudioDevice == device && m_mpvAudioDevices == devices && m_mpvAudioDriver == driver)
        return;
    m_mpvAudioDevice = std::move(device);
    m_mpvAudioDevices = devices;
    m_mpvAudioDriver = driver;
    emit audioFilterOutputChanged();
}

QByteArray PlayerController::desiredAudioFilter(bool passthroughEnabled) const
{
    if (passthroughEnabled || m_audioFilterChain.processing.isEmpty())
        return {};

    const auto stereo = QStringLiteral("stereo");
    auto outputLayout = m_audioFilterOutputLayout;
    std::optional<QString> mixerLayout;
    if (MpvOptionProfile::fixedStereoOutput(m_mpvOptionPlatform)) {
        outputLayout = stereo;
    } else if (m_mpvAudioDriver == QLatin1String("pulse") || m_mpvAudioDriver == QLatin1String("pipewire")
        || m_mpvAudioDriver == QLatin1String("audiotrack") || m_mpvAudioDriver == QLatin1String("aaudio")) {
        // These drivers can open multichannel streams on stereo routes. The
        // route stays authoritative even after our graph changes mpv's layout.
        mixerLayout = m_platformMixerLayouts.value(audioFilterOutput());
    } else if (m_mpvAudioDriver == QLatin1String("opensles")) {
        // OpenSL ES in mpv cannot carry more than two channels.
        const auto route = m_platformMixerLayouts.value(audioFilterOutput());
        outputLayout = route == QLatin1String("mono") ? route : stereo;
    } else if (m_mpvOptionPlatform == MpvOptionProfile::Platform::Android && m_mpvAudioDriver.isEmpty()) {
        outputLayout = stereo;
    }
    return outputLayout || mixerLayout
        ? MpvOptionProfile::audioFilter(
              m_audioFilterChain.graph(outputLayout.value_or(QString()), mixerLayout).toLatin1(), passthroughEnabled)
        : QByteArray();
}

void PlayerController::refreshAudioFilters()
{
    auto *handle = m_mpvLifecycle.handle();
    if (!handle)
        return;

    // A configured passthrough codec can start on the next track switch.
    // Keep the PCM filter out of the chain before mpv negotiates audio.
    const bool passthroughEnabled = !m_mpvAudioSpdif.isEmpty();
    const bool passthroughChanged = std::exchange(m_audioPassthroughEnabled, passthroughEnabled) != passthroughEnabled;

    auto filter = desiredAudioFilter(passthroughEnabled);
    if (!filter.isEmpty() && filter == m_rejectedAudioFilter)
        filter.clear();
    // mpv can reorder asynchronous commands. Let one finish before
    // submitting the latest choice, even when it is a removal.
    m_audioFilterChanged = m_pendingAudioFilter && filter != *m_pendingAudioFilter;
    if (!m_pendingAudioFilter && filter != m_appliedAudioFilter
        && mpvCommand({ "af", filter.isEmpty() ? "remove" : "add",
                          filter.isEmpty() ? QByteArray(MpvOptionProfile::audioFilterLabel) : filter },
            kAudioFilterReply | (m_audioFilterSerial + 1))) {
        ++m_audioFilterSerial;
        m_pendingAudioFilter = filter;
        if (!filter.isEmpty())
            setRejectedAudioFilter({});
    }
    if (passthroughChanged)
        emit audioPassthroughEnabledChanged();
}

void PlayerController::audioFilterReply(quint64 serial, bool accepted)
{
    if (serial != m_audioFilterSerial || !m_pendingAudioFilter)
        return;
    const auto filter = *std::exchange(m_pendingAudioFilter, {});
    if (accepted)
        m_appliedAudioFilter = filter;
    // A refused removal leaves the previous graph installed. Retry it on
    // the next refresh, without spinning on an immediate refusal.
    if (m_audioFilterChanged)
        refreshAudioFilters();
    else if (!accepted && !filter.isEmpty()) {
        qWarning() << "player: failed to apply audio filters, falling back to unfiltered audio";
        setRejectedAudioFilter(filter);
        refreshAudioFilters();
    }
}

void PlayerController::setRejectedAudioFilter(QByteArray filter)
{
    const bool wasBypassed = !m_rejectedAudioFilter.isEmpty();
    m_rejectedAudioFilter = std::move(filter);
    if (wasBypassed != !m_rejectedAudioFilter.isEmpty())
        emit audioFilterBypassedChanged();
}

void PlayerController::recoverFailedAudioFilter()
{
    auto *handle = m_mpvLifecycle.handle();
    const auto filter = m_pendingAudioFilter.value_or(m_appliedAudioFilter);
    if (!handle || filter.isEmpty())
        return;

    qWarning() << "player: audio filter graph failed during playback, falling back to unfiltered audio";
    setRejectedAudioFilter(filter);
    refreshAudioFilters();

    // mpv deselects the audio track when filter initialization fails during
    // stream startup, before playback_initialized is set. Defer track
    // restoration until FILE_LOADED if startup is still in progress.
    if (!m_fileLoaded) {
        m_restoreAudioTrackAfterFilterFailure = true;
        return;
    }
    restoreAudioTrackAfterFilterFailure();
}

void PlayerController::restoreAudioTrackAfterFilterFailure()
{
    // Whether a track plays after all, once the filter is gone.
    if (auto *handle = m_mpvLifecycle.handle())
        mpv_get_property_async(handle, kAudioTrackReply, "current-tracks/audio/id", MPV_FORMAT_INT64);
}

void PlayerController::selectAudioTrackAgain()
{
    auto *handle = m_mpvLifecycle.handle();
    const auto command = m_tracks.audioCommand(m_tracks.selectedAudioIndex());
    if (!command || !mpvCommand(*command)) {
        // error_on_track leaves the aid option at "auto" while deselecting the
        // track; toggling through "no" forces mpv to re-run default audio selection.
        setAsyncMpvProperty(handle, "aid", "no");
        setAsyncMpvProperty(handle, "aid", "auto");
    }
    // When this lands after mpv has finished its first playback restart, the
    // re-selected track can wait forever for packets: no AO opens and video
    // stays on its first frame. An exact seek to the current position restarts
    // both streams together, as a viewer seeking by hand would.
    mpvCommand({ QByteArrayLiteral("seek"), QByteArrayLiteral("0"), QByteArrayLiteral("relative+exact") });
}

void PlayerController::setToneMappingVisualizationEnabled(bool enabled)
{
    if (m_toneMappingVisualizationEnabled.load() == enabled)
        return;

    m_toneMappingVisualizationEnabled = enabled;
    if (auto *handle = m_mpvLifecycle.handle()) {
        applyMpvRuntimeOption(MpvRuntimeOption::ToneMappingVisualization, MpvOptionApplyMode::Runtime, handle);
    } else {
        discardPreparedMpvForRuntimeOptionChange("tone mapping visualization change");
    }

    emit toneMappingVisualizationEnabledChanged();
}

void PlayerController::setAudioDelayMs(int delayMs)
{
    const int clampedDelayMs = qBound(-2000, delayMs, 2000);
    if (m_audioDelayMs.load() == clampedDelayMs) {
        qInfo() << "player: audio delay unchanged" << clampedDelayMs << "ms";
        return;
    }

    m_audioDelayMs = clampedDelayMs;
    qInfo() << "player: audio delay requested" << clampedDelayMs << "ms"
            << "visible=" << m_visible;
    if (auto *handle = m_mpvLifecycle.handle()) {
        applyMpvRuntimeOption(MpvRuntimeOption::AudioDelay, MpvOptionApplyMode::Runtime, handle);
    } else {
        qInfo() << "player: audio delay stored without active mpv";
        discardPreparedMpvForRuntimeOptionChange("audio delay change");
    }

    emit audioDelayMsChanged();
    emit effectiveAudioDelayMsChanged();
}

void PlayerController::setFileAudioDelayMs(int delayMs)
{
    const int clampedDelayMs = qBound(-2000, delayMs, 2000);
    if (m_fileAudioDelayMs.exchange(clampedDelayMs) == clampedDelayMs)
        return;
    if (auto *handle = m_mpvLifecycle.handle())
        applyMpvRuntimeOption(MpvRuntimeOption::AudioDelay, MpvOptionApplyMode::Runtime, handle);
    else
        discardPreparedMpvForRuntimeOptionChange("file audio delay change");
    emit fileAudioDelayMsChanged();
    emit effectiveAudioDelayMsChanged();
}

void PlayerController::setSubtitleDelayMs(int delayMs)
{
    const int clampedDelayMs = qBound(-2000, delayMs, 2000);
    if (m_subtitleDelayMs.exchange(clampedDelayMs) == clampedDelayMs)
        return;
    if (auto *handle = m_mpvLifecycle.handle())
        applyMpvRuntimeOption(MpvRuntimeOption::SubtitleDelay, MpvOptionApplyMode::Runtime, handle);
    else
        discardPreparedMpvForRuntimeOptionChange("subtitle delay change");
    emit subtitleDelayMsChanged();
}

void PlayerController::setAudioOutputMode(const QString& mode)
{
    const QString normalized = normalizedAudioOutputMode(mode);
    if (m_audioOutputMode == normalized)
        return;

    m_audioOutputMode = normalized;
    qInfo() << "player: audio output mode changed" << normalized << "visible=" << m_visible;
    discardPreparedMpvForOptionChange("audio output mode change");
    emit audioOutputModeChanged();
}

void PlayerController::setAlsaBufferMs(int milliseconds)
{
    const int bufferMs = qBound(20, milliseconds, 250);
    if (m_alsaBufferMs == bufferMs)
        return;
    m_alsaBufferMs = bufferMs;
    discardPreparedMpvForOptionChange("ALSA buffer change");
}

QString PlayerController::levellingInfo() const
{
    if (m_levelling.source == MpvOptionProfile::Levelling::Off)
        return {};
    const bool album = m_levelling.album;
    if (m_levelling.source == MpvOptionProfile::Levelling::Server)
        return (album ? tr("%1 dB (album, server)") : tr("%1 dB (track, server)")).arg(m_levelling.gainDb, 0, 'f', 1);
    if (!m_replayGain.trackGainDb)
        return {};
    const auto tags = MpvOptionProfile::levelling(true, true, album, m_replayGain);
    return (album ? tr("%1 dB (album, file tags)") : tr("%1 dB (track, file tags)")).arg(tags.gainDb, 0, 'f', 1);
}

void PlayerController::setAudioPassthrough(const QString& mode)
{
    const QByteArray codecs = mode == QLatin1String("all") ? QByteArrayLiteral("ac3,eac3,dts,dts-hd,truehd")
        : mode == QLatin1String("dolby")                   ? QByteArrayLiteral("ac3,eac3")
                                                           : QByteArray();
    if (m_audioSpdifCodecs == codecs)
        return;
    m_audioSpdifCodecs = codecs;
    qInfo() << "player: audio passthrough" << (codecs.isEmpty() ? QByteArrayLiteral("off") : codecs);
    discardPreparedMpvForOptionChange("audio passthrough change");
}

void PlayerController::loadLevels(std::optional<int> volume, std::optional<bool> muted)
{
    // Leave an unchosen level to mpv.conf. Preparation and adoption already
    // reconcile both values with the core.
    if (volume)
        applyVolume(*volume);
    if (muted)
        applyMuted(*muted);
}

void PlayerController::setVolume(int volume)
{
    m_volumeBefore.reset();
    emit volumeRequested();
    applyVolume(volume);
    emit volumeChosen(m_volume.load());
}

void PlayerController::setLevelsForNow(int volume, bool muted)
{
    if (!m_volumeBefore)
        m_volumeBefore = VolumeState { m_volume.load(), m_volumeKnown };
    // A mute that ends with the session has already kept what to go back to.
    if (!m_muteBefore)
        m_muteBefore = m_restoreMute.value_or(MuteState { m_muted.load(), m_muteKnown });
    applyMuted(muted);
    applyVolume(volume);
}

void PlayerController::restoreLevels()
{
    // For the next core, as in restoreSessionMute().
    bool changed = false;
    if (const auto before = std::exchange(m_volumeBefore, std::nullopt)) {
        m_volumeKnown = before->known;
        changed = m_volume.exchange(before->volume) != before->volume;
    }
    if (const auto before = std::exchange(m_muteBefore, std::nullopt)) {
        m_muteKnown = before->known;
        changed = m_muted.exchange(before->muted) != before->muted || changed;
    }
    if (changed)
        emit volumeChanged();
}

void PlayerController::applyVolume(int volume)
{
    m_volumeKnown = true;
    const int clampedVolume = qBound(0, volume, 100);
    if (m_volume.load() == clampedVolume)
        return;

    m_volume = clampedVolume;
    m_volumeSerial = (m_volumeSerial + 1) & kMpvReplySerialMask;
    if (mpvCommand({ QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("volume"),
                       QByteArray::number(clampedVolume) },
            kVolumeSetReply | m_volumeSerial))
        m_volumePendingGeneration = m_mpvEventGeneration;
    emit volumeChanged();
    if (m_sessionActive && !m_localPlaylist)
        sendProgressReport(m_paused, QStringLiteral("volume"));
}

void PlayerController::adjustVolume(int delta)
{
    if (delta == 0)
        return;
    setVolume(m_volume.load() + std::clamp(delta, -100, 100));
}
void PlayerController::setMuted(bool muted)
{
    m_muteBefore.reset();
    emit volumeRequested();
    applyMuted(muted);
    if (!m_restoreMute)
        emit muteChosen(muted);
}

void PlayerController::applyMuted(bool muted)
{
    m_muteKnown = true;
    if (m_muted.load() == muted)
        return;
    m_muted = muted;
    mpvCommand({ QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("mute"),
        muted ? QByteArrayLiteral("yes") : QByteArrayLiteral("no") });
    emit volumeChanged();
    if (m_sessionActive && !m_localPlaylist)
        sendProgressReport(m_paused, QStringLiteral("volume"));
}

void PlayerController::restoreSessionMute()
{
    if (const auto previous = std::exchange(m_restoreMute, std::nullopt)) {
        m_muteKnown = previous->known;
        // The ending core may still be draining. Restore the preference for
        // the next core without unmuting the stream that is being stopped.
        if (m_muted.exchange(previous->muted) != previous->muted)
            emit volumeChanged();
    }
}

void PlayerController::toggleMuted()
{
    setMuted(!m_muted.load());
}

void PlayerController::setPlaybackSpeed(double speed)
{
    changePlaybackSpeed(speed, false);
}

double PlayerController::stepPlaybackSpeed(int direction)
{
    const double step = 0.25;
    setPlaybackSpeed(direction == 0 ? 1.0 : m_starfishSpeed.value_or(m_playbackSpeed) + (direction < 0 ? -step : step));
    return m_playbackSpeed;
}

void PlayerController::setSyncPlaybackSpeed(double speed)
{
    changePlaybackSpeed(speed, true);
}

void PlayerController::clearSyncPlaybackSpeed()
{
    changePlaybackSpeed(1.0, false, true);
}

void PlayerController::changePlaybackSpeed(double speed, bool syncOverride, bool clearSyncOverride)
{
    if (!std::isfinite(speed))
        return;

    const double oldUserSpeed = m_playbackSpeed;
    const double oldEffectiveSpeed = effectivePlaybackSpeed();

    if (clearSyncOverride) {
        if (!m_syncPlaybackSpeedActive)
            return;
        m_syncPlaybackSpeedActive = false;
        m_syncPlaybackSpeed = 1.0;
    } else if (syncOverride) {
        const double clampedSpeed = qBound(0.2, std::round(speed * 1000.0) / 1000.0, 2.0);
        if (m_syncPlaybackSpeedActive && qFuzzyCompare(m_syncPlaybackSpeed, clampedSpeed))
            return;
        m_syncPlaybackSpeedActive = true;
        m_syncPlaybackSpeed = clampedSpeed;
    } else {
        // A channel cannot be played faster than it is broadcast.
        const double clampedSpeed
            = m_sessionActive && m_session.live ? 1.0 : qBound(0.25, std::round(speed * 1000.0) / 1000.0, 4.0);
        if (!m_starfishSpeed && qFuzzyCompare(m_playbackSpeed, clampedSpeed))
            return;
        m_playbackSpeed = clampedSpeed;
    }

    m_starfishSpeed.reset();
    const double newEffectiveSpeed = effectivePlaybackSpeed();
    const bool effectiveChanged = !qFuzzyCompare(oldEffectiveSpeed, newEffectiveSpeed);
    qInfo() << "player: playback speed changed"
            << "user=" << m_playbackSpeed << "effective=" << newEffectiveSpeed
            << "syncOverride=" << m_syncPlaybackSpeedActive;

    if (effectiveChanged) {
        if (auto *handle = m_mpvLifecycle.handle()) {
            applyMpvRuntimeOption(MpvRuntimeOption::PlaybackSpeed, MpvOptionApplyMode::Runtime, handle);
        } else {
            discardPreparedMpvForRuntimeOptionChange("playback speed change");
        }
        emit effectivePlaybackSpeedChanged();
    }
    if (!qFuzzyCompare(oldUserSpeed, m_playbackSpeed))
        emit playbackSpeedChanged();
}

SubtitlePreferences PlayerController::trackPreferences() const
{
    return personalConfig(m_mpvConfigPolicy) ? SubtitlePreferences {} : m_subtitlePreferences;
}

void PlayerController::setSubtitlePreferences(const SubtitlePreferences& preferences)
{
    if (m_subtitlePreferences == preferences) {
        if (m_previewSubtitlePreferences)
            previewSubtitlePreferences(preferences);
        return;
    }

    const auto preview = std::exchange(m_previewSubtitlePreferences, std::nullopt);
    const SubtitlePreferences previousPreferences = preview.value_or(m_subtitlePreferences);
    const bool preserveTrackSelection = m_subtitlePreferences.language == preferences.language
        && m_subtitlePreferences.mode == preferences.mode && m_subtitlePreferences.audioMode == preferences.audioMode
        && m_subtitlePreferences.audioLanguage == preferences.audioLanguage;
    if (!preserveTrackSelection && preferences.mode == QLatin1String("None") && secondarySubtitleIndex() > 0)
        selectSecondarySubtitle(0);
    m_subtitlePreferences = preferences;
    qInfo() << "player: track preferences changed"
            << "subtitleMode=" << preferences.mode << "subtitleLanguage=" << preferences.language
            << "audioMode=" << preferences.audioMode << "audioLanguage=" << preferences.audioLanguage
            << "styling=" << preferences.styling << "colorOverride=" << preferences.overrideTextColor
            << "geometryOverride=" << preferences.alwaysOverridePositionAndSize
            << "allowBlackBars=" << preferences.allowSubtitlesInBlackBars
            << "sharpness=" << preferences.bitmapSharpnessPercent << "subPos=" << preferences.verticalPosition
            << "subScale=" << preferences.scalePercent;
    if (auto *handle = m_mpvLifecycle.handle()) {
        applyMpvSubtitleOptions(MpvOptionApplyMode::Runtime, handle, preserveTrackSelection,
            preserveTrackSelection || usesUserMpvConfig() ? &previousPreferences : nullptr);
        if (!preserveTrackSelection && m_fileLoaded && !m_initialTrackSelectionPending && !usesUserMpvConfig())
            requestInitialTrackList();
    } else {
        discardPreparedMpvForRuntimeOptionChange("subtitle preferences change");
    }
}

void PlayerController::previewSubtitlePreferences(const SubtitlePreferences& preferences)
{
    mpv_handle *handle = m_mpvLifecycle.handle();
    if (!handle)
        return;

    const auto previous = m_previewSubtitlePreferences.value_or(m_subtitlePreferences);
    if (preferences == m_subtitlePreferences)
        m_previewSubtitlePreferences.reset();
    else
        m_previewSubtitlePreferences = preferences;
    if (previous != preferences)
        applyMpvSubtitleOptions(MpvOptionApplyMode::Runtime, handle, true, &previous);
}

SubtitleViewport PlayerController::subtitleViewport() const
{
    SubtitleViewport viewport;
    // A personal mpv.conf keeps its own size and place.
    if (m_window && !usesUserMpvConfig()) {
        // They belong to the video item, and a direct output does not know them.
        const QMargins insets = m_embeddedVideoOutput ? m_videoInsets : QMargins();
        const QSize size = m_window->size().shrunkBy(insets);
        // Image subtitles stay where the film has them, also behind the controls.
        // mpv misplaces them in a letter box, on the picture more than in its bars.
        viewport = { size.width(), size.height(), m_imageSubtitle ? 0 : m_subtitleBottomClearance - insets.bottom(),
            m_anyImageSubtitle && insets.isNull() ? 0 : videoAspect(), m_subtitlePanelWidth,
            m_subtitleBackButton - QSize(0, insets.top()), m_subtitleUnderMenu && !m_anyImageSubtitle };
    }
    viewport.dual = secondarySubtitleIndex() > 0;
    return viewport;
}

void PlayerController::setVideoInsets(int top, int right, int bottom)
{
    m_videoInsets = { 0, top, right, bottom };
    updateSubtitleViewport();
}

void PlayerController::setSubtitleBottomClearance(int clearancePx, bool underMenu)
{
    m_subtitleBottomClearance = qMax(0, clearancePx);
    m_subtitleUnderMenu = underMenu;
    updateSubtitleViewport();
}

void PlayerController::setSubtitleSideClearance(int panelWidth, const QSize& backButton)
{
    m_subtitlePanelWidth = panelWidth;
    m_subtitleBackButton = backButton;
    updateSubtitleViewport();
}

void PlayerController::updateSubtitleViewport()
{
    auto *handle = m_mpvLifecycle.handle();
    const auto next = subtitleViewport();
    if (!handle || next == m_appliedSubtitleViewport)
        return;
    const auto previous = std::exchange(m_appliedSubtitleViewport, next);
    const auto& prefs = m_previewSubtitlePreferences ? *m_previewSubtitlePreferences : m_subtitlePreferences;
    // Of a personal mpv.conf only what a second subtitle needs is changed, and put back.
    const bool personal = usesUserMpvConfig();
    if (personal && !next.dual) {
        restoreSubtitleLayout();
    } else {
        // Asked once: a later answer could already hold what was set here.
        const bool ask = personal && m_subtitleLayoutReads == 0;
        const auto applied = MpvOptionProfile::subtitleLayout(prefs, m_hdrPlayback, previous);
        for (const auto& option : MpvOptionProfile::subtitleLayout(prefs, m_hdrPlayback, next)) {
            const char *name = option.name.constData();
            if (personal && !option.name.startsWith("secondary-sub-")) {
                if (option.name != "sub-ass-override" && option.name != "sub-image-position"
                    && option.name != "sub-pos")
                    continue;
                // Answered with the value from before the change queued below.
                if (ask && mpv_get_property_async(handle, kSubtitleLayoutReply, name, MPV_FORMAT_STRING) >= 0)
                    ++m_subtitleLayoutReads;
            } else if (std::ranges::find(applied, option) != applied.end()) {
                continue;
            }
            setAsyncMpvProperty(handle, name, option.value.constData());
        }
    }
    // mpv's forced-event filter covers both subtitles. Left on, it would hide
    // every ordinary line of a translation the viewer has just chosen.
    if (next.dual != previous.dual && prefs.mode == QLatin1String("OnlyForced")
        && !m_tracks.explicitlySelected(TrackKind::Subtitle))
        setAsyncMpvProperty(handle, "sub-forced-events-only",
            next.dual || m_tracks.isForcedSubtitle(selectedSubtitleIndex()) ? "no" : "yes");
}

void PlayerController::setDemuxerBudget(StreamingCacheTarget target)
{
    constexpr qint64 mib = 1024LL * 1024;
    if (m_forwardCacheSizeMiB > 0)
        target.forwardBytes = std::max(target.forwardBytes, static_cast<qint64>(m_forwardCacheSizeMiB) * mib);

    if (target == m_activeDemuxerTarget)
        return;
    applyDemuxerCacheTarget(target, false);
    discardPreparedMpvForOptionChange("demuxer budget change");
}

void PlayerController::setForwardCacheSizeMiB(int sizeMiB)
{
    sizeMiB = std::clamp(sizeMiB, 16, 4096);
    if (sizeMiB == m_forwardCacheSizeMiB)
        return;

    m_forwardCacheSizeMiB = sizeMiB;
    qInfo() << "player: forward cache floor" << QString::number(sizeMiB) + QStringLiteral(" MiB");
    m_demuxerCacheScaler = StreamingCacheScaler {};
    updateStreamingMemoryGrant();
}

void PlayerController::setThreadedStreaming(bool enabled)
{
    if (m_streamingOptions.enabled == enabled)
        return;
    m_streamingOptions.enabled = enabled;
    discardPreparedMpvForOptionChange("threaded streaming change");
}

void PlayerController::setMaxStreamingThreads(int threads)
{
    threads = std::clamp(threads, 1, 32);
    if (m_streamingOptions.maxRequests == threads)
        return;
    const bool forced = m_streamingOptions.fixedRequests > 0;
    m_streamingOptions.maxRequests = threads;
    m_streamingOptions.fixedRequests = forced ? threads : 0;
    discardPreparedMpvForOptionChange("streaming thread limit change");
}

void PlayerController::setForceStreamingThreads(bool force)
{
    const int fixed = force ? m_streamingOptions.maxRequests : 0;
    if (m_streamingOptions.fixedRequests == fixed)
        return;
    m_streamingOptions.fixedRequests = fixed;
    discardPreparedMpvForOptionChange("forced streaming threads change");
}

void PlayerController::setStreamingExplore(bool enabled)
{
    m_streamingOptions.explore = enabled;
}

void PlayerController::setManualStreamingMemory(bool enabled)
{
    if (m_streamingOptions.manualMemory == enabled)
        return;
    m_streamingOptions.manualMemory = enabled;
    m_demuxerCacheScaler = StreamingCacheScaler {};
    updateStreamingMemoryGrant();
}

void PlayerController::releaseStreamingMemory()
{
    m_memoryPressure.start();
    updateStreamingMemoryGrant();
}

void PlayerController::setMaxExtraStreamingMemoryMiB(int size)
{
    const qint64 bytes = qBound(0, size, 1024) * 1024LL * 1024;
    if (m_streamingOptions.maxExtraBytes == bytes)
        return;
    m_streamingOptions.maxExtraBytes = bytes;
    if (m_streamingOptions.manualMemory && !m_sessionActive) {
        m_demuxerCacheScaler = {};
        updateStreamingMemoryGrant();
    }
}

void PlayerController::setStreamingHttpVersion(const QString& mode)
{
    m_streamingOptions.httpMode = mode == QLatin1String("http3") ? 3
        : mode == QLatin1String("http1")                         ? 2
        : mode == QLatin1String("tcp")                           ? 1
                                                                 : 0;
}

void PlayerController::setMpvLogLevel(const QString& level)
{
    const QByteArray requested = level == QLatin1String("default") ? defaultMpvLogLevel() : level.toLatin1();
    if (requested == m_mpvLogLevel)
        return;
    m_mpvLogLevel = requested;
    m_mpvLogLevelRank.store(mpvLogLevelRank(m_mpvLogLevel), std::memory_order_relaxed);
    if (auto *handle = m_mpvLifecycle.handle())
        mpv_request_log_messages(handle, mpvLogSubscriptionLevel(m_mpvLogLevel));
}

void PlayerController::setLogPlayerStats(bool enabled)
{
    m_logPlayerStats = enabled;
    if (enabled && m_sessionActive)
        m_playerStatsTimer.start();
    else
        m_playerStatsTimer.stop();
}

void PlayerController::setLogStreamingPerformance(bool enabled)
{
    if (m_logStreamingPerformance == enabled)
        return;
    m_logStreamingPerformance = enabled;
    m_streamingPerformanceSampler.reset();
    m_streamingPerformanceMetrics.clear();
    m_previousCurlCpuSeconds = -1;
    m_previousCurlWallSeconds = -1;
}

void PlayerController::setMpvConfigPolicy(const MpvConfigPolicy& policy)
{
    if (!policy.valid || policy == m_mpvConfigPolicy)
        return;
    m_mpvConfigPolicy = policy;
    qInfo() << "player: mpv configuration policy changed; applies on next playback";
    discardPreparedMpvForOptionChange("mpv config policy change");
}

double PlayerController::networkMediaBitrate() const
{
    const double bitrate = m_session.playMethod != QLatin1String("Transcode") && m_session.sourceBitrate > 0
        ? static_cast<double>(m_session.sourceBitrate)
        : m_networkVideoBitrate + m_networkAudioBitrate;
    return std::clamp(bitrate * effectivePlaybackSpeed(), 0.0, 1.0e12);
}

void PlayerController::updateNetworkTransport()
{
    auto *handle = m_mpvLifecycle.handle();
    if (!handle || !m_sessionActive)
        return;
    if (m_logStreamingPerformance && !m_cacheSpeedQueryPending) {
        m_cacheSpeedQueryPending
            = mpv_get_property_async(handle, kCacheSpeedReply, "cache-speed", MPV_FORMAT_INT64) >= 0;
    }
    if (m_sessionThreadedStreaming && !m_networkQueryPending) {
        m_networkQueryPending
            = mpv_get_property_async(handle, kNetworkMetricsReply, "curl-transport-metrics", MPV_FORMAT_NODE) >= 0;
    }
    if (m_mpvOptionPlatform == MpvOptionProfile::Platform::WebOS)
        queryDemuxerUsage();
    checkBrokenStream();
}

void PlayerController::checkBrokenStream()
{
    if (!m_sessionActive)
        return;
    const bool paused = pauseRequested();
    // What the group calls not ready, and holds everybody for.
    const bool holdsTheGroup = (!m_fileLoaded || m_buffering || m_seeking) && m_groupHold && m_groupHold();
    const bool waiting = paused
        ? holdsTheGroup
        : !m_fileLoaded || !m_seekDispatchReady || m_buffering || m_seeking || m_networkBufferSeconds < 1.0;
    // While the file opens, and while a seek reads its way through a file
    // without an index, there is no cache end, only what our transport counts.
    // FFmpeg, which reads without it, tells nothing then, and gives up on a
    // silent server by itself, after its own retries.
    const bool told = m_demuxedUntilSeconds > 0 || m_networkMetrics.value(QStringLiteral("active-streams")).toInt() > 0;
    const bool watched = !m_session.live && isHttpUrl(m_session.url) && !m_scrubbing && told
        && QGuiApplication::applicationState() > Qt::ApplicationHidden;
    if (!m_streamStall.update(m_stallClock ? m_stallClock() : QDeadlineTimer::current().deadline(), watched && waiting,
            m_positionTracker.confirmedPosition(), m_demuxedUntilSeconds,
            m_networkMetrics.value(QStringLiteral("copy-in-bytes")).toLongLong())
        // checkMpvAnswers() judges a core that owes an answer.
        || m_aliveMisses > 1)
        return;
    qWarning() << "player: stream stopped coming through pos=" << m_positionTracker.confirmedPosition()
               << "fileLoaded=" << m_fileLoaded << "demuxedUntil=" << m_demuxedUntilSeconds;
    failLoad(QString::fromLatin1(PlaybackFailurePolicy::kBrokenStreamMessage));
}

void PlayerController::logStreamingPerformance(qint64 inputBytesPerSecond)
{
    if (!m_logStreamingPerformance)
        return;
    if (!m_streamingPerformanceSampler)
        m_streamingPerformanceSampler = std::make_unique<PlatformPerformanceSampler>();
    PlatformPerformanceSample cpu;
    m_streamingPerformanceSampler->sample(-1, cpu);
    const bool curlCpuAvailable = m_networkMetrics.value(QStringLiteral("curl-thread-cpu-available")).toBool();
    const double curlCpu = m_networkMetrics.value(QStringLiteral("curl-thread-cpu-seconds")).toDouble();
    const double curlWall = m_networkMetrics.value(QStringLiteral("curl-thread-wall-seconds")).toDouble();
    const double ringWait = m_networkMetrics.value(QStringLiteral("ring-wait-seconds")).toDouble();
    const double consumerWait = m_networkMetrics.value(QStringLiteral("consumer-wait-seconds")).toDouble();
    const bool intervalAvailable = m_previousCurlWallSeconds >= 0 && curlWall > m_previousCurlWallSeconds;
    const bool cpuIntervalAvailable
        = intervalAvailable && curlCpuAvailable && m_previousCurlCpuSeconds >= 0 && curlCpu >= m_previousCurlCpuSeconds;
    const double curlCpuPercent = cpuIntervalAvailable
        ? 100 * (curlCpu - m_previousCurlCpuSeconds) / (curlWall - m_previousCurlWallSeconds)
        : 0;
    const double ringWaitMs = intervalAvailable ? std::max(0.0, ringWait - m_previousRingWaitSeconds) * 1000 : 0;
    const double consumerWaitMs
        = intervalAvailable ? std::max(0.0, consumerWait - m_previousConsumerWaitSeconds) * 1000 : 0;
    m_previousCurlCpuSeconds = curlCpuAvailable ? curlCpu : -1;
    m_previousCurlWallSeconds = curlWall;
    m_previousRingWaitSeconds = ringWait;
    m_previousConsumerWaitSeconds = consumerWait;
    m_streamingPerformanceMetrics.insert(QStringLiteral("input-bytes-per-second"), inputBytesPerSecond);
    m_streamingPerformanceMetrics.insert(QStringLiteral("buffer-seconds"), m_networkBufferSeconds);
    m_streamingPerformanceMetrics.insert(QStringLiteral("process-cpu-percent"), cpu.processCpuPercent);
    m_streamingPerformanceMetrics.insert(QStringLiteral("process-cpu-available"), cpu.available);
    m_streamingPerformanceMetrics.insert(QStringLiteral("mpv-cpu-percent"), cpu.mpvCpuPercent);
    m_streamingPerformanceMetrics.insert(QStringLiteral("curl-thread-cpu-percent"), curlCpuPercent);
    m_streamingPerformanceMetrics.insert(QStringLiteral("curl-thread-cpu-percent-available"), cpuIntervalAvailable);
    qInfo().nospace() << "player: streaming performance threaded=" << m_sessionThreadedStreaming
                      << " selectedRequests=" << m_networkMetrics.value(QStringLiteral("selected-requests")).toInt()
                      << " inputMbps=" << (inputBytesPerSecond < 0 ? -1.0 : inputBytesPerSecond * 8.0 / 1e6)
                      << " wireMbps="
                      << m_networkMetrics.value(QStringLiteral("current-received-bytes-per-second")).toDouble() * 8
            / 1e6 << " capacityMbps="
                      << m_networkMetrics.value(QStringLiteral("capacity-bytes-per-second")).toDouble() * 8 / 1e6
                      << " mediaMbps=" << networkMediaBitrate() / 1e6 << " bufferSeconds=" << m_networkBufferSeconds
                      << " paused=" << m_paused << " seeking=" << m_seeking << " cpuAvailable=" << cpu.available
                      << " processCpuPct=" << cpu.processCpuPercent << " mpvCpuPct=" << cpu.mpvCpuPercent
                      << " curlCpuAvailable=" << cpuIntervalAvailable << " curlCpuPct=" << curlCpuPercent
                      << " ringWaitMs=" << ringWaitMs << " consumerWaitMs=" << consumerWaitMs;
}

void PlayerController::startProgressReporting()
{
    Diagnostics::logEvent(QStringLiteral("player"), QStringLiteral("progress_reporting_start"),
        { { QStringLiteral("itemId"), m_session.itemId } });
    if (m_localPlaylist)
        return;
    if (m_progressTimer.isActive())
        return;
    m_pauseReportPending = false;
    // A seek outside a conversion first lands in its replacement stream.
    m_seekReportPending = m_positionTracker.parkedSeek();
    m_pausedReportSeconds.reset();
    m_checkpointSeconds.reset();
    m_progressTimer.start(m_paused ? kPausedReportMs : kPlayingReportMs);

    if (!m_initialTrackSelectionPending)
        updateReportedStreamSelection(false);
    m_session.report.runtimeTicks = knownRuntimeTicks();
    // The stream may start at a retry target the viewer has yet to reach.
    auto report = m_session;
    report.startTimeTicks = playbackPositionTicks(m_positionTracker.confirmedPosition());
    m_reporter.start(report, effectivePlaybackSpeed(), m_volume.load(), m_muted.load(), m_paused);
    // The start report cannot say that playback starts paused.
    if (m_seekReportPending)
        reportRefreshedPosition();
    else if (m_paused)
        sendProgressReport(true, QStringLiteral("pause"));
}

qint64 PlayerController::knownRuntimeTicks() const
{
    if (m_session.live)
        return 0;
    return m_session.runtimeTicks > 0 ? m_session.runtimeTicks : playbackPositionTicks(m_positionTracker.duration());
}

void PlayerController::setAdvancesAfterEnd(std::function<bool(const QString&, bool)> advances)
{
    m_advancesAfterEnd = std::move(advances);
}

void PlayerController::sendProgressReport(bool paused, const QString& reason)
{
    // A playing snapshot would restart the remote clock at the old place.
    // The seek will carry the latest tracks and volume. A pause can still
    // freeze that clock at the last played place and keep the session alive.
    if (!paused && (m_seekReportPending || m_positionTracker.seekInFlight()))
        return;
    const double position = m_positionTracker.confirmedPosition();
    m_pausedReportSeconds = paused ? std::optional(position) : std::nullopt;
    m_reporter.reportProgress(playbackPositionTicks(position), paused, effectivePlaybackSpeed(), m_volume.load(),
        m_muted.load(), reason, m_buffering, knownRuntimeTicks());
}

void PlayerController::reportProgressNow(bool paused, bool checkpoint, const QString& reason)
{
    // The timer runs exactly while this session has reports to make.
    if (!m_sessionActive || !m_progressTimer.isActive())
        return;
    const double position = m_positionTracker.confirmedPosition();
    m_progressTimer.start(paused ? kPausedReportMs : kPlayingReportMs);
    if (reason == QStringLiteral("seek") || m_reporter.retryingProgress() || !paused || !m_pausedReportSeconds
        || std::abs(*m_pausedReportSeconds - position) >= kSamePauseSeconds)
        sendProgressReport(paused, reason);
    if (checkpoint && sampledPositionSeconds()
        && (!m_checkpointSeconds || std::abs(*m_checkpointSeconds - position) >= kSamePauseSeconds)) {
        m_checkpointSeconds = position;
        emitPlaybackCheckpoint(playbackPositionTicks(position), false);
    }
}

void PlayerController::refreshPositionThenReport(const char *cause)
{
    if (!requestMpvPositionRefresh(cause) && sampledPositionSeconds())
        reportRefreshedPosition();
}

void PlayerController::reportRefreshedPosition()
{
    // A pause can arrive between landing and the first movement. It must
    // neither confirm the seek nor take away its report when play resumes.
    const bool pauseChanged = std::exchange(m_pauseReportPending, false);
    if (m_scrubbing) {
        m_seekReportPending = false;
        return;
    }
    if (m_seekReportPending && m_positionTracker.hasConfirmedPosition()) {
        m_seekReportPending = false;
        reportProgressNow(m_paused, m_paused, QStringLiteral("seek"));
    } else if (pauseChanged) {
        reportProgressNow(m_paused, m_paused, m_paused ? QStringLiteral("pause") : QStringLiteral("unpause"));
    }
}

void PlayerController::emitPlaybackCheckpoint(qint64 positionTicks, bool watched)
{
    // Never persist a failed load, a resume seed or an outstanding seek as
    // playback the viewer actually reached.
    // A live stream has no position to come back to and is never watched.
    if (m_localPlaylist || m_session.itemId.isEmpty() || !m_fileLoaded || m_session.live
        || (!watched && (!m_positionTracker.hasPlaybackPosition() || m_pendingSeek || m_seeking)))
        return;
    emit playbackCheckpoint(m_session.itemId, positionTicks, knownRuntimeTicks(), watched);
}

void PlayerController::stopProgressReporting(bool failed, bool reachedEnd, bool explicitStop, int httpStatus)
{
    m_pendingTransportLoads.clear();
    Diagnostics::Phase phase(QStringLiteral("player"), QStringLiteral("stop_progress_reporting"),
        { { QStringLiteral("failed"), failed }, { QStringLiteral("reachedEnd"), reachedEnd } });
    if (!m_sessionActive && !m_progressTimer.isActive()) {
        qInfo() << "player: stopProgressReporting skipped sessionActive=" << m_sessionActive;
        return;
    }

    const bool wasVisible = m_visible;
    const bool wasSessionActive = m_sessionActive;
    qInfo() << "player: stopProgressReporting sessionActive=" << m_sessionActive << "visible=" << m_visible
            << "failed=" << failed << "reachedEnd=" << reachedEnd;
    m_progressTimer.stop();
    m_playerStatsTimer.stop();
    m_uiPositionTimer.stop();
    m_seekWatchdogTimer.stop();
    m_networkTimer.stop();
    m_streamingMemoryTimer.stop();
    m_streamStall.reset();
    m_liveStreamReleased = m_conversionEnded = m_replacingConversion = false;

    const auto session = m_session;
    const auto generation = m_playGeneration;
    const qint64 retryTicks = resumeTicks();
    const bool paused = pauseRequested();
    const auto retryMute = m_restoreMute ? std::optional(m_muted.load()) : std::nullopt;
    const bool codecFailure
        = failed && PlaybackFailurePolicy::isRetryableCodecFailure(session.playMethod, !m_fileLoaded, m_mpvEndError);
    reachedEnd = reachedEnd && !failed && m_fileLoaded;
    const bool autoAdvanceAllowed
        = reachedEnd && !m_paused && !m_seeking && !m_scrubbing && !m_positionTracker.seekInFlight();
    const bool watched = !session.live && (reachedEnd || watchedOnStop(explicitStop, failed));
    if (reachedEnd)
        m_positionTracker.accept();
    const qint64 positionTicks = reachedEnd && session.runtimeTicks > 0
        ? session.runtimeTicks
        : playbackPositionTicks(m_positionTracker.confirmedPosition());
    emitPlaybackCheckpoint(positionTicks, watched);
    quint64 reportId = 0;
    if (!m_localPlaylist)
        reportId = m_reporter.stop(positionTicks, failed, effectivePlaybackSpeed(), watched,
            reachedEnd && m_advancesAfterEnd && m_advancesAfterEnd(session.itemId, autoAdvanceAllowed)
                ? QStringLiteral("advance")
                : QString());
    else if (m_localEntryId >= 0)
        emit localEntryEnded(QString::number(m_localEntryId), positionTicks, reachedEnd);

    if (session.live && reportId)
        m_liveStopReport = reportId;
    resetPlaybackUiState();
    restoreSessionMute();
    m_window->clearOverlay();
    notifyPositionChanged();
    emit playbackStateChanged();
    emit tracksChanged();
    emit segmentsChanged();
    emit trickplayChanged();
    if (wasVisible != m_visible)
        emit visibleChanged();
    if (wasSessionActive != m_sessionActive)
        emit sessionActiveChanged();
    if (!m_localPlaylist)
        emit playbackStopped(session.itemId, positionTicks, watched, reachedEnd, reportId, autoAdvanceAllowed);
    else {
        m_localPlaylist = false;
        m_playlistEdits.clear();
        m_localEntryStarted = false;
        m_localPlaylistEntries.clear();
        emit localPlaylistChanged();
    }
    // Synchronous load rejection, startup errors and a stream breaking after
    // FILE_LOADED all finish here. A stop handler may already have replaced us.
    if (failed && generation == m_playGeneration) {
        if (m_picture == Picture::Failed)
            emit pictureFailed(m_errorText, retryTicks);
        else
            emit playbackLoadFailed(
                session.itemId, retryTicks, m_errorText, codecFailure, retryMute, paused, httpStatus);
    }
}

void PlayerController::setDirectVideoOutput(bool direct)
{
    if (m_directVideoOutput == direct)
        return;
    m_directVideoOutput = direct;
    discardPreparedMpvForOptionChange("video output change");
    qInfo() << "player: video output" << (direct ? "direct" : "enhanced");
}

void PlayerController::setRenderQuality(MpvOptionProfile::RenderQuality quality)
{
    if (m_renderQuality == quality)
        return;
    m_renderQuality = quality;
    discardPreparedMpvForOptionChange("render quality change");
    qInfo() << "player: render quality" << MpvOptionProfile::renderQualityName(quality).constData();
}

void PlayerController::resetRenderStrain()
{
    if (!m_trimAfterStart || !playbackStarted())
        m_openingTimer.stop();
    m_renderStrainReported = false;
    m_decoderDroppedFrames = 0;
    m_outputDroppedFrames = 0;
    m_delayedFrames = 0;
    m_outputFps = 0.0;
    m_containerFps = 0.0;
}

void PlayerController::resetPlaybackUiState()
{
    m_trimAfterStart = false;
    if (m_trickplay)
        m_trickplay->clear();
    releaseMpvKeys();
    m_visible = false;
    m_sessionActive = false;
    m_fileLoaded = false;
    setBufferedRange({});
    m_seekable = false;
    m_seekDispatchReady = false;
    if (m_hdrPlayback) {
        m_hdrPlayback = false;
        emit hdrPlaybackChanged();
    }
    m_paused = false;
    m_pauseCommandState.clear();
    m_buffering = false;
    m_seeking = m_mpvSeeking = false;
    m_seekable = false;
    m_scrubbing = false;
    m_pendingSeek = false;
    m_pendingSeekFlags.clear();
    m_positionTracker.clear();
    m_debugOsdVisible = false;
    resetRenderStrain();
    m_timeline.clear();
    m_segmentTracker.reset();
    m_segmentPrompt.reset();
    m_segmentSeekFrom.reset();
    m_mediaKind = QStringLiteral("none");
    if (m_tracks.clearChapters()) {
        emit chaptersChanged();
    }
}

bool PlayerController::mpvCommand(QByteArrayList command, quint64 replyId)
{
    auto *handle = m_mpvLifecycle.handle();
    if (!handle) {
        qInfo() << "player: mpv command dropped (no handle):" << command.value(0);
        return false;
    }

    QList<const char *> argv;
    argv.reserve(command.size() + 1);
    for (const QByteArray& arg : std::as_const(command))
        argv.append(arg.constData());
    argv.append(nullptr);

    const int error = mpv_command_async(handle, replyId, argv.data());
    if (error < 0) {
        qWarning() << "player: mpv_command_async failed" << command.value(0) << "error=" << error
                   << mpv_error_string(error);
        return false;
    }
    return true;
}

QByteArrayList PlayerController::buildSeekCommand(double targetSeconds, const QByteArray& flags) const
{
    return { QByteArrayLiteral("no-osd"), QByteArrayLiteral("seek"),
        QByteArray::number(m_timeline.streamSeconds(targetSeconds), 'f', 3), flags };
}

bool PlayerController::beginSeekCommand(double targetSeconds, const QByteArray& flags)
{
    if (!m_sessionActive)
        return false;

    m_forwardClickFrom.reset();
    const double clampedTarget = reachablePosition(targetSeconds);
    // A keyframe seek can land before its requested target. Use the settled
    // position to decide which segments the viewer is replaying.
    const double seekFrom = m_segmentSeekFrom.value_or(m_positionTracker.position());
    m_segmentSeekFrom = clampedTarget < seekFrom ? std::optional(seekFrom) : std::nullopt;
    setSegmentPrompt({});
    // A live stream seeks only inside what mpv has buffered; there is no
    // other part of it to reload.
    if (m_session.live && !m_seekable) {
        m_segmentSeekFrom.reset();
        return false;
    }
    if (m_conversionEnded || !m_timeline.containsPosition(clampedTarget)) {
        m_segmentTracker.noteSeek(seekFrom, clampedTarget);
        m_segmentSeekFrom.reset();
        m_replacingConversion = m_conversionEnded;
        emit playbackSeekOutsideStream(m_session.itemId, playbackPositionTicks(clampedTarget));
        return true;
    }
    m_seeking = true;
    const bool parked = m_session.live || pauseRequested();
    // A seek waiting for its first dispatch is re-aimed rather than counted
    // again: only one command is going out, so only one restart comes back.
    if (m_pendingSeek)
        m_positionTracker.replaceSeek(clampedTarget, parked);
    else
        m_positionTracker.beginSeek(clampedTarget, parked);
    // The bar follows the gesture at once, and lands back on mpv's own
    // position when the seek settles.
    notifyPositionChanged();
    notifyPlaybackStateChanged();

    if (!m_seekDispatchReady) {
        m_pendingSeek = true;
        m_pendingSeekTargetSeconds = clampedTarget;
        m_pendingSeekFlags = flags;
        emit playbackSeekInsideStream();
        qInfo() << "player: deferring seek until initial playback restart target=" << clampedTarget
                << "flags=" << flags;
        return true;
    }

    m_pendingSeek = false;
    m_pendingSeekFlags.clear();
    m_seekWatchdogTimer.start();
    if (mpvCommand(buildSeekCommand(clampedTarget, flags), kSeekReply | m_positionTracker.issuedSeeks())) {
        emit playbackSeekInsideStream();
        return true;
    }

    m_seeking = false;
    m_seekWatchdogTimer.stop();
    m_positionTracker.abandonSeeks();
    m_segmentSeekFrom.reset();
    notifyPlaybackStateChanged();
    return false;
}

bool PlayerController::beginRelativeSeekCommand(double deltaSeconds)
{
    if (!std::isfinite(deltaSeconds) || deltaSeconds == 0.0)
        return false;
    if (m_sessionActive)
        emit seekRequested();

    const double optimisticTarget = clampedPosition(seekAnchorSeconds() + deltaSeconds);
    qInfo() << "player: relative keyframe seek" << deltaSeconds << "absoluteTarget=" << optimisticTarget;
    return beginSeekCommand(optimisticTarget, QByteArrayLiteral("absolute+keyframes"));
}

void PlayerController::flushPendingSeek()
{
    if (!m_pendingSeek || !m_sessionActive || !m_seekDispatchReady)
        return;

    const double target = m_pendingSeekTargetSeconds;
    const QByteArray flags = m_pendingSeekFlags;
    m_pendingSeek = false;
    m_pendingSeekFlags.clear();
    m_seekWatchdogTimer.start();
    qInfo() << "player: dispatching deferred seek target=" << target << "flags=" << flags;
    if (mpvCommand(buildSeekCommand(target, flags), kSeekReply | m_positionTracker.issuedSeeks()))
        return;

    m_seeking = false;
    m_seekWatchdogTimer.stop();
    m_positionTracker.abandonSeeks();
    m_segmentSeekFrom.reset();
    notifyPlaybackStateChanged();
}

void PlayerController::handleMpvEvent(
    mpv_event *event, quint64 generation, mpv_handle *handle, const QByteArray& headers)
{
    if (!event)
        return;
    // Its log does not count: threads that still run write there, too.
    if (event->event_id != MPV_EVENT_LOG_MESSAGE)
        m_aliveMisses = 0;

    const auto continuePlaylist = [this, generation](quint64 id) {
        const auto& core = m_mpvLifecycle.core();
        core->holdHook(id);
        // Never put the GUI event queue in the gap between healthy tracks.
        if (!m_deferPlaylistHook)
            core->continueHook();
        else
            postMpvEvent(generation, [this] { m_mpvLifecycle.core()->continueHook(); });
    };
    switch (event->event_id) {
    case MPV_EVENT_HOOK: {
        const auto *hook = static_cast<mpv_event_hook *>(event->data);
        if (strcmp(hook->name, "on_preloaded") == 0) {
            // The film's demuxer is open. Let lavf detect each separate subtitle
            // or audio file before FILE_LOADED starts adding tracks.
            mpv_set_property_string(handle, "file-local-options/demuxer-lavf-format", "");
            mpv_hook_continue(handle, hook->id);
        } else if (strcmp(hook->name, "on_loaded") == 0) {
            MpvOptionProfile::guardReplayGain(handle);
            mpv_hook_continue(handle, hook->id);
        } else {
            continuePlaylist(hook->id);
        }
        break;
    }
    case MPV_EVENT_START_FILE: {
        m_filterFailureLogged = false;
        m_certificateFailureLogged = false;
        m_httpErrorLogged = 0;
        m_retryStatus = 0;
        m_refusedSince.invalidate();
        m_homeDeniedLogged = false;
        const auto *start = static_cast<mpv_event_start_file *>(event->data);
        const qint64 entryId = start ? start->playlist_entry_id : -1;
        postMpvEvent(generation, [this, entryId] {
            // Every way an entry begins comes through here: what the last one
            // went through says nothing about this one.
            m_queueStall = {};
            m_lastStall.invalidate();
            m_streamStall.reset();
            if (m_localPlaylist)
                beginLocalEntry(entryId);
        });
        break;
    }
    case MPV_EVENT_FILE_LOADED: {
        postMpvEvent(generation, [this]() {
            m_mpvLifecycle.completeFileLoad();
            qInfo() << "player: file loaded";
            m_fileLoaded = true;
            // Its sound may stall before the restart that asks otherwise.
            if (m_picture == Picture::Retried)
                checkPicture();
            // A runtime property read can wait for the VO. Keep both the GUI
            // and the mpv event consumer free to service the renderer.
            mpv_get_property_async(
                m_mpvLifecycle.handle(), kInitialPauseReply | m_pauseCommandSerial, "pause", MPV_FORMAT_FLAG);
            // Every play request builds a fresh mpv core, which starts with the
            // stats overlay off. A restart the viewer did not ask for, like a
            // quality change, should not take their stats away with it.
            if (m_debugOsdVisible && m_mediaKind == QStringLiteral("video"))
                mpvCommand({ QByteArrayLiteral("script-binding"), QByteArrayLiteral("stats/display-stats-toggle") });
            // Do not auto-select sidecars; they participate in the same
            // remembered selection as embedded tracks.
            for (const MediaStreamInfo& stream : std::as_const(m_session.mediaStreams)) {
                if (!stream.isExternal || stream.deliveryUrl.isEmpty())
                    continue;
                const QByteArray flags = stream.isForced ? QByteArrayLiteral("auto+forced") : QByteArrayLiteral("auto");
                if (mpvCommand({ QByteArrayLiteral("sub-add"), mpvPath(stream.deliveryUrl).toUtf8(), flags,
                                   stream.title.toUtf8(), stream.language.toUtf8() },
                        kInitialSubtitleAddReply))
                    ++m_initialSubtitleAdds;
            }
            if (m_initialSubtitleAdds == 0 && (m_initialTrackSelectionPending || !usesUserMpvConfig()))
                requestInitialTrackList();
            if (std::exchange(m_restoreAudioTrackAfterFilterFailure, false))
                restoreAudioTrackAfterFilterFailure();
            notifyPlaybackStateChanged();
        });
        break;
    }
    case MPV_EVENT_PLAYBACK_RESTART:
        postMpvEvent(generation, [this, generation]() {
            qInfo() << "player: playback restart";
            checkPicture();
            // The first restart has the final output parameters. Collect them
            // without holding up GUI synchronization or draining mpv events.
            const bool first = !m_seekDispatchReady;
            if (first) {
                if (m_trimAfterStart || (!m_renderStrainReported && m_mediaKind == QStringLiteral("video")))
                    m_openingTimer.start();
                for (const char *property : kColorDiagnosticProperties)
                    mpv_get_property_async(m_mpvLifecycle.handle(), kColorDiagnosticReply, property, MPV_FORMAT_STRING);
            }
            const bool hadPendingSeek = m_pendingSeek;
            m_seekDispatchReady = true;
            if (hadPendingSeek) {
                // The seek has not been issued yet, so this restart belongs to
                // the file starting, not to it.
                flushPendingSeek();
            } else {
                // This is how a seek is known to have landed: from here mpv's
                // clock is the position again, so ask for it rather than
                // waiting out a tick of its own.
                const bool seeked = m_positionTracker.seekInFlight();
                m_positionTracker.settleSeek();
                if (!m_positionTracker.seekInFlight()) {
                    m_seeking = false;
                    m_seekWatchdogTimer.stop();
                    // The first restart of a file is not a seek, and a scrub
                    // passes through places the viewer is not going to stay.
                    if (seeked)
                        m_seekReportPending = !m_scrubbing;
                    refreshPositionThenReport("seek settled");
                } else {
                    m_seekWatchdogTimer.start();
                }
            }
            notifyPlaybackStateChanged();
            // Opening a file can still end in cancellation or a decoder
            // failure. Only the first picture or sound starts a play.
            if (first && generation == m_mpvEventGeneration && m_sessionActive && m_fileLoaded)
                startProgressReporting();
        });
        break;
    case MPV_EVENT_SEEK:
        postMpvEvent(generation, [this]() {
            m_queueStall = {};
            if (m_lastStall.isValid() && MpvOptionProfile::starfishCachePause(m_session, m_starfishVideoOutput)) {
                if (auto *handle = m_mpvLifecycle.handle())
                    setAsyncMpvProperty(handle, "cache-pause-wait", "1");
            }
            m_lastStall.invalidate();
            m_streamStall.reset();
            m_positionTracker.seekStarted();
            // A command forwarded to mpv can seek without a Spool target.
            if (!m_segmentSeekFrom && m_positionTracker.hasPlaybackPosition()) {
                m_segmentSeekFrom = m_positionTracker.position();
                setSegmentPrompt({});
            }
            // The seek to a start position is part of loading the file.
            if (m_seekDispatchReady && !m_positionTracker.seekInFlight())
                m_positionTracker.expectNewPosition(m_session.live || pauseRequested());
        });
        break;
    case MPV_EVENT_SET_PROPERTY_REPLY: {
        if ((event->reply_userdata & kMpvReplyKindMask) == kDemuxerCacheReply) {
            const auto serial = event->reply_userdata & kMpvReplySerialMask;
            const int error = event->error;
            postMpvEvent(generation, [this, serial, error] { completeDemuxerCacheWrite(serial, error); });
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) == kPauseSetReply) {
            const auto serial = event->reply_userdata & kMpvReplySerialMask;
            const int error = event->error;
            postMpvEvent(generation, [this, serial, error] {
                if (serial != m_pauseCommandSerial)
                    return;
                if (error < 0) {
                    m_pauseCommandState = QStringLiteral("set-error");
                    qWarning() << "player: pause property update failed:" << mpv_error_string(error);
                    return;
                }
                const int readError = mpv_get_property_async(
                    m_mpvLifecycle.handle(), kPauseReadReply | serial, "pause", MPV_FORMAT_FLAG);
                m_pauseCommandState = readError < 0 ? QStringLiteral("read-queue-error") : QStringLiteral("reading");
            });
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) == kTransportConfigureReply) {
            const quint64 serial = event->reply_userdata & kMpvReplySerialMask;
            const int error = event->error;
            postMpvEvent(generation, [this, serial, error] {
                const auto pending = m_pendingTransportLoads.constFind(serial);
                if (pending == m_pendingTransportLoads.cend() || pending->coreGeneration != m_mpvEventGeneration
                    || pending->playGeneration != m_playGeneration || pending->epoch != m_transportEpoch)
                    return;
                if (error < 0) {
                    m_pendingTransportLoads.remove(serial);
                    failTransportLoad(true);
                } else {
                    updateBackgroundNetwork();
                    submitTransportLoad(serial);
                }
            });
            break;
        }
        if (event->reply_userdata == kQueuedSetReply) {
            // A queued set reports failure only here. None of them can lower
            // TLS verification: tls-verify=yes is fixed before initialization.
            if (event->error < 0)
                qWarning() << "player: queued mpv property update failed:" << mpv_error_string(event->error);
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) != kFullscreenSetReply)
            break;
        const uint64_t serial = event->reply_userdata & kMpvReplySerialMask;
        const int error = event->error;
        postMpvEvent(generation, [this, serial, error] {
            if (serial != m_fullscreenSyncSerial)
                return;
            if (error < 0)
                qWarning() << "player: failed to synchronize fullscreen state" << mpv_error_string(error);
            // Renew the observation after the latest write. Its initial value
            // retains custom mpv bindings; the serial rejects older GUI echoes.
            if (auto *handle = m_mpvLifecycle.handle()) {
                const int observeError
                    = mpv_observe_property(handle, kFullscreenObservation | serial, "fullscreen", MPV_FORMAT_FLAG);
                if (observeError < 0)
                    qWarning() << "player: failed to observe fullscreen state" << mpv_error_string(observeError);
            }
        });
        break;
    }
    case MPV_EVENT_COMMAND_REPLY: {
        if (event->reply_userdata == kPlaylistEditReply) {
            const auto *reply = static_cast<mpv_event_command *>(event->data);
            // A parsed but empty list returns an empty result map.
            const bool empty = reply && reply->result.format == MPV_FORMAT_NODE_MAP && !reply->result.u.list->num;
            postMpvEvent(generation, [this, ok = event->error >= 0 && !empty] { playlistEditAnswered(ok); });
            break;
        }
        if (event->reply_userdata == kPictureReply) {
            const auto *reply = static_cast<mpv_event_command *>(event->data);
            if (event->error >= 0 && reply && reply->result.format == MPV_FORMAT_STRING)
                postMpvEvent(generation, [this, answer = QByteArray(reply->result.u.string)] { judgePicture(answer); });
            break;
        }
        if (event->reply_userdata == kStatsPageReply) {
            const auto *reply = static_cast<mpv_event_command *>(event->data);
            if (event->error >= 0 && reply && reply->result.format == MPV_FORMAT_STRING)
                postMpvEvent(generation, [this, page = QString::fromUtf8(reply->result.u.string).trimmed()] {
                    m_mpvStatsPage = page;
                    emit mpvStatsPageChanged();
                });
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) == kAudioFilterReply) {
            const quint64 serial = event->reply_userdata & kMpvReplySerialMask;
            postMpvEvent(generation, [this, serial, ok = event->error >= 0] { audioFilterReply(serial, ok); });
            break;
        }
        if (event->reply_userdata == kInitialSubtitleAddReply) {
            postMpvEvent(generation, [this] {
                if (m_initialSubtitleAdds > 0 && --m_initialSubtitleAdds == 0
                    && (m_initialTrackSelectionPending || !usesUserMpvConfig()))
                    requestInitialTrackList();
            });
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) == kVolumeSetReply) {
            const auto serial = event->reply_userdata & kMpvReplySerialMask;
            postMpvEvent(generation, [this, serial] {
                if (serial == m_volumeSerial)
                    m_volumePendingGeneration.reset();
            });
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) == kTrackSetReply) {
            const quint64 request = event->reply_userdata & kMpvReplySerialMask;
            postMpvEvent(generation, [this, request, refused = event->error < 0] {
                m_tracks.selectionAnswered(request);
                // A list held back before this is not sent again. One still awaited comes anyway.
                if (refused && !m_initialTrackSelectionPending)
                    requestInitialTrackList();
            });
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) == kSeekReply) {
            const quint64 seek = event->reply_userdata & kMpvReplySerialMask;
            postMpvEvent(generation, [this, seek] { m_positionTracker.seekQueued(seek); });
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) != kTransportLoadReply)
            break;
        const quint64 serial = event->reply_userdata & kMpvReplySerialMask;
        const int error = event->error;
        postMpvEvent(generation, [this, serial, error] {
            const auto pending = m_pendingTransportLoads.find(serial);
            if (pending == m_pendingTransportLoads.end())
                return;
            const bool current = pending->coreGeneration == m_mpvEventGeneration
                && pending->playGeneration == m_playGeneration
                && (!pending->epoch || pending->epoch == m_transportEpoch);
            m_pendingTransportLoads.erase(pending);
            if (current && error < 0)
                failTransportLoad(false);
        });
        break;
    }
    case MPV_EVENT_GET_PROPERTY_REPLY: {
        if (event->reply_userdata == kAudioDriversReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            if (event->error >= 0 && property && property->format == MPV_FORMAT_STRING && property->data) {
                const QByteArray drivers(*static_cast<char **>(property->data));
                postMpvEvent(generation, [this, drivers] {
                    if (m_sessionActive && !m_platformAudioRoute.isEmpty()
                        && PlaybackFailurePolicy::shouldReloadAudio(
                            m_mpvAudioDriver, drivers, m_mpvAudioDeviceOption, muted() || m_volume.load() == 0))
                        mpvCommand({ QByteArrayLiteral("ao-reload") });
                });
            }
            break;
        }
        if (event->reply_userdata == kAudioTrackReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            if (event->error < 0 || !property || !property->data || *static_cast<int64_t *>(property->data) <= 0)
                postMpvEvent(generation, [this] { selectAudioTrackAgain(); });
            break;
        }
        if (event->reply_userdata == (kCatchUpReply | m_catchUpSerial)) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            m_mpvSeconds = event->error < 0 ? qQNaN() : *static_cast<double *>(property->data);
            m_caughtUp.release();
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) == kPlaylistReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            const auto serial = event->reply_userdata & kMpvReplySerialMask;
            const auto *node = event->error >= 0 && property ? static_cast<const mpv_node *>(property->data) : nullptr;
            postMpvEvent(generation,
                [this, serial, ok = node != nullptr, rows = node ? localPlaylistRows(*node) : QVariantList()] {
                    if (serial != m_playlistSerial)
                        return;
                    if (!ok)
                        return failLoad(tr("mpv could not read the local playlist."));
                    setLocalPlaylist(rows);
                });
            break;
        }
        if (event->reply_userdata == kSubtitleLayoutReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            std::optional<MpvOption> option;
            if (event->error >= 0 && property && property->data && property->format == MPV_FORMAT_STRING)
                option = MpvOption { property->name, *static_cast<char *const *>(property->data) };
            postMpvEvent(generation, [this, option] {
                if (option)
                    m_savedSubtitleLayout.push_back(*option);
                --m_subtitleLayoutReads;
                restoreSubtitleLayout();
            });
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) == kSpeedReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            if (event->error < 0 || !property || !property->data)
                break;
            postMpvEvent(generation,
                [this, speed = *static_cast<double *>(property->data),
                    serial = event->reply_userdata & kMpvReplySerialMask] {
                    if (serial != m_speedSerial || m_syncPlaybackSpeedActive
                        || qFuzzyCompare(effectivePlaybackSpeed(), speed))
                        return;
                    if (m_mpvOptionPlatform == MpvOptionProfile::Platform::WebOS) {
                        m_starfishSpeed = speed;
                    } else {
                        m_playbackSpeed = speed;
                        emit playbackSpeedChanged();
                    }
                    emit effectivePlaybackSpeedChanged();
                });
            break;
        }
        if (event->reply_userdata == kDemuxerUsageReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            qint64 bytes = -1, forward = -1;
            bool underrun = false, eof = true;
            double ahead = 0, end = 0, interval = 0;
            std::optional<QList<QPointF>> ranges;
            if (event->error >= 0 && property && property->data && property->format == MPV_FORMAT_NODE) {
                const auto& node = *static_cast<const mpv_node *>(property->data);
                if (node.format == MPV_FORMAT_NODE_MAP && node.u.list) {
                    for (int i = 0; i < node.u.list->num; ++i) {
                        const auto key = QLatin1String(node.u.list->keys[i]);
                        const auto& value = node.u.list->values[i];
                        if (key == "seekable-ranges" && value.format == MPV_FORMAT_NODE_ARRAY && value.u.list)
                            ranges = seekableRanges(*value.u.list);
                        else if (key == "video-keyframe-interval" && value.format == MPV_FORMAT_DOUBLE)
                            interval = value.u.double_;
                        else if (key == "total-bytes" && value.format == MPV_FORMAT_INT64)
                            bytes = value.u.int64;
                        else if (key == "fw-bytes" && value.format == MPV_FORMAT_INT64)
                            forward = value.u.int64;
                        else if (key == "underrun" && value.format == MPV_FORMAT_FLAG)
                            underrun = value.u.flag;
                        else if (key == "eof" && value.format == MPV_FORMAT_FLAG)
                            eof = value.u.flag;
                        else if (key == "cache-duration" && value.format == MPV_FORMAT_DOUBLE)
                            ahead = value.u.double_;
                        else if (key == "cache-end" && value.format == MPV_FORMAT_DOUBLE)
                            end = value.u.double_;
                    }
                }
            }
            postMpvEvent(
                generation, [this, bytes, forward, underrun, eof, ahead, end, interval, ranges = std::move(ranges)] {
                    m_demuxerUsagePending = false;
                    m_keyframeInterval = interval;
                    m_seekRanges = ranges.value_or(QList<QPointF>());
                    if (m_bufferedRangeRequested.exchange(false) && ranges)
                        updateBufferedRange(*ranges);
                    m_demuxerUsageKnown = bytes >= 0;
                    if (m_demuxerUsageKnown)
                        m_committedDemuxerBytes = bytes;
                    if (useQueueStall() && m_sessionActive && m_fileLoaded)
                        setBuffering(m_queueStall.update(QDeadlineTimer::current().deadline(),
                            { m_positionTracker.position(), m_positionTracker.duration(), ahead, forward, underrun, eof,
                                pauseRequested() || m_paused,
                                !m_seekDispatchReady || m_pendingSeek || m_seeking || m_scrubbing
                                    || m_positionTracker.seekInFlight(),
                                m_session.live, m_mediaKind == QLatin1String("video") && isHttpUrl(m_session.url),
                                end > 0 ? m_timeline.sourceSeconds(end) : 0 }));
                });
            break;
        }
        if (event->reply_userdata == kColorDiagnosticReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            if (event->error >= 0 && property && property->data && property->format == MPV_FORMAT_STRING) {
                const auto *value = *static_cast<char *const *>(property->data);
                if (value)
                    qInfo().noquote() << "player: color diagnostics ->" << property->name << '=' << value;
            }
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) == kInitialPauseReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            if (event->error >= 0 && property && property->data && property->format == MPV_FORMAT_FLAG) {
                const bool paused = *static_cast<int *>(property->data);
                const auto serial = event->reply_userdata & kMpvReplySerialMask;
                postMpvEvent(generation, [this, serial, paused] {
                    if (serial == m_pauseCommandSerial)
                        applyMpvPauseState(paused);
                });
            }
            break;
        }
        if ((event->reply_userdata & kMpvReplyKindMask) == kPauseReadReply) {
            const auto serial = event->reply_userdata & kMpvReplySerialMask;
            const auto *property = static_cast<mpv_event_property *>(event->data);
            const bool valid = event->error >= 0 && property && property->data && property->format == MPV_FORMAT_FLAG;
            const bool paused = valid && *static_cast<int *>(property->data);
            postMpvEvent(generation, [this, generation, serial, valid, paused] {
                if (serial != m_pauseCommandSerial)
                    return;
                if (!valid) {
                    m_pauseCommandState = QStringLiteral("read-error");
                    return;
                }
                applyMpvPauseState(paused);
                if (!m_sessionActive || generation != m_mpvEventGeneration || serial != m_pauseCommandSerial)
                    return;
                if (paused == m_pauseCommandTarget) {
                    m_pauseCommandState = paused ? QStringLiteral("paused") : QStringLiteral("playing");
                } else if (!m_pauseCommandRetried && m_fileLoaded) {
                    // The core acknowledged the latest request but its actual
                    // option still differs. Apply that same intent once.
                    m_pauseCommandRetried = true;
                    sendMpvPauseRequest();
                } else {
                    m_pauseCommandState = QStringLiteral("mismatch");
                }
            });
            break;
        }
        if (event->reply_userdata == kCacheSpeedReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            const qint64 bytesPerSecond
                = event->error >= 0 && property && property->data && property->format == MPV_FORMAT_INT64
                ? *static_cast<int64_t *>(property->data)
                : -1;
            postMpvEvent(generation, [this, bytesPerSecond] {
                m_cacheSpeedQueryPending = false;
                logStreamingPerformance(bytesPerSecond);
            });
            break;
        }
        if (event->reply_userdata == kInitialTrackListReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            const auto *node = event->error >= 0 && property && property->format == MPV_FORMAT_NODE
                ? static_cast<const mpv_node *>(property->data)
                : nullptr;
            const auto tracks = node ? std::optional(PlaybackTrackParser::parseTracks(node)) : std::nullopt;
            postMpvEvent(generation, [this, tracks] {
                if (tracks) {
                    applyParsedTracks(*tracks);
                    const int audio = tracks->audioIds.size() > 1 ? tracks->automaticAudio(m_subtitlePreferences) : -1;
                    if (m_initialTrackSelectionPending)
                        restoreInitialTrackSelection(audio);
                    else {
                        chooseAudio(audio);
                        chooseSubtitle();
                    }
                    emit tracksChanged();
                } else {
                    m_initialTrackSelectionPending = false;
                    forgetAwaitedTracks();
                }
                updateReportedStreamSelection(true);
            });
            break;
        }
        if (event->reply_userdata == kNetworkMetricsReply) {
            const auto *property = static_cast<mpv_event_property *>(event->data);
            const QVariantMap metrics
                = event->error >= 0 && property && property->data && property->format == MPV_FORMAT_NODE
                ? networkMetricValue(*static_cast<const mpv_node *>(property->data)).toMap()
                : QVariantMap();
            postMpvEvent(generation, [this, metrics] {
                m_networkQueryPending = false;
                if (metrics.isEmpty())
                    return;
                const auto previous = std::exchange(m_networkMetrics, metrics);
                // Confirm spare memory at the next transport reading. Waiting
                // for two five-second polls can exhaust a thin packet cache.
                const auto request = metrics.value(QStringLiteral("requested-range-grant-bytes")).toLongLong();
                if (!m_activeUserMpvConfig
                    && (request != previous.value(QStringLiteral("requested-range-grant-bytes")).toLongLong()
                        || (m_distantFilm && solePrimaryStream(previous) != solePrimaryStream(metrics))
                        || (request > m_jointExtraGrantBytes && m_previousMemoryCandidate > m_jointExtraGrantBytes)))
                    sampleStreamingMemory();
                if (!m_api || m_networkOrigin.isEmpty())
                    return;
                const qint64 now = QDateTime::currentMSecsSinceEpoch();
                // Only a file read as fast as the line gives it measures the line while
                // it waits. A film the server converts or repacks waits for the server as
                // well, and live television comes as it is broadcast. A film that loads
                // or jumps starts again, over new connections.
                const bool original = m_session.playMethod != QLatin1String("Transcode");
                const bool asFastAsItComes = m_session.playMethod == QLatin1String("DirectPlay") && !m_session.live;
                const auto film = !m_fileLoaded || m_seeking      ? LinkMeter::Film::Starting
                    : asFastAsItComes && m_buffering && !m_paused ? LinkMeter::Film::Waiting
                                                                  : LinkMeter::Film::Playing;
                const auto reading
                    = m_linkMeter.update(now, metrics.value(QStringLiteral("copy-in-bytes")).toLongLong(), film);
                QVariantMap sample = metrics;
                // The transport's own samples describe an undisturbed film only.
                if (m_seeking || m_paused || !original)
                    sample.remove(QStringLiteral("transport-samples"));
                const quint64 streamId = metrics.value(QStringLiteral("stream-id")).toULongLong();
                sample.insert(QStringLiteral("stream-id"),
                    QVariant::fromValue<quint64>((m_mpvEventGeneration << 32) | (streamId & 0xffffffffULL)));
                sample.insert(QStringLiteral("observed-at-ms"), now);
                sample.insert(QStringLiteral("media-bitrate"), networkMediaBitrate());
                sample.insert(QStringLiteral("delivered-bits-per-second"), reading.delivered);
                // A film that waits although more arrives than it needs is not held up by the line.
                if (reading.starved > 0 && reading.starved < networkMediaBitrate())
                    sample.insert(QStringLiteral("starved-bits-per-second"), reading.starved);
                m_api->updatePlaybackNetworkProfile(m_networkOrigin, sample);
            });
            break;
        }
        // EOF can make time-pos unavailable while an unpause refresh is queued.
        // An error reply can still carry a zero-filled DOUBLE payload.
        if ((event->reply_userdata & kMpvReplyKindMask) != kTimePosRefreshReply)
            break;

        std::optional<double> seconds;
        if (const auto *property = static_cast<mpv_event_property *>(event->data);
            event->error >= 0 && property && property->data && property->format == MPV_FORMAT_DOUBLE)
            seconds = *static_cast<double *>(property->data);
        postMpvEvent(generation, [this, seconds, serial = event->reply_userdata & kMpvReplySerialMask]() {
            if (serial == m_positionRefreshSerial && seconds)
                setPositionSeconds(*seconds, true);
        });
        break;
    }
    case MPV_EVENT_PROPERTY_CHANGE: {
        auto *property = static_cast<mpv_event_property *>(event->data);
        if (property
            && (strcmp(property->name, "audio-device") == 0 || strcmp(property->name, "audio-device-list") == 0
                || strcmp(property->name, "current-ao") == 0)) {
            const auto *node = property->format == MPV_FORMAT_NODE ? static_cast<mpv_node *>(property->data) : nullptr;
            const auto devices = strcmp(property->name, "audio-device-list") == 0
                ? std::optional(node ? audioDevices(*node) : QVariantMap())
                : std::nullopt;
            const bool driver = strcmp(property->name, "current-ao") == 0;
            const QByteArray value
                = property->format == MPV_FORMAT_STRING ? *static_cast<char **>(property->data) : nullptr;
            postMpvEvent(generation, [this, devices, driver, value] {
                noteAudioOutput(devices || driver ? QByteArray(m_mpvAudioDeviceOption) : value,
                    driver ? QString::fromUtf8(value) : QString(m_mpvAudioDriver), devices.value_or(m_mpvAudioDevices));
                refreshAudioFilters();
            });
            break;
        }
        if (property && strcmp(property->name, "audio-spdif") == 0) {
            const QByteArray codecs
                = property->format == MPV_FORMAT_STRING ? *static_cast<char **>(property->data) : nullptr;
            postMpvEvent(generation, [this, codecs]() {
                m_mpvAudioSpdif = codecs;
                refreshAudioFilters();
            });
            break;
        }
        if (property && strcmp(property->name, "current-tracks/video/id") == 0) {
            if (property->format == MPV_FORMAT_NONE)
                postMpvEvent(generation, [this] { checkPicture(); });
            break;
        }
        if (property && property->format == MPV_FORMAT_NONE && strcmp(property->name, "demuxer-cache-duration") == 0)
            postMpvEvent(generation, [this] { m_networkBufferSeconds = 0; });
        if (property && property->format == MPV_FORMAT_NONE && strcmp(property->name, "duration") == 0)
            postMpvEvent(generation, [this] { m_mpvDurationKnown = false; });
        if (property && property->format == MPV_FORMAT_NONE && strcmp(property->name, "demuxer-cache-time") == 0)
            postMpvEvent(generation, [this] { m_demuxedUntilSeconds = 0; });
        if (!property || !property->data)
            break;
        if (strcmp(property->name, "audio-out-params/hr-channels") == 0 && property->format == MPV_FORMAT_STRING) {
            const auto layout = QString::fromLatin1(*static_cast<const char **>(property->data));
            postMpvEvent(generation, [this, layout] {
                if (layout.isEmpty() || m_audioFilterOutputLayout == layout)
                    return;
                m_audioFilterOutputLayout = layout;
                refreshAudioFilters();
            });
            break;
        }
        if ((strcmp(property->name, "demuxer-cache-duration") == 0 || strcmp(property->name, "demuxer-cache-time") == 0
                || strcmp(property->name, "video-bitrate") == 0 || strcmp(property->name, "audio-bitrate") == 0)
            && property->format == MPV_FORMAT_DOUBLE) {
            const double value = *static_cast<double *>(property->data);
            const QByteArray name(property->name);
            postMpvEvent(generation, [this, name, value] {
                if (!std::isfinite(value) || value < 0)
                    return;
                if (name == "demuxer-cache-time")
                    m_demuxedUntilSeconds = value;
                else if (name == "demuxer-cache-duration")
                    m_networkBufferSeconds = value;
                else if (name == "video-bitrate")
                    m_networkVideoBitrate = value;
                else if (name == "audio-bitrate")
                    m_networkAudioBitrate = value;
            });
            break;
        }

        if (strcmp(property->name, "playlist") == 0) {
            postMpvEvent(generation, [this] {
                if (m_localPlaylist && m_playlistEdits.isEmpty())
                    readLocalPlaylist();
            });
            break;
        }
        if (strcmp(property->name, "idle-active") == 0 && property->format == MPV_FORMAT_FLAG) {
            const bool idle = *static_cast<int *>(property->data);
            postMpvEvent(generation, [this, idle] {
                if (idle && m_localPlaylist && m_localEntryStarted) {
                    scheduleMpvTeardown();
                    stopProgressReporting(!m_errorText.isEmpty());
                }
            });
            break;
        }
        if (strcmp(property->name, "pause") == 0 && property->format == MPV_FORMAT_FLAG) {
            const bool paused = *static_cast<int *>(property->data);
            postMpvEvent(generation, [this, paused] { applyMpvPauseState(paused); });
        } else if (strcmp(property->name, "paused-for-cache") == 0 && property->format == MPV_FORMAT_FLAG) {
            const bool buffering = *static_cast<int *>(property->data);
            postMpvEvent(generation, [this, buffering]() {
                if (useQueueStall())
                    return;
                if (buffering) {
                    // A link that runs dry again so soon is too slow for the
                    // film: gathering more stops it far less often for the same
                    // total wait. The first stop is mostly a start or a seek,
                    // and gathering more there only delays it.
                    const bool again = m_lastStall.isValid() && m_lastStall.elapsed() < kStallMemoryMs;
                    if (auto *handle = m_mpvLifecycle.handle())
                        setAsyncMpvProperty(handle, "cache-pause-wait", again ? "4" : "1");
                    m_lastStall.start();
                }
                setBuffering(buffering);
            });
        } else if (strcmp(property->name, "vo-delayed-frame-count") == 0 && property->format == MPV_FORMAT_INT64) {
            const qint64 count = *static_cast<int64_t *>(property->data);
            postMpvEvent(generation, [this, count]() {
                if (m_delayedFrames == count)
                    return;
                m_delayedFrames = count;
                emit performanceStatsChanged();
            });
        } else if ((strcmp(property->name, "estimated-vf-fps") == 0 || strcmp(property->name, "container-fps") == 0)
            && property->format == MPV_FORMAT_DOUBLE) {
            const bool container = strcmp(property->name, "container-fps") == 0;
            const double fps = *static_cast<double *>(property->data);
            postMpvEvent(generation, [this, container, fps]() {
                double& current = container ? m_containerFps : m_outputFps;
                if (qFuzzyCompare(current, fps))
                    return;
                current = fps;
                emit performanceStatsChanged();
            });
        } else if ((strcmp(property->name, "decoder-frame-drop-count") == 0
                       || strcmp(property->name, "frame-drop-count") == 0)
            && property->format == MPV_FORMAT_INT64) {
            const bool decoder = strcmp(property->name, "decoder-frame-drop-count") == 0;
            const qint64 count = *static_cast<int64_t *>(property->data);
            postMpvEvent(generation, [this, decoder, count]() {
                qint64& current = decoder ? m_decoderDroppedFrames : m_outputDroppedFrames;
                if (current == count)
                    return;
                current = count;
                emit performanceStatsChanged();
            });
        } else if (strcmp(property->name, "seekable") == 0 && property->format == MPV_FORMAT_FLAG) {
            const bool seekable = *static_cast<int *>(property->data);
            postMpvEvent(generation, [this, seekable]() {
                if (m_seekable == seekable)
                    return;
                m_seekable = seekable;
                notifyPlaybackStateChanged();
            });
        } else if (strcmp(property->name, "seeking") == 0 && property->format == MPV_FORMAT_FLAG) {
            const bool seeking = *static_cast<int *>(property->data);
            postMpvEvent(generation, [this, seeking]() {
                m_seeking = m_mpvSeeking = seeking;
                // mpv can clear this before it restarts playback. The seek is
                // not settled until the restart, so the watchdog stays armed.
                if (m_seeking || m_positionTracker.seekInFlight())
                    m_seekWatchdogTimer.start();
                else
                    m_seekWatchdogTimer.stop();
                notifyPlaybackStateChanged();
            });
        } else if (strcmp(property->name, "time-pos") == 0 && property->format == MPV_FORMAT_DOUBLE) {
            const double seconds = *static_cast<double *>(property->data);
            postMpvEvent(generation, [this, seconds]() { setPositionSeconds(seconds); });
        } else if (strcmp(property->name, "duration") == 0 && property->format == MPV_FORMAT_DOUBLE) {
            const double seconds = *static_cast<double *>(property->data);
            postMpvEvent(generation, [this, seconds]() {
                m_mpvDurationKnown = true;
                m_positionTracker.setDuration(m_timeline.sourceDuration(seconds));
                updateMediaSegment();
                notifyPositionChanged();
            });
        } else if (strcmp(property->name, "volume") == 0 && property->format == MPV_FORMAT_DOUBLE) {
            const auto volume = static_cast<int>(std::round(*static_cast<double *>(property->data)));
            postMpvEvent(generation, [this, volume]() {
                // Several levels in a row are answered in turn; only the last
                // one says anything new.
                if (!m_sessionActive || m_volumePendingGeneration == m_mpvEventGeneration)
                    return;
                m_volumeKnown = true;
                const int clampedVolume = qBound(0, volume, 100);
                if (m_volume.load() == clampedVolume)
                    return;
                m_volume = clampedVolume;
                emit volumeChanged();
            });
        } else if (strcmp(property->name, "fullscreen") == 0 && property->format == MPV_FORMAT_FLAG) {
            const bool fullscreen = *static_cast<int *>(property->data);
            const uint64_t serial = event->reply_userdata & kMpvReplySerialMask;
            postMpvEvent(generation, [this, fullscreen, serial]() {
                if (serial == m_fullscreenSyncSerial && m_window && m_window->fullScreen() != fullscreen)
                    m_window->toggleFullScreen();
            });
        } else if (strcmp(property->name, "speed") == 0 && property->format == MPV_FORMAT_DOUBLE) {
            // It may predate a newer shortcut press, so mpv is asked behind that.
            postMpvEvent(generation, [this]() {
                mpv_get_property_async(
                    m_mpvLifecycle.handle(), kSpeedReply | m_speedSerial, "speed", MPV_FORMAT_DOUBLE);
            });
        } else if (strcmp(property->name, "mute") == 0 && property->format == MPV_FORMAT_FLAG) {
            const bool muted = *static_cast<int *>(property->data);
            postMpvEvent(generation, [this, muted]() {
                if (!m_sessionActive)
                    return;
                m_muteKnown = true;
                if (m_muted.exchange(muted) != muted)
                    emit volumeChanged();
            });
        } else if (event->reply_userdata == kOutputDiagnosticObservation && property->format == MPV_FORMAT_STRING) {
            const auto value = *static_cast<char **>(property->data);
            qInfo() << "player: output diagnostic" << property->name << (value ? value : "unavailable");
        } else if (strcmp(property->name, "hwdec-current") == 0 && property->format == MPV_FORMAT_STRING) {
            const auto *decoder = static_cast<char **>(property->data);
            const QByteArray decoderName(decoder && *decoder ? *decoder : "");
            postMpvEvent(generation, [decoderName]() {
                qInfo() << "player: hardware decoder"
                        << (decoderName.isEmpty() ? QByteArrayLiteral("none") : decoderName);
            });
        } else if ((strcmp(property->name, "dwidth") == 0 || strcmp(property->name, "dheight") == 0)
            && property->format == MPV_FORMAT_INT64) {
            const bool isWidth = strcmp(property->name, "dwidth") == 0;
            const auto value = static_cast<int>(*static_cast<int64_t *>(property->data));
            postMpvEvent(generation, [this, isWidth, value]() {
                (isWidth ? m_videoWidth : m_videoHeight) = value;
                if (m_videoWidth > 0 && m_videoHeight > 0) {
                    platformVideoSizeChanged(m_videoWidth, m_videoHeight);
                    updateSubtitleViewport();
                    emit playbackStateChanged();
                }
            });
        } else if (strcmp(property->name, "video-out-params/rotate") == 0 && property->format == MPV_FORMAT_INT64) {
            const auto rotation = static_cast<int>(*static_cast<int64_t *>(property->data));
            postMpvEvent(generation, [this, rotation]() {
                if (std::exchange(m_videoRotation, rotation) != rotation) {
                    updateSubtitleViewport();
                    emit playbackStateChanged();
                }
            });
        } else if (strcmp(property->name, "video-params/transfer") == 0 && property->format == MPV_FORMAT_STRING) {
            const auto *transferValue = static_cast<char **>(property->data);
            const QByteArray transfer(transferValue && *transferValue ? *transferValue : "");
            postMpvEvent(generation, [this, transfer]() {
                m_hdrInput = MpvOptionProfile::isHdrTransfer(transfer);
                if (m_starfishVideoOutput)
                    updateHdrOutput(true);
                qInfo() << "player: input video transfer" << transfer << "HDR=" << m_hdrInput;
            });
        } else if (strcmp(property->name, "video-target-params/transfer") == 0
            && property->format == MPV_FORMAT_STRING) {
            const auto *transferValue = static_cast<char **>(property->data);
            const QByteArray transfer(transferValue && *transferValue ? *transferValue : "");
            postMpvEvent(generation, [this, transfer]() {
                m_targetTransfer = transfer;
                if (!m_starfishVideoOutput)
                    updateHdrOutput(true);
                qInfo() << "player: output video transfer" << transfer
                        << "HDR=" << MpvOptionProfile::isHdrTransfer(transfer);
            });
        } else if (strcmp(property->name, "track-list") == 0 && property->format == MPV_FORMAT_NODE) {
            const auto *node = static_cast<mpv_node *>(property->data);
            const ParsedPlaybackTracks tracks = PlaybackTrackParser::parseTracks(node);
            postMpvEvent(generation, [this, tracks]() {
                applyParsedTracks(tracks);
                if (m_localPlaylist && (tracks.hasVideo || !tracks.audioIds.isEmpty()))
                    setMediaKind(tracks.hasVideo ? QStringLiteral("video") : QStringLiteral("audio"));
                if (!m_initialTrackSelectionPending)
                    updateReportedStreamSelection(true);
                qInfo() << "player: subtitle tracks" << tracks.subtitleLabels.size() << "selected"
                        << tracks.selectedSubtitleIndex << "audio tracks" << tracks.audioLabels.size() << "selected"
                        << tracks.selectedAudioIndex;
                emit tracksChanged();
            });
        } else if (strcmp(property->name, "chapter-list") == 0 && property->format == MPV_FORMAT_NODE) {
            const auto *node = static_cast<mpv_node *>(property->data);
            QVariantList chapters = PlaybackTrackParser::parseChapters(node);
            postMpvEvent(generation, [this, chapters]() mutable {
                if (m_session.timelineOriginTicks > 0) {
                    for (QVariant& chapter : chapters) {
                        QVariantMap row = chapter.toMap();
                        row.insert(QStringLiteral("start"),
                            m_timeline.sourceSeconds(row.value(QStringLiteral("start")).toDouble()));
                        chapter = row;
                    }
                }
                if ((!m_fileLoaded && chapters.isEmpty()) || chapters == m_tracks.chapters())
                    return;
                m_tracks.setChapters(chapters);
                qInfo() << "player: chapters" << chapters.size();
                emit chaptersChanged();
            });
        } else if (strcmp(property->name, "chapter-list") == 0 && property->format == MPV_FORMAT_NONE) {
            postMpvEvent(generation, [this]() {
                // A replacement core initially reports the property as
                // unavailable. Keep the same item's chapters during loading.
                if (m_fileLoaded && m_tracks.clearChapters())
                    emit chaptersChanged();
            });
        } else if (strcmp(property->name, "chapter") == 0 && property->format == MPV_FORMAT_INT64) {
            const int chapter = static_cast<int>(*static_cast<int64_t *>(property->data));
            postMpvEvent(generation, [this, chapter]() {
                if (m_tracks.setCurrentChapter(chapter))
                    emit chaptersChanged();
            });
        }
        break;
    }
    case MPV_EVENT_END_FILE: {
        auto *endFile = static_cast<mpv_event_end_file *>(event->data);
        const bool failed = endFile && endFile->error < 0;
        const int endFileReason = endFile ? endFile->reason : -1;
        const int endFileError = endFile ? endFile->error : 0;
        const qint64 entryId = endFile ? endFile->playlist_entry_id : -1;
        std::optional<quint64> playlistHook;
        // An HLS list with no usable parts can end as a redirect without
        // an error. A normal playlist expansion has no refusal.
        const bool loadError = endFileError == MPV_ERROR_LOADING_FAILED || endFileError == MPV_ERROR_NETWORK;
        const bool openingEnd = loadError || endFileReason == MPV_END_FILE_REASON_REDIRECT;
        bool homeDenied = m_homeDeniedLogged;
        if ((endFileError == MPV_ERROR_NOTHING_TO_PLAY || openingEnd) && handle) {
            // mpv gives END_FILE priority over buffered log messages. Drain
            // the startup error before deciding whether this end is final.
            // The next wait invalidates event and its data.
            for (;;) {
                auto *pending = mpv_wait_event(handle, 0);
                if (pending->event_id == MPV_EVENT_NONE)
                    break;
                if (pending->event_id == MPV_EVENT_HOOK
                    && strcmp(static_cast<mpv_event_hook *>(pending->data)->name, "on_after_end_file") == 0)
                    playlistHook = static_cast<mpv_event_hook *>(pending->data)->id;
                else
                    handleMpvEvent(pending, generation, handle, headers);
                // A queued START_FILE resets the flag for the next entry.
                homeDenied |= m_homeDeniedLogged;
            }
        }
        // The hook may have been drained above or may arrive on a later wait.
        // Only a possible filter retry needs to run behind the queued END_FILE.
        m_deferPlaylistHook = endFileError == MPV_ERROR_NOTHING_TO_PLAY && m_filterFailureLogged;
        const int status = loadError ? m_httpErrorLogged : 0;
        const bool badCert = m_certificateFailureLogged && loadError;
        const bool denied = homeDenied && openingEnd;
        postMpvEvent(generation,
            [this, generation, failed, endFileReason, endFileError, entryId, badCert, status, denied, loadError]() {
                const bool rejectedAtStartup = std::exchange(m_restoreAudioTrackAfterFilterFailure, false);
                if (endFileError == MPV_ERROR_NOTHING_TO_PLAY && rejectedAtStartup
                    && m_audioFilterRetryEntry != entryId) {
                    // Reuse the entry and core, including the original start,
                    // transport and track options. Keep the load pending.
                    m_audioFilterRetryEntry = entryId;
                    if (mpvCommand({ "playlist-play-index", m_localPlaylist ? "current" : "0" }))
                        return;
                }
                m_mpvEndReason = endFileReason;
                m_mpvEndError = endFileError;
                // A read interruption after opening can resume. An initial failure
                // still belongs to the normal opening-error path.
                const bool lostStream = m_fileLoaded && endFileReason == MPV_END_FILE_REASON_ERROR
                    && (endFileError == MPV_ERROR_NETWORK
                        || (endFileError == MPV_ERROR_LOADING_FAILED && isHttpUrl(m_session.url)));
                const bool deniedAtOpen = denied && !m_fileLoaded;
                // A failed read of the file tail can follow the last frame.
                // Without a duration only a real EOF proves completion.
                const auto endOfFilm = [&](double position, double duration) {
                    const bool tail = lostStream && duration > 0;
                    return PlaybackFailurePolicy::classifyFileEnd(failed && !tail,
                        tail ? MPV_END_FILE_REASON_EOF : endFileReason, position, duration, playedSinceSeek(tail));
                };
                if (m_localPlaylist) {
                    if (deniedAtOpen || endFileReason != MPV_END_FILE_REASON_REDIRECT) {
                        const auto fileEnd = endOfFilm(m_positionTracker.position(), m_positionTracker.duration());
                        const bool completed = fileEnd == PlaybackFailurePolicy::FileEnd::Completed;
                        const bool broken = isHttpUrl(m_session.url)
                            && (lostStream || fileEnd == PlaybackFailurePolicy::FileEnd::Interrupted);
                        if (deniedAtOpen || (!completed && (failed || broken))) {
                            const auto message = deniedAtOpen ? QStringLiteral("origin_denied")
                                : broken ? QString::fromLatin1(PlaybackFailurePolicy::kBrokenStreamMessage)
                                         : localPlaybackProblem(endFileError, m_session.url);
                            // Let mpv advance normally. Only the last entry ends
                            // the session and can offer a retry.
                            if (m_localPlaylistEntries.isEmpty()
                                || m_localPlaylistEntries.last().toMap().value("current").toBool())
                                return failLoad(message);
                            emit localEntrySkipped(message);
                        }
                        if (completed)
                            m_positionTracker.accept();
                        // A sleep timer can stop the playlist from the end notification.
                        // Retire the entry first so Stop cannot announce it a second time.
                        const auto ended = std::exchange(m_localEntryId, -1);
                        emit localEntryEnded(QString::number(ended),
                            playbackPositionTicks(m_positionTracker.confirmedPosition()), completed);
                    }
                    if (generation != m_mpvEventGeneration)
                        return;
                    m_mpvDurationKnown = false;
                    m_localEntryId = -1;
                    if (!m_lentFiles.empty() && m_playlistEdits.isEmpty())
                        readLocalPlaylist();
                    m_picture = Picture::None;
                    m_fileLoaded = false;
                    setBufferedRange({});
                    m_seekable = false;
                    m_seekDispatchReady = false;
                    m_pendingSeek = false;
                    m_seekWatchdogTimer.stop();
                    m_openingTimer.stop();
                    refreshLocalPlaylist();
                    emit playbackStateChanged();
                    return;
                }
                // Its session goes on in the stream that was asked for.
                if (m_conversionEnded) {
                    m_fileLoaded = m_seekDispatchReady = false;
                    setBufferedRange({});
                    return;
                }
                if (deniedAtOpen)
                    return failLoad(QStringLiteral("origin_denied"));
                if (badCert && !m_fileLoaded)
                    return failLoad(tr("The media server’s certificate could not be verified."));
                m_mpvLifecycle.cancelFileLoad();
                const double positionSeconds = m_positionTracker.position();
                double durationSeconds = m_positionTracker.duration();
                // A converted stream is listed in whole pieces and can claim
                // seconds the film does not have. The running time decides.
                if (m_session.converted() && m_session.runtimeTicks > 0)
                    durationSeconds
                        = std::min(durationSeconds, static_cast<double>(m_session.runtimeTicks) / 10000000.0);
                const bool live = m_session.live;
                auto fileEnd = live ? PlaybackFailurePolicy::classifyLiveFileEnd(failed, endFileReason)
                                    : endOfFilm(positionSeconds, durationSeconds);
                if (lostStream && (live || durationSeconds <= 0))
                    fileEnd = PlaybackFailurePolicy::FileEnd::Interrupted;
                const bool playbackFailed = fileEnd == PlaybackFailurePolicy::FileEnd::Failed;
                const bool completed = fileEnd == PlaybackFailurePolicy::FileEnd::Completed;
                const bool interrupted = fileEnd == PlaybackFailurePolicy::FileEnd::Interrupted;
                qInfo() << "player: end file (main thread) failed=" << failed << "completed=" << completed
                        << "interrupted=" << interrupted << "position=" << positionSeconds
                        << "duration=" << durationSeconds << "played=" << playedSinceSeek()
                        << "sessionActive=" << m_sessionActive << "reason=" << endFileReason
                        << endFileReasonName(endFileReason) << "error=" << endFileError
                        << (endFileError < 0 ? mpv_error_string(endFileError) : "");
                if (playbackFailed) {
                    // Loading fails when the stream does not open. A file that came
                    // and cannot be played has an error of its own.
                    m_errorText = loadError && (m_usingSystemProxy || isHttpUrl(m_session.url))
                        ? streamProblem()
                        : tr("Playback failed: %1").arg(QString::fromUtf8(mpv_error_string(endFileError)));
                    // Which stream mpv could not open is the first thing anyone
                    // reading this log wants to know.
                    qWarning() << "player: playback failed method=" << m_session.playMethod
                               << "url=" << sanitizedDiagnosticUrl(m_session.url);
                }
                const qint64 interruptedTicks = resumeTicks();
                const bool paused = pauseRequested();
                const QString failedItemId = m_session.itemId;
                const bool resumable = PlaybackFailurePolicy::shouldResumeInterrupted(
                    static_cast<double>(m_session.startTimeTicks) / 10000000.0, positionSeconds,
                    m_positionTracker.playedSeconds());
                // playbackStopped may synchronously start the successor. Schedule
                // against the ending core before emitting it, never its replacement.
                const auto retryMute = m_restoreMute ? std::optional(m_muted.load()) : std::nullopt;
                scheduleMpvTeardown();
                stopProgressReporting(
                    playbackFailed, completed, false, !m_fileLoaded && !live && isHttpUrl(m_session.url) ? status : 0);
                if (generation != m_mpvEventGeneration)
                    return;
                if (interrupted) {
                    // A live stream rejoins at its live edge, never a position.
                    emit playbackInterrupted(failedItemId, live ? 0 : interruptedTicks, resumable, retryMute, paused);
                }
            });
        if (playlistHook)
            continuePlaylist(*playlistHook);
        break;
    }
    case MPV_EVENT_SHUTDOWN:
        postMpvEvent(generation, [this]() {
            qInfo() << "player: mpv shutdown";
            scheduleMpvTeardown();
            if (m_sessionActive)
                stopProgressReporting(false);
        });
        break;
    case MPV_EVENT_LOG_MESSAGE: {
        const auto *message = static_cast<mpv_event_log_message *>(event->data);
        if (!message)
            break;
        QByteArray text = QByteArray(message->text).trimmed();
        if (text.isEmpty())
            break;
        // A nested request can fail while the main stream is still playing.
        if (text == "Home network connection denied." && qstrcmp(message->prefix, "curl") == 0)
            m_homeDeniedLogged = true;
        if (text.startsWith("TLS certificate verification failed.") && qstrcmp(message->prefix, "curl") == 0)
            m_certificateFailureLogged = true;
        if (qstrcmp(message->prefix, "curl") == 0) {
            if (text.startsWith("HTTP error "))
                m_httpErrorLogged = text.mid(qstrlen("HTTP error ")).toInt();
            else if (text.startsWith("HTTP ") && text.endsWith(", access denied"))
                m_httpErrorLogged = text.mid(qstrlen("HTTP "), 3).toInt();
            else if (text.startsWith("Transfer failed (HTTP ")) {
                m_retryStatus = text.mid(qstrlen("Transfer failed (HTTP "), 3).toInt();
                if (m_retryStatus < 500)
                    m_refusedSince.invalidate();
                else if (!m_refusedSince.isValid())
                    m_refusedSince.start();
                else if (m_refusedSince.elapsed() > kOpeningRefusalMs)
                    postMpvEvent(generation, [this, status = m_retryStatus] { refuseOpening(status); });
            } else if (text == "Network retry deadline exceeded") {
                m_httpErrorLogged = m_retryStatus;
                m_refusedSince.invalidate();
            }
        }
        // A server ends a conversion that was paused for long.
        if ((m_httpErrorLogged == 404 || m_httpErrorLogged == 410) && text.startsWith("hls: Failed to open segment"))
            postMpvEvent(generation, [this] {
                if (m_fileLoaded && m_pausedSinceOpen)
                    noteConversionEnded();
            });
        text = withoutHeaders(std::move(text), headers);
        if (static_cast<int>(message->log_level) <= m_mpvLogLevelRank.load(std::memory_order_relaxed))
            qInfo().nospace() << "mpv/" << message->prefix << " [" << message->level << "] " << text.constData();
        if (message->prefix && strcmp(message->prefix, "cplayer") == 0
            && text == QByteArrayLiteral("Audio filter initialized failed!")) {
            m_filterFailureLogged = true;
            postMpvEvent(generation, [this] { recoverFailedAudioFilter(); });
        }
        break;
    }
    default:
        break;
    }
}

bool PlayerController::useQueueStall() const
{
    // loadlist expands inside mpv. Its entries never got the per-file
    // cache-pause options that Starfish uses for directly appended links.
    return m_mpvOptionPlatform == MpvOptionProfile::Platform::WebOS
        && ((m_localPlaylist && m_localEntryFromList)
            || !MpvOptionProfile::starfishCachePause(m_session, m_starfishVideoOutput));
}

void PlayerController::setBuffering(bool buffering)
{
    if (m_buffering == buffering)
        return;
    m_buffering = buffering;
    qInfo() << "player: buffering" << buffering;
    notifyPlaybackStateChanged();
}

void PlayerController::notifyPlaybackStateChanged()
{
    const bool wasAdvancing = m_uiPositionTimer.isActive();
    updateUiPositionTimer();
    // A pause or buffering transition freezes the clock at the latest mpv
    // sample. Seek gestures already publish their optimistic target directly.
    if (wasAdvancing && !m_uiPositionTimer.isActive() && !m_positionTracker.seekInFlight())
        notifyPositionChanged();
    // A seek is given longer: the viewer asked for it and expects a moment.
    const bool waiting = m_buffering || m_seeking;
    if (waiting && !m_waitingForData)
        m_bufferingNoticeTimer.start(m_buffering ? 500 : 1500);
    m_waitingForData = waiting;
    emit playbackStateChanged();
}

bool PlayerController::playedSinceSeek(bool lost) const
{
    // The last moment of a file may pass between two reports of the clock, and
    // the end of a clip too short to keep one is taken at its word. A stream
    // that broke has given no such word.
    return m_positionTracker.played()
        || (!lost && m_positionTracker.duration() < PlaybackPositionTracker::minimumDurationForEndMargin)
        || (positionAdvancing() && m_positionTracker.sampleAgeMs() >= 50);
}

qint64 PlayerController::resumeTicks() const
{
    // A viewer who had just sought somewhere wants to be there.
    return playbackPositionTicks(m_positionTracker.position());
}

bool PlayerController::positionAdvancing() const
{
    return m_sessionActive && m_fileLoaded && !m_paused && !m_buffering && !m_seeking
        && m_positionTracker.canEstimatePosition();
}

void PlayerController::updateUiPositionTimer()
{
    if (!positionAdvancing()) {
        m_uiPositionTimer.stop();
    } else if (!m_uiPositionTimer.isActive()) {
        // The clock goes on from where it stood, not from when it stopped.
        m_positionTracker.update(m_positionTracker.position());
        m_uiPositionTimer.start();
    }
}

double PlayerController::clampedPosition(double seconds) const
{
    return m_positionTracker.clamp(seconds);
}

double PlayerController::reachablePosition(double seconds) const
{
    // Going to the very end leaves a moment to play: an end counts only when
    // something played before it, or a lost connection would look the same.
    const double target = clampedPosition(seconds);
    const double duration = m_positionTracker.duration();
    if (m_session.live || duration <= 0)
        return target;
    const double margin = PlaybackPositionTracker::endMargin(duration, effectivePlaybackSpeed());
    return qMin(target, qMax(m_positionTracker.position(), duration - margin));
}

double PlayerController::seekAnchorSeconds()
{
    // While a seek is in flight the tracker already reads as its target, so a
    // gesture chained onto one compounds instead of starting again from the
    // position mpv has not left yet.
    return m_positionTracker.position();
}

bool PlayerController::requestMpvPositionRefresh(const char *reason)
{
    auto *handle = m_mpvLifecycle.handle();
    if (!m_sessionActive || !handle)
        return false;

    m_positionRefreshSerial = (m_positionRefreshSerial + 1) & kMpvReplySerialMask;
    const int error
        = mpv_get_property_async(handle, kTimePosRefreshReply | m_positionRefreshSerial, "time-pos", MPV_FORMAT_DOUBLE);
    if (error < 0)
        qWarning() << "player: async time-pos refresh failed" << (reason ? reason : "unknown")
                   << mpv_error_string(error);
    return error >= 0;
}

void PlayerController::notifyPositionChanged()
{
    // The clock ticks four times a second; the length of the item does not.
    if (const double duration = m_positionTracker.duration(); duration != m_notifiedDuration) {
        m_notifiedDuration = duration;
        emit durationChanged();
    }
    emit positionChanged();
}

void PlayerController::setPositionSeconds(double seconds, bool publishImmediately)
{
    // Tearing down mpv leaves its last position events queued for the main
    // thread, so they land after play() has reset the tracker for the new item
    // -- and they are about the item that just ended. Until the new file's
    // first playback restart the tracker already holds the requested start
    // position: mpv announces the loaded file before it seeks to that start,
    // and its clock reads 0 in between. Nothing it says before then is the
    // viewer's position.
    if (!m_fileLoaded || !m_seekDispatchReady || !std::isfinite(seconds) || m_positionTracker.seekInFlight())
        return;

    // The measured spacing is an average. If a longer gap took a forward
    // click backwards, retry its target exactly before publishing the landing.
    if (const auto from = std::exchange(m_forwardClickFrom, std::nullopt); from
        && m_timeline.sourceSeconds(seconds) < *from
        && beginSeekCommand(m_positionTracker.position(), QByteArrayLiteral("absolute+exact")))
        return;
    const bool firstSample = !m_positionTracker.canEstimatePosition();
    const bool changed = m_positionTracker.update(m_timeline.sourceSeconds(seconds));
    updateUiPositionTimer();

    // Every observation still reaches the tracker and segment boundaries.
    // Normal playback publishes its extrapolated UI clock at 250 ms instead
    // of also invalidating every QML/JNI consumer for each mpv sample. A first
    // sample, explicit refresh, or changed frozen position remains immediate.
    if (publishImmediately || firstSample || (changed && !m_uiPositionTimer.isActive()))
        notifyPositionChanged();
    if (!m_seeking && m_segmentSeekFrom) {
        m_segmentTracker.noteSeek(*m_segmentSeekFrom, m_positionTracker.position());
        m_segmentSeekFrom.reset();
    }
    if (!m_seeking)
        reportRefreshedPosition();
    updateMediaSegment();
}

void PlayerController::updateMediaSegment()
{
    std::optional<MediaSegmentTracker::Action> action;
    if (m_sessionActive && m_fileLoaded && m_seekDispatchReady && !m_seeking && !m_segmentSeekFrom
        && m_positionTracker.hasPlaybackPosition()) {
        action = m_segmentTracker.action(
            m_positionTracker.position(), m_positionTracker.duration(), !m_paused && !m_groupPlaybackActive);
    }
    if (action && action->mode == MediaSegmentTracker::Mode::AutoSkip) {
        m_segmentTracker.dismiss(m_positionTracker.position(), m_positionTracker.duration());
        beginSeekCommand(action->endSeconds, QByteArrayLiteral("absolute+exact"));
        return;
    }
    setSegmentPrompt(std::move(action));
}

void PlayerController::setSegmentPrompt(std::optional<MediaSegmentTracker::Action> prompt)
{
    if (m_segmentPrompt == prompt)
        return;
    m_segmentPrompt = std::move(prompt);
    emit segmentsChanged();
}

QString PlayerController::activeSegmentType() const
{
    return m_segmentPrompt ? m_segmentPrompt->type : QString();
}
double PlayerController::activeSegmentEndSeconds() const
{
    return m_segmentPrompt ? m_segmentPrompt->endSeconds : 0.0;
}
bool PlayerController::trickplayAvailable() const
{
    return m_trickplay && m_trickplay->available();
}

void PlayerController::skipActiveSegment()
{
    if (!m_segmentPrompt)
        return;
    const double target = m_segmentPrompt->endSeconds;
    dismissActiveSegment();
    seek(target);
}

void PlayerController::dismissActiveSegment()
{
    if (!m_segmentPrompt)
        return;
    m_segmentTracker.dismiss(m_positionTracker.position(), m_positionTracker.duration());
    setSegmentPrompt({});
}

void PlayerController::applyDemuxerCacheTarget(const StreamingCacheTarget& target, bool applyLive)
{
    if (m_activeDemuxerTarget != target) {
        m_activeDemuxerTarget = target;
        emit cacheTargetChanged();
    }
    const auto changedByQuarter = [](qint64 previous, qint64 current) {
        return current != previous && 4 * std::abs(current - previous) >= previous;
    };
    if (!m_loggedDemuxerTarget || changedByQuarter(m_loggedDemuxerTarget->forwardBytes, target.forwardBytes)
        || changedByQuarter(m_loggedDemuxerTarget->backBytes, target.backBytes)) {
        m_loggedDemuxerTarget = target;
        qInfo("player: demuxer cache target forward=%lldMiB back=%lldMiB",
            static_cast<long long>(target.forwardBytes / (1024LL * 1024)),
            static_cast<long long>(target.backBytes / (1024LL * 1024)));
    }

    if (!applyLive || m_activeUserMpvConfig || m_demuxerCacheReplies > 0 || m_appliedDemuxerTarget == target)
        return;
    if (auto *handle = m_mpvLifecycle.handle())
        writeDemuxerCacheTarget(handle);
}

void PlayerController::writeDemuxerCacheTarget(mpv_handle *handle)
{
    m_demuxerCacheSerial = (m_demuxerCacheSerial + 1) & kMpvReplySerialMask;
    m_pendingDemuxerTarget = m_activeDemuxerTarget;
    m_demuxerCacheReplies = 2;
    m_demuxerCacheFailed = false;
    for (const auto& property : { std::pair { "demuxer-max-bytes", m_activeDemuxerTarget.forwardBytes },
             std::pair { "demuxer-max-back-bytes", m_activeDemuxerTarget.backBytes } }) {
        const int error = writeDemuxerCacheProperty(
            handle, kDemuxerCacheReply | m_demuxerCacheSerial, property.first, property.second);
        if (error < 0)
            completeDemuxerCacheWrite(m_demuxerCacheSerial, error);
    }
}

int PlayerController::writeDemuxerCacheProperty(mpv_handle *handle, quint64 reply, const char *name, qint64 bytes)
{
    if (m_cachePropertyWriter)
        return m_cachePropertyWriter(handle, reply, name, bytes);
    int64_t value = bytes;
    return mpv_set_property_async(handle, reply, name, MPV_FORMAT_INT64, &value);
}

void PlayerController::completeDemuxerCacheWrite(quint64 serial, int error)
{
    if (serial != m_demuxerCacheSerial || m_demuxerCacheReplies <= 0)
        return;
    if (error < 0) {
        m_demuxerCacheFailed = true;
        m_appliedDemuxerTarget.reset();
        qWarning() << "player: cache property update failed error=" << error;
    }
    if (--m_demuxerCacheReplies == 0 && !m_demuxerCacheFailed) {
        m_appliedDemuxerTarget = m_pendingDemuxerTarget;
        // What changed while mpv had yet to answer.
        applyDemuxerCacheTarget(m_activeDemuxerTarget, true);
    }
}

void PlayerController::updateStreamingMemoryGrant()
{
    ++m_memorySampleSerial;
    applyStreamingMemory(m_memoryProbe(), platformMemoryPolicy());
}

void PlayerController::updateStreamingMemoryInterval()
{
    const bool networkFilm = m_mpvOptionPlatform == MpvOptionProfile::Platform::WebOS && m_mediaKind == u"video"
        && !m_session.live && isHttpUrl(m_session.url);
    m_streamingMemoryTimer.setInterval(networkFilm ? 1000 : 5000);
}

void PlayerController::sampleStreamingMemory()
{
    // Reading free memory means reading /proc and walking the cgroup tree. A
    // periodic sample is in no hurry, so it does that off the interface thread;
    // only a change that has to take effect now (updateStreamingMemoryGrant)
    // reads in place, and it outranks a sample still on its way.
    if (m_memorySamplingStopped || m_memorySamplePending)
        return;
    struct Sample {
        PlatformStreamingMemoryState memory;
        PlatformMemoryPolicy policy;
    };
    // Only the watcher belongs to the player. Removing it disconnects
    // delivery without waiting for a running system probe.
    auto *watcher = new QFutureWatcher<Sample>(this);
    m_memorySamplePending = watcher;
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, serial = m_memorySampleSerial] {
        m_memorySamplePending = nullptr;
        watcher->deleteLater();
        if (serial == m_memorySampleSerial && !watcher->isCanceled()) {
            const auto sample = watcher->result();
            applyStreamingMemory(sample.memory, sample.policy);
        }
    });
    watcher->setFuture(
        Async::background([probe = m_memoryProbe] { return Sample { probe(), platformMemoryPolicy() }; }));
}

void PlayerController::applyStreamingMemory(
    const PlatformStreamingMemoryState& memory, const PlatformMemoryPolicy& policy)
{
    constexpr qint64 mib = 1024LL * 1024;
    const qint64 total = memory.totalBytes > 0 ? memory.totalBytes : policy.totalBytes;
    const bool constrained = platformMpvOptionProfile() == MpvOptionProfile::Platform::WebOS
        || (total > 0 && total < policy.lowMemoryBytes);
    const auto& options = m_sessionActive ? m_sessionStreamingOptions : m_streamingOptions;
    const qint64 effectiveTotal = total > 0 ? total : policy.fallbackBytes;
    // An explicit OS warning still returns the loan immediately.
    const bool pressed
        = m_memoryPressure.isValid() && m_memoryPressure.elapsed() < (memory.tvUsableBytes >= 0 ? 3000 : 60'000);
    StreamingCacheInput input {
        .totalMemoryBytes = effectiveTotal,
        .availableMemoryBytes = memory.availableBytes,
        .availableMemoryKnown = memory.available && !pressed,
        .constrainedDevice = constrained,
        .autoScaleEnabled = false,
        .configuredForwardBytes = m_forwardCacheSizeMiB > 0 ? qint64(m_forwardCacheSizeMiB) * mib : 0,
    };
    const StreamingCacheTarget baseline = computeStreamingCacheTarget(input);
    const qint64 baselineBytes = baseline.forwardBytes + baseline.backBytes;
    input.autoScaleEnabled = true;
    if (m_demuxerUsageKnown && m_appliedDemuxerTarget) {
        const qint64 limit = m_appliedDemuxerTarget->forwardBytes + m_appliedDemuxerTarget->backBytes;
        input.residentExtraBytes = std::max<qint64>(0, std::min(m_committedDemuxerBytes, limit) - baselineBytes);
    }
    const bool canBorrow = m_sessionThreadedStreaming && !m_activeUserMpvConfig;
    qint64 rangeRequest
        = canBorrow ? m_networkMetrics.value(QStringLiteral("requested-range-grant-bytes")).toLongLong() : 0;
    // A skip can briefly have no active stream. The next prefix
    // needs the same room, subject to the current memory ceiling.
    if (m_seeking && canBorrow && !rangeRequest)
        rangeRequest = m_previousRangeRequest;
    const bool firstBatch = rangeRequest > 0 && !m_distantFilm;
    // Keep the same combined ceiling when ranges give the space back.
    m_distantFilm |= m_sessionActive && rangeRequest > 0;
    input.distantFilm = m_distantFilm;
    // mpv reports a range request only for a main film. Nested streams
    // cannot spend its packet space and overlapping ones keep separate caps.
    std::optional<SharedRangeUsage> shared;
    if (canBorrow && m_distantFilm && solePrimaryStream(m_networkMetrics)) {
        // mpv stops asking when the packet cache fills. Keep the film's
        // reserve ready before the first request after a skip. Only live
        // ranges and sockets spend it, even while the request is zero.
        rangeRequest = std::max(rangeRequest, m_previousRangeRequest);
        const auto raw = m_networkMetrics.value(QStringLiteral("allocated-raw-bytes")).toLongLong();
        const auto ring = m_networkMetrics.value(QStringLiteral("baseline-raw-bytes")).toLongLong();
        const auto sockets = m_networkMetrics.value(QStringLiteral("reserved-manual-socket-bytes")).toLongLong();
        shared = SharedRangeUsage { std::max<qint64>(0, raw - ring), sockets };
    }
    if (m_sessionActive && memory.tvUsableBytes >= 0) {
        const qint64 decoder = !m_seekDispatchReady && m_mediaKind == u"video"
            ? TvMemoryPolicy::decoderReserve(m_videoWidth, m_videoHeight)
            : 0;
        const qint64 ranges = shared ? shared->rawExtraBytes + shared->socketBytes : 0;
        input.tvAllowanceBytes = m_tvMemoryPolicy.update(m_pressureSample.elapsed(), memory.tvUsableBytes,
            memory.processSwapKiB, memory.memoryFullUs, m_extraMemoryAllowanceBytes, input.residentExtraBytes, ranges,
            decoder, firstBatch);
    }
    const StreamingCacheTarget desiredCache = computeStreamingCacheTarget(input);
    const qint64 headroom = streamingMemoryAllowance(input);
    const qint64 allowance = options.manualMemory ? std::min(headroom, options.maxExtraBytes) : headroom;
    // A cache limit is not a packet allocation. In particular, the first
    // packet reading can arrive after the decoder has reduced the allowance.
    const bool trimmingLoan = rangeRequest > 0 && m_jointExtraGrantBytes > allowance;
    qint64 committedCache = m_demuxerUsageKnown || shared || trimmingLoan
        ? m_committedDemuxerBytes
        : (m_appliedDemuxerTarget ? m_appliedDemuxerTarget->forwardBytes + m_appliedDemuxerTarget->backBytes
                                  : baselineBytes);
    if (!trimmingLoan && !shared && m_demuxerCacheReplies > 0)
        committedCache
            = std::max(committedCache, m_pendingDemuxerTarget.forwardBytes + m_pendingDemuxerTarget.backBytes);
    const qint64 committedCurl = m_sessionThreadedStreaming
        ? std::max(m_jointExtraGrantBytes,
              m_networkMetrics.value(QStringLiteral("committed-joint-extra-grant-bytes")).toLongLong())
        : 0;
    const auto network = MpvOptionProfile::networkProfile(m_mpvOptionPlatform);
    const qint64 curlLimit = rangeRequest > 0 ? network.maxRangeGrantBytes : (constrained ? 32 : 64) * mib;
    const auto allocation = allocateStreamingMemory(baseline, desiredCache, allowance,
        std::max<qint64>(0, committedCache - baselineBytes), committedCurl, m_jointExtraGrantBytes, curlLimit,
        rangeRequest, m_previousRangeRequest, shared);
    m_previousRangeRequest = rangeRequest;
    const double estimate
        = m_session.playMethod == QLatin1String("Transcode") ? m_session.deliveryBitrate : m_session.sourceBitrate;
    const double bitrate = m_networkVideoBitrate > 0 ? m_networkVideoBitrate + m_networkAudioBitrate : estimate;
    const auto target = m_demuxerCacheScaler.update(cacheForJump(allocation.cache, bitrate, m_backJumpSeconds));
    applyDemuxerCacheTarget(target, true);
    const qint64 desiredGrant = m_sessionThreadedStreaming ? allocation.curlGrantBytes : 0;
    // Waiting for a second reading can strand the first picture at
    // startup or after a skip. Other increases need two readings.
    const qint64 grant = firstBatch || (shared && m_seeking) || desiredGrant <= m_jointExtraGrantBytes
        ? desiredGrant
        : std::min(desiredGrant, m_previousMemoryCandidate);
    // Recheck a trimmed loan at the next transport reading. Restoring
    // already granted space needs no second confirmation.
    m_previousMemoryCandidate = trimmingLoan ? m_jointExtraGrantBytes : desiredGrant;
    if (grant != m_jointExtraGrantBytes) {
        m_jointExtraGrantBytes = grant;
        updateBackgroundNetwork();
    }
    m_extraMemoryAllowanceBytes = allowance;
    m_committedMemoryExcessBytes = allocation.committedExcessBytes;
    if (m_mpvOptionPlatform != MpvOptionProfile::Platform::WebOS)
        queryDemuxerUsage();
}

void PlayerController::requestBufferedRange()
{
    if (!m_fileLoaded || live())
        return;
    m_bufferedRangeRequested = true;
    queryDemuxerUsage();
    if (!m_demuxerUsagePending)
        m_bufferedRangeRequested = false;
}

void PlayerController::setBufferedRange(QPointF range)
{
    m_bufferedRangeRequested = false;
    if (m_bufferedRange == range)
        return;
    m_bufferedRange = range;
    emit bufferedRangeChanged();
}

void PlayerController::updateBufferedRange(const QList<QPointF>& ranges)
{
    // A seek may temporarily have no complete keyframe interval to report.
    if (ranges.isEmpty() && (m_seeking || m_pendingSeek || m_buffering || m_positionTracker.seekInFlight()))
        return;
    const double position = m_positionTracker.position();
    QPointF retained;
    for (const auto& range : ranges) {
        const double start = std::max(0.0, m_timeline.sourceSeconds(range.x()));
        const double end = m_timeline.sourceSeconds(range.y());
        if (start <= position && position <= end) {
            setBufferedRange({ start, end });
            return;
        }
        // During an outside seek mpv can still hold the old island. Keep
        // only its surviving part, never the uncached gap to the new one.
        const double left = std::max(start, m_bufferedRange.x());
        const double right = std::min(end, m_bufferedRange.y());
        if (right > left)
            retained = { left, right };
    }
    setBufferedRange(retained);
}

void PlayerController::queryDemuxerUsage()
{
    if (auto *handle = m_mpvLifecycle.handle(); handle && m_fileLoaded && !m_demuxerUsagePending)
        m_demuxerUsagePending
            = mpv_get_property_async(handle, kDemuxerUsageReply, "demuxer-cache-state", MPV_FORMAT_NODE) >= 0;
}

void PlayerController::setBackgroundNetwork(bool active)
{
    m_backgroundNetwork = active;
    updateBackgroundNetwork();
}

void PlayerController::updateBackgroundNetwork()
{
    auto *handle = m_mpvLifecycle.handle();
    if (!handle || !m_sessionThreadedStreaming || m_transportCore != m_mpvEventGeneration)
        return;
    char formatKey[] = "format";
    char opKey[] = "op";
    char epochKey[] = "playback-epoch";
    char backgroundKey[] = "background-network";
    char grantKey[] = "joint-extra-grant-bytes";
    char hiddenKey[] = "app-hidden";
    char *keys[] = { formatKey, opKey, epochKey, backgroundKey, grantKey, hiddenKey };
    mpv_node values[6] {};
    values[0].format = values[1].format = values[2].format = MPV_FORMAT_INT64;
    values[0].u.int64 = 2;
    values[1].u.int64 = 1;
    values[2].u.int64 = m_transportEpoch;
    values[3].format = MPV_FORMAT_FLAG;
    values[3].u.flag = m_backgroundNetwork || m_trickplayNetwork;
    values[4].format = MPV_FORMAT_INT64;
    values[4].u.int64 = m_jointExtraGrantBytes;
    values[5].format = MPV_FORMAT_FLAG;
    values[5].u.flag = QGuiApplication::applicationState() <= Qt::ApplicationHidden;
    mpv_node_list list { 6, values, keys };
    mpv_node control {};
    control.format = MPV_FORMAT_NODE_MAP;
    control.u.list = &list;
    mpv_set_property_async(handle, kQueuedSetReply, "curl-transport-control", MPV_FORMAT_NODE, &control);
}

void PlayerController::setTrickplayService(TrickplayService *service)
{
    if (m_trickplay)
        disconnect(m_trickplay, nullptr, this, nullptr);
    m_trickplay = service;
    m_trickplayNetwork = service && service->fetching();
    updateBackgroundNetwork();
    if (service) {
        connect(service, &TrickplayService::changed, this, &PlayerController::trickplayChanged);
        connect(service, &TrickplayService::fetchingChanged, this, [this](bool active) {
            m_trickplayNetwork = active;
            updateBackgroundNetwork();
        });
    }
}

QVariantMap PlayerController::trickplayForSeconds(double seconds) const
{
    return m_trickplay ? m_trickplay->frame(seconds) : QVariantMap { { "available", false } };
}

} // namespace Spool
