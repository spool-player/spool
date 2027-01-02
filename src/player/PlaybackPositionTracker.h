#pragma once

#include <QElapsedTimer>

namespace Spool {

// Where playback is, and what a new seek gesture should be measured from.
//
// mpv's clock cannot be believed across a seek: it keeps reporting the old
// position until the seek completes, and a keyframe seek lands wherever the
// nearest keyframe is. So a seek in flight makes this the authority instead --
// it holds the position the seek was aimed at, which is what the next gesture
// compounds on -- and mpv becomes the authority again the moment the seek
// settles. Nothing here guesses whether a sample is stale; the player says
// when a seek was issued and when mpv reported it finished.
class PlaybackPositionTracker final {
public:
    qint64 sampleAgeMs() const
    {
        return m_positionClock.isValid() ? m_positionClock.elapsed() : -1;
    }
    // Seeded with where playback is about to resume from, so a restart shows
    // the position it is starting at rather than zero until mpv reports in.
    void reset(double startSeconds = 0.0);
    // A replacement stream and every retry keep the last confirmed place.
    // Clearing the UI between attempts must leave it available for restart.
    void restart(double startSeconds, bool parked = false);
    void clear();
    // The viewer deliberately left at a settled landing, or the item ended.
    void accept();

    double position() const;
    // The resume seed, last played position or a place chosen while paused.
    double confirmedPosition() const
    {
        return m_confirmedSeconds;
    }
    // Extrapolation needs an accepted mpv sample after reset or a seek. The
    // UI need not run a timer while the tracker is still holding a target.
    bool canEstimatePosition() const;
    double estimatedPosition(double playbackSpeed, bool advancing) const;
    double duration() const;
    // A settled sample from mpv, rather than the resume seed or seek target.
    bool hasPlaybackPosition() const;
    // A playing seek needs movement after landing. A parked one needs only the landing.
    bool hasConfirmedPosition() const
    {
        return hasPlaybackPosition() && (m_played || m_parked);
    }
    bool parkedSeek() const
    {
        return m_parked;
    }
    // Whether playback has run since the last seek, or since a start that is
    // not the beginning. The clock must have moved after a seek: one whose data
    // never comes can still report its target.
    bool played() const
    {
        return m_played;
    }
    // How much has played since the stream was opened, jumps left out.
    double playedSeconds() const
    {
        return m_playedSeconds;
    }
    // mpv has begun a seek, perhaps one it was not asked for through here.
    void expectNewPosition(bool parked);
    void setDuration(double seconds);
    double clamp(double seconds) const;
    // mpv may end a file as soon as its last sound is buffered, 0.4 s early.
    static constexpr double minimumDurationForEndMargin = 5.0;
    static double endMargin(double duration, double rate)
    {
        return duration < minimumDurationForEndMargin ? 0.0 : 0.6 * qMax(1.0, rate);
    }

    // A seek has gone to mpv. The reported position moves to the target at
    // once, so a gesture chained onto it compounds rather than starting again
    // from where the picture happens to be.
    void beginSeek(double targetSeconds, bool parked = false);
    // A seek whose landing place we do not know -- a chapter step -- so the
    // position stands until mpv reports where it went.
    void beginBlindSeek(bool parked = false);
    // Re-aim the seek that has not been handed to mpv yet, rather than
    // counting a second one that will never be dispatched.
    void replaceSeek(double targetSeconds, bool parked = false);
    quint64 issuedSeeks() const
    {
        return m_issuedSeeks;
    }
    // mpv has queued this seek. When it next moves, it goes to the last one
    // queued: those before are never carried out on their own.
    void seekQueued(quint64 seek)
    {
        m_queuedSeeks = seek;
    }
    void seekStarted()
    {
        m_startedSeeks = m_queuedSeeks;
    }
    // mpv restarted playback: every seek it had taken when it began to move
    // has landed.
    void settleSeek();
    // Nothing is coming back for the seeks in flight -- the watchdog fired, the
    // command failed, or the core is going away. The position stands where the
    // last seek aimed it and mpv is believed again from its next report.
    void abandonSeeks();
    bool seekInFlight() const;

    // Returns whether the reported position moved enough to be worth
    // repainting. Samples that arrive while a seek is in flight are dropped.
    bool update(double seconds);

private:
    double m_confirmedSeconds = 0.0;
    double m_playedSeconds = 0.0;
    double m_positionSeconds = 0.0;
    double m_durationSeconds = 0.0;
    quint64 m_issuedSeeks = 0;
    quint64 m_queuedSeeks = 0;
    quint64 m_startedSeeks = 0;
    quint64 m_settledSeeks = 0;
    bool m_hasMpvPosition = false;
    bool m_played = true;
    bool m_sought = false;
    bool m_parked = false;
    QElapsedTimer m_positionClock;
};

} // namespace Spool
