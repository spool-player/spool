#pragma once

#include "../media/MediaTypes.h"

#include <QStringList>
#include <QVariantMap>

namespace Spool {

inline constexpr int kFirstLibraryYear = 1800;
inline constexpr int kLastLibraryYear = 2200;

struct LibraryQueryPlan {
    QVariantMap providerQuery;
    QVariantMap localFilters;

    friend bool operator==(const LibraryQueryPlan&, const LibraryQueryPlan&) = default;
};

inline constexpr QLatin1StringView LibraryViewsGroup("browse/libraryViews/v2");
QString accountStateDigest(const QString& accountId);
QString libraryViewSettingsGroup(const QString& accountId);
QString libraryViewSettingsKey(const QString& accountId, const QString& libraryId);
QVariantMap normalizedLibraryQuery(const QVariantMap& query);
LibraryQueryPlan planLibraryQuery(const QVariantMap& query, const QVariantMap& filterOptions);
bool matchesLibraryFilters(const MovieItem& item, const QVariantMap& filters);

// A finished listing that counts rows but sent none is a failed read. An empty
// page with a cursor is not: the rows may start on the next one.
inline bool missingFirstPage(const PagedMovieItems& page)
{
    return page.exhausted && page.startIndex == 0 && page.items.empty() && page.totalRecordCount > 0;
}

bool supportsLatestLibraryRow(const LibraryItem& library);
QVariantMap defaultLibraryQuery(const LibraryItem& library);
QStringList libraryQueryStringList(const QVariantMap& query, const QString& key);
int activeLibraryFilterCount(const QVariantMap& query);
// Whether what was played decides which items the query lists, or their order.
bool libraryQueryFollowsPlays(const QVariantMap& query);
QString libraryCacheKey(const LibraryItem& library);
QString libraryCacheKey(const LibraryItem& library, const QVariantMap& query);

} // namespace Spool
