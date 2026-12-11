#pragma once

#include <QString>
#include <QStringList>

#include <vector>

namespace Spool {

// One guide cell: a programme on a channel over a half-open UTC window.
// Channels themselves are MovieItems of type TvChannel.
struct LiveProgramme {
    QString id;
    QString channelId;
    QString title;
    QString episodeTitle;
    int season = -1;
    int episode = -1;
    qint64 startMs = 0;
    qint64 endMs = 0;
    QString thumbTag;
    // live, premiere, repeat, new, hd, movie, series, news, kids, sports.
    QStringList flags;

    friend bool operator==(const LiveProgramme&, const LiveProgramme&) = default;
};

// The span a source holds guide data for, in UTC milliseconds.
struct LiveGuideRange {
    qint64 startMs = 0;
    qint64 endMs = 0;
};

} // namespace Spool
