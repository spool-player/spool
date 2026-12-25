#include "LibraryQuery.h"
#include "../common/VariantUtils.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QMetaType>
#include <QSet>

#include <algorithm>
#include <cmath>

namespace Spool {

namespace {

    const QStringList listKeys = {
        QStringLiteral("filters"),
        QStringLiteral("genres"),
        QStringLiteral("officialRatings"),
        QStringLiteral("tags"),
        QStringLiteral("years"),
        QStringLiteral("studioIds"),
        QStringLiteral("seriesStatus"),
        QStringLiteral("videoTypes"),
        QStringLiteral("includeItemTypes"),
    };
    const QStringList boolKeys = {
        QStringLiteral("isHd"),
        QStringLiteral("is4K"),
        QStringLiteral("is3D"),
        QStringLiteral("isHdr"),
        QStringLiteral("hasSubtitles"),
        QStringLiteral("hasTrailer"),
        QStringLiteral("hasSpecialFeature"),
        QStringLiteral("hasThemeSong"),
        QStringLiteral("hasThemeVideo"),
        QStringLiteral("specialEpisode"),
        QStringLiteral("isMissing"),
        QStringLiteral("isUnaired"),
    };
    const QSet<QString> sortFields = {
        QStringLiteral("SortName"),
        QStringLiteral("Random"),
        QStringLiteral("CommunityRating"),
        QStringLiteral("CriticRating"),
        QStringLiteral("DateCreated"),
        QStringLiteral("DatePlayed"),
        QStringLiteral("SeriesDatePlayed"),
        QStringLiteral("DateLastContentAdded"),
        QStringLiteral("OfficialRating"),
        QStringLiteral("PremiereDate"),
        QStringLiteral("PlayCount"),
        QStringLiteral("Runtime"),
    };

    bool isSeriesLibrary(const LibraryItem& library)
    {
        return library.collectionType == QStringLiteral("tvshows");
    }

    QString keyDigest(const QByteArray& bytes)
    {
        return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
    }

    int yearValue(const QVariant& value)
    {
        bool ok = false;
        const int year = value.toString().toInt(&ok);
        return ok && year > 0 ? std::clamp(year, kFirstLibraryYear, kLastLibraryYear) : 0;
    }

