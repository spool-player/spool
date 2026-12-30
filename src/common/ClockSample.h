#pragma once

#include <QDateTime>
#include <QDeadlineTimer>

namespace Spool {

struct ClockSample {
    qint64 wall = QDateTime::currentMSecsSinceEpoch();
    qint64 steady = QDeadlineTimer::current().deadline();

    bool gapSince(ClockSample previous, qint64 limitMs) const
    {
        const auto elapsed = steady - previous.steady;
        return elapsed > limitMs || qAbs(wall - previous.wall - elapsed) > limitMs;
    }
};

} // namespace Spool
