#pragma once

#include <QtGlobal>

#include <algorithm>
#include <deque>
#include <iterator>
#include <utility>

namespace Spool {

// What a film's own transfer says about the line, from the transport's
// running count of received bytes.
class LinkMeter final {
public:
    // What the film does while a count is read.
    enum class Film {
        // It loads, or jumps to another place: over new connections, with
        // next to nothing in its buffer.
        Starting,
        Playing,
        // It has stopped for want of data.
        Waiting,
    };
    struct Reading {
        // Bits per second that arrived lately: the line carries at least this.
        qint64 delivered = 0;
        // Bits per second while the film waited for data and so took all the
        // line gave: about what the line carries. Zero while it does not wait,
        // while what arrives is not steady (a server that was silent and then
        // sends again is no slow line), and while the film is still starting.
        qint64 starved = 0;
    };

    // A rate is what four seconds brought: one burst is none, and the better
    // seconds of a line that varies do not pass for a faster line.
    static constexpr qint64 kWindowMs = 4000;
    // The first seconds of a wait are a connection starting, not the line.
    static constexpr qint64 kStartMs = 2000;
    // A film begins to play with little in its buffer, over connections that
    // are still coming up, so a stop in its first seconds says how the start
    // went and nothing of the line. On a long path connections that lost
    // packets early lie flat for about this long, far below what the line
    // carries. It is also the longest a speed test looks before it gives up.
    static constexpr qint64 kFilmStartMs = 20000;
    // What a wait must show besides: none of its four seconds more than a
    // quarter off their mean. The speed test asks the same of a rate.
    static constexpr int kParts = 4;
    // Readings come once a second. After a longer silence nobody was
    // looking, as when the device slept, and what came meanwhile has no rate.
    static constexpr qint64 kGapMs = 3000;

    void reset()
    {
        *this = {};
    }

    Reading update(qint64 nowMs, qint64 bytes, Film film)
    {
        if (!m_counts.empty()
            && (bytes < m_counts.back().second || nowMs < m_counts.back().first
                || nowMs - m_counts.back().first > kGapMs))
            reset();
        // A count that begins knows nothing of what came before it.
        if (m_counts.empty() || film == Film::Starting)
            m_startedMs = nowMs;
        m_counts.emplace_back(nowMs, bytes);
        while (m_counts.size() > 2 && nowMs - m_counts[1].first >= kWindowMs)
            m_counts.pop_front();
        Reading reading;
        if (const qint64 span = nowMs - m_counts.front().first; span >= kWindowMs)
            reading.delivered = (bytes - m_counts.front().second) * 8000 / span;
        if (film != Film::Waiting) {
            m_starvingSinceMs = -1;
            return reading;
        }
        if (m_starvingSinceMs < 0)
            m_starvingSinceMs = nowMs;
        const qint64 from = nowMs - kWindowMs;
        if (from - m_starvingSinceMs < kStartMs || from - m_startedMs < kFilmStartMs || m_counts.front().first > from)
            return reading;
        const qint64 first = at(from);
        qint64 before = first;
        qint64 least = bytes;
        qint64 most = 0;
        for (int part = 1; part <= kParts; ++part) {
            const qint64 until = at(from + part * kWindowMs / kParts);
            least = std::min(least, until - before);
            most = std::max(most, until - before);
            before = until;
        }
        const qint64 usual = (bytes - first) / kParts;
        if (least * 4 >= usual * 3 && most * 4 <= usual * 5)
            reading.starved = (bytes - first) * 8000 / kWindowMs;
        return reading;
    }

private:
    // The count at a time between two readings, as if it rose evenly from one to the next.
    qint64 at(qint64 timeMs) const
    {
        const auto after = std::ranges::find_if(m_counts, [&](const auto& count) { return count.first >= timeMs; });
        if (after == m_counts.begin() || after->first == timeMs)
            return after->second;
        const auto before = std::prev(after);
        return before->second
            + (after->second - before->second) * (timeMs - before->first) / (after->first - before->first);
    }

    std::deque<std::pair<qint64, qint64>> m_counts;
    qint64 m_startedMs = 0;
    qint64 m_starvingSinceMs = -1;
};

} // namespace Spool
