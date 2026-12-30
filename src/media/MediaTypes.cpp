#include "MediaTypes.h"
#include "../common/MetaJson.h"
#include "../platform/PlatformSettingsPolicy.h"

#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QHash>
#include <QJsonValue>
#include <QLocale>
#include <QRegularExpression>
#include <QUrl>

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <stdexcept>
#include <tuple>

namespace Spool {

namespace {

    constexpr qint64 kTicksPerSecond = 10000000;
    constexpr std::array kMediaSegmentTypes { "Intro", "Outro", "Recap", "Preview", "Commercial" };
    std::atomic_bool g_diagnosticUrlsUnredacted { false };

    bool streamLanguagesMatch(const QString& requested, const QString& available)
    {
        const QString a = requested.trimmed().toLower();
        const QString b = available.trimmed().toLower();
        if (a.isEmpty() || b.isEmpty())
            return false;
        return a == b || (a.size() >= 2 && b.size() >= 2 && (a.startsWith(b) || b.startsWith(a)));
    }

    QString languageTag(const QString& language)
    {
        const QString trimmed = language.trimmed().toUpper();
        return trimmed.isEmpty() ? QStringLiteral("UND") : trimmed;
    }

    QString channelLayoutLabel(int channels)
    {
        switch (channels) {
        case 1:
            return QStringLiteral("1.0");
        case 2:
            return QStringLiteral("2.0");
        case 3:
            return QStringLiteral("2.1");
        case 5:
            return QStringLiteral("4.1");
        case 6:
            return QStringLiteral("5.1");
        case 7:
            return QStringLiteral("6.1");
        case 8:
            return QStringLiteral("7.1");
        default:
            return channels > 0 ? QStringLiteral("%1ch").arg(channels) : QString();
        }
    }

    QString resolutionLabel(int width, int height)
    {
        if (width <= 0 && height <= 0)
            return {};
        if (width >= 6000 || height >= 3100)
            return QStringLiteral("8K UHD");
        if (width >= 3200 || height >= 1660)
            return QStringLiteral("4K UHD");
        if (width >= 1900 || height >= 1000)
            return QStringLiteral("1080p HD");
        if (width >= 1260 || height >= 700)
            return QStringLiteral("720p HD");
        return QStringLiteral("SD");
    }

