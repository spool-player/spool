#include "AudioFilters.h"
#include "common/SavedChanges.h"

#include <QCoreApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>

#include <cmath>

namespace Spool::AudioFilters {
namespace {
    constexpr qsizetype MaximumChainLength = 2048;
    constexpr qsizetype MaximumSteps = 32;
    constexpr qsizetype MaximumFilters = MaximumChains;
    constexpr qsizetype MaximumSpeechSteps = 4;
    constexpr double MaximumGainDb = 30;
    constexpr qsizetype MaximumOutputs = MaximumOutputStacks;
    constexpr auto HeadroomLimiter = "alimiter=limit=0.68:attack=3:release=70:level=0:latency=1";
    constexpr auto SpeechReplacement = "acompressor=threshold=0.08:ratio=3:attack=12:release=400:makeup=1.4";
    constexpr auto NightLight = "acompressor=threshold=0.10:ratio=1.4:attack=650:release=1600:makeup=1.1:detection=rms";
    constexpr auto NightStandard
        = "mcompand=args='0.018,0.55 5 -80/-80,-24/-24,0/-10 320|0.024,0.5 5 -80/-80,-28/-28,0/-12 0'";
    constexpr auto NightStrong
        = "highpass=f=32:t=q:w=0.7071,equalizer=f=2000:t=q:w=0.8:g=2:c=FC,"
          "mcompand=args='0.012,0.55 5 -80/-80,-32/-32,0/-19 320|0.020,0.48 5 -80/-80,-34/-34,0/-20 0'";
    constexpr auto NightMaximum
        = "highpass=f=40:t=q:w=0.7071,equalizer=f=2000:t=q:w=0.8:g=4:c=FC,"
          "mcompand=args='0.014,0.74 5 -80/-80,-39/-39,0/-27 150|0.009,0.58 5 -80/-80,-42/-42,0/-30 500|"
          "0.035,0.58 5 -80/-80,-43/-43,0/-31 3200|0.025,0.44 5 -80/-80,-40/-40,0/-29 0'";
    constexpr auto SpeakerEqChain = "highpass=f=50:p=2:t=q:w=0.7071,"
                                    "equalizer=f=60:t=q:w=1.4:g=-4,"
                                    "equalizer=f=98:t=q:w=6.0:g=-9,"
                                    "equalizer=f=131:t=q:w=2.5:g=-11,"
                                    "equalizer=f=850:t=q:w=3.0:g=-1,"
                                    "equalizer=f=2000:t=q:w=2.0:g=5,"
                                    "equalizer=f=3200:t=q:w=2.5:g=4.5,"
                                    "equalizer=f=4200:t=q:w=2.0:g=3.5,"
                                    "treble=f=7500:t=q:w=0.6667:g=3";

    QString message(const char *source)
    {
        return QCoreApplication::translate("AudioFilters", source);
    }

    struct Option {
        QString name;
        double minimum;
        double maximum;
        QStringList choices {};

        bool accepts(const QString& value) const
        {
            if (!choices.isEmpty())
                return choices.contains(value);
            static const QRegularExpression number(QStringLiteral(R"(\A-?(?:[0-9]+(?:\.[0-9]+)?|\.[0-9]+)\z)"));
            if (value.size() > 18 || !number.match(value).hasMatch())
                return false;
            bool ok = false;
            const double parsed = value.toDouble(&ok);
            return ok && parsed >= minimum && parsed <= maximum;
        }
    };

    const QHash<QString, QList<Option>>& allowedOptions()
    {
        static const auto options = [] {
            const QList<Option> frequency { { QStringLiteral("f"), 1, 24000 },
                { QStringLiteral("t"), 0, 0,
                    { QStringLiteral("q"), QStringLiteral("h"), QStringLiteral("s"), QStringLiteral("k") } },
                { QStringLiteral("w"), 0.01, 100 } };
            auto pass = frequency;
            pass.append({ QStringLiteral("p"), 0, 0, { QStringLiteral("1"), QStringLiteral("2") } });
            auto gain = frequency;
            gain.append({ QStringLiteral("g"), -30, 30 });
            const Option channels { QStringLiteral("c"), 0, 0,
                { QStringLiteral("FL"), QStringLiteral("FR"), QStringLiteral("FC") } };
            pass.append(channels);
            gain.append(channels);
            auto band = frequency;
            band.append(channels);
            return QHash<QString, QList<Option>> {
                { QStringLiteral("dialoguenhance"),
                    { { QStringLiteral("original"), 0, 1 }, { QStringLiteral("enhance"), 0, 3 },
                        { QStringLiteral("voice"), 2, 32 } } },
                { QStringLiteral("acompressor"),
                    { { QStringLiteral("level_in"), 0.015625, 64 }, { QStringLiteral("threshold"), 0.00097563, 1 },
                        { QStringLiteral("ratio"), 1, 20 }, { QStringLiteral("attack"), 0.01, 2000 },
                        { QStringLiteral("release"), 0.01, 9000 }, { QStringLiteral("makeup"), 1, 64 },
                        { QStringLiteral("knee"), 1, 8 }, { QStringLiteral("mix"), 0, 1 },
                        { QStringLiteral("link"), 0, 0, { QStringLiteral("average"), QStringLiteral("maximum") } },
                        { QStringLiteral("detection"), 0, 0, { QStringLiteral("peak"), QStringLiteral("rms") } } } },
                { QStringLiteral("highpass"), pass },
                { QStringLiteral("lowpass"), pass },
                { QStringLiteral("bandpass"), band },
                { QStringLiteral("bandreject"), band },
                { QStringLiteral("allpass"), band },
                { QStringLiteral("equalizer"), gain },
                { QStringLiteral("bass"), gain },
                { QStringLiteral("treble"), gain },
                { QStringLiteral("lowshelf"), gain },
                { QStringLiteral("highshelf"), gain },
                { QStringLiteral("aexciter"),
                    { { QStringLiteral("level_in"), 0, 4 }, { QStringLiteral("level_out"), 0, 4 },
                        { QStringLiteral("amount"), 0, 2 }, { QStringLiteral("drive"), 0.1, 10 },
                        { QStringLiteral("blend"), -10, 10 }, { QStringLiteral("freq"), 2000, 12000 },
                        { QStringLiteral("ceil"), 9999, 20000 } } },
                { QStringLiteral("speechnorm"),
                    { { QStringLiteral("p"), 0, 1 }, { QStringLiteral("e"), 1, 50 }, { QStringLiteral("c"), 1, 50 },
                        { QStringLiteral("t"), 0, 1 }, { QStringLiteral("r"), 0, 1 }, { QStringLiteral("f"), 0, 1 },
                        { QStringLiteral("l"), 0, 0, { QStringLiteral("0"), QStringLiteral("1") } } } },
                { QStringLiteral("alimiter"),
                    { { QStringLiteral("level_in"), 0.015625, 64 }, { QStringLiteral("level_out"), 0.015625, 64 },
                        { QStringLiteral("limit"), 0.0625, 1 }, { QStringLiteral("attack"), 0.1, 80 },
                        { QStringLiteral("release"), 1, 1000 },
                        { QStringLiteral("level"), 0, 0, { QStringLiteral("0"), QStringLiteral("1") } },
                        { QStringLiteral("latency"), 0, 0, { QStringLiteral("0"), QStringLiteral("1") } } } },
                { QStringLiteral("volume"), { { QStringLiteral("volume"), 0, 16 } } },
            };
        }();
        return options;
    }

