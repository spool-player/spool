#include "provider/LinkEstimate.h"

#include "TestMain.h"
#include "TestRequire.h"

using Spool::LinkEstimate;
using SpoolTests::require;

namespace {
constexpr qint64 kMinute = 60 * 1000;
constexpr qint64 kHour = 60 * kMinute;
constexpr qint64 kMbit = 1'000'000;
}

SPOOL_TEST_MAIN("link-estimate")
{
    const qint64 start = 1'800'000'000'000;
    {
        LinkEstimate link;
        require(link.ceiling() == 0 && link.asksForTest(start), "a line nobody measured holds no film and asks");

        // What a test, a film or a download brought says the line carries at
        // least that. It was never seen at its limit.
        link.delivered(3 * kMbit, start);
        require(link.atLeast == 3 * kMbit && link.ceiling() == 0, "a rate that arrived is no reason to convert");
        link.delivered(2 * kMbit, start + kMinute);
        require(link.atLeast == 3 * kMbit, "a slower transfer takes nothing back");
    }
    {
        // The television of 30 Dec: a test that ran beside other traffic said
        // 1.6 Mbit/s and counted as finished. A film then arrives faster.
        LinkEstimate link;
        link.tested(1'600'000, 1'600'000, start);
        require(link.ceiling() == 1'200'000, "a line seen at its limit holds a film to three quarters of it");
        link.delivered(40 * kMbit, start + kMinute);
        require(link.ceiling() == 0 && link.atLeast == 40 * kMbit, "a faster transfer refutes the limit at once");
    }
    {
        LinkEstimate link;
        link.tested(48 * kMbit, 52 * kMbit, start);
        require(link.about == 48 * kMbit && link.ceiling() == 36 * kMbit,
            "the best second of a test does not refute the rate it settled at");
        link.delivered(50 * kMbit, start + kMinute);
        require(link.ceiling() == 36 * kMbit, "a transfer within a tenth of the limit agrees with it");
        // The line got worse: a film starved at 20.
        link.limited(20 * kMbit, start + 2 * kMinute);
        require(link.ceiling() == 15 * kMbit && link.atLeast == 20 * kMbit,
            "a newer limit replaces what the line carried before");
    }
    {
        // No line is the same every second. This one carries 40 and its
        // seconds lie a tenth around that; a film that waited measured it on
        // a poorer stretch. Twenty minutes of the next film must not take the
        // limit away, or every film would first stand still to find it again.
        LinkEstimate link;
        link.limited(38 * kMbit, start);
        for (int second = 1; second <= 1200; ++second)
            link.delivered((36 + second % 5 * 2) * kMbit, start + second * 1000);
        require(link.about == 38 * kMbit && link.ceiling() == 28'500'000,
            "a line that varies by a tenth keeps its limit through a film");
        link.delivered(47 * kMbit, start + 21 * kMinute);
        require(link.about == 38 * kMbit, "a second as good as a steady line may have is still the same line");
        link.delivered(48 * kMbit, start + 22 * kMinute);
        require(
            link.ceiling() == 0 && link.atLeast == 48 * kMbit, "a transfer a quarter faster refutes the limit at once");
    }
    {
        // Measuring again costs data, so only when the answer could change
        // what a film gets.
        LinkEstimate link;
        link.tested(48 * kMbit, 48 * kMbit, start);
        require(!link.asksForTest(start + 23 * kHour), "a limit no film came near lasts the day");
        link.want(20 * kMbit, start + kMinute);
        require(!link.asksForTest(start + 23 * kHour), "a limit above what films here need lasts the day");
        link.want(60 * kMbit, start + 2 * kMinute);
        require(!link.asksForTest(start + 30 * kMinute), "a limit that holds a film back is not asked about at once");
        require(link.asksForTest(start + kHour), "after an hour it is measured again");
        link.tested(0, 80 * kMbit, start + kHour);
        require(!link.asksForTest(start + 5 * kHour) && link.ceiling() == 0,
            "a line that carried more than the film needs lasts the day");
        link.tested(0, 250 * kMbit, start + 6 * kHour);
        link.want(400 * kMbit, start + 6 * kHour);
        require(!link.asksForTest(start + 12 * kHour), "more than any film needs is not measured further");
    }
    {
        // Stored and read again; after a day nothing of it counts.
        LinkEstimate link;
        link.tested(48 * kMbit, 48 * kMbit, start);
        link.want(60 * kMbit, start);
        const LinkEstimate kept = LinkEstimate::restored(link.saved(), start + 23 * kHour);
        require(kept.about == link.about && kept.atLeast == link.atLeast && kept.wanted == link.wanted
                && kept.testedAtMs == start,
            "an estimate survives a restart");
        const LinkEstimate old = LinkEstimate::restored(link.saved(), start + 25 * kHour);
        require(old.about == 0 && old.atLeast == 0 && old.ceiling() == 0 && old.asksForTest(start + 25 * kHour),
            "yesterday's line is measured again");
        require(LinkEstimate::restored(link.saved(), start - kHour).about == 0, "a time in the future is not believed");
        require(LinkEstimate::restored({ { "about", "fast" }, { "about-at-ms", start } }, start).about == 0,
            "a damaged entry counts as none");
    }
    return 0;
}
