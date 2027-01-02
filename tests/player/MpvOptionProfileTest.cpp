#include "player/MpvOptionProfile.h"
#include "player/AndroidVideoPolicy.h"
#include "player/MpvPath.h"
#include "player/MpvTransport.h"
#include "player/PlaybackTrackParser.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QUrl>
#include <QtEndian>
#include <cmath>

#include <clocale>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <set>

extern "C" {
#include <mpv/client.h>
}
using namespace Spool;

namespace {

QByteArray valueFor(const std::vector<MpvOption>& options, const QByteArray& name)
{
    for (const MpvOption& option : options) {
        if (option.name == name)
            return option.value;
    }
    return {};
}
qsizetype indexOf(const std::vector<MpvOption>& options, const QByteArray& name)
{
    for (qsizetype index = 0; index < static_cast<qsizetype>(options.size()); ++index) {
        if (options.at(static_cast<size_t>(index)).name == name)
            return index;
    }
    return -1;
}
std::vector<MpvOption> profileOptions(const MpvConfigPolicy& policy, MpvOptionProfile::Platform platform,
    const QString& audioOutputMode, const QByteArray& logPath,
    const QByteArray& demuxerMaxBytes = QByteArrayLiteral("64M"),
    const QByteArray& demuxerMaxBackBytes = QByteArrayLiteral("32M"), int parallelRequests = 1,
    bool embeddedVideo = false, const QByteArray& shaderCachePath = QByteArrayLiteral("/tmp/mpv-shaders"))
{
    std::vector<MpvOption> options = MpvOptionProfile::preInitializeOptions(policy);
    MpvOptionProfile::StreamingOptions streaming;
    streaming.maxRequests = parallelRequests;
    std::vector<MpvOption> applicationOptions = MpvOptionProfile::applicationOptions(platform, true, audioOutputMode,
        logPath, streaming, demuxerMaxBytes, demuxerMaxBackBytes, embeddedVideo, shaderCachePath);
    options.insert(options.end(), applicationOptions.cbegin(), applicationOptions.cend());
    return options;
}

using SpoolTests::require;

const mpv_node *field(const mpv_node& node, const char *key)
{
    if (node.format == MPV_FORMAT_NODE_MAP) {
        for (int i = 0; i < node.u.list->num; ++i) {
            if (QByteArrayView(node.u.list->keys[i]) == key)
                return &node.u.list->values[i];
        }
    }
    return nullptr;
}

void transportSamples()
{
    PlaybackSession film;
    film.openingBitrate = 60'000'000;
    film.deliverySizeBytes = 903'750'000;
    const QVariantMap sample { { "source", 2 }, { "requests", 1 }, { "http-version", 11 },
        { "range-bytes", 512 * 1024 }, { "ordered-bytes-per-second", 10'000'000 }, { "samples", 1 },
        { "demand-bps", 60'000'000 }, { "updated-at-ms", 1 }, { "winner", 0 } };
    auto measured = sample;
    measured["path-rtt-ms"] = 142.5;
    auto winner = sample;
    winner["requests"] = 2;
    winner["winner"] = 1;
    const QVariantList samples { measured, sample, winner };
    const auto inspect = [](mpv_handle *, uint64_t, const char *name, mpv_format format, void *data) {
        require(
            QByteArrayView(name) == "curl-transport-control" && format == MPV_FORMAT_NODE, "send transport control");
        const auto& config = *static_cast<mpv_node *>(data);
        const auto *rate = field(config, "delivery-bitrate");
        require(rate && rate->format == MPV_FORMAT_DOUBLE && rate->u.double_ == 60'000'000
                && !field(config, "direct-file") && !field(config, "delivery-size-bytes")
                && !field(config, "delivery-duration-seconds"),
            "a catalogue estimate reaches mpv only as opening demand");
        const auto *rows = field(config, "transport-samples");
        require(rows && rows->format == MPV_FORMAT_NODE_ARRAY && rows->u.list->num == 2,
            "send a delay without a winner and a winner without a delay");
        const auto *delay = field(rows->u.list->values[0], "path-rtt-ms");
        require(delay && delay->format == MPV_FORMAT_DOUBLE && delay->u.double_ == 142.5,
            "mpv receives the fractional round trip of a nonwinning sample");
        const auto *selected = field(rows->u.list->values[1], "winner");
        require(selected && selected->format == MPV_FORMAT_INT64 && selected->u.int64 == 1,
            "the other sample is the winning profile");
        return 0;
    };
    require(MpvTransport::configure(nullptr, film, {}, {}, samples, 1, 1, inspect) == 0, "write transport settings");
}

void subtitleTextStyleOptions()
{
    SubtitlePreferences prefs;
    prefs.font = QStringLiteral("system:Example Font");
    prefs.textWeight = QStringLiteral("bold");
    prefs.textItalic = true;
    prefs.outlineColor = QStringLiteral("#172439");
    prefs.outlineSizePercent = 150;
    prefs.textBackground = QStringLiteral("custom");
    prefs.backgroundColor = QStringLiteral("#3a2354");
    prefs.backgroundOpacityPercent = 40;
    prefs.textMargin = 24;
    prefs.styling = QStringLiteral("Scale");
    const auto options = MpvOptionProfile::subtitleOptions(prefs, true);
    require(valueFor(options, "sub-ass-override") == "scale" && valueFor(options, "sub-scale-signs") == "no",
        "explicit scale mode should respect authored signs");
    require(valueFor(options, "sub-font") == "Example Font" && valueFor(options, "sub-bold") == "yes"
            && valueFor(options, "sub-italic") == "yes",
        "configured font attributes must reach mpv");
    require(valueFor(options, "sub-outline-color") == "#FF172439" && valueFor(options, "sub-outline-size") == "5.25",
        "outline color and thickness must reach mpv");
    require(valueFor(options, "sub-border-style") == "background-box"
            && valueFor(options, "sub-back-color") == "#663A2354" && valueFor(options, "sub-shadow-offset") == "4",
        "custom background must enable a padded box with the selected color and opacity");
    require(valueFor(options, "sub-margin-y") == "24", "custom text margin must reach mpv");
    require(indexOf(options, "sub-shadow-color") < 0, "shadow alias must not overwrite the background");

    prefs.styling = QStringLiteral("Strip");
    prefs.alwaysOverridePositionAndSize = true;
    prefs.outlineColor = QStringLiteral("#１２３４５６");
    prefs.outlineSizePercent = 1000;
    prefs.backgroundColor = QStringLiteral("invalid");
    prefs.backgroundOpacityPercent = 1000;
    prefs.textMargin = -1;
    prefs.verticalPosition = 200;
    prefs.scalePercent = 25;
    const auto clamped = MpvOptionProfile::subtitleOptions(prefs, true);
    require(valueFor(clamped, "sub-ass-override") == "strip", "strip must take precedence over geometry override");
    require(valueFor(clamped, "sub-outline-size") == "7" && valueFor(clamped, "sub-outline-color") == "#FF000000"
            && valueFor(clamped, "sub-back-color") == "#FF000000" && valueFor(clamped, "sub-margin-y") == "0"
            && valueFor(clamped, "sub-pos") == "100" && valueFor(clamped, "sub-scale") == "0.50",
        "direct preference input must be clamped or sanitized");
    prefs.backgroundOpacityPercent = 0;
    prefs.dropShadow = QStringLiteral("depressed");
    const auto shadow = MpvOptionProfile::subtitleOptions(prefs, true);
    require(valueFor(shadow, "sub-border-style") == "outline-and-shadow"
            && valueFor(shadow, "sub-back-color") == "#A0000000" && valueFor(shadow, "sub-shadow-offset") == "-1",
        "zero opacity should remove the box and restore the selected shadow");

    mpv_handle *handle = mpv_create();
    require(handle && mpv_set_option_string(handle, "config", "no") >= 0
            && mpv_set_option_string(handle, "terminal", "no") >= 0 && mpv_set_option_string(handle, "vo", "null") >= 0
            && mpv_set_option_string(handle, "ao", "null") >= 0,
        "subtitle options need an isolated headless mpv handle");
    const bool releaseSupported = mpv_set_option_string(handle, "sub-sdf-release", "no") >= 0;
#ifdef SPOOL_MPV_SUB_SDF_RELEASE
    require(bool(SPOOL_MPV_SUB_SDF_RELEASE) == releaseSupported,
        "webOS bitmap release support must match the pinned player");
#endif
    require((indexOf(options, "sub-sdf-release") >= 0) == releaseSupported,
        "only send bitmap release to players that support it");
    if (releaseSupported) {
        prefs.releaseBitmapMemory = true;
        require(valueFor(options, "sub-sdf-release") == "no"
                && valueFor(MpvOptionProfile::subtitleOptions(prefs, true), "sub-sdf-release") == "yes",
            "bitmap release should follow the setting");
    }
    const char *styledOptions[] { "sub-font", "sub-bold", "sub-italic", "sub-outline-size", "sub-outline-color",
        "sub-border-style", "sub-back-color", "sub-ass-override", "sub-shadow-offset", "sub-margin-y", "sub-pos",
        "sub-scale" };
    for (const char *name : styledOptions)
        require(mpv_set_option_string(handle, name, valueFor(options, name).constData()) >= 0, name);
    require(mpv_initialize(handle) >= 0, "mpv initializes with a custom text style");
    for (const char *name : styledOptions) {
        require(mpv_set_property_string(handle, name, valueFor(shadow, name).constData()) >= 0, name);
    }
    mpv_terminate_destroy(handle);
}

// Replace the fixture's Vorbis comment block, keeping the encoded samples.
QByteArray taggedFlac(const QByteArray& gain, const QByteArray& peak)
{
    QFile fixture(SpoolTests::fixturePath("tests/media/fixtures/audio.flac"));
    require(fixture.open(QIODevice::ReadOnly), "open FLAC tone");
    auto data = fixture.readAll();
    const auto appendInt = [](QByteArray& bytes, quint32 value) {
        value = qToLittleEndian(value);
        bytes.append(reinterpret_cast<const char *>(&value), 4);
    };
    QByteArray comment;
    appendInt(comment, 0);
    appendInt(comment, 2);
    for (const auto& tag : { "REPLAYGAIN_TRACK_GAIN=" + gain + " dB", "REPLAYGAIN_TRACK_PEAK=" + peak }) {
        appendInt(comment, tag.size());
        comment += tag;
    }
    const int offset = 4 + 4 + 34; // fLaC and STREAMINFO
    require(data.at(offset) == 4, "Vorbis comments follow STREAMINFO");
    const auto oldSize = qFromBigEndian<quint32>(data.constData() + offset) & 0xffffff;
    qToBigEndian<quint32>((4u << 24) | comment.size(), data.data() + offset);
    data.replace(offset + 4, oldSize, comment);
    return data;
}

QByteArray captureTaggedQueue(const QByteArrayList& gains, bool guarded)
{
    QTemporaryDir directory;
    const auto output = directory.filePath("queue.pcm").toUtf8();
    auto *handle = mpv_create();
    require(handle, "create tagged PCM player");
    // Slow the tone down 16-fold so it outlasts both the PCM queue and a
    // pending write (65536 frames each). Otherwise even its start can be
    // waiting for output when mpv loads the next tag.
    for (const auto& option :
        std::vector<MpvOption> { { "config", "no" }, { "vo", "null" }, { "ao", "pcm" }, { "ao-pcm-file", output },
            { "ao-pcm-waveheader", "no" }, { "audio-format", "float" }, { "gapless-audio", "yes" },
            { "audio-channels", "stereo" }, { "speed", "0.0625" }, { "audio-pitch-correction", "no" } })
        require(mpv_set_option_string(handle, option.name.constData(), option.value.constData()) >= 0,
            option.name.constData());
    require(mpv_initialize(handle) >= 0, "initialize tagged PCM player");
    if (guarded)
        require(mpv_hook_add(handle, 0, "on_loaded", 0) >= 0, "register selected-tag guard");
    const auto options = guarded ? MpvOptionProfile::levelling(true, true, false, {}).options()
                                 : QByteArray("replaygain=track,volume-gain=0");
    int index = 0;
    for (const auto& gain : gains) {
        const auto path = directory.filePath(QString::number(index++) + ".flac").toUtf8();
        QFile file(QString::fromUtf8(path));
        const auto data = taggedFlac(gain, gain == "60" ? "0.00001" : "0.5");
        require(file.open(QIODevice::WriteOnly) && file.write(data) == data.size(), "write tagged FLAC");
        file.close();
        const char *load[] = { "loadfile", path.constData(), "append", "-1", options.constData(), nullptr };
        require(mpv_command(handle, load) >= 0, "append tagged FLAC");
    }
    const char *play[] = { "playlist-play-index", "0", nullptr };
    require(mpv_command(handle, play) >= 0, "play tagged FLAC queue");
    QDeadlineTimer limit(10000);
    int ended = 0;
    while (!limit.hasExpired() && ended < gains.size()) {
        auto *event = mpv_wait_event(handle, 0.1);
        if (event->event_id == MPV_EVENT_HOOK) {
            const auto id = static_cast<mpv_event_hook *>(event->data)->id;
            MpvOptionProfile::guardReplayGain(handle);
            require(mpv_hook_continue(handle, id) >= 0, "continue tagged entry");
        }
        if (event->event_id == MPV_EVENT_END_FILE) {
            require(static_cast<mpv_event_end_file *>(event->data)->reason == MPV_END_FILE_REASON_EOF, "FLAC EOF");
            ++ended;
        }
    }
    mpv_terminate_destroy(handle);
    QFile capture(QString::fromUtf8(output));
    require(ended == gains.size() && capture.open(QIODevice::ReadOnly), "read tagged PCM output");
    const auto pcm = capture.readAll();
    require(pcm.size() == gains.size() * 9600 * 16 * 2 * 4, "all tagged stereo float samples recorded");
    return pcm;
}

void taggedQueueLevels()
{
    const auto single = captureTaggedQueue({ "-6" }, false);
    require(single == captureTaggedQueue({ "-6" }, true), "ordinary tag matches native mpv from the first sample");
    const auto second = captureTaggedQueue({ "-3" }, false);
    require(single != second, "ordinary tags give distinct gains");
    for (bool guarded : { false, true }) {
        const auto pcm = captureTaggedQueue({ "-6", "-3" }, guarded);
        require(pcm.endsWith(second), "the second tag applies throughout the second file");
        // mpv applies the new gain to frames still queued for output. The
        // switch can fall at a different frame in each recording.
        constexpr int frame = 2 * sizeof(float);
        qsizetype offset = 0;
        while (offset < single.size()
            && QByteArrayView(pcm).sliced(offset, frame) == QByteArrayView(single).sliced(offset, frame))
            offset += frame;
        require(QByteArrayView(single).first(offset) != QByteArrayView(second).first(offset),
            "the first file starts at its own gain");
        require(QByteArrayView(pcm).sliced(offset, single.size() - offset) == QByteArrayView(second).sliced(offset),
            "queued frames switch at most once to the second gain");
    }
    const auto unity = captureTaggedQueue({ "0" }, false);
    const auto boosted = captureTaggedQueue({ "60" }, true);
    require(single != unity, "the normal tag really changes the output");
    require(captureTaggedQueue({ "-6", "60" }, true).endsWith(boosted), "guard the next gapless entry");
    require(captureTaggedQueue({ "60", "-6" }, true).endsWith(single), "restore native gain after a bad tag");
    double peak = 0, boostedPeak = 0;
    for (qsizetype i = 0; i < unity.size(); i += 4) {
        peak = std::max(peak, std::abs(double(qFromLittleEndian<float>(unity.constData() + i))));
        const auto sample = qFromLittleEndian<float>(boosted.constData() + i);
        require(std::isfinite(sample), "finite guarded PCM");
        boostedPeak = std::max(boostedPeak, std::abs(double(sample)));
    }
    require(peak > 0 && std::abs(20 * std::log10(boostedPeak / peak) - 12) < 0.01, "bad tag limited to 12 dB");
}

void queuedToneLevels(bool enabled)
{
    QTemporaryDir directory;
    require(directory.isValid(), "PCM output directory");
    const auto output = directory.filePath("queue.pcm").toUtf8();
    auto *handle = mpv_create();
    require(handle, "create PCM player");
    for (const auto& option : std::vector<MpvOption> { { "config", "no" }, { "vo", "null" }, { "ao", "pcm" },
             { "ao-pcm-file", output }, { "ao-pcm-waveheader", "no" }, { "audio-format", "s16" },
             { "demuxer", "rawaudio" }, { "demuxer-rawaudio-rate", "48000" }, { "gapless-audio", "yes" } })
        require(mpv_set_option_string(handle, option.name.constData(), option.value.constData()) >= 0,
            option.name.constData());
    require(mpv_initialize(handle) >= 0, "initialize PCM player");
    // mpv applies a gain to what it has not written yet. Its PCM output holds
    // 65536 samples in its queue and as many in a write, so a first song this
    // long has its first seconds in the file before the second can be loaded.
    constexpr int frames[] = { 5 * 48000, 48000 };
    constexpr int stride = 4;
    for (int track = 0; track < 2; ++track) {
        const auto path = directory.filePath(QString::number(track) + ".raw").toUtf8();
        QFile file(QString::fromUtf8(path));
        QByteArray samples(frames[track] * stride, Qt::Uninitialized);
        for (int i = 0; i < frames[track]; ++i) {
            const auto sample = qint16((track ? 2000 : 7962) * std::sin(2 * 3.141592653589793 * i / 48));
            for (int channel : { 0, 2 })
                qToLittleEndian(sample, samples.data() + i * stride + channel);
        }
        require(file.open(QIODevice::WriteOnly) && file.write(samples) == samples.size(), "write stereo tone");
        file.close();
        Loudness levels;
        levels.trackGainDb = track ? 0 : -12;
        const auto options = MpvOptionProfile::levelling(enabled, true, false, levels).options();
        const char *load[]
            = { "loadfile", path.constData(), "append", enabled ? "-1" : nullptr, options.constData(), nullptr };
        require(mpv_command(handle, load) >= 0, "append with entry-local gain");
    }
    const char *play[] = { "playlist-play-index", "0", nullptr };
    require(mpv_command(handle, play) >= 0, "play both tones");
    QDeadlineTimer limit(5000);
    int ended = 0;
    while (!limit.hasExpired() && ended < 2) {
        auto *event = mpv_wait_event(handle, 0.1);
        if (event->event_id == MPV_EVENT_END_FILE) {
            require(static_cast<mpv_event_end_file *>(event->data)->reason == MPV_END_FILE_REASON_EOF, "tone EOF");
            ++ended;
        }
    }
    mpv_terminate_destroy(handle);
    QFile capture(QString::fromUtf8(output));
    require(ended == 2 && capture.open(QIODevice::ReadOnly), "read PCM output");
    const auto pcm = capture.readAll();
    require(pcm.size() == (frames[0] + frames[1]) * stride, "no dropped or inserted samples");
    const auto db = [&](int offset) {
        double sum = 0;
        for (int i = offset; i < offset + 480; ++i) {
            const double value = qFromLittleEndian<qint16>(pcm.constData() + i * stride);
            sum += value * value;
        }
        return 10 * std::log10(sum / 480);
    };
    const double reference = db(frames[0] + frames[1] / 2);
    require(std::abs(db(frames[1] / 2) - reference - (enabled ? 0 : 12)) < 0.5, "12 dB apart only with levelling off");
    // Not checked yet: the end of the first song, which mpv plays at the second one's gain.
    require(std::abs(db(frames[0]) - reference) < 0.5, "the second song has its own gain from its first sample");
}

// Where mpv puts a block of lines, worked out from its options as libass does.
// Whatever the window and the film, the picture's edge must not cut a line.
void subtitlesKeepClearOfEdges()
{
    struct Window {
        int width, height, controls;
        QSize back;
    };
    const Window windows[] = { { 412, 915, 250, { 84, 90 } }, { 915, 412, 230, { 84, 80 } },
        { 842, 934, 210, { 90, 90 } }, { 1280, 800, 170, { 110, 100 } }, { 1920, 1080, 260, { 140, 130 } } };
    const auto check = [](const Window& window, double aspect, int scale, bool controls, bool allowed) {
        SubtitlePreferences prefs;
        prefs.scalePercent = scale;
        prefs.allowSubtitlesInBlackBars = allowed;
        const QSize back = controls ? window.back : QSize();
        const auto options = MpvOptionProfile::subtitleOptions(
            prefs, true, false, true, { window.width, window.height, controls ? window.controls : 0, aspect, 0, back });
        const double width = std::min(double(window.width), window.height * aspect);
        const double height = std::min(double(window.height), window.width / aspect);
        const double edge = (window.height - height) / 2;
        const bool bars = valueFor(options, "sub-use-margins") == "yes";
        const double line = valueFor(options, "sub-font-size").toDouble() * scale / 100 * window.height / 720;
        const QByteArray name = QByteArray::number(window.width) + 'x' + QByteArray::number(window.height) + " film "
            + QByteArray::number(aspect) + " size " + QByteArray::number(scale) + (controls ? " with controls" : "")
            + (allowed ? "" : " never in bars");
        require(allowed || !bars, ("bars are not allowed: " + name).constData());
        const auto bottomOf = [&](const char *option, int lines) {
            const double share = valueFor(options, option).toDouble() / 100;
            const double top = bars ? 0 : edge;
            return std::max(top + lines * line, top + share * (window.height - 2 * top));
        };
        for (const char *option : { "sub-pos", "secondary-sub-pos" }) {
            for (int lines = 1; lines <= 3; ++lines) {
                for (int row = 0; row < lines; ++row) {
                    // Letters keep off the ends of their line.
                    const double low = bottomOf(option, lines) - (row + 0.12) * line;
                    const double high = low - 0.76 * line;
                    for (const double cut : { edge, window.height - edge })
                        require(low <= cut || high >= cut || edge < 1,
                            (QByteArray(option) + " is cut by the edge: " + name).constData());
                }
            }
        }
        if (bars && edge >= 3.2 * line) {
            require(controls || bottomOf("sub-pos", 3) - 3 * line >= window.height - edge - 0.5,
                ("three lines are not clear of the picture: " + name).constData());
            const double end = bottomOf("secondary-sub-pos", 3);
            require(end <= edge + 0.5 || end - 3 * line >= edge - 0.5,
                ("three second lines are not together: " + name).constData());
        }
        const double top = bottomOf("secondary-sub-pos", 2) - 2 * line;
        const double left
            = (bars ? 0 : (window.width - width) / 2) + valueFor(options, "sub-margin-x").toDouble() / 960 * width;
        require(top + 1 >= back.height() || left + 1 >= back.width(),
            ("the second subtitle meets Back: " + name).constData());
        require(bottomOf("secondary-sub-pos", 3) <= bottomOf("sub-pos", 2) - 2 * line + 1,
            ("the two subtitles meet: " + name).constData());
    };
    for (const Window& window : windows)
        for (const double aspect : { 16.0 / 9, 1.85, 2.0, 2.35, 4.0 / 3, 9.0 / 16 })
            for (const int scale : { 50, 75, 100, 150, 200 })
                for (const bool controls : { false, true })
                    for (const bool allowed : { true, false })
                        check(window, aspect, scale, controls, allowed);

    // A bar that holds two lines has two of the upper text, with the controls as without them.
    for (const QSize& window : { QSize(1280, 800), QSize(1470, 956), QSize(1440, 900) }) {
        for (const double aspect : { 2.35, 2.39, 2.55 }) {
            const double edge = 50 * (1 - window.width() / aspect / window.height());
            const auto layout = [&](int controls, QSize back) {
                return MpvOptionProfile::subtitleOptions(
                    {}, true, false, true, { window.width(), window.height(), controls, aspect, 0, back });
            };
            const auto hidden = layout(0, {});
            const auto shown = layout(170, { 110, 100 });
            for (const auto& options : { hidden, shown }) {
                const double line = valueFor(options, "sub-font-size").toDouble() / 7.2;
                const double bottom = valueFor(options, "secondary-sub-pos").toDouble();
                const QByteArray name = QByteArray::number(window.width()) + " film " + QByteArray::number(aspect);
                require(valueFor(options, "sub-use-margins") == "yes" && bottom <= edge + 0.1 && bottom >= 1.95 * line,
                    ("two lines do not stand in the upper bar: " + name).constData());
                // A third starts at the window's top.
                require(edge >= 2.88 * line || std::abs(edge - 2 * line) <= 0.13 * line,
                    ("the picture's edge cuts the third line: " + name).constData());
            }
            for (const char *option : { "secondary-sub-pos", "sub-font-size" })
                require(valueFor(hidden, option) == valueFor(shown, option), "the controls move the upper text");
        }
    }

    const auto beside80
        = MpvOptionProfile::subtitleOptions({}, true, false, true, { 1280, 800, 170, 2.35, 0, { 80, 72 } });
    const double given = valueFor(beside80, "sub-margin-x").toDouble() * 1280 / 960;
    require(given >= 80 && given < 82.5, "a line gives way to Back no further than Back reaches");

    // A menu's top is a hard limit for one subtitle and for two, and those never meet.
    for (const int menu : { 186, 243, 270, 339, 360 }) {
        for (const double aspect : { 4.0 / 3, 16.0 / 9, 1.85, 2.0, 2.35, 2.76 }) {
            for (const int scale : { 50, 100, 200 }) {
                for (const bool dual : { false, true }) {
                    SubtitlePreferences prefs;
                    prefs.scalePercent = scale;
                    const auto options = MpvOptionProfile::subtitleOptions(
                        prefs, true, false, dual, { 1920, 1080, 1080 - menu, aspect, 0, QSize(140, 130), true });
                    const double edge = std::max(0.0, (1080 - 1920 / aspect) / 2);
                    const double origin = valueFor(options, "sub-use-margins") == "yes" ? 0 : edge;
                    const double line = valueFor(options, "sub-font-size").toDouble() * scale / 100 * 1.5;
                    const auto bottomOf = [&](const char *option) {
                        return std::max(origin + 3 * line,
                            origin + valueFor(options, option).toDouble() / 100 * (1080 - 2 * origin));
                    };
                    const QByteArray name = " above " + QByteArray::number(menu) + " film " + QByteArray::number(aspect)
                        + " size " + QByteArray::number(scale) + (dual ? " with two" : "");
                    const double bottom = bottomOf("sub-pos");
                    require(bottom <= menu + 0.5, ("the menu covers the subtitle" + name).constData());
                    require(!dual || bottomOf("secondary-sub-pos") <= bottom - 3 * line + 1,
                        ("the subtitles meet" + name).constData());
                    for (int row = 0; row < 3; ++row) {
                        const double low = bottom - (row + 0.12) * line;
                        require(edge < 1 || low <= edge || low - 0.76 * line >= edge,
                            ("the edge cuts a line" + name).constData());
                    }
                }
            }
        }
    }

    // What is styled for the picture stays on it, also where plain text finds room below.
    const auto styled = MpvOptionProfile::subtitleOptions({}, true, false, false, { 412, 915, 250, 16.0 / 9 });
    require(valueFor(styled, "sub-use-margins") == "yes" && valueFor(styled, "sub-ass-force-margins") == "no",
        "styled dialogue stays on the picture above a high bar");

    SubtitlePreferences prefs;
    const auto place = [&](int position) {
        prefs.verticalPosition = position;
        const auto options = MpvOptionProfile::subtitleOptions(prefs, true, false, false, { 1000, 1000, 0, 2 });
        const double share = valueFor(options, "sub-pos").toDouble();
        return valueFor(options, "sub-use-margins") == "yes" ? share : 25 + share / 2;
    };
    require(std::abs(place(60) - 60) < 1 && std::abs(place(20) - 20) < 1,
        "a place the viewer chose further up stays, on the picture and above it");

    // The first small bar moves nothing, and a window of one row is no division by zero.
    prefs.verticalPosition = 100;
    require(valueFor(MpvOptionProfile::subtitleOptions(prefs, true, false, false, { 1920, 1080, 0, 1.79 }), "sub-pos")
            == "100",
        "the lowest place stays the lowest");
    require(
        valueFor(MpvOptionProfile::subtitleOptions(prefs, true, false, false, { 3840, 1, 0, 9.0 / 16 }), "sub-margin-x")
            == "19",
        "nothing is left of the picture, and no margin");

    // A television's panel lies over the picture; the text keeps out from under it.
    prefs = {};
    const auto beside
        = MpvOptionProfile::subtitleOptions(prefs, true, false, false, { 1920, 1080, 260, 16.0 / 9, 480 });
    require(valueFor(beside, "sub-margin-x").toDouble() / 960 >= 0.25, "text ends where the panel begins");
    const double size = valueFor(beside, "sub-font-size").toDouble();
    require(size > 36 && size < 45, "a full line still fits, and can still be read");
    require(valueFor(MpvOptionProfile::subtitleOptions(prefs, true, false, false, { 1920, 1080, 0, 16.0 / 9 }),
                "sub-margin-x")
            == "19",
        "without a panel it has the width it always had");
}

} // namespace

