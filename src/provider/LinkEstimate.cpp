#include "LinkEstimate.h"

#include <algorithm>
#include <cmath>

namespace Spool {

namespace {

    // A sanity guard, not a guess at any line.
    constexpr qint64 kFastest = 100'000'000'000;

    qint64 whole(const QVariant& value, qint64 maximum)
    {
        const int type = value.metaType().id();
        if (type != QMetaType::LongLong && type != QMetaType::Int && type != QMetaType::Double
            && type != QMetaType::ULongLong)
            return 0;
        const double number = value.toDouble();
        return std::isfinite(number) && number >= 1 && number <= double(maximum) ? qint64(number) : 0;
    }

    // A rate with the time it was seen, or nothing.
    void restore(const QVariantMap& saved, const char *name, const char *time, qint64 nowMs, qint64& rate, qint64& atMs)
    {
        const qint64 at = whole(saved.value(QLatin1String(time)), nowMs + 5000);
        const qint64 value = whole(saved.value(QLatin1String(name)), kFastest);
        if (at <= 0 || value <= 0 || nowMs - at > LinkEstimate::kLastsMs)
            return;
        rate = value;
        atMs = at;
    }

} // namespace

LinkEstimate LinkEstimate::restored(const QVariantMap& saved, qint64 nowMs)
{
    LinkEstimate link;
    restore(saved, "at-least", "at-least-at-ms", nowMs, link.atLeast, link.atLeastAtMs);
    restore(saved, "about", "about-at-ms", nowMs, link.about, link.aboutAtMs);
    restore(saved, "wanted", "wanted-at-ms", nowMs, link.wanted, link.wantedAtMs);
    const qint64 tested = whole(saved.value(QStringLiteral("tested-at-ms")), nowMs + 5000);
    if (nowMs - tested <= kLastsMs)
        link.testedAtMs = tested;
    return link;
}

QVariantMap LinkEstimate::saved() const
{
    QVariantMap map;
    const auto keep = [&](const char *name, const char *time, qint64 rate, qint64 atMs) {
        if (rate <= 0)
            return;
        map.insert(QLatin1String(name), rate);
        map.insert(QLatin1String(time), atMs);
    };
    keep("at-least", "at-least-at-ms", atLeast, atLeastAtMs);
    keep("about", "about-at-ms", about, aboutAtMs);
    keep("wanted", "wanted-at-ms", wanted, wantedAtMs);
    if (testedAtMs > 0)
        map.insert(QStringLiteral("tested-at-ms"), testedAtMs);
    return map;
}

bool LinkEstimate::delivered(qint64 rate, qint64 nowMs)
{
    if (rate <= 0 || rate > kFastest)
        return false;
    bool changed = false;
    if (rate > atLeast) {
        atLeast = rate;
        atLeastAtMs = nowMs;
        changed = true;
    }
    // The line was not the limit after all, or it got better. A quarter is
    // what one second of a line may differ from its mean and still count as
    // steady, in the test and in a film that waits: within that it is the
    // same line on a better second, and the limit stays.
    if (about > 0 && rate > about + about / 4) {
        about = aboutAtMs = 0;
        changed = true;
    }
    return changed;
}

bool LinkEstimate::limited(qint64 rate, qint64 nowMs)
{
    if (rate <= 0 || rate > kFastest)
        return false;
    const bool changed = about != rate || atLeast > rate;
    about = rate;
    aboutAtMs = nowMs;
    // What it carried before, it does not carry now.
    if (atLeast > rate || atLeast == 0) {
        atLeast = rate;
        atLeastAtMs = nowMs;
    }
    return changed;
}

void LinkEstimate::tested(qint64 aboutRate, qint64 atLeastRate, qint64 nowMs)
{
    testedAtMs = nowMs;
    if (aboutRate > 0)
        limited(aboutRate, nowMs);
    else
        delivered(atLeastRate, nowMs);
}

bool LinkEstimate::want(qint64 rate, qint64 nowMs)
{
    if (rate <= wanted || rate > kFastest)
        return false;
    wanted = rate;
    wantedAtMs = nowMs;
    return true;
}

bool LinkEstimate::asksForTest(qint64 nowMs) const
{
    if (atLeast <= 0 && about <= 0)
        return testedAtMs <= 0 || nowMs - testedAtMs >= kTestAgainMs;
    // Unless the limit was refuted, it is what a film gets.
    const qint64 carries = about > 0 ? ceiling() : atLeast;
    if (carries >= std::min(wanted, kEnough))
        return false;
    return nowMs - testedAtMs >= kTestAgainMs;
}

} // namespace Spool