    QString hdrTypeLabel(const QString& value)
    {
        const QString type = value.trimmed().toUpper();
        if (type == QStringLiteral("HDR10"))
            return QStringLiteral("HDR10");
        if (type == QStringLiteral("HDR10PLUS") || type == QStringLiteral("HDR10+"))
            return QStringLiteral("HDR10+");
        if (type == QStringLiteral("HLG"))
            return QStringLiteral("HLG");
        if (type == QStringLiteral("DOVIWITHHDR10PLUS") || type == QStringLiteral("DOVIWITHELHDR10PLUS"))
            return QStringLiteral("Dolby Vision / HDR10+");
        if (type == QStringLiteral("DOVI") || type == QStringLiteral("DOLBY VISION")
            || type == QStringLiteral("DOVIWITHHDR10") || type == QStringLiteral("DOVIWITHHLG")
            || type == QStringLiteral("DOVIWITHSDR") || type == QStringLiteral("DOVIWITHEL"))
            return QStringLiteral("Dolby Vision");
        return {};
    }

} // namespace

QString hdrFormatLabel(const MediaStreamInfo& stream)
{
    const QString format = hdrTypeLabel(stream.videoRangeType);
    if (!format.isEmpty())
        return format;
    if (stream.videoRangeType.trimmed().compare(QStringLiteral("SDR"), Qt::CaseInsensitive) == 0)
        return {};
    const QString rangeFormat = hdrTypeLabel(stream.videoRange);
    if (!rangeFormat.isEmpty())
        return rangeFormat;
    if (stream.videoRange.trimmed().compare(QStringLiteral("SDR"), Qt::CaseInsensitive) == 0)
        return {};

    // Match the PQ/HLG transfer identifiers used by playback HDR detection.
    // PQ alone establishes HDR, not HDR10 mastering or dynamic metadata.
    const QString transfer = stream.colorTransfer.trimmed().toLower();
    if (transfer == QStringLiteral("hlg") || transfer.contains(QStringLiteral("b67")))
        return QStringLiteral("HLG");
    if (transfer == QStringLiteral("pq") || transfer.contains(QStringLiteral("2084"))
        || stream.videoRange.trimmed().compare(QStringLiteral("HDR"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("HDR");
    return {};
}

QString runtimeLabel(qint64 ticks)
{
    const qint64 seconds = ticks / kTicksPerSecond;
    if (seconds <= 0)
        return {};
    const qint64 minutes = std::max<qint64>(1, (seconds + 30) / 60);
    if (minutes < 60)
        return QCoreApplication::translate("MediaTypes", "%1 min").arg(minutes);
    return QCoreApplication::translate("MediaTypes", "%1 h %2 min").arg(minutes / 60).arg(minutes % 60);
}

namespace {

    QString releaseDateLabel(const QString& premiereDate)
    {
        const QDate date = QDate::fromString(premiereDate.left(10), Qt::ISODate);
        return date.isValid() ? QLocale().toString(date, QStringLiteral("d MMM yyyy")) : QString();
    }

    QString browseKindKey(BrowseKind kind)
    {
        switch (kind) {
        case BrowseKind::Library:
            return QStringLiteral("library");
        case BrowseKind::FolderChildren:
            return QStringLiteral("folderChildren");
        case BrowseKind::Person:
            return QStringLiteral("person");
        case BrowseKind::Genre:
            return QStringLiteral("genre");
        case BrowseKind::Studio:
            return QStringLiteral("studio");
        case BrowseKind::SeriesSeasons:
            return QStringLiteral("seriesSeasons");
        case BrowseKind::SeasonEpisodes:
            return QStringLiteral("seasonEpisodes");
        case BrowseKind::Playlist:
            return QStringLiteral("playlist");
        case BrowseKind::BoxSet:
            return QStringLiteral("boxset");
        case BrowseKind::ArtistAlbums:
            return QStringLiteral("artistAlbums");
        case BrowseKind::None:
            break;
        }
        return QStringLiteral("none");
    }

    QString queryValueSignature(const QVariant& value)
    {
        if (value.typeId() == QMetaType::QStringList) {
            QStringList items = value.toStringList();
            items.sort();
            return items.join(QLatin1Char(','));
        }
        if (value.typeId() == QMetaType::QVariantList) {
            QStringList items;
            const QVariantList values = value.toList();
            items.reserve(values.size());
            for (const QVariant& item : values)
                items.push_back(item.toString());
            items.sort();
            return items.join(QLatin1Char(','));
        }
        if (value.typeId() == QMetaType::Bool)
            return value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
        return value.toString();
    }

    QString querySignature(const QVariantMap& query)
    {
        QStringList keys = query.keys();
        keys.sort();

        QStringList parts;
        parts.reserve(keys.size());
        for (const QString& key : keys) {
            if (key.isEmpty())
                continue;
            const QVariant value = query.value(key);
            if (!value.isValid() || value.isNull())
                continue;
            const QString encodedKey = QString::fromLatin1(QUrl::toPercentEncoding(key));
            const QString encodedValue = QString::fromLatin1(QUrl::toPercentEncoding(queryValueSignature(value)));
            parts.push_back(QStringLiteral("%1=%2").arg(encodedKey, encodedValue));
        }
        return parts.join(QLatin1Char('&'));
    }

    QString serverPath(QString basePath, const QStringList& segments)
    {
        while (basePath.endsWith(QLatin1Char('/')))
            basePath.chop(1);
        for (const QString& segment : segments) {
            if (!segment.isEmpty())
                basePath += QLatin1Char('/') + QString::fromLatin1(QUrl::toPercentEncoding(segment));
        }
        return basePath.isEmpty() ? QStringLiteral("/") : basePath;
    }

}

BrowseDescriptor BrowseDescriptor::library(QString libraryId, QString collectionType, QString name)
{
    BrowseDescriptor descriptor;
    descriptor.kind = BrowseKind::Library;
    descriptor.id = libraryId;
    descriptor.collectionType = collectionType;
    descriptor.name = name;
    return descriptor;
}

BrowseDescriptor BrowseDescriptor::folderChildren(QString folderId, QString name)
{
    BrowseDescriptor descriptor;
    descriptor.kind = BrowseKind::FolderChildren;
    descriptor.id = folderId;
    descriptor.name = name;
    return descriptor;
}

BrowseDescriptor BrowseDescriptor::person(QString personId, QString name)
{
    BrowseDescriptor descriptor;
    descriptor.kind = BrowseKind::Person;
    descriptor.id = personId;
    descriptor.name = name;
    return descriptor;
}

BrowseDescriptor BrowseDescriptor::genre(QString name, QString collectionType, QString accountId)
{
    BrowseDescriptor descriptor;
    descriptor.kind = BrowseKind::Genre;
    descriptor.name = name;
    descriptor.collectionType = collectionType;
    descriptor.accountId = accountId;
    return descriptor;
}

BrowseDescriptor BrowseDescriptor::studio(QString name, QString accountId)
{
    BrowseDescriptor descriptor;
    descriptor.kind = BrowseKind::Studio;
    descriptor.name = name;
    descriptor.accountId = accountId;
    return descriptor;
}

BrowseDescriptor BrowseDescriptor::seriesSeasons(QString seriesId, QString seriesName)
{
    BrowseDescriptor descriptor;
    descriptor.kind = BrowseKind::SeriesSeasons;
    descriptor.id = seriesId;
    descriptor.seriesId = seriesId;
    descriptor.name = seriesName;
    return descriptor;
}

BrowseDescriptor BrowseDescriptor::seasonEpisodes(QString seriesId, QString seasonId, QString seasonName)
{
    BrowseDescriptor descriptor;
    descriptor.kind = BrowseKind::SeasonEpisodes;
    descriptor.id = seasonId.isEmpty() ? seriesId : seasonId;
    descriptor.seriesId = seriesId;
    descriptor.seasonId = seasonId;
    descriptor.name = seasonName;
    return descriptor;
}

BrowseDescriptor BrowseDescriptor::playlist(QString playlistId, QString name)
{
    BrowseDescriptor descriptor;
    descriptor.kind = BrowseKind::Playlist;
    descriptor.id = playlistId;
    descriptor.name = name;
    return descriptor;
}

BrowseDescriptor BrowseDescriptor::boxSet(QString boxSetId, QString name)
{
    BrowseDescriptor descriptor;
    descriptor.kind = BrowseKind::BoxSet;
    descriptor.id = boxSetId;
    descriptor.name = name;
    return descriptor;
}

BrowseDescriptor BrowseDescriptor::artistAlbums(QString artistId, QString artistName)
{
    BrowseDescriptor descriptor;
    descriptor.kind = BrowseKind::ArtistAlbums;
    descriptor.id = artistId;
    descriptor.name = artistName;
    return descriptor;
}

bool BrowseDescriptor::isValid() const
{
    switch (kind) {
    case BrowseKind::Genre:
    case BrowseKind::Studio:
        return !name.trimmed().isEmpty();
    case BrowseKind::SeasonEpisodes:
        return !seriesId.isEmpty();
    case BrowseKind::Library:
    case BrowseKind::FolderChildren:
    case BrowseKind::Person:
    case BrowseKind::SeriesSeasons:
    case BrowseKind::Playlist:
    case BrowseKind::BoxSet:
    case BrowseKind::ArtistAlbums:
        return !id.isEmpty();
    case BrowseKind::None:
        break;
    }
    return false;
}

QString BrowseDescriptor::kindKey() const
{
    return browseKindKey(kind);
}

QString BrowseDescriptor::cacheKey(const QVariantMap& query) const
{
    QString key = kindKey();
    if (!seriesId.isEmpty())
        key += QStringLiteral("/series/%1").arg(seriesId);
    if (!id.isEmpty() && id != seriesId)
        key += QStringLiteral("/%1").arg(id);
    if (!seasonId.isEmpty() && seasonId != id)
        key += QStringLiteral("/season/%1").arg(seasonId);
    if (id.isEmpty() && !accountId.isEmpty())
        key += QStringLiteral("/%1").arg(accountId);
    if (id.isEmpty() && !name.isEmpty())
        key += QStringLiteral("/%1").arg(name);
    if (kind == BrowseKind::Library && !collectionType.isEmpty())
        key += QStringLiteral("/%1").arg(collectionType);

    const QString signature = querySignature(query);
    return signature.isEmpty() ? key : QStringLiteral("%1?%2").arg(key, signature);
}

QString exceptionMessage(const std::exception_ptr& exception)
{
    if (!exception)
        return QCoreApplication::translate("MediaTypes", "Unknown error");

    try {
        std::rethrow_exception(exception);
    } catch (const std::exception& error) {
        return QString::fromUtf8(error.what());
    } catch (...) {
        return QCoreApplication::translate("MediaTypes", "Unknown error");
    }
}

QString normalizedAudioOutputMode(const QString& mode)
{
    return normalizedPlatformAudioOutputMode(mode);
}

namespace {

    const QString credentialFragments
        = QStringLiteral("token|secret|password|passphrase|api[_-]?key|authorization|cookie|session[_-]?id|credential");
    const QString credentialNames = QStringLiteral("pw|pwd|code|pin|otp|signature|sig");

    QString redactPersonalText(QString message)
    {
        static const QRegularExpression personalField(
            QStringLiteral(
                R"REGEX(((?<![\w-])["']?(?:title|episode[_-]?name|library[_-]?name|user[_-]?name|server[_-]?url|address|item[_-]?id|profile[_-]?id|cache[_-]?key|device[_-]?id)["']?[ \t]*[:=][ \t]*)(?:<redacted:personal>|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|[^\s"',}]+))REGEX"),
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression ipv4(
            QStringLiteral("(?<![0-9])(?:[0-9]{1,3}\\.){3}[0-9]{1,3}(?::[0-9]{1,5})?(?![0-9])"));
        static const QRegularExpression bracketedIpv6(QStringLiteral("\\[[0-9A-Fa-f:]+\\](?::[0-9]{1,5})?"));
        static const QRegularExpression stableId(
            QStringLiteral("\\b(?:[0-9a-fA-F]{32}|[0-9a-fA-F]{40}|[0-9a-fA-F]{64}|[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-"
                           "[0-9a-fA-F]{12})\\b"));
        message.replace(personalField, QStringLiteral("\\1<redacted:personal>"));
        message.replace(ipv4, QStringLiteral("<redacted:address>"));
        message.replace(bracketedIpv6, QStringLiteral("<redacted:address>"));
        message.replace(stableId, QStringLiteral("<redacted:id>"));
        return message;
    }

    // The key of a matched `"code":` or `code=` field, without quotes, escapes or separator.
    QStringView fieldName(QStringView field)
    {
        const auto separator = [](QChar c) {
            return c == QLatin1Char('"') || c == QLatin1Char('\'') || c == QLatin1Char('\\') || c == QLatin1Char(':')
                || c == QLatin1Char('=') || c == QLatin1Char(' ') || c == QLatin1Char('\t');
        };
        qsizetype start = 0;
        while (start < field.size() && separator(field.at(start)))
            ++start;
        qsizetype end = start;
        while (end < field.size() && !separator(field.at(end)))
            ++end;
        return field.sliced(start, end - start);
    }

    QString redactLogText(const QString& text, bool discloseUrls)
    {
        // Match credentials before a URL inside the same value. Only a
        // standalone HTTP(S) URL can be disclosed by the local log opt-in.
        static const QRegularExpression sensitive(
            [] {
                const QString keyPrefix = QStringLiteral(R"((?<![\w%-])\\?["']?(?:)");
                const QString keySuffix = QStringLiteral(R"()\\?["']?[ \t]*[:=][ \t]*)");
                const QString quoted = QStringLiteral(
                    R"REGEX(<redacted:credential>|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\\\"(?:(?!\\\")[^\r\n])*\\\")REGEX");
                const QString headerNames = QStringLiteral(
                    R"((?:[a-z0-9_-]*(?:authorization|cookie)[a-z0-9_-]*|x[-_][a-z0-9_-]*token|x[-_]api[-_]key))");
                const QString fieldNames
                    = QStringLiteral("[a-z0-9_-]*(?:%1)[a-z0-9_-]*|%2").arg(credentialFragments, credentialNames);
                return QStringLiteral(
                    R"REGEX((?<header>%1%2%3)(?<headerValue>%4|[\[{][^\r\n]*|(?:(?!\\?["']\s*[,}])[^\r\n])*(?:\r?\n[ \t]+[^\r\n]*)*)|)REGEX"
                    R"REGEX((?<field>%1%5%3)(?<fieldValue>%4|[\[{"'][^\r\n]*|[^\s"',}&;]+)|)REGEX"
                    R"REGEX((?<url>\b[a-z][a-z0-9+.-]*(?::\\?/\\?/|\x253a\x252f\x252f)(?:\\/|[^\s"'<>\\])+|\bmagnet:\?[^\s"'<>\\]+)|)REGEX"
                    R"REGEX((?<query>(?:[?&]|\x253f|\x2526)[^=\s"'<>\\&]{1,256}(?:=|\x253d)[^\s"'<>\\]*))REGEX")
                    .arg(keyPrefix, headerNames, keySuffix, quoted, fieldNames);
            }(),
            QRegularExpression::CaseInsensitiveOption);
        QString output;
        output.reserve(text.size());
        qsizetype offset = 0;
        auto matches = sensitive.globalMatch(text);
        while (matches.hasNext()) {
            const auto match = matches.next();
            output += redactPersonalText(text.mid(offset, match.capturedStart() - offset));
            const auto header = match.capturedView(u"header");
            const auto field = match.capturedView(u"field");
            const auto url = match.capturedView(u"url");
            if (!header.isEmpty() || !field.isEmpty()) {
                output += header.isEmpty() ? field : header;
                const auto value = match.capturedView(header.isEmpty() ? u"fieldValue" : u"headerValue");
                QStringView quotes;
                if (value.startsWith(QLatin1String("\\\"")))
                    quotes = value.first(2);
                else if (value.startsWith(QLatin1Char('"')) || value.startsWith(QLatin1Char('\'')))
                    quotes = value.first(1);
                output += quotes;
                const auto bare = value.sliced(quotes.size());
                const bool closed = quotes.isEmpty() || bare.endsWith(quotes);
                const auto content = closed ? bare.chopped(quotes.size()) : bare;
                const bool errorCode = !field.isEmpty() && closed && isDiagnosticErrorCode(fieldName(field), content);
                output += errorCode ? content.toString() : QStringLiteral("<redacted:credential>");
                output += quotes;
            } else if (!url.isEmpty()) {
                const bool http = url.startsWith(QLatin1String("http://"), Qt::CaseInsensitive)
                    || url.startsWith(QLatin1String("https://"), Qt::CaseInsensitive);
                if (http && discloseUrls)
                    output += url;
                else
                    output += QStringLiteral("<redacted:url>");
            } else {
                output += QStringLiteral("<redacted:query>");
            }
            offset = match.capturedEnd();
        }
        output += redactPersonalText(text.mid(offset));
        return output;
    }

} // namespace

