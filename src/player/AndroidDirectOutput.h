#pragma once

#include <QDeadlineTimer>
#include <QMutex>
#include <QWaitCondition>

namespace Spool {

// What a core does with the Surface that Android lends the app and takes back
// at any time, also while mpv opens its output on it. Each surface, each loss
// and each new core has a number, and mpv's answer counts only for the number
// it was asked under. Everything here needs the mutex held.
struct AndroidDirectOutput {
    // Pending: mpv may draw, but has not answered for what is there now.
    enum class State { Closed, Pending, Open, Refused };

    QMutex mutex;
    QWaitCondition changed;
    State state = State::Closed;
    quint64 number = 0;
    bool surfaceThere = false;

    void set(State next)
    {
        state = next;
        changed.wakeAll();
    }
    quint64 renew(bool surface)
    {
        surfaceThere = surface;
        if (state != State::Closed)
            state = State::Pending;
        return ++number;
    }
    bool counts(quint64 asked) const
    {
        return surfaceThere && asked == number;
    }
    // False, and nothing changes, for a number that no longer counts.
    bool setFor(quint64 asked, State next)
    {
        if (!counts(asked))
            return false;
        set(next);
        return true;
    }
    // Ends early when mpv refuses.
    bool waitFor(State wanted, int ms)
    {
        const QDeadlineTimer deadline(ms);
        while (state != wanted && state != State::Refused && changed.wait(&mutex, deadline)) {
        }
        return state == wanted;
    }
};

} // namespace Spool
