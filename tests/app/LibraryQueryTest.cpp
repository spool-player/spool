#include "app/LibraryQuery.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QDebug>

#include <cstdlib>
#include <limits>
#include <utility>

using Spool::activeLibraryFilterCount;
using Spool::defaultLibraryQuery;
using Spool::libraryCacheKey;
using Spool::LibraryItem;
using Spool::libraryQueryStringList;
using Spool::supportsLatestLibraryRow;

namespace {

using SpoolTests::require;

LibraryItem library(QString id, QString name, QString collectionType)
{
    LibraryItem item;
    item.id = std::move(id);
    item.name = std::move(name);
    item.collectionType = std::move(collectionType);
    return item;
}

} // namespace

SPOOL_TEST_MAIN("library-query")
{
    const LibraryItem movies = library(QStringLiteral("movies-id"), QStringLiteral("Films"), QStringLiteral("movies"));
    const LibraryItem series = library(QStringLiteral("series-id"), QStringLiteral("Shows"), QStringLiteral("tvshows"));
    const LibraryItem photos = library(QStringLiteral("photos-id"), QStringLiteral("Photos"), QStringLiteral("photos"));

    require(libraryCacheKey(movies) == QStringLiteral("movies-id"), "movie library cache key changed");
    require(libraryCacheKey(series) == QStringLiteral("series/series-id"), "series library cache key changed");
    require(libraryCacheKey(photos) == QStringLiteral("library/photos/photos-id"), "generic library cache key changed");
    require(supportsLatestLibraryRow(movies), "movie library should support latest rows");
    require(supportsLatestLibraryRow(photos), "generic content library should support latest rows");
    require(!supportsLatestLibraryRow(library(QStringLiteral(""), QStringLiteral("Empty"), QStringLiteral("movies"))),
        "empty library id should not support latest rows");
    require(!supportsLatestLibraryRow(
                library(QStringLiteral("playlists-id"), QStringLiteral("Playlists"), QStringLiteral("playlists"))),
        "playlist library should not support latest rows");

    const QVariantMap defaults = defaultLibraryQuery(movies);
    require(libraryCacheKey(movies, defaults) == QStringLiteral("movies-id"),
        "default query should not be part of the cache key");
    require(activeLibraryFilterCount(defaults) == 0, "default sort should not count as an active filter");
    require(!Spool::libraryQueryFollowsPlays(defaults), "plays leave a name-sorted library alone");
    for (const auto& [key, value] : { std::pair { "sortBy", "DatePlayed" }, std::pair { "sortBy", "PlayCount" },
             std::pair { "watched", "inProgress" } }) {
        QVariantMap query = defaults;
        query.insert(QLatin1String(key), QLatin1String(value));
        require(Spool::libraryQueryFollowsPlays(query), "a play can move an item in or out of the listing");
    }

    QVariantMap filtered = defaults;
    filtered.insert(QStringLiteral("genres"), QStringList { QStringLiteral("Drama"), QStringLiteral("Comedy") });
    filtered.insert(QStringLiteral("is4K"), true);
    filtered.insert(QStringLiteral("hasSubtitles"), false);
    filtered.insert(QStringLiteral("alphabet"), QStringLiteral("B"));
    require(activeLibraryFilterCount(filtered) == 5, "active count includes an explicitly false filter");

    require(libraryQueryStringList(filtered, QStringLiteral("genres")).join(QLatin1Char(','))
            == QStringLiteral("Drama,Comedy"),
        "QStringList query values were not retained");

    QVariantMap collectionFilter = defaults;
    collectionFilter.insert(QStringLiteral("includeItemTypes"), QStringList { QStringLiteral("BoxSet") });
    require(activeLibraryFilterCount(collectionFilter) == 1,
        "collection item type filter did not count as an active filter");
    require(libraryCacheKey(movies, collectionFilter) != libraryCacheKey(movies),
        "collection item type filter did not participate in the cache key");

    QVariantMap reordered = defaults;
    reordered.insert(QStringLiteral("is4K"), true);
    reordered.insert(QStringLiteral("hasSubtitles"), false);
    reordered.insert(QStringLiteral("alphabet"), QStringLiteral("B"));
    reordered.insert(QStringLiteral("genres"), QStringList { QStringLiteral("Comedy"), QStringLiteral("Drama") });
    const QString firstKey = libraryCacheKey(movies, filtered);
    const QString secondKey = libraryCacheKey(movies, reordered);
    require(firstKey == secondKey, "query cache signature was not stable across map/list ordering");
    const QVariantMap embeddedComma { { QStringLiteral("genres"), QStringList { QStringLiteral("Comedy,Drama") } } };
    const QVariantMap separateGenres { { QStringLiteral("genres"),
        QStringList { QStringLiteral("Comedy"), QStringLiteral("Drama") } } };
    require(libraryCacheKey(movies, embeddedComma) != libraryCacheKey(movies, separateGenres),
        "opaque filter values must not collide with separators");

    const auto normalized = Spool::normalizedLibraryQuery({
        { QStringLiteral("sortBy"), QStringLiteral("Bogus") },
        { QStringLiteral("sortOrder"), true },
        { QStringLiteral("genres"), QVariantList { QStringLiteral(" Drama "), QStringLiteral("Drama"), QString() } },
        { QStringLiteral("watched"), QStringLiteral("both") },
        { QStringLiteral("yearFrom"), 9000 },
        { QStringLiteral("yearTo"), 1700 },
        { QStringLiteral("minRating"), 123 },
        { QStringLiteral("unknown"), QStringLiteral("arbitrary value") },
        { QStringLiteral("isHd"), false },
    });
    require(normalized.value(QStringLiteral("sortBy")) == QStringLiteral("SortName")
            && normalized.value(QStringLiteral("sortOrder")) == QStringLiteral("Ascending"),
        "invalid sort reset");
    require(!normalized.contains(QStringLiteral("watched")) && !normalized.contains(QStringLiteral("unknown")),
        "unknown and invalid filters dropped");
    require(normalized.value(QStringLiteral("yearFrom")).toInt() == 1800
            && normalized.value(QStringLiteral("yearTo")).toInt() == 2200,
        "year bounds are clamped and ordered");
    require(normalized.value(QStringLiteral("minRating")).toDouble() == 10.0, "minimum rating clamped");
    require(libraryQueryStringList(normalized, QStringLiteral("genres")) == QStringList { QStringLiteral("Drama") },
        "facet values normalized");
    require(activeLibraryFilterCount(normalized) == 4, "the year range counts once and false is selected");
    require(Spool::normalizedLibraryQuery({ { QStringLiteral("minRating"), QStringLiteral("inf") },
                { QStringLiteral("yearFrom"), QStringLiteral("20xx") } })
            == defaults,
        "invalid or non-finite scalar metadata does not produce a constraint");
    require(Spool::normalizedLibraryQuery(normalized) == normalized, "normalizing is idempotent");

    QVariantMap rich = defaults;
    rich.insert(QStringLiteral("watched"), QStringLiteral("inProgress"));
    rich.insert(QStringLiteral("genres"), QStringList { QStringLiteral("Drama"), QStringLiteral("Comedy") });
    rich.insert(QStringLiteral("yearFrom"), 1990);
    rich.insert(QStringLiteral("yearTo"), 1999);
    rich.insert(QStringLiteral("minRating"), 7.5);
    const auto local = Spool::planLibraryQuery(rich, {});
    require(local.providerQuery == defaults && local.localFilters.size() == 5,
        "a source without support receives sort but none of the rich predicates");
    const QVariantMap legacyFacets { { QStringLiteral("genres"), QStringList { QStringLiteral("Drama") } } };
    const auto legacy = Spool::planLibraryQuery(rich, legacyFacets);
    require(libraryQueryStringList(legacy.providerQuery, QStringLiteral("filters")) == QStringList { "IsResumable" }
            && libraryQueryStringList(legacy.providerQuery, QStringLiteral("genres")).size() == 2
            && libraryQueryStringList(legacy.providerQuery, QStringLiteral("years")).size() == 10
            && legacy.localFilters.size() == 1,
        "status, genres and a closed decade use the original wire contract");
    const QVariantMap advertised { { QStringLiteral("supported"),
        QStringList { "filters:IsUnplayed", "yearFrom", "yearTo", "minRating" } } };
    rich.insert(QStringLiteral("watched"), QStringLiteral("unwatched"));
    const auto hybrid = Spool::planLibraryQuery(rich, advertised);
    require(hybrid.localFilters.size() == 2 && hybrid.localFilters.contains(QStringLiteral("genres"))
            && hybrid.localFilters.contains(QStringLiteral("watched"))
            && hybrid.providerQuery.value(QStringLiteral("minRating")).toDouble() == 7.5
            && hybrid.providerQuery.value(QStringLiteral("yearTo")).toInt() == 1999
            && libraryQueryStringList(hybrid.providerQuery, QStringLiteral("filters")) == QStringList { "IsUnplayed" },
        "the provider narrows IsUnplayed, then the host excludes items still in progress");

    Spool::MovieItem item;
    require(!Spool::matchesLibraryFilters(item, local.localFilters), "empty metadata does not match composed filters");
    require(Spool::matchesLibraryFilters(item, {}), "missing metadata is not rejected without constraints");
    item.resumeTicks = 50'000'000;
    item.genres = { QStringLiteral("comedy") };
    item.year = 1999;
    require(!Spool::matchesLibraryFilters(item, local.localFilters), "an unrated item fails a minimum rating");
    item.communityRating = 7.5;
    require(Spool::matchesLibraryFilters(item, local.localFilters),
        "one selected genre suffices and release year/rating thresholds are inclusive");
    require(!Spool::matchesLibraryFilters(item, hybrid.localFilters), "resumed titles are not unwatched");
    item.played = true;
    require(!Spool::matchesLibraryFilters(item, local.localFilters), "a replay remains watched");
    require(Spool::matchesLibraryFilters(item, { { QStringLiteral("watched"), QStringLiteral("watched") } }),
        "played state wins over the resume position");
    item.played = false;
    item.year = 0;
    require(!Spool::matchesLibraryFilters(item, local.localFilters), "missing year is not within a range");
    item.year = 2000;
    require(!Spool::matchesLibraryFilters(item, local.localFilters), "out-of-range year rejected");
    item.year = 1990;
    item.communityRating = std::numeric_limits<double>::quiet_NaN();
    require(!Spool::matchesLibraryFilters(item, local.localFilters), "non-finite ratings do not match");
    item.resumeTicks = 0;
    require(Spool::matchesLibraryFilters(item, hybrid.localFilters), "unplayed content with no progress is unwatched");

    return EXIT_SUCCESS;
}
