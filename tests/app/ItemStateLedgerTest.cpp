#include "app/ItemStateLedger.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "models/MovieGridModel.h"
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

    ledger.setAccountHidden(running, true);
    require(!shows(item) && shows(elsewhere) && ledger.keptItems() == QStringList { elsewhere.id },
        "a hidden account shows nothing, and hides nobody else's");
    ledger.publish(item.id, {}, false);
    ledger.setAccountHidden(running, false);
    require(shows(item), "it finds everything as it was when it returns");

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
    return EXIT_SUCCESS;
}
