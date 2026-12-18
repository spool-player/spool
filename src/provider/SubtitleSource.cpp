#include "SubtitleSource.h"
#include "common/HttpRequest.h"
#include <QDateTime>
#include <QLocale>

namespace Spool {
QString subtitleLanguage(QString code)
{
    code = code.trimmed().toLower().replace('_', '-');
    if (code == "pob")
        code = "pt-br";
    if (code.isEmpty())
        return {};
    const auto language = QLocale::codeToLanguage(code.section('-', 0, 0));
    const QString normalized = QLocale::languageToCode(language, QLocale::ISO639Part2B);
    return normalized.isEmpty() ? code.left(32) : normalized;
}

namespace {
    QString clean(const QVariant& field, int limit)
    {
        if (field.typeId() != QMetaType::QString)
            return {};
        auto text = field.toString().simplified().left(limit);
        text.removeIf(
            [](QChar c) { return c.category() == QChar::Other_Control || c.category() == QChar::Other_Format; });
        if (!text.isEmpty() && text.back().isHighSurrogate())
            text.chop(1);
        return text;
    }
}
SubtitleResults decodeSubtitleResults(const QVariantMap& result)
{
    const auto rows = result.value("candidates");
    if (rows.typeId() != QMetaType::QVariantList)
        throw std::runtime_error("subtitle_invalid");
    SubtitleResults output;
    output.incomplete = result.value("incomplete").typeId() == QMetaType::Bool && result.value("incomplete").toBool();
    const auto candidates = rows.toList();
    for (const auto& value : candidates) {
        const auto row = value.toMap();
        const auto id = row.value("id");
        const auto language = subtitleLanguage(clean(row.value("language"), 32));
        const auto title = clean(row.value("title"), 200);
        if (id.typeId() != QMetaType::QString || id.toString().isEmpty() || id.toString().size() > 1024
            || language.isEmpty() || title.isEmpty())
            continue;
        QVariantMap item { { "id", id }, { "language", language }, { "title", title } };
        for (auto key : { "source", "author", "comment", "format" }) {
            auto text = clean(row.value(key), 120);
            if (!text.isEmpty())
                item.insert(key, text);
        }
        for (auto key : { "exactMatch", "forced", "hearingImpaired", "machineTranslated" })
            if (row.value(key).typeId() == QMetaType::Bool)
                item.insert(key, row.value(key));
        for (auto key : { "rating", "downloads", "frameRate" }) {
            const auto number = row.value(key);
            if ((number.typeId() == QMetaType::Double || number.typeId() == QMetaType::Int)
                && qIsFinite(number.toDouble()) && number.toDouble() >= 0
                && (QLatin1String(key) != "rating" || number.toDouble() <= 10))
                item.insert(key, number);
        }
        auto date = QDateTime::fromString(clean(row.value("uploadedAt"), 64), Qt::ISODate);
        if (date.isValid() && date.date().year() >= 1990)
            item.insert("uploadedAt", date);
        output.candidates.append(item);
        if (output.candidates.size() == 200)
            break;
    }
    return output;
}

bool decodeSubtitleFetch(const QVariantMap& stream, MediaStreamInfo& info)
{
    const auto fetch = stream.value("fetch");
    if (stream.value("url").typeId() != QMetaType::QString || info.deliveryUrl.size() > 16384
        || stream.value("type").typeId() != QMetaType::QString)
        return false;
    if (fetch.typeId() != QMetaType::QVariantMap || info.type != "Subtitle" || !info.isExternal
        || stream.value("external").typeId() != QMetaType::Bool
        || !Http::validUrl(QUrl(info.deliveryUrl, QUrl::StrictMode)))
        return false;
    const auto fields = fetch.toMap();
    const auto headers = fields.value("headers");
    if (headers.isValid() && headers.typeId() != QMetaType::QVariantMap)
        return false;
    info.subtitleHeaders = headers.toMap();
    if (info.subtitleHeaders.size() > 64)
        return false;
    for (auto it = info.subtitleHeaders.cbegin(); it != info.subtitleHeaders.cend(); ++it)
        if (it.key().size() > 256 || it.value().typeId() != QMetaType::QString || it.value().toString().size() > 16384)
            return false;
    info.title = clean(stream.value("title"), 200);
    info.displayTitle = info.title;
    info.isForced = stream.value("forced").typeId() == QMetaType::Bool && stream.value("forced").toBool();
    info.subtitleFormat = clean(fields.value("format"), 16).toLower();
    info.nativeFetch = true;
    return true;
}
} // namespace Spool