    // Return the largest output-channel gain. '<' normalizes its coefficients.
    std::optional<double> panGain(const QString& arguments)
    {
        static const QHash<QString, QStringList> layouts {
            { QStringLiteral("mono"), { QStringLiteral("FC") } },
            { QStringLiteral("stereo"), { QStringLiteral("FL"), QStringLiteral("FR") } },
            { QStringLiteral("2.1"), { QStringLiteral("FL"), QStringLiteral("FR"), QStringLiteral("LFE") } },
            { QStringLiteral("3.0"), { QStringLiteral("FL"), QStringLiteral("FR"), QStringLiteral("FC") } },
            { QStringLiteral("5.1"),
                { QStringLiteral("FL"), QStringLiteral("FR"), QStringLiteral("FC"), QStringLiteral("LFE"),
                    QStringLiteral("BL"), QStringLiteral("BR") } },
            { QStringLiteral("7.1"),
                { QStringLiteral("FL"), QStringLiteral("FR"), QStringLiteral("FC"), QStringLiteral("LFE"),
                    QStringLiteral("BL"), QStringLiteral("BR"), QStringLiteral("SL"), QStringLiteral("SR") } },
        };
        const QStringList parts = arguments.split(u'|');
        const auto channels = layouts.value(parts.first());
        if (parts.size() < 2 || channels.isEmpty() || parts.size() > channels.size() + 1)
            return std::nullopt;

        static const QRegularExpression output(QStringLiteral(R"(\A(FL|FR|FC|LFE|BL|BR|SL|SR|c[0-7])([=<])(.+)\z)"));
        static const QRegularExpression term(
            QStringLiteral(R"(\A(?:([0-9]{1,2}(?:\.[0-9]{1,8})?)\*)?(FL|FR|FC|LFE|BL|BR|SL|SR|c[0-7])\z)"));
        QSet<qsizetype> outputs;
        std::optional<bool> numberedInputs;
        double maximum = 1;
        for (const QString& part : parts.sliced(1)) {
            const auto target = output.match(part);
            if (!target.hasMatch())
                return std::nullopt;
            const QString channel = target.captured(1);
            const qsizetype index = channel.startsWith(u'c') ? channel.sliced(1).toInt() : channels.indexOf(channel);
            if (index < 0 || index >= channels.size() || outputs.contains(index))
                return std::nullopt;
            outputs.insert(index);

            const auto inputs = target.captured(3).split(u'+');
            if (inputs.size() > 8)
                return std::nullopt;
            QSet<QString> seen;
            double gain = 0;
            for (const QString& input : inputs) {
                const auto match = term.match(input);
                if (!match.hasMatch() || match.captured(1).toDouble() > 8)
                    return std::nullopt;
                const QString source = match.captured(2);
                const bool numbered = source.startsWith(u'c');
                if ((numberedInputs && *numberedInputs != numbered) || seen.contains(source))
                    return std::nullopt;
                numberedInputs = numbered;
                seen.insert(source);
                gain += match.capturedLength(1) ? match.captured(1).toDouble() : 1;
            }
            if (target.captured(2) == QLatin1String("="))
                maximum = std::max(maximum, gain);
        }
        return maximum;
    }

    bool boundedText(const QJsonValue& value, qsizetype length)
    {
        if (!value.isString() || value.toString().size() > length)
            return false;
        const QString text = value.toString();
        return std::none_of(text.cbegin(), text.cend(), [](QChar ch) {
            const auto code = ch.unicode();
            return ch.category() == QChar::Other_Control || (code >= 0x202a && code <= 0x202e)
                || (code >= 0x2066 && code <= 0x2069);
        });
    }

    struct ChainBudget {
        qsizetype steps = 0;
        qsizetype speechSteps = 0;
        double gainDb = 0;

