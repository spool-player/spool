#include "player/LinkMeter.h"

#include "TestMain.h"
#include "TestRequire.h"

using Spool::LinkMeter;
using SpoolTests::require;
using Film = LinkMeter::Film;

namespace {

// One megabyte each second: 8 Mbit/s.
constexpr qint64 kSecond = 1'000'000;

// A film and the count of what arrived for it, read once a second.
struct Showing {
    LinkMeter meter;
    qint64 bytes = 0;
    qint64 now = 0;

    LinkMeter::Reading second(qint64 arrived, Film film)
    {
        now += 1000;
        bytes += arrived;
        return meter.update(now, bytes, film);
    }
    // Half a minute of a film that plays: its start is long over.
    Showing& underWay(qint64 eachSecond)
    {
        for (int i = 0; i < 30; ++i)
            second(eachSecond, Film::Playing);
        return *this;
    }
};

} // namespace

SPOOL_TEST_MAIN("link-meter")
{
    {
        LinkMeter meter;
        require(meter.update(0, 0, Film::Playing).delivered == 0
                && meter.update(1000, kSecond, Film::Playing).delivered == 0
                && meter.update(2000, 2 * kSecond, Film::Playing).delivered == 0
                && meter.update(3000, 3 * kSecond, Film::Playing).delivered == 0,
            "the first seconds of a transfer are no rate yet");
        require(meter.update(4000, 4 * kSecond, Film::Playing).delivered == 8'000'000, "four seconds are");
        // A burst of 20 MB in one second, then the old pace.
        require(meter.update(5000, 25 * kSecond, Film::Playing).delivered == 48'000'000
                && meter.update(6000, 26 * kSecond, Film::Playing).delivered == 48'000'000
                && meter.update(7000, 27 * kSecond, Film::Playing).delivered == 48'000'000
                && meter.update(8000, 28 * kSecond, Film::Playing).delivered == 48'000'000
                && meter.update(9000, 29 * kSecond, Film::Playing).delivered == 8'000'000,
            "what arrived counts over four seconds, and is forgotten after them");
        require(meter.update(10000, kSecond, Film::Playing).delivered == 0,
            "a count that starts again starts the rate again");
    }
    {
        // A film that waits for data takes all the line gives. Its first
        // seconds are a connection starting; only after them is it the line.
        Showing film;
        film.underWay(5 * kSecond);
        require(film.second(0, Film::Waiting).starved == 0 && film.second(0, Film::Waiting).starved == 0,
            "a wait that just began says nothing");
        for (int i = 0; i < 4; ++i)
            require(film.second(kSecond / 2, Film::Waiting).starved == 0, "nor do its first seconds");
        require(
            film.second(kSecond / 2, Film::Waiting).starved == 4'000'000, "four seconds of waiting measure the line");
        require(film.second(kSecond / 2, Film::Waiting).starved == 4'000'000, "and go on measuring it");
        require(film.second(5 * kSecond, Film::Playing).starved == 0, "a film that plays again is not starving");
        for (int i = 0; i < 8; ++i)
            require(film.second(0, Film::Waiting).starved == 0, "a server that sends nothing is no slow line");
    }
    {
        // A film begins to play with next to nothing in its buffer, over
        // connections that are still coming up. One on a long path stopped at
        // its third second for up to nine, in every run, on a line that
        // carries it well: 4 Mbit/s came while it waited, steadily.
        Showing film;
        film.second(0, Film::Starting);
        film.second(kSecond / 4, Film::Starting);
        for (int i = 0; i < 3; ++i)
            film.second(kSecond / 2, Film::Playing);
        for (int i = 0; i < 9; ++i)
            require(film.second(kSecond / 2, Film::Waiting).starved == 0,
                "a stop in a film's first seconds says nothing of the line");
        // On a line that is really too slow the stop does not end with the start.
        while (film.now < 25'000)
            require(film.second(kSecond / 2, Film::Waiting).starved == 0,
                "what came during the start is no part of what the line is measured by");
        require(film.second(kSecond / 2, Film::Waiting).starved == 4'000'000,
            "a stop that outlasts the start measures the line by what came after it");
        // A jump starts again: new connections, an empty buffer.
        film.second(kSecond / 2, Film::Starting);
        for (int i = 0; i < 12; ++i)
            require(film.second(kSecond / 2, Film::Waiting).starved == 0,
                "a stop in the first seconds after a jump says nothing of the line either");
    }
    // A film of 20 Mbit/s on a line of 25 runs dry while its server is silent
    // for a while: a disk that wakes up, a router that changes. Then data
    // comes at full speed while the film still refills.
    const auto interrupted = [&](int silentSeconds, qint64 trickle) {
        Showing film;
        film.underWay(20 * kSecond / 8);
        qint64 lowest = 0;
        const auto waits = [&](qint64 arrived) {
            const qint64 starved = film.second(arrived, Film::Waiting).starved;
            if (starved > 0 && (lowest == 0 || starved < lowest))
                lowest = starved;
        };
        for (int i = 0; i < silentSeconds; ++i)
            waits(trickle);
        for (int i = 0; i < 6; ++i)
            waits(25 * kSecond / 8);
        return lowest;
    };
    for (const int silent : { 5, 8, 12 })
        require(interrupted(silent, 0) == 25'000'000,
            "silence and then data is no slow line: only the steady seconds after it are a rate");
    require(interrupted(3, 64'000) == 25'000'000, "nor is a short trickle before the data comes back");
    // Eight steady seconds of a trickle are what a slow line looks like.
    require(interrupted(8, 64'000) == 512'000, "a wait that brings little, steadily, measures a slow line");
    {
        // A line that jumps about has no rate: every other second brings half.
        Showing film;
        film.underWay(kSecond);
        for (int i = 0; i < 20; ++i)
            require(film.second(i % 2 ? kSecond : kSecond / 2, Film::Waiting).starved == 0,
                "a rate that jumps about says nothing of the line");
    }
    {
        // The device slept while the film waited. The clock went on, the count did not.
        Showing film;
        film.underWay(kSecond);
        for (int i = 0; i < 6; ++i)
            film.second(kSecond / 2, Film::Waiting);
        require(
            film.second(kSecond / 2, Film::Waiting).starved == 4'000'000, "a steady wait before the sleep is measured");
        film.now += 60'000;
        require(film.second(kSecond / 2, Film::Waiting).delivered == 0,
            "a minute nobody watched is no rate: what came in it is not what the line carries");
        // The connections are new after it, as at a start.
        for (int i = 0; i < 23; ++i)
            require(film.second(kSecond / 2, Film::Waiting).starved == 0, "and the film is measured as from its start");
        require(film.second(kSecond / 2, Film::Waiting).starved == 4'000'000,
            "and says the same again once that start is over");
    }
    return 0;
}