void neighbouringSubtitles()
{
    const auto check = [](const QString& name, const QString& neighbour, const QStringList& files,
                           const QStringList& expected) {
        QTemporaryDir folder;
        const auto film = folder.filePath(name + ".mkv");
        require(QFile::copy(SpoolTests::fixturePath("tests/fixtures/local-thumbnail.mkv"), film), "copy local film");
        if (!neighbour.isEmpty())
            require(QFile::copy(film, folder.filePath(neighbour + ".MP4")), "copy neighbouring film");
        for (const auto& file : files) {
            QFile subtitle(folder.filePath(file));
            require(subtitle.open(QIODevice::WriteOnly)
                    && subtitle.write("1\n00:00:00,000 --> 00:00:05,000\nHello\n\n") > 0,
                "write subtitle");
        }
        auto *handle = mpv_create();
        const auto automatic = valueFor(MpvOptionProfile::subtitleOptions({}, true), "sub-auto");
        require(handle && mpv_set_option_string(handle, "config", "no") >= 0
                && mpv_set_option_string(handle, "vo", "null") >= 0 && mpv_set_option_string(handle, "ao", "null") >= 0
                && mpv_set_option_string(handle, "pause", "yes") >= 0
                && mpv_set_option_string(handle, "sub-auto", automatic.constData()) >= 0 && mpv_initialize(handle) >= 0,
            "initialize headless player for neighbouring subtitles");
        PlaybackSession session;
        session.url = QUrl::fromLocalFile(film).toString();
        auto options = MpvOptionProfile::loadFileOptions(session);
        if (MpvOptionProfile::onlyVideoInFolder(film))
            options += ",sub-auto=all";
        const auto path = film.toUtf8();
        const char *load[] = { "loadfile", path.constData(), "replace", "-1", options.constData(), nullptr };
        require(mpv_command(handle, load) >= 0, "open film");
        QDeadlineTimer limit(15000);
        while (mpv_wait_event(handle, 0.1)->event_id != MPV_EVENT_FILE_LOADED)
            require(!limit.hasExpired(), "film opens");
        mpv_node node {};
        require(mpv_get_property(handle, "track-list", MPV_FORMAT_NODE, &node) >= 0, "read tracks");
        QStringList found;
        for (const auto& file : PlaybackTrackParser::parseTracks(&node).subtitleFiles)
            if (!file.isEmpty())
                found.append(QFileInfo(file).fileName());
        mpv_free_node_contents(&node);
        mpv_terminate_destroy(handle);
        found.sort();
        require(found == expected, "only this film's subtitle files should appear");
    };
    check("Show S01E01", "Show S01E02", { "Show S01E01.srt", "Show S01E02.eng.srt" }, { "Show S01E01.srt" });
    check("Film", "Another", { "Another.srt", "Film.en.forced.srt" }, { "Film.en.forced.srt" });
    check("Фильм [01]", "Фильм [02]", { "Фильм [01].ru.srt", "Фильм [02].srt" }, { "Фильм [01].ru.srt" });
    check("Film", {}, { "English.srt" }, { "English.srt" });
    for (const auto& extra : { "sample", "Film-trailer", "Film-featurette", "Film-behindthescenes" })
        check("Film", extra, { "English.srt" }, { "English.srt" });
}

