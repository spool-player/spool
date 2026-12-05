#include "AudioFilters.h"

#include <QCoreApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>

namespace Spool::AudioFilters {
namespace {
    constexpr qsizetype MaximumChainLength = 2048;
    constexpr qsizetype MaximumFilterSteps = 32;
    constexpr qsizetype MaximumActiveSteps = 128;
    constexpr qsizetype MaximumFilters = 64;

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
                    { QStringLiteral("q"), QStringLiteral("h"), QStringLiteral("o"), QStringLiteral("s"),
                        QStringLiteral("k") } },
                { QStringLiteral("w"), 0.01, 100 } };
            auto pass = frequency;
            pass.append({ QStringLiteral("p"), 0, 0, { QStringLiteral("1"), QStringLiteral("2") } });
            auto gain = frequency;
            gain.append({ QStringLiteral("g"), -30, 30 });
            return QHash<QString, QList<Option>> {
                { QStringLiteral("dialoguenhance"),
                    { { QStringLiteral("original"), 0, 1 }, { QStringLiteral("enhance"), 0, 3 },
                        { QStringLiteral("voice"), 2, 32 } } },
                { QStringLiteral("acompressor"),
                    { { QStringLiteral("level_in"), 0.015625, 64 }, { QStringLiteral("threshold"), 0.00097563, 1 },
                        { QStringLiteral("ratio"), 1, 20 }, { QStringLiteral("attack"), 0.01, 2000 },
                        { QStringLiteral("release"), 0.01, 9000 }, { QStringLiteral("makeup"), 1, 64 },
                        { QStringLiteral("knee"), 1, 8 }, { QStringLiteral("mix"), 0, 1 } } },
                { QStringLiteral("highpass"), pass },
                { QStringLiteral("lowpass"), pass },
                { QStringLiteral("equalizer"), gain },
                { QStringLiteral("bass"), gain },
                { QStringLiteral("treble"), gain },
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

    bool validPan(const QString& arguments)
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
            return false;

        static const QRegularExpression output(QStringLiteral(R"(\A(FL|FR|FC|LFE|BL|BR|SL|SR|c[0-7])[=<](.+)\z)"));
        static const QRegularExpression term(
            QStringLiteral(R"(\A(?:([0-9]{1,2}(?:\.[0-9]{1,8})?)\*)?(FL|FR|FC|LFE|BL|BR|SL|SR|c[0-7])\z)"));
        QSet<qsizetype> outputs;
        std::optional<bool> numberedInputs;
        for (const QString& part : parts.sliced(1)) {
            const auto target = output.match(part);
            if (!target.hasMatch())
                return false;
            const QString channel = target.captured(1);
            const qsizetype index = channel.startsWith(u'c') ? channel.sliced(1).toInt() : channels.indexOf(channel);
            if (index < 0 || index >= channels.size() || outputs.contains(index))
                return false;
            outputs.insert(index);

            const auto inputs = target.captured(2).split(u'+');
            if (inputs.size() > 8)
                return false;
            QSet<QString> seen;
            for (const QString& input : inputs) {
                const auto match = term.match(input);
                if (!match.hasMatch() || match.captured(1).toDouble() > 8)
                    return false;
                const QString source = match.captured(2);
                const bool numbered = source.startsWith(u'c');
                if ((numberedInputs && *numberedInputs != numbered) || seen.contains(source))
                    return false;
                numberedInputs = numbered;
                seen.insert(source);
            }
        }
        return true;
    }

    bool boundedText(const QJsonValue& value, qsizetype length)
    {
        if (!value.isString() || value.toString().size() > length)
            return false;
        const QString text = value.toString();
        return std::none_of(text.cbegin(), text.cend(), [](QChar ch) { return ch.category() == QChar::Other_Control; });
    }

    qsizetype steps(const QString& chain)
    {
        return chain.isEmpty() ? 0 : chain.count(u',') + 1;
    }
}

QString validateChain(const QString& chain)
{
    if (chain.isEmpty() || chain.size() > MaximumChainLength || steps(chain) > MaximumFilterSteps)
        return message("Enter a chain of 1 to 32 audio steps and at most 2048 characters.");
    static const QRegularExpression characters(QStringLiteral(R"(\A[a-zA-Z0-9_.,:=|<*+\-]+\z)"));
    if (!characters.match(chain).hasMatch())
        return message("Use plain filter options without spaces, quotes, escapes, or graph labels and separators.");

    const auto& allowed = allowedOptions();
    for (const QString& step : chain.split(u',')) {
        const qsizetype separator = step.indexOf(u'=');
        const QString name = separator < 0 ? step : step.left(separator);
        const QString arguments = separator < 0 ? QString() : step.sliced(separator + 1);
        if (name == QLatin1String("pan")) {
            if (!validPan(arguments))
                return message("Invalid pan layout or channel expression.");
            continue;
        }
        const auto options = allowed.constFind(name);
        if (options == allowed.cend())
            return message("Unsupported audio filter: %1").arg(name);
        if (separator < 0)
            continue;
        if (name == QLatin1String("volume") && !arguments.contains(u'=')) {
            if (!options->first().accepts(arguments))
                return message("Volume must be a number between 0 and 16.");
            continue;
        }
        QSet<QString> seen;
        for (const QString& argument : arguments.split(u':')) {
            const qsizetype equals = argument.indexOf(u'=');
            if (equals <= 0)
                return message("Use named options for %1.").arg(name);
            const QString key = argument.left(equals);
            const auto option = std::find_if(
                options->cbegin(), options->cend(), [&key](const Option& candidate) { return candidate.name == key; });
            if (option == options->cend() || seen.contains(key) || !option->accepts(argument.sliced(equals + 1)))
                return message("Invalid, repeated, or unsupported option %1 for %2.").arg(key, name);
            seen.insert(key);
        }
    }
    return {};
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
    result.insert(QStringLiteral("enabled"), enabled);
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
    error = validateChain(result.chain);
    if (error.isEmpty() && !result.finalizer.isEmpty())
        error = validateChain(result.finalizer);
    if (error.isEmpty() && steps(result.chain) + steps(result.finalizer) > MaximumFilterSteps)
        error = message("The chain and finalizer together can have at most 32 steps.");
    if (!error.isEmpty())
        return std::nullopt;
    return result;
}

