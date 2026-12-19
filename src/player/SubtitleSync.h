#pragma once

#include <QByteArray>
#include <QCoroTask>
#include <QString>
#include <QVector>

#include <atomic>
#include <memory>

namespace Spool {

struct SubtitleSyncAudioSource {
    QString uri;
    int streamIndex = -1;
    double durationSeconds = 0.0;
    double playbackPositionSeconds = 0.0;
};

struct SubtitleSyncTrack {
    int streamIndex = -1;
    QString language;
    QString format;
    QString uri;
    QByteArray content;
};

struct SubtitleSyncRequest {
    SubtitleSyncAudioSource audio;
    SubtitleSyncTrack subtitle;
};

struct SubtitleSyncSegment {
    qint64 startMs = 0;
    qint64 endMs = 0;
    int offsetMs = 0;
    double confidence = 0.0;
};

enum class SubtitleSyncStatus {
    Succeeded,
    NotAvailable,
    Cancelled,
    Failed,
};

struct SubtitleSyncResult {
    SubtitleSyncStatus status = SubtitleSyncStatus::NotAvailable;
    int offsetMs = 0;
    double confidence = 0.0;
    QVector<SubtitleSyncSegment> segments;
    QString message;

    bool isSuccess() const
    {
        return status == SubtitleSyncStatus::Succeeded;
    }

    int offsetAtMs(qint64 positionMs) const;
};

class SubtitleSyncCancelToken final {
public:
    SubtitleSyncCancelToken()
        : m_cancelled(std::make_shared<std::atomic<bool>>(false))
    {
    }

    void cancel() const
    {
        if (m_cancelled)
            m_cancelled->store(true, std::memory_order_relaxed);
    }

    bool isCancelled() const
    {
        return m_cancelled && m_cancelled->load(std::memory_order_relaxed);
    }

private:
    std::shared_ptr<std::atomic<bool>> m_cancelled;
};

// Produces a global or piecewise subtitle timing offset (with confidence) from
// an audio source and a subtitle track. Implementations run off the GUI thread
// and honour cancelToken.
class SubtitleSynchronizer {
public:
    virtual ~SubtitleSynchronizer() = default;

    // False when no real sync backend is wired up; UI must hide auto-sync
    // controls whenever this returns false.
    virtual bool isAvailable() const = 0;
    virtual QString backendName() const = 0;
    virtual QCoro::Task<SubtitleSyncResult> synchronize(
        SubtitleSyncRequest request, SubtitleSyncCancelToken cancelToken = {})
        = 0;
};

// STUB: placeholder until an automatic subtitle sync backend is integrated.
// Reports "not available yet" and never pretends to have synced.
class StubSubtitleSynchronizer final : public SubtitleSynchronizer {
public:
    bool isAvailable() const override;
    QString backendName() const override;
    QCoro::Task<SubtitleSyncResult> synchronize(
        SubtitleSyncRequest request, SubtitleSyncCancelToken cancelToken = {}) override;
};

} // namespace Spool
