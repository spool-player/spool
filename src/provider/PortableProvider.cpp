#include "PortableProvider.h"

#include "ProviderIssue.h"
#include "ProviderLogging.h"
#include "ProviderRegistry.h"

#include <QCoroFuture>
#include <QDateTime>
#include <QDebug>
#include <QPointer>
#include <QPromise>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QUrl>

#include <algorithm>
#include <climits>
#include <cmath>
#include <iterator>
#include <utility>

namespace Spool {

namespace {
    // A provider may chain choices (a stream, then a torrent file, then
    // consent for the CDN origin it redirects to). Bounded so a provider that
    // keeps asking cannot hold the viewer in pickers forever.
    constexpr int maxPickRounds = 4;

    Loudness resolvedLoudness(const QVariantMap& values)
    {
        const auto number = [&](const char *key, double low, double high) -> std::optional<double> {
            const auto value = values.value(QString::fromLatin1(key));
            const double n = value.toDouble();
            if (value.typeId() != QMetaType::Double || !std::isfinite(n) || n < low || n > high)
                return {};
            return n;
        };
        const auto reference = number("referenceLufs", -60, 0);
        if (!reference && values.contains(QStringLiteral("referenceLufs")))
            return {};
        const auto gain = [&](const char *key) -> std::optional<double> {
            if (auto db = number(key, -60, 60))
                return *db - 18 - reference.value_or(-18);
            return {};
        };
        return { gain("trackGainDb"), gain("albumGainDb"), number("trackPeak", 0.000001, 1000),
            number("albumPeak", 0.000001, 1000) };
    }

    QString moduleOf(const ProviderRegistry *registry, const QString& accountId)
    {
        for (const auto& account : registry->accountList())
            if (account.id == accountId)
                return account.module;
        return QStringLiteral("unknown");
    }

    // A resolve the host cannot play: the module, a reason code and the field
    // names the provider returned, never their values.
    void logUnplayable(const ProviderRegistry *registry, const QString& accountId, const char *operation,
        const char *reason, const QVariantMap& result)
    {
        qWarning("providers: %s %s gave no stream (%s; fields: %s)", qPrintable(moduleOf(registry, accountId)),
            operation, reason, qPrintable(result.keys().join(QLatin1Char(','))));
    }

    QString fill(QString pattern, std::initializer_list<std::pair<const char *, QString>> values)
    {
        for (const auto& [name, value] : values)
            pattern.replace(QLatin1Char('{') + QLatin1String(name) + QLatin1Char('}'),
                QString::fromLatin1(QUrl::toPercentEncoding(value)));
        return pattern;
    }

    QByteArray headerLines(const QVariantMap& headers)
    {
        QByteArray lines;
        for (auto it = headers.cbegin(); it != headers.cend(); ++it) {
            const QByteArray value = it.value().toString().toUtf8();
            const QByteArray name = it.key().toLatin1();
            if (!name.isEmpty() && name.size() <= 128
                && std::all_of(name.begin(), name.end(),
                    [](unsigned char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                            || QByteArrayView("!#$%&'*+-.^_`|~").contains(c);
                    })
                && !value.contains('\n') && !value.contains('\r'))
                lines += name + ": " + value + '\n';
        }
        return lines;
    }

    MediaStreamInfo streamFrom(const QVariantMap& s)
    {
        MediaStreamInfo info;
        info.index = s.value(QStringLiteral("index"), -1).toInt();
        info.type = s.value(QStringLiteral("type")).toString();
        info.codec = s.value(QStringLiteral("codec")).toString();
        info.profile = s.value(QStringLiteral("profile")).toString();
        info.language = s.value(QStringLiteral("language")).toString();
        info.title = s.value(QStringLiteral("title")).toString();
        info.displayTitle = info.title;
        info.width = s.value(QStringLiteral("width")).toInt();
        info.height = s.value(QStringLiteral("height")).toInt();
        info.frameRate = s.value(QStringLiteral("frameRate")).toDouble();
        info.channels = s.value(QStringLiteral("channels")).toInt();
        info.sampleRate = s.value(QStringLiteral("sampleRate")).toInt();
        info.bitRate = s.value(QStringLiteral("bitrate")).toInt();
        info.bitDepth = s.value(QStringLiteral("bitDepth")).toInt();
        info.videoRange = s.value(QStringLiteral("range")).toString();
        info.videoRangeType = s.value(QStringLiteral("rangeType"), info.videoRange).toString();
        info.isDefault = s.value(QStringLiteral("default")).toBool();
        info.isForced = s.value(QStringLiteral("forced")).toBool();
        info.isExternal = s.value(QStringLiteral("external")).toBool();
        info.deliveryUrl = s.value(QStringLiteral("url")).toString();
        info.isInterlaced = s.value(QStringLiteral("interlaced")).toBool();
        return info;
    }

    std::optional<qint64> segmentTicks(const QVariant& value)
    {
        switch (value.typeId()) {
        case QMetaType::Double: {
            const double ticks = value.toDouble();
            constexpr double maxSafeInteger = 9'007'199'254'740'991.0;
            if (ticks >= 0.0 && ticks <= maxSafeInteger && std::trunc(ticks) == ticks)
                return static_cast<qint64>(ticks);
            return std::nullopt;
        }
        case QMetaType::Int:
        case QMetaType::UInt:
        case QMetaType::LongLong:
        case QMetaType::ULongLong:
        case QMetaType::QString: {
            bool ok = false;
            const qint64 ticks = value.toLongLong(&ok);
            return ok && ticks >= 0 ? std::optional(ticks) : std::nullopt;
        }
        default:
            return std::nullopt;
        }
    }

    std::vector<MediaSegment> segmentsFrom(const QVariantList& rows)
    {
        std::vector<MediaSegment> segments;
        for (const QVariant& value : rows) {
            const QVariantMap row = value.toMap();
            const auto start = segmentTicks(row.value(QStringLiteral("startTicks")));
            const auto end = segmentTicks(row.value(QStringLiteral("endTicks")));
            if (start && end) {
                segments.push_back({ row.value(QStringLiteral("id")).toString(),
                    row.value(QStringLiteral("type")).toString(), *start, *end });
            }
        }
        return sanitizeMediaSegments(std::move(segments));
    }

    // Whether playing this URL stays on the device, leaving no origin to grant:
    // a plain or relative path, which mpv opens as a file, or a file: URL. A
    // network share path (//host/x) or any other scheme does not qualify.
    bool playsFromDevice(const QString& url)
    {
        const auto share = [](QStringView path) {
            const auto slash = [](QChar c) { return c == QLatin1Char('/') || c == QLatin1Char('\\'); };
            return path.size() > 1 && slash(path.at(0)) && slash(path.at(1));
        };
        static const QRegularExpression prefix(QStringLiteral(R"(\A([^/\\]*):)"));
        const auto scheme = prefix.match(url);
        if (!scheme.hasMatch())
            return !url.isEmpty() && !share(url);
#ifdef Q_OS_WIN
        static const QRegularExpression drive(QStringLiteral(R"(\A[A-Za-z]:[/\\])"));
        if (drive.match(url).hasMatch())
            return true;
#endif
        const QUrl file(url, QUrl::StrictMode);
        return file.isValid() && file.scheme() == QStringLiteral("file") && file.authority().isEmpty()
            && !file.path().isEmpty() && !share(file.path(QUrl::FullyDecoded));
    }