        void addGain(double linear)
        {
            gainDb += 20 * std::log10(std::max(1., linear));
        }
    };

    bool validateMultiband(const QString& arguments, ChainBudget& budget)
    {
        // mcompand's own grammar uses commas, which requires a quoted option.
        // Restrict it to bounded, attenuating transfer curves with ordered crossovers.
        static const QRegularExpression band(QStringLiteral(
            R"(\A(0\.[0-9]{1,4}),(0\.[0-9]{1,4}|[12](?:\.[0-9]{1,3})?) ([1-9]) (-[0-9]{1,2}/-[0-9]{1,2}(?:,-?[0-9]{1,2}/-?[0-9]{1,2}){1,5}) ([0-9]{1,4})\z)"));
        if (!arguments.startsWith(QLatin1String("args='")) || !arguments.endsWith(u'\''))
            return false;
        const auto bands = arguments.sliced(6, arguments.size() - 7).split(u'|');
        if (bands.size() < 2 || bands.size() > 4)
            return false;
        int lastCrossover = 0;
        for (qsizetype index = 0; index < bands.size(); ++index) {
            const auto parsed = band.match(bands[index]);
            if (!parsed.hasMatch() || parsed.captured(1).toDouble() < 0.001 || parsed.captured(2).toDouble() < 0.05)
                return false;
            const int crossover = parsed.captured(5).toInt();
            if (index == bands.size() - 1 ? crossover != 0 : crossover <= lastCrossover || crossover > 3800)
                return false;
            lastCrossover = crossover;
            int lastInput = -100;
            for (const auto& point : parsed.captured(4).split(u',')) {
                const auto gains = point.split(u'/');
                const int input = gains[0].toInt();
                const int output = gains[1].toInt();
                if (input <= lastInput || input > 0 || output > input)
                    return false;
                lastInput = input;
            }
            if (lastInput != 0)
                return false;
        }
        // Charge each band against the processing budget.
        budget.steps += bands.size() - 1;
        return budget.steps <= MaximumSteps;
    }

    QString validateChainPart(const QString& chain, ChainBudget& budget)
    {
        if (chain.isEmpty() || chain.size() > MaximumChainLength)
            return message("Enter an audio chain of at most 2048 characters.");
        const auto steps = chainSteps(chain);
        budget.steps += steps.size();
        if (budget.steps > MaximumSteps)
            return message("An audio chain can contain at most 32 steps, including finalizers.");
        static const QRegularExpression characters(QStringLiteral(R"(\A[a-zA-Z0-9_.,:=|<*+\-]+\z)"));
        const auto& allowed = allowedOptions();
        for (const QString& step : steps) {
            const qsizetype separator = step.indexOf(u'=');
            const QString name = separator < 0 ? step : step.left(separator);
            const QString arguments = separator < 0 ? QString() : step.sliced(separator + 1);
            if (name == QLatin1String("mcompand")) {
                if (!validateMultiband(arguments, budget))
                    return message("Invalid multiband compressor curve, timing, or crossover.");
                continue;
            }
            if (!characters.match(step).hasMatch())
                return message(
                    "Use plain filter options without spaces, quotes, escapes, or graph labels and separators.");
            if (name == QLatin1String("pan")) {
                const auto gain = panGain(arguments);
                if (!gain)
                    return message("Invalid pan layout or channel expression.");
                budget.addGain(*gain);
            } else {
                const auto options = allowed.constFind(name);
                if (options == allowed.cend())
                    return message("Unsupported audio filter: %1").arg(name);
                QHash<QString, QString> values;
                if (separator >= 0 && name == QLatin1String("volume") && !arguments.contains(u'=')) {
                    if (!options->first().accepts(arguments))
                        return message("Volume must be a number between 0 and 16.");
                    values.insert(QStringLiteral("volume"), arguments);
                } else if (separator >= 0) {
                    for (const QString& argument : arguments.split(u':')) {
                        const qsizetype equals = argument.indexOf(u'=');
                        if (equals <= 0)
                            return message("Use named options for %1.").arg(name);
                        const QString key = argument.left(equals);
                        const auto option = std::find_if(options->cbegin(), options->cend(),
                            [&key](const Option& candidate) { return candidate.name == key; });
                        const QString value = argument.sliced(equals + 1);
                        if (option == options->cend() || values.contains(key) || !option->accepts(value))
                            return message("Invalid, repeated, or unsupported option %1 for %2.").arg(key, name);
                        values.insert(key, value);
                    }
                }
                const auto number = [&values](const char *key, double fallback) {
                    const auto it = values.constFind(QLatin1String(key));
                    return it == values.cend() ? fallback : it->toDouble();
                };
                if (values.value(QStringLiteral("t")) == QLatin1String("s") && number("w", 1) > 1)
                    return message("A slope width (t=s) must be at most 1.");
                if (name == QLatin1String("highpass") || name == QLatin1String("lowpass")
                    || name == QLatin1String("bass") || name == QLatin1String("treble")
                    || name.endsWith(QLatin1String("shelf"))) {
                    const bool shelf = name == QLatin1String("bass") || name == QLatin1String("treble")
                        || name.endsWith(QLatin1String("shelf"));
                    const double width = number("w", shelf ? 0.5 : 0.707);
                    const double frequency = number("f",
                        name == QLatin1String("bass")          ? 100
                            : name == QLatin1String("lowpass") ? 500
                                                               : 3000);
                    const auto type = values.value(QStringLiteral("t"));
                    double q = width;
                    if (type == QLatin1String("h"))
                        q = frequency / width;
                    else if (type == QLatin1String("k"))
                        q = frequency / (1000 * width);
                    else if (type == QLatin1String("s"))
                        q = std::sqrt(0.5);
                    budget.addGain(std::sqrt(2.) * q);
                }
                if (name == QLatin1String("speechnorm") || name == QLatin1String("dialoguenhance"))
                    ++budget.speechSteps;
                // Count positive gains without credit for attenuation elsewhere. A
                // cut may affect other frequencies or come after a clipping stage.
                budget.addGain(number("volume", 1));
                budget.addGain(number("level_in", 1));
                budget.addGain(number("level_out", 1));
                budget.addGain(number("makeup", 1));
                budget.gainDb += std::max(0., number("g", 0));
                if (name == QLatin1String("dialoguenhance"))
                    budget.addGain(number("original", 1) + number("enhance", 1));
                if (name == QLatin1String("alimiter") && number("level", 1) == 1)
                    budget.addGain(1 / number("limit", 1));
            }
            if (budget.speechSteps > MaximumSpeechSteps)
                return message(
                    "An audio chain can contain at most four speech normalization or dialogue enhancement steps.");
            if (budget.gainDb > MaximumGainDb)
                return message("Combined audio filter boosts must stay within 30 dB.");
        }
        return {};
    }

