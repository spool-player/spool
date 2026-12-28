#pragma once

#include <QtGlobal>

#include <deque>

namespace Spool {

// Decides when a playback has buffered enough to be worth offering another
// source: one stall of 8 s, or 3 rebuffers inside 2 minutes. The first fill
// after opening and the refill a seek causes are not rebuffers. It answers
// yes once per item; reset() starts over for the next one.
class RebufferMonitor final {
public:
    static constexpr qint64 kStallMs = 8'000;
    static constexpr int kRebuffers = 3;
    static constexpr qint64 kWindowMs = 120'000;
    static constexpr qint64 kSeekGraceMs = 3'000;

    void reset();
    // Feed every state change, and keep feeding while buffering so a long
    // stall is seen. Returns true the one time the threshold is crossed.
    bool update(qint64 nowMs, bool fileLoaded, bool buffering, bool seeking);
    bool repeated() const
    {
        return int(m_rebuffers.size()) >= kRebuffers;
    }
    bool fired() const
    {
        return m_fired;
    }

private:
    bool m_started = false;
    bool m_fired = false;
    bool m_buffering = false;
    bool m_seekCaused = false;
    qint64 m_stallStartMs = 0;
    qint64 m_lastSeekMs = -1;
    std::deque<qint64> m_rebuffers;
};

} // namespace Spool