    // Every operation but describe is optional: one a provider leaves out
    // has nothing to list, which is not an error worth reporting.
    template <typename T> QCoro::Task<T> orEmpty(QCoro::Task<T> task)
    {
        try {
            co_return co_await std::move(task);
        } catch (const std::exception& error) {
            if (QByteArray(error.what()) != "unsupported_operation")
                throw;
        }
        co_return T {};
    }

} // namespace

class PortableProvider::Playback final : public PlaybackSource {
public:
    explicit Playback(PortableProvider *owner)
        : PlaybackSource(owner)
        , m_owner(owner)
    {
        connect(owner->m_registry, &ProviderRegistry::capabilitiesChanged, this, [this](const QString& account) {
            if (account == m_owner->m_accountId) {
                ++m_queueSupportGeneration;
                m_reportedQueueRevision.clear();
            }
        });
    }

    QByteArray mediaRequestHeaders() const override
    {
        return m_headers;
    }
    QUrl mediaOrigin() const override
    {
        return m_origin;
    }
    QVariantMap playbackNetworkProfile() const override
    {
        return m_owner->m_registry->playbackNetworkProfile(m_owner->m_accountId, m_origin);
    }
    void updatePlaybackNetworkProfile(const QUrl& origin, const QVariantMap& metrics) override
    {
        if (origin == m_origin)
            m_owner->m_registry->updatePlaybackNetworkProfile(m_owner->m_accountId, origin, metrics);
    }
    bool signedIn() const override
    {
        return true;
    }