SPOOL_TEST_MAIN("mpv-option-profile")
{
    SubtitlePreferences sound;
    sound.audioMode = QStringLiteral("Smart");
    sound.language = QStringLiteral("eng");
    require(valueFor(MpvOptionProfile::subtitleOptions(sound, true), "alang").isEmpty(),
        "Smart without an audio language never requests a dub in the subtitle language");
    const auto share = QStringLiteral("//nas/share/film %23 #? 字.mkv");
    require(mpvPath(QUrl::fromLocalFile(share).toString()) == share,
        "mpv gets both leading slashes and literal filename characters");
    const auto drive = QUrl(QStringLiteral("file:///C:/Film%20%231.srt"));
    require(mpvPath(drive.toString()) == drive.toLocalFile(), "drive letters and external subtitles use native paths");
    for (const auto& url : { QStringLiteral("content://documents/a%23b"), QStringLiteral("https://nas/a%25?x=%23"),
             QStringLiteral("C:/a%20b.mp4") })
        require(mpvPath(url) == url, "non-file locations pass through unchanged");

    QCoreApplication app(argc, argv);
    transportSamples();
    {
        using Profile = MpvOptionProfile;
        Loudness levels;
        levels.trackGainDb = 12;
        levels.albumGainDb = -4;
        const auto options = [&](bool enabled, bool audio, bool album) {
            return Profile::levelling(enabled, audio, album, levels).options();
        };
        require(options(false, true, false).isEmpty() && options(true, false, false).isEmpty(),
            "off and video leave audio alone");
        require(options(true, true, false) == "replaygain=no,volume-gain=6", "limit a boost without peak");
        require(options(true, true, true) == "replaygain=no,volume-gain=-4", "prefer album gain in order");
        levels.trackPeak = 0.5;
        require(
            options(true, true, false).startsWith("replaygain=no,volume-gain=6.020"), "a linear peak limits the gain");
        levels.trackGainDb = 60;
        levels.trackPeak = 0.00001;
        require(
            Profile::levelling(true, true, false, levels).gainDb == 12, "tiny peaks cannot authorize extreme boosts");
        levels.trackPeak = 0;
        require(Profile::levelling(true, true, false, levels).gainDb == 6, "zero peak gives no extra headroom");
        levels.trackPeak = qInf();
        require(Profile::levelling(true, true, false, levels).gainDb == 6, "ignore infinite peak");
        levels.trackGainDb = qQNaN();
        require(Profile::levelling(true, true, false, levels).gainDb == 0, "ignore nonfinite gain");
        levels.albumGainDb.reset();
        levels.trackGainDb = 0;
        require(options(true, true, true) == "replaygain=no,volume-gain=0", "zero server gain overrides tags");
        levels.trackGainDb.reset();
        require(options(true, true, false) == "replaygain=track,volume-gain=0"
                && options(true, true, true) == "replaygain=album,volume-gain=0",
            "read tags only without server gain");
    }
    {
        PlaybackSession session;
        MediaStreamInfo video;
        video.type = QStringLiteral("Video");
        video.codec = QStringLiteral("hevc");
        video.profile = QStringLiteral("Main 10");
        video.width = 3840;
        video.height = 2160;
        session.mediaStreams = { video };
        require(!androidUsesEmbeddedVideo(session, true, [](const auto&) { return true; }),
            "known supported delivered video can use a direct surface");
        require(androidUsesEmbeddedVideo(session, true, [](const auto&) { return false; }),
            "unsupported profile or size uses rendered software fallback");
        session.mediaStreams[0].width = 0;
        bool queried = false;
        require(androidUsesEmbeddedVideo(session, true,
                    [&](const auto&) {
                        queried = true;
                        return true;
                    })
                && !queried,
            "unknown dimensions cannot be approved from MIME support alone");
        session.mediaStreams[0] = video;
        session.playMethod = QStringLiteral("Transcode");
        require(androidUsesEmbeddedVideo(session, true, [](const auto&) { return true; }),
            "source metadata cannot approve the different transcoded representation");
        session.mediaStreams.clear();
        require(androidUsesEmbeddedVideo(session, true, [](const auto&) { return true; }),
            "missing delivered metadata uses the rendered path");
    }
    setlocale(LC_NUMERIC, "C");
    neighbouringSubtitles();
    sound.mode = QStringLiteral("Always");
    for (const auto& code : { QStringLiteral("nob"), QStringLiteral("nno") }) {
        sound.audioLanguage = sound.language = code;
        const auto options = MpvOptionProfile::subtitleOptions(sound, true);
        for (const auto& name : { "alang", "slang" })
            require(valueFor(options, name).startsWith(code.toUtf8() + ",nor"),
                "Norwegian accepts a generic language after the preferred written standard");
    }
    taggedQueueLevels();
    queuedToneLevels(false);
    queuedToneLevels(true);
    {
        mpv_handle *handle = mpv_create();
        require(handle, "HTTP header regression needs a real mpv handle");
        require(mpv_set_option_string(handle, "config", "no") >= 0
                && mpv_set_option_string(handle, "terminal", "no") >= 0
                && mpv_set_option_string(handle, "vo", "null") >= 0 && mpv_set_option_string(handle, "ao", "null") >= 0
                && mpv_initialize(handle) >= 0,
            "HTTP header regression initializes headless mpv without user configuration");
        require(MpvOptionProfile::applyRequestHeaders(handle,
                    "X-Plex-Client-Identifier: device\nX-Plex-Session-Identifier: session\n"
                    "X-Plex-Token: literal,comma\\backslash\r\n"),
            "provider HTTP fields must be accepted by mpv");
        mpv_node headers {};
        require(mpv_get_property(handle, "http-header-fields", MPV_FORMAT_NODE, &headers) >= 0,
            "mpv exposes the active HTTP fields");
        require(headers.format == MPV_FORMAT_NODE_ARRAY && headers.u.list->num == 3,
            "Plex HTTP fields must be separate headers, never one LF-containing field");
        const char *expected[] = { "X-Plex-Client-Identifier: device", "X-Plex-Session-Identifier: session",
            "X-Plex-Token: literal,comma\\backslash" };
        for (int index = 0; index < 3; ++index)
            require(headers.u.list->values[index].format == MPV_FORMAT_STRING
                    && QByteArray(headers.u.list->values[index].u.string) == expected[index],
                "mpv retains literal header values without option-list splitting or line endings");
        mpv_free_node_contents(&headers);
        require(MpvOptionProfile::applyRequestHeaders(handle, {}), "anonymous playback clears previous credentials");
        require(mpv_get_property(handle, "http-header-fields", MPV_FORMAT_NODE, &headers) >= 0
                && headers.format == MPV_FORMAT_NODE_ARRAY && headers.u.list->num == 0,
            "clearing headers leaves no previous account credentials");
        mpv_free_node_contents(&headers);
        mpv_terminate_destroy(handle);
    }
    require(MpvOptionProfile::audioFilter("volume=0.5", false) == "@spool-night-mode:lavfi=[volume=0.5]",
        "audio filters need a label so they can be replaced without clearing unrelated filters");
    require(MpvOptionProfile::audioFilter("volume=0.5", true).isEmpty(), "passthrough should suspend audio filters");
    require(MpvOptionProfile::audioFilter({}, false).isEmpty(), "an empty profile should skip the mpv filter");
    require(MpvOptionProfile::audioFilter({}, true).isEmpty(), "an empty profile stays empty during passthrough");
#ifdef Q_OS_MACOS
    constexpr auto controlModifier = Qt::MetaModifier;
    constexpr auto metaModifier = Qt::ControlModifier;
#else
    constexpr auto controlModifier = Qt::ControlModifier;
    constexpr auto metaModifier = Qt::MetaModifier;
#endif
    require(MpvOptionProfile::inputKey(Qt::Key_J, Qt::NoModifier, "j") == "j", "lowercase mpv key");
    require(MpvOptionProfile::inputKey(Qt::Key_J, Qt::ShiftModifier, "J") == "J",
        "shifted character is not double shifted");
    require(MpvOptionProfile::inputKey(Qt::Key_J, controlModifier, QString(QChar(10))) == "Ctrl+j",
        "control key text is not printable");
    require(MpvOptionProfile::inputKey(Qt::Key_F5, Qt::ShiftModifier, {}) == "Shift+F5", "modified function key");
    require(
        MpvOptionProfile::inputKey(Qt::Key_Shift, Qt::ShiftModifier, {}).isEmpty(), "modifier alone is not an mpv key");
    require(MpvOptionProfile::inputKey(Qt::Key_Plus, Qt::ShiftModifier, "+") == "+", "literal plus remains a key");
    require(MpvOptionProfile::inputKey(Qt::Key_BracketLeft, controlModifier, QString(QChar(27))) == "Ctrl+[",
        "control punctuation uses the physical printable key");
    require(MpvOptionProfile::inputKey(Qt::Key_J, metaModifier, "j") == "Meta+j",
        "platform command/super modifier retains mpv naming");
    require(MpvOptionProfile::inputKey(Qt::Key_1, Qt::KeypadModifier, "1") == "KP1",
        "keypad digits remain distinct from number-row bindings");
    require(MpvOptionProfile::inputKey(Qt::Key_Plus, Qt::KeypadModifier, "+") == "KP_ADD",
        "keypad arithmetic uses mpv names");
    require(MpvOptionProfile::inputKey(Qt::Key_J, Qt::NoModifier, "joined").isEmpty(),
        "multi-character IME commits are not key bindings");

    // libcurl carries playback, and outside Windows it needs to be told where
    // the machine keeps its roots; an OpenSSL default baked in by the build
    // host is not a trust store on the device.
    {
        QTemporaryDir bundleDirectory;
        require(bundleDirectory.isValid(), "the certificate bundle fixture needs a temporary directory");
        const QString bundle = bundleDirectory.filePath(QStringLiteral("ca-certificates.crt"));
        QFile file(bundle);
        require(file.open(QIODevice::WriteOnly), "the certificate bundle fixture could not be written");
        file.close();
        require(MpvOptionProfile::certificateBundle({ QString(), bundle }) == QFile::encodeName(bundle),
            "the first readable candidate must be the chosen certificate bundle");
        require(MpvOptionProfile::certificateBundle({ bundleDirectory.path() }).isEmpty(),
            "a directory is not a certificate bundle");
        require(MpvOptionProfile::certificateBundle({}).isEmpty(),
            "no candidate leaves the bundle unset rather than pointing at nothing");

        const std::vector<MpvOption> options = MpvOptionProfile::applicationOptions(MpvOptionProfile::Platform::Desktop,
            true, QStringLiteral("auto"), QByteArrayLiteral("/tmp/mpv.log"), {}, QByteArrayLiteral("64M"),
            QByteArrayLiteral("32M"), false, QByteArrayLiteral("/tmp/shaders"), QFile::encodeName(bundle));
        require(valueFor(options, "tls-ca-file") == QFile::encodeName(bundle),
            "a resolved certificate bundle must reach mpv as tls-ca-file");
        require(valueFor(profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Desktop, QStringLiteral("auto"),
                             QByteArrayLiteral("/tmp/mpv.log")),
                    "tls-ca-file")
                    .isEmpty(),
            "an unresolved certificate bundle must leave curl's own default alone");
        // A failed or empty trust bundle changes which roots are trusted,
        // never whether certificates are verified at all.
        for (const auto platform : { MpvOptionProfile::Platform::Desktop, MpvOptionProfile::Platform::Android,
                 MpvOptionProfile::Platform::WebOS }) {
            for (const QByteArray& bundlePath : { QFile::encodeName(bundle), QByteArray() }) {
                require(valueFor(MpvOptionProfile::applicationOptions(platform, true, QStringLiteral("auto"), {}, {},
                                     QByteArrayLiteral("64M"), QByteArrayLiteral("32M"), false, {}, bundlePath),
                            "tls-verify")
                        == "yes",
                    "every prepared core verifies certificates, with or without a trust bundle");
            }
        }
    }

    const auto desktopNetwork = MpvOptionProfile::networkProfile(MpvOptionProfile::Platform::Desktop);
