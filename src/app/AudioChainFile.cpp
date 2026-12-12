#include "AudioChainFile.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

namespace Spool::AudioChainFile {
namespace {
    QString message(const char *source)
    {
        return QCoreApplication::translate("AudioChainFile", source);
    }

    const QStringList& keys()
    {
        static const QStringList names { QStringLiteral("author"), QStringLiteral("chain"),
            QStringLiteral("description"), QStringLiteral("finalizer"), QStringLiteral("format"),
            QStringLiteral("licence"), QStringLiteral("name"), QStringLiteral("slug"), QStringLiteral("tags"),
            QStringLiteral("use"), QStringLiteral("version") };
        return names;
    }

    // Split at commas outside quoted option values.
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

    QStringList steps(const AudioFilters::Filter& filter)
    {
        return chainSteps(filter.chain) + chainSteps(filter.finalizer);
    }
}

const QStringList& uses()
{
    static const QStringList names { QStringLiteral("night"), QStringLiteral("speaker-eq"),
        QStringLiteral("headphones"), QStringLiteral("dialogue"), QStringLiteral("loudness"), QStringLiteral("other") };
    return names;
}

bool validSlug(const QString& slug)
{
    static const QRegularExpression pattern(QStringLiteral(R"(\A[a-z0-9]+(?:-[a-z0-9]+)*\z)"));
    return slug.size() >= 3 && slug.size() <= 48 && pattern.match(slug).hasMatch();
}

QString slugFor(const QString& name)
{
    QString slug;
    for (const QChar c : name.normalized(QString::NormalizationForm_KD).toLower()) {
        if ((c >= u'a' && c <= u'z') || (c >= u'0' && c <= u'9'))
            slug += c;
        else if (!c.isMark() && !slug.isEmpty() && !slug.endsWith(u'-'))
            slug += u'-';
    }
    while (slug.endsWith(u'-'))
        slug.chop(1);
    if (slug.size() > 48) {
        slug.truncate(48);
        while (slug.endsWith(u'-'))
            slug.chop(1);
    }
    return slug;
}

QString foldName(const QString& name)
{
    QString folded;
    for (const QChar c : name.normalized(QString::NormalizationForm_KD).toCaseFolded()) {
        if (c.isMark())
            continue;
        if (c.isLetterOrNumber())
            folded += c;
        else if (!folded.isEmpty() && !folded.endsWith(u' '))
            folded += u' ';
    }
    return folded.trimmed();
}

std::optional<ChainFile> parse(const QByteArray& json, QString& error)
{
    if (json.size() > MaximumBytes) {
        error = message("The chain file is larger than 16 KiB.");
        return std::nullopt;
    }
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        error = message("The chain file is not a JSON object.");
        return std::nullopt;
    }
    const auto object = document.object();
    for (const auto& key : object.keys()) {
        if (!keys().contains(key)) {
            error = message("The chain file has an unknown field: %1.").arg(key);
            return std::nullopt;
        }
    }
    if (object.value(QStringLiteral("format")) != QJsonValue(Format)) {
        error = message("The chain file needs format 1.");
        return std::nullopt;
    }
    const auto slug = object.value(QStringLiteral("slug")).toString();
    if (!validSlug(slug)) {
        error = message("The slug needs 3 to 48 lowercase letters, digits and single hyphens.");
        return std::nullopt;
    }
    const auto use = object.value(QStringLiteral("use")).toString();
    if (!uses().contains(use)) {
        error = message("Choose what the chain is for: %1.").arg(uses().join(QStringLiteral(", ")));
        return std::nullopt;
    }
    if (object.value(QStringLiteral("licence")) != QJsonValue(QLatin1String(Licence))) {
        error = message("Catalog chains are shared under CC0-1.0.");
        return std::nullopt;
    }
    QJsonObject definition = object;
    for (const auto *key : { "format", "slug", "use", "licence" })
        definition.remove(QLatin1String(key));
    for (const auto *key : { "author", "description", "version", "finalizer" }) {
        if (!definition.contains(QLatin1String(key)))
            definition.insert(QLatin1String(key), QString());
    }
    if (!definition.contains(QStringLiteral("tags")))
        definition.insert(QStringLiteral("tags"), QJsonArray());
    auto filter = AudioFilters::Filter::fromDefinition(definition, error);
    if (!filter)
        return std::nullopt;
    if (filter->chain.trimmed().isEmpty()) {
        error = message("The chain needs at least one step.");
        return std::nullopt;
    }
    error.clear();
    return ChainFile { slug, use, *filter };
}

QByteArray canonical(const ChainFile& file)
{
    QJsonObject object { { QStringLiteral("format"), Format }, { QStringLiteral("slug"), file.slug },
        { QStringLiteral("use"), file.use }, { QStringLiteral("licence"), QLatin1String(Licence) },
        { QStringLiteral("name"), file.filter.name }, { QStringLiteral("chain"), file.filter.chain } };
    const auto optional = [&object](const char *key, const QString& value) {
        if (!value.isEmpty())
            object.insert(QLatin1String(key), value);
    };
    optional("description", file.filter.description);
    optional("author", file.filter.author);
    optional("version", file.filter.version);
    optional("finalizer", file.filter.finalizer);
    if (!file.filter.tags.isEmpty())
        object.insert(QStringLiteral("tags"), QJsonArray::fromStringList(file.filter.tags));
    return QJsonDocument(object).toJson(QJsonDocument::Indented);
}

QStringList requiredFilters(const AudioFilters::Filter& filter)
{
    QSet<QString> names;
    for (const auto& step : steps(filter))
        names.insert(step.section(u'=', 0, 0));
    QStringList result(names.cbegin(), names.cend());
    std::sort(result.begin(), result.end());
    return result;
}

qsizetype stepCount(const AudioFilters::Filter& filter)
{
    return steps(filter).size();
}

QString graph(const AudioFilters::Filter& filter, const QString& outputLayout)
{
    // A single profile runs at the source layout; outputLayout applies once
    // stacks fold to the output.
    Q_UNUSED(outputLayout)
    auto enabled = filter;
    enabled.enabled = true;
    return AudioFilters::activeChain({ enabled });
}

QUrl submitUrl(const ChainFile& file)
{
    // qCompress prefixes a 4-byte length; the page reads a plain zlib stream.
    const auto stream = qCompress(canonical(file), 9).sliced(4);
    QUrl url { QString::fromLatin1(SubmitPage) };
    url.setFragment(QStringLiteral("c=")
        + QString::fromLatin1(stream.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals)));
    return url;
}

} // namespace Spool::AudioChainFile
