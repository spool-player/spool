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
    MovieItem series;
    series.id = "s1";
    series.itemType = "Series";
    series.recursiveItemCount = 12;
    series.unplayedCount = 2;

    MovieItem season;
    season.id = "sn1";
    season.itemType = "Season";
    season.seriesId = "s1";
    season.recursiveItemCount = 6;
    season.unplayedCount = 1;

    MovieItem collection;
    collection.id = "box1";
    collection.itemType = "BoxSet";
    collection.recursiveItemCount = 12;
    collection.unplayedCount = 2;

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
    MovieGridModel boxContents(&ledger);
    boxContents.setContainerId("box1");
    home.setMovies({ series, collection });
    seasons.setMovies({ season });
    episodes.setMovies({ ep1, ep2 });
    boxContents.setMovies({ series });

    // Playing an episode decrements loaded series, season and collection; reaching 0 marks season played.
    ledger.publish("e1", { .played = true }, true);
    require(home.movieAt(0).unplayedCount == 1 && !home.movieAt(0).played,
        "playing an episode decrements loaded series count");
    require(seasons.movieAt(0).unplayedCount == 0 && seasons.movieAt(0).played,
        "reaching zero marks a countable season played");
    require(home.movieAt(1).unplayedCount == 1 && !home.movieAt(1).played,
        "playing an episode decrements a loaded collection holding its series");

    // Repeating the same state does not double-decrement.
    ledger.publish("e1", { .played = true }, true);
    require(home.movieAt(0).unplayedCount == 1 && seasons.movieAt(0).unplayedCount == 0,
        "idempotent played publish does not double-adjust counts");

    // Unwatching an episode immediately unwatches loaded series, season and collection and increments counts.
    ledger.publish("e2", { .played = false }, true);
    require(
        home.movieAt(0).unplayedCount == 2 && !home.movieAt(0).played, "unwatching an episode increments series count");
    require(seasons.movieAt(0).unplayedCount == 1 && !seasons.movieAt(0).played,
        "unwatching an episode clears a watched season's tick and increments its count");
    require(home.movieAt(1).unplayedCount == 2 && !home.movieAt(1).played,
        "unwatching an episode increments its loaded collection's count");

    // Marking a whole series played sets count to 0; marking it unplayed restores recursiveItemCount.
    ledger.publish("s1", { .played = true }, true);
    require(home.movieAt(0).unplayedCount == 0 && home.movieAt(0).played, "marking series played sets count to 0");
    ledger.publish("s1", { .played = false }, true);
    require(home.movieAt(0).unplayedCount == 12 && !home.movieAt(0).played,
        "marking series unplayed sets count to recursiveItemCount");
    // Clamping at recursiveItemCount and at 0.
    ledger.publish("e1", { .played = false }, true);
    require(home.movieAt(0).unplayedCount == 12, "unplayedCount clamps at recursiveItemCount");
    ledger.publish("s1", { .played = true }, true);
    ledger.publish("e1", { .played = true }, true);
    require(home.movieAt(0).unplayedCount == 0, "unplayedCount clamps at 0");

    // Server answer replaces local estimate and clears the kept word.
    ledger.publish("s1", { .played = false, .unplayedCount = 4 }, false);
    require(
        home.movieAt(0).unplayedCount == 4 && !home.movieAt(0).played, "source answer replaces local count estimate");
    MovieItem freshSeries = series;
    freshSeries.unplayedCount = 9;
    ledger.overlay(freshSeries);
    require(freshSeries.unplayedCount == 9, "source answer ends kept local count");

    // Marking a season unplayed unwatches its series and adds the season's watched episodes.
    ledger.publish("sn1", { .played = true }, true);
    require(seasons.movieAt(0).unplayedCount == 0 && home.movieAt(0).unplayedCount == 3,
        "marking a season played subtracts its remaining episodes from its series");
    ledger.publish("sn1", { .played = false }, true);
    require(seasons.movieAt(0).unplayedCount == 6 && home.movieAt(0).unplayedCount == 9 && !home.movieAt(0).played,
        "marking a season unplayed restores its count and adds to its series");

    // Unknown count stays unknown on episode played/unplayed, while unwatching clears a watched tick.
    MovieItem unknownSeries;
    unknownSeries.id = "s-unk";
    unknownSeries.itemType = "Series";
    unknownSeries.recursiveItemCount = 8;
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
    // Marking a container with unknown total unplayed keeps its count unknown.
    MovieItem noTotal;
    noTotal.id = "s-empty";
    noTotal.itemType = "Series";
    noTotal.played = true;
    home.setMovies({ noTotal });
    ledger.publish("s-empty", { .played = false }, true);
    require(home.movieAt(0).unplayedCount == -1 && !home.movieAt(0).played,
        "marking a container without childCount unplayed leaves unplayedCount unknown");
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
