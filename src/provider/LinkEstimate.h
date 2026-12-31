#pragma once

#include <QVariantMap>
#include <QtGlobal>

namespace Spool {

// What is known of the line to one server on one network, in bits per second.
// The speed test, films and downloads all report here, and everything that
// decides by the speed of the line reads it here.
//
// A rate that arrived proves only that the line carries at least that much:
// the sender may still have been starting, the server or the reader may have
// been the slower part, other traffic may have run beside it. Only a rate
// measured while the line was the limit says what the line carries, and only
// that may hold a film back.
struct LinkEstimate {
    // The best rate anything brought. Never a reason to convert a film.
    qint64 atLeast = 0;
    qint64 atLeastAtMs = 0;
    // The rate while the line was the limit.
    qint64 about = 0;
    qint64 aboutAtMs = 0;
    // When a test last started or ended, whatever became of it.
    qint64 testedAtMs = 0;
    // The highest rate a film from here asked for.
    qint64 wanted = 0;
    qint64 wantedAtMs = 0;

    static constexpr qint64 kLastsMs = 24LL * 60 * 60 * 1000;
    static constexpr qint64 kTestAgainMs = 60LL * 60 * 1000;
    // More than any film needs.
    static constexpr qint64 kEnough = 200'000'000;

    // Entries older than a day, from the future or damaged are left out.
    static LinkEstimate restored(const QVariantMap& saved, qint64 nowMs);
    QVariantMap saved() const;

    // Both return whether the estimate changed.
    bool delivered(qint64 rate, qint64 nowMs);
    bool limited(qint64 rate, qint64 nowMs);
    // The result of a test: `about` is zero when it ended before the rate settled.
    void tested(qint64 about, qint64 atLeast, qint64 nowMs);
    bool want(qint64 rate, qint64 nowMs);

    // What a film may be held to, or zero: nothing says the line is too slow.
    qint64 ceiling() const
    {
        return about * 3 / 4;
    }
    // What a film that keeps stopping goes under: the ceiling, or while
    // nothing says where the limit is, three quarters of the best that
    // arrived. Zero when nothing arrived either.
    qint64 carried() const
    {
        return about > 0 ? ceiling() : atLeast * 3 / 4;
    }
    // Whether a test now could change what a film gets.
    bool asksForTest(qint64 nowMs) const;
};

} // namespace Spool
