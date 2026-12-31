#include "RebufferMonitor.h"

namespace Spool {

void RebufferMonitor::reset()
{
    *this = {};
}

bool RebufferMonitor::update(qint64 nowMs, bool fileLoaded, bool buffering, bool seeking)
{
    if (repeated())
        return false;
    if (seeking)
        m_lastSeekMs = nowMs;
    if (!m_started) {
        // Rebuffering only means something once the picture has played.
        m_started = fileLoaded && !buffering && !seeking;
        m_startedMs = nowMs;
        return false;
    }
    if (buffering && !m_buffering) {
        m_stallStartMs = nowMs;
        m_seekCaused = seeking || (m_lastSeekMs >= 0 && nowMs - m_lastSeekMs <= kSeekGraceMs);
        if (!m_seekCaused) {
            m_rebuffers.push_back(nowMs);
            while (!m_rebuffers.empty() && nowMs - m_rebuffers.front() > kWindowMs)
                m_rebuffers.pop_front();
        }
    }
    m_buffering = buffering;
    // A refill after a seek gets the grace on top of the stall allowance.
    const qint64 allowance = kStallMs + (m_seekCaused ? kSeekGraceMs : 0);
    if (m_fired)
        return false;
    m_fired = (buffering && nowMs - m_stallStartMs >= allowance) || repeated();
    return m_fired;
}

bool RebufferMonitor::lowers(qint64 nowMs, qint64 lineCeiling, qint64 filmBitrate)
{
    if (m_lowered)
        return false;
    const bool longStall = m_started && m_buffering && !m_seekCaused && nowMs - m_stallStartMs >= kStallMs;
    const bool lineTooSlow = lineCeiling > 0 && lineCeiling < filmBitrate;
    const bool pastStart = nowMs - m_startedMs >= LinkMeter::kFilmStartMs;
    m_lowered = (repeated() && pastStart) || (longStall && lineTooSlow);
    return m_lowered;
}

std::optional<StreamQualityControl::Rung> lowerRung(
    const std::vector<StreamQualityControl::Rung>& ladder, qint64 filmBitrate, int heightLimit, qint64 line)
{
    std::optional<StreamQualityControl::Rung> best;
    for (const auto& rung : ladder) {
        if (rung.bitrate <= 0 || rung.bitrate > filmBitrate / 2 || (heightLimit > 0 && rung.height > heightLimit))
            continue;
        const bool carried = line <= 0 || rung.bitrate <= line;
        const bool bestCarried = best && (line <= 0 || best->bitrate <= line);
        // One the line carries before one it does not; then the higher of
        // those it carries, the lower of those it does not.
        if (!best || (carried && !bestCarried)
            || (carried == bestCarried && (carried ? rung.bitrate > best->bitrate : rung.bitrate < best->bitrate)))
            best = rung;
    }
    return best;
}

} // namespace Spool
