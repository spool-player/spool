#include "MpvOptionProfile.h"

#include <QDeadlineTimer>
#include <QDebug>
#include <QDirListing>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QMimeDatabase>
#include <QRegularExpression>
#include <QStringList>
#include <QUrl>
#include <QtGlobal>
#include <QtMath>

#include <algorithm>
#include <cmath>
#include <iterator>

extern "C" {
#include <mpv/client.h>
}

namespace Spool {

bool MpvOptionProfile::queueProperty(mpv_handle *handle, const char *name, const QByteArray& value)
{
    const char *raw = value.constData();
    const int error = mpv_set_property_async(handle, QueuedSetReply, name, MPV_FORMAT_STRING, &raw);
    if (error < 0)
        qWarning() << "player: failed to queue mpv property" << name << mpv_error_string(error);
    return error >= 0;
}

bool MpvOptionProfile::applyRequestHeaders(mpv_handle *handle, QByteArray headers, bool async)
{
    // Providers use newline-delimited HTTP fields. mpv's string setter instead
    // parses a comma-delimited option list; pass typed nodes so header values
    // retain commas/backslashes and no LF reaches libcurl's HTTP headers.
    std::vector<mpv_node> fields;
    if (!headers.isEmpty()) {
        fields.reserve(static_cast<size_t>(headers.count('\n') + 1));
        char *const data = headers.data();
        const qsizetype size = headers.size();
        qsizetype start = 0;
        for (qsizetype end = 0; end <= size; ++end) {
            if (end != size && data[end] != '\n')
                continue;
            if (end < size)
                data[end] = '\0';
            if (end > start && data[end - 1] == '\r')
                data[end - 1] = '\0';
            if (data[start]) {
                mpv_node field {};
                field.format = MPV_FORMAT_STRING;
                field.u.string = data + start;
                fields.push_back(field);
            }
            start = end + 1;
        }
    }
    mpv_node_list list {};
    list.num = static_cast<int>(fields.size());
    list.values = fields.data();
    mpv_node node {};
    node.format = MPV_FORMAT_NODE_ARRAY;
    node.u.list = &list;
    const int error = async ? mpv_set_property_async(handle, 0, "http-header-fields", MPV_FORMAT_NODE, &node)
                            : mpv_set_property(handle, "http-header-fields", MPV_FORMAT_NODE, &node);
    return error >= 0;
}

QByteArray MpvOptionProfile::inputKey(int key, int modifiers, const QString& text)
{
    QByteArray name;
    const bool surrogatePair = text.size() == 2 && text.at(0).isHighSurrogate() && text.at(1).isLowSurrogate();
    if (text.size() > 1 && !surrogatePair)
        return {}; // IME commits are text, not a single mpv key.
    // Qt swaps Control and Meta on macOS; mpv names the physical modifiers.
#ifdef Q_OS_MACOS
    const bool control = modifiers & Qt::ControlModifier;
    const bool meta = modifiers & Qt::MetaModifier;
    modifiers &= ~(Qt::ControlModifier | Qt::MetaModifier);
    if (control)
        modifiers |= Qt::MetaModifier;
    if (meta)
        modifiers |= Qt::ControlModifier;
#endif
    switch (key) {
    case Qt::Key_Shift:
    case Qt::Key_Control:
    case Qt::Key_Alt:
    case Qt::Key_Meta:
    case Qt::Key_AltGr:
        return {};
    case Qt::Key_Space:
        name = "SPACE";
        break;
    case Qt::Key_Return:
        name = "ENTER";
        break;
    case Qt::Key_Enter:
        name = "KP_ENTER";
        break;
    case Qt::Key_Escape:
        name = "ESC";
        break;
    case Qt::Key_Tab:
        name = "TAB";
        break;
    case Qt::Key_Backtab:
        name = "TAB";
        modifiers |= Qt::ShiftModifier;
        break;
    case Qt::Key_Backspace:
        name = "BS";
        break;
    case Qt::Key_Delete:
        name = "DEL";
        break;
    case Qt::Key_Insert:
        name = "INS";
        break;
    case Qt::Key_Home:
        name = "HOME";
        break;
    case Qt::Key_End:
        name = "END";
        break;
    case Qt::Key_PageUp:
        name = "PGUP";
        break;
    case Qt::Key_PageDown:
        name = "PGDWN";
        break;
    case Qt::Key_Left:
        name = "LEFT";
        break;
    case Qt::Key_Right:
        name = "RIGHT";
        break;
    case Qt::Key_Up:
        name = "UP";
        break;
    case Qt::Key_Down:
        name = "DOWN";
        break;
    case Qt::Key_MediaPlay:
        name = "PLAY";
        break;
    case Qt::Key_MediaPause:
        name = "PAUSE";
        break;
    case Qt::Key_MediaTogglePlayPause:
        name = "PLAYPAUSE";
        break;
    case Qt::Key_MediaStop:
        name = "STOP";
        break;
    case Qt::Key_MediaNext:
        name = "NEXT";
        break;
    case Qt::Key_MediaPrevious:
        name = "PREV";
        break;
    default:
        if (key >= Qt::Key_F1 && key <= Qt::Key_F24) {
            name = "F" + QByteArray::number(key - Qt::Key_F1 + 1);
        } else if ((text.size() == 1 && text.at(0).isPrint())
            || (surrogatePair && QChar::isPrint(QChar::surrogateToUcs4(text.at(0), text.at(1))))) {
            name = text.toUtf8();
            modifiers &= ~Qt::ShiftModifier; // Shift is already represented by the character.
        } else if (key >= Qt::Key_A && key <= Qt::Key_Z) {
            name = QByteArray(1, char((modifiers & Qt::ShiftModifier) ? key : key + ('a' - 'A')));
            modifiers &= ~Qt::ShiftModifier;
        } else if (key >= Qt::Key_Exclam && key <= Qt::Key_AsciiTilde) {
            name = QByteArray(1, char(key));
        } else {
            return {};
        }
    }
    if (modifiers & Qt::KeypadModifier) {
        if (key >= Qt::Key_0 && key <= Qt::Key_9) {
            name = "KP" + QByteArray::number(key - Qt::Key_0);
        } else {
            switch (key) {
            case Qt::Key_Plus:
                name = "KP_ADD";
                break;
            case Qt::Key_Minus:
                name = "KP_SUBTRACT";
                break;
            case Qt::Key_Asterisk:
                name = "KP_MULTIPLY";
                break;
            case Qt::Key_Slash:
                name = "KP_DIVIDE";
                break;
            case Qt::Key_Period:
            case Qt::Key_Comma:
                name = "KP_DEC";
                break;
            case Qt::Key_Delete:
            case Qt::Key_Insert:
            case Qt::Key_Home:
            case Qt::Key_End:
            case Qt::Key_PageUp:
            case Qt::Key_PageDown:
            case Qt::Key_Left:
            case Qt::Key_Right:
            case Qt::Key_Up:
            case Qt::Key_Down:
                name.prepend("KP_");
                break;
            default:
                break;
            }
        }
    }
    QByteArray prefix;
    if (modifiers & Qt::ControlModifier)
        prefix += "Ctrl+";
    if (modifiers & Qt::AltModifier)
        prefix += "Alt+";
    if (modifiers & Qt::MetaModifier)
        prefix += "Meta+";
    if (modifiers & Qt::ShiftModifier)
        prefix += "Shift+";
    return prefix + name;
}

namespace {

