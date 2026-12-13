#include "AudioFilterSharing.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUrl>

namespace Spool::AudioFilterSharing {
namespace {
    constexpr qsizetype MaximumBytes = 8192;
    const QString Prefix = QStringLiteral("spool-af1-");
    const QString Link = QStringLiteral("spool://audio-filter/");

    QString message(const char *source)
    {
        return QCoreApplication::translate("AudioFilterSharing", source);
    }

    QString filePath(const QUrl& url)
    {
#if defined(Q_OS_ANDROID)
        if (url.scheme() == QLatin1String("content"))
            return url.toString(QUrl::FullyEncoded);
#endif
        return url.isLocalFile() && url.host().isEmpty() ? url.toLocalFile() : QString();
    }
}

QByteArray encode(const AudioFilters::Filter& filter)
{
    return QJsonDocument(
        QJsonObject { { QStringLiteral("format"), 1 }, { QStringLiteral("filter"), filter.definition() } })
        .toJson(QJsonDocument::Compact);
}

std::optional<AudioFilters::Filter> decode(const QByteArray& json, QString& error)
{
    if (json.size() > MaximumBytes) {
        error = message("This audio filter exceeds the share size limit.");
        return std::nullopt;
    }
    const auto root = QJsonDocument::fromJson(json).object();
    if (root.value(QStringLiteral("format")) != QJsonValue(1) || !root.value(QStringLiteral("filter")).isObject()) {
        error = message("Invalid or unsupported audio filter file.");
        return std::nullopt;
    }
    return AudioFilters::Filter::fromDefinition(root.value(QStringLiteral("filter")).toObject(), error);
}

QString shareCode(const AudioFilters::Filter& filter)
{
    return Prefix
        + QString::fromLatin1(encode(filter).toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

std::optional<AudioFilters::Filter> fromShareCode(QString text, QString& error)
{
    text = text.trimmed();
    if (text.startsWith(Link))
        text.remove(0, Link.size());
    if (!text.startsWith(Prefix) || text.size() > Prefix.size() + (MaximumBytes * 4 + 2) / 3) {
        error = message("Invalid or unsupported audio filter share code.");
        return std::nullopt;
    }
    const QByteArray bytes = text.sliced(Prefix.size()).toLatin1();
    const auto decoded = QByteArray::fromBase64Encoding(
        bytes, QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals) != bytes) {
        error = message("Invalid audio filter share code encoding.");
        return std::nullopt;
    }
    return decode(decoded.decoded, error);
}

std::optional<AudioFilters::Filter> readFile(const QUrl& url, QString& error)
{
    const QString path = filePath(url);
    QFile file(path);
    if (path.isEmpty() || (url.isLocalFile() && !QFileInfo(path).isFile()) || !file.open(QIODevice::ReadOnly)) {
        error = message("Could not open the audio filter file.");
        return std::nullopt;
    }
    return decode(file.read(MaximumBytes + 1), error);
}

QString writeFile(const QUrl& url, const AudioFilters::Filter& filter)
{
    const auto bytes = encode(filter);
    const QString path = filePath(url);
    if (path.isEmpty() || bytes.size() > MaximumBytes)
        return message("Could not save the audio filter file.");
#if defined(Q_OS_ANDROID)
    if (url.scheme() == QLatin1String("content")) {
        QFile file(path);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size() && file.flush())
            return {};
        return message("Could not save the audio filter file.");
    }
#endif
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        return message("Could not save the audio filter file.");
    return {};
}

} // namespace Spool::AudioFilterSharing
