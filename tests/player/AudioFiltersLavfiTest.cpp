#include "app/AudioFilterSharing.h"
#include "player/AudioFilters.h"
#include "player/MpvOptionProfile.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUrl>

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <numbers>
#include <numeric>
#include <vector>

namespace {

using namespace Spool::AudioFilters;
using SpoolTests::require;
constexpr int Rate = 48000;
constexpr double Pi = std::numbers::pi;

struct Layout {
    const char *name;
    int channels;
};

constexpr Layout Stereo { "stereo", 2 };
constexpr Layout Layouts[] { Stereo, { "5.1", 6 }, { "7.1", 8 } };

void avCheck(int status, const char *context)
{
    if (status < 0) {
        char error[AV_ERROR_MAX_STRING_SIZE] {};
        av_strerror(status, error, sizeof(error));
        std::cerr << context << ": " << error << '\n';
        std::exit(EXIT_FAILURE);
    }
}

std::vector<float> render(const std::vector<float>& input, Layout layout, QString chain, double *bufferedMs = nullptr,
    std::optional<Layout> target = std::nullopt)
{
    auto freeGraph = [](AVFilterGraph *graph) { avfilter_graph_free(&graph); };
    auto freeFrame = [](AVFrame *frame) { av_frame_free(&frame); };
    auto graph = std::unique_ptr<AVFilterGraph, decltype(freeGraph)>(avfilter_graph_alloc(), freeGraph);
    auto frame = std::unique_ptr<AVFrame, decltype(freeFrame)>(av_frame_alloc(), freeFrame);
    require(graph && frame, "allocate offline lavfi graph and frame");
    graph->nb_threads = 1;
    const auto format = QByteArray("sample_rate=48000:sample_fmt=flt:time_base=1/48000:channel_layout=") + layout.name;
    AVFilterContext *source = nullptr;
    AVFilterContext *sink = nullptr;
    avCheck(avfilter_graph_create_filter(
                &source, avfilter_get_by_name("abuffer"), "source", format.constData(), nullptr, graph.get()),
        "create audio input");
    avCheck(
        avfilter_graph_create_filter(&sink, avfilter_get_by_name("abuffersink"), "sink", nullptr, nullptr, graph.get()),
        "create audio output");
    AVFilterInOut *inputs = avfilter_inout_alloc();
    AVFilterInOut *outputs = avfilter_inout_alloc();
    require(inputs && outputs, "allocate lavfi endpoints");
    outputs->name = av_strdup("in");
    outputs->filter_ctx = source;
    inputs->name = av_strdup("out");
    inputs->filter_ctx = sink;
    if (!chain.isEmpty())
        chain += u',';
    chain += QStringLiteral("aformat=sample_fmts=flt");
    const auto parsed = avfilter_graph_parse_ptr(graph.get(), chain.toUtf8().constData(), &inputs, &outputs, nullptr);
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    avCheck(parsed, chain.toUtf8().constData());
    avCheck(avfilter_graph_config(graph.get(), nullptr), "configure audio graph");

    const int outputChannels = target.value_or(layout).channels;
    std::vector<float> output;
    const auto drain = [&] {
        while (true) {
            const int result = av_buffersink_get_frame(sink, frame.get());
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
                break;
            avCheck(result, "read audio output");
            require(frame->ch_layout.nb_channels == outputChannels && frame->format == AV_SAMPLE_FMT_FLT,
                "the graph must match the expected speaker layout and produce packed float samples");
            const auto *samples = reinterpret_cast<const float *>(frame->data[0]);
            output.insert(output.end(), samples, samples + frame->nb_samples * outputChannels);
            av_frame_unref(frame.get());
        }
    };
    const auto samples = static_cast<int64_t>(input.size() / layout.channels);
    for (int64_t offset = 0; offset < samples; offset += 1024) {
        frame->format = AV_SAMPLE_FMT_FLT;
        frame->sample_rate = Rate;
        frame->pts = offset;
        const int size = static_cast<int>(std::min<int64_t>(samples - offset, 1024));
        frame->nb_samples = size;
        avCheck(av_channel_layout_from_string(&frame->ch_layout, layout.name), "set input layout");
        avCheck(av_frame_get_buffer(frame.get(), 0), "allocate input samples");
        std::memcpy(frame->data[0], input.data() + offset * layout.channels,
            frame->nb_samples * layout.channels * sizeof(float));
        avCheck(av_buffersrc_add_frame_flags(source, frame.get(), 0), "write audio frame");
        drain();
        if (bufferedMs) {
            const auto pending = offset + size - static_cast<int64_t>(output.size() / outputChannels);
            *bufferedMs = std::max(*bufferedMs, pending * 1000. / Rate);
        }
    }
    avCheck(av_buffersrc_close(source, samples, 0), "finish audio input");
    drain();
    return output;
}

double magnitude(const std::vector<float>& samples)
{
    double peak = 0;
    for (const float value : samples) {
        require(std::isfinite(value), "filtered audio samples must remain finite");
        peak = std::max(peak, std::abs(static_cast<double>(value)));
    }
    return peak;
}

double db(double amplitude)
{
    return 20 * std::log10(amplitude);
}

double loudnessRange(const std::vector<float>& samples, Layout layout, double *integrated = nullptr)
{
    // BS.1770 K-weighting at 48 kHz and three-second short-term windows,
    // with the EBU Tech 3342 absolute and relative gates.
    std::array<std::array<double, 4>, 8> state {};
    std::vector<double> blocks;
    double energy = 0;
    const auto biquad = [](double input, double *history, double b0, double b1, double b2, double a1, double a2) {
        const double result = input * b0 + history[0];
        history[0] = input * b1 - result * a1 + history[1];
        history[1] = input * b2 - result * a2;
        return result;
    };
    constexpr int Block = Rate / 10;
    for (std::size_t i = 0; i < samples.size() / layout.channels; ++i) {
        for (int c = 0; c < layout.channels; ++c) {
            if (c == 3)
                continue;
            const double shelf = biquad(samples[i * layout.channels + c], state[c].data(), 1.53512485958697,
                -2.69169618940638, 1.19839281085285, -1.69065929318241, 0.73248077421585);
            const double filtered = biquad(shelf, state[c].data() + 2, 1, -2, 1, -1.99004745483398, 0.99007225036621);
            energy += filtered * filtered * (c >= 4 ? 1.41 : 1);
        }
        if (i % Block == Block - 1) {
            blocks.push_back(energy / Block);
            energy = 0;
        }
    }
    if (integrated) {
        // The fixture stays above the absolute gate. Apply the BS.1770
        // relative gate to overlapping 400 ms K-weighted blocks.
        std::vector<double> gated;
        for (std::size_t i = 4; i <= blocks.size(); ++i) {
            const double power = std::accumulate(blocks.begin() + i - 4, blocks.begin() + i, 0.) / 4;
            if (power > std::pow(10., (-70 + 0.691) / 10.))
                gated.push_back(power);
        }
        require(!gated.empty(), "dialogue crosses the loudness gate");
        const double relative = 0.1 * std::accumulate(gated.begin(), gated.end(), 0.) / gated.size();
        std::erase_if(gated, [relative](double power) { return power < relative; });
        *integrated = -0.691 + 10 * std::log10(std::accumulate(gated.begin(), gated.end(), 0.) / gated.size());
    }
    std::vector<double> windows;
    constexpr std::size_t WindowBlocks = 30;
    for (std::size_t i = WindowBlocks; i <= blocks.size(); ++i) {
        const double average
            = std::accumulate(blocks.begin() + i - WindowBlocks, blocks.begin() + i, 0.) / WindowBlocks;
        if (average > std::pow(10., (-70 + 0.691) / 10.))
            windows.push_back(average);
    }
    require(!windows.empty(), "loudness signal exceeds the absolute gate");
    const double gate = 0.01 * std::accumulate(windows.begin(), windows.end(), 0.) / windows.size();
    std::erase_if(windows, [gate](double energy) { return energy < gate; });
    std::sort(windows.begin(), windows.end());
    return 10
        * std::log10(windows[static_cast<std::size_t>(0.95 * (windows.size() - 1))]
            / windows[static_cast<std::size_t>(0.10 * (windows.size() - 1))]);
}

std::vector<float> listeningSignal(Layout layout)
{
    std::vector<float> signal(24 * Rate * layout.channels);
    for (std::size_t n = 0; n < signal.size() / layout.channels; ++n) {
        const double t = static_cast<double>(n) / Rate;
        const double scene = std::array { 0.07, 0.22, 0.9, 0.37, 0.13, 0.75 }[static_cast<int>(t) / 4];
        const double syllable = std::pow(std::max(0., std::sin(2 * Pi * 3.1 * t)), 2);
        const double voice = syllable
            * (0.20 * std::sin(2 * Pi * 177 * t) + 0.16 * std::sin(2 * Pi * 813 * t)
                + 0.11 * std::sin(2 * Pi * 2191 * t));
        for (int c = 0; c < layout.channels; ++c) {
            const double music = 0.34 * std::sin(2 * Pi * 94 * t + c) + 0.14 * std::sin(2 * Pi * 349 * t + c)
                + 0.08 * std::sin(2 * Pi * 2600 * t);
            const double vocalMix = c == 2 ? 1. : c < 2 ? 0.6 : 0.07;
            signal[n * layout.channels + c] = static_cast<float>(scene * (0.65 * music + vocalMix * voice));
        }
    }
    return signal;
}

std::vector<float> edgeSignal(Layout layout)
{
    std::vector<float> signal(5 * Rate * layout.channels);
    for (int n = 0; n < 5 * Rate; ++n) {
        const double t = static_cast<double>(n) / Rate;
        const double sweep = 25 * (std::pow(18000. / 25, t - 3) - 1) / std::log(18000. / 25);
        float sample = 0;
        if (n == Rate)
            sample = 1;
        else if ((t >= 1.1 && t < 1.5) || (t >= 2.5 && t < 3))
            sample = static_cast<float>(0.8 * std::sin(2 * Pi * 997 * t));
        else if (t >= 3 && t < 4)
            sample = static_cast<float>(0.85 * std::sin(2 * Pi * sweep));
        else if (t >= 4 && t < 4.5)
            sample = static_cast<float>(0.98 * std::sin(Pi * n / 2 + Pi / 4));
        for (int c = 0; c < layout.channels; ++c)
            signal[n * layout.channels + c] = c == 3 ? 0 : sample; // LFE stays silent through unmute.
    }
    return signal;
}

double pumpingDepth(Layout layout, const QString& chain)
{
    constexpr int Length = 8 * Rate;
    constexpr int Window = Rate / 20;
    std::vector<float> input(Length * layout.channels);
    for (int n = 0; n < Length; ++n) {
        const double seconds = static_cast<double>(n) / Rate;
        const double beat = std::fmod(seconds, 0.5);
        const double kick = 0.60 * std::min(1., beat / 0.015) * std::exp(-beat / 0.08) * std::sin(2 * Pi * 60 * beat);
        const double pad = 0.075 * std::sin(2 * Pi * 1000 * seconds);
        for (int c : { 0, 1 })
            input[n * layout.channels + c] = static_cast<float>(pad + kick);
    }
    const auto output = render(input, layout, chain);
    double lo = std::numeric_limits<double>::infinity();
    double hi = -lo;
    for (int start = 2 * Rate; start + Window <= Length; start += Window) {
        std::complex<double> pad;
        for (int n = 0; n < Window; ++n)
            pad += static_cast<double>(output[(start + n) * layout.channels])
                * std::polar(1., 2 * Pi * 1000 * n / Rate);
        const double level = db(2 * std::abs(pad) / Window);
        lo = std::min(lo, level);
        hi = std::max(hi, level);
    }
    return hi - lo;
}

double truePeak(const std::vector<float>& output, Layout layout)
{
    // 4× interpolated peak, including intersample overshoot.
    return db(std::max(magnitude(output), magnitude(render(output, layout, QStringLiteral("aresample=192000")))));
}

void checkStereoMixerPeak(Profile profile)
{
    // PipeWire's unnormalised stereo matrix, with mix-lfe enabled. Missing
    // channels contribute zero, so the same matrix also checks a stereo graph.
    const auto fold = QStringLiteral("pan=stereo|FL=FL+0.707*FC+0.707*SL+0.707*BL+0.354*LFE"
                                     "|FR=FR+0.707*FC+0.707*SR+0.707*BR+0.354*LFE");
    for (const Layout layout : { Layout { "5.1(side)", 6 }, Layout { "7.1", 8 } }) {
        auto input = edgeSignal(layout);
        for (std::size_t i = 0; i < input.size(); i += layout.channels)
            input[i + 3] = input[i];
        for (const auto& filter : profile.filters) {
            if (!filter.tags.contains(QStringLiteral("night")))
                continue;
            profile.defaultStack.entries = { { filter.id, true } };
            const auto graph = composeStack(profile).graph(QString::fromLatin1(layout.name), QStringLiteral("stereo"));
            const double peak = truePeak(render(input, layout, graph + u',' + fold, nullptr, Stereo), Stereo);
            std::cout << layout.name << " | " << filter.name.toStdString() << " | stereo mixer: " << peak << " dBTP"
                      << std::endl;
            require(peak <= -0.1, "the downstream stereo mixer must remain at or below -0.1 dBTP");
        }
    }
}

double delayMs(const std::vector<float>& signal, Layout layout)
{
    const auto start = static_cast<std::size_t>(Rate * 0.975 * layout.channels);
    const auto stop = static_cast<std::size_t>(Rate * 1.075 * layout.channels);
    const auto peak = std::max_element(signal.cbegin() + start, signal.cbegin() + stop,
        [](float left, float right) { return std::abs(left) < std::abs(right); });
    require(std::abs(*peak) > 0.01, "the graph must pass the transient after silence");
    return (std::distance(signal.cbegin(), peak) / layout.channels - Rate) * 1000. / Rate;
}

double meanSquare(const std::vector<float>& samples, Layout layout, int channel, double first, double last)
{
    double energy = 0;
    for (int n = static_cast<int>(first * Rate); n < static_cast<int>(last * Rate); ++n) {
        const double sample = samples.at(n * layout.channels + channel);
        energy += sample * sample;
    }
    return energy / ((last - first) * Rate);
}

double referenceEq(const QJsonObject& preset, double frequency)
{
    // The EasyEffects APO (DR) modes use the Audio EQ Cookbook biquads.
    const auto evaluate = [frequency](double b0, double b1, double b2, double a0, double a1, double a2) {
        const auto z = std::polar(1., -2 * Pi * frequency / Rate);
        return std::abs((b0 + b1 * z + b2 * z * z) / (a0 + a1 * z + a2 * z * z));
    };
    double response = 1;
    for (const auto& band : preset) {
        const auto b = band.toObject();
        const auto type = b.value(QStringLiteral("type")).toString();
        const double angle = 2 * Pi * b.value(QStringLiteral("frequency")).toDouble() / Rate;
        const double cos = std::cos(angle);
        const double alpha = std::sin(angle) / (2 * b.value(QStringLiteral("q")).toDouble());
        const double a = std::pow(10., b.value(QStringLiteral("gain")).toDouble() / 40);
        if (type == QLatin1String("Hi-pass"))
            response *= evaluate((1 + cos) / 2, -(1 + cos), (1 + cos) / 2, 1 + alpha, -2 * cos, 1 - alpha);
        else if (type == QLatin1String("Bell"))
            response *= evaluate(1 + alpha * a, -2 * cos, 1 - alpha * a, 1 + alpha / a, -2 * cos, 1 - alpha / a);
        else {
            require(type == QLatin1String("Hi-shelf"), "reference covers every G2 EQ band");
            const double beta = 2 * std::sqrt(a) * alpha;
            response *= evaluate(a * ((a + 1) + (a - 1) * cos + beta), -2 * a * ((a - 1) + (a + 1) * cos),
                a * ((a + 1) + (a - 1) * cos - beta), (a + 1) - (a - 1) * cos + beta, 2 * ((a - 1) - (a + 1) * cos),
                (a + 1) - (a - 1) * cos - beta);
        }
    }
    return db(response);
}

} // namespace