    QString validateFilterChain(const Filter& filter, ChainBudget& budget)
    {
        const auto error = validateChainPart(filter.chain, budget);
        return error.isEmpty() && !filter.finalizer.isEmpty() ? validateChainPart(filter.finalizer, budget) : error;
    }
}

QString validateChain(const QString& chain)
{
    ChainBudget budget;
    return validateChainPart(chain, budget);
}

QStringList chainSteps(const QString& chain)
{
    QStringList steps;
    qsizetype start = 0;
    bool quoted = false;
    for (qsizetype i = 0; i < chain.size(); ++i) {
        if (chain[i] == u'\'')
            quoted = !quoted;
        if (chain[i] == u',' && !quoted) {
            steps.append(chain.sliced(start, i - start));
            start = i + 1;
        }
    }
    if (!chain.isEmpty())
        steps.append(chain.sliced(start));
    return steps;
}

QJsonObject Filter::definition() const
{
    return { { QStringLiteral("name"), name }, { QStringLiteral("description"), description },
        { QStringLiteral("author"), author }, { QStringLiteral("version"), version },
        { QStringLiteral("tags"), QJsonArray::fromStringList(tags) }, { QStringLiteral("chain"), chain },
        { QStringLiteral("finalizer"), finalizer } };
}

QJsonObject Filter::toJson() const
{
    auto result = definition();
    result.insert(QStringLiteral("id"), id);
    result.insert(QStringLiteral("starred"), starred);
    return result;
}

std::optional<Filter> Filter::fromDefinition(const QJsonObject& object, QString& error)
{
    const auto name = object.value(QStringLiteral("name"));
    const auto description = object.value(QStringLiteral("description"));
    const auto author = object.value(QStringLiteral("author"));
    const auto version = object.value(QStringLiteral("version"));
    const auto tags = object.value(QStringLiteral("tags"));
    const auto chain = object.value(QStringLiteral("chain"));
    const auto finalizer = object.value(QStringLiteral("finalizer"));
    if (!boundedText(name, 80) || name.toString().trimmed().isEmpty() || !boundedText(description, 300)
        || !boundedText(author, 80) || !boundedText(version, 24) || !tags.isArray() || tags.toArray().size() > 8
        || !chain.isString() || !finalizer.isString()) {
        error = message("Enter a name and keep the description, author, version, and tags within their limits.");
        return std::nullopt;
    }
    Filter result { {}, name.toString(), description.toString(), author.toString(), version.toString(), {},
        chain.toString(), finalizer.toString() };
    for (const auto& tag : tags.toArray()) {
        if (!boundedText(tag, 24) || tag.toString().trimmed().isEmpty()) {
            error = message("Each tag must contain 1 to 24 characters.");
            return std::nullopt;
        }
        result.tags.append(tag.toString());
    }
    ChainBudget budget;
    error = validateFilterChain(result, budget);
    if (!error.isEmpty())
        return std::nullopt;
    return result;
}

QString applyChanges(const QString& saved, const QString& before, const QString& now)
{
    const auto parse = [](const QString& json) { return QJsonDocument::fromJson(json.toUtf8()).object(); };
    const auto there = parse(saved), old = parse(before), here = parse(now);
    const auto filters = QStringLiteral("filters");
    auto merged = SavedChanges::apply(there, old, here, true);
    merged.insert(filters,
        SavedChanges::apply(
            there.value(filters).toArray(), old.value(filters).toArray(), here.value(filters).toArray()));
    // A stack changed here may name a chain removed there, or the other way round.
    QStringList chains;
    for (const auto& filter : merged.value(filters).toArray())
        chains.append(filter[QStringLiteral("id")].toString());
    const auto prune = [&chains](QJsonValueRef stack) {
        auto rows = stack.toArray();
        for (auto row = rows.begin(); row != rows.end();)
            row = chains.contains((*row).toObject()[QStringLiteral("id")].toString()) ? row + 1 : rows.erase(row);
        stack = rows;
    };
    prune(merged[QStringLiteral("default")]);
    auto outputs = merged.value(QStringLiteral("outputs")).toObject();
    for (QJsonValueRef output : outputs) {
        auto changed = output.toObject();
        prune(changed[QStringLiteral("stack")]);
        output = changed;
    }
    merged.insert(QStringLiteral("outputs"), outputs);
    QString error;
    const auto profile = decodeProfile(QString::fromUtf8(QJsonDocument(merged).toJson(QJsonDocument::Compact)), error);
    return profile ? encodeProfile(*profile) : now;
}

QString outputKey(const QString& device)
{
    // PulseAudio and PipeWire expose the same sink/node name on pipewire-pulse.
    // Keep the existing Pulse spelling as the persistent key, not as an AO choice.
    constexpr auto PipeWire = QLatin1StringView("pipewire/");
    return device.startsWith(PipeWire) ? QStringLiteral("pulse/") + device.sliced(PipeWire.size()) : device;
}

const Stack& Profile::stack(const QString& output) const
{
    const auto match = outputs.constFind(outputKey(output));
    return match == outputs.cend() ? defaultStack : match.value();
}

const Filter *Profile::find(const QString& id) const
{
    const auto match
        = std::find_if(filters.cbegin(), filters.cend(), [&id](const auto& filter) { return filter.id == id; });
    return match == filters.cend() ? nullptr : &*match;
}

QString validateProfile(const Profile& profile)
{
    if (profile.filters.size() > MaximumFilters || profile.outputs.size() > MaximumOutputs)
        return message("The audio filter store can contain at most 64 chains and 32 output stacks.");

    QHash<QString, const Filter *> filters;
    for (const Filter& filter : profile.filters) {
        const QUuid uuid(filter.id);
        if (uuid.isNull() || uuid.toString(QUuid::WithoutBraces) != filter.id || filters.contains(filter.id))
            return message("The store contains an invalid or duplicate chain identifier.");
        filters.insert(filter.id, &filter);
        QString error;
        if (!Filter::fromDefinition(filter.definition(), error))
            return error;
    }

    const auto validateStack = [&filters](const Stack& stack) -> QString {
        QSet<QString> seen;
        ChainBudget active;
        for (const auto& entry : stack.entries) {
            const auto *filter = filters.value(entry.id);
            if (!filter || seen.contains(entry.id))
                return message("A stack contains a missing or repeated chain.");
            seen.insert(entry.id);
            if (entry.enabled) {
                const auto error = validateFilterChain(*filter, active);
                if (!error.isEmpty())
                    return error;
            }
        }
        return {};
    };
    if (const auto error = validateStack(profile.defaultStack); !error.isEmpty())
        return error;
    for (auto it = profile.outputs.cbegin(); it != profile.outputs.cend(); ++it) {
        if (it.key().isEmpty() || !boundedText(it.key(), 256) || !boundedText(it->description, 160))
            return message("An audio output has an invalid identifier or description.");
        if (const auto error = validateStack(it.value()); !error.isEmpty())
            return error;
    }
    if (encodeProfile(profile).toUtf8().size() > MaximumProfileBytes)
        return message("The audio filter store exceeds its size limit.");
    return {};
}

QList<BudgetNote> disableOverBudget(Profile& profile)
{
    QHash<QString, const Filter *> filters;
    for (const Filter& filter : profile.filters)
        filters.insert(filter.id, &filter);
    QList<BudgetNote> notes;
    const auto fit = [&](const QString& output, Stack& stack) {
        ChainBudget active;
        for (auto& entry : stack.entries) {
            const auto *filter = filters.value(entry.id);
            if (!entry.enabled || !filter)
                continue;
            auto trial = active;
            const auto error = validateFilterChain(*filter, trial);
            if (error.isEmpty()) {
                active = trial;
                continue;
            }
            entry.enabled = false;
            const auto reason = trial.gainDb > MaximumGainDb
                ? QCoreApplication::translate("AudioFilters", "the combined boost would exceed 30 dB")
                : trial.speechSteps > MaximumSpeechSteps
                ? QCoreApplication::translate("AudioFilters", "the stack would have more than four speech steps")
                : trial.steps > MaximumSteps
                ? QCoreApplication::translate("AudioFilters", "the stack would have more than 32 steps")
                : error;
            notes.append({ output, entry.id, reason });
        }
    };
    fit({}, profile.defaultStack);
    for (auto it = profile.outputs.begin(); it != profile.outputs.end(); ++it)
        fit(it.key(), *it);
    return notes;
}

Profile defaults(bool legacyNightMode)
{
    Profile profile;
    profile.filters = {
        { QStringLiteral("f550763b-cc6d-493f-b5df-fac39ab83fe5"), message("Night mode · Light"),
            message("Gentle slow RMS compression with low CPU cost."), QStringLiteral("Spool"), QStringLiteral("3"),
            { QStringLiteral("night") }, QString::fromLatin1(NightLight) + QStringLiteral(",volume=1.16"), {} },
        { QString::fromLatin1(NightModeId), message("Night mode · Standard"),
            message("Separate bass and mid/treble compression for mixed viewing, with moderate CPU cost."),
            QStringLiteral("Spool"), QStringLiteral("4"), { QStringLiteral("night") },
            QString::fromLatin1(NightStandard) + QStringLiteral(",volume=1.65"), {}, true },
        { QStringLiteral("90eaeace-84ee-47b7-827f-bfca3d70ca8f"), message("Night mode · Strong"),
            message("Rumble cut, centre-channel presence, and two-band compression, with moderate CPU cost."),
            QStringLiteral("Spool"), QStringLiteral("3"), { QStringLiteral("night") },
            QString::fromLatin1(NightStrong) + QStringLiteral(",volume=2.65"), {} },
        { QStringLiteral("c532e7a9-3872-4179-8522-e392efcf5eb5"), message("Night mode · Maximum"),
            message("Rumble cut, centre-channel presence, four-band compression with slow bass release, at the highest "
                    "CPU cost."),
            QStringLiteral("Spool"), QStringLiteral("3"), { QStringLiteral("night") },
            QString::fromLatin1(NightMaximum) + QStringLiteral(",volume=4"), {} },
        { QString::fromLatin1(SpeakerEqId), message("Living-room speaker EQ"),
            message("Rumble cut and equalization from the old Night mode, for the original living-room speakers."),
            QStringLiteral("Sacha"), QStringLiteral("1"), { QStringLiteral("speakers"), QStringLiteral("eq") },
            QString::fromLatin1(SpeakerEqChain), {} },
        { QString::fromLatin1(G2Id), message("G2 speakers"),
            message("G2 3 speaker EQ with approximate bass enhancement, excitation and limiting."),
            QStringLiteral("Sacha"), QStringLiteral("1"), { QStringLiteral("speakers"), QStringLiteral("eq") },
            QStringLiteral("highpass=f=38:t=q:w=0.707107,bass=f=70:t=q:w=0.707107:g=1.75,"
                           "highpass=f=38:t=q:w=0.707107,equalizer=f=60:t=q:w=1.4:g=1.5,equalizer=f=98:t=q:w=8:g=-12.5,"
                           "equalizer=f=131:t=q:w=2.5:g=-10,equalizer=f=850:t=q:w=3:g=-2,equalizer=f=2000:t=q:w=2:g=3,"
                           "equalizer=f=4200:t=q:w=2:g=2.5,highshelf=f=7500:t=q:w=0.666667:g=2,"
                           "aexciter=amount=0.501187:drive=8.5:blend=-10:freq=7500:ceil=16000"),
            QStringLiteral("alimiter=limit=0.891251:attack=5:release=20:level=0:latency=1") },
    };
    profile.defaultStack.entries.append({ QString::fromLatin1(NightModeId), legacyNightMode });
    if (legacyNightMode)
        profile.defaultStack.entries.append({ QString::fromLatin1(SpeakerEqId), true });
    return profile;
}

namespace {
    QJsonArray encodeStack(const Stack& stack)
    {
        QJsonArray entries;
        for (const auto& entry : stack.entries)
            entries.append(
                QJsonObject { { QStringLiteral("id"), entry.id }, { QStringLiteral("enabled"), entry.enabled } });
        return entries;
    }