void setDiagnosticUrlsUnredacted(bool enabled)
{
    g_diagnosticUrlsUnredacted.store(enabled, std::memory_order_relaxed);
}

bool diagnosticUrlsUnredacted()
{
    return g_diagnosticUrlsUnredacted.load(std::memory_order_relaxed);
}

bool isDiagnosticCredentialKey(QStringView key)
{
    static const QRegularExpression pattern(
        QStringLiteral("(?:%1)|\\A(?:%2)\\z").arg(credentialFragments, credentialNames),
        QRegularExpression::CaseInsensitiveOption);
    return pattern.matchView(key).hasMatch();
}

bool isDiagnosticErrorCode(QStringView key, QStringView value)
{
    if (key.compare(QLatin1String("code"), Qt::CaseInsensitive) != 0
        && key.compare(QLatin1String("reason"), Qt::CaseInsensitive) != 0
        && key.compare(QLatin1String("error"), Qt::CaseInsensitive) != 0)
        return false;
    static const QRegularExpression vocabulary(QStringLiteral("\\A[a-z][a-z0-9_]{0,40}\\z"));
    if (!vocabulary.matchView(value).hasMatch())
        return false;
    // Words and short numbers (http_404), never one mixed run such as a
    // lowercase hex token, nor a run of digits long enough to be a PIN.
    for (const auto part : value.tokenize(QLatin1Char('_'))) {
        const bool letters = std::all_of(part.begin(), part.end(), [](QChar c) { return c.isLower(); });
        const bool digits
            = part.size() <= 3 && std::all_of(part.begin(), part.end(), [](QChar c) { return c.isDigit(); });
        if (!letters && !digits)
            return false;
    }
    return true;
}

