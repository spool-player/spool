#include "media/MediaTypes.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QLocale>
#include <initializer_list>

#include <limits>
#include <utility>

using namespace Spool;
using SpoolTests::require;

namespace {

constexpr qint64 ticksPerSecond = 10'000'000;
constexpr qint64 maximumTicks = std::numeric_limits<qint64>::max();
constexpr qint64 minimumTicks = std::numeric_limits<qint64>::min();

void testResume()
{
    constexpr qint64 threshold = 5 * ticksPerSecond;
    constexpr qint64 runtime = 100 * ticksPerSecond;
    const struct {
        qint64 position;
        qint64 duration;
        bool meaningful;
        const char *description;
    } cases[] = {
        { minimumTicks, maximumTicks, false, "minimum signed position" },
        { -1, 0, false, "negative position with unknown duration" },
        { 0, 0, false, "zero position with unknown duration" },
        { threshold - 1, runtime, false, "one tick below the resume threshold" },
        { threshold, runtime, true, "exactly at the resume threshold" },
        { threshold + 1, runtime, true, "one tick above the resume threshold" },
        { threshold, 0, true, "threshold with no known duration" },
        { threshold, minimumTicks, true, "negative duration treated as unknown" },
        { threshold, threshold - 1, false, "resume threshold beyond a short clip" },
        { runtime - 1, runtime, true, "one tick before completion" },
        { runtime, runtime, false, "exactly at completion" },
        { runtime + 1, runtime, false, "one tick past completion" },
        { maximumTicks - 1, maximumTicks, true, "adjacent ticks at the signed limit" },
        { maximumTicks, maximumTicks, false, "equal ticks at the signed limit" },
        { maximumTicks, 0, true, "largest exact position with unknown duration" },
    };
    for (const auto& test : cases) {
        require(isMeaningfulResumePosition(test.position, test.duration) == test.meaningful, test.description);
        require(normalizedResumeTicks(test.position, test.duration) == (test.meaningful ? test.position : 0),
            test.description);
        MovieItem item;
        item.resumeTicks = test.position;
        item.runtimeTicks = test.duration;
        require(item.playActionLabel() == (test.meaningful ? QStringLiteral("Resume") : QStringLiteral("Play")),
            test.description);
    }
}

void testRuntimeFormatting()
{
    QLocale::setDefault(QLocale::c());
    MovieItem item;
    require(formatMediaInfo(item, {}).isEmpty(), "missing item id produces no media info");
    item.id = QStringLiteral("movie");
    const struct {
        qint64 ticks;
        const char *label;
    } cases[] = {
        { minimumTicks, "" },
        { -ticksPerSecond, "" },
        { 0, "" },
        { ticksPerSecond - 1, "" },
        { ticksPerSecond, "1 min" },
        { 60 * ticksPerSecond - 1, "1 min" },
        { 60 * ticksPerSecond, "1 min" },
        { 3600 * ticksPerSecond - 1, "1 h 0 min" },
        { 3600 * ticksPerSecond, "1 h 0 min" },
        { 24 * 3600 * ticksPerSecond, "24 h 0 min" },
        { maximumTicks, "256204778 h 48 min" },
    };
    for (const auto& test : cases) {
        item.runtimeTicks = test.ticks;
        require(formatMediaInfo(item, {}).value(QStringLiteral("runtime")).toString() == QLatin1String(test.label),
            "runtime formatting rounds to minutes and preserves large hour counts");
    }
    item.premiereDate = QStringLiteral("2024-02-29T22:00:00-05:00");
    require(formatMediaInfo(item, {}).value(QStringLiteral("date")).toString() == QStringLiteral("29 Feb 2024"),
        "release date keeps the local calendar day and accepts a leap day");
    item.premiereDate = QStringLiteral("2023-02-29");
    require(formatMediaInfo(item, {}).value(QStringLiteral("date")).toString().isEmpty(),
        "invalid release date does not produce a label");
}

void testEpisodeFormatting()
{
    MovieItem item;
    item.itemType = QStringLiteral("Episode");
    const struct {
        int season;
        int episode;
        const char *subtitle;
        const char *code;
    } cases[] = {
        { 0, 0, "Episode", "" },
        { 1, -1, "Episode", "" },
        { -1, 2, "Episode 2", "" },
        { 0, 2, "Episode 2", "" },
        { 1, 9, "S01:E09", "S01E09" },
        { 10, 100, "S10:E100", "S10E100" },
        { std::numeric_limits<int>::max(), 1, "S2147483647:E01", "S2147483647E01" },
    };
    for (const auto& test : cases) {
        item.seasonNumber = test.season;
        item.episodeNumber = test.episode;
        require(item.subtitle() == QLatin1String(test.subtitle) && itemEpisodeCode(item) == QLatin1String(test.code),
            "episode number formatting and fallback mismatch");
        require(itemDisplaySubtitle(item) == item.subtitle(), "empty title leaves the episode subtitle intact");
    }

    item.seasonNumber = 2;
    item.episodeNumber = 7;
    item.title = QStringLiteral(" \tEPISODE\u00a0  07 \n");
    require(isGenericEpisodeTitle(item), "generic episode detection handles case, padding and Unicode whitespace");
    item.title = QStringLiteral("Episode 2147483648");
    require(!isGenericEpisodeTitle(item), "an overflowing episode title number is descriptive text");
    item.title = QStringLiteral("العربية שלום e\u0301 \U0001f3ac %1 ").repeated(2048);
    item.episodeLabel = QStringLiteral("\u200fالحلقة ٧ %2");
    require(!isGenericEpisodeTitle(item) && item.subtitle() == item.episodeLabel,
        "explicit episode labels preserve RTL text and format markers");
    require(itemDisplaySubtitle(item) == item.episodeLabel + QStringLiteral(" · ") + item.title,
        "mixed-direction extended titles are preserved without truncation or placeholder expansion");
    require(itemEpisodeCode(item) == QStringLiteral("S02E07"), "custom labels do not change the numeric episode code");

    MovieItem multi;
    multi.id = QStringLiteral("ep-1");
    multi.itemType = QStringLiteral("Episode");
    multi.seriesId = QStringLiteral("show-1");
    multi.seasonNumber = 1;
    multi.episodeNumber = 1;
    multi.episodeNumberEnd = 2;
    multi.title = QStringLiteral("Part One / Part Two");
    require(isMultiEpisode(multi) && effectiveEpisodeEnd(multi) == 2,
        "multi-episode helpers report inclusive ending episode number");
    require(multi.subtitle() == QStringLiteral("S01:E01\u2013E02")
            && itemEpisodeCode(multi) == QStringLiteral("S01E01\u2013E02")
            && multi.episodeCode() == QStringLiteral("S01E01\u2013E02")
            && itemDisplaySubtitle(multi) == QStringLiteral("S01:E01\u2013E02 · Part One / Part Two"),
        "multi-episode formatting shows the episode range across subtitle and code");
    multi.seasonNumber = 0;
    require(multi.subtitle() == QStringLiteral("Episodes 1\u20132") && itemEpisodeCode(multi).isEmpty(),
        "seasonless multi-episode items format as an episode range");
    multi.seasonNumber = 1;
    multi.title = QStringLiteral("Episode 1 / Episode 2");
    require(isGenericEpisodeTitle(multi), "joined generic episode titles count as generic");
    multi.title = QStringLiteral("Episodes 1\u20132");
    require(isGenericEpisodeTitle(multi), "range generic episode titles count as generic");
    multi.title = QStringLiteral("Part One / Part Two");
    require(!isGenericEpisodeTitle(multi), "real multi-episode titles are not treated as generic");

    MovieItem partOne;
    partOne.id = QStringLiteral("plex:101");
    partOne.itemType = QStringLiteral("Episode");
    partOne.seriesId = QStringLiteral("plex:show");
    partOne.seasonNumber = 1;
    partOne.episodeNumber = 1;
    partOne.title = QStringLiteral("Part One");
    partOne.mediaFileId = QStringLiteral("plex:file:abc");
    partOne.runtimeTicks = 2700 * ticksPerSecond;
    partOne.resumeTicks = 600 * ticksPerSecond;

    MovieItem partTwo = partOne;
    partTwo.id = QStringLiteral("plex:102");
    partTwo.episodeNumber = 2;
    partTwo.title = QStringLiteral("Part Two");
    partTwo.resumeTicks = 0;

    MovieItem epThree = partOne;
    epThree.id = QStringLiteral("plex:103");
    epThree.episodeNumber = 3;
    epThree.title = QStringLiteral("Aftermath");
    epThree.mediaFileId = QStringLiteral("plex:file:def");
    epThree.resumeTicks = 0;

    const auto collapsed = collapseMultiEpisodeItems({ partOne, partTwo, epThree });
    require(collapsed.size() == 2, "episodes sharing mediaFileId collapse into one multi-episode entry");
    require(collapsed[0].id == partOne.id && collapsed[0].episodeNumber == 1 && collapsed[0].episodeNumberEnd == 2
            && collapsed[0].title == QStringLiteral("Part One / Part Two")
            && collapsed[0].episodeCode() == QStringLiteral("S01E01\u2013E02")
            && collapsed[0].coveredItemIds == QStringList({ partOne.id, partTwo.id })
            && collapsed[0].resumeTicks == partOne.resumeTicks && itemCoversId(collapsed[0], partTwo.id),
        "collapsed multi-episode entry preserves range, joined titles, resume state and covered IDs");
    require(collapsed[1].id == epThree.id && collapsed[1].episodeNumber == 3 && collapsed[1].episodeNumberEnd == 0,
        "distinct files remain separate episodes");

    // Plex and Jellyfin both name a two-part premiere's halves "<Name> (1)" and
    // "<Name> (2)"; the combined file reads as the shared name.
    for (const auto& [raw, expected] : std::initializer_list<std::pair<QString, QString>> {
             { QStringLiteral("The Doorway (1) / The Doorway (2)"), QStringLiteral("The Doorway") },
             { QStringLiteral("Pilot, Part 1 / Pilot, Part 2"), QStringLiteral("Pilot") },
             { QStringLiteral("Genesis (Part I) / Genesis (Part II) / Genesis (Part III)"), QStringLiteral("Genesis") },
             { QStringLiteral("Exodus - Part One / Exodus - Part Two"), QStringLiteral("Exodus") },
             { QStringLiteral("The More You Moe, The Moe You Know (1) / The More You Moe, The Moe You Know (2)"),
                 QStringLiteral("The More You Moe, The Moe You Know") },
             { QStringLiteral("eps2.0_unm4sk-pt1.tc / eps2.0_unm4sk-pt2.tc"),
                 QStringLiteral("eps2.0_unm4sk-pt1.tc / eps2.0_unm4sk-pt2.tc") },
             { QStringLiteral("Broken Part / The Meach Harvest"), QStringLiteral("Broken Part / The Meach Harvest") },
             { QStringLiteral("Part One / Part Two"), QStringLiteral("Part One / Part Two") },
             { QStringLiteral("Episode 1 / Episode 2"), QStringLiteral("Episode 1 / Episode 2") },
             { QStringLiteral("The Doorway (1) / Collaborators (2)"),
                 QStringLiteral("The Doorway (1) / Collaborators (2)") },
             { QStringLiteral("The Doorway (1)"), QStringLiteral("The Doorway (1)") },
         }) {
        require(combinedEpisodeTitle(raw) == expected, "combined episode title tidies only shared part names");
    }
    MovieItem doorwayOne = partOne;
    doorwayOne.title = QStringLiteral("The Doorway (1)");
    MovieItem doorwayTwo = partTwo;
    doorwayTwo.title = QStringLiteral("The Doorway (2)");
    const auto doorway = collapseMultiEpisodeItems({ doorwayTwo, doorwayOne });
    require(doorway.size() == 1 && doorway[0].title == QStringLiteral("The Doorway")
            && doorway[0].episodeCode() == QStringLiteral("S01E01\u2013E02") && !isGenericEpisodeTitle(doorway[0]),
        "collapsed split parts of one named episode share that name");

    // Cross-season items sharing a mediaFileId must never collapse into a bogus range.
    MovieItem s01e10 = partOne;
    s01e10.id = QStringLiteral("plex:s1e10");
    s01e10.seasonNumber = 1;
    s01e10.episodeNumber = 10;
    s01e10.title = QStringLiteral("Season One Finale");
    s01e10.mediaFileId = QStringLiteral("plex:file:cross-season");

    MovieItem s02e01 = s01e10;
    s02e01.id = QStringLiteral("plex:s2e01");
    s02e01.seasonNumber = 2;
    s02e01.episodeNumber = 1;
    s02e01.title = QStringLiteral("Season Two Premiere");

    const auto crossSeason = collapseMultiEpisodeItems({ s01e10, s02e01 });
    require(crossSeason.size() == 2 && crossSeason[0].episodeCode() == QStringLiteral("S01E10")
            && crossSeason[1].episodeCode() == QStringLiteral("S02E01"),
        "cross-season split items sharing mediaFileId stay separate rows");
    const MovieItem refusedMerge = mergeMultiEpisodeItems(s01e10, s02e01);
    require(refusedMerge.seasonNumber == 1 && refusedMerge.episodeNumber == 10 && refusedMerge.episodeNumberEnd == 0,
        "mergeMultiEpisodeItems refuses to fabricate a cross-season episode range");

    // Collapsed played state uses AND semantics across every covered episode ID.
    MovieItem tracked = collapsed[0];
    require(!tracked.played, "merged unplayed episodes start unplayed");
    require(setItemPlayedState(tracked, partOne.id, true) && !tracked.played,
        "marking one of two covered episodes played leaves the collapsed row unplayed");
    require(setItemPlayedState(tracked, partTwo.id, true) && tracked.played && tracked.resumeTicks == 0,
        "marking all covered episodes played marks the collapsed row played and clears resume");
    require(setItemPlayedState(tracked, partOne.id, false) && !tracked.played,
        "unwatching one covered episode clears the collapsed row's played state");

    item.itemType = QStringLiteral("Season");
    item.recursiveItemCount = 8;
    item.year = 2024;
    require(item.subtitle() == QStringLiteral("8 episodes") && itemDisplaySubtitle(item) == item.subtitle()
            && itemEpisodeCode(item).isEmpty(),
        "season rows show episode count when known");
    item.recursiveItemCount = 1;
    require(item.subtitle() == QStringLiteral("1 episode"), "single-episode season uses singular label");
    item.recursiveItemCount = 0;
    require(item.subtitle() == QStringLiteral("2024"), "season without episode count falls back to year");
    item.year = 0;
    require(item.subtitle().isEmpty(), "season without count or year stays empty, never repeating 'Season'");
    item.itemType = QStringLiteral("Series");
    require(item.subtitle() == item.episodeLabel, "explicit series label wins");
    item.episodeLabel.clear();
    item.status = QStringLiteral("continuing");
    require(item.subtitle() == QStringLiteral("Series"), "continuing series without a year has a category label");
    item.year = 2020;
    require(item.subtitle() == QStringLiteral("2020 - Present"), "continuing series has an open-ended year range");
    item.status = QStringLiteral("Ended");
    item.endDate = QStringLiteral("2024-02-29T00:00:00Z");
    require(item.subtitle() == QStringLiteral("2020 - 2024"), "ended series shows a later valid end year");
    for (const QString& end :
        { QStringLiteral("2024-02-30"), QStringLiteral("2020-12-31"), QStringLiteral("2019-12-31") }) {
        item.endDate = end;
        require(item.subtitle() == QStringLiteral("2020"), "invalid, same or earlier end years collapse to start year");
    }
}

} // namespace

SPOOL_TEST_MAIN("media-types")
{
    testResume();
    testRuntimeFormatting();
    testEpisodeFormatting();
    return EXIT_SUCCESS;
}