    QLocale::Language languageFromCode(QString code)
    {
        code = code.trimmed();
        QLocale::Language language = QLocale::codeToLanguage(QStringView(code));
        if (language != QLocale::AnyLanguage)
            return language;

        const qsizetype hyphen = code.indexOf(QLatin1Char('-'));
        const qsizetype underscore = code.indexOf(QLatin1Char('_'));
        const qsizetype separator = hyphen < 0 ? underscore : (underscore < 0 ? hyphen : qMin(hyphen, underscore));
        if (separator > 0)
            language = QLocale::codeToLanguage(QStringView(code).left(separator));
        return language;
    }

    bool languagesMatch(const QString& requested, const QString& available)
    {
        const QString requestedCode = requested.trimmed();
        const QString availableCode = available.trimmed();
        if (requestedCode.isEmpty() || availableCode.isEmpty())
            return false;
        if (requestedCode.compare(availableCode, Qt::CaseInsensitive) == 0)
            return true;

        const QLocale::Language requestedLanguage = languageFromCode(requestedCode);
        return requestedLanguage != QLocale::AnyLanguage && requestedLanguage == languageFromCode(availableCode);
    }

    QByteArray mpvBool(bool value)
    {
        return value ? QByteArrayLiteral("yes") : QByteArrayLiteral("no");
    }

    QByteArray mpvArgbColor(const QString& rgb, QByteArray fallback)
    {
        QString color = rgb.trimmed();
        if (color.startsWith(QLatin1Char('#')))
            color.remove(0, 1);
        if (color.size() != 6)
            return fallback;

        for (const QChar ch : color) {
            if ((ch < QLatin1Char('0') || ch > QLatin1Char('9'))
                && (ch.toLower() < QLatin1Char('a') || ch.toLower() > QLatin1Char('f')))
                return fallback;
        }

        return QByteArrayLiteral("#FF") + color.toUpper().toLatin1();
    }

    QByteArray scaledSubtitleColor(const QString& rgb, int percent)
    {
        const QByteArray color = mpvArgbColor(rgb, {});
        if (color.isEmpty())
            return QByteArrayLiteral("#FFFFFFFF");
        const uint value = color.sliced(3).toUInt(nullptr, 16);

        const int scale = qBound(5, percent, 100);
        const auto channel = [scale](uint component) { return qBound(0, qRound(component * scale / 100.0), 255); };
        return (QStringLiteral("#FF%1%2%3")
                    .arg(channel((value >> 16) & 0xff), 2, 16, QLatin1Char('0'))
                    .arg(channel((value >> 8) & 0xff), 2, 16, QLatin1Char('0'))
                    .arg(channel(value & 0xff), 2, 16, QLatin1Char('0'))
                    .toUpper())
            .toLatin1();
    }

    QByteArray subtitleFontFamily(const QString& value)
    {
        if (value == QStringLiteral("interface"))
            return QByteArrayLiteral("IBM Plex Sans Var");
        if (value.startsWith(QStringLiteral("system:")))
            return value.sliced(7).toUtf8();
        return QByteArrayLiteral("Atkinson Hyperlegible");
    }

    QByteArray subtitleBackgroundColor(const SubtitlePreferences& prefs)
    {
        if (prefs.textBackground == QStringLiteral("opaque"))
            return QByteArrayLiteral("#FF000000");
        if (prefs.textBackground == QStringLiteral("translucent"))
            return QByteArrayLiteral("#A0000000");
        if (prefs.textBackground == QStringLiteral("custom") && prefs.backgroundOpacityPercent > 0) {
            const int alpha = qRound(qBound(0, prefs.backgroundOpacityPercent, 100) * 255.0 / 100);
            const auto rgb = mpvArgbColor(prefs.backgroundColor, QByteArrayLiteral("#FF000000"));
            return QByteArrayLiteral("#") + QByteArray::number(alpha, 16).rightJustified(2, '0').toUpper()
                + rgb.sliced(3);
        }
        return QByteArrayLiteral("#00000000");
    }

    struct SubtitleShadowOptions {
        double outlineSize = 3.5;
        int offset = 1;
        QByteArray color = QByteArrayLiteral("#80000000");
    };

