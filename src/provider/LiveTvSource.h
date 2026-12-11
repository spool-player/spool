#pragma once

#include "../media/LiveTv.h"
#include "../media/MediaTypes.h"

#include <QCoroTask>
#include <QString>
#include <QStringList>

#include <optional>
#include <vector>

namespace Spool {

struct LiveTvChannelQuery {
    bool favoritesOnly = false;
    bool favoritesFirst = false;
    // "name" asks for alphabetical order; otherwise the source's own order.
    QString sort;
    // The page after the one whose nextCursor this is, for a source that
    // pages by cursor; offset still counts the channels already listed.
    std::optional<QString> cursor;
};

// Channels, the programme guide and what is on now, for accounts offering
// Live TV. Lineups are per account and never merged: channel IDs passed to
// fetchGuide all belong to one account. A plain interface for the same
// reason Catalog is one.
class LiveTvSource {
public:
    virtual ~LiveTvSource() = default;

    // A page of `accountId`'s lineup; a single account ignores the ID.
    virtual QCoro::Task<PagedMovieItems> fetchChannels(
        QString accountId, int offset, int limit, LiveTvChannelQuery query, QString scope = {})
        = 0;
    // Programmes overlapping [startMs, endMs) on up to 100 channels and at
    // most 24 hours, in start order.
    virtual QCoro::Task<std::vector<LiveProgramme>> fetchGuide(
        QStringList channelIds, qint64 startMs, qint64 endMs, QString scope = {})
        = 0;
    // Programmes airing now, as TvProgram items.
    virtual QCoro::Task<std::vector<MovieItem>> fetchOnNow(int limit = 24) = 0;
    // Where the guide has data; a source without the operation answers an
    // hour ago to a week ahead.
    virtual QCoro::Task<LiveGuideRange> fetchGuideRange(QString accountId) = 0;
    virtual void cancelLiveTvRequests(const QString& scope)
    {
        Q_UNUSED(scope);
    }
};

} // namespace Spool
