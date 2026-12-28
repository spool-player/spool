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

} // namespace Spool