    bool decodeStack(const QJsonValue& serialized, Stack& stack)
    {
        if (!serialized.isArray() || serialized.toArray().size() > MaximumFilters)
            return false;
        for (const auto& item : serialized.toArray()) {
            const auto entry = item.toObject();
            const auto id = entry.value(QStringLiteral("id"));
            const auto enabled = entry.value(QStringLiteral("enabled"));
            if (!id.isString() || !enabled.isBool())
                return false;
            stack.entries.append({ id.toString(), enabled.toBool() });
        }
        return true;
    }

    void refreshFactoryNightPresets(Profile& profile)
    {
        // The store contains full editable definitions. Replace only the previous
        // factory processing text, never a custom chain or finalizer.
        static constexpr struct {
            const char *id;
            const char *firstChain;
            const char *lastChain;
        } PreviousPresets[] {
            { "f550763b-cc6d-493f-b5df-fac39ab83fe5",
                "acompressor=threshold=0.14:ratio=1.7:attack=9:release=300:makeup=1.1:detection=peak:link=maximum",
                NightLight },
            { NightModeId,
                "acompressor=threshold=0.08:ratio=2.7:attack=7:release=420:makeup=1.35:detection=peak:link=maximum",
                NightStandard },
            { "90eaeace-84ee-47b7-827f-bfca3d70ca8f",
                "highpass=f=32:t=q:w=0.7071,equalizer=f=2000:t=q:w=0.8:g=2:c=FC,"
                "mcompand=args='0.012,0.55 5 -80/-80,-32/-32,0/-19 320|0.007,0.35 5 -80/-80,-34/-34,0/-20 0',"
                "acompressor=threshold=0.05:ratio=3:attack=15:release=650:makeup=1.6:detection=peak:link=maximum",
                NightStrong },
            { "c532e7a9-3872-4179-8522-e392efcf5eb5",
                "highpass=f=40:t=q:w=0.7071,equalizer=f=2000:t=q:w=0.8:g=4:c=FC,"
                "mcompand=args='0.014,0.74 5 -80/-80,-39/-39,0/-27 150|0.009,0.58 5 -80/-80,-42/-42,0/-30 500|"
                "0.006,0.44 5 -80/-80,-43/-43,0/-31 3200|0.005,0.36 5 -80/-80,-40/-40,0/-29 0',"
                "acompressor=threshold=0.028:ratio=5:attack=10:release=800:makeup=2:detection=peak:link=maximum",
                NightMaximum },
        };
        const auto builtins = defaults();
        for (auto& filter : profile.filters) {
            for (const auto& previous : PreviousPresets) {
                if (filter.id == QLatin1String(previous.id)
                    && (filter.chain == QLatin1String(previous.firstChain)
                        || filter.chain == QLatin1String(previous.lastChain))
                    && filter.finalizer.isEmpty()) {
                    const auto *replacement = builtins.find(filter.id);
                    filter.chain = replacement->chain;
                    filter.description = replacement->description;
                    filter.version = replacement->version;
                    break;
                }
            }
        }
    }