SPOOL_TEST_MAIN("audio-filters-lavfi")
{
    QCoreApplication app(argc, argv);
    auto profile = defaults();
    using Options = Spool::MpvOptionProfile;
    const auto dryMatrix = QStringLiteral("aresample=ochl=stereo:rematrix_maxval=1000");
    checkStereoMixerPeak(profile);
    for (const auto layout : Layouts) {
        if (layout.channels <= Stereo.channels)
            continue;
        const auto probe = listeningSignal(layout);
        const auto masterPcm = render(probe, layout, dryMatrix, nullptr, Stereo);
        const auto bypass = composeStack(defaults()).graph(QStringLiteral("stereo"));
        require(Options::audioFilter(bypass.toUtf8(), false).isEmpty(), "an empty stack never installs an mpv graph");
        for (const auto platform :
            { Options::Platform::Desktop, Options::Platform::Android, Options::Platform::WebOS }) {
            const auto options = Options::applicationOptions(platform, false, {}, {}, {}, {}, {}, false, {});
            const bool normalizes = std::any_of(options.cbegin(), options.cend(),
                [](const auto& option) { return option.name == "audio-normalize-downmix" && option.value == "yes"; });
            const auto matrix = QStringLiteral("aresample=ochl=stereo:rematrix_maxval=%1").arg(normalizes ? 1 : 1000);
            require(render(probe, layout, matrix, nullptr, Stereo) == masterPcm,
                "bypass must be sample-exact against the master downmix");
        }
    }
    for (const auto layout : Layouts) {
        const auto mix = listeningSignal(layout);
        const auto speechBand = QStringLiteral("highpass=f=300,lowpass=f=3400");
        const auto dryDialogue = render(mix, layout, speechBand);
        double dialogueInput = 0;
        loudnessRange(dryDialogue, layout, &dialogueInput);
        const int dialogueChannel = layout.channels == 2 ? 0 : 2;
        const double quietInput = meanSquare(dryDialogue, layout, dialogueChannel, 0.5, 3.5);
        std::vector<float> dryStereoDialogue;
        double stereoDialogueInput = 0;
        if (layout.channels > Stereo.channels) {
            dryStereoDialogue = render(mix, layout, dryMatrix + u',' + speechBand, nullptr, Stereo);
            loudnessRange(dryStereoDialogue, Stereo, &stereoDialogueInput);
        }
        const auto edges = edgeSignal(layout);
        const double baseline = loudnessRange(mix, layout);
        double previous = baseline;
        for (const auto& filter : profile.filters) {
            profile.defaultStack.entries = { { filter.id, true } };
            const auto chain = activeChain(profile);
            const auto start = std::chrono::steady_clock::now();
            const auto program = render(mix, layout, chain);
            const double processing = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            double buffering = 0;
            const auto transient = render(edges, layout, chain, &buffering);
            const double peak = std::max(truePeak(program, layout), truePeak(transient, layout));
            const double latency = delayMs(transient, layout);
            const double lra = loudnessRange(program, layout);
            std::cout << layout.name << " | " << filter.name.toStdString() << " | " << buffering << " ms | "
                      << processing / 24 << " CPU/audio | " << baseline - lra << " LU reduction | " << peak << " dBTP"
                      << std::endl;
            require(
                transient.size() == edges.size() && program.size() == mix.size(), "filter graph must preserve timing");
            require(peak <= -0.1, "true peak must remain at or below -0.1 dBTP");
            require(buffering <= 20 && std::abs(latency) <= 20, "filter latency must be within 20 ms");
            require(meanSquare(transient, layout, 0, 2.7, 2.9) > 1e-5, "audio must resume after unmute");
            const bool night = filter.tags.contains(QStringLiteral("night"));
            if (layout.channels > Stereo.channels) {
                const auto fixedGraph = composeStack(profile).graph(QStringLiteral("stereo"));
                double fixedBuffering = 0;
                const auto fixedStereo = render(edges, layout, fixedGraph, &fixedBuffering, Stereo);
                const auto fixedProgram = render(mix, layout, fixedGraph, nullptr, Stereo);
                const double fixedPeak = std::max(truePeak(fixedStereo, Stereo), truePeak(fixedProgram, Stereo));
                std::cout << "  Stereo output graph: " << fixedPeak << " dBTP" << std::endl;
                require(fixedPeak <= -0.1, "a fixed stereo output folds surround before its final limiter");
                require(fixedBuffering <= 20 && fixedStereo.size() / 2 == edges.size() / layout.channels,
                    "fixed-stereo conversion stays within the buffering bound and preserves length");
                if (night) {
                    double stereoDialogueOutput = 0;
                    const auto foldedDialogue = render(fixedProgram, Stereo, speechBand);
                    loudnessRange(foldedDialogue, Stereo, &stereoDialogueOutput);
                    std::cout << "  Folded dialogue: " << stereoDialogueOutput - stereoDialogueInput << " LU change"
                              << std::endl;
                    require(
                        stereoDialogueOutput >= stereoDialogueInput && stereoDialogueOutput <= stereoDialogueInput + 3,
                        "dialogue stays at least as loud after the stereo fold");
                    require(meanSquare(foldedDialogue, Stereo, 0, 0.5, 3.5)
                            > meanSquare(dryStereoDialogue, Stereo, 0, 0.5, 3.5),
                        "quiet dialogue is lifted at the stereo output");
                }
            }
            if (night) {
                double dialogueOutput = 0;
                const auto dialogue = render(program, layout, speechBand);
                loudnessRange(dialogue, layout, &dialogueOutput);
                require(meanSquare(dialogue, layout, dialogueChannel, 0.5, 3.5) > quietInput,
                    "night mode lifts quiet dialogue");
                std::cout << "  Dialogue-band loudness: " << dialogueOutput - dialogueInput << " LU change"
                          << std::endl;
                require(dialogueOutput >= dialogueInput && dialogueOutput <= dialogueInput + 3,
                    "night mode keeps dialogue at least as loud, with no more than 3 LU of boost");
                require(pumpingDepth(layout, QStringLiteral("volume=1")) <= 0.25, "the dry music pad is steady");
                const double pumping = pumpingDepth(layout, chain);
                std::cout << "  Music envelope modulation: " << pumping << " dB" << std::endl;
                require(pumping <= 1.0, "the steady music pad must not pump more than 1 dB under a repeating kick");
                require(lra < previous - 0.25, "each Night preset must reduce the loudness range further");
                previous = lra;
            }
        }
        // Recreate the original high makeup and linked-normalizer definitions
        // through the same path as local, imported, and migrated user chains.
        auto custom = profile.filters.first();
        auto renderCustom = [&](const QString& definition, double *buffering = nullptr) {
            custom.chain = definition;
            Profile store;
            store.filters = { custom };
            store.defaultStack.entries = { { custom.id, true } };
            require(validateProfile(store).isEmpty(), "legacy user definition should still load");
            return render(edges, layout, activeChain(store), buffering);
        };
        const auto boosted = renderCustom(QStringLiteral("acompressor=makeup=31"));
        require(truePeak(boosted, layout) <= -0.1, "makeup=31 must not clip");
        double linkedBuffering = 0;
        double fixedBuffering = 0;
        const auto speech = QStringLiteral("speechnorm=e=12.5:r=0.0001:l=1");
        render(edges, layout, speech, &linkedBuffering);
        const auto normalized = renderCustom(speech, &fixedBuffering);
        require(linkedBuffering > 20 && fixedBuffering <= 20, "linked silence must no longer stall the output queue");
        require(normalized.size() == edges.size() && truePeak(normalized, layout) <= -0.1
                && meanSquare(normalized, layout, 0, 2.7, 2.9) > 1e-4,
            "legacy speech normalization must stay finite and recover after silence and mute");
    }

    const QUrl file = QUrl::fromLocalFile(QStringLiteral(TEST_MEDIA_DIR "/easyeffects-g2-3.json"));
    QString error;
    QStringList notes;
    const auto imported = Spool::AudioFilterSharing::readFile(file, error, &notes);
    const auto *bundled = profile.find(QString::fromLatin1(G2Id));
    require(
        imported && notes.size() == 3 && imported->chain == bundled->chain && imported->finalizer == bundled->finalizer,
        qPrintable(QStringLiteral("the bundled G2 chain must match the importer and disclose three approximations: ")
            + error));

    QFile fixture(file.toLocalFile());
    require(fixture.open(QIODevice::ReadOnly), "open G2 fixture");
    auto eq = QJsonDocument::fromJson(fixture.readAll())
                  .object()
                  .value(QStringLiteral("output"))
                  .toObject()
                  .value(QStringLiteral("equalizer#0"))
                  .toObject();
    const auto left = eq.value(QStringLiteral("left")).toObject();
    auto right = left;
    auto differentRightBand = right.value(QStringLiteral("band5")).toObject();
    differentRightBand.insert(QStringLiteral("gain"), -6);
    right.insert(QStringLiteral("band5"), differentRightBand);
    eq.insert(QStringLiteral("right"), right);
    eq.insert(QStringLiteral("split-channels"), true);
    notes.clear();
    const auto split = Spool::AudioFilterSharing::importEasyEffects(
        { { QStringLiteral("plugins_order"), QJsonArray { QStringLiteral("equalizer#0") } },
            { QStringLiteral("equalizer#0"), eq } },
        QStringLiteral("Split EQ"), notes, error);
    require(split && notes.isEmpty(), qPrintable(error));
    for (const auto& band : left) {
        const double frequency = band.toObject().value(QStringLiteral("frequency")).toDouble();
        std::vector<float> input(4 * Rate);
        for (int n = 0; n < 2 * Rate; ++n) {
            const float sample = static_cast<float>(0.01 * std::sin(2 * Pi * frequency * n / Rate));
            input[2 * n] = input[2 * n + 1] = sample;
        }
        const auto output = render(input, Stereo, split->chain);
        for (int c = 0; c < 2; ++c) {
            const double measured
                = 10 * std::log10(meanSquare(output, Stereo, c, 1, 2) / meanSquare(input, Stereo, c, 1, 2));
            require(std::abs(measured - referenceEq(c == 0 ? left : right, frequency)) <= 0.5,
                "imported band-centre response must match EasyEffects within 0.5 dB on either channel");
        }
    }
    return 0;
}
