#include "provider/ItemStateLedger.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "models/MovieGridModel.h"
#include "provider/PlaybackReply.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>

#include <memory>
#include <vector>

using namespace Spool;
using SpoolTests::require;

namespace {

constexpr qint64 second = 10'000'000;

MovieItem movie(const QString& id)
{
    MovieItem item;
    item.id = id;
    item.runtimeTicks = 3000 * second;
    return item;
}

void singleItem()
{
    ItemStateLedger ledger;
    auto song = movie("track");
    song.itemType = "Audio";
    song.runtimeTicks = 200 * second;
    song.resumeTicks = 30 * second;
    ledger.overlay(song);
    require(!song.resumeTicks, "an old song position is ignored on read");
    setItemUserState(song, song.id, { .resumeTicks = 60 * second });
    require(!song.resumeTicks, "source events cannot give songs a position");
    // Podcasts and mixes that a source calls Audio, by length or, without one, by how far they were heard.
    for (const auto& [runtime, position, kept] : { std::tuple { 1199, 1100, false }, std::tuple { 1200, 60, true },
             std::tuple { 0, 590, false }, std::tuple { 0, 6000, true } }) {
        auto spoken = movie("spoken");
        spoken.itemType = "Audio";
        spoken.runtimeTicks = runtime * second;
        spoken.resumeTicks = position * second;
        ledger.overlay(spoken);
        require(spoken.resumeTicks == (kept ? position * second : 0), "long spoken audio keeps its place on read");
        spoken.resumeTicks = 0;
        setItemUserState(spoken, spoken.id, { .resumeTicks = position * second });
        require(spoken.resumeTicks == (kept ? position * second : 0), "and takes the place its source tells");
    }
    // The files of a row can be longer than the row says.
    for (const int count : { -1, 1, 2 }) {
        auto cuts = movie("cuts");
        cuts.itemType = "Movie";
        cuts.versionCount = count;
        setItemUserState(cuts, cuts.id, { .resumeTicks = 3500 * second });
        require(cuts.resumeTicks == (count == 1 ? 0 : 3500 * second), "a place in an unlisted longer file stays");
        cuts.resumeTicks = 0;
        cuts.versionCount = 2;
        cuts.mediaSources.resize(2);
        cuts.mediaSources[1].runtimeTicks = 4000 * second;
        setItemUserState(cuts, cuts.id, { .resumeTicks = 3500 * second });
        require(cuts.resumeTicks == 3500 * second, "and in a listed one");
        setItemUserState(cuts, cuts.id, { .resumeTicks = 4000 * second });
        require(!cuts.resumeTicks, "but not behind the end of the longest");
    }
    MovieItem item = movie("film");
    item.resumeTicks = 60 * second;
    const MovieItem fromSource = item;
    require(!ledger.overlay(item) && item == fromSource, "an item nothing was done with stays as it came");

    ledger.publish(item.id, { .resumeTicks = 600 * second }, false);
    require(!ledger.overlay(item) && item == fromSource, "a source's own state is not held against its next answer");

    ledger.publish(item.id, { .resumeTicks = 600 * second }, true);
    require(ledger.overlay(item) && item.resumeTicks == 600 * second && !item.played,
        "the position left here outranks the source's");

    ledger.publish(item.id, { .played = true }, true);
    ledger.publish(item.id, { .resumeTicks = second }, true);
    item = fromSource;
    require(ledger.overlay(item) && item.played && item.resumeTicks == 0,
        "a short replay of a watched item leaves it watched, without a resume point");

    ledger.publish(item.id, { .resumeTicks = 900 * second }, true);
    ledger.publish(item.id, { .played = false }, true);
    item = fromSource;
    item.played = true;
    require(ledger.overlay(item) && !item.played && item.resumeTicks == 0, "marking an item clears its position");

    // Continue Watching holds a row to what overlay() says is kept of its playback.
    ledger.publish(item.id, {}, false);
    ledger.publish(item.id, { .favorite = true }, true);
    item = fromSource;
    require(!ledger.overlay(item) && item.favorite && item.resumeTicks == fromSource.resumeTicks,
        "a favourite is kept too, and says nothing about playback");
}

// One file holding two episodes is one row that covers both IDs. A row that was
// on screen, one built from a saved copy and one joined from its two episodes
// all say the same of it.
void multiEpisodeItem()
{
    MovieItem first = movie("e1");
    first.itemType = "Episode";
    first.mediaFileId = "file";
    first.episodeNumber = 1;
    first.resumeTicks = 300 * second;
    MovieItem last = first;
    last.id = "e2";
    last.episodeNumber = 2;
    last.resumeTicks = 200 * second;

    struct Step {
        QString id;
        UserState state;
        UserState row;
        const char *rule;
    };
    const std::vector<Step> steps {
        { "e2", { .favorite = true }, { .played = false, .favorite = false, .resumeTicks = 300 * second },
            "the heart is that of the item the row's button changes" },
        { "e1", { .favorite = true }, { .played = false, .favorite = true, .resumeTicks = 300 * second },
            "which is the first episode" },
        { "e2", { .played = true }, { .played = false, .favorite = true, .resumeTicks = 300 * second },
            "one watched episode neither finishes the file nor moves its position" },
        { "e1", { .resumeTicks = 900 * second }, { .played = false, .favorite = true, .resumeTicks = 900 * second },
            "a position left here outranks the furthest one its source has" },
        { "e2", { .resumeTicks = 600 * second }, { .played = false, .favorite = true, .resumeTicks = 600 * second },
            "the latest position in the file counts, whichever episode it came with" },
        { "e1", { .favorite = false }, { .played = false, .favorite = false, .resumeTicks = 600 * second },
            "a heart is no word on the position" },
        { "e1", { .played = true }, { .played = true, .favorite = false, .resumeTicks = 0 },
            "the file is watched once every episode in it is" },
        { "e2", { .played = false }, { .played = false, .favorite = false, .resumeTicks = 0 },
            "and no longer once one is not" },
    };
    ItemStateLedger ledger;
    const MovieItem saved = ledger.joinEpisodes({ first, last }).front();
    MovieGridModel page(&ledger);
    page.setMovies({ saved });
    for (const Step& step : steps) {
        ledger.publish(step.id, step.state, true);
        MovieItem cached = saved;
        ledger.overlay(cached);
        for (const MovieItem& row : { page.movieAt(0), cached, ledger.joinEpisodes({ first, last }).front() }) {
            require(row.played == step.row.played && row.favorite == step.row.favorite
                    && row.resumeTicks == step.row.resumeTicks,
                step.rule);
        }
    }

    // Next Up drops a file only when nothing in it is left to watch.
    require(!ledger.finished(saved), "a file with an episode left to watch is not finished");
    ledger.publish("e2", { .played = true }, true);
    require(ledger.finished(saved), "one with none left is");
}

// What a source says of an item ends what was kept for that item alone.
void sourceAnswers()
{
    ItemStateLedger ledger;
    ledger.publish("a", { .played = true }, true);
    ledger.publish("b", { .played = true }, true);
    ledger.publish("a", {}, false);
    MovieItem a = movie("a");
    MovieItem b = movie("b");
    require(!ledger.overlay(a) && ledger.overlay(b), "only the item its source answered for takes that state again");
    require(ledger.keptItems() == QStringList { "b" }, "the other still waits for its source");
}

// An answer on its way when a source speaks is older than what it says.
void openRequests()
{
    ItemStateLedger ledger;
    const MovieItem asKnown = movie("film");
    const auto answer = [&](const ItemStateRead& read) {
        MovieItem item = asKnown;
        ledger.overlay(item, &read);
        return item;
    };
    auto before = std::make_unique<ItemStateRead>(&ledger);
    ledger.publish("film", { .played = true, .resumeTicks = 0 }, false);
    const ItemStateRead between(&ledger);
    ledger.publish("film", { .played = false, .resumeTicks = 600 * second }, false);
    ledger.publish("film", { .favorite = true }, false);
    const ItemStateRead after(&ledger);
    for (const ItemStateRead *read : std::initializer_list<const ItemStateRead *> { before.get(), &between }) {
        const MovieItem item = answer(*read);
        require(!item.played && item.resumeTicks == 600 * second && item.favorite,
            "an older answer gets the last its source said of every part");
    }
    require(answer(after) == asKnown, "an answer to a later request stands as it came");
    MovieItem copy = asKnown;
    require(!ledger.overlay(copy) && copy == asKnown && ledger.keptItems().isEmpty(),
        "nothing is kept for the item because of it");

    // The source has the viewer's own change by now; an older answer does not.
    ledger.publish("mark", { .played = true }, true);
    ledger.publish("mark", {}, false);
    MovieItem mark = movie("mark");
    ledger.overlay(mark, before.get());
    require(mark.played, "what the session did stays on answers older than its source's word");
    before.reset();
    require(answer(between).favorite, "an older request still open keeps it");
}

void requestsEnd()
{
    ItemStateLedger ledger;
    auto first = std::make_unique<ItemStateRead>(&ledger);
    auto second = std::make_unique<ItemStateRead>(&ledger);
    ledger.publish("film", { .played = true }, false);
    ledger.publish("mark", { .favorite = true }, true);
    second.reset();
    MovieItem film = movie("film");
    require(ledger.overlay(film, first.get()) && film.played && ledger.finished(film, first.get()),
        "a film watched elsewhere is finished for an older answer");
    require(!ledger.finished(film), "and only there");
    first.reset();
    MovieItem mark = movie("mark");
    ledger.overlay(mark);
    require(mark.favorite && ledger.keptItems() == QStringList { "mark" }, "the end of a request leaves what was kept");
}

void followers()
{
    auto ledger = std::make_unique<ItemStateLedger>();
    MovieGridModel page(ledger.get());
    auto popup = std::make_unique<MovieGridModel>(ledger.get());
    page.setMovies({ movie("film") });
    popup->setMovies({ movie("film") });
    bool shown = false;
    QObject::connect(ledger.get(), &ItemStateLedger::changed, [&] { shown = page.movieAt(0).favorite; });
    QObject::connect(&page, &MovieGridModel::dataChanged, [&] { popup.reset(); });
    ledger->publish("film", { .favorite = true }, true);
    require(shown && !popup, "lists show a change before anyone else hears of it, and one may close another");

    QObject::connect(&page, &MovieGridModel::dataChanged, [&] { ledger.reset(); });
    ledger->publish("film", { .resumeTicks = 600 * second }, true);
    require(!ledger && page.movieAt(0).resumeTicks == 600 * second, "a change may end the session");
}

// An item ID holds only the first eight digits of its account's, so what is
// kept has to remember the rest.
void accounts()
{
    const QString running = QStringLiteral("ab12cd34-0000-4000-8000-000000000001");
    const QString twin = QStringLiteral("ab12cd34-0000-4000-8000-000000000002");
    const QString other = QStringLiteral("ffffffff-0000-4000-8000-000000000001");
    const MovieItem item = movie(SourceHub::scoped(running, "film"));
    const MovieItem elsewhere = movie(SourceHub::scoped(other, "film"));
    ItemStateLedger ledger;
    QString attached = running;
    ledger.setOwnerLookup([&](const QString& id) {
        for (const QString& account : { attached, other })
            if (SourceHub::belongsTo(id, account))
                return account;
        return QString();
    });
    const auto shows = [&](MovieItem copy) { return ledger.overlay(copy); };
    ledger.publish(item.id, { .played = true }, true);
    ledger.publish(elsewhere.id, { .played = true }, true);

    attached = twin;
    require(!shows(item), "an account that shares its digits does not inherit it");
    ledger.forgetAccount(twin);
    attached = running;
    require(shows(item), "nor take it along when it goes");
    ledger.forgetAccount(running);
    require(!shows(item) && shows(elsewhere), "an account that goes takes only its own items with it");

    attached.clear();
    ledger.publish(item.id, { .played = true }, true);
    require(!shows(item), "nothing is kept for an item nobody can be named for");
}

void decodeUnplayedCount()
{
    const auto zero = decodeUserState(QVariantMap { { "unplayedCount", 0 } });
    require(zero && zero->unplayedCount == 0 && !zero->played, "decodeUserState accepts zero unplayedCount");
    const auto five = decodeUserState(QVariantMap { { "played", false }, { "unplayedCount", 5 } });
    require(
        five && five->played == false && five->unplayedCount == 5, "decodeUserState accepts positive unplayedCount");
    for (const QVariant& bad : { QVariant(-1), QVariant(1.5), QVariant(QStringLiteral("3")), QVariant(true) })
        require(!decodeUserState(QVariantMap { { "unplayedCount", bad } }),
            "decodeUserState rejects malformed unplayedCount");
}

void containerUnplayedCounts()
{
    ItemStateLedger ledger;
    // A series with 3 seasons (childCount/recursiveItemCount = 3) and 40 episodes:
    // recursiveItemCount is seasons, never an episode ceiling or fallback count.
    MovieItem series;
    series.id = "s1";
    series.itemType = "Series";
    series.recursiveItemCount = 3;
    series.unplayedCount = 40;

    MovieItem season;
    season.id = "sn1";
    season.itemType = "Season";
    season.seriesId = "s1";
    season.recursiveItemCount = 12;
    season.unplayedCount = 1;

    MovieItem ep1;
    ep1.id = "e1";
    ep1.itemType = "Episode";
    ep1.seriesId = "s1";
    ep1.seasonId = "sn1";

    MovieItem ep2 = ep1;
    ep2.id = "e2";
    ep2.played = true;

    MovieGridModel home(&ledger);
    MovieGridModel seasons(&ledger);
    MovieGridModel episodes(&ledger);
    home.setMovies({ series });
    seasons.setMovies({ season });
    episodes.setMovies({ ep1, ep2 });

    // Playing an episode decrements loaded series (40 -> 39, not clamped to 3) and marks season played at 0.
    ledger.publish("e1", { .played = true }, true);
    require(home.movieAt(0).unplayedCount == 39 && !home.movieAt(0).played,
        "playing an episode decrements a 3-season 40-episode series without clamping to season count");
    require(seasons.movieAt(0).unplayedCount == 0 && seasons.movieAt(0).played, "reaching zero marks a season played");

    // Repeating the same state does not double-decrement.
    ledger.publish("e1", { .played = true }, true);
    require(home.movieAt(0).unplayedCount == 39 && seasons.movieAt(0).unplayedCount == 0,
        "idempotent played publish does not double-adjust counts");

    // Unwatching an episode increments without an upper limit and clears a watched season's tick.
    ledger.publish("e2", { .played = false }, true);
    require(home.movieAt(0).unplayedCount == 40 && !home.movieAt(0).played,
        "unwatching an episode increments series count");
    require(seasons.movieAt(0).unplayedCount == 1 && !seasons.movieAt(0).played,
        "unwatching an episode clears a watched season's tick and increments its count");
    ledger.publish("e1", { .played = false }, true);
    require(home.movieAt(0).unplayedCount == 41, "unplayedCount has no upper clamp against recursiveItemCount");

    // Marking a whole container played sets count to 0; marking it unplayed sets count unknown (-1), never 3.
    ledger.publish("s1", { .played = true }, true);
    require(home.movieAt(0).unplayedCount == 0 && home.movieAt(0).played, "marking series played sets count to 0");
    ledger.publish("e1", { .played = true }, true);
    require(home.movieAt(0).unplayedCount == 0, "unplayedCount clamps at 0");
    ledger.publish("s1", { .played = false }, true);
    require(home.movieAt(0).unplayedCount == -1 && !home.movieAt(0).played,
        "marking a 3-season series unplayed leaves count unknown (-1) until the server answers");

    // Server answer replaces local state and ends the kept word.
    ledger.publish("s1", { .played = false, .unplayedCount = 40 }, false);
    require(home.movieAt(0).unplayedCount == 40 && !home.movieAt(0).played,
        "source answer replaces local count with the server's number");
    MovieItem freshSeries = series;
    freshSeries.unplayedCount = 9;
    ledger.overlay(freshSeries);
    require(freshSeries.unplayedCount == 9, "source answer ends kept local count");

    // Season mark: no season-to-series arithmetic; unwatching a season only clears a watched series's tick.
    ledger.publish("sn1", { .played = true }, true);
    require(seasons.movieAt(0).unplayedCount == 0 && home.movieAt(0).unplayedCount == 40,
        "marking a season played does not perform season-to-series arithmetic");
    ledger.publish("sn1", { .played = false }, true);
    require(seasons.movieAt(0).unplayedCount == -1 && home.movieAt(0).unplayedCount == 40,
        "unwatching a season leaves an already-unwatched series count alone until server refresh");
    ledger.publish("s1", { .played = true }, true);
    ledger.publish("sn1", { .played = false }, true);
    require(!home.movieAt(0).played && home.movieAt(0).unplayedCount == -1,
        "unwatching a season takes away a watched series's tick");

    // Marking a collection itself follows container rules (0 when watched, -1 when unwatched).
    MovieItem collection;
    collection.id = "box1";
    collection.itemType = "BoxSet";
    collection.recursiveItemCount = 5;
    collection.unplayedCount = 2;
    home.setMovies({ collection });
    ledger.publish("box1", { .played = true }, true);
    require(home.movieAt(0).unplayedCount == 0 && home.movieAt(0).played, "marking collection played sets count to 0");
    ledger.publish("box1", { .played = false }, true);
    require(home.movieAt(0).unplayedCount == -1 && !home.movieAt(0).played,
        "marking collection unplayed leaves count unknown until server answers");

    // Unknown count stays unknown on episode played/unplayed, while unwatching clears a watched tick.
    MovieItem unknownSeries;
    unknownSeries.id = "s-unk";
    unknownSeries.itemType = "Series";
    unknownSeries.played = true;
    MovieItem unkEp;
    unkEp.id = "e-unk";
    unkEp.itemType = "Episode";
    unkEp.seriesId = "s-unk";
    unkEp.played = true;
    home.setMovies({ unknownSeries });
    episodes.setMovies({ unkEp });
    ledger.publish("e-unk", { .played = false }, true);
    require(!home.movieAt(0).played && home.movieAt(0).unplayedCount == -1,
        "unwatching an episode clears a watched series's tick while keeping unknown count unknown");
    ledger.publish("e-unk", { .played = true }, true);
    require(!home.movieAt(0).played && home.movieAt(0).unplayedCount == -1,
        "watching an episode leaves an unknown series count unknown");
}

} // namespace

SPOOL_TEST_MAIN("item-state-ledger")
{
    QCoreApplication app(argc, argv);
    singleItem();
    multiEpisodeItem();
    sourceAnswers();
    openRequests();
    requestsEnd();
    followers();
    accounts();
    decodeUnplayedCount();
    containerUnplayedCounts();
    return EXIT_SUCCESS;
}
