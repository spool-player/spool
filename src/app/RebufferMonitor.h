#pragma once

#include "player/LinkMeter.h"
#include "provider/StreamQualityControl.h"

#include <QtGlobal>

#include <deque>
#include <optional>
#include <vector>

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
    // True the one time a film should go to a lower quality: after three
    // rebuffers, or during one stall of 8 s when the line is known to carry
    // less than the film needs, which the waiting film itself has measured
    // by then. Then more waiting proves nothing more. `lineCeiling` is zero
    // while nothing says the line is too slow. Three rebuffers wait for the
    // film's first seconds to be over: the quality is chosen by what arrived,
    // and that says nothing of the line while connections are coming up.
    bool lowers(qint64 nowMs, qint64 lineCeiling, qint64 filmBitrate);
    bool lowered() const
    {
        return m_lowered;
    }
    bool fired() const
    {
        return m_fired;
    }

private:
    bool m_started = false;
    bool m_fired = false;
    bool m_lowered = false;
    bool m_buffering = false;
    bool m_seekCaused = false;
    qint64 m_startedMs = 0;
    qint64 m_stallStartMs = 0;
    qint64 m_lastSeekMs = -1;
    std::deque<qint64> m_rebuffers;
};

// The quality a film that keeps running dry goes to: the best one under half
// the film and within the viewer's height limit that the line carries. With
// nothing known about the line that is the best under half the film; with a
// line under every quality, the lowest.
std::optional<StreamQualityControl::Rung> lowerRung(
    const std::vector<StreamQualityControl::Rung>& ladder, qint64 filmBitrate, int heightLimit, qint64 line);

} // namespace Spool