    SubtitleShadowOptions subtitleShadowOptions(const QString& value)
    {
        SubtitleShadowOptions options;
        if (value == QStringLiteral("none") || value == QStringLiteral("uniform")) {
            options.offset = 0;
            options.color = QByteArrayLiteral("#00000000");
            if (value == QStringLiteral("uniform"))
                options.outlineSize = 4.5;
        } else if (value == QStringLiteral("raised")) {
            options.color = QByteArrayLiteral("#A0000000");
        } else if (value == QStringLiteral("depressed")) {
            options.offset = -1;
            options.color = QByteArrayLiteral("#A0000000");
        }
        return options;
    }

} // namespace

bool MpvOptionProfile::isHdrPlayback(const QList<MediaStreamInfo>& streams)
{
    for (const MediaStreamInfo& stream : streams) {
        if (stream.type.compare(QStringLiteral("Video"), Qt::CaseInsensitive) != 0)
            continue;
        const QString metadata
            = (stream.videoRange + QLatin1Char(' ') + stream.colorTransfer + QLatin1Char(' ') + stream.profile)
                  .toLower();
        if (metadata.contains(QStringLiteral("hdr")) || metadata.contains(QStringLiteral("dovi"))
            || metadata.contains(QStringLiteral("dolby")) || metadata.contains(QStringLiteral("2084"))
            || metadata.contains(QStringLiteral("pq")) || metadata.contains(QStringLiteral("b67"))
            || metadata.contains(QStringLiteral("hlg")))
            return true;
    }
    return false;
}
bool MpvOptionProfile::isHdrTransfer(const QByteArray& transfer)
{
    const QByteArray normalized = transfer.trimmed().toLower();
    return normalized == QByteArrayLiteral("pq") || normalized == QByteArrayLiteral("hlg")
        || normalized.contains("2084") || normalized.contains("b67");
}

bool MpvOptionProfile::isHdrOutput(bool starfishOutput, bool hdrInput, const QByteArray& targetTransfer)
{
    return starfishOutput ? hdrInput : isHdrTransfer(targetTransfer);
}

QByteArray MpvOptionProfile::preloadedSubtitleStreams(const PlaybackSession& session, const QString& preferredLanguage)
{
    if (session.playMethod.compare(QStringLiteral("DirectPlay"), Qt::CaseInsensitive) != 0
        || preferredLanguage.trimmed().isEmpty())
        return {};

    QList<int> indexes;
    for (const MediaStreamInfo& stream : session.mediaStreams) {
        if (stream.index < 0 || stream.isExternal
            || stream.type.compare(QStringLiteral("Subtitle"), Qt::CaseInsensitive) != 0
            || !languagesMatch(preferredLanguage, stream.language))
            continue;
        if (!indexes.contains(stream.index))
            indexes.push_back(stream.index);
    }

    QByteArrayList values;
    values.reserve(indexes.size());
    for (int index : indexes)
        values.push_back(QByteArray::number(index));
    return values.join(',');
}

MpvOptionProfile::NetworkProfile MpvOptionProfile::networkProfile(Platform platform)
{
    return platform == Platform::WebOS ? NetworkProfile { 4 * 1024 * 1024, 1024 * 1024, 128 * 1024 }
                                       : NetworkProfile { 8 * 1024 * 1024, 4 * 1024 * 1024, 256 * 1024 };
}

// Match mpv's default volume-gain range.
static constexpr double MinimumGainDb = -96;
static constexpr double MaximumGainDb = 12;

QByteArray MpvOptionProfile::Levelling::options() const
{
    if (source == Off)
        return {};
    if (source == Tags)
        return album ? "replaygain=album,volume-gain=0" : "replaygain=track,volume-gain=0";
    return "replaygain=no,volume-gain=" + QByteArray::number(gainDb);
}

MpvOptionProfile::Levelling MpvOptionProfile::levelling(
    bool enabled, bool audio, bool albumInOrder, const Loudness& levels)
{
    // mpv applies gain to PCM only. A configured receiver can still play
    // ordinary music as PCM alongside its passthrough codecs.
    if (!enabled || !audio)
        return {};
    const bool album = albumInOrder && levels.albumGainDb.has_value();
    const auto gain = album ? levels.albumGainDb : levels.trackGainDb;
    if (!gain)
        return { Levelling::Tags, 0, albumInOrder };
    if (!std::isfinite(*gain))
        return { Levelling::Server, 0, album };
    const auto peak = album ? levels.albumPeak : levels.trackPeak;
    // A tiny peak cannot authorize a bigger boost. Keep the no-peak allowance.
    const double limit
        = peak && std::isfinite(*peak) && *peak > 0 ? std::min(MaximumGainDb, -20 * std::log10(*peak)) : 6.;
    return { Levelling::Server, std::max(MinimumGainDb, std::min(*gain, limit)), album };
}

// on_loaded runs after selection and before audio starts, for each playlist
// entry. Leave ordinary tags to mpv so gain follows the gapless boundary.
void MpvOptionProfile::guardReplayGain(mpv_handle *handle)
{
    char *value = mpv_get_property_string(handle, "replaygain");
    const QByteArray mode(value);
    mpv_free(value);
    if (mode != "track" && mode != "album")
        return;
    const auto prefix = "current-tracks/audio/replaygain-" + mode;
    double gain = 0;
    if (mpv_get_property(handle, (prefix + "-gain").constData(), MPV_FORMAT_DOUBLE, &gain) < 0)
        return;
    double peak = 0;
    mpv_get_property(handle, (prefix + "-peak").constData(), MPV_FORMAT_DOUBLE, &peak);
    // R128 has no peak. mpv represents that as zero.
    if (std::isfinite(gain) && gain >= MinimumGainDb && gain <= MaximumGainDb && std::isfinite(peak) && peak >= 0
        && peak <= 1000)
        return;
    Loudness levels;
    levels.trackGainDb = gain;
    levels.trackPeak = peak;
    double bounded = levelling(true, true, false, levels).gainDb;
    mpv_set_property_string(handle, "file-local-options/replaygain", "no");
    mpv_set_property(handle, "file-local-options/volume-gain", MPV_FORMAT_DOUBLE, &bounded);
}

bool MpvOptionProfile::onlyVideoInFolder(const QString& path)
{
    const QDeadlineTimer deadline(300);
    const QFileInfo film(path);
    const QMimeDatabase types;
    const auto video = [&](const QString& name) {
        return name.endsWith(QLatin1String(".ts"), Qt::CaseInsensitive)
            || types.mimeTypeForFile(name, QMimeDatabase::MatchExtension).name().startsWith(QLatin1String("video/"));
    };
    if (!video(film.fileName()))
        return false;
    static const QRegularExpression extra(
        QStringLiteral(
            R"((?:^sample|[ ._-]sample|-(?:trailer|featurette|behindthescenes|deletedscene|interview|short|extra|other|scene))\.[^.]+$)"),
        QRegularExpression::CaseInsensitiveOption);
    bool found = false;
    for (const auto& entry : QDirListing(
             film.absolutePath(), QDirListing::IteratorFlag::FilesOnly | QDirListing::IteratorFlag::IncludeHidden)) {
        if (deadline.hasExpired())
            return false;
        const auto name = entry.fileName();
        if (name == film.fileName())
            found = true;
        else if (video(name) && !extra.match(name).hasMatch())
            return false;
    }
    return found;
}

bool MpvOptionProfile::forcesHls(const PlaybackSession& session)
{
    return session.playMethod.compare(QStringLiteral("Transcode"), Qt::CaseInsensitive) == 0
        && QUrl(session.url).path().endsWith(QStringLiteral(".m3u8"), Qt::CaseInsensitive);
}

QByteArray MpvOptionProfile::loadFileOptions(const PlaybackSession& session)
{
    QByteArrayList options;
    // Jellyfin's HLS master manifest is a non-seekable HTTP response. Tell
    // lavf what it is up front so mpv does not repeatedly probe and seek the
    // small manifest back to byte zero before HLS can open its media playlist.
    if (forcesHls(session))
        options.append(QByteArrayLiteral("demuxer=lavf,demuxer-lavf-format=hls,initial-audio-sync=no"));
    // A live stream is one unending response from a tuner. A second parallel
    // range request would open, and hold, a second tuner stream.
    if (session.live)
        options.append(QByteArrayLiteral("curl-parallel-requests=1"));
    // A downloaded file has nothing to wait for. A one-letter scheme is a
    // Windows drive.
    const QUrl url(session.url);
    if (url.isLocalFile() || url.scheme() == QLatin1String("content") || url.scheme().size() < 2)
        options.append(QByteArrayLiteral("cache-pause=no"));
    return options.join(',');
}

bool MpvOptionProfile::needsVideoSurface(const PlaybackSession& session)
{
    // An audio item's embedded cover may be reported as a video stream.
    // Artwork belongs to the now-playing UI, not a native video output.
    if (session.itemType.compare(QStringLiteral("Audio"), Qt::CaseInsensitive) == 0
        || session.itemType.compare(QStringLiteral("AudioBook"), Qt::CaseInsensitive) == 0)
        return false;
    bool hasAudio = false;
    for (const MediaStreamInfo& stream : session.mediaStreams) {
        if (stream.type.compare(QStringLiteral("Video"), Qt::CaseInsensitive) == 0)
            return true;
        if (stream.type.compare(QStringLiteral("Audio"), Qt::CaseInsensitive) == 0)
            hasAudio = true;
    }
    return !hasAudio;
}

std::vector<MpvOption> MpvOptionProfile::preInitializeOptions(const MpvConfigPolicy& policy)
{
    std::vector<MpvOption> options {
        { "config", policy.mode == MpvConfigPolicy::Mode::Disabled ? "no" : "yes" },
        { "script-opts", "stats-redraw_delay=2" },
    };
    if (policy.mode == MpvConfigPolicy::Mode::Custom)
        options.push_back({ "config-dir", policy.directory.toUtf8() });
    return options;
}

QByteArray MpvOptionProfile::audioFilter(const QByteArray& chain, bool passthroughEnabled)
{
    if (chain.isEmpty() || passthroughEnabled)
        return {};

    return QByteArray(audioFilterLabel) + ":lavfi=[" + chain + ']';
}

bool MpvOptionProfile::useWebOSSoftwareVideo(const PlaybackSession& session)
{
    // LG's decoder takes H.264 up to the High profile, which ends at 8 bits.
    // A stream of unknown depth and profile still goes to it.
    const auto tenBit = [](const MediaStreamInfo& stream) {
        return stream.bitDepth > 8
            || stream.profile.trimmed().startsWith(QStringLiteral("High 10"), Qt::CaseInsensitive);
    };
    if (session.playMethod.compare(QStringLiteral("Transcode"), Qt::CaseInsensitive) == 0)
        return false;

    static const QStringList softwareCodecs { QStringLiteral("h263"), QStringLiteral("mpeg1video"),
        QStringLiteral("mpeg2video"), QStringLiteral("mpeg4"), QStringLiteral("vc1") };
    for (const MediaStreamInfo& stream : session.mediaStreams) {
        if (stream.type.compare(QStringLiteral("Video"), Qt::CaseInsensitive) == 0) {
            const QString codec = stream.codec.trimmed();
            return softwareCodecs.contains(codec, Qt::CaseInsensitive)
                || (codec.compare(QStringLiteral("h264"), Qt::CaseInsensitive) == 0 && tenBit(stream));
        }
    }
    return false;
}

// libcurl carries every byte of playback, so its trust store is the one that
// has to be right. Only Windows finds it on its own, through Schannel and the
// system certificate store; the OpenSSL builds elsewhere look at a compiled-in
// path that is correct for the machine that built them and not for the device
// running them. Name the bundle explicitly instead, honouring the environment
// override first so a sandbox or a Nix wrapper can point playback at the same
// certificates as the rest of the process.
QByteArray MpvOptionProfile::certificateBundle(const QStringList& candidates)
{
    for (const QString& candidate : candidates) {
        if (!candidate.isEmpty() && QFileInfo(candidate).isFile())
            return QFile::encodeName(candidate);
    }
    return {};
}

QByteArray MpvOptionProfile::systemCertificateBundle()
{
#if defined(Q_OS_WIN)
    // Schannel reads the Windows certificate store; a bundle file would only
    // freeze today's roots into the installer.
    return {};
#else
    QStringList candidates {
        qEnvironmentVariable("SSL_CERT_FILE"),
        qEnvironmentVariable("CURL_CA_BUNDLE"),
        QStringLiteral("/etc/ssl/certs/ca-certificates.crt"),
        QStringLiteral("/etc/pki/tls/certs/ca-bundle.crt"),
        QStringLiteral("/etc/ssl/ca-bundle.pem"),
        QStringLiteral("/etc/ssl/cert.pem"),
        QStringLiteral("/usr/local/etc/openssl/cert.pem"),
    };
    return certificateBundle(candidates);
#endif
}

std::vector<MpvOption> MpvOptionProfile::applicationOptions(Platform platform, bool needsVideoSurface,
    const QString& audioOutputMode, const QByteArray& logPath, const StreamingOptions& streaming,
    const QByteArray& demuxerMaxBytes, const QByteArray& demuxerMaxBackBytes, bool embeddedVideo,
    const QByteArray& shaderCachePath, const QByteArray& certificateBundlePath, RenderQuality quality, int alsaBufferMs)
{
    const bool webOS = platform == Platform::WebOS;
    const bool android = platform == Platform::Android;
    // embeddedVideo means "we render it ourselves", which is the Qt scene
    // graph everywhere and, on webOS, the software-decode path it reaches for
    // legacy codecs. It used to be clamped to webOS here because nowhere else
    // had a second option; Android does now.
    const NetworkProfile network = networkProfile(platform);
    const QString normalizedAudioOutput = webOS ? audioOutputMode : normalizedAudioOutputMode(audioOutputMode);

    std::vector<MpvOption> options {
        { "terminal", "no" },
        { "msg-level", webOS ? "all=warn,starfish=info,sub=v" : "all=warn,sub=v" },
        { "log-file", logPath },
        { "demuxer-lavf-analyzeduration", "1" },
        { "demuxer-lavf-probesize", "1048576" },
        // Without cue durations Matroska otherwise looks back just one second.
        // mpv skips this read entirely when no embedded subtitle is selected.
        { "demuxer-mkv-subtitle-preroll", "yes" },
        { "demuxer-mkv-subtitle-preroll-secs", "5" },
        { "cache", "yes" },
        // A film that runs out of data stops, picture and sound together, until
        // there is enough to go on. Not on webOS: its sound clock runs on
        // through such a pause (starfish_split_clock) and playback skips.
        { "cache-pause", webOS ? "no" : "yes" },
        { "demuxer-max-bytes", demuxerMaxBytes },
        { "demuxer-max-back-bytes", demuxerMaxBackBytes },
        { "curl-enabled", streaming.enabled ? "yes" : "no" },
        { "curl-buffer-size", QByteArray::number(network.ringBytes) },
        { "curl-max-request-size", QByteArray::number(network.rangeBytes) },
        { "curl-read-size", QByteArray::number(network.readBytes) },
        { "curl-parallel-requests", QByteArray::number(streaming.maxRequests) },
        { "curl-fixed-requests", QByteArray::number(streaming.fixedRequests) },
        { "curl-explore", streaming.explore ? "yes" : "no" },
        { "curl-receive-mode",
            streaming.receiveMode == 2       ? "fixed"
                : streaming.receiveMode == 0 ? "os-auto"
                                             : "measured" },
        { "curl-receive-bytes",
            QByteArray::number(streaming.receiveBytes > 0 ? streaming.receiveBytes : 4 * 1024 * 1024) },
        { "curl-http-mode",
            streaming.httpMode == 3       ? "prefer-h3"
                : streaming.httpMode == 2 ? "http1"
                : streaming.httpMode == 1 ? "tcp"
                                          : "auto" },
        // A connection that goes quiet without closing is retried after this
        // long rather than mpv's 60 s, which outlasts any demuxer cache.
        { "network-timeout", "15" },
        { "force-window", "no" },
    };
    if (!needsVideoSurface) {
        // vid=no includes attached pictures; vo=null also keeps explicit track
        // selection from creating a surface-dependent output without a wid.
        options.push_back({ "vid", "no" });
        options.push_back({ "audio-display", "no" });
    }
    if (fixedStereoOutput(platform))
        options.push_back({ "audio-channels", "stereo" });
    // Verification never depends on a bundle: without one libcurl falls back
    // to its own trust store, which fails closed for an unknown server.
    options.push_back({ "tls-verify", "yes" });
    if (!certificateBundlePath.isEmpty())
        options.push_back({ "tls-ca-file", certificateBundlePath });
    if (!webOS) {
        options.push_back({ "ytdl", "no" });
        if (!shaderCachePath.isEmpty())
            options.push_back({ "gpu-shader-cache-dir", shaderCachePath });
    }

    if (webOS) {
        const bool starfishRequested
            = audioOutputMode == QStringLiteral("starfish") || audioOutputMode == QStringLiteral("starfish-pcm");
        const bool starfishAudio = starfishRequested && !embeddedVideo;
        const bool pulseAudio = !starfishRequested && audioOutputMode != QStringLiteral("alsa");
        options.push_back({ "initial-audio-sync", embeddedVideo ? "yes" : "no" });
        options.push_back({ "vo", !needsVideoSurface ? "null" : embeddedVideo ? "libmpv" : "starfish" });
        options.push_back({ "vd", embeddedVideo ? "lavc" : "starfish" });
        options.push_back({ "ao", starfishAudio ? "starfish,null" : pulseAudio ? "pulse,null" : "alsa,null" });
        if (!embeddedVideo)
            options.push_back({ "vo-starfish-audio-hint", starfishAudio ? "yes" : "no" });
        else {
            options.push_back({ "hwdec", "no" });
            options.push_back({ "vd-lavc-threads", "3" });
            options.push_back({ "scale", "bilinear" });
            options.push_back({ "cscale", "bilinear" });
            options.push_back({ "dscale", "bilinear" });
            options.push_back({ "correct-downscaling", "no" });
            options.push_back({ "linear-downscaling", "no" });
            options.push_back({ "sigmoid-upscaling", "no" });
            options.push_back({ "deband", "no" });
            options.push_back({ "interpolation", "no" });
            options.push_back({ "dither-depth", "no" });
            options.push_back({ "deinterlace", "auto" });
        }
        if (!starfishAudio)
            options.push_back({ "video-sync", "display-resample" });
        options.push_back({ "audio-format", starfishAudio ? "s16" : "s32" });
        options.push_back({ "audio-samplerate", starfishAudio ? "192000" : "48000" });
        if (!starfishAudio) {
            options.push_back({ "audio-buffer", embeddedVideo ? "0.100" : "0.050" });
            if (!pulseAudio) {
                options.push_back({ "audio-device", "alsa/hw:0,7" });
                options.push_back({ "alsa-buffer-time", QByteArray::number(qBound(20, alsaBufferMs, 250) * 1000) });
                options.push_back({ "alsa-periods", "8" });
                options.push_back({ "alsa-no-hw-pause", "yes" });
                options.push_back({ "alsa-bounded-io", "yes" });
            }
        } else {
            options.push_back({ "ao-starfish-feed-ahead", "0.4" });
        }
    } else if (android && !embeddedVideo) {
        // Direct output. MediaCodec decodes into a Surface of its own and the
        // system compositor puts the interface on top, so no frame is ever
        // read back, uploaded, scaled or tone-mapped by us. That is the whole
        // point on a television box: a Mali-G31 cannot shade 4K sixty times a
        // second, and asking it to leaves even the player's own controls
        // stuttering. The display pipeline does the scaling and the HDR.
        //
        // No render-quality options here: libplacebo is not in this path, so
        // there is nothing for them to tune.
        options.push_back({ "vo", needsVideoSurface ? "mediacodec_embed" : "null" });
        // The second while the app is away: without a surface to decode into,
        // mpv would otherwise decode a 4K film in software.
        options.push_back({ "hwdec", "mediacodec,mediacodec-copy" });
        options.push_back({ "audio-fallback-to-null", "yes" });
        if (normalizedAudioOutput != QStringLiteral("auto"))
            options.push_back({ "ao", normalizedAudioOutput.toUtf8() });
        else
            options.push_back({ "ao", "audiotrack,opensles,null" });
    } else {
        options.push_back({ "vo", needsVideoSurface ? "libmpv" : "null" });
#if defined(SPOOL_APPLE_MOBILE)
        options.push_back({ "audio-fallback-to-null", android ? "yes" : "no" });
#else
        options.push_back({ "audio-fallback-to-null", "yes" });
#endif
        // Everything above this line ran at libplacebo's defaults before,
        // which is a great deal of work for a Mali-class part to do sixty
        // times a second.
        const std::vector<MpvOption> renderOptions = renderQualityOptions(quality);
        options.insert(options.end(), renderOptions.begin(), renderOptions.end());
        if (android) {
            // Zero-copy MediaCodec hands libplacebo an external-OES frame that
            // the renderer walks off the end of: playback dies inside
            // pl_render_image on the scene graph's render thread within
            // seconds. That path needs mpv to own an Android Surface, which it
            // cannot while it renders through the Qt scene graph, so decode in
            // hardware and read the frames back.
            options.push_back({ "hwdec", "mediacodec-copy" });
        } else {
#if defined(SPOOL_APPLE_MOBILE)
            options.push_back({ "hwdec", "videotoolbox-copy" });
#elif defined(Q_OS_LINUX)
            options.push_back({ "hwdec", "auto-copy" });
#else
            options.push_back({ "hwdec", "auto-safe" });
#endif
        }
        if (normalizedAudioOutput != QStringLiteral("auto")) {
            options.push_back({ "ao", normalizedAudioOutput.toUtf8() });
        } else if (android) {
            // AAudio is mpv's first choice on Android, but its clock stops
            // driving the core after a seek, which freezes the picture while
            // the file still reports itself as playing. AudioTrack is the
            // mature Android backend and restarts cleanly.
            options.push_back({ "ao", "audiotrack,opensles,null" });
        }
#if defined(SPOOL_APPLE_MOBILE)
        if (!android) {
            // AudioUnit otherwise enables MixWithOthers and defeats interruption focus.
            options.push_back({ "ao", "audiounit" });
            options.push_back({ "audio-exclusive", "yes" });
        }
#endif
    }

    const MpvOption applicationOptions[] = {
        { "osd-bar", "no" },
        { "osd-duration", "0" },
        { "load-stats-overlay", "yes" },
        { "audio-file-auto", "no" },
        { "input-default-bindings", "no" },
        { "input-vo-keyboard", "no" },
        { "keep-open", "no" },
        { "idle", "yes" },
    };
    options.insert(options.end(), std::begin(applicationOptions), std::end(applicationOptions));
    if (!webOS) {
        const MpvOption desktopScriptOptions[] = {
            { "osc", "no" },
            { "load-console", "no" },
            { "load-select", "no" },
            { "load-positioning", "no" },
            { "load-commands", "no" },
            { "load-context-menu", "no" },
        };
        options.insert(options.end(), std::begin(desktopScriptOptions), std::end(desktopScriptOptions));
    }
    return options;
}

QByteArray MpvOptionProfile::renderQualityName(RenderQuality quality)
{
    switch (quality) {
    case RenderQuality::Maximum:
        return QByteArrayLiteral("maximum");
    case RenderQuality::High:
        return QByteArrayLiteral("high");
    case RenderQuality::Balanced:
        return QByteArrayLiteral("balanced");
    case RenderQuality::Fast:
        return QByteArrayLiteral("fast");
    }
    return QByteArrayLiteral("balanced");
}

MpvOptionProfile::RenderQuality MpvOptionProfile::renderQualityFromName(const QString& name)
{
    const QString normalized = name.trimmed().toLower();
    if (normalized == QStringLiteral("maximum"))
        return RenderQuality::Maximum;
    if (normalized == QStringLiteral("high"))
        return RenderQuality::High;
    if (normalized == QStringLiteral("fast"))
        return RenderQuality::Fast;
    return RenderQuality::Balanced;
}

// The four rungs differ in the three things that actually cost a frame:
// how many taps the scalers take, whether the picture is resampled in linear
// light, and whether the tone curve is fitted to measured peaks. Everything
// else follows from those.
std::vector<MpvOption> MpvOptionProfile::renderQualityOptions(RenderQuality quality)
{
    switch (quality) {
    case RenderQuality::Maximum:
        return {
            { "scale", "ewa_lanczossharp" },
            { "cscale", "ewa_lanczossharp" },
            { "dscale", "mitchell" },
            { "correct-downscaling", "yes" },
            { "linear-downscaling", "yes" },
            { "sigmoid-upscaling", "yes" },
            { "deband", "yes" },
            { "dither-depth", "auto" },
            { "tone-mapping", "bt.2446a" },
            { "hdr-compute-peak", "yes" },
        };
    case RenderQuality::High:
        return {
            { "scale", "lanczos" },
            { "cscale", "lanczos" },
            { "dscale", "mitchell" },
            { "correct-downscaling", "yes" },
            { "linear-downscaling", "yes" },
            { "sigmoid-upscaling", "yes" },
            { "deband", "no" },
            { "dither-depth", "auto" },
            { "tone-mapping", "auto" },
            { "hdr-compute-peak", "yes" },
        };
    case RenderQuality::Balanced:
        return {
            { "scale", "spline36" },
            { "cscale", "bilinear" },
            { "dscale", "bilinear" },
            { "correct-downscaling", "no" },
            { "linear-downscaling", "no" },
            { "sigmoid-upscaling", "no" },
            { "deband", "no" },
            { "interpolation", "no" },
            { "dither-depth", "auto" },
            { "tone-mapping", "auto" },
            { "hdr-compute-peak", "no" },
        };
    case RenderQuality::Fast:
        // Deliberately the same shape as the webOS software-decode profile:
        // nothing per-pixel beyond a bilinear tap.
        return {
            { "scale", "bilinear" },
            { "cscale", "bilinear" },
            { "dscale", "bilinear" },
            { "correct-downscaling", "no" },
            { "linear-downscaling", "no" },
            { "sigmoid-upscaling", "no" },
            { "deband", "no" },
            { "interpolation", "no" },
            { "dither-depth", "no" },
            { "tone-mapping", "hable" },
            { "hdr-compute-peak", "no" },
        };
    }
    return {};
}

SubtitleTextStyle MpvOptionProfile::subtitleTextStyle(const SubtitlePreferences& prefs, bool hdrPlayback)
{
    const auto shadow = subtitleShadowOptions(prefs.dropShadow);
    const QByteArray background = subtitleBackgroundColor(prefs);
    const bool box = background != QByteArrayLiteral("#00000000");
    return {
        .fontFamily = subtitleFontFamily(prefs.font),
        .textColor = hdrPlayback ? scaledSubtitleColor(prefs.textColor, prefs.hdrBrightnessPercent)
                                 : mpvArgbColor(prefs.textColor, QByteArrayLiteral("#FFFFFFFF")),
        .outlineColor = mpvArgbColor(prefs.outlineColor, QByteArrayLiteral("#FF000000")),
        .backColor = box ? background : shadow.color,
        .outlineSize = shadow.outlineSize * qBound(0, prefs.outlineSizePercent, 200) / 100.0,
        // In background-box mode the shadow offset is used as box padding.
        .shadowOffset = box ? 4 : shadow.offset,
        .scalePercent = qBound(50, prefs.scalePercent, 200),
        .verticalPosition = qBound(0, prefs.verticalPosition, 100),
        .textMargin = qBound(0, prefs.textMargin, 80),
        .backgroundBox = box,
    };
}

std::vector<MpvOption> MpvOptionProfile::pictureOptions(const QString& mode)
{
    const bool forced
        = mode == QLatin1String("4:3") || mode == QLatin1String("16:9") || mode == QLatin1String("2.35:1");
    if (!forced && mode != QLatin1String("fit") && mode != QLatin1String("fill") && mode != QLatin1String("stretch"))
        return {};
    return { { "keepaspect", mode == QLatin1String("stretch") ? "no" : "yes" },
        { "panscan", mode == QLatin1String("fill") ? "1" : "0" },
        { "video-aspect-override", forced ? mode.toLatin1() : QByteArrayLiteral("no") } };
}

bool MpvOptionProfile::choosesMarkedSubtitles(const SubtitlePreferences& preferences)
{
    return preferences.mode.isEmpty() || preferences.mode == QLatin1String("Default");
}

SubtitleViewport::SubtitleViewport(
    int width, int height, int bottomClearance, double aspect, int panelWidth, QSize backButton, const QRectF& popup)
{
    if (width <= 0 || height <= 0)
        return;
    // No larger than in a 16:9 window of this width, but at least 18 dp.
    const double tallest = qMax(width * 9.0 / 16.0, 18.0 * 720.0 / SubtitleTextStyle::fontSize);
    textScale = qMin(100, qRound(100.0 * tallest / height));
    if (bottomClearance > 0)
        lowestPosition = qMax(25, 100 * (height - bottomClearance) / height);
    if (!popup.isEmpty())
        menu = QRectF(100 * popup.x() / width, 100 * popup.y() / height, 100 * popup.width() / width,
            100 * popup.height() / height);
    if (aspect > 0) {
        bar = qMax(0, qFloor(500 * (1 - width / aspect / height) + 0.1)) / 10.0;
        pillar = qMax(0, qFloor(500 * (1 - height * aspect / width) + 0.1)) / 10.0;
    }
    panel = qBound(0, qCeil(100.0 * panelWidth / width), 40);
    // The text stays in the middle of the picture, so it gives up as much on the
    // left. 42 letters, a full line of subtitles, fill 65% of a 16:9 picture.
    lineWidth *= 16.0 * height / (9.0 * width);
    textScale = qMin(textScale, qRound((100 - 2 * panel) / 0.65));
    back = { qCeil(1000.0 * backButton.width() / width) / 10.0, 100.0 * backButton.height() / height };
}

std::vector<MpvOption> MpvOptionProfile::subtitleLayout(
    const SubtitlePreferences& prefs, bool hdrPlayback, const SubtitleViewport& viewport)
{
    const bool dual = viewport.dual;
    const bool overrideGeometry = prefs.alwaysOverridePositionAndSize;
    QByteArray assOverride = "no";
    if (prefs.styling == QLatin1String("Strip"))
        assOverride = "strip";
    else if (prefs.styling.compare(QLatin1String("Custom"), Qt::CaseInsensitive) == 0)
        assOverride = "force";
    else if (prefs.styling == QLatin1String("Scale") || overrideGeometry)
        assOverride = "scale";
    const auto style = subtitleTextStyle(prefs, hdrPlayback);
    const int chosen = dual ? qMax(75, style.verticalPosition) : style.verticalPosition;
    const int lowest = dual && !viewport.aboveMenu ? qMax(31, viewport.lowestPosition) : viewport.lowestPosition;
    const int usual = SubtitlePreferences().verticalPosition;
    const double bar = viewport.bar;
    const double room = lowest - bar;
    const double full = 100 - style.textMargin * style.scalePercent / 720.0;
    const double largest = SubtitleTextStyle::fontSize * style.scalePercent / 720.0;
    double line = largest * viewport.textScale / 100;
    bool useBars = prefs.allowSubtitlesInBlackBars;
    // Each of two in its own bar, if that holds two lines.
    const bool apart = dual && useBars && !viewport.aboveMenu && bar >= 2.08 * line;
    if (viewport.aboveMenu) {
        // Three lines of each above it, and the picture's edge between two lines.
        line = qMin(line, (useBars ? lowest : qMax(1.0, room)) / (dual ? 6.1 : 3.1));
        if (useBars && room > 0)
            line = qMin(line, room / qCeil(room / line - 0.1));
    } else if (apart) {
        // mpv pushes three lines down from the window's top. The bar holds them
        // whole or ends after the second, whichever changes the size less.
        line = qMin(line, qMax(3.0, room / 3.1));
        if (bar < 3.08 * line)
            line = bar / (bar < 2.5 * line ? 2.08 : 3.08);
    } else if (dual) {
        // Three lines of one and two of the other above the controls.
        line = qMin(line, qMax(3.0, (qMin(double(lowest), 100 - bar) - bar) / 5.3));
    }
    const double size = qFloor(1000 * line / largest + 0.001) / 10.0;
    line = largest * size / 100;
    // Scale libass text geometry rather than sub-scale so PGS image subtitles
    // keep their picture-relative size while viewer scale still multiplies text.
    const auto scaled = [&](double value) { return QByteArray::number(value * size / 100); };
    const auto onPicture = [&](double at) { return 100 * (full * at / 100 - bar) / qMax(1.0, full - 2 * bar); };
    const double end = viewport.aboveMenu && !useBars ? onPicture(lowest) : lowest;
    double verticalPosition = qMin(double(chosen), end);
    double secondaryPosition = apart ? 100 * (bar - 0.1 * line) / full : 15;
    if (viewport.aboveMenu)
        secondaryPosition = end - 305 * line / qMax(1.0, full - (useBars ? 0 : 2 * bar));
    if (bar > 0 && !viewport.aboveMenu) {
        // Three lines stand whole in the bar, or else two, right at the picture,
        // or all whole on it. All in percent of the height, as sub-pos is.
        const auto below = [&](int count) { return 100 - bar + count * line; };
        const auto inBar = [&](int count) { return qCeil(1000 * below(count) / full) / 10.0; };
        const int lines = bar >= 3.05 * line && lowest >= below(3) && chosen >= qMin(inBar(3), double(usual)) ? 3 : 2;
        // What the viewer moved further up stays there, in the bar above too.
        const bool moved = chosen < qMin(inBar(lines), double(usual));
        if ((dual ? apart : useBars && bar >= 2.2 * line) && (moved ? chosen <= bar : lowest >= below(lines))) {
            verticalPosition = moved ? verticalPosition : inBar(lines);
        } else {
            const int rest = useBars ? qBound(0, qFloor(onPicture(chosen)), qMax(usual, chosen)) : chosen;
            verticalPosition = qMin(rest, qBound(25, qFloor(onPicture(lowest)), 100));
            if (apart)
                verticalPosition = 100 * bar / full + verticalPosition * (1 - 2 * bar / full);
            useBars = apart;
        }
    }
    const double top = useBars ? 0 : bar;
    double secondaryScale = style.scalePercent / 100.0;
    const double halfWidth = qMin(50.0 - viewport.panel, viewport.lineWidth * size / 100 * style.scalePercent / 200);
    if (!viewport.menu.isEmpty() && !viewport.aboveMenu && viewport.menu.right() > 50 - halfWidth
        && viewport.menu.left() < 50 + halfWidth) {
        // Start with the layout the viewer was reading, including the bars.
        // sub-pos measures the bottom of the block, in picture or window units.
        const double span = qMax(1.0, full - 2 * top);
        const double bottom = top + verticalPosition * span / 100;
        const double rows = 2 * line;
        const double above = viewport.menu.top();
        const double below = viewport.menu.bottom() + rows;
        if (qMax(bottom, top + rows) > above && bottom < below) {
            // Prefer a small step down over crossing the entire menu.
            if (below <= qMin(double(lowest), top + span) && below - bottom < bottom - above) {
                verticalPosition = qCeil(1000 * (below - top) / span) / 10.0;
            } else {
                auto lifted = viewport;
                lifted.aboveMenu = true;
                lifted.lowestPosition = qMax(5, qFloor(above));
                return subtitleLayout(prefs, hdrPlayback, lifted);
            }
        }
        // A short dropdown may cover only the upper language. Leave the
        // lower one at its own size and fit the translation independently.
        const double translation = top + secondaryPosition * span / 100;
        if (dual && qMax(translation, top + rows) > above && translation < below) {
            // Cross the menu only if even one full line cannot stay above it.
            if (above < top + line && below + rows <= bottom) {
                secondaryPosition = qCeil(1000 * (below - top) / span) / 10.0;
            } else {
                const double available = qMax(0.0, above - top);
                secondaryPosition = 100 * available / span;
                secondaryScale = qMax(0.1, qFloor(100 * secondaryScale * qMin(1.0, available / rows)) / 100.0);
            }
        }
    }
    // Where three lines of the second one would meet Back, they stay beside it.
    const double second = qMax(top, top + secondaryPosition * (full - 2 * top) / 100 - 3 * line);
    const double clear
        = qMax(double(viewport.panel), dual && viewport.back.height() > second ? viewport.back.width() : 0.0);
    const double margin = 100 * (clear - (useBars ? 0 : viewport.pillar)) / qMax(1.0, 100 - 2 * viewport.pillar);

    const auto tenths = [](double at) { return QByteArray::number(qFloor(qMax(0.0, 10 * at) + 0.001) / 10.0); };
    std::vector<MpvOption> options {
        // With two languages, authored ASS positioning and image signs can occupy
        // the opposite edge. Reserve the top for the translation until it is off.
        { "sub-ass-override", dual ? QByteArrayLiteral("strip") : assOverride },
        { "sub-use-margins", mpvBool(useBars) },
        // Styled dialogue knows only the window's end, far below the picture.
        { "sub-ass-force-margins", mpvBool(useBars && bar <= 0) },
        { "sub-font-size", scaled(SubtitleTextStyle::fontSize) },
        // mpv sizes styled ASS by the window or by the picture, nothing between.
        // Near 16:9 the window is the closer of the two.
        { "sub-ass-scale-with-window", mpvBool(viewport.textScale >= 80 || viewport.panel > 0) },
        { "sub-pos", tenths(verticalPosition) },
        // Counted in 960ths of the picture's width; 19 is mpv's own.
        { "sub-margin-x", QByteArray::number(qMax(19, qCeil(9.6 * margin))) },
        { "sub-outline-size", scaled(style.outlineSize) },
        { "sub-shadow-offset", scaled(style.shadowOffset) },
        { "sub-image-position",
            dual || overrideGeometry ? QByteArrayLiteral("all") : QByteArrayLiteral("bottom-block") },
    };
    if (dual) {
        options.push_back({ "secondary-sub-ass-override", "strip" });
        options.push_back({ "secondary-sub-pos", tenths(secondaryPosition) });
        options.push_back({ "secondary-sub-scale", QByteArray::number(secondaryScale, 'f', 2) });
    }
    return options;
}

bool MpvOptionProfile::supportsBitmapRelease()
{
#ifdef SPOOL_WEBOS
    // The package carries the mpv it was built with. Asking would load libmpv
    // on the GUI thread, before the player has prepared it in the background.
    return SPOOL_MPV_SUB_SDF_RELEASE;
#else
    // Settings can open before the first player exists. Probe once without
    // initializing playback or reading the user's mpv configuration.
    static const bool supported = [] {
        mpv_handle *handle = mpv_create();
        if (!handle)
            return false;
        const int result = mpv_set_option_string(handle, "sub-sdf-release", "no");
        mpv_terminate_destroy(handle);
        return result >= 0;
    }();
    return supported;
#endif
}

std::vector<MpvOption> MpvOptionProfile::subtitleOptions(
    const SubtitlePreferences& prefs, bool subtitlesEnabled, bool hdrPlayback, bool dual, SubtitleViewport viewport)
{
    viewport.dual = dual;
    const QString subtitleMode = prefs.mode.isEmpty() ? QStringLiteral("Default") : prefs.mode;
    const bool noSubtitles = subtitleMode == QStringLiteral("None");
    const bool onlyForced = subtitleMode == QStringLiteral("OnlyForced");
    const bool alwaysPlay = subtitleMode == QStringLiteral("Always");
    const bool smart = subtitleMode == QStringLiteral("Smart");
    const bool byMarks = choosesMarkedSubtitles(prefs);
    const auto languages = [](const QString& language) {
        // mpv equates no with nor, but keeps both written standards separate.
        const auto code = language.trimmed().toUtf8();
        return code == "nob" || code == "nno" || code == "nb" || code == "nn" ? code + ",nor" : code;
    };
    const QString audioLanguage = prefs.audioLanguage.trimmed();
    const bool smartAudio = prefs.audioMode == QStringLiteral("Smart") && !audioLanguage.isEmpty();
    const auto style = subtitleTextStyle(prefs, hdrPlayback);
    const int bitmapSharpness = qBound(0, prefs.bitmapSharpnessPercent, 100);
    const QByteArray bitmapSoftness = QByteArray::number(1.4 - bitmapSharpness * 0.0065, 'f', 2);
    const bool recolorImages = prefs.recolorImageSubtitles;
    const QByteArray disabledColor = QByteArrayLiteral("#00000000");
    std::vector<MpvOption> options {
        { "sid", !subtitlesEnabled || noSubtitles ? QByteArrayLiteral("no") : QByteArrayLiteral("auto") },
        // mpv would also show an unmarked track in this language. Spool picks among the marked ones itself.
        { "slang", byMarks ? QByteArray() : languages(prefs.language) },
        { "alang", smartAudio ? languages(audioLanguage) : QByteArray() },
        { "sub-auto", "fuzzy" },
        { "sub-visibility", mpvBool(!noSubtitles) },
        { "sub-forced-events-only", mpvBool(onlyForced) },
        // Who understands the sound still needs its forced track.
        { "subs-with-matching-audio", smart ? QByteArrayLiteral("forced") : mpvBool(!noSubtitles) },
        { "subs-fallback", byMarks ? QByteArrayLiteral("default") : mpvBool(alwaysPlay) },
        { "subs-fallback-forced", "yes" },
        { "sub-ass", "yes" },
        { "sub-ass-override-colors", mpvBool(prefs.overrideTextColor) },
        { "sub-scale-signs", mpvBool(prefs.alwaysOverridePositionAndSize) },
        { "sub-font", style.fontFamily },
        { "sub-scale-by-window", "yes" },
        { "sub-scale-with-window", "yes" },
        { "sub-scale", QByteArray::number(style.scalePercent / 100.0, 'f', 2) },
        { "sub-gauss", "0.0" },
        { "sub-sdf-softness", bitmapSoftness },
        { "sub-sdf-shadow", mpvBool(prefs.bitmapShadowEnabled) },
        { "sub-sdf-shadow-core-sigma", QByteArray::number(qBound(1, prefs.bitmapShadowCoreSize, 4)) },
        { "sub-sdf-shadow-core-grow", QByteArray::number(qBound(0, prefs.bitmapShadowCoreGrow, 4)) },
        { "sub-sdf-shadow-core-opacity",
            QByteArray::number(qBound(0, prefs.bitmapShadowCoreOpacityPercent, 100) / 100.0, 'f', 2) },
        { "sub-sdf-shadow-spread", mpvBool(prefs.bitmapShadowSpreadEnabled) },
        { "sub-sdf-shadow-spread-sigma", QByteArray::number(qBound(1, prefs.bitmapShadowSpreadSize, 16)) },
        { "sub-sdf-shadow-spread-grow", QByteArray::number(qBound(0, prefs.bitmapShadowSpreadGrow, 8)) },
        { "sub-sdf-shadow-spread-x", QByteArray::number(qBound(-16, prefs.bitmapShadowSpreadX, 16)) },
        { "sub-sdf-shadow-spread-y", QByteArray::number(qBound(-16, prefs.bitmapShadowSpreadY, 16)) },
        { "sub-sdf-shadow-spread-opacity",
            QByteArray::number(qBound(0, prefs.bitmapShadowSpreadOpacityPercent, 100) / 100.0, 'f', 2) },
        { "sub-sdf-shadow-dither", mpvBool(prefs.bitmapShadowDither) },
        { "sub-bold", mpvBool(prefs.textWeight == QStringLiteral("bold")) },
        { "sub-italic", mpvBool(prefs.textItalic) },
        // A zero default aligns the text baseline with the bitmap ink box.
        { "sub-margin-y", QByteArray::number(style.textMargin) },
        { "sub-color", style.textColor },
        { "sub-outline-color", style.outlineColor },
        { "sub-border-style", style.backgroundBox ? "background-box" : "outline-and-shadow" },
        { "sub-back-color", style.backColor },
        { "sub-image-color", recolorImages ? style.textColor : disabledColor },
        { "sub-image-color-mode", "replace" },
        { "sub-image-outline-color", recolorImages ? QByteArrayLiteral("#FF000000") : disabledColor },
    };
    if (supportsBitmapRelease())
        options.push_back({ "sub-sdf-release", mpvBool(prefs.releaseBitmapMemory) });
    const auto layout = subtitleLayout(prefs, hdrPlayback, viewport);
    options.insert(options.end(), layout.begin(), layout.end());
    return options;
}

} // namespace Spool