QString validateProfile(const Profile& filters)
{
    if (filters.size() > MaximumFilters)
        return message("A profile can contain at most 64 filters.");
    qsizetype activeSteps = 0;
    QSet<QString> ids;
    for (const Filter& filter : filters) {
        const QUuid uuid(filter.id);
        if (uuid.isNull() || uuid.toString(QUuid::WithoutBraces) != filter.id || ids.contains(filter.id))
            return message("The profile contains an invalid or duplicate filter identifier.");
        ids.insert(filter.id);
        QString error;
        if (!Filter::fromDefinition(filter.definition(), error))
            return error;
        if (filter.enabled)
            activeSteps += steps(filter.chain) + steps(filter.finalizer);
    }
    if (activeSteps > MaximumActiveSteps)
        return message("Enable at most 128 audio steps at once.");
    if (encodeProfile(filters).toUtf8().size() > MaximumProfileBytes)
        return message("The audio filter profile exceeds its size limit.");
    return {};
}

Profile defaults(bool legacyNightMode)
{
    return { { QString::fromLatin1(NightModeId), message("Night mode"),
                 message("Make quiet dialogue easier to hear and reduce loud peaks."), QStringLiteral("Spool"),
                 QStringLiteral("1"), { QStringLiteral("speech") },
                 QStringLiteral("pan=stereo|FL<0.5*FL+1.0*FC+0.25*BL|FR<0.5*FR+1.0*FC+0.25*BR,"
                                "dialoguenhance=original=0.25:enhance=2.0,"
                                "pan=stereo|FL=FL+0.6*FC|FR=FR+0.6*FC,"
                                "acompressor=threshold=0.1:ratio=2.5:attack=20:release=500:makeup=1.26"),
                 QStringLiteral("speechnorm=e=12.5:r=0.0001:l=1,alimiter=limit=0.95:attack=3:release=50"),
                 legacyNightMode, true },
        { QString::fromLatin1(SpeakerEqId), message("Living-room speaker EQ"),
            message("Equalization for Sacha's living-room speakers."), QStringLiteral("Sacha"), QStringLiteral("1"),
            { QStringLiteral("speakers"), QStringLiteral("eq") },
            QStringLiteral("highpass=f=50:p=2:t=q:w=0.7071,"
                           "equalizer=f=60:t=q:w=1.4:g=-4,"
                           "equalizer=f=98:t=q:w=6.0:g=-9,"
                           "equalizer=f=131:t=q:w=2.5:g=-11,"
                           "equalizer=f=850:t=q:w=3.0:g=-1,"
                           "equalizer=f=2000:t=q:w=2.0:g=5,"
                           "equalizer=f=3200:t=q:w=2.5:g=4.5,"
                           "equalizer=f=4200:t=q:w=2.0:g=3.5,"
                           "treble=f=7500:t=q:w=0.6667:g=3"),
            {}, legacyNightMode, false } };
}

QString encodeProfile(const Profile& filters)
{
    QJsonArray entries;
    for (const Filter& filter : filters)
        entries.append(filter.toJson());
    return QString::fromUtf8(
        QJsonDocument(QJsonObject { { QStringLiteral("format"), 1 }, { QStringLiteral("filters"), entries } })
            .toJson(QJsonDocument::Compact));
}

std::optional<Profile> decodeProfile(const QString& json, QString& error)
{
    if (json.size() > MaximumProfileBytes || json.toUtf8().size() > MaximumProfileBytes) {
        error = message("The audio filter profile exceeds its size limit.");
        return std::nullopt;
    }
    const auto root = QJsonDocument::fromJson(json.toUtf8()).object();
    const auto filters = root.value(QStringLiteral("filters"));
    if (root.value(QStringLiteral("format")) != QJsonValue(1) || !filters.isArray()
        || filters.toArray().size() > MaximumFilters) {
        error = message("Invalid or unsupported audio filter profile.");
        return std::nullopt;
    }
    Profile result;
    for (const auto& entry : filters.toArray()) {
        const auto object = entry.toObject();
        auto filter = Filter::fromDefinition(object, error);
        if (!filter)
            return std::nullopt;
        const auto enabled = object.value(QStringLiteral("enabled"));
        const auto starred = object.value(QStringLiteral("starred"));
        if (!enabled.isBool() || !starred.isBool()) {
            error = message("The profile contains invalid enabled or starred flags.");
            return std::nullopt;
        }
        filter->id = object.value(QStringLiteral("id")).toString();
        filter->enabled = enabled.toBool();
        filter->starred = starred.toBool();
        result.append(std::move(*filter));
    }
    error = validateProfile(result);
    if (!error.isEmpty())
        return std::nullopt;
    return result;
}

QString activeChain(const Profile& filters)
{
    QStringList main;
    QStringList finalizers;
    for (const Filter& filter : filters) {
        if (filter.enabled) {
            main.append(filter.chain);
            if (!filter.finalizer.isEmpty())
                finalizers.append(filter.finalizer);
        }
    }
    main.append(finalizers);
    return main.join(u',');
}

} // namespace Spool::AudioFilters