#if !defined(SPOOL_APPLE_MOBILE)
    require(desktopNetwork.maxRangeGrantBytes == 120 * 1024 * 1024, "a desktop can fit two 64 MiB batches");
#endif
    require(
        MpvOptionProfile::networkProfile(MpvOptionProfile::Platform::Android).maxRangeGrantBytes == 64 * 1024 * 1024,
        "a phone keeps the smaller grant ceiling");
    require(desktopNetwork.ringBytes == 8 * 1024 * 1024, "desktop curl ring profile changed");
    require(desktopNetwork.rangeBytes == 4 * 1024 * 1024, "desktop curl range profile changed");

    const auto desktop = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Desktop, QStringLiteral("alsa"),
        QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(desktop, "demuxer-mkv-subtitle-preroll") == "yes"
            && valueFor(desktop, "demuxer-mkv-subtitle-preroll-secs") == "5",
        "a seek with subtitles selected also covers long lines in Matroska files without cue durations");
    require(valueFor(desktop, "vo") == "libmpv", "desktop should render through libmpv");
#if defined(SPOOL_APPLE_MOBILE)
    require(
        valueFor(desktop, "hwdec") == "videotoolbox-copy", "Apple mobile should decode through VideoToolbox copy-back");
#elif defined(Q_OS_LINUX)
    require(valueFor(desktop, "hwdec") == "auto-copy",
        "Linux desktop should copy decoded frames across the driver boundary");
#else
    require(valueFor(desktop, "hwdec") == "auto-safe", "desktop should enable safe hardware decoding");