QString sanitizedDiagnosticUrl(QString url, qsizetype maxLength)
{
    const bool disclose = diagnosticUrlsUnredacted();
    url = redactLogText(url, disclose);
    if (disclose
        && (url.startsWith(QLatin1String("https://"), Qt::CaseInsensitive)
            || url.startsWith(QLatin1String("http://"), Qt::CaseInsensitive)))
        return url;
    return maxLength >= 0 ? url.left(maxLength) : url;
}

QString sanitizedLogMessage(QString message, bool allowDiagnosticUrls)
{
    // Qt Quick includes failed image source URIs in warnings. Artwork
    // provider paths can contain an entire percent-encoded signed URL.
    static const QRegularExpression artworkUrl(
        QStringLiteral("\\bimage://(?:artwork|trickplay)/[^\\s\\\"'<>]+"), QRegularExpression::CaseInsensitiveOption);
    message.replace(artworkUrl, QStringLiteral("<redacted:url>"));
    return redactLogText(message, allowDiagnosticUrls && diagnosticUrlsUnredacted());
}

std::optional<MediaSegment::Kind> MediaSegment::kind() const
{
    const QString name = type.trimmed();
    if (name.compare(QLatin1String("Credits"), Qt::CaseInsensitive) == 0)
        return Kind::Outro;
    for (size_t i = 0; i < kMediaSegmentTypes.size(); ++i) {
        if (name.compare(QLatin1String(kMediaSegmentTypes[i]), Qt::CaseInsensitive) == 0)
            return static_cast<Kind>(i);
    }
    return std::nullopt;
}

bool MediaSegment::sameRange(const MediaSegment& other) const
{
    return std::tie(type, startTicks, endTicks) == std::tie(other.type, other.startTicks, other.endTicks);
}

std::vector<MediaSegment> sanitizeMediaSegments(std::vector<MediaSegment> segments)
{
    for (MediaSegment& segment : segments) {
        const auto kind = segment.kind();
        segment.type = kind ? QString::fromLatin1(kMediaSegmentTypes[static_cast<size_t>(*kind)]) : QString();
    }
    std::erase_if(segments, [](const MediaSegment& segment) {
        return segment.type.isEmpty() || segment.startTicks < 0 || segment.startTicks >= segment.endTicks;
    });
    std::ranges::sort(segments, [](const MediaSegment& left, const MediaSegment& right) {
        if (left.startTicks != right.startTicks)
            return left.startTicks < right.startTicks;
        if (left.endTicks != right.endTicks)
            return left.endTicks > right.endTicks;
        return std::tie(left.type, left.id) < std::tie(right.type, right.id);
    });
    const auto duplicates = std::ranges::unique(segments, &MediaSegment::sameRange);
    segments.erase(duplicates.begin(), duplicates.end());
    return segments;
}

QUrl serverUrlWithPath(const QString& serverUrl, const QStringList& segments)
{
    QUrl url(serverUrl);
    url.setPath(serverPath(url.path(), segments), QUrl::StrictMode);
    return url;
}

bool MovieItem::isPlayable() const
{
    return isPlayableItem(*this);
}

bool MovieItem::isLookupOnly() const
{
    return !playable && isPlayableItem(*this);
}

QString MovieItem::playActionLabel() const
{
    return normalizedResumeTicks(resumeTicks, runtimeTicks) > 0 ? QCoreApplication::translate("MediaTypes", "Resume")
                                                                : QCoreApplication::translate("MediaTypes", "Play");
}

QString MovieItem::subtitle() const
{
    return itemSubtitle(*this);
}

