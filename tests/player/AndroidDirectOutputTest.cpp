#include "player/AndroidDirectOutput.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <future>

using Spool::AndroidDirectOutput;
using SpoolTests::require;
using enum AndroidDirectOutput::State;

SPOOL_TEST_MAIN("android-direct-output")
{
    AndroidDirectOutput output;
    QMutexLocker locker(&output.mutex);

    // Home is pressed while mpv opens its output for the first time.
    const quint64 first = output.renew(true);
    require(output.setFor(first, Pending), "mpv starts on the surface that is there");
    output.renew(false);
    require(!output.setFor(first, Open) && !output.waitFor(Open, 0), "a surface that is gone never counts as open");
    require(!output.waitFor(Closed, 0), "Android waits, since mpv may still draw");

    // The start goes on waiting, and takes the surface of the return.
    std::promise<void> waits;
    auto start = std::async(std::launch::async, [&] {
        const QMutexLocker locker(&output.mutex);
        waits.set_value();
        return output.waitFor(Open, 10000);
    });
    locker.unlock();
    waits.get_future().wait();
    locker.relock();
    output.set(Closed);
    const quint64 second = output.renew(true);
    require(!output.setFor(first, Open), "a late answer does not count for the next surface");
    require(output.setFor(second, Pending) && output.setFor(second, Open), "mpv opens on the next surface");
    locker.unlock();
    require(start.get(), "the start gets the surface of the return");
    locker.relock();

    // Gone before the start has looked.
    output.renew(false);
    require(!output.waitFor(Open, 0), "a loss withdraws the answer");
    require(!output.setFor(second, Pending), "nothing opens on a surface that is gone");

    // Refused, and the viewer leaves before the player hears of it.
    const quint64 third = output.renew(true);
    require(output.setFor(third, Refused) && output.counts(third), "a refusal counts for its surface");
    require(!output.waitFor(Open, 10000), "a refusal ends the wait");
    output.renew(false);
    require(!output.counts(third), "a refusal does not count while the app is away");
    output.renew(true);
    require(!output.counts(third), "an old refusal does not count after the return");
    return EXIT_SUCCESS;
}