#endif
    require(valueFor(desktop, "log-file") == "/tmp/mpv.log", "profile should carry the configured log path");
    require(valueFor(desktop, "gpu-shader-cache-dir") == "/tmp/mpv-shaders",
        "desktop should use the application-owned persistent shader cache");
    require(valueFor(desktop, "curl-enabled") == "yes", "desktop should use the libcurl stream backend");
    require(valueFor(desktop, "curl-buffer-size") == "8388608", "desktop should use an 8 MiB network ring");
    require(valueFor(desktop, "curl-max-request-size") == "4194304", "desktop should allow up to 4 MiB ranges");
    require(valueFor(desktop, "curl-read-size") == "262144", "desktop should read 256 KiB per curl callback");
    require(valueFor(desktop, "curl-parallel-requests") == "1", "desktop should default to one range request");
    require(valueFor(desktop, "network-timeout") == "15", "a silent connection should be retried after 15 s");
    require(
        valueFor(desktop, "initial-audio-sync").isEmpty(), "desktop should retain mpv's initial audio sync default");
#if defined(SPOOL_APPLE_MOBILE)
    require(valueFor(desktop, "audio-fallback-to-null") == "no",
        "Apple mobile should keep AudioUnit output without silently falling back to null");
#else
    require(valueFor(desktop, "audio-fallback-to-null") == "yes",
        "desktop playback should continue silently when no audio output device is available");
#endif
    require(valueFor(desktop, "config") == "no", "disabled user configuration should bypass mpv.conf");
    require(indexOf(desktop, "config") < indexOf(desktop, "input-default-bindings"),
        "application input invariants must be applied after user configuration policy");
    require(valueFor(desktop, "ytdl") == "no", "desktop should disable the bundled URL script");
    require(valueFor(desktop, "osc") == "no", "desktop should disable mpv's script UI");
    require(valueFor(desktop, "load-stats-overlay") == "yes", "desktop should load mpv's playback statistics");

    // Enhanced: the Qt scene-graph path, which is what embeddedVideo selects.
    const auto android = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Android, QStringLiteral("auto"),
        QByteArrayLiteral("/tmp/mpv.log"), QByteArrayLiteral("64M"), QByteArrayLiteral("32M"), 1, true);
    require(valueFor(android, "vo") == "libmpv", "Android should render through libmpv");
    require(valueFor(android, "hwdec") == "mediacodec-copy",
        "Android must copy MediaCodec frames back: zero-copy crashes libplacebo under the Qt scene graph");
    require(valueFor(android, "audio-fallback-to-null") == "yes",
        "Android playback should continue silently when no audio output device is available");
    require(!valueFor(android, "scale").isEmpty(), "the Qt scene-graph path should carry a render quality profile");

    // Direct output is the whole point of the second path: nothing of ours
    // touches the frame, so none of libplacebo's knobs may be set either.
    const auto androidDirect
        = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Android, QStringLiteral("auto"),
            QByteArrayLiteral("/tmp/mpv.log"), QByteArrayLiteral("64M"), QByteArrayLiteral("32M"), 1, false);
    require(valueFor(androidDirect, "vo") == "mediacodec_embed",
        "Android direct output should present through MediaCodec's own surface");
    require(valueFor(androidDirect, "hwdec") == "mediacodec,mediacodec-copy",
        "Android direct output should decode straight into that surface, and copy back only without one");
    require(valueFor(androidDirect, "scale").isEmpty(),
        "direct output does not reach libplacebo, so a render quality profile would be meaningless");

    // Without this the picture freezes with no signal and the sound runs ahead.
    require(valueFor(desktop, "cache-pause") == "yes" && valueFor(android, "cache-pause") == "yes"
            && valueFor(androidDirect, "cache-pause") == "yes",
        "a film that runs out of data stops, picture and sound together");
    require(valueFor(profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::WebOS, QStringLiteral("auto"),
                         QByteArrayLiteral("/tmp/mpv.log")),
                "cache-pause")
            == "no",
        "the webOS core defaults to no cache pause until it knows the film");
    {
        PlaybackSession download;
        for (const char *url :
            { "file:///films/film.mkv", "content://com.android.externalstorage/film", "/films/a.mkv" }) {
            download.url = QString::fromLatin1(url);
            require(MpvOptionProfile::loadFileOptions(download) == "cache-pause=no",
                "a downloaded file never waits for data");
            require(MpvOptionProfile::loadFileOptions(download, true) == "cache-pause=no",
                "a local Starfish film starts without a reserve");
        }
        download.url = QStringLiteral("https://media.example/film.mkv");
        require(MpvOptionProfile::loadFileOptions(download).isEmpty(), "a streamed file does");
        require(MpvOptionProfile::loadFileOptions(download, true)
                == "cache-pause=yes,cache-pause-initial=no,cache-pause-wait=1",
            "only a Starfish network film opts in, without delaying starts or seeks");
        download.live = true;
        require(!MpvOptionProfile::loadFileOptions(download, true).contains("cache-pause"),
            "live playback keeps its existing policy");
    }

    {
        PlaybackSession music;
        music.itemType = QStringLiteral("Audio");
        MediaStreamInfo audio;
        audio.type = QStringLiteral("Audio");
        MediaStreamInfo picture;
        picture.type = QStringLiteral("Video");
        picture.codec = QStringLiteral("mjpeg");
        music.mediaStreams = { picture, audio };
        require(!MpvOptionProfile::needsVideoSurface(music),
            "an audio item's attached picture must not request a video surface");
        const auto musicOptions = MpvOptionProfile::applicationOptions(MpvOptionProfile::Platform::Android,
            MpvOptionProfile::needsVideoSurface(music), QStringLiteral("auto"), QByteArrayLiteral("/tmp/mpv.log"), {});
        require(valueFor(musicOptions, "vo") == "null" && valueFor(musicOptions, "vid") == "no"
                && valueFor(musicOptions, "audio-display") == "no",
            "audio playback must neither select cover art nor create a surface-dependent video output");

        music.itemType = QStringLiteral("AudioBook");
        require(!MpvOptionProfile::needsVideoSurface(music), "a book cover does not need a video surface");
        music.mediaStreams.clear();
        require(!MpvOptionProfile::needsVideoSurface(music),
            "a downloaded audiobook needs no stream list to play as audio");

        music.itemType.clear();
        music.mediaStreams = { audio };
        require(!MpvOptionProfile::needsVideoSurface(music),
            "audio-only stream metadata must not require an item type to disable video");
        music.itemType = QStringLiteral("MusicVideo");
        music.mediaStreams = { picture, audio };
        require(MpvOptionProfile::needsVideoSurface(music), "music videos must retain their video output");
        const auto videoOptions = MpvOptionProfile::applicationOptions(MpvOptionProfile::Platform::Android,
            MpvOptionProfile::needsVideoSurface(music), QStringLiteral("auto"), QByteArrayLiteral("/tmp/mpv.log"), {});
        require(valueFor(videoOptions, "vo") == "mediacodec_embed" && valueFor(videoOptions, "vid") != "no",
            "a video session after audio must restore direct output and video track selection");
    }

    MpvConfigPolicy standardConfig;
    standardConfig.mode = MpvConfigPolicy::Mode::Standard;
    const auto desktopStandard = profileOptions(
        standardConfig, MpvOptionProfile::Platform::Desktop, QStringLiteral("auto"), QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(desktopStandard, "config") == "yes", "standard user configuration should enable mpv.conf");
    require(valueFor(desktopStandard, "config-dir").isEmpty(),
        "standard user configuration should retain mpv's platform directory");

    MpvConfigPolicy customConfig;
    customConfig.mode = MpvConfigPolicy::Mode::Custom;
    customConfig.directory = QStringLiteral("/tmp/custom-mpv");
    const auto desktopCustom = profileOptions(
        customConfig, MpvOptionProfile::Platform::Desktop, QStringLiteral("auto"), QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(desktopCustom, "config") == "yes", "custom user configuration should enable mpv.conf");
    require(valueFor(desktopCustom, "config-dir") == "/tmp/custom-mpv",
        "custom user configuration directory was not propagated");
    require(valueFor(desktopCustom, "input-default-bindings") == "no",
        "user configuration must not take ownership of application input");
    QTemporaryDir customConfigDirectory;
    require(customConfigDirectory.isValid(), "temporary custom mpv directory was not created");
    const MpvConfigPolicy validatedCustom
        = validatedPlatformMpvConfigPolicy(QStringLiteral("custom"), customConfigDirectory.path());
    const MpvConfigPolicy validatedFileUrl = validatedPlatformMpvConfigPolicy(
        QStringLiteral("custom"), QUrl::fromLocalFile(customConfigDirectory.path()).toString());
#if defined(SPOOL_APPLE_MOBILE)
    require(!validatedCustom.valid && validatedCustom.mode == MpvConfigPolicy::Mode::Disabled,
        "Apple mobile builds must reject external custom mpv configuration");
    require(!validatedFileUrl.valid && validatedFileUrl.mode == MpvConfigPolicy::Mode::Disabled,
        "Apple mobile builds must reject file-URL custom mpv configuration");
#else
    require(validatedCustom.valid && validatedCustom.mode == MpvConfigPolicy::Mode::Custom,
        "existing custom mpv directory should validate");
    require(validatedCustom.directory == QFileInfo(customConfigDirectory.path()).canonicalFilePath(),
        "custom mpv directory should be canonicalized");
    require(validatedFileUrl.valid && validatedFileUrl.directory == validatedCustom.directory,
        "folder-dialog file URL should validate as a local directory");
#endif
    const MpvConfigPolicy missingCustom
        = validatedPlatformMpvConfigPolicy(QStringLiteral("custom"), QStringLiteral("/path/that/does/not/exist"));
    require(!missingCustom.valid && missingCustom.mode == MpvConfigPolicy::Mode::Disabled,
        "missing custom mpv directory should fail closed");
    const MpvConfigPolicy relativeCustom
        = validatedPlatformMpvConfigPolicy(QStringLiteral("custom"), QStringLiteral("relative/mpv"));
    require(!relativeCustom.valid && relativeCustom.mode == MpvConfigPolicy::Mode::Disabled,
        "relative custom mpv directory should fail closed");

    PlaybackSession hlsTranscode;
    hlsTranscode.playMethod = QStringLiteral("Transcode");
    hlsTranscode.url = QStringLiteral("https://media.example/Videos/1/master.m3u8");
    require(
        MpvOptionProfile::loadFileOptions(hlsTranscode) == "demuxer=lavf,demuxer-lavf-format=hls,initial-audio-sync=no",
        "HLS transcodes should bypass manifest probing and blocking initial audio sync");
    PlaybackSession directHls = hlsTranscode;
    directHls.playMethod = QStringLiteral("DirectPlay");
    require(MpvOptionProfile::loadFileOptions(directHls).isEmpty(),
        "direct-play URLs should retain mpv's normal demuxer detection");
    PlaybackSession liveStream = directHls;
    liveStream.url = QStringLiteral("https://media.example/Videos/1/stream?static=true");
    liveStream.live = true;
    require(MpvOptionProfile::loadFileOptions(liveStream) == "curl-parallel-requests=1",
        "a live stream must not open a second tuner connection with a parallel range request");
    PlaybackSession liveHls = hlsTranscode;
    liveHls.live = true;
    require(MpvOptionProfile::loadFileOptions(liveHls)
            == "demuxer=lavf,demuxer-lavf-format=hls,initial-audio-sync=no,curl-parallel-requests=1",
        "a live HLS transcode keeps the manifest hints and the single connection");

    MediaStreamInfo englishSubtitle;
    englishSubtitle.index = 2;
    englishSubtitle.type = QStringLiteral("Subtitle");
    englishSubtitle.language = QStringLiteral("eng");
    MediaStreamInfo regionalEnglishSubtitle = englishSubtitle;
    regionalEnglishSubtitle.index = 4;
    regionalEnglishSubtitle.language = QStringLiteral("en-US");
    MediaStreamInfo frenchSubtitle = englishSubtitle;
    frenchSubtitle.index = 5;
    frenchSubtitle.language = QStringLiteral("fra");
    MediaStreamInfo externalEnglishSubtitle = englishSubtitle;
    externalEnglishSubtitle.index = 7;
    externalEnglishSubtitle.isExternal = true;
    PlaybackSession subtitleSession;
    subtitleSession.playMethod = QStringLiteral("DirectPlay");
    subtitleSession.mediaStreams
        = { englishSubtitle, regionalEnglishSubtitle, frenchSubtitle, externalEnglishSubtitle };
    require(MpvOptionProfile::preloadedSubtitleStreams(subtitleSession, QStringLiteral("en")) == "2,4",
        "direct play should preload internal subtitle streams matching the preferred language");
    require(MpvOptionProfile::preloadedSubtitleStreams(subtitleSession, QStringLiteral("fre")) == "5",
        "ISO-639 aliases should select the matching subtitle stream");
    require(MpvOptionProfile::preloadedSubtitleStreams(subtitleSession, QString()).isEmpty(),
        "an unspecified language should not retain every subtitle stream");
    subtitleSession.playMethod = QStringLiteral("Transcode");
    require(MpvOptionProfile::preloadedSubtitleStreams(subtitleSession, QStringLiteral("eng")).isEmpty(),
        "transcodes should not reuse source-file stream indexes");

    const auto customDemuxerBudget
        = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Desktop, QStringLiteral("alsa"),
            QByteArrayLiteral("/tmp/mpv.log"), QByteArrayLiteral("123456789"), QByteArrayLiteral("9876543"), 2);
    require(valueFor(customDemuxerBudget, "demuxer-max-bytes") == "123456789",
        "custom demuxer max byte budget was not propagated");
    require(valueFor(customDemuxerBudget, "demuxer-max-back-bytes") == "9876543",
        "custom demuxer back byte budget was not propagated");
    require(valueFor(customDemuxerBudget, "curl-parallel-requests") == "2",
        "measured request parallelism was not propagated");

    const auto desktopAuto = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Desktop,
        QStringLiteral("auto"), QByteArrayLiteral("/tmp/mpv.log"));