QString MovieItem::episodeCode() const
{
    return itemEpisodeCode(*this);
}

bool isAiringProgramme(const MovieItem& item, qint64 nowMs)
{
    return item.itemType == QStringLiteral("TvProgram") && !item.channelId.isEmpty() && item.startMs <= nowMs
        && nowMs < item.endMs;
}

MovieItem liveChannelItem(const MovieItem& programme)
{
    MovieItem channel;
    channel.id = programme.channelId;
    channel.itemType = QStringLiteral("TvChannel");
    channel.title = programme.channelName.isEmpty() ? programme.title : programme.channelName;
    channel.airingId = programme.id;
    channel.airingTitle = programme.title;
    channel.airingStartMs = programme.startMs;
    channel.airingEndMs = programme.endMs;
    channel.tunable = programme.tunable;
    return channel;
}

bool isPlayableItem(const MovieItem& item)
{
    if (item.isVirtualItem || item.locationType.compare(QStringLiteral("Virtual"), Qt::CaseInsensitive) == 0)
        return false;
    if (item.itemType == QStringLiteral("TvProgram"))
        return item.tunable && isAiringProgramme(item, QDateTime::currentMSecsSinceEpoch());
    if (item.itemType == QStringLiteral("TvChannel"))
        return item.tunable;
    return item.itemType == QStringLiteral("Movie") || item.itemType == QStringLiteral("Episode")
        || item.itemType == QStringLiteral("MusicVideo") || item.itemType == QStringLiteral("Video")
        || item.itemType == QStringLiteral("Audio") || item.itemType == QStringLiteral("AudioBook")
        || item.itemType == QStringLiteral("Trailer");
}

int effectiveEpisodeEnd(const MovieItem& item)
{
    if (item.episodeNumber > 0 && item.episodeNumberEnd > item.episodeNumber)
        return item.episodeNumberEnd;
    return item.episodeNumber;
}

bool isMultiEpisode(const MovieItem& item)
{
    return item.itemType == QStringLiteral("Episode") && item.episodeNumber > 0
        && item.episodeNumberEnd > item.episodeNumber;
}

QStringList itemCoveredIds(const MovieItem& item)
{
    QStringList ids;
    const auto appendUnique = [&ids](const QString& candidate) {
        if (!candidate.isEmpty() && !ids.contains(candidate))
            ids.append(candidate);
    };
    appendUnique(item.id);
    for (const QString& covered : item.coveredItemIds)
        appendUnique(covered);
    return ids;
}

bool itemCoversId(const MovieItem& item, const QString& itemId)
{
    if (itemId.isEmpty())
        return false;
    return item.id == itemId || item.coveredItemIds.contains(itemId);
}

bool setItemPlayedState(MovieItem& item, const QString& itemId, bool played)
{
    if (!itemCoversId(item, itemId))
        return false;

    const QStringList covered = itemCoveredIds(item);
    if (covered.size() <= 1) {
        const bool clearsResume = item.resumeTicks != 0;
        if (item.played == played && !clearsResume)
            return false;
        item.played = played;
        item.resumeTicks = 0;
        item.playedCoveredItemIds.clear();
        return true;
    }

    QStringList playedIds = item.playedCoveredItemIds;
    if (item.played && playedIds.isEmpty())
        playedIds = covered;

    const bool hadId = playedIds.contains(itemId);
    if (played && !hadId)
        playedIds.append(itemId);
    else if (!played && hadId)
        playedIds.removeAll(itemId);

    const bool allPlayed = std::all_of(
        covered.cbegin(), covered.cend(), [&playedIds](const QString& id) { return playedIds.contains(id); });
    const qint64 nextResume = (allPlayed || !played) ? 0 : item.resumeTicks;
    if (item.played == allPlayed && item.resumeTicks == nextResume && item.playedCoveredItemIds == playedIds)
        return false;

    item.playedCoveredItemIds = std::move(playedIds);
    item.played = allPlayed;
    item.resumeTicks = nextResume;
    return true;
}

bool itemsShareMediaFile(const MovieItem& left, const MovieItem& right)
{
    return !left.mediaFileId.isEmpty() && left.mediaFileId == right.mediaFileId;
}

namespace {

    bool isGenericSingleEpisodeTitle(const QString& title, int number)
    {
        if (number <= 0)
            return false;
        const QString normalized = title.simplified();
        constexpr QLatin1StringView prefix("Episode ");
        if (!normalized.startsWith(prefix, Qt::CaseInsensitive))
            return false;
        bool validNumber = false;
        const int titleNumber = normalized.sliced(prefix.size()).toInt(&validNumber);
        return validNumber && titleNumber == number;
    }

    bool isGenericAnyEpisodeTitle(const QString& title)
    {
        const QString normalized = title.simplified();
        static const QRegularExpression pattern(
            QStringLiteral("^episodes?\\s+\\d+(?:\\s*[-\u2013]\\s*\\d+)?$"), QRegularExpression::CaseInsensitiveOption);
        return pattern.match(normalized).hasMatch();
    }

    QString joinMultiEpisodeTitles(const MovieItem& first, const MovieItem& second)
    {
        QStringList parts;
        const auto addParts = [&parts](const QString& rawTitle) {
            const QStringList pieces = rawTitle.split(QStringLiteral(" / "), Qt::SkipEmptyParts);
            for (const QString& piece : pieces) {
                const QString trimmed = piece.trimmed();
                if (trimmed.isEmpty())
                    continue;
                const bool exists = std::any_of(parts.cbegin(), parts.cend(), [&trimmed](const QString& existing) {
                    return existing.compare(trimmed, Qt::CaseInsensitive) == 0;
                });
                if (!exists)
                    parts.append(trimmed);
            }
        };
        addParts(first.title);
        addParts(second.title);
        if (parts.isEmpty())
            return {};
        const bool anyNonGeneric = std::any_of(
            parts.cbegin(), parts.cend(), [](const QString& part) { return !isGenericAnyEpisodeTitle(part); });
        if (anyNonGeneric) {
            parts.erase(std::remove_if(parts.begin(), parts.end(), isGenericAnyEpisodeTitle), parts.end());
        }
        return combinedEpisodeTitle(parts.join(QStringLiteral(" / ")));
    }

} // namespace

