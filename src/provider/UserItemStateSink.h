#pragma once

#include <QCoroTask>

#include <QString>

#include <optional>

namespace Spool {

// One play a source may not have heard of, such as one made offline.
struct PastPlay {
    // What the source held when the play began, or was told during it, as far
    // as Spool knows. Without a position nothing is known.
    struct Known {
        std::optional<bool> played;
        std::optional<qint64> resumeTicks;
        QString datePlayed;
        // It also has the stop of a play whose watched mark is missing.
        bool stopped = false;
        // An acknowledged stop may have reached the server later than deviceAtMs.
        qint64 stopAcceptedAtMs = 0;
        // The server's clock when it acknowledged the stop, at HTTP Date precision.
        qint64 stopServerSecond = 0;
        bool operator==(const Known&) const = default;
    };
    QString itemId;
    // When the position last moved or a watched play ended, by this device's clock, ms since the epoch.
    qint64 deviceAtMs = 0;
    qint64 positionTicks = 0;
    qint64 runtimeTicks = 0;
    bool played = false;
    Known known {};
    // A source that accepted the start may already have counted this play.
    bool startReported = false;
    // A song has only its play to tell, never a place.
    bool song = false;
    bool operator==(const PastPlay&) const = default;
};

// Where per-user item state is written back: played, favourite and resume
// position. Plain abstract class, see Catalog. A source that keeps no such
// state completes each call without doing anything.
class UserItemStateSink {
public:
    virtual ~UserItemStateSink() = default;

    virtual bool signedIn() const = 0;
    virtual QCoro::Task<void> setItemFavorite(QString itemId, bool favorite) = 0;
    virtual QCoro::Task<void> setItemPlayed(QString itemId, bool played, qint64 deviceAtMs = 0) = 0;
    virtual QCoro::Task<void> setItemPlaybackPosition(QString itemId, qint64 positionTicks) = 0;
};

} // namespace Spool