    QCoro::Task<PlaybackSession> resolvePlayback(
        MovieItem item, bool forceTranscode, bool autoAdvance, StreamChoice streams) override
    {
        const QPointer<Playback> guard(this);
        const quint64 generation = ++m_resolveGeneration;
        QVariantMap args = m_owner->m_playbackContext;
        args.insert(QStringLiteral("itemId"), item.id);
        if (!item.itemType.isEmpty())
            args.insert(QStringLiteral("itemType"), item.itemType);
        if (!item.mediaSources.isEmpty())
            args.insert(QStringLiteral("variantId"), item.mediaSources.constFirst().id);
        args.insert(QStringLiteral("positionTicks"), QString::number(item.resumeTicks));
        args.insert(QStringLiteral("forceTranscode"), forceTranscode);
        if (autoAdvance)
            args.insert(QStringLiteral("autoAdvance"), true);
        if (streams.audio)
            args.insert(QStringLiteral("audioStreamIndex"), *streams.audio);
        if (streams.subtitle)
            args.insert(QStringLiteral("subtitleStreamIndex"), *streams.subtitle);
        QVariantMap result = co_await m_owner->call(QStringLiteral("resolve"), args);
        // A provider that offers a choice (releases, files, mirrors, origin
        // consent) hands the viewer its own picker and resolves again with
        // every answer so far, until it returns a stream.
        for (int round = 0;; ++round) {
            if (!guard || generation != m_resolveGeneration) {
                if (guard)
                    co_await closeSuperseded(item, result);
                throw std::runtime_error("source_changed");
            }
            if (!result.contains(QStringLiteral("pick")))
                break;
            if (round == maxPickRounds) {
                logUnplayable(m_owner->m_registry, m_owner->m_accountId, "resolve", "pick_limit", result);
                throw std::runtime_error("pick_limit");
            }
            const QVariantMap choice = co_await m_owner->m_registry->pick(
                m_owner->m_accountId, result.value(QStringLiteral("pick")).toMap());
            if (!guard || generation != m_resolveGeneration || choice.isEmpty())
                throw std::runtime_error("playback_cancelled");
            args.insert(choice);
            result = co_await m_owner->call(QStringLiteral("resolve"), args);
        }

        // The provider's own reason there is nothing to play.
        if (result.contains(QStringLiteral("unavailable")))
            ProviderIssue::throwUnavailable(result.value(QStringLiteral("unavailable")));

        PlaybackSession session;
        session.itemId = item.id;
        session.title = item.title;
        session.itemType = item.itemType;
        session.requestedStreams = streams;
        const auto delivered = [&result](const QString& name) {
            bool known = false;
            const int index = result.value(name).toInt(&known);
            return known ? std::optional(index) : std::nullopt;
        };
        session.deliveredStreams
            = { delivered(QStringLiteral("audioStreamIndex")), delivered(QStringLiteral("subtitleStreamIndex")) };
        session.url = result.value(QStringLiteral("url")).toString();
        if (session.url.isEmpty()) {
            logUnplayable(m_owner->m_registry, m_owner->m_accountId, "resolve",
                result.isEmpty() ? "empty_result" : "missing_url", result);
            throw std::runtime_error("playback_unavailable");
        }
        session.mediaSourceId = result.value(QStringLiteral("variantId")).toString();
        if (session.mediaSourceId.isEmpty())
            session.mediaSourceId = args.value(QStringLiteral("variantId")).toString();
        session.playSessionId = result.value(QStringLiteral("playSessionId")).toString();
        session.playMethod = result.value(QStringLiteral("playMethod"), QStringLiteral("DirectPlay")).toString();
        if (session.converted()) {
            for (const QVariant& value : result.value(QStringLiteral("conversionReasons")).toList()) {
                if (value.typeId() == QMetaType::QString && !value.toString().isEmpty())
                    session.conversionReasons.append(value.toString());
            }
            session.conversionReasons.removeDuplicates();

            // Only log SDK reason names, never arbitrary provider text.
            static const QSet<QString> knownReasons { "videoCodec", "audioCodec", "container", "bitrateLimit",
                "resolution", "subtitlesBurnedIn", "audioChannels", "hdrFormat" };
            QString reason = QStringLiteral("unknown");
            for (const auto& name : session.conversionReasons) {
                if (knownReasons.contains(name)) {
                    reason = name;
                    break;
                }
            }
            const bool restricted = args.value(QStringLiteral("restrictVideoCodecs")).toBool();
            const auto codecs = args.value(QStringLiteral("videoCodecs")).toStringList();
            qInfo() << "playback: conversion reason=" << (forceTranscode ? QStringLiteral("forced") : reason)
                    << "hevcAllowed=" << (!restricted || codecs.contains(QStringLiteral("hevc"), Qt::CaseInsensitive))
                    << "maxBitrate=" << args.value(QStringLiteral("maxBitrate")).toLongLong()
                    << "preferredMaxBitrate=" << args.value(QStringLiteral("preferredMaxBitrate")).toLongLong()
                    << "measuredBitrate=" << args.value(QStringLiteral("measuredBitrate")).toLongLong();
        }
        session.loudness = resolvedLoudness(result.value(QStringLiteral("loudness")).toMap());
        session.container = result.value(QStringLiteral("container")).toString();
        session.startTimeTicks = item.resumeTicks;
        bool validOrigin = false;
        session.timelineOriginTicks = result.value(QStringLiteral("timelineOriginTicks"), QStringLiteral("0"))
                                          .toString()
                                          .toLongLong(&validOrigin);
        if (!validOrigin || session.timelineOriginTicks < 0 || session.timelineOriginTicks > session.startTimeTicks)
            throw std::runtime_error("invalid_playback_timeline");
        session.runtimeTicks = item.runtimeTicks;
        // A live stream has no duration and always starts at its live edge.
        session.live = result.value(QStringLiteral("live")).toBool();
        if (session.live) {
            session.startTimeTicks = 0;
            session.timelineOriginTicks = 0;
            session.runtimeTicks = 0;
        }
        const QVariantMap source = result.value(QStringLiteral("source")).toMap();
        session.sourceBitrate = source.value(QStringLiteral("bitrate")).toLongLong();
        session.sourceWidth = source.value(QStringLiteral("width")).toInt();
        session.sourceHeight = source.value(QStringLiteral("height")).toInt();
        // Admitted and normalized to whole numbers by the script runtime.
        session.sourceSizeBytes = source.value(QStringLiteral("sizeBytes")).toLongLong();
        session.sourceRuntimeTicks = source.value(QStringLiteral("runtimeTicks")).toLongLong();
        const QVariantMap delivery = result.value(QStringLiteral("delivery")).toMap();
        session.deliveryBitrate = delivery.value(QStringLiteral("bitrate")).toLongLong();
        session.deliverySizeBytes = delivery.value(QStringLiteral("sizeBytes")).toLongLong();
        session.deliveryRuntimeTicks = delivery.value(QStringLiteral("runtimeTicks")).toLongLong();
        // A direct link can have a file length but only a catalogue runtime.
        // Leave measured rates and edition-specific durations to the player.
        if (session.playMethod == QStringLiteral("DirectPlay") && !session.live && !session.timelineOriginTicks
            && session.runtimeTicks > 0 && !session.deliveryBitrate && !session.sourceBitrate
            && !session.deliveryRuntimeTicks && !session.sourceRuntimeTicks) {
            const qint64 bytes = session.deliverySizeBytes > 0 ? session.deliverySizeBytes : session.sourceSizeBytes;
            const double average = bytes * 8.0e7 / session.runtimeTicks;
            // The transport rejects the entire configuration above 1 Tbit/s.
            if (average > 0 && average <= 1e12)
                session.openingBitrate = std::llround(average);
        }
        // mpv lists a file's own tracks first and subtitle files after them,
        // in the order they are added, so the streams are kept in that order.
        // A subtitle file mpv cannot fetch is left out rather than shifting
        // every track after it; one on another origin would take this
        // stream's credentials with it, and one for a file on the device stays
        // on the device too.
        const bool fromDevice = playsFromDevice(session.url);
        const QUrl streamOrigin
            = QUrl(session.url).adjusted(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment);
        QList<MediaStreamInfo> externalSubtitles;
        for (const QVariant& stream : result.value(QStringLiteral("streams")).toList()) {
            MediaStreamInfo info = streamFrom(stream.toMap());
            if (!info.isExternal) {
                session.mediaStreams.append(info);
                continue;
            }
            const QUrl url(info.deliveryUrl, QUrl::StrictMode);
            if (info.type == QStringLiteral("Subtitle") && url.isValid()
                && url.adjusted(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment) == streamOrigin
                && (!fromDevice || playsFromDevice(info.deliveryUrl)))
                externalSubtitles.append(info);
        }
        session.mediaStreams.append(externalSubtitles);
        const QVariant segments = result.value(QStringLiteral("segments"));
        session.segmentsProvided = segments.typeId() == QMetaType::QVariantList;
        session.segments = segmentsFrom(segments.toList());
        session.segmentsVariantId = result.value(QStringLiteral("segmentsVariantId")).toString();
        const QVariantMap trickplay = result.value(QStringLiteral("trickplay")).toMap();
        const bool previewsEnabled = m_owner->m_playbackContext.value(QStringLiteral("videoPreviews"), true).toBool();
        if (providerLogEnabled(ProviderLogLevel::Trace)) {
            const QString format = trickplay.value(QStringLiteral("format")).toString();
            const bool supported
                = format.isEmpty() || format == QLatin1String("sprites") || format == QLatin1String("bif");
            writeProviderLog(ProviderLogLevel::Trace,
                QStringLiteral("preview metadata item=%1 enabled=%2 availability=%3 format=%4")
                    .arg(item.id)
                    .arg(previewsEnabled)
                    .arg(trickplay.isEmpty() ? QStringLiteral("missing")
                            : supported      ? QStringLiteral("supported")
                                             : QStringLiteral("unsupported"))
                    .arg(format.isEmpty() ? QStringLiteral("sprites")
                            : supported   ? format
                                          : QStringLiteral("unknown")));
        }
        session.trickplay.width = trickplay.value(QStringLiteral("width")).toInt();
        session.trickplay.height = trickplay.value(QStringLiteral("height")).toInt();
        session.trickplay.tileWidth = trickplay.value(QStringLiteral("columns")).toInt();
        session.trickplay.tileHeight = trickplay.value(QStringLiteral("rows")).toInt();
        session.trickplay.thumbnailCount = trickplay.value(QStringLiteral("count")).toInt();
        session.trickplay.intervalMs = trickplay.value(QStringLiteral("intervalMs")).toInt();
        session.trickplay.urlTemplate = trickplay.value(QStringLiteral("urlTemplate")).toString();
        session.trickplay.format = trickplay.value(QStringLiteral("format")).toString();
        session.trickplay.url = trickplay.value(QStringLiteral("url")).toString();
        session.trickplay.headers = headerLines(trickplay.value(QStringLiteral("headers")).toMap());

        // Spool plays only origins the account was granted. A new one (a
        // provider resolving a stream onto another media host) asks the viewer,
        // naming the host, and the play goes on once they allow it. A file on
        // the device has no origin to ask about.
        const QUrl media(session.url, QUrl::StrictMode);
        if (!fromDevice && !m_owner->m_registry->accountOriginAllowed(m_owner->m_accountId, media)) {
            QByteArray refused;
            try {
                co_await m_owner->m_registry->requestMediaOrigin(m_owner->m_accountId, media);
            } catch (const std::exception& error) {
                refused = error.what();
            }
            if (guard && (!refused.isEmpty() || generation != m_resolveGeneration))
                co_await closeSuperseded(item, result);
            if (!guard || generation != m_resolveGeneration)
                throw std::runtime_error("source_changed");
            if (!refused.isEmpty())
                throw std::runtime_error(refused.toStdString());
        }

        const QByteArray headers = headerLines(result.value(QStringLiteral("headers")).toMap());
        // A drive letter or file: scheme is not a network origin for mpv.
        const QUrl origin = fromDevice ? QUrl() : streamOrigin;
        m_owner->m_registry->rememberPlaybackOrigin(m_owner->m_accountId, origin);
        if (headers != m_headers || origin != m_origin) {
            m_headers = headers;
            m_origin = origin;
            emit credentialsChanged();
        }
        co_return session;
    }

    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString itemId, QString scope) override
    {
        const QVariantMap args { { QStringLiteral("itemId"), itemId } };
        const QVariantMap result = co_await orEmpty(
            m_owner->m_registry->callSource(m_owner->m_accountId, QStringLiteral("segments"), args, std::move(scope)));
        co_return segmentsFrom(result.value(QStringLiteral("segments")).toList());
    }

    QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString seriesId) override
    {
        return m_owner->fetchEpisodes(std::move(seriesId));
    }

    bool reportsPlayback() const override
    {
        return m_owner->m_capabilities.testFlag(PlaybackReporting);
    }

    QCoro::Task<PlaybackReply> reportPlaybackStart(
        PlaybackSession session, double rate, int volume, bool muted) override
    {
        return report(QStringLiteral("start"), session, session.startTimeTicks,
            { { QStringLiteral("rate"), rate }, { QStringLiteral("volume"), volume },
                { QStringLiteral("muted"), muted } });
    }
    QCoro::Task<PlaybackReply> reportPlaybackProgress(
        PlaybackSession session, qint64 positionTicks, bool paused, double rate, int volume, bool muted) override
    {
        return report(QStringLiteral("progress"), session, positionTicks,
            { { QStringLiteral("paused"), paused }, { QStringLiteral("rate"), rate },
                { QStringLiteral("volume"), volume }, { QStringLiteral("muted"), muted } });
    }
    LastStop reserveStop(PlaybackSession session, double rate) override
    {
        QVariantMap args { { QStringLiteral("rate"), rate } };
        fillReport(QStringLiteral("stop"), session, 0, args);
        return m_owner->m_registry->reserveStop(m_owner->m_accountId, std::move(args));
    }
    QCoro::Task<PlaybackReply> reportPlaybackStopped(
        PlaybackSession session, qint64 positionTicks, bool failed, double rate) override
    {
        return report(QStringLiteral("stop"), session, positionTicks,
            { { QStringLiteral("failed"), failed }, { QStringLiteral("rate"), rate } });
    }

private:
    // A resolve that a newer one superseded may still have opened a live
    // stream on the server, holding a tuner. Its stop report is what closes
    // it, so the report goes out before the result is dropped.
    QCoro::Task<void> closeSuperseded(MovieItem item, QVariantMap result)
    {
        if (!result.value(QStringLiteral("live")).toBool())
            co_return;
        PlaybackSession session;
        session.itemId = item.id;
        session.itemType = item.itemType;
        session.live = true;
        session.mediaSourceId = result.value(QStringLiteral("variantId")).toString();
        session.playSessionId = result.value(QStringLiteral("playSessionId")).toString();
        session.playMethod = result.value(QStringLiteral("playMethod"), QStringLiteral("DirectPlay")).toString();
        qInfo() << "live tv: closing a live stream a newer resolve superseded";
        try {
            co_await reportPlaybackStopped(std::move(session), 0, false, 1.0);
        } catch (const std::exception& error) {
            qInfo() << "live tv: closing a superseded live stream failed:" << error.what();
        }
    }

    static void fillReport(
        const QString& event, const PlaybackSession& session, qint64 positionTicks, QVariantMap& args)
    {
        args.insert(QStringLiteral("event"), event);
        args.insert(QStringLiteral("itemId"), session.itemId);
        args.insert(QStringLiteral("variantId"), session.mediaSourceId);
        args.insert(QStringLiteral("playSessionId"), session.playSessionId);
        args.insert(QStringLiteral("playMethod"), session.playMethod);
        args.insert(QStringLiteral("positionTicks"), QString::number(positionTicks));
        args.insert(QStringLiteral("audioStreamIndex"), session.audioStreamIndex);
        args.insert(QStringLiteral("subtitleStreamIndex"), session.subtitleStreamIndex);
        // Empty repeat mode means a group owns queue policy; report no mode.
        if (!session.repeatMode.isEmpty()) {
            args.insert(QStringLiteral("repeatMode"), session.repeatMode);
            args.insert(QStringLiteral("shuffled"), session.shuffled);
        }
        const PlaybackReportDetails& details = session.report;
        if (event == QStringLiteral("progress")) {
            if (!details.reason.isEmpty())
                args.insert(QStringLiteral("reason"), details.reason);
            if (details.buffering)
                args.insert(QStringLiteral("buffering"), *details.buffering);
        }
        if (details.runtimeTicks > 0 && !session.live)
            args.insert(QStringLiteral("runtimeTicks"), QString::number(details.runtimeTicks));
        if (details.deviceAtMs > 0)
            args.insert(QStringLiteral("deviceAt"), static_cast<double>(details.deviceAtMs));
        if (!details.transition.isEmpty() && event != QStringLiteral("progress"))
            args.insert(QStringLiteral("transition"), details.transition);
    }

    QCoro::Task<PlaybackReply> report(QString event, PlaybackSession session, qint64 positionTicks, QVariantMap args)
    {
        if (!reportsPlayback())
            co_return {};
        fillReport(event, session, positionTicks, args);
        QString queueRevision;
        const quint64 supportGeneration = m_queueSupportGeneration;
        if (event != QStringLiteral("stop")
            && m_owner->m_registry->hasCapability(m_owner->m_accountId, QStringLiteral("playbackQueueReporting"))) {
            queueRevision = m_owner->m_queueSnapshot.value(QStringLiteral("revision")).toString();
            if (!queueRevision.isEmpty()
                && (event == QStringLiteral("start") || queueRevision != m_reportedQueueRevision))
                args.insert(QStringLiteral("queue"), m_owner->m_queueSnapshot);
            if (m_owner->m_queueIndex >= 0)
                args.insert(QStringLiteral("queueIndex"), m_owner->m_queueIndex);
        }
        const QPointer<Playback> guard(this);
        const PlaybackReply reply = decodePlaybackReply(co_await m_owner->call(QStringLiteral("report"), args));
        if (guard && !queueRevision.isEmpty() && supportGeneration == m_queueSupportGeneration)
            m_reportedQueueRevision = queueRevision;
        co_return reply;
    }

    PortableProvider *m_owner;
    QByteArray m_headers;
    QUrl m_origin;
    QString m_reportedQueueRevision;
    quint64 m_queueSupportGeneration = 0;
    quint64 m_resolveGeneration = 0;
};

void PortableProvider::setPlaybackContext(QVariantMap context)
{
    m_playbackContext = std::move(context);
}

void PortableProvider::setPlaybackQueueContext(QVariantMap snapshot, int index)
{
    m_queueSnapshot = std::move(snapshot);
    m_queueIndex = index;
}

void PortableProvider::setCapabilities(Capabilities capabilities)
{
    if (m_capabilities == capabilities)
        return;
    m_capabilities = capabilities;
    emit capabilitiesChanged();
}

PortableProvider::PortableProvider(ProviderRegistry *registry, QString accountId, QString label,
    Capabilities capabilities, const QVariantMap& description, QObject *parent)
    : Provider(parent)
    , m_registry(registry)
    , m_accountId(std::move(accountId))
    , m_label(std::move(label))
    , m_capabilities(capabilities)
    , m_artworkTemplate(description.value(QStringLiteral("artwork")).toString())
    , m_artworkHeaders(headerLines(description.value(QStringLiteral("artworkHeaders")).toMap()))
    , m_playback(new Playback(this))
{
}

PortableProvider::~PortableProvider() = default;

PlaybackSource *PortableProvider::playback()
{
    return m_playback;
}

