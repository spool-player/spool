#pragma once

#include "../media/MediaTypes.h"
#include "PlaybackReply.h"

#include <QCoroTask>

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QUrl>
#include <QVariantMap>

#include <functional>
#include <vector>

namespace Spool {

// What the player needs from wherever media comes from. This is exactly the
// surface src/player used from the Jellyfin facade and nothing more; a
// provider that keeps no playback state server-side implements the report
// calls as completed no-ops.
class PlaybackSource : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    // Header lines mpv sends with every media request, one per line in the
    // "Name: value" form libmpv's http-header-fields takes. Empty when the
    // source needs none.
    virtual QByteArray mediaRequestHeaders() const = 0;
    // The origin whose remembered TLS trust decision covers media URLs.
    virtual QUrl mediaOrigin() const = 0;
    // Native-only transport priors: format=2, measured-bitrate (bits/s), and
    // transport-samples with request/protocol/receive/range identity, ordered
    // bytes/s, latency and observation time. The transport chooses its profile.
    // Feedback carries curl-transport-metrics plus observed-at-ms (UTC epoch ms).
    // Only fresh, valid observations with increasing stream/sample IDs persist.
    virtual QVariantMap playbackNetworkProfile() const
    {
        return {};
    }
    // origin is captured with the load, never inferred from a later account.
    virtual void updatePlaybackNetworkProfile(const QUrl&, const QVariantMap&) { }
    // Whether reports and follow-up lookups can be made right now.
    virtual bool signedIn() const = 0;
    virtual bool reportsPlayback() const
    {
        return true;
    }
    // Reporting retries must retain the source instance that accepted playback,
    // rather than route an old session through a replacement account runtime.
    virtual PlaybackSource *reportingContext(const QString&)
    {
        return this;
    }

    // Turns an item into something mpv can open: the URL, its streams, and
    // where to start. `forceTranscode` asks a source that can re-encode to
    // do so after a direct stream failed to decode; a source that cannot
    // ignores it. `autoAdvance` says Spool moved to this item by itself or by
    // "next", so a source may reuse the viewer's last choice, not ask again.
    // `streams` are the tracks to play, for a source whose server builds the
    // stream; they belong to the item's first media source.
    virtual QCoro::Task<PlaybackSession> resolvePlayback(
        MovieItem item, bool forceTranscode, bool autoAdvance = false, StreamChoice streams = {})
        = 0;
    // Intro and credit markers; empty for a source without them.
    virtual QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString itemId, QString scope = {}) = 0;

    // Every episode of a series in play order, so the queue can continue
    // past the one the viewer started.
    virtual QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString seriesId) = 0;

    virtual QCoro::Task<PlaybackReply> reportPlaybackStart(
        PlaybackSession session, double playbackRate, int volume, bool muted)
        = 0;
    virtual QCoro::Task<PlaybackReply> reportPlaybackProgress(
        PlaybackSession session, qint64 positionTicks, bool paused, double playbackRate, int volume, bool muted)
        = 0;
    // While a place check finishes, keep one stop on the departing instance.
    using LastStop = std::function<QCoro::Task<void>(qint64, bool)>;
    virtual LastStop reserveStop(PlaybackSession, double)
    {
        return {};
    }
    virtual QCoro::Task<PlaybackReply> reportPlaybackStopped(
        PlaybackSession session, qint64 positionTicks, bool failed, double playbackRate)
        = 0;

signals:
    // The media request headers are no longer valid; the player drops the
    // ones it handed to mpv.
    void credentialsChanged();
    // A movie page opened or a play is being resolved. The player may
    // prepare its core and connection before it knows the file URL.
    void mediaOriginWanted(const QUrl& origin, const QString& itemType);
    // An account is gone, and with it the right to connect to its servers.
    void mediaOriginsDropped();
};

} // namespace Spool
