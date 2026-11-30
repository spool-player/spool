#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>

#include <chrono>
#include <functional>
#include <memory>
#include <variant>

namespace Spool {

enum class LocalMediaStatus { Inactive, Changing, Playing, Paused };
enum class LocalMediaKind { Audio, Video };

struct LocalMediaMetadata {
    LocalMediaKind kind = LocalMediaKind::Video;
    QString title;
    QString artist;
    QString album;
    QByteArray artworkPng;

    bool operator==(const LocalMediaMetadata&) const = default;
};

struct LocalMediaSessionState {
    // An opaque identity used for change detection. Backends publish the metadata.
    QString trackId;
    LocalMediaMetadata metadata;
    LocalMediaStatus status = LocalMediaStatus::Inactive;
    qint64 durationMs = 0;
    qint64 positionMs = 0;
    double rate = 1.0;
    bool canSeek = false;
    bool canChangeRate = false;
    bool canGoNext = false;
    bool canGoPrevious = false;
};

struct LocalMediaSessionChanges {
    bool metadata = false;
    bool controls = false;
    bool timeline = false;
};

enum class LocalMediaButton { Play, Pause, Stop, Next, Previous };
struct LocalMediaSeek {
    qint64 positionMs;
};
struct LocalMediaRate {
    double rate;
};
using LocalMediaCommand = std::variant<LocalMediaButton, LocalMediaSeek, LocalMediaRate>;
using LocalMediaCommandHandler = std::function<void(LocalMediaCommand)>;

class LocalMediaSessionBackend {
public:
    virtual ~LocalMediaSessionBackend() = default;
    // A new activation or track replaces the previous handler. The handler may
    // be called on any thread, including while callbacks are being removed.
    virtual void setCommandHandler(LocalMediaCommandHandler handler) = 0;
    virtual void publish(const LocalMediaSessionState& state, const LocalMediaSessionChanges& changes) = 0;
    virtual void clear() = 0;
};

// Lives on the playback thread. Position-only updates are throttled while
// changes to state, timeline bounds and explicit seeks are sent immediately.
class PlatformLocalMediaSession final : public QObject {
    Q_OBJECT

public:
    using Clock = std::chrono::steady_clock;

    explicit PlatformLocalMediaSession(std::unique_ptr<LocalMediaSessionBackend> backend);
    ~PlatformLocalMediaSession() override;

    void update(LocalMediaSessionState state, bool discontinuity = false, Clock::time_point now = Clock::now());
    void clear();
    bool active() const
    {
        return m_state.status != LocalMediaStatus::Inactive;
    }

signals:
    void pauseRequested(bool paused);
    void stopRequested();
    void nextRequested();
    void previousRequested();
    void seekRequested(qint64 positionMs);
    void rateRequested(double rate);

private:
    struct CommandTarget;

    LocalMediaCommandHandler commandHandler();
    void dispatch(LocalMediaCommand command);

    std::unique_ptr<LocalMediaSessionBackend> m_backend;
    std::shared_ptr<CommandTarget> m_commandTarget;
    quint64 m_commandGeneration = 0;
    LocalMediaSessionState m_state;
    Clock::time_point m_lastTimelineUpdate;
};

} // namespace Spool