QCoro::Task<QVariantMap> PortableProvider::call(QString operation, QVariantMap arguments)
{
    return m_registry->callSource(m_accountId, std::move(operation), std::move(arguments));
}

QCoro::Task<DownloadPlan> PortableProvider::negotiateDownload(DownloadRequest request, QString scope)
{
    QPointer<PortableProvider> guard(this);
    QPointer<ProviderRegistry> registry(m_registry);
    const QString accountId = m_accountId;
    bool cancelled = false;
    const auto cancellation = connect(registry, &ProviderRegistry::sourceScopeCancelled, registry,
        [&cancelled, accountId, scope](const QString& sourceId, const QString& cancelledScope) {
            if (sourceId == accountId && (cancelledScope.isEmpty() || cancelledScope == scope))
                cancelled = true;
        });
    const auto disconnectCancellation = qScopeGuard([cancellation] { QObject::disconnect(cancellation); });
    QVariantMap args;
    // An answer cannot replace the native-controlled item or quality request.
    const auto native = [&request](QVariantMap values) {
        values.insert(QStringLiteral("itemId"), request.itemId);
        values.insert(
            QStringLiteral("mode"), request.transcode ? QStringLiteral("transcoded") : QStringLiteral("original"));
        values.remove(QStringLiteral("maxBitrate"));
        values.remove(QStringLiteral("maxHeight"));
        values.remove(QStringLiteral("follow"));
        if (request.maxBitrate > 0)
            values.insert(QStringLiteral("maxBitrate"), request.maxBitrate);
        if (request.maxHeight > 0)
            values.insert(QStringLiteral("maxHeight"), request.maxHeight);
        if (!request.follow.isEmpty())
            values.insert(QStringLiteral("follow"), request.follow);
        return values;
    };
    if (!request.variantId.isEmpty())
        args.insert(QStringLiteral("variantId"), request.variantId);
    args.insert(request.answer);
    args = native(args);
    QVariantMap answer = request.answer;
    bool lasting = true;
    const auto operation = request.browser ? QStringLiteral("browserDownload") : QStringLiteral("download");
    QVariantMap result = co_await registry->callSource(accountId, operation, args, scope);
    for (int round = 0;; ++round) {
        if (!guard || !registry)
            throw std::runtime_error("source_unavailable");
        if (!result.contains(QStringLiteral("pick")))
            break;
        if (round == maxPickRounds) {
            logUnplayable(registry, accountId, "download", "pick_limit", result);
            throw std::runtime_error("pick_limit");
        }
        if (cancelled)
            throw std::runtime_error("download_cancelled");
        const QVariantMap question = result.value(QStringLiteral("pick")).toMap();
        const QVariantList variants = question.value(QStringLiteral("variants")).toList();
        QVariantMap choice;
        if (request.firstVariant && !variants.isEmpty())
            choice.insert(QStringLiteral("variantId"), variants.front().toMap().value(QStringLiteral("id")));
        else if (request.ask && !request.ask())
            throw std::runtime_error("download_cancelled");
        else
            choice = co_await registry->pick(accountId, question, scope);
        if (!guard || !registry)
            throw std::runtime_error("source_unavailable");
        if (cancelled || choice.isEmpty())
            throw std::runtime_error("download_cancelled");
        for (const auto& name : { "itemId", "mode", "maxBitrate", "maxHeight", "follow" })
            choice.remove(QString::fromLatin1(name));
        answer.insert(choice);
        lasting = lasting && (!variants.isEmpty() || question.value(QStringLiteral("lasting")).toBool());
        if (request.answered)
            request.answered(answer, lasting);
        if (cancelled)
            throw std::runtime_error("download_cancelled");
        args.insert(choice);
        args = native(args);
        result = co_await registry->callSource(accountId, operation, args, scope);
    }
    if (request.browser) {
        const auto signedIn = result.value(QStringLiteral("signedIn"));
        if (signedIn.metaType().id() != QMetaType::Bool || result.contains(QStringLiteral("headers")))
            throw std::runtime_error("invalid_download");
        DownloadPlan link;
        link.url = QUrl(result.value(QStringLiteral("url")).toString(), QUrl::StrictMode);
        link.signedIn = signedIn.toBool();
        co_return link;
    }
    // What the source found by itself for a title that follows another one.
    if (const auto found = result.value(QStringLiteral("answer")).toMap(); request.answered && !found.isEmpty())
        request.answered(found, true);
    co_return DownloadPlan { QUrl(result.value(QStringLiteral("url")).toString()),
        result.value(QStringLiteral("container")).toString().toLower(), result.value(QStringLiteral("headers")).toMap(),
        result.value(QStringLiteral("size"), -1).toLongLong(), result.value(QStringLiteral("cleanup")).toMap(), false,
        result.value(QStringLiteral("runtimeTicks"), -1).toLongLong() };
}

QCoro::Task<void> PortableProvider::releaseDownload(QVariantMap cleanup)
{
    if (!cleanup.isEmpty())
        co_await call(QStringLiteral("downloadRelease"), { { QStringLiteral("cleanup"), cleanup } });
}

