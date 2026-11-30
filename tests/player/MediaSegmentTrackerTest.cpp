#include "player/MediaSegmentTracker.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>

#include <algorithm>
#include <limits>

using namespace Spool;
using SpoolTests::require;

namespace {

constexpr qint64 ticksPerSecond = 10'000'000;
using Mode = MediaSegmentTracker::Mode;
using Action = MediaSegmentTracker::Action;

MediaSegment segment(const char *type, qint64 start, qint64 end, const char *id = "")
{
    return { QString::fromLatin1(id), QString::fromLatin1(type), start * ticksPerSecond, end * ticksPerSecond };
}

void sanitizeAndPrioritize()
{
    std::vector segments { segment("Recap", 15, 32), segment("Intro", -1, 20), segment("Preview", 40, 40),
        segment("Recap", 47, 44), segment("Unknown", 1, 34), segment(" Intro ", 10, 30, "b"),
        segment("Intro", 10, 30, "a"), segment("Preview", 10, 20), segment(" credits ", 90, 110),
        segment("Outro", 90, 110), segment("Commercial", 102, 105) };
    const auto sanitized = sanitizeMediaSegments(segments);
    require(sanitized.size() == 5, "drops invalid rows and deduplicates ranges independently of their IDs");
    require(sanitized.front().type == QStringLiteral("Intro") && sanitized.front().id == QStringLiteral("a"),
        "valid bounds and canonical names preserve deterministic precedence");

    MediaSegmentTracker tracker;
    std::ranges::reverse(segments);
    tracker.setSegments(segments);
    require(!tracker.action(std::numeric_limits<double>::quiet_NaN(), 100, true), "ignores non-finite positions");
    require(!tracker.action(9.99, 100, true), "inactive immediately before the segment");
    require(tracker.action(10, 100, true) == Action { Mode::Prompt, QStringLiteral("Intro"), 30 },
        "inclusive start and longest range at a shared start");
    require(tracker.action(29.99, 100, true) == Action { Mode::Prompt, QStringLiteral("Intro"), 30 },
        "earlier start wins while it overlaps a later segment");
    require(tracker.action(30, 100, true) == Action { Mode::Prompt, QStringLiteral("Recap"), 32 },
        "exclusive end releases the next overlapping segment");
    require(!tracker.action(32, 100, true), "inactive after the last overlapping segment");
    require(tracker.action(90, 100, true) == Action { Mode::Prompt, QStringLiteral("Outro"), 100 },
        "credits aliases are recognized and bounded to duration");
    require(!tracker.action(103, 100, true), "segments beyond the playback duration are inactive");
    require(tracker.action(103, 0, true) == Action { Mode::Prompt, QStringLiteral("Outro"), 110 },
        "valid bounds remain usable before duration is known");
}

void promptAndAutoSkip()
{
    MediaSegmentTracker tracker;
    tracker.setSegments({ segment("Intro", 0, 12), segment("Recap", 12, 16), segment("Commercial", 50, 55),
        segment("Preview", 70, 74), segment("Credits", 90, 100) });
    require(tracker.action(0, 100, true) == Action { Mode::Prompt, QStringLiteral("Intro"), 12 },
        "intro prompts by default");
    require(tracker.action(90, 100, true) == Action { Mode::Prompt, QStringLiteral("Outro"), 100 },
        "credits prompt by default");
    tracker.setAutoSkip(true, false);
    require(tracker.action(3, 100, true) == Action { Mode::AutoSkip, QStringLiteral("Intro"), 12 },
        "intro can automatically seek to the end from inside its range");
    require(tracker.action(3, 100, false) == Action { Mode::Prompt, QStringLiteral("Intro"), 12 },
        "playback that disallows local auto-seeks still offers the prompt");
    require(tracker.action(90, 100, true)->mode == Mode::Prompt, "intro setting is independent of credits setting");
    tracker.setAutoSkip(false, true);
    require(tracker.action(90, 100, true)->mode == Mode::AutoSkip, "credits can auto-skip on their own");
    require(tracker.action(3, 100, true)->mode == Mode::Prompt, "credits setting is independent of intro setting");
    tracker.setAutoSkip(true, true);
    for (int position : { 12, 50, 70 })
        require(tracker.action(position, 100, true)->mode == Mode::Prompt, "the other segment kinds always prompt");
}

void suppressDuringReplay()
{
    MediaSegmentTracker tracker;
    tracker.setAutoSkip(true, true);
    tracker.setSegments({ segment("Intro", 5, 20), segment("Recap", 15, 22), segment("Credits", 90, 100) });
    tracker.dismiss(10, 100);
    require(!tracker.action(10, 100, true), "a skip or dismissal is consumed immediately");
    require(!tracker.action(16, 100, true), "dismissal keeps overlap precedence");
    require(tracker.action(20, 100, true)->type == QStringLiteral("Recap"), "a separate segment remains eligible");
    tracker.noteSeek(22, 20);
    require(!tracker.action(20, 100, true), "seeking back into a segment suppresses it");

    tracker.noteSeek(100, 87);
    tracker.setSegments({ segment("Intro", 5, 20, "different-id"), segment("Credits", 90, 100),
        segment("Preview", 85, 89), segment("Commercial", 74, 80) });
    require(!tracker.action(9, 100, true), "fresh metadata preserves a dismissal even if the provider ID changes");
    require(!tracker.action(90, 100, true), "rewinding across credits suppresses a later replay");
    require(!tracker.action(85, 100, true), "a rewind also applies to metadata delivered after the seek");
    tracker.noteSeek(65, 76);
    require(tracker.action(76, 100, true)->type == QStringLiteral("Commercial"),
        "forward seeks leave new segments eligible");

    tracker.reset();
    require(!tracker.action(90, 100, true), "starting a new item clears the segment data");
    tracker.setSegments({ segment("Intro", 5, 20), segment("Credits", 90, 100) });
    require(
        tracker.action(9, 100, true)->mode == Mode::AutoSkip && tracker.action(90, 100, true)->mode == Mode::AutoSkip,
        "a fresh playback clears suppression while retaining settings");
}

void creditsCue()
{
    MediaSegmentTracker tracker;
    tracker.setSegments({ segment("Outro", 100, 110), segment("Outro", 50, 40), segment("Intro", 10, 30),
        segment("Outro", 0, 5), segment(" Credits ", 90, 100) });
    require(tracker.creditsStartSeconds() == 90, "Up Next uses the earliest valid positive credits cue");
    tracker.dismiss(92, 120);
    require(tracker.creditsStartSeconds() == 90, "dismissing a skip prompt does not remove the credits cue");
    tracker.setSegments({ segment("Outro", 102, 110) });
    require(tracker.creditsStartSeconds() == 102, "refreshed segment metadata updates the credits cue");
    tracker.reset();
    require(!tracker.creditsStartSeconds(), "reset clears the credits cue");
}

} // namespace

SPOOL_TEST_MAIN("media-segment-tracker")
{
    QCoreApplication application(argc, argv);
    sanitizeAndPrioritize();
    promptAndAutoSkip();
    suppressDuringReplay();
    creditsCue();
    return 0;
}