QString combinedEpisodeTitle(const QString& title)
{
    const QStringList pieces = title.split(QStringLiteral(" / "), Qt::SkipEmptyParts);
    if (pieces.size() < 2)
        return title;
    // A trailing part marker: "(1)", "(Part 2)", ", Part One", " - Pt. II".
    static const QRegularExpression partMarker(
        QStringLiteral("^(.+?)(?:\\s*\\((?:part\\s+)?(?:\\d+|[ivx]+|one|two|three|four|five|six)\\)"
                       "|\\s*[,:\u2013-]?\\s*(?:part|pt\\.?)\\s+(?:\\d+|[ivx]+|one|two|three|four|five|six))$"),
        QRegularExpression::CaseInsensitiveOption);
    QString base;
    for (const QString& piece : pieces) {
        const QString trimmed = piece.simplified();
        const auto match = partMarker.match(trimmed);
        const QString pieceBase = match.hasMatch() ? match.captured(1).trimmed() : trimmed;
        if (pieceBase.isEmpty() || (!base.isEmpty() && base.compare(pieceBase, Qt::CaseInsensitive) != 0))
            return title;
        if (base.isEmpty())
            base = pieceBase;
    }
    return base;
}

MovieItem mergeMultiEpisodeItems(const MovieItem& primary, const MovieItem& other)
{
    if (primary.seasonNumber > 0 && other.seasonNumber > 0 && primary.seasonNumber != other.seasonNumber)
        return primary;

    const auto orderOf = [](const MovieItem& entry) {
        const int season = entry.seasonNumber > 0 ? entry.seasonNumber : std::numeric_limits<int>::max();
        const int episode = entry.episodeNumber > 0 ? entry.episodeNumber : std::numeric_limits<int>::max();
        return std::pair(season, episode);
    };
    const bool otherFirst = orderOf(other) < orderOf(primary);
    const MovieItem& base = otherFirst ? other : primary;
    const MovieItem& tail = otherFirst ? primary : other;

    MovieItem merged = base;
    if (base.episodeNumber > 0 && tail.episodeNumber > 0) {
        merged.episodeNumber = std::min(base.episodeNumber, tail.episodeNumber);
        const int maxEnd = std::max(effectiveEpisodeEnd(base), effectiveEpisodeEnd(tail));
        merged.episodeNumberEnd = maxEnd > merged.episodeNumber ? maxEnd : 0;
    } else {
        merged.episodeNumber = std::max(base.episodeNumber, tail.episodeNumber);
        const int maxEnd = std::max(base.episodeNumberEnd, tail.episodeNumberEnd);
        merged.episodeNumberEnd = (merged.episodeNumber > 0 && maxEnd > merged.episodeNumber) ? maxEnd : 0;
    }
    if (merged.seasonNumber <= 0)
        merged.seasonNumber = tail.seasonNumber;
    if (merged.mediaFileId.isEmpty())
        merged.mediaFileId = tail.mediaFileId;

    merged.title = joinMultiEpisodeTitles(base, tail);
    if (merged.overview.isEmpty())
        merged.overview = tail.overview;
    if (merged.mediaSources.isEmpty())
        merged.mediaSources = tail.mediaSources;

    QStringList covered = itemCoveredIds(base);
    for (const QString& id : itemCoveredIds(tail)) {
        if (!covered.contains(id))
            covered.append(id);
    }
    merged.coveredItemIds = covered.size() > 1 ? covered : QStringList {};

    const auto playedIdsOf = [](const MovieItem& entry) -> QStringList {
        const QStringList entryCovered = itemCoveredIds(entry);
        if (entryCovered.size() <= 1)
            return entry.played && !entry.id.isEmpty() ? QStringList { entry.id } : QStringList {};
        if (entry.played && entry.playedCoveredItemIds.isEmpty())
            return entryCovered;
        return entry.playedCoveredItemIds;
    };
    QStringList playedIds;
    for (const QString& id : playedIdsOf(base)) {
        if (covered.contains(id) && !playedIds.contains(id))
            playedIds.append(id);
    }
    for (const QString& id : playedIdsOf(tail)) {
        if (covered.contains(id) && !playedIds.contains(id))
            playedIds.append(id);
    }
    merged.playedCoveredItemIds = covered.size() > 1 ? playedIds : QStringList {};

    merged.runtimeTicks = std::max(base.runtimeTicks, tail.runtimeTicks);
    merged.played = !covered.isEmpty()
        && std::all_of(
            covered.cbegin(), covered.cend(), [&playedIds](const QString& id) { return playedIds.contains(id); });
    if (merged.played) {
        merged.resumeTicks = 0;
    } else {
        qint64 place = 0;
        for (const qint64 ticks : { base.resumeTicks, tail.resumeTicks }) {
            merged.resumeTicks = ticks;
            place = std::max(place, placeOf(merged));
        }
        merged.resumeTicks = place;
    }
    merged.playCount = std::max(base.playCount, tail.playCount);
    if (merged.episodeLabel.isEmpty())
        merged.episodeLabel = tail.episodeLabel;
    return merged;
}

std::vector<MovieItem> collapseMultiEpisodeItems(std::vector<MovieItem> items)
{
    std::vector<MovieItem> collapsed;
    collapsed.reserve(items.size());
    QHash<QString, size_t> fileIndex;
    for (MovieItem& item : items) {
        if (item.itemType == QStringLiteral("Episode") && !item.mediaFileId.isEmpty()) {
            const QString key = item.seriesId + QLatin1Char('\n') + QString::number(item.seasonNumber)
                + QLatin1Char('\n') + item.mediaFileId;
            const auto existing = fileIndex.constFind(key);
            if (existing != fileIndex.cend()) {
                collapsed[*existing] = mergeMultiEpisodeItems(collapsed[*existing], item);
                continue;
            }
            fileIndex.insert(key, collapsed.size());
        }
        collapsed.push_back(std::move(item));
    }
    return collapsed;
}