#if defined(SPOOL_APPLE_MOBILE)
    require(
        valueFor(desktopAuto, "ao") == "audiounit", "Apple mobile automatic audio should select RemoteIO AudioUnit");
    require(valueFor(desktopAuto, "audio-exclusive") == "yes",
        "Apple mobile audio should request exclusive AudioUnit session");
#else
    require(valueFor(desktopAuto, "ao").isEmpty(), "automatic desktop audio should leave output probing to mpv");
#endif
#if defined(Q_OS_ANDROID)
    // Android is also Q_OS_LINUX, but its settings policy permits only auto.
    // Exercise the actual Android output profile instead of desktop devices.
    for (const QString& mode :
        { QStringLiteral("auto"), QStringLiteral("pipewire"), QStringLiteral("pulse"), QStringLiteral("alsa") }) {
        const auto androidAudio = profileOptions(
            MpvConfigPolicy {}, MpvOptionProfile::Platform::Android, mode, QByteArrayLiteral("/tmp/mpv.log"));
        require(valueFor(androidAudio, "ao") == "audiotrack,opensles,null",
            "Android audio stays automatic even when given an unsupported desktop output");
    }
#elif defined(Q_OS_LINUX)
    const auto desktopPipeWire = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Desktop,
        QStringLiteral("pipewire"), QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(desktopPipeWire, "ao") == "pipewire", "Linux PipeWire selection was not applied");
    const auto desktopPulse = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Desktop,
        QStringLiteral("pulse"), QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(desktopPulse, "ao") == "pulse", "Linux PulseAudio selection was not applied");
    const auto desktopAlsa = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Desktop,
        QStringLiteral("alsa"), QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(desktopAlsa, "ao") == "alsa", "Linux ALSA selection was not applied");
#elif defined(Q_OS_WIN)
    const auto desktopWasapi = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Desktop,
        QStringLiteral("wasapi"), QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(desktopWasapi, "ao") == "wasapi", "Windows WASAPI selection was not applied");
#elif defined(Q_OS_MACOS)
    const auto desktopCoreAudio = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::Desktop,
        QStringLiteral("coreaudio"), QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(desktopCoreAudio, "ao") == "coreaudio", "macOS CoreAudio selection was not applied");
