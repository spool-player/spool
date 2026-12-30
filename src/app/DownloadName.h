#pragma once

#include "../media/MediaTypes.h"
#include "../provider/DownloadSource.h"
#include <QRegularExpression>
#include <algorithm>

namespace Spool::DownloadName {
inline QString component(QString name, int limit = 68, qsizetype bytes = 140)
{
    static const QRegularExpression illegal(QStringLiteral(R"([\x00-\x1f<>:"/\\|?*])"));
    static const QRegularExpression reserved(
        QStringLiteral(R"(^(CON|PRN|AUX|NUL|COM[1-9¹²³]|LPT[1-9¹²³]|CONIN\$|CONOUT\$) *(?:\.|$))"),
        QRegularExpression::CaseInsensitiveOption);
    name = name.normalized(QString::NormalizationForm_C).trimmed().replace(illegal, QStringLiteral("_"));
    name.truncate(limit);
    if (reserved.match(name).hasMatch())
        name.prepend(QLatin1Char('_'));
    const auto utf8 = name.toUtf8();
    if (utf8.size() > bytes) {
        while ((utf8.at(bytes) & 0xc0) == 0x80)
            --bytes;
        name = QString::fromUtf8(utf8.constData(), bytes);
    }
    while (
        !name.isEmpty() && (name.back() == QLatin1Char('.') || name.back().isSpace() || name.back().isHighSurrogate()))
        name.chop(1);
    if (name.isEmpty())
        return QStringLiteral("Media");
    return name;
}

inline QStringList parts(
    const MovieItem& item, const DownloadRequest& request, int seriesYear, qsizetype windowsRootLength = -1)
{
    const auto number = [](int n) { return QString::number(n).rightJustified(2, QLatin1Char('0')); };
    QStringList folders;
    // Leave room for " [xxxxxxxxxxxx]", ".webm" and Android's ".part".
    QString quality;
    if (request.transcode)
        quality = request.maxHeight > 0 ? QStringLiteral(" - %1p").arg(request.maxHeight)
                                        : QStringLiteral(" - %1 kbps").arg(request.maxBitrate / 1000);
    const auto budget = 140 - 25 - quality.size();
    QString title;
    if (item.itemType == QStringLiteral("Episode")) {
        const QString series = component(item.seriesName, 40);
        const QString show = seriesYear > 0 ? series + QStringLiteral(" (%1)").arg(seriesYear) : series;
        folders = { QStringLiteral("Shows"), show };
        QString code;
        if (item.seasonNumber >= 0) {
            const QString season = number(item.seasonNumber);
            folders.append(QStringLiteral("Season ") + season);
            code = QLatin1Char('S') + season;
        }
        code += QLatin1Char('E') + number(item.episodeNumber);
        if (item.episodeNumberEnd > item.episodeNumber)
            code += QStringLiteral("-E") + number(item.episodeNumberEnd);
        const auto room = budget - code.size() - 2;
        const auto prefix = component(series, 40, std::max<qsizetype>(room / 2, room - 28));
        title = prefix + QLatin1Char(' ') + code + QLatin1Char(' ')
            + component(item.title, 28, room - prefix.toUtf8().size());
    } else if (item.itemType == QStringLiteral("Audio") || item.itemType == QStringLiteral("AudioBook")) {
        folders = { QStringLiteral("Music"), component(item.albumArtist, 40), component(item.album, 40) };
        if (item.episodeNumber > 0)
            title = number(item.episodeNumber) + QLatin1Char(' ');
        title += component(item.title, 68, budget - title.size());
    } else {
        const auto year = item.year > 0 ? QStringLiteral(" (%1)").arg(item.year) : QString();
        title = component(item.title, 68, budget - year.size()) + year;
        folders = { QStringLiteral("Movies"), title };
    }
    title += quality;
    if (windowsRootLength >= 0) {
        // MAX_PATH includes the NUL. Leave space for " [xxxxxxxxxxxx]"
        // and the longest extension, or for a UUID and ".part".
        const auto room = 259 - windowsRootLength - 1;
        const auto prefix = folders.join(QLatin1Char('/')).size() + 1;
        if (prefix + std::max<qsizetype>(41, title.size() + 20) > room) {
            folders.clear();
            if (room <= 5)
                return {};
            // At the very end of a deep path the ID replaces the title
            // on collision instead of being appended to it.
            const auto limit = room - (room > 20 ? 20 : 5);
            title = component(title, std::min<qsizetype>(68, limit));
            if (title.size() > limit)
                title = QStringLiteral("_");
        }
    }
    folders.append(title);
    return folders;
}

inline QString partial(const QString& id, qsizetype windowsFolderLength = -1)
{
    if (windowsFolderLength >= 0 && windowsFolderLength + 1 + id.size() + 5 > 259)
        return id.left(std::min<qsizetype>(12, 259 - windowsFolderLength - 6)) + QStringLiteral(".part");
    return id + QStringLiteral(".part");
}

inline QString collision(
    const QString& stem, const QString& id, const QString& extension, qsizetype windowsFolderLength = -1)
{
    const auto suffix = QLatin1Char('.') + extension;
    const auto ending = QStringLiteral(" [%1]").arg(id.left(12)) + suffix;
    // Another file can also take a disambiguated name while we write.
    const auto room = 140 - 5 - ending.toUtf8().size();
    const auto name = (stem.toUtf8().size() > room ? component(stem, stem.size(), room) : stem) + ending;
    if (windowsFolderLength >= 0 && windowsFolderLength + 1 + name.size() > 259)
        return id.left(259 - windowsFolderLength - 1 - suffix.size()) + suffix;
    return name;
}
} // namespace Spool::DownloadName
