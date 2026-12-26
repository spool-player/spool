#include "app/TouchSpeed.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <cmath>
#include <vector>

namespace {
using Spool::TouchTrack;
using SpoolTests::require;

TouchTrack follow(const std::vector<quint64>& times, double (*place)(double))
{
    TouchTrack track;
    track.press(times.front(), { 0, place(0) });
    for (size_t i = 1; i < times.size(); ++i)
        track.move(times[i], { 0, place((times[i] - times.front()) / 1000.0) });
    track.lift(times.back() + 2);
    return track;
}

bool near(double value, double expected)
{
    return std::abs(value - expected) <= std::abs(expected) * 0.01;
}
} // namespace

SPOOL_TEST_MAIN("touch-speed")
{
    Q_UNUSED(argc)
    Q_UNUSED(argv)
    const auto steady = [](double seconds) { return -2000 * seconds; };

    auto speed = follow({ 1000, 1007, 1034, 1042, 1059, 1076 }, steady).velocity();
    require(speed && near(speed->y(), -2000), "a steady finger has its own speed however unevenly it is heard");
    require(speed->x() == 0, "and none sideways");

    speed = follow({ 1000, 1016 }, steady).velocity();
    require(speed && near(speed->y(), -2000), "one move is enough");

    speed = follow({ 0, 16, 32, 48, 64 }, [](double s) { return -3750 * s; }).velocity();
    require(speed && near(speed->y(), -3750), "a short hard swipe reaches its full speed");

    TouchTrack sideways;
    sideways.press(0, { 380, 50 });
    for (int i = 1; i <= 8; ++i)
        sideways.move(16 * i, { 380.0 - 40 * i, 50 });
    sideways.lift(130);
    speed = sideways.velocity();
    require(speed && near(speed->x(), -2500) && speed->y() == 0, "a sideways swipe throws only along the row");

    // 500 px/s that grows by 20000 px/s²: 2500 px/s after 100 ms.
    speed = follow({ 0, 20, 40, 60, 80, 100 }, [](double s) { return 500 * s + 10000 * s * s; }).velocity();
    require(speed && near(speed->y(), 2500), "a finger that speeds up is thrown at the speed it ended with");

    TouchTrack rested = follow({ 0, 16, 32, 48 }, steady);
    rested.lift(120);
    require(rested.velocity() == QPointF(), "a finger that rested before it lifted throws nothing");

    TouchTrack paused = follow({ 0, 16, 32, 48 }, steady);
    paused.move(300, { 0, -100 });
    paused.move(316, { 0, -84 });
    paused.lift(318);
    require(near(paused.velocity()->y(), 1000), "what came before a pause does not count");

    TouchTrack tap;
    tap.press(0, {});
    tap.lift(30);
    require(!tap.velocity(), "a tap has no speed to tell");
    require(!TouchTrack().velocity(), "nor has a window nobody touched");
    return 0;
}