QCoro::Task<ProviderMediaPage> PortableProvider::listPage(QString operation, QVariantMap arguments, int limit,
    std::optional<QString> cursor, QString scope, bool *unsupported)
{
    arguments.insert(QStringLiteral("limit"), limit);
    if (cursor)
        arguments.insert(QStringLiteral("cursor"), *cursor);
    else
        arguments.remove(QStringLiteral("cursor"));
    try {
        co_return co_await m_registry->callSourceMediaPage(
            m_accountId, std::move(operation), std::move(arguments), limit, std::move(scope));
    } catch (const std::exception& error) {
        if (QByteArray(error.what()) != "unsupported_operation")
            throw;
    }
    if (unsupported)
        *unsupported = true;
    co_return ProviderMediaPage { {}, {}, {}, true, false };
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::list(
    QString operation, QVariantMap arguments, std::optional<int> limit, QString scope, bool *unsupported)
{
    std::vector<MovieItem> items;
    const QPointer<PortableProvider> guard(this);
    if (limit && *limit <= 0)
        co_return items;
    bool cancelled = false;
    const auto cancellation = scope.isEmpty()
        ? QMetaObject::Connection {}
        : connect(m_registry, &ProviderRegistry::sourceScopeCancelled, m_registry,
              [&cancelled, account = m_accountId, scope](const QString& id, const QString& ended) {
                  if (id == account && (ended.isEmpty() || ended == scope))
                      cancelled = true;
              });
    const auto disconnectCancellation = qScopeGuard([cancellation] { QObject::disconnect(cancellation); });
    std::optional<QString> cursor;
    QSet<QString> seen;
    const int pageSize = operation == "search" && m_capabilities.testFlag(SearchItemTypes) ? 301 : 100;
    for (int pages = 0; pages < 256; ++pages) {
        if (!guard)
            throw std::runtime_error("source_unavailable");
        const int remaining = limit ? *limit - static_cast<int>(items.size()) : 10000 - static_cast<int>(items.size());
        ProviderMediaPage page
            = co_await listPage(operation, arguments, std::min(remaining, pageSize), cursor, scope, unsupported);
        if (cancelled)
            throw std::runtime_error("action_cancelled");
        if (!page.exhausted) {
            if (!page.cursor || page.cursor->isEmpty() || seen.contains(*page.cursor))
                throw std::runtime_error("invalid_pagination");
            seen.insert(*page.cursor);
        }
        items.insert(
            items.end(), std::make_move_iterator(page.items.begin()), std::make_move_iterator(page.items.end()));
        if (page.exhausted || (limit && items.size() >= static_cast<size_t>(*limit)))
            co_return items;
        if (!limit && items.size() >= 10000)
            throw std::runtime_error("response_limit");
        cursor = std::move(page.cursor);
    }
    throw std::runtime_error("response_limit");
}

namespace {
    QString browseJumpScope(int startIndex)
    {
        return QStringLiteral("browse-jump:") + QString::number(startIndex);
    }

    // A library, genre or studio listing: sorting travels on its own and every
    // other option is one of the viewer's filters (sdk/provider.d.ts BrowseFilters).
    QVariantMap filteredBrowseArguments(const BrowseDescriptor& descriptor, QVariantMap queryOptions)
    {
        QVariantMap args;
        if (!descriptor.id.isEmpty() && descriptor.kind == BrowseKind::Library)
            args.insert(QStringLiteral("parentId"), descriptor.id);
        args.insert(QStringLiteral("collectionType"), descriptor.collectionType);
        if (descriptor.kind == BrowseKind::Genre)
            args.insert(QStringLiteral("genre"), descriptor.name);
        if (descriptor.kind == BrowseKind::Studio)
            args.insert(QStringLiteral("studio"), descriptor.name);
        for (const char *key : { "sortBy", "sortOrder", "seed" }) {
            if (const QString name = QLatin1String(key); queryOptions.contains(name))
                args.insert(name, queryOptions.take(name));
        }
        if (!queryOptions.isEmpty())
            args.insert(QStringLiteral("filters"), queryOptions);
        return args;
    }
}

QCoro::Task<PagedMovieItems> PortableProvider::fetchChannels(
    QString accountId, int offset, int limit, LiveTvChannelQuery query, QString scope)
{
    Q_UNUSED(accountId);
    offset = std::max(0, offset);
    limit = std::clamp(limit, 1, 100);
    QVariantMap args;
    if (query.favoritesOnly)
        args.insert(QStringLiteral("favoritesOnly"), true);
    if (query.favoritesFirst)
        args.insert(QStringLiteral("favoritesFirst"), true);
    if (query.sort == QStringLiteral("name"))
        args.insert(QStringLiteral("sort"), query.sort);
    if (offset > 0)
        args.insert(QStringLiteral("offset"), offset);
    ProviderMediaPage page
        = co_await listPage(QStringLiteral("channels"), std::move(args), limit, query.cursor, std::move(scope));
    PagedMovieItems result;
    result.items = std::move(page.items);
    result.totalRecordCount = page.total ? static_cast<int>(std::min<qint64>(*page.total, INT_MAX))
                                         : offset + static_cast<int>(result.items.size());
    result.startIndex = offset;
    result.limit = limit;
    result.nextCursor = page.cursor;
    result.exhausted = page.exhausted;
    result.seekable = page.seekable;
    co_return result;
}

QCoro::Task<std::vector<LiveProgramme>> PortableProvider::fetchGuide(
    QStringList channelIds, qint64 startMs, qint64 endMs, QString scope)
{
    co_return co_await m_registry->callSourceGuide(m_accountId,
        { { QStringLiteral("channelIds"), channelIds }, { QStringLiteral("startMs"), startMs },
            { QStringLiteral("endMs"), endMs } },
        std::move(scope));
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::fetchOnNow(int limit)
{
    return list(QStringLiteral("onNow"), {}, std::clamp(limit, 1, 100));
}

QCoro::Task<LiveGuideRange> PortableProvider::fetchGuideRange(QString accountId)
{
    Q_UNUSED(accountId);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    LiveGuideRange fallback { now - 3600000, now + 7 * 24 * 3600000LL };
    QVariantMap result;
    try {
        result = co_await call(QStringLiteral("guideRange"));
    } catch (const std::exception& error) {
        if (QByteArray(error.what()) != "unsupported_operation")
            throw;
        co_return fallback;
    }
    const qint64 start = result.value(QStringLiteral("startMs")).toLongLong();
    const qint64 end = result.value(QStringLiteral("endMs")).toLongLong();
    co_return end > start&& start > 0 ? LiveGuideRange { start, end } : fallback;
}

void PortableProvider::cancelLiveTvRequests(const QString& scope)
{
    // Lineup and guide reads, cancelled as the guide scrolls: like catalogue
    // reads, they must not disturb an origin approval in progress.
    m_registry->cancelSourceReadScope(m_accountId, scope);
}

QCoro::Task<PagedMovieItems> PortableProvider::fetchBrowsePage(BrowseDescriptor descriptor, int startIndex, int limit,
    QVariantMap queryOptions, std::optional<QString> cursor, QString scope)
{
    startIndex = std::max(0, startIndex);
    limit = std::clamp(limit, 1, 100);
    QString operation = QStringLiteral("browse");
    QVariantMap args;
    switch (descriptor.kind) {
    case BrowseKind::Library:
    case BrowseKind::Genre:
    case BrowseKind::Studio:
        args = filteredBrowseArguments(descriptor, std::move(queryOptions));
        break;
    case BrowseKind::BoxSet:
        args.insert(QStringLiteral("parentType"), QStringLiteral("BoxSet"));
        [[fallthrough]];
    case BrowseKind::FolderChildren:
    case BrowseKind::Playlist:
    case BrowseKind::ArtistAlbums:
        args.insert(QStringLiteral("parentId"), descriptor.id);
        if (descriptor.kind == BrowseKind::Playlist)
            args.insert(QStringLiteral("parentType"), QStringLiteral("Playlist"));
        else if (descriptor.kind == BrowseKind::ArtistAlbums)
            args.insert(QStringLiteral("parentType"), QStringLiteral("MusicArtist"));
        args.insert(QStringLiteral("recursive"), false);
        break;
    case BrowseKind::SeriesSeasons:
        operation = QStringLiteral("seasons");
        args.insert(QStringLiteral("seriesId"), descriptor.seriesId.isEmpty() ? descriptor.id : descriptor.seriesId);
        break;
    case BrowseKind::SeasonEpisodes:
        operation = QStringLiteral("episodes");
        args.insert(QStringLiteral("seriesId"), descriptor.seriesId);
        args.insert(QStringLiteral("seasonId"), descriptor.seasonId);
        break;
    case BrowseKind::Person:
        operation = QStringLiteral("personItems");
        args.insert(QStringLiteral("personId"), descriptor.id);
        break;
    case BrowseKind::None:
        co_return PagedMovieItems { {}, 0, startIndex, limit };
    }

    // A row number stands in for the cursor only when the caller jumps; the
    // caller knows from an earlier page that this listing is seekable. Each
    // jump has a scope of its own so the view can give up on it.
    if (!cursor && startIndex > 0) {
        args.insert(QStringLiteral("offset"), startIndex);
        if (scope.isEmpty())
            scope = browseJumpScope(startIndex);
    }
    const bool jump = args.contains(QStringLiteral("offset"));
    const QPointer<PortableProvider> guard(this);
    // A source that does not name the random order it answered in may draw
    // anew for every page: its rows have no numbers.
    const QString seed = args.value(QStringLiteral("seed")).toString();
    ProviderMediaPage page = co_await listPage(operation, args, limit, std::move(cursor), scope);
    page.seekable = page.seekable && page.seed == seed;
    // A jump addresses one fixed window. Follow the provider's cursor
    // inside it, keeping the jump's cancellation scope and never asking
    // past the next block. A filtered page can withdraw positional access.
    // An empty page offers the grid no row to scroll to for more. Walk
    // these here too, before any local filter gets the result.
    if (jump || page.items.empty() || page.seekable) {
        args.remove(QStringLiteral("offset"));
        QSet<QString> seen;
        int empty = 0;
        while (!page.exhausted && int(page.items.size()) < limit && (jump || page.seekable || page.items.empty())) {
            if (!guard)
                throw std::runtime_error("source_unavailable");
            if (!page.cursor || page.cursor->isEmpty() || seen.contains(*page.cursor))
                throw std::runtime_error("invalid_pagination");
            seen.insert(*page.cursor);
            auto next = co_await listPage(operation, args, limit - int(page.items.size()), page.cursor, scope);
            empty = next.items.empty() ? empty + 1 : 0;
            if (empty > 8)
                throw std::runtime_error("invalid_pagination");
            page.seekable = page.seekable && next.seekable && page.total == next.total && next.seed == seed;
            page.items.insert(page.items.end(), std::make_move_iterator(next.items.begin()),
                std::make_move_iterator(next.items.end()));
            page.cursor = std::move(next.cursor);
            page.exhausted = next.exhausted;
        }
    }
    const int count = static_cast<int>(page.items.size());
    const int total = page.total ? static_cast<int>(*page.total) : startIndex + count + (page.exhausted ? 0 : 1);
    PagedMovieItems result { std::move(page.items), total, startIndex, limit, std::move(page.cursor), page.exhausted };
    result.seekable = page.seekable && operation == QLatin1String("browse");
    co_return result;
}

void PortableProvider::cancelBrowseJump(const BrowseDescriptor&, int startIndex)
{
    m_registry->cancelSourceReadScope(m_accountId, browseJumpScope(startIndex));
}

QCoro::Task<std::vector<BrowseIndexEntry>> PortableProvider::fetchBrowseIndex(
    BrowseDescriptor descriptor, QVariantMap queryOptions, QString scope)
{
    if (descriptor.kind != BrowseKind::Library && descriptor.kind != BrowseKind::Genre
        && descriptor.kind != BrowseKind::Studio)
        co_return {};
    QVariantMap args = filteredBrowseArguments(descriptor, std::move(queryOptions));
    args.remove(QStringLiteral("sortBy"));
    args.remove(QStringLiteral("sortOrder"));
    QVariantMap result;
    try {
        result = co_await m_registry->callSource(m_accountId, QStringLiteral("browseIndex"), args, std::move(scope));
    } catch (const std::exception& error) {
        if (QByteArray(error.what()) != "unsupported_operation")
            throw;
        co_return {};
    }
    std::vector<BrowseIndexEntry> entries;
    for (const QVariant& value : result.value(QStringLiteral("entries")).toList()) {
        const QVariantMap row = value.toMap();
        const QString label = row.value(QStringLiteral("label")).toString().left(8);
        const int count = row.value(QStringLiteral("count")).toInt();
        if (!label.isEmpty() && count > 0 && entries.size() < 256)
            entries.push_back({ label, count });
    }
    co_return entries;
}

QCoro::Task<MovieItem> PortableProvider::fetchItemDetails(QString itemId, QString scope)
{
    return m_registry->callSourceItem(m_accountId, QStringLiteral("details"),
        { { QStringLiteral("itemId"), itemId },
            { QStringLiteral("videoPreviews"), m_playbackContext.value(QStringLiteral("videoPreviews"), true) } },
        std::move(scope));
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::fetchSeasons(QString seriesId, QString scope)
{
    auto seasons = co_await list(
        QStringLiteral("seasons"), { { QStringLiteral("seriesId"), seriesId } }, std::nullopt, std::move(scope));
    for (MovieItem& season : seasons) {
        if (season.seriesId.isEmpty())
            season.seriesId = seriesId;
    }
    co_return seasons;
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::fetchEpisodes(QString seriesId, QString seasonId, QString scope)
{
    return list(QStringLiteral("episodes"),
        { { QStringLiteral("seriesId"), seriesId }, { QStringLiteral("seasonId"), seasonId } }, std::nullopt,
        std::move(scope));
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::fetchResumeItems(int limit)
{
    return list(QStringLiteral("resume"), {}, limit);
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::fetchNextUpEpisodes(int limit)
{
    return list(QStringLiteral("nextUp"), {}, limit);
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::fetchLatestItems(QString parentId, int limit)
{
    const QPointer<PortableProvider> guard(this);
    bool unsupported = false;
    auto items = co_await list(
        QStringLiteral("latest"), { { QStringLiteral("parentId"), parentId } }, limit, {}, &unsupported);
    // A Home-only library is only ever seen as this row, so a source without
    // `latest` fills it from the library's own listing in the source's order.
    if (!unsupported || limit <= 0 || !guard || !m_homeOnlyLibraries.contains(parentId))
        co_return items;
    const QVariantMap args { { QStringLiteral("parentId"), parentId },
        { QStringLiteral("collectionType"), m_homeOnlyLibraries.value(parentId) } };
    co_return co_await list(QStringLiteral("browse"), args, limit);
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::fetchSimilarItems(QString itemId, int limit, QString scope)
{
    return list(QStringLiteral("similar"), { { QStringLiteral("itemId"), itemId } }, limit, std::move(scope));
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::fetchRelatedMedia(QString itemId, QString kind, QString scope)
{
    // The two kinds the contract names; a source may answer any other with
    // rows that look right and are not.
    if (kind != QLatin1String("trailers") && kind != QLatin1String("extras"))
        co_return {};
    std::vector<MovieItem> rows = co_await list(QStringLiteral("relatedMedia"),
        { { QStringLiteral("itemId"), itemId }, { QStringLiteral("kind"), kind } }, 100, std::move(scope));
    // Related items play through the same authenticated negotiation as the
    // main feature. Ignore placeholders and duplicate entries in this shelf.
    std::vector<MovieItem> items;
    items.reserve(rows.size());
    QSet<QString> seen;
    for (MovieItem& row : rows) {
        if (row.id.isEmpty() || row.id == itemId || !isPlayableItem(row) || seen.contains(row.id))
            continue;
        seen.insert(row.id);
        items.push_back(std::move(row));
    }
    co_return items;
}

QCoro::Task<PersonCredits> PortableProvider::fetchItemsByPerson(QString personId, int maximumItems, QString scope)
{
    PersonCredits credits;
    credits.items = co_await list(
        QStringLiteral("personItems"), { { QStringLiteral("personId"), personId } }, maximumItems, std::move(scope));
    co_return credits;
}

QCoro::Task<std::vector<LibraryItem>> PortableProvider::fetchLibraries()
{
    const QPointer<PortableProvider> guard(this);
    const QVariantMap result = co_await call(QStringLiteral("libraries"));
    std::vector<LibraryItem> libraries;
    QHash<QString, QString> homeOnly;
    for (const QVariant& value : result.value(QStringLiteral("items")).toList()) {
        const QVariantMap row = value.toMap();
        const QVariant placement = row.value(QStringLiteral("placement"));
        // Anything but the string "home", including a missing or unknown value, is a library.
        LibraryItem library { row.value(QStringLiteral("id")).toString(), row.value(QStringLiteral("title")).toString(),
            row.value(QStringLiteral("collectionType")).toString(), row.value(QStringLiteral("posterTag")).toString(),
            placement.typeId() == QMetaType::QString && placement.toString() == QLatin1String("home") };
        if (library.homeOnly)
            homeOnly.insert(library.id, library.collectionType);
        libraries.push_back(std::move(library));
    }
    if (guard)
        m_homeOnlyLibraries = std::move(homeOnly);
    co_return libraries;
}

QCoro::Task<QVariantMap> PortableProvider::fetchLibraryFilterOptions(QString libraryId, QString collectionType)
{
    return orEmpty(call(QStringLiteral("filterOptions"),
        { { QStringLiteral("parentId"), libraryId }, { QStringLiteral("collectionType"), collectionType } }));
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::fetchItemsByIds(QStringList itemIds)
{
    if (itemIds.isEmpty())
        co_return {};
    // Serialize invocations for this account, with two bounded batches in flight
    // inside each invocation. Source removal still cancels the registry operations.
    QPromise<void> turn;
    turn.start();
    const QFuture<void> previous = std::exchange(m_itemsTail, turn.future());
    const auto release = qScopeGuard([&turn] { turn.finish(); });
    const QPointer<PortableProvider> guard(this);
    if (previous.isValid())
        co_await qCoro(previous).result();
    QStringList unique = itemIds;
    unique.removeDuplicates();
    QHash<QString, MovieItem> found;
    for (qsizetype offset = 0; offset < unique.size(); offset += 100) {
        if (!guard)
            throw std::runtime_error("source_unavailable");
        std::vector<QCoro::Task<std::vector<MovieItem>>> pending;
        pending.reserve(2);
        for (qsizetype batch = offset; batch < std::min(offset + 100, unique.size()); batch += 50) {
            const QStringList ids = unique.mid(batch, std::min(qsizetype(50), unique.size() - batch));
            pending.push_back(list(QStringLiteral("items"), { { QStringLiteral("ids"), ids } }, int(ids.size())));
        }
        std::exception_ptr failure;
        for (auto& task : pending) {
            try {
                for (MovieItem& item : co_await std::move(task)) {
                    const QString id = item.id;
                    found.insert(id, std::move(item));
                }
            } catch (...) {
                if (!failure)
                    failure = std::current_exception();
            }
        }
        if (failure)
            std::rethrow_exception(failure);
    }
    std::vector<MovieItem> ordered;
    ordered.reserve(itemIds.size());
    for (const QString& id : itemIds) {
        const auto it = found.constFind(id);
        if (it != found.cend())
            ordered.push_back(*it);
    }
    co_return ordered;
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::searchItems(QString searchTerm, int limit)
{
    // One search per account in flight: SourceHub cancels this scope when
    // the query moves on, so stale searches stop holding operation slots.
    return searchItemsInScope(std::move(searchTerm), limit, QStringLiteral("search"));
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::searchItemsInScope(
    QString searchTerm, int limit, QString scope, SearchTypes types)
{
    QVariantMap args { { QStringLiteral("query"), searchTerm } };
    if (!types.include.isEmpty())
        args.insert(QStringLiteral("includeItemTypes"), types.include);
    if (!types.exclude.isEmpty())
        args.insert(QStringLiteral("excludeItemTypes"), types.exclude);
    return list(QStringLiteral("search"), std::move(args), limit, std::move(scope));
}

QCoro::Task<std::vector<MovieItem>> PortableProvider::fetchSearchSuggestions(int limit)
{
    if (limit <= 0 || !m_registry->hasCapability(m_accountId, QStringLiteral("suggestions")))
        co_return std::vector<MovieItem> {};
    co_return co_await list(QStringLiteral("suggestions"), {}, std::min(limit, 60), QStringLiteral("suggestions"));
}

QCoro::Task<void> PortableProvider::setItemFavorite(QString itemId, bool favorite)
{
    co_await call(
        QStringLiteral("favorite"), { { QStringLiteral("itemId"), itemId }, { QStringLiteral("value"), favorite } });
}

QCoro::Task<void> PortableProvider::setItemPlayed(QString itemId, bool played, qint64 deviceAtMs)
{
    QVariantMap args { { QStringLiteral("itemId"), itemId }, { QStringLiteral("value"), played } };
    if (played && deviceAtMs > 0 && deviceAtMs <= 9'007'199'254'740'991LL)
        args.insert(QStringLiteral("deviceAt"), static_cast<double>(deviceAtMs));
    co_await call(QStringLiteral("played"), args);
}

QCoro::Task<void> PortableProvider::setItemPlaybackPosition(QString itemId, qint64 positionTicks)
{
    co_await call(QStringLiteral("progress"),
        { { QStringLiteral("itemId"), itemId }, { QStringLiteral("positionTicks"), QString::number(positionTicks) } });
}

QString PortableProvider::imageUrl(const ImageRequest& request) const
{
    if (request.tag.isEmpty())
        return {};
    QString resolved;
    // A provider with no template sends absolute image URLs as the tag.
    if (m_artworkTemplate.isEmpty()) {
        resolved = request.tag;
    } else {
        const int width = request.fillWidth > 0 ? request.fillWidth : request.maxWidth;
        resolved = fill(m_artworkTemplate,
            { { "itemId", request.itemId }, { "type", request.imageType }, { "tag", request.tag },
                { "width", QString::number(width) }, { "height", QString::number(request.fillHeight) },
                { "quality", QString::number(request.quality) }, { "format", request.format } });
    }
    // Tolerant, as the fetch is: add-ons send poster URLs with bare spaces.
    const QUrl candidate(resolved);
    if (!candidate.isValid() || candidate.host().isEmpty()
        || (candidate.scheme() != QLatin1String("https") && candidate.scheme() != QLatin1String("http")))
        return {};
    // ImageCard recognises the scheme in lower case only.
    return candidate.scheme() + resolved.mid(resolved.indexOf(QLatin1Char(':')));
}

ArtworkSource::ImageResource PortableProvider::resolveImage(const QUrl& url) const
{
    // Only the template's own pictures: a tag that is a whole address may name
    // any host, and an ID or tag with ".." in it any path, since filling the
    // template does not escape dots.
    const auto climbs = [&url] {
        const QString path = url.path(QUrl::FullyDecoded).replace(QLatin1Char('\\'), QLatin1Char('/'));
        return path.split(QLatin1Char('/')).contains(QLatin1String(".."));
    };
    if (m_artworkHeaders.isEmpty() || m_artworkTemplate.isEmpty() || !m_registry->accountOriginAllowed(m_accountId, url)
        || climbs())
        return { url, {} };
    return { url, m_artworkHeaders, true };
}

} // namespace Spool
