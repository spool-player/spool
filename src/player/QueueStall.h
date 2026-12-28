#pragma once

#include <QtGlobal>

namespace Spool {

// Starfish feeds a second queue in the TV. An empty demuxer only matters
// once the playback clock has stopped too.
struct QueueStall {
    struct Sample {
        double position, duration, ahead;
        qint64 bytes;
        bool underrun, eof, paused, seeking, live, video;
        double end = 0;
    };

    bool update(qint64 now, Sample s)
    {
        if (s.paused || s.seeking || s.live || !s.video || s.eof || s.duration - s.position <= 5) {
            *this = {};
            return false;
        }
        // Starfish can project its clock past the last packet it received.
        if (s.end > 0)
            s.position = qMin(s.position, s.end);
        if (m_readyAt < 0)
            m_readyAt = now + 3000;
        // Under memory pressure playback may resume without a second in
        // reserve. A single packet arriving must not count as another stop.
        if (m_stalled && (s.ahead >= 1 || s.position >= m_position + 1))
            m_stalled = false;
        if (!m_stalled) {
            const bool dry = now >= m_readyAt && s.underrun && s.ahead <= 0.1 && s.bytes >= 0 && s.bytes <= 16 * 1024;
            if (!dry)
                m_emptySince = -1;
            else if (m_emptySince < 0 || s.position != m_position)
                m_emptySince = now;
            else if (now - m_emptySince >= 900)
                m_stalled = true;
            m_position = s.position;
        }
        return m_stalled;
    }

private:
    qint64 m_readyAt = -1, m_emptySince = -1;
    double m_position = 0;
    bool m_stalled = false;
};

} // namespace Spool