    QStringList normalizedList(const QVariantMap& query, const QString& key)
    {
        QStringList values;
        const QVariant value = query.value(key);
        if (value.typeId() == QMetaType::QStringList || value.typeId() == QMetaType::QVariantList) {
            for (const QVariant& entry : value.toList()) {
                if (values.size() == 256)
                    break;
                QString text = entry.toString().trimmed();
                if (key == QLatin1String("years")) {
                    const int year = yearValue(entry);
                    text = year ? QString::number(year) : QString();
                }
                if (!text.isEmpty() && text.size() <= 256 && !values.contains(text))
                    values.append(text);
            }
        }
        values.sort();
        return values;
    }

} // namespace

QVariantMap defaultLibraryQuery(const LibraryItem& library)
{
    Q_UNUSED(library);
    return {
        { QStringLiteral("sortBy"), QStringLiteral("SortName") },
        { QStringLiteral("sortOrder"), QStringLiteral("Ascending") },
    };
}

bool supportsLatestLibraryRow(const LibraryItem& library)
{
    static const QSet<QString> excluded = {
        QStringLiteral("playlists"),
        QStringLiteral("livetv"),
        QStringLiteral("boxsets"),
        QStringLiteral("channels"),
        QStringLiteral("folders"),
    };
    return !library.id.isEmpty() && !excluded.contains(library.collectionType);
}

QStringList libraryQueryStringList(const QVariantMap& query, const QString& key)
{
    return stringListFromVariantMap(query, key);
}

QString accountStateDigest(const QString& accountId)
{
    return keyDigest(accountId.toUtf8());
}

QString libraryViewSettingsGroup(const QString& accountId)
{
    // Hash each opaque ID separately. The whole account can be forgotten
    // even if some of its libraries have been offline for months.
    return QString(LibraryViewsGroup) + QLatin1Char('/') + accountStateDigest(accountId);
}

QString libraryViewSettingsKey(const QString& accountId, const QString& libraryId)
{
    return libraryViewSettingsGroup(accountId) + QLatin1Char('/') + keyDigest(libraryId.toUtf8());
}

QVariantMap normalizedLibraryQuery(const QVariantMap& query)
{
    QVariantMap result = defaultLibraryQuery({});
    const QString sortBy = query.value(QStringLiteral("sortBy")).toString();
    if (sortFields.contains(sortBy))
        result.insert(QStringLiteral("sortBy"), sortBy);
    if (query.value(QStringLiteral("sortOrder")).toString() == QLatin1String("Descending"))
        result.insert(QStringLiteral("sortOrder"), QStringLiteral("Descending"));

    for (const QString& key : listKeys) {
        QStringList values = normalizedList(query, key);
        if (key == QLatin1String("filters"))
            values.removeIf([](const QString& value) { return value != QLatin1String("IsFavorite"); });
        if (!values.isEmpty())
            result.insert(key, values);
    }
    for (const QString& key : boolKeys) {
        const QVariant value = query.value(key);
        // A false value is an actual constraint for the tri-state filters.
        if (value.typeId() == QMetaType::Bool)
            result.insert(key, value);
    }
    const QString alphabet = query.value(QStringLiteral("alphabet")).toString();
    if (!alphabet.isEmpty() && alphabet.size() <= 8)
        result.insert(QStringLiteral("alphabet"), alphabet);

    const QString watched = query.value(QStringLiteral("watched")).toString();
    if (watched == QLatin1String("unwatched") || watched == QLatin1String("inProgress")
        || watched == QLatin1String("watched"))
        result.insert(QStringLiteral("watched"), watched);

    int from = yearValue(query.value(QStringLiteral("yearFrom")));
    int to = yearValue(query.value(QStringLiteral("yearTo")));
    if (from > to && to > 0)
        std::swap(from, to);
    if (from)
        result.insert(QStringLiteral("yearFrom"), from);
    if (to)
        result.insert(QStringLiteral("yearTo"), to);

    bool ok = false;
    const double rating = query.value(QStringLiteral("minRating")).toString().toDouble(&ok);
    if (ok && std::isfinite(rating) && rating > 0)
        result.insert(QStringLiteral("minRating"), std::min(rating, 10.0));
    return result;
}

int activeLibraryFilterCount(const QVariantMap& query)
{
    int count = 0;
    for (const QString& key : listKeys)
        count += libraryQueryStringList(query, key).size();
    for (const QString& key : boolKeys)
        count += query.value(key).typeId() == QMetaType::Bool;
    count += !query.value(QStringLiteral("alphabet")).toString().trimmed().isEmpty();
    const QString watched = query.value(QStringLiteral("watched")).toString();
    count += watched == QLatin1String("unwatched") || watched == QLatin1String("inProgress")
        || watched == QLatin1String("watched");
    count += yearValue(query.value(QStringLiteral("yearFrom"))) > 0
        || yearValue(query.value(QStringLiteral("yearTo"))) > 0;
    bool ratingOk = false;
    const double rating = query.value(QStringLiteral("minRating")).toString().toDouble(&ratingOk);
    count += ratingOk && std::isfinite(rating) && rating > 0;
    return count;
}

bool libraryQueryFollowsPlays(const QVariantMap& query)
{
    static const QSet<QString> sorts { QStringLiteral("DatePlayed"), QStringLiteral("SeriesDatePlayed"),
        QStringLiteral("PlayCount") };
    return sorts.contains(query.value(QStringLiteral("sortBy")).toString())
        || !query.value(QStringLiteral("watched")).toString().isEmpty();
}

LibraryQueryPlan planLibraryQuery(const QVariantMap& query, const QVariantMap& filterOptions)
{
    LibraryQueryPlan plan { query, {} };
    const QStringList supported = libraryQueryStringList(filterOptions, QStringLiteral("supported"));
    // Existing providers with a facet response but no explicit `supported`
    // list use the SDK's implicit support for the original filter keys.
    const bool legacySupport = !filterOptions.isEmpty() && !filterOptions.contains(QStringLiteral("supported"));
    const auto fallback = [&](const QString& key, bool legacy = false) {
        if (plan.providerQuery.contains(key) && !supported.contains(key) && !(legacy && legacySupport))
            plan.localFilters.insert(key, plan.providerQuery.take(key));
    };
    const QString watched = plan.providerQuery.take(QStringLiteral("watched")).toString();
    if (!watched.isEmpty()) {
        const QString flag = watched == QLatin1String("watched") ? QStringLiteral("IsPlayed")
            : watched == QLatin1String("inProgress")             ? QStringLiteral("IsResumable")
                                                                 : QStringLiteral("IsUnplayed");
        const QString key = QStringLiteral("filters");
        const bool server
            = legacySupport || supported.contains(key) || supported.contains(key + QLatin1Char(':') + flag);
        if (server) {
            QStringList flags = libraryQueryStringList(plan.providerQuery, key);
            flags.append(flag);
            plan.providerQuery.insert(key, flags);
        }
        // IsUnplayed also includes partially watched titles. Only the host
        // can distinguish those when the provider uses the existing flags.
        if (!server || watched == QLatin1String("unwatched"))
            plan.localFilters.insert(QStringLiteral("watched"), watched);
    }
    const QString yearsKey = QStringLiteral("years");
    const QString fromKey = QStringLiteral("yearFrom");
    const QString toKey = QStringLiteral("yearTo");
    const int from = plan.providerQuery.value(fromKey).toInt();
    const int to = plan.providerQuery.value(toKey).toInt();
    // The original SDK can express a bounded range as an OR of year values.
    // Bound the expansion; broad or open ranges can be matched locally.
    if (from && to >= from && to - from <= 99 && !plan.providerQuery.contains(yearsKey)
        && (legacySupport || supported.contains(yearsKey))
        && !(supported.contains(fromKey) && supported.contains(toKey))) {
        QStringList years;
        for (int year = from; year <= to; ++year)
            years.append(QString::number(year));
        plan.providerQuery.remove(fromKey);
        plan.providerQuery.remove(toKey);
        plan.providerQuery.insert(yearsKey, years);
    }
    fallback(QStringLiteral("genres"), true);
    fallback(yearsKey, true);
    fallback(fromKey);
    fallback(toKey);
    fallback(QStringLiteral("minRating"));
    return plan;
}

bool matchesLibraryFilters(const MovieItem& item, const QVariantMap& filters)
{
    const QString watched = filters.value(QStringLiteral("watched")).toString();
    if (!watched.isEmpty()) {
        const bool progress = !item.played && item.resumeTicks > 0;
        if ((watched == QLatin1String("watched") && !item.played)
            || (watched == QLatin1String("inProgress") && !progress)
            || (watched == QLatin1String("unwatched") && (item.played || progress)))
            return false;
    }
    const QStringList genres = libraryQueryStringList(filters, QStringLiteral("genres"));
    if (!genres.isEmpty() && std::none_of(genres.cbegin(), genres.cend(), [&](const QString& genre) {
            return item.genres.contains(genre, Qt::CaseInsensitive);
        }))
        return false;
    const QStringList years = libraryQueryStringList(filters, QStringLiteral("years"));
    if (!years.isEmpty() && !years.contains(QString::number(item.year)))
        return false;
    const int from = filters.value(QStringLiteral("yearFrom")).toInt();
    const int to = filters.value(QStringLiteral("yearTo")).toInt();
    if ((from || to) && (item.year <= 0 || (from && item.year < from) || (to && item.year > to)))
        return false;
    const double minimum = filters.value(QStringLiteral("minRating")).toDouble();
    return minimum <= 0 || (std::isfinite(item.communityRating) && item.communityRating >= minimum);
}

QString libraryCacheKey(const LibraryItem& library)
{
    if (isSeriesLibrary(library))
        return QStringLiteral("series/%1").arg(library.id);
    if (library.collectionType == QStringLiteral("movies"))
        return library.id;
    return QStringLiteral("library/%1/%2").arg(library.collectionType, library.id);
}

QString libraryCacheKey(const LibraryItem& library, const QVariantMap& query)
{
    const QString baseKey = libraryCacheKey(library);
    const QVariantMap canonical = normalizedLibraryQuery(query);
    if (canonical == defaultLibraryQuery(library))
        return baseKey;
    return QStringLiteral("browse/query/v2/")
        + keyDigest(QJsonDocument::fromVariant(QVariantList { baseKey, canonical }).toJson(QJsonDocument::Compact));
}

} // namespace Spool