#endif

    const auto webOSNetwork = MpvOptionProfile::networkProfile(MpvOptionProfile::Platform::WebOS);
    require(webOSNetwork.maxRangeGrantBytes == 512 * 1024 * 1024, "a TV can lend space for four large batches");
    require(webOSNetwork.ringBytes == 4 * 1024 * 1024, "webOS curl ring profile changed");
    require(webOSNetwork.rangeBytes == 4 * 1024 * 1024, "webOS curl range profile changed");

    const auto webOSPcm = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::WebOS,
        QStringLiteral("starfish-pcm"), QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(webOSPcm, "vo") == "starfish", "webOS should use the Starfish video output");
    require(valueFor(webOSPcm, "ao") == "starfish,null", "PCM mode should use Starfish audio");
    require(valueFor(webOSPcm, "audio-format") == "s16", "Starfish PCM should use signed 16-bit samples");
    require(valueFor(webOSPcm, "vo-starfish-audio-hint") == "yes", "Starfish PCM should advertise pipeline audio");
    require(valueFor(webOSPcm, "ao-starfish-feed-ahead") == "0.4", "Starfish PCM should use the measured feed window");
    require(valueFor(webOSPcm, "curl-enabled") == "yes", "webOS should use the libcurl stream backend");
    require(valueFor(webOSPcm, "curl-buffer-size") == "4194304", "webOS should use a 4 MiB network ring");
    require(valueFor(webOSPcm, "curl-max-request-size") == "4194304", "webOS should allow up to 4 MiB ranges");
    require(valueFor(webOSPcm, "curl-read-size") == "131072", "webOS should read 128 KiB per curl callback");
    require(valueFor(webOSPcm, "curl-parallel-requests") == "1", "webOS should default to one range request");
    require(
        valueFor(webOSPcm, "gpu-shader-cache-dir").isEmpty(), "webOS should not configure the desktop shader cache");
    require(valueFor(webOSPcm, "ytdl").isEmpty(), "webOS should not configure the omitted URL script");
    require(valueFor(webOSPcm, "osc").isEmpty(), "webOS should not configure the omitted script UI");
    require(valueFor(webOSPcm, "load-console").isEmpty(), "webOS should not configure omitted builtin scripts");

    const auto webOSAlsa = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::WebOS, QStringLiteral("alsa"),
        QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(webOSAlsa, "ao") == "alsa,null", "ALSA mode should use the ALSA output");
    require(valueFor(webOSAlsa, "video-sync") == "display-resample", "ALSA mode should follow the display clock");
    require(valueFor(webOSAlsa, "initial-audio-sync") == "no", "webOS should retain its Starfish sync workaround");
    require(valueFor(webOSAlsa, "vo-starfish-audio-hint") == "no",
        "split-clock playback should not advertise pipeline audio");
    require(valueFor(webOSAlsa, "alsa-no-hw-pause") == "yes", "webOS ALSA should avoid the broken hardware pause path");
    require(valueFor(webOSAlsa, "alsa-bounded-io") == "yes", "webOS ALSA should use bounded direct-device I/O");
    require(
        valueFor(webOSAlsa, "alsa-buffer-time") == "40000", "webOS should keep the existing ALSA buffer by default");
    const auto webOSAlsaTuned = MpvOptionProfile::applicationOptions(MpvOptionProfile::Platform::WebOS, true,
        QStringLiteral("alsa"), {}, {}, {}, {}, false, {}, {}, MpvOptionProfile::RenderQuality::Balanced, 120);
    require(valueFor(webOSAlsaTuned, "alsa-buffer-time") == "120000", "ALSA buffer is specified in microseconds");

    const auto webOSPulse = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::WebOS,
        QStringLiteral("pulse"), QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(webOSPulse, "ao") == "pulse,null", "webOS PulseAudio should use its native output");
    require(valueFor(webOSPulse, "audio-device").isEmpty(), "PulseAudio should follow the system's default sink");
    require(valueFor(webOSPulse, "alsa-buffer-time").isEmpty(), "PulseAudio should not use ALSA settings");
    require(valueFor(webOSPulse, "video-sync") == "display-resample", "PulseAudio should follow the display clock");
    require(valueFor(webOSPulse, "vo-starfish-audio-hint") == "no", "Starfish must not claim PulseAudio playback");
    const auto webOSDefault = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::WebOS,
        QStringLiteral("auto"), QByteArrayLiteral("/tmp/mpv.log"));
    require(valueFor(webOSDefault, "ao") == "pulse,null", "webOS should prewarm with PulseAudio by default");

    PlaybackSession softwareSession;
    softwareSession.playMethod = QStringLiteral("DirectPlay");
    MediaStreamInfo softwareVideoStream;
    softwareVideoStream.type = QStringLiteral("Video");
    softwareVideoStream.codec = QStringLiteral("VC1");
    softwareSession.mediaStreams = { softwareVideoStream };
    require(MpvOptionProfile::useWebOSSoftwareVideo(softwareSession),
        "direct-play VC-1 should select the webOS software renderer");
    softwareSession.playMethod = QStringLiteral("Transcode");
    require(!MpvOptionProfile::useWebOSSoftwareVideo(softwareSession),
        "server-transcoded video should remain on the Starfish renderer");
    softwareSession.playMethod = QStringLiteral("DirectPlay");
    softwareVideoStream.codec = QStringLiteral("h264");
    softwareSession.mediaStreams = { softwareVideoStream };
    require(!MpvOptionProfile::useWebOSSoftwareVideo(softwareSession),
        "hardware-supported H.264 should remain on the Starfish renderer");
    struct {
        const char *codec;
        const char *profile;
        int bitDepth;
        bool software;
    } const depths[] = {
        { "h264", "High 10", 10, true },
        { "H264", "", 10, true },
        { "h264", "high 10", 0, true },
        { "h264", "High", 8, false },
        { "h264", "Constrained Baseline", 0, false },
        { "h264", "", 0, false },
        { "hevc", "Main 10", 10, false },
        { "av1", "Main", 10, false },
    };
    for (const auto& depth : depths) {
        softwareVideoStream.codec = QString::fromLatin1(depth.codec);
        softwareVideoStream.profile = QString::fromLatin1(depth.profile);
        softwareVideoStream.bitDepth = depth.bitDepth;
        softwareSession.mediaStreams = { softwareVideoStream };
        for (const char *method : { "DirectPlay", "DirectStream", "Transcode" }) {
            softwareSession.playMethod = QString::fromLatin1(method);
            const bool converted = softwareSession.playMethod == QStringLiteral("Transcode");
            require(MpvOptionProfile::useWebOSSoftwareVideo(softwareSession) == (depth.software && !converted),
                "only 10-bit H.264 that the server did not convert should leave the Starfish renderer");
        }
    }

    const auto webOSSoftware
        = profileOptions(MpvConfigPolicy {}, MpvOptionProfile::Platform::WebOS, QStringLiteral("starfish-pcm"),
            QByteArrayLiteral("/tmp/mpv.log"), QByteArrayLiteral("64M"), QByteArrayLiteral("32M"), 1, true);
    require(valueFor(webOSSoftware, "vo") == "libmpv",
        "webOS software decoding should render through the embedded libmpv output");
    require(valueFor(webOSSoftware, "vd") == "lavc", "webOS software decoding should use libavcodec");
    require(valueFor(webOSSoftware, "ao") == "alsa,null",
        "software rendering must not use audio tied to the absent Starfish video context");
    require(valueFor(webOSSoftware, "hwdec") == "no", "software rendering should not negotiate a hardware decoder");
    require(valueFor(webOSSoftware, "initial-audio-sync") == "yes",
        "software video should wait for its first video frame before starting audio");
    require(valueFor(webOSSoftware, "audio-buffer") == "0.100",
        "software video should retain enough audio to survive render-thread stalls");
    require(valueFor(webOSSoftware, "load-stats-overlay") == "yes",
        "webOS software playback should load the full mpv statistics overlay");
    require(valueFor(webOSSoftware, "script-opts") == "stats-redraw_delay=2",
        "the statistics overlay should avoid redrawing every second");
    require(valueFor(webOSSoftware, "scale") == "bilinear" && valueFor(webOSSoftware, "cscale") == "bilinear",
        "software rendering should use low-cost bilinear shaders");
    require(valueFor(webOSSoftware, "deband") == "no" && valueFor(webOSSoftware, "interpolation") == "no",
        "software rendering should disable expensive optional shader passes");
    require(valueFor(webOSSoftware, "deinterlace") == "auto",
        "software-rendered interlaced DVD video should select deinterlacing from frame metadata");

    MediaStreamInfo sdrStream;
    sdrStream.type = QStringLiteral("Video");
    sdrStream.videoRange = QStringLiteral("SDR");
    require(!MpvOptionProfile::isHdrPlayback({ sdrStream }), "SDR metadata was misidentified as HDR");
    MediaStreamInfo dolbyVisionStream = sdrStream;
    dolbyVisionStream.videoRange = QStringLiteral("DOVI");
    dolbyVisionStream.colorTransfer = QStringLiteral("smpte2084");
    require(MpvOptionProfile::isHdrPlayback({ dolbyVisionStream }),
        "Dolby Vision metadata did not enable HDR subtitle handling");
    require(!MpvOptionProfile::isHdrOutput(false, true, QByteArrayLiteral("bt.1886")),
        "desktop HDR input must not enable paperwhite after SDR output conversion");
    require(MpvOptionProfile::isHdrOutput(false, false, QByteArrayLiteral("smpte2084")),
        "desktop PQ output must enable paperwhite independently of input metadata");
    require(MpvOptionProfile::isHdrOutput(true, true, {}), "Starfish HDR input must assume HDR output");
    require(!MpvOptionProfile::isHdrOutput(true, false, QByteArrayLiteral("pq")),
        "Starfish output policy must follow its input transfer");

    SubtitlePreferences subtitles;
    subtitles.language = QStringLiteral("eng");
    subtitles.mode = QStringLiteral("OnlyForced");
    subtitles.audioMode = QStringLiteral("Smart");
    subtitles.audioLanguage = QStringLiteral("jpn");
    subtitles.styling = QStringLiteral("Native");
    subtitles.textWeight = QStringLiteral("bold");
    subtitles.font = QStringLiteral("interface");
    subtitles.textColor = QStringLiteral("#00ffcc");
    subtitles.dropShadow = QStringLiteral("uniform");
    subtitles.verticalPosition = 40;
    subtitles.scalePercent = 125;
    subtitles.bitmapSharpnessPercent = 0;
    subtitles.bitmapShadowCoreSize = 2;
    subtitles.bitmapShadowCoreGrow = 3;
    subtitles.bitmapShadowCoreOpacityPercent = 55;
    subtitles.bitmapShadowSpreadEnabled = false;
    subtitles.bitmapShadowSpreadSize = 9;
    subtitles.bitmapShadowSpreadGrow = 4;
    subtitles.bitmapShadowSpreadX = -5;
    subtitles.bitmapShadowSpreadY = 6;
    subtitles.bitmapShadowSpreadOpacityPercent = 20;
    subtitles.bitmapShadowDither = false;
    const SubtitlePreferences identicalSubtitles = subtitles;
    require(identicalSubtitles == subtitles, "identical subtitle preferences should be idempotent");
    SubtitlePreferences changedSubtitles = subtitles;
    changedSubtitles.language = QStringLiteral("fra");
    require(changedSubtitles != subtitles, "changed subtitle preferences must invalidate prepared playback state");

    const auto fit = MpvOptionProfile::pictureOptions(QStringLiteral("fit"));
    require(valueFor(fit, "panscan") == "0" && valueFor(fit, "keepaspect") == "yes"
            && valueFor(fit, "video-aspect-override") == "no",
        "fit must reset every override");
    require(valueFor(MpvOptionProfile::pictureOptions(QStringLiteral("fill")), "panscan") == "1", "fill crops");
    require(valueFor(MpvOptionProfile::pictureOptions(QStringLiteral("stretch")), "keepaspect") == "no", "stretch");
    for (const auto& ratio : { QStringLiteral("4:3"), QStringLiteral("16:9"), QStringLiteral("2.35:1") }) {
        const auto forced = MpvOptionProfile::pictureOptions(ratio);
        require(valueFor(forced, "video-aspect-override") == ratio.toLatin1() && valueFor(forced, "keepaspect") == "yes"
                && valueFor(forced, "panscan") == "0",
            "forced aspect resets fill and stretch");
    }
    require(MpvOptionProfile::pictureOptions(QStringLiteral("bad")).empty(), "unknown picture mode");

    const auto dual = MpvOptionProfile::subtitleOptions(subtitles, true, false, true);
    require(valueFor(dual, "sub-image-position") == "all" && valueFor(dual, "sub-pos") == "75"
            && valueFor(dual, "secondary-sub-pos") == "15" && valueFor(dual, "sub-ass-override") == "strip"
            && valueFor(dual, "secondary-sub-scale") == valueFor(dual, "sub-scale"),
        "dual subtitles reserve separate edges for text and bitmap tracks");

    const auto subtitleOptions = MpvOptionProfile::subtitleOptions(subtitles, true);
    require(valueFor(subtitleOptions, "secondary-sub-scale").isEmpty(), "single subtitles leave secondary scale alone");
    require(valueFor(subtitleOptions, "sid") == "auto", "enabled subtitles should select automatic subtitle tracks");
    require(valueFor(subtitleOptions, "slang") == "eng", "subtitle language was not propagated");
    require(valueFor(subtitleOptions, "alang") == "jpn",
        "Smart audio should use the server's audio language instead of the subtitle language");
    require(
        valueFor(subtitleOptions, "sub-forced-events-only") == "yes", "OnlyForced mode should use forced events only");
    require(valueFor(subtitleOptions, "subs-fallback") == "no",
        "OnlyForced mode should disable non-forced fallback subtitles");
    require(valueFor(subtitleOptions, "sub-ass-override") == "no", "native styling should avoid forced ASS override");
    require(valueFor(subtitleOptions, "sub-scale-signs") == "no",
        "disabled geometry override should leave authored ASS signs unchanged");
    require(valueFor(subtitleOptions, "sub-image-position") == "bottom-block",
        "disabled geometry override should only reposition normal lower-third image dialogue");
    require(valueFor(subtitleOptions, "sub-font") == "IBM Plex Sans Var", "interface subtitle font was not mapped");
    require(valueFor(subtitleOptions, "sub-font-size") == "55", "subtitle base font size should remain stable");
    require(valueFor(subtitleOptions, "sub-scale-by-window") == "yes"
            && valueFor(subtitleOptions, "sub-scale-with-window") == "yes"
            && valueFor(subtitleOptions, "sub-ass-scale-with-window") == "yes",
        "text subtitle size should remain proportional to the player viewport");
    require(valueFor(subtitleOptions, "sub-bold") == "yes", "subtitle bold preference was not mapped");
    require(valueFor(subtitleOptions, "sub-pos") == "40", "subtitle vertical percentage was not mapped");
    require(valueFor(subtitleOptions, "sub-margin-y") == "0",
        "text subtitles should sit where image subtitles do, without a bottom margin of their own");
    require(valueFor(subtitleOptions, "sub-color") == "#FF00FFCC", "subtitle color was not converted to ARGB");
    require(valueFor(subtitleOptions, "sub-outline-size") == "4.5", "uniform shadow should increase outline size");
    require(valueFor(subtitleOptions, "sub-shadow-offset") == "0", "uniform shadow should disable shadow offset");
    require(valueFor(subtitleOptions, "sub-scale") == "1.25", "overall subtitle scale was not propagated");
    require(
        valueFor(subtitleOptions, "sub-gauss") == "0.0", "SDF scaling should not pre-blur bitmap subtitle coverage");
    require(valueFor(subtitleOptions, "sub-sdf-softness") == "1.40",
        "bitmap subtitle sharpness was not mapped inversely to SDF softness");
    require(valueFor(subtitleOptions, "sub-sdf-shadow") == "yes"
            && valueFor(subtitleOptions, "sub-sdf-shadow-core-sigma") == "2"
            && valueFor(subtitleOptions, "sub-sdf-shadow-core-grow") == "3"
            && valueFor(subtitleOptions, "sub-sdf-shadow-core-opacity") == "0.55",
        "tight image subtitle shadow parameters were not mapped");
    require(valueFor(subtitleOptions, "sub-sdf-shadow-spread") == "no"
            && valueFor(subtitleOptions, "sub-sdf-shadow-spread-sigma") == "9"
            && valueFor(subtitleOptions, "sub-sdf-shadow-spread-grow") == "4"
            && valueFor(subtitleOptions, "sub-sdf-shadow-spread-x") == "-5"
            && valueFor(subtitleOptions, "sub-sdf-shadow-spread-y") == "6"
            && valueFor(subtitleOptions, "sub-sdf-shadow-spread-opacity") == "0.20"
            && valueFor(subtitleOptions, "sub-sdf-shadow-dither") == "no",
        "wide image subtitle shadow parameters were not mapped");
    require(valueFor(subtitleOptions, "sub-image-color") == "#00000000",
        "image subtitles should keep their own palette until asked otherwise");

    SubtitlePreferences overriddenGeometry = subtitles;
    overriddenGeometry.alwaysOverridePositionAndSize = true;
    require(overriddenGeometry != subtitles, "geometry override must invalidate prepared subtitle playback state");
    const auto overriddenGeometryOptions = MpvOptionProfile::subtitleOptions(overriddenGeometry, true);
    require(valueFor(overriddenGeometryOptions, "sub-ass-override") == "scale",
        "geometry override should apply scale and position without replacing authored ASS styling");
    require(valueFor(overriddenGeometryOptions, "sub-scale-signs") == "yes",
        "geometry override should include authored ASS signs");
    require(valueFor(overriddenGeometryOptions, "sub-image-position") == "all",
        "geometry override should reposition every image subtitle event");
    require(valueFor(overriddenGeometryOptions, "sub-pos") == "40",
        "geometry override should retain the configured vertical position");
    require(valueFor(overriddenGeometryOptions, "sub-scale") == "1.25",
        "geometry override should retain the configured overall scale");

    SubtitlePreferences colorOverride = overriddenGeometry;
    colorOverride.overrideTextColor = true;
    const auto colorOverrideOptions = MpvOptionProfile::subtitleOptions(colorOverride, true);
    require(valueFor(colorOverrideOptions, "sub-ass-override") == "scale",
        "text colour override should not replace the geometry-only override mode");
    require(valueFor(colorOverrideOptions, "sub-ass-override-colors") == "yes",
        "text colour override should remain enabled with fixed-position overrides");

    // One colour control has to cover both subtitle kinds, so matching feeds
    // the text colour to the image palette transform as well.
    SubtitlePreferences recoloredSubtitles = subtitles;
    recoloredSubtitles.recolorImageSubtitles = true;
    const auto recoloredOptions = MpvOptionProfile::subtitleOptions(recoloredSubtitles, true);
    require(valueFor(recoloredOptions, "sub-image-color") == valueFor(recoloredOptions, "sub-color"),
        "recoloured image subtitles should use the same colour as text subtitles");
    require(valueFor(recoloredOptions, "sub-image-color-mode") == "replace",
        "recoloured image subtitles should replace their palette");
    require(valueFor(recoloredOptions, "sub-image-outline-color") == "#FF000000",
        "recoloured image subtitles should get a readable outline");
    recoloredSubtitles.allowSubtitlesInBlackBars = false;
    const auto constrainedMargins = MpvOptionProfile::subtitleOptions(recoloredSubtitles, true);
    require(valueFor(constrainedMargins, "sub-use-margins") == "no"
            && valueFor(constrainedMargins, "sub-ass-force-margins") == "no",
        "disallowing black-bar placement should constrain text, ASS, and image subtitle viewports");

    subtitles.textBackground = QStringLiteral("translucent");
    require(valueFor(MpvOptionProfile::subtitleOptions(subtitles, true), "sub-back-color") == "#A0000000",
        "subtitle background preference was not mapped");
    subtitles.styling = QStringLiteral("Custom");
    require(valueFor(MpvOptionProfile::subtitleOptions(subtitles, true), "sub-ass-override") == "force",
        "custom styling should override embedded ASS/SSA styles");
    require(valueFor(MpvOptionProfile::subtitleOptions(subtitles, true), "sub-ass-override-colors") == "no",
        "custom styling must preserve authored text colours while colour override is disabled");
    subtitles.alwaysOverridePositionAndSize = true;
    const auto customGeometryOptions = MpvOptionProfile::subtitleOptions(subtitles, true);
    require(valueFor(customGeometryOptions, "sub-ass-override") == "force",
        "custom styling should retain precedence over geometry-only ASS override");
    require(valueFor(customGeometryOptions, "sub-scale-signs") == "yes",
        "custom styling plus geometry override should include authored ASS signs");
    require(valueFor(customGeometryOptions, "sub-image-position") == "all",
        "custom styling plus geometry override should reposition every image event");

    SubtitlePreferences hdrSubtitles = subtitles;
    hdrSubtitles.textColor = QStringLiteral("#ffffff");
    hdrSubtitles.hdrBrightnessPercent = 75;
    const auto hdrSubtitleOptions = MpvOptionProfile::subtitleOptions(hdrSubtitles, true, true);
    require(valueFor(hdrSubtitleOptions, "sub-color") == "#FFBFBFBF",
        "HDR subtitle colour was reduced to the configured brightness");
    hdrSubtitles.recolorImageSubtitles = true;
    require(valueFor(MpvOptionProfile::subtitleOptions(hdrSubtitles, true, true), "sub-image-color") == "#FFBFBFBF",
        "matched image subtitles should follow the HDR brightness too");
    hdrSubtitles.hdrBrightnessPercent = 100;
    require(valueFor(MpvOptionProfile::subtitleOptions(hdrSubtitles, true, true), "sub-color") == "#FFFFFFFF",
        "100% HDR subtitle brightness should preserve the configured subtitle colour");
    hdrSubtitles.hdrBrightnessPercent = 5;
    require(valueFor(MpvOptionProfile::subtitleOptions(hdrSubtitles, true, true), "sub-color") == "#FF0D0D0D",
        "5% HDR subtitle brightness should reach the configured lower bound");
    SubtitlePreferences defaultSubtitles;
    require(defaultSubtitles.verticalPosition == 95 && defaultSubtitles.hdrBrightnessPercent == 50,
        "subtitle defaults should use the requested position and HDR brightness");
    require(valueFor(MpvOptionProfile::subtitleOptions(defaultSubtitles, true), "sub-font") == "Atkinson Hyperlegible",
        "default subtitles should use the bundled Atkinson Hyperlegible font");
    SubtitlePreferences hidden;
    hidden.mode = QStringLiteral("None");
    hidden.textColor = QStringLiteral("not-a-color");
    const auto hiddenSubtitleOptions = MpvOptionProfile::subtitleOptions(hidden, false);
    require(valueFor(hiddenSubtitleOptions, "sid") == "no", "disabled subtitles should select no subtitle track");
    require(valueFor(hiddenSubtitleOptions, "sub-visibility") == "no", "None mode should hide subtitles");
    require(valueFor(hiddenSubtitleOptions, "sub-color") == "#FFFFFFFF",
        "invalid subtitle color should use the white fallback");
    subtitleTextStyleOptions();

    // Table test: upright/square subtitle sizing rule, viewer scale multiplier,
    // PGS & secondary subtitle preservation, and sub-pos HUD clearance.
    {
        struct ViewportCase {
            const char *name;
            int width;
            int height;
            double expectedDpAt100;
            bool compact;
        };
        const ViewportCase cases[] = {
            { "16:9 desktop/TV", 1920, 1080, 82.5, false },
            { "16:9 720p", 1280, 720, 55.0, false },
            { "21:9 ultrawide", 2560, 1080, 82.5, false },
            { "phone landscape", 915, 412, 31.47, false },
            { "16:10 tablet", 1280, 800, 55.0, true },
            { "unfolded fold", 850, 760, 36.52, true },
            { "fold portrait", 760, 850, 32.66, true },
            { "tablet portrait", 800, 1280, 34.375, true },
            { "folded phone (18 dp floor)", 400, 920, 18.0, true },
            { "compact phone (18 dp floor)", 360, 800, 18.0, true },
        };
        SubtitlePreferences base;
        base.scalePercent = 100;
        base.verticalPosition = 95;
        for (const auto& c : cases) {
            const int scale = SubtitleViewport(c.width, c.height, 0).textScale;
            const auto opts = MpvOptionProfile::subtitleOptions(base, true, false, false, { c.width, c.height, 0 });
            const double fontSize = valueFor(opts, "sub-font-size").toDouble();
            const double renderedDp = fontSize * (static_cast<double>(c.height) / 720.0);
            require(std::abs(renderedDp - c.expectedDpAt100) < 0.5,
                (QByteArray("unexpected rendered subtitle dp for ") + c.name).constData());
            require(valueFor(opts, "sub-scale") == "1.00",
                (QByteArray("sub-scale must stay untouched for PGS on ") + c.name).constData());
            require(valueFor(opts, "sub-scale-by-window") == "yes" && valueFor(opts, "sub-scale-with-window") == "yes",
                (QByteArray("window scaling flags stay consistent on ") + c.name).constData());
            // mpv offers styled ASS only the window's height or the picture's.
            require(valueFor(opts, "sub-ass-scale-with-window") == (scale < 80 ? "no" : "yes"),
                (QByteArray("ASS window scaling flag mismatch on ") + c.name).constData());
            if (!c.compact)
                require(scale == 100 && valueFor(opts, "sub-font-size") == "55",
                    (QByteArray("wide viewport must match baseline on ") + c.name).constData());

            // Viewer's own size setting multiplies text scale and keeps secondary/PGS parity.
            SubtitlePreferences larger = base;
            larger.scalePercent = 150;
            const auto dualOpts
                = MpvOptionProfile::subtitleOptions(larger, true, false, true, { c.width, c.height, 0 });
            require(valueFor(dualOpts, "sub-scale") == "1.50" && valueFor(dualOpts, "secondary-sub-scale") == "1.50",
                (QByteArray("viewer size setting must multiply both tracks on ") + c.name).constData());
            require(valueFor(dualOpts, "secondary-sub-pos") == "15",
                (QByteArray("secondary subtitle stays at top on ") + c.name).constData());
            require(valueFor(dualOpts, "sub-font-size") == valueFor(opts, "sub-font-size"),
                (QByteArray("viewport font size does not depend on viewer scale on ") + c.name).constData());
        }

        // Dragging a window reports every pixel. What mpv is told changes in steps.
        std::set<QByteArray> fontSizes;
        for (int width = 800; width <= 900; ++width)
            fontSizes.insert(valueFor(
                MpvOptionProfile::subtitleOptions(base, true, false, false, { width, 900, 0 }), "sub-font-size"));
        require(fontSizes.size() > 1 && fontSizes.size() < 10, "a dragged window sends an option for every pixel");

        // Controls lift sub-pos above the HUD and restore it afterwards without
        // moving the secondary subtitle or pushing a high user position down.
        const auto lifted = MpvOptionProfile::subtitleOptions(base, true, false, false, { 400, 920, 280 });
        require(valueFor(lifted, "sub-pos") == "69", "controls on 400x920 lift sub-pos above the HUD");
        const auto restored = MpvOptionProfile::subtitleOptions(base, true, false, false, { 400, 920, 0 });
        require(valueFor(restored, "sub-pos") == "95", "hiding controls restores resting sub-pos");
        const auto dualLifted = MpvOptionProfile::subtitleOptions(base, true, false, true, { 400, 920, 280 });
        require(valueFor(dualLifted, "sub-pos") == "69" && valueFor(dualLifted, "secondary-sub-pos") == "15",
            "controls lift primary subtitle while keeping secondary subtitle at top");
        SubtitlePreferences high = base;
        high.verticalPosition = 40;
        require(
            valueFor(MpvOptionProfile::subtitleOptions(high, true, false, false, { 400, 920, 280 }), "sub-pos") == "40",
            "a subtitle already above the HUD is not pushed down");
        require(SubtitleViewport(915, 412, 350).lowestPosition == 25,
            "very short windows clamp lifted sub-pos away from the top edge");

        // In a letter box, three lines or two stand whole in the bar, or all whole on the picture.
        const auto fitted = [&](int height, int clearance, bool dual = false, int scale = 100) {
            SubtitlePreferences prefs = base;
            prefs.scalePercent = scale;
            return MpvOptionProfile::subtitleOptions(
                prefs, true, false, dual, { 1600, height, clearance, 1600.0 / 900 });
        };
        const auto wide = fitted(1000, 0);
        require(valueFor(wide, "sub-use-margins") == "no" && valueFor(wide, "sub-ass-force-margins") == "no",
            "a bar lower than two lines takes no subtitles");
        require(valueFor(wide, "sub-pos") == "95", "they rest on the picture where they would rest in the window");
        // 5% of bar at each end: 60% of the window is 61% of the picture.
        require(valueFor(fitted(1000, 400), "sub-pos") == "61", "the controls are cleared on the picture's own scale");
        const auto tall = fitted(1500, 0, true);
        require(valueFor(tall, "sub-use-margins") == "yes", "a bar that holds two lines may have them");
        // The picture is 60% of 1500 high, and so is the text: 4.6% a line.
        const double bottom = valueFor(tall, "sub-pos").toDouble();
        require(bottom > 80 + 3 * 60 * 55.0 / 720 && bottom < 80 + 3.5 * 60 * 55.0 / 720,
            "three lines stand close under the picture, not at the end of the bar");
        const double top = valueFor(tall, "secondary-sub-pos").toDouble();
        require(top > 20 - 60 * 55.0 / 720 / 2 && top < 20, "and the second ones less than half a line above it");
        require(valueFor(fitted(1500, 0, false, 200), "sub-use-margins") == "no", "larger ones need a higher bar");
        SubtitlePreferences never = base;
        never.allowSubtitlesInBlackBars = false;
        require(valueFor(MpvOptionProfile::subtitleOptions(never, true, false, false, { 1600, 1500, 0, 1600.0 / 900 }),
                    "sub-use-margins")
                == "no",
            "the viewer's own choice against bars stands");
    }
    subtitlesKeepClearOfEdges();
    return 0;
}
