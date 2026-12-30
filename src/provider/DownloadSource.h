#pragma once

#include <QCoroTask>
#include <QUrl>
#include <QVariantMap>
#include <functional>

namespace Spool {

struct DownloadRequest {
    QString itemId;
    bool transcode = false;
    qint64 maxBitrate = 0;
    int maxHeight = 0;
    QString variantId;
    // One of many asked for at once: a source that would ask which of several
    // files to save takes its first instead.
    bool firstVariant = false;
    bool browser = false;
    // What the viewer answered before: sent with the first question to the source.
    QVariantMap answer;
    // The answer for another title of the same batch, for a source that finds
    // the like of it here.
    QVariantMap follow;
    // Whether the source's question may open now. Otherwise the negotiation ends as cancelled.
    std::function<bool()> ask;
    // Hears everything answered so far, and whether that still means the same another time.
    std::function<void(const QVariantMap& answer, bool lasting)> answered;
};

// A finite complete media file. Providers must not negotiate a live stream,
// HLS/DASH manifest, or any resource needing an online server for playback.
struct DownloadPlan {
    QUrl url;
    QString container;
    QVariantMap headers;
    qint64 size = -1;
    QVariantMap cleanup;
    bool signedIn = false;
    // How long this file is, if it is less than what the item or the version says.
    qint64 runtimeTicks = -1;
};

class DownloadSource {
public:
    virtual ~DownloadSource() = default;
    virtual QCoro::Task<DownloadPlan> negotiateDownload(DownloadRequest request, QString scope) = 0;
    virtual QCoro::Task<void> releaseDownload(QVariantMap cleanup) = 0;
};

} // namespace Spool
