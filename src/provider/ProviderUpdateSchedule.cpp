#include "ProviderUpdateSchedule.h"

#include <algorithm>

namespace Spool::ProviderUpdateSchedule {

bool checksInBackground(const QString& policy)
{
    return policy != QStringLiteral("manual");
}

std::optional<std::chrono::milliseconds> decide(Trigger trigger, qint64 now, qint64 lastFinished, const QString& policy,
    const std::function<double()>& random, const Timings& timings, int failedChecks)
{
    using std::chrono::milliseconds;
    if (trigger == Trigger::Manual)
        return milliseconds(0);
    if (!checksInBackground(policy))
        return std::nullopt;
    switch (trigger) {
    case Trigger::Launch:
        return timings.launchDelay;
    case Trigger::Foreground:
        // After a failed check, coming back is worth trying again soon, but
        // no sooner than the first retry would.
        if (failedChecks > 0) {
            if (now - lastFinished < timings.retries.front().count())
                return std::nullopt;
            return timings.foregroundDelay;
        }
        // Before any check has finished the launch check is still to come.
        if (lastFinished <= 0 || now - lastFinished <= timings.staleAfter.count())
            return std::nullopt;
        return timings.foregroundDelay;
    case Trigger::Resume:
        if (failedChecks > 0 || lastFinished <= 0 || now - lastFinished > timings.staleAfter.count())
            return timings.foregroundDelay;
        [[fallthrough]];
    case Trigger::Periodic: {
        if (failedChecks > 0) {
            const auto step = std::min<std::size_t>(std::size_t(failedChecks), timings.retries.size()) - 1;
            return timings.retries[step];
        }
        // Spread across [-jitter, +jitter] so devices do not check in step.
        const double unit = std::clamp(random ? random() : 0.5, 0.0, 1.0);
        const auto offset = milliseconds(qint64((unit * 2.0 - 1.0) * double(timings.jitter.count())));
        return std::max(milliseconds(0), timings.period + offset);
    }
    case Trigger::Manual:
        break;
    }
    return milliseconds(0);
}

} // namespace Spool::ProviderUpdateSchedule