QString itemSubtitle(const MovieItem& item)
{
    if (item.itemType == QStringLiteral("Series")) {
        if (!item.episodeLabel.isEmpty())
            return item.episodeLabel;
        if (item.year <= 0)
            return QStringLiteral("Series");
        if (item.status.compare(QStringLiteral("Continuing"), Qt::CaseInsensitive) == 0)
            return QStringLiteral("%1 - Present").arg(item.year);
        const int endYear = QDate::fromString(item.endDate.left(10), Qt::ISODate).year();
        return endYear > item.year ? QStringLiteral("%1 - %2").arg(item.year).arg(endYear) : QString::number(item.year);
    }
    if (item.itemType == QStringLiteral("Season")) {
        if (item.recursiveItemCount > 0)
            return item.recursiveItemCount == 1 ? QStringLiteral("1 episode")
                                                : QStringLiteral("%1 episodes").arg(item.recursiveItemCount);
        return item.year > 0 ? QString::number(item.year) : QString();
    }
    if (item.itemType == QStringLiteral("Episode")) {
        if (!item.episodeLabel.isEmpty())
            return item.episodeLabel;
        if (item.seasonNumber > 0 && item.episodeNumber > 0) {
            if (isMultiEpisode(item)) {
                return QStringLiteral("S%1:E%2\u2013E%3")
                    .arg(item.seasonNumber, 2, 10, QLatin1Char('0'))
                    .arg(item.episodeNumber, 2, 10, QLatin1Char('0'))
                    .arg(item.episodeNumberEnd, 2, 10, QLatin1Char('0'));
            }
            return QStringLiteral("S%1:E%2")
                .arg(item.seasonNumber, 2, 10, QLatin1Char('0'))
                .arg(item.episodeNumber, 2, 10, QLatin1Char('0'));
        }
        if (isMultiEpisode(item))
            return QCoreApplication::translate("MediaTypes", "Episodes %1\u2013%2")
                .arg(item.episodeNumber)
                .arg(item.episodeNumberEnd);
        return item.episodeNumber > 0 ? QCoreApplication::translate("MediaTypes", "Episode %1").arg(item.episodeNumber)
                                      : QCoreApplication::translate("MediaTypes", "Episode");
    }
    // A channel says what is on it; a programme says where.
    if (item.itemType == QStringLiteral("TvChannel"))
        return item.airingTitle.isEmpty() ? item.channelNumber : item.airingTitle;
    if (item.itemType == QStringLiteral("TvProgram"))
        return item.channelName;
    return item.year > 0 ? QString::number(item.year) : QString();
}

QString itemDisplaySubtitle(const MovieItem& item)
{
    const QString subtitle = itemSubtitle(item);
    if (item.itemType == QStringLiteral("Episode") && !item.title.isEmpty())
        return subtitle.isEmpty() ? item.title : QStringLiteral("%1 · %2").arg(subtitle, item.title);
    return subtitle;
}

QString itemEpisodeCode(const MovieItem& item)
{
    if (item.itemType != QStringLiteral("Episode") || item.seasonNumber <= 0 || item.episodeNumber <= 0)
        return {};
    if (isMultiEpisode(item)) {
        return QStringLiteral("S%1E%2\u2013E%3")
            .arg(item.seasonNumber, 2, 10, QLatin1Char('0'))
            .arg(item.episodeNumber, 2, 10, QLatin1Char('0'))
            .arg(item.episodeNumberEnd, 2, 10, QLatin1Char('0'));
    }
    return QStringLiteral("S%1E%2")
        .arg(item.seasonNumber, 2, 10, QLatin1Char('0'))
        .arg(item.episodeNumber, 2, 10, QLatin1Char('0'));
}

bool isGenericEpisodeTitle(const MovieItem& item)
{
    if (item.itemType != QStringLiteral("Episode") || item.episodeNumber <= 0)
        return false;
    if (isGenericSingleEpisodeTitle(item.title, item.episodeNumber))
        return true;
    if (!isMultiEpisode(item))
        return false;
    const QString normalized = item.title.simplified();
    static const QRegularExpression rangePattern(
        QStringLiteral("^episodes?\\s+(\\d+)\\s*[-\u2013]\\s*(\\d+)$"), QRegularExpression::CaseInsensitiveOption);
    if (const auto match = rangePattern.match(normalized); match.hasMatch()) {
        bool startOk = false;
        bool endOk = false;
        const int start = match.captured(1).toInt(&startOk);
        const int end = match.captured(2).toInt(&endOk);
        return startOk && endOk && start == item.episodeNumber && end == item.episodeNumberEnd;
    }
    const QStringList pieces = item.title.split(QStringLiteral(" / "), Qt::SkipEmptyParts);
    if (pieces.size() > 1) {
        return std::all_of(pieces.cbegin(), pieces.cend(), [&item](const QString& piece) {
            const QString trimmed = piece.simplified();
            constexpr QLatin1StringView prefix("Episode ");
            if (!trimmed.startsWith(prefix, Qt::CaseInsensitive))
                return false;
            bool ok = false;
            const int n = trimmed.sliced(prefix.size()).toInt(&ok);
            return ok && n >= item.episodeNumber && n <= item.episodeNumberEnd;
        });
    }
    return false;
}

int episodicPlaybackStartIndex(const std::vector<MovieItem>& episodes)
{
    const bool regular = std::any_of(episodes.begin(), episodes.end(),
        [](const MovieItem& item) { return item.seasonNumber != 0 && isPlayableItem(item); });
    const auto eligible = [regular](const MovieItem& item) { return !regular || item.seasonNumber != 0; };
    QDateTime earliest;
    QDateTime latest;
    bool allDatedAndWatched = true;
    int anchor = -1;
    for (int i = 0; i < int(episodes.size()); ++i) {
        const auto& item = episodes[size_t(i)];
        if (!eligible(item))
            continue;
        const auto played = QDateTime::fromString(item.datePlayed, Qt::ISODateWithMs);
        if (isPlayableItem(item)) {
            allDatedAndWatched &= item.played && played.isValid();
            if (played.isValid() && (!earliest.isValid() || played < earliest))
                earliest = played;
        }
        if (played.isValid() && (!latest.isValid() || played >= latest)) {
            latest = played;
            anchor = i;
        } else if (!latest.isValid() && item.played) {
            anchor = i;
        }
    }

    int first = -1;
    int gap = -1;
    int next = -1;
    int replay = -1;
    for (int i = 0; i < int(episodes.size()); ++i) {
        const auto& item = episodes[size_t(i)];
        if (!eligible(item) || !isPlayableItem(item))
            continue;
        if (first < 0)
            first = i;
        if ((i == anchor || (!latest.isValid() && i > anchor)) && placeOf(item) > 0)
            return i;
        if (i > anchor && replay < 0)
            replay = i;
        if (item.played)
            continue;
        if (gap < 0)
            gap = i;
        if (i >= anchor && next < 0)
            next = i;
    }
    if (next >= 0)
        return next;
    if (gap >= 0)
        return gap;
    // Marking a series watched can stamp each episode separately, in any order.
    if (allDatedAndWatched && earliest.isValid() && earliest.msecsTo(latest) <= 5 * 60 * 1000)
        return first;
    return replay >= 0 ? replay : first;
}

