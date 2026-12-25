#pragma once

#include <QCoroTask>

#include <QString>

#include <optional>
#include <stdexcept>
#include <vector>

namespace Spool {

// One play a source never saw, such as one made offline.
struct PastPlay {
    QString itemId;
    // When the viewer stopped, by this device's clock, ms since the epoch.
    qint64 deviceAtMs = 0;
    qint64 positionTicks = 0;
    qint64 runtimeTicks = 0;
    std::optional<bool> played;
};
enum class PastPlayResult { Applied, Superseded, Rejected };

// Where per-user item state is written back: played, favourite and resume
// position. Plain abstract class, see Catalog. A source that keeps no such
// state completes each call without doing anything.
class UserItemStateSink {
public:
    virtual ~UserItemStateSink() = default;

    virtual bool signedIn() const = 0;
    virtual QCoro::Task<void> setItemFavorite(QString itemId, bool favorite) = 0;
    virtual QCoro::Task<void> setItemPlayed(QString itemId, bool played) = 0;
    virtual QCoro::Task<void> setItemPlaybackPosition(QString itemId, qint64 positionTicks) = 0;
    // Oldest first, at most MaximumPastPlays; one result per play, in order.
    // A source without it throws unsupported_operation.
    static constexpr qsizetype MaximumPastPlays = 50;
    virtual QCoro::Task<std::vector<PastPlayResult>> recordPastPlays(std::vector<PastPlay>)
    {
        throw std::runtime_error("unsupported_operation");
        co_return {};
    }
};

} // namespace Spool