    void migrateBuiltins(Profile& profile)
    {
        const auto builtins = defaults();
        const auto nightId = QString::fromLatin1(NightModeId);
        const QString legacyChain
            = QStringLiteral("pan=stereo|FL<0.5*FL+1.0*FC+0.25*BL|FR<0.5*FR+1.0*FC+0.25*BR,"
                             "dialoguenhance=original=0.25:enhance=2.0,pan=stereo|FL=FL+0.6*FC|FR=FR+0.6*FC,"
                             "acompressor=threshold=0.1:ratio=2.5:attack=20:release=500:makeup=1.26,")
            + QLatin1String(SpeakerEqChain);
        const auto legacy = std::find_if(
            profile.filters.begin(), profile.filters.end(), [&nightId, &legacyChain](const auto& filter) {
                return filter.id == nightId && filter.chain == legacyChain
                    && filter.finalizer
                    == QLatin1String("speechnorm=e=12.5:r=0.0001:l=1,alimiter=limit=0.95:attack=3:release=50");
            });
        if (legacy != profile.filters.end()) {
            const auto *standard = builtins.find(nightId);
            legacy->chain = standard->chain;
            legacy->finalizer = standard->finalizer;
            legacy->version = standard->version;

            auto& entries = profile.defaultStack.entries;
            auto night = std::find_if(
                entries.cbegin(), entries.cend(), [&nightId](const auto& entry) { return entry.id == nightId; });
            if (night != entries.cend() && night->enabled) {
                auto eq = *builtins.find(QString::fromLatin1(SpeakerEqId));
                const auto *existing = profile.find(eq.id);
                if (existing && (existing->chain != eq.chain || !existing->finalizer.isEmpty()))
                    eq.id = QStringLiteral("c839dba9-4c96-4b93-9980-a17a2baaa42a");
                if (!profile.find(eq.id))
                    profile.filters.append(eq);
                const auto original = std::find_if(
                    entries.cbegin(), entries.cend(), [&eq](const auto& entry) { return entry.id == eq.id; });
                if (original == entries.cend() || !original->enabled) {
                    entries.removeIf([&eq](const auto& entry) { return entry.id == eq.id; });
                    night = std::find_if(entries.cbegin(), entries.cend(),
                        [&nightId](const auto& entry) { return entry.id == nightId; });
                    entries.insert(std::distance(entries.cbegin(), night) + 1, { eq.id, true });
                }
            }
        }
        for (const auto& builtin : builtins.filters) {
            if (profile.filters.size() >= MaximumFilters)
                break;
            if (builtin.id != nightId && builtin.id != QLatin1String(SpeakerEqId) && !profile.find(builtin.id))
                profile.filters.append(builtin);
        }
    }

}

QString encodeProfile(const Profile& profile)
{
    QJsonArray filters;
    for (const Filter& filter : profile.filters)
        filters.append(filter.toJson());
    QJsonObject outputs;
    for (auto it = profile.outputs.cbegin(); it != profile.outputs.cend(); ++it) {
        outputs.insert(it.key(),
            QJsonObject { { QStringLiteral("description"), it->description },
                { QStringLiteral("stack"), encodeStack(it.value()) } });
    }
    return QString::fromUtf8(QJsonDocument(
        QJsonObject { { QStringLiteral("format"), 2 }, { QStringLiteral("filters"), filters },
            { QStringLiteral("default"), encodeStack(profile.defaultStack) }, { QStringLiteral("outputs"), outputs } })
            .toJson(QJsonDocument::Compact));
}

std::optional<Profile> decodeProfile(const QString& json, QString& error)
{
    if (json.size() > MaximumProfileBytes || json.toUtf8().size() > MaximumProfileBytes) {
        error = message("The audio filter store exceeds its size limit.");
        return std::nullopt;
    }
    const auto root = QJsonDocument::fromJson(json.toUtf8()).object();
    const auto filters = root.value(QStringLiteral("filters"));
    const auto format = root.value(QStringLiteral("format"));
    const bool legacy = format == QJsonValue(1);
    if ((!legacy && format != QJsonValue(2)) || !filters.isArray() || filters.toArray().size() > MaximumFilters) {
        error = message("Invalid or unsupported audio filter store.");
        return std::nullopt;
    }
    Profile profile;
    for (const auto& entry : filters.toArray()) {
        const auto object = entry.toObject();
        auto filter = Filter::fromDefinition(object, error);
        if (!filter)
            return std::nullopt;
        const auto enabled = object.value(QStringLiteral("enabled"));
        const auto starred = object.value(QStringLiteral("starred"));
        if ((legacy && !enabled.isBool()) || !starred.isBool()) {
            error = message("The store contains invalid enabled or starred flags.");
            return std::nullopt;
        }
        filter->id = object.value(QStringLiteral("id")).toString();
        filter->starred = starred.toBool();
        if (legacy)
            profile.defaultStack.entries.append({ filter->id, enabled.toBool() });
        profile.filters.append(std::move(*filter));
    }
    if (legacy) {
        if ((error = validateProfile(profile)).isEmpty()) {
            auto migrated = profile;
            migrateBuiltins(migrated);
            if (validateProfile(migrated).isEmpty())
                profile = std::move(migrated);
        }
    } else {
        const auto outputs = root.value(QStringLiteral("outputs"));
        if (!outputs.isObject() || outputs.toObject().size() > MaximumOutputs
            || !decodeStack(root.value(QStringLiteral("default")), profile.defaultStack)) {
            error = message("Invalid audio output stacks.");
            return std::nullopt;
        }
        const auto entries = outputs.toObject();
        for (auto it = entries.cbegin(); it != entries.cend(); ++it) {
            const auto object = it.value().toObject();
            const auto description = object.value(QStringLiteral("description"));
            Stack stack { description.toString(), {} };
            if (!description.isString() || !decodeStack(object.value(QStringLiteral("stack")), stack)) {
                error = message("Invalid audio output stack.");
                return std::nullopt;
            }
            profile.outputs.insert(it.key(), std::move(stack));
        }
        error = validateProfile(profile);
        if (error.isEmpty()) {
            for (const auto& device : profile.outputs.keys()) {
                const auto key = outputKey(device);
                if (key == device)
                    continue;
                auto stack = profile.outputs.take(device);
                // If the aliases had separate overrides, keep the one already saved under the canonical key.
                if (!profile.outputs.contains(key))
                    profile.outputs.insert(key, std::move(stack));
            }
        }
    }
    if (!error.isEmpty())
        return std::nullopt;
    auto refreshed = profile;
    refreshFactoryNightPresets(refreshed);
    // Upgrading Standard adds one crossover to the processing budget. A store
    // already at its limit is still valid with its existing processing text.
    return validateProfile(refreshed).isEmpty() ? std::move(refreshed) : std::move(profile);
}

ActiveChain composeStack(const Profile& profile, const QString& output)
{
    QStringList main;
    QStringList finalizers;
    const auto append = [](QStringList& target, const QString& chain) {
        for (const auto& step : chainSteps(chain)) {
            // Speech normalization can buffer silent channels. Use continuous
            // dynamics for old definitions as well as the new presets.
            target.append(step == QLatin1String("speechnorm") || step.startsWith(QLatin1String("speechnorm="))
                    ? QString::fromLatin1(SpeechReplacement)
                    : step);
        }
    };
    for (const auto& entry : profile.stack(output).entries) {
        if (entry.enabled) {
            if (const auto *filter = profile.find(entry.id)) {
                append(main, filter->chain);
                append(finalizers, filter->finalizer);
            }
        }
    }
    return { main.join(u','), finalizers.join(u',') };
}

static QString lavfiChannelLayout(const QString& mpvLayout)
{
    if (mpvLayout.isEmpty())
        return {};

    // mpv's hr-channels property canonicalizes speaker order. Convert mpv's
    // nonstandard names and explicit speaker lists to FFmpeg channel layout syntax.
    static const QHash<QString, QString> aliases {
        { QStringLiteral("3.1(back)"), QStringLiteral("FL+FR+LFE+BC") },
        { QStringLiteral("6.1(top)"), QStringLiteral("FL+FR+FC+LFE+BL+BR+TC") },
        { QStringLiteral("7.0(rear)"), QStringLiteral("FL+FR+FC+BL+BR+SDL+SDR") },
        { QStringLiteral("7.1(rear)"), QStringLiteral("FL+FR+FC+LFE+BL+BR+SDL+SDR") },
        { QStringLiteral("7.1(top)"), QStringLiteral("FL+FR+FC+LFE+BL+BR+TFL+TFR") },
    };
    if (auto alias = aliases.constFind(mpvLayout); alias != aliases.cend())
        return *alias;
    static const QSet<QString> named = {
        QStringLiteral("mono"),
        QStringLiteral("stereo"),
        QStringLiteral("2.1"),
        QStringLiteral("3.0"),
        QStringLiteral("3.0(back)"),
        QStringLiteral("3.1"),
        QStringLiteral("4.0"),
        QStringLiteral("4.1"),
        QStringLiteral("quad"),
        QStringLiteral("quad(side)"),
        QStringLiteral("5.0"),
        QStringLiteral("5.0(side)"),
        QStringLiteral("5.1"),
        QStringLiteral("5.1(side)"),
        QStringLiteral("6.0"),
        QStringLiteral("6.0(front)"),
        QStringLiteral("hexagonal"),
        QStringLiteral("6.1"),
        QStringLiteral("6.1(back)"),
        QStringLiteral("6.1(front)"),
        QStringLiteral("7.0"),
        QStringLiteral("7.0(front)"),
        QStringLiteral("7.1"),
        QStringLiteral("7.1(wide)"),
        QStringLiteral("7.1(wide-side)"),
        QStringLiteral("octagonal"),
        QStringLiteral("cube"),
        QStringLiteral("hexadecagonal"),
        QStringLiteral("22.2"),
    };
    if (named.contains(mpvLayout))
        return mpvLayout;
    static const QRegularExpression speaker(QStringLiteral(
        R"(\A(?:fl|fr|fc|lfe2?|bl|br|flc|frc|bc|sl|sr|tc|tf[clr]|tb[clr]|dl|dr|wl|wr|sd[lr]|ts[lr]|bf[clr])\z)"));
    const auto speakers = mpvLayout.split(u'-');
    if (std::any_of(
            speakers.cbegin(), speakers.cend(), [](const QString& name) { return !speaker.match(name).hasMatch(); }))
        return {};
    return QString(mpvLayout.toUpper()).replace(u'-', u'+');
}

QString ActiveChain::graph(const QString& mpvOutputLayout, const std::optional<QString>& mixerOutputLayout) const
{
    if (processing.isEmpty())
        return {};
    QString chain = QStringLiteral("aformat=sample_fmts=dblp,") + processing;
    if (!finalizers.isEmpty())
        chain += u',' + finalizers;
    auto outputLayout = lavfiChannelLayout(mixerOutputLayout ? *mixerOutputLayout : mpvOutputLayout);
    if (mixerOutputLayout && outputLayout.isEmpty())
        outputLayout = QStringLiteral("stereo");
    if (!outputLayout.isEmpty())
        chain += QStringLiteral(",aresample=ochl=") + outputLayout + QStringLiteral(":rematrix_maxval=1000");
    chain += u',' + QLatin1String(HeadroomLimiter);
    return chain;
}

QString activeChain(const Profile& profile, const QString& output)
{
    return composeStack(profile, output).graph();
}

} // namespace Spool::AudioFilters
