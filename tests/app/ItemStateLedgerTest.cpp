#include "app/ItemStateLedger.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "models/MovieGridModel.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>

#include <memory>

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
    ledger.clear();
    ledger.publish(item.id, { .favorite = true }, true);
    item = fromSource;
    require(!ledger.overlay(item) && item.favorite && item.resumeTicks == fromSource.resumeTicks,
        "a favourite is kept too, and says nothing about playback");
}

// One file holding two episodes is one row that covers both IDs.
void multiEpisodeItem()
{
    ItemStateLedger ledger;
    MovieItem fromSource = movie("e1");
    fromSource.coveredItemIds = { "e1", "e2" };
    fromSource.resumeTicks = 300 * second;

    ledger.publish("e2", { .played = true }, true);
    MovieItem item = fromSource;
    require(ledger.overlay(item) && !item.played && item.playedCoveredItemIds == QStringList { "e2" }
            && item.resumeTicks == 300 * second,
        "one watched episode neither finishes the file nor moves its position");

    ledger.publish("e1", { .resumeTicks = 900 * second }, true);
    item = fromSource;
    require(ledger.overlay(item) && item.resumeTicks == 900 * second, "the file resumes from the furthest position");

    ledger.publish("e1", { .played = true }, true);
    item = fromSource;
    require(ledger.overlay(item) && item.played && item.resumeTicks == 0,
        "the file is watched once every episode in it is");

    ledger.clear();
    ledger.publish("e2", { .favorite = true }, true);
    item = fromSource;
    require(!ledger.overlay(item) && item.favorite && item.resumeTicks == 300 * second,
        "a favourite episode makes its file one, and leaves the position alone");
}

void release()
{
    ItemStateLedger ledger;
    ledger.publish("a", { .played = true }, true);
    ledger.publish("b", { .played = true }, true);
    ledger.release([](const QString& id) { return id == "a"; });
    MovieItem a = movie("a");
    MovieItem b = movie("b");
    require(!ledger.overlay(a) && ledger.overlay(b), "only the released item takes the source's state again");
    ledger.clear();
    require(!ledger.overlay(b), "clearing releases everything");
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

// An item ID holds only the first eight digits of its account's.
void forgetAccount()
{
    const QString running = QStringLiteral("ab12cd34-0000-4000-8000-000000000001");
    const QString earlier = QStringLiteral("ab12cd34-0000-4000-8000-000000000002");
    const QString other = QStringLiteral("ffffffff-0000-4000-8000-000000000001");
    MovieItem item = movie(SourceHub::scoped(running, "film"));
    MovieItem elsewhere = movie(SourceHub::scoped(other, "film"));
    ItemStateLedger ledger;
    ledger.publish(item.id, { .played = true }, true);
    ledger.publish(elsewhere.id, { .played = true }, true);

    QString attached = running;
    ledger.setAccountLookup(
        [&](const QString& id) { return SourceHub::belongsTo(id, attached) ? attached : QString(); });
    ledger.forgetAccount(earlier);
    require(
        ledger.overlay(item), "removing an earlier sign-in leaves the running account that shares its digits alone");
    ledger.forgetAccount(running);
    require(!ledger.overlay(item) && ledger.overlay(elsewhere), "an account takes only its own items with it");

    ledger.publish(item.id, { .played = true }, true);
    attached.clear();
    ledger.forgetAccount(running);
    require(!ledger.overlay(item), "an account whose source has stopped is forgotten too");
}

} // namespace

SPOOL_TEST_MAIN("item-state-ledger")
{
    QCoreApplication app(argc, argv);
    singleItem();
    multiEpisodeItem();
    release();
    followers();
    forgetAccount();
    return EXIT_SUCCESS;
}
