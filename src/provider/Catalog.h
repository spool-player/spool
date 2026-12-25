#pragma once

#include "../media/MediaTypes.h"

#include <QCoroTask>

#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <optional>
#include <vector>

namespace Spool {

// The browse and lookup half of a media source: what the content, home and
// prefetch controllers ask for today, and nothing more. It is a plain
// abstract class rather than a QObject because the Jellyfin facade already
// derives from PlaybackSource (a QObject) and moc allows only one; a source
// implements this beside that, and QObject-ness is never needed here.
class Catalog {
public:
    virtual ~Catalog() = default;

    // Whether lookups can be made right now; a source that needs a session
    // reports false until it has one.
    virtual bool signedIn() const = 0;
    // Names the account and library this catalog serves so cached payloads
    // for one never surface under another. Empty while nothing is served.
    virtual QString libraryScopeKey() const = 0;

    virtual QCoro::Task<PagedMovieItems> fetchBrowsePage(BrowseDescriptor descriptor, int startIndex, int limit,
        QVariantMap queryOptions, std::optional<QString> cursor, QString scope = {})
        = 0;
    // Gives up on a jump into a seekable listing (a fetchBrowsePage at
    // startIndex without a cursor) that the view has since left, so it stops
    // holding a request slot. The fetch then fails; a source that cannot
    // cancel lets it finish.
    virtual void cancelBrowseJump(const BrowseDescriptor&, int) { }
    virtual void cancelRequests(const QString& scope)
    {
        Q_UNUSED(scope);
    }
    virtual QCoro::Task<MovieItem> fetchItemDetails(QString itemId, QString scope = {}) = 0;
    virtual QCoro::Task<std::vector<MovieItem>> fetchSeasons(QString seriesId, QString scope = {}) = 0;
    virtual QCoro::Task<std::vector<MovieItem>> fetchEpisodes(
        QString seriesId, QString seasonId = {}, QString scope = {})
        = 0;
    virtual QCoro::Task<std::vector<MovieItem>> fetchResumeItems(int limit = 24) = 0;
    virtual QCoro::Task<std::vector<MovieItem>> fetchNextUpEpisodes(int limit = 24) = 0;
    virtual QCoro::Task<std::vector<MovieItem>> fetchLatestItems(QString parentId = {}, int limit = 24) = 0;
    virtual QCoro::Task<std::vector<MovieItem>> fetchSimilarItems(QString itemId, int limit = 24, QString scope = {})
        = 0;
    // Server-indexed trailers ("trailers") and extras ("extras") for an item,
    // as ordinary playable rows. Optional: a source without related media
    // returns an empty list.
    virtual QCoro::Task<std::vector<MovieItem>> fetchRelatedMedia(QString itemId, QString kind, QString scope = {}) = 0;
    virtual QCoro::Task<PersonCredits> fetchItemsByPerson(QString personId, int maximumItems = 4000, QString scope = {})
        = 0;

    // The top-level libraries the home page and the rail are built from.
    virtual QCoro::Task<std::vector<LibraryItem>> fetchLibraries() = 0;
    // The genres, years and the like a library can be filtered by; empty
    // when the source offers no filtering.
    virtual QCoro::Task<QVariantMap> fetchLibraryFilterOptions(QString libraryId, QString collectionType = {}) = 0;
    // How a name-sorted library, genre or studio listing divides by first
    // character, in ascending order. Optional: a source without one returns
    // an empty list and the letters are estimated instead.
    virtual QCoro::Task<std::vector<BrowseIndexEntry>> fetchBrowseIndex(
        BrowseDescriptor descriptor, QVariantMap queryOptions, QString scope = {})
        = 0;
    virtual QCoro::Task<std::vector<MovieItem>> fetchItemsByIds(QStringList itemIds) = 0;
    // What the source itself says of these items of one account, whatever this
    // session did with them since. Unlike the call above it fails when the
    // source does not answer; an item left out is one it no longer has.
    virtual QCoro::Task<std::vector<MovieItem>> fetchSourceItems(QStringList itemIds)
    {
        co_return co_await fetchItemsByIds(std::move(itemIds));
    }
};

} // namespace Spool