QVariantMap formatMediaInfo(const MovieItem& item, const QString& preferredAudioLanguage)
{
    if (item.id.isEmpty())
        return {};

    QVariantMap info { { QStringLiteral("date"), releaseDateLabel(item.premiereDate) },
        { QStringLiteral("runtime"), runtimeLabel(item.runtimeTicks) } };

    const MediaSourceInfo *source = nullptr;
    for (const MediaSourceInfo& candidate : item.mediaSources) {
        if (!candidate.streams.isEmpty()) {
            source = &candidate;
            break;
        }
    }
    if (!source)
        return info;

    const MediaStreamInfo *selectedAudio = nullptr;
    const MediaStreamInfo *selectedVideo = nullptr;
    const MediaStreamInfo *defaultAudio = nullptr;
    QStringList audioLanguages;
    QStringList subtitleLanguages;
    int audioCount = 0;
    QString resolution;
    for (const MediaStreamInfo& stream : source->streams) {
        if (stream.type.compare(QStringLiteral("Video"), Qt::CaseInsensitive) == 0) {
            if (!selectedVideo)
                selectedVideo = &stream;
            if (resolution.isEmpty())
                resolution = resolutionLabel(stream.width, stream.height);
        } else if (stream.type.compare(QStringLiteral("Audio"), Qt::CaseInsensitive) == 0) {
            ++audioCount;
            const QString tag = languageTag(stream.language);
            if (tag != QStringLiteral("UND") && !audioLanguages.contains(tag))
                audioLanguages.push_back(tag);
            if (!selectedAudio && streamLanguagesMatch(preferredAudioLanguage, stream.language))
                selectedAudio = &stream;
            if (!defaultAudio || (stream.isDefault && !defaultAudio->isDefault))
                defaultAudio = &stream;
        } else if (stream.type.compare(QStringLiteral("Subtitle"), Qt::CaseInsensitive) == 0) {
            if (!subtitleLanguages.contains(languageTag(stream.language)))
                subtitleLanguages.push_back(languageTag(stream.language));
        }
    }
    if (!selectedAudio)
        selectedAudio = defaultAudio;

    info.insert(QStringLiteral("resolution"), resolution);
    if (selectedVideo)
        info.insert(QStringLiteral("hdr"), hdrFormatLabel(*selectedVideo));

    if (selectedAudio) {
        const QString selectedLanguage = languageTag(selectedAudio->language);
        if (selectedLanguage != QStringLiteral("UND")) {
            audioLanguages.removeOne(selectedLanguage);
            audioLanguages.prepend(selectedLanguage);
        }
        QStringList parts;
        if (!audioLanguages.isEmpty())
            parts.push_back(audioLanguages.join(QLatin1Char(' ')));
        const QString layout = channelLayoutLabel(selectedAudio->channels);
        if (!layout.isEmpty())
            parts.push_back(layout);
        if (audioCount > 1)
            parts.push_back(QStringLiteral("×%1").arg(audioCount));
        info.insert(QStringLiteral("audio"), parts.join(QLatin1Char(' ')));
    }

    if (!subtitleLanguages.isEmpty()) {
        const qsizetype shown = std::min<qsizetype>(4, subtitleLanguages.size());
        QString subs = subtitleLanguages.mid(0, shown).join(QLatin1Char(' '));
        if (subtitleLanguages.size() > shown)
            subs += QStringLiteral(" +%1").arg(subtitleLanguages.size() - shown);
        info.insert(QStringLiteral("subs"), subs);
    }
    return info;
}

bool isMeaningfulResumePosition(qint64 resumeTicks, qint64 runtimeTicks)
{
    if (resumeTicks < 5 * kTicksPerSecond)
        return false;
    if (runtimeTicks <= 0)
        return true;

    // Near-end position is still progress until an explicit watched mutation.
    // Completion percentage belongs to the player's stop policy, not to every
    // screen's resume normalization.
    return resumeTicks < runtimeTicks;
}

bool keepsPlace(QStringView itemType, qint64 runtimeTicks, qint64 positionTicks)
{
    if (itemType != u"Audio")
        return true;
    return runtimeTicks > 0 ? runtimeTicks >= 20 * 60 * kTicksPerSecond : positionTicks > 10 * 60 * kTicksPerSecond;
}

qint64 normalizedResumeTicks(qint64 resumeTicks, qint64 runtimeTicks)
{
    return isMeaningfulResumePosition(resumeTicks, runtimeTicks) ? resumeTicks : 0;
}

qint64 placeOf(const MovieItem& item)
{
    if (!keepsPlace(item.itemType, item.runtimeTicks, item.resumeTicks))
        return 0;
    qint64 longest = item.runtimeTicks;
    if (item.mediaSources.isEmpty() && item.versionCount != 1
        && (item.itemType == QStringLiteral("Movie") || item.itemType == QStringLiteral("Episode")))
        longest = 0;
    if (longest > 0)
        for (const auto& file : item.mediaSources)
            longest = std::max(longest, file.runtimeTicks);
    return normalizedResumeTicks(item.resumeTicks, longest);
}

qint64 playbackPositionTicks(double seconds)
{
    const double ticks = seconds * kTicksPerSecond;
    if (!(ticks > 0))
        return 0;
    if (ticks >= 0x1p63)
        return std::numeric_limits<qint64>::max();
    return static_cast<qint64>(ticks);
}

} // namespace Spool
