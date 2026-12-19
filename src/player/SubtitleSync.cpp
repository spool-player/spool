#include "SubtitleSync.h"

#include "../common/AsyncTask.h"

namespace Spool {

int SubtitleSyncResult::offsetAtMs(qint64 positionMs) const
{
    for (const SubtitleSyncSegment& segment : segments) {
        if (positionMs >= segment.startMs && positionMs < segment.endMs)
            return segment.offsetMs;
    }
    return offsetMs;
}

bool StubSubtitleSynchronizer::isAvailable() const
{
    return false;
}

QString StubSubtitleSynchronizer::backendName() const
{
    return QStringLiteral("stub");
}

QCoro::Task<SubtitleSyncResult> StubSubtitleSynchronizer::synchronize(
    SubtitleSyncRequest request, SubtitleSyncCancelToken cancelToken)
{
    Q_UNUSED(request);
    co_return co_await Async::deferred(Async::background([cancelToken]() -> SubtitleSyncResult {
        if (cancelToken.isCancelled()) {
            return {
                .status = SubtitleSyncStatus::Cancelled,
                .offsetMs = 0,
                .confidence = 0.0,
                .segments = {},
                .message = QStringLiteral("Automatic subtitle sync cancelled."),
            };
        }
        return {
            .status = SubtitleSyncStatus::NotAvailable,
            .offsetMs = 0,
            .confidence = 0.0,
            .segments = {},
            .message = QStringLiteral("Automatic subtitle sync is not available yet."),
        };
    }));
}

} // namespace Spool
