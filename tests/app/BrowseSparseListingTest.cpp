#include "app/BrowseSessionController.h"
#include "provider/ItemStateLedger.h"

#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"

#include <QCoreApplication>
#include <QDebug>
#include <QEventLoop>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <limits>
#include <random>
#include <set>

using Spool::BrowseIndexEntry;
using Spool::BrowseSessionController;
using Spool::LibraryItem;
using Spool::MovieItem;
using Spool::PagedMovieItems;

namespace {

using SpoolTests::require;

constexpr int kRows = 2500;
constexpr int kBlock = 100;

// A name-sorted library skewed like a real one (lots of S, no Q or X), with
// plain ASCII titles so the expected order is just a case-insensitive sort.
std::vector<QString> libraryTitles(bool descending)
{
    std::mt19937 random(7);
    const QString common = QStringLiteral("aabbccddeeffgghhiijkllmmmnoopprrsssssstttuvwwyz0");
    std::vector<QString> titles;
    for (int i = 0; i < kRows; ++i) {
        QString title(1, common.at(static_cast<qsizetype>(random() % common.size())).toUpper());
        for (int length = 3 + static_cast<int>(random() % 8); length > 0; --length)
            title.append(QChar(u'a' + static_cast<char16_t>(random() % 26)));
        titles.push_back(title + QString::number(i));
    }
    std::sort(titles.begin(), titles.end(),
        [](const QString& a, const QString& b) { return a.compare(b, Qt::CaseInsensitive) < 0; });
    if (descending)
        std::reverse(titles.begin(), titles.end());
    return titles;
}

// Where a file browser lands for typed text: the first title starting with
// it, or failing that the first one past it in listing order.
int expectedRow(const std::vector<QString>& titles, const QString& prefix, bool descending)
{
    for (int row = 0; row < static_cast<int>(titles.size()); ++row) {
        const QString key = titles[static_cast<size_t>(row)].toLower();
        if (descending ? (key < prefix || key.startsWith(prefix)) : key >= prefix)
            return row;
    }
    return static_cast<int>(titles.size()) - 1;
}

MovieItem titleItem(const QString& title, int row)
{
    MovieItem item;
    item.id = QStringLiteral("id%1").arg(row);
    item.title = title;
    item.itemType = QStringLiteral("Movie");
    return item;
}

PagedMovieItems serverPage(const std::vector<QString>& titles, int start)
{
    PagedMovieItems page;
    page.startIndex = start;
    page.limit = kBlock;
    page.totalRecordCount = static_cast<int>(titles.size());
    page.seekable = true;
    const int end = std::min(page.totalRecordCount, start + kBlock);
    for (int row = start; row < end; ++row)
        page.items.push_back(titleItem(titles[static_cast<size_t>(row)], row));
    page.exhausted = end >= page.totalRecordCount;
    if (!page.exhausted)
        page.nextCursor = QString::number(end);
    return page;
}

// Stands in for AppController: block requests are answered later, the way
// a network fetch would be, never from inside the signal.
struct FakeServer {
    BrowseSessionController& session;
    std::vector<QString> titles;
    std::deque<int> requests;
    int served = 0;

    FakeServer(BrowseSessionController& browse, std::vector<QString> rows)
        : session(browse)
        , titles(std::move(rows))
    {
        QObject::connect(&session, &BrowseSessionController::blockRequested, &session,
            [this](int start) { requests.push_back(start); });
    }
    // Wait for the actual debounce/retry signal, not elapsed polling time.
    // Let the event loop dispatch a due controller timer even after a host stall.
    void awaitRequest()
    {
        if (!requests.empty())
            return;
        QEventLoop loop;
        QObject::connect(&session, &BrowseSessionController::blockRequested, &loop, &QEventLoop::quit);
        QTimer::singleShot(std::chrono::seconds(5), Qt::PreciseTimer, &loop, &QEventLoop::quit);
        loop.exec();
        require(!requests.empty(), "expected a sparse block request");
    }

    void deliverAll()
    {
        while (!requests.empty()) {
            const int start = requests.front();
            requests.pop_front();
            ++served;
            session.applyBlock(start, serverPage(titles, start), session.cacheKey());
        }
    }

    bool rangeLoaded(int first, int last) const
    {
        // Checking only the endpoints misses a hole in a multi-block viewport.
        for (int row = first; row <= last; row = (row / kBlock + 1) * kBlock) {
            if (!session.items()->isLoaded(row))
                return false;
        }
        return true;
    }

    void loadViewport(int first, int last)
    {
        session.prefetchVisibleRange(first, last);
        if (!rangeLoaded(first, last))
            awaitRequest();
        deliverAll();
        require(rangeLoaded(first, last), "the viewport is always loaded after its blocks arrive");
    }
};

void openLibrary(BrowseSessionController& session, const std::vector<QString>& titles, bool descending)
{
    LibraryItem library;
    library.id = descending ? QStringLiteral("lib-desc") : QStringLiteral("lib");
    library.name = QStringLiteral("Movies");
    library.collectionType = QStringLiteral("movies");
    session.enterLibrary(library, QStringLiteral("test-sparse"),
        { { QStringLiteral("sortBy"), QStringLiteral("SortName") },
            { QStringLiteral("sortOrder"), descending ? QStringLiteral("Descending") : QStringLiteral("Ascending") } });
    session.setPage(serverPage(titles, 0), QStringLiteral("cache:") + library.id, false);
}

// Types `prefix` and runs the seek to completion; the row it settled on.
int seek(FakeServer& server, const QString& prefix, int *fetches)
{
    int settledRow = -1;
    const auto connection
        = QObject::connect(&server.session, &BrowseSessionController::seekMoved, [&settledRow](int row, bool settled) {
              if (settled)
                  settledRow = row;
          });
    const int before = server.served;
    require(server.session.seekPrefix(prefix), "name-sorted sparse listing seeks");
    if (server.session.seeking()) {
        server.awaitRequest();
        server.deliverAll();
    }
    QObject::disconnect(connection);
    require(!server.session.seeking(), "seek settles");
    *fetches = server.served - before;
    return settledRow;
}

std::vector<BrowseIndexEntry> serverIndex(const std::vector<QString>& ascending)
{
    std::vector<BrowseIndexEntry> entries;
    for (const QString& title : ascending) {
        const QString label = title.at(0).isLetter() ? title.left(1).toUpper() : QStringLiteral("#");
        if (entries.empty() || entries.back().label != label)
            entries.push_back({ label, 0 });
        ++entries.back().count;
    }
    return entries;
}

} // namespace

SPOOL_TEST_MAIN("browse-sparse-listing")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir settingsDir;
    require(settingsDir.isValid(), "temporary settings directory");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());
    QSettings().clear();
    const QStringList prefixes { QStringLiteral("m"), QStringLiteral("ma"), QStringLiteral("st"), QStringLiteral("z"),
        QStringLiteral("a"), QStringLiteral("q"), QStringLiteral("wzz") };

    {
        Spool::MovieGridModel model { nullptr };
        const int count = std::numeric_limits<int>::max();
        model.beginSparse(count);
        model.setRows(count - 1, { titleItem(QStringLiteral("last"), 1), titleItem(QStringLiteral("extra"), 2) });
        require(model.loadedCount() == 1 && model.rowOfSlot(0) == count - 1,
            "a page spanning the largest sparse row number is clipped without overflow");
    }

    {
        Spool::ItemStateLedger ledger;
        BrowseSessionController session(&ledger, nullptr);
        const auto titles = libraryTitles(false);
        openLibrary(session, titles, false);
        auto first = serverPage(titles, 0);
        first.items.resize(3);
        first.nextCursor = "opaque";
        session.setPage(first, session.cacheKey(), false);
        require(!session.sparse() && session.rowCount() == 3 && session.hasMore() && session.nextCursor() == "opaque",
            "a short opening window uses its cursor even when a source claims positions");
        session.setPage(serverPage(titles, 3), session.cacheKey(), true);
        require(session.itemAt(2).title == titles[2] && session.itemAt(3).title == titles[3],
            "continuation leaves each title in its original place");

        openLibrary(session, titles, false);
        auto filtered = serverPage(titles, kBlock);
        filtered.items.resize(2);
        filtered.seekable = false;
        filtered.nextCursor = "filtered";
        session.applyBlock(kBlock, filtered, session.cacheKey());
        require(!session.sparse() && session.hasMore() && session.rowCount() == kBlock + 2
                && session.nextCursor() == "filtered" && session.itemAt(kBlock).title == titles[kBlock],
            "a later block losing positions continues from the contiguous titles");
        session.applyBlock(2 * kBlock, serverPage(titles, 2 * kBlock), session.cacheKey());
        require(session.rowCount() == kBlock + 2, "a late jump cannot overwrite the cursor listing");
    }

    {
        Spool::ItemStateLedger ledger;
        BrowseSessionController session(&ledger, nullptr);
        session.setLoadedRowBudget(400);
        FakeServer server(session, libraryTitles(false));
        openLibrary(session, server.titles, false);
        server.loadViewport(1300, 1340);
        require(session.items()->isLoaded(0), "eviction keeps the first block");
        server.titles.pop_back();
        session.applyBlock(1300, serverPage(server.titles, 1300), session.cacheKey());
        int refreshes = 0;
        QObject::connect(&session, &BrowseSessionController::refreshRequested, [&] { ++refreshes; });
        auto shortPage = serverPage(server.titles, 1400);
        shortPage.items.resize(2);
        shortPage.seekable = false;
        session.applyBlock(1400, shortPage, session.cacheKey());
        require(refreshes == 1 && session.itemAt(1300).title == server.titles[1300],
            "a missing prefix refreshes from the beginning with visible titles still in place");
        session.setPage(serverPage(server.titles, 0), session.cacheKey(), false);
        require(session.items()->isLoaded(0) && session.itemAt(1300).title == server.titles[1300],
            "a refreshed opening page leaves the viewer's rows in place");
    }

    {
        Spool::ItemStateLedger ledger;
        BrowseSessionController session(&ledger, nullptr);
        auto titles = libraryTitles(false);
        titles.resize(1000);
        openLibrary(session, titles, false);
        auto first = serverPage(titles, 0);
        first.items.resize(50);
        first.limit = 50;
        first.nextCursor = "50";
        session.setPage(first, session.cacheKey(), false);
        QList<int> requests;
        QObject::connect(&session, &BrowseSessionController::blockRequested, [&](int row) { requests.append(row); });
        session.prefetchVisibleRange(950, 999);
        titles.resize(950);
        auto empty = serverPage(titles, 950);
        empty.limit = 50;
        session.applyBlock(950, empty, session.cacheKey());
        require(session.rowCount() == 950 && session.totalCount() == 950, "an empty old tail shrinks the listing");
        require(SpoolTests::waitForEvent([&] { return requests.contains(900); }),
            "the last surviving title is fetched at the new end");
    }

    // A seekable first page with more rows behind it holds only that page.
    {
        Spool::ItemStateLedger sessionLedger;
        BrowseSessionController session(&sessionLedger, nullptr);
        int indexRequests = 0;
        QObject::connect(&session, &BrowseSessionController::indexRequested, [&indexRequests] { ++indexRequests; });
        const auto titles = libraryTitles(false);
        FakeServer server(session, titles);
        openLibrary(session, titles, false);
        require(session.sparse(), "seekable listing is sparse");
        require(session.items()->count() == kRows, "every row is present");
        require(session.items()->loadedCount() == kBlock, "only the first block is held");
        require(!session.hasMore(), "nothing is paged sequentially");
        require(indexRequests == 1, "a name-sorted listing asks for its index");
        // Without the server's counts the far end becomes an anchor.
        session.setExactIndex({}, session.cacheKey());
        require(server.requests.size() == 1 && server.requests.back() == (kRows - 1) / kBlock * kBlock,
            "the last block is fetched as an anchor");
        server.deliverAll();

        // Jumping deep asks for the rows on screen first.
        session.prefetchVisibleRange(1210, 1245);
        server.awaitRequest();
        require(!server.requests.empty() && server.requests.front() == 1200, "viewport block requested first");
        server.deliverAll();
        require(session.items()->movieAt(1222).title == titles[1222], "block lands on its own rows");
        require(!session.items()->isLoaded(700), "rows far from the viewport stay unloaded");

        session.items()->applyUserState(QStringLiteral("id1222"), { .favorite = true });
        require(session.items()->movieAt(1222).favorite, "sparse rows take user state updates");

        // Scrolling through the library keeps memory to the budget.
        session.setLoadedRowBudget(400);
        for (int first = 300; first < kRows - 40; first += 230) {
            server.loadViewport(first, first + 35);
            require(session.items()->loadedCount() <= 400 + 2 * kBlock, "loaded rows stay near the budget");
        }
        require(session.items()->isLoaded(0), "the opening block is kept for the warm cache");

        // Typing still finds the first matching title by estimate.
        for (const QString& prefix : prefixes) {
            int fetches = 0;
            const int row = seek(server, prefix, &fetches);
            require(row == expectedRow(titles, prefix, false), "estimated seek lands on the first match");
            require(fetches <= 6, "estimated seek loads only a few blocks");
        }

        // Once every row has been seen the estimates are the truth.
        session.setLoadedRowBudget(kRows);
        for (int first = 0; first < kRows; first += kBlock * 3)
            server.loadViewport(first, std::min(kRows - 1, first + kBlock * 3 - 1));
        require(session.items()->loadedCount() == kRows, "every block contributes to the learned alphabet");
        for (const QVariant& value : session.alphabet()) {
            const QVariantMap letter = value.toMap();
            const QString label = letter.value(QStringLiteral("label")).toString();
            const int expected
                = expectedRow(titles, label == QLatin1String("#") ? QStringLiteral("0") : label.toLower(), false);
            require(letter.value(QStringLiteral("row")).toInt() == expected, "learnt letter starts match the listing");
        }
    }

    // A jump the view has left gives up its fetches, so the next jump is not
    // queued behind rows nobody is looking at any more.
    {
        Spool::ItemStateLedger sessionLedger;
        BrowseSessionController session(&sessionLedger, nullptr);
        const auto titles = libraryTitles(false);
        FakeServer server(session, titles);
        openLibrary(session, titles, false);
        std::set<int> abandoned;
        QObject::connect(
            &session, &BrowseSessionController::blockAbandoned, [&abandoned](int start) { abandoned.insert(start); });
        session.prefetchVisibleRange(1210, 1245);
        server.awaitRequest();
        const std::deque<int> left = std::exchange(server.requests, {});
        require(left.size() == 3, "a jump fills every fetch slot");
        session.prefetchVisibleRange(2210, 2245);
        require(abandoned == std::set<int>(left.begin(), left.end()), "every fetch for the old jump is given up");
        server.awaitRequest();
        require(!server.requests.empty() && server.requests.front() == 2200, "the new viewport is fetched at once");
        // The given-up fetches report back as failures, as cancelled ones do.
        for (const int start : left)
            session.blockFailed(start);
        server.deliverAll();
        require(session.items()->isLoaded(2222), "the new viewport loads");
        require(!session.items()->isLoaded(1222), "the abandoned rows were never applied");
    }

    // A block on screen that fails is asked for again without the view moving.
    {
        Spool::ItemStateLedger sessionLedger;
        BrowseSessionController session(&sessionLedger, nullptr);
        const auto titles = libraryTitles(false);
        FakeServer server(session, titles);
        openLibrary(session, titles, false);
        session.prefetchVisibleRange(1210, 1245);
        server.awaitRequest();
        for (const int start : std::exchange(server.requests, {}))
            session.blockFailed(start);
        server.awaitRequest();
        require(!server.requests.empty() && server.requests.front() == 1200,
            "the failed block on screen is fetched again first");
        server.deliverAll();
        require(session.items()->isLoaded(1222), "the retried block fills the screen");
    }

    // Cancelling retries or beginning a refresh stops queued sparse block and index retries.
    {
        Spool::ItemStateLedger sessionLedger;
        BrowseSessionController session(&sessionLedger, nullptr);
        int indexRequests = 0;
        QObject::connect(&session, &BrowseSessionController::indexRequested, [&indexRequests] { ++indexRequests; });
        const auto titles = libraryTitles(false);
        FakeServer server(session, titles);
        openLibrary(session, titles, false);
        indexRequests = 0;
        session.prefetchVisibleRange(1210, 1245);
        server.awaitRequest();
        for (const int start : std::exchange(server.requests, {}))
            session.blockFailed(start);
        session.indexFailed(session.cacheKey());
        session.cancelPendingRetries();
        QEventLoop loop;
        QTimer::singleShot(1200, &loop, &QEventLoop::quit);
        loop.exec();
        require(server.requests.empty() && indexRequests == 0,
            "cancelled block and index retries do not fire after leaving the grid or starting playback");
    }

    // Once any row may have changed, a refresh reaches those further down too:
    // at once what is on screen, the rest when it is shown again.
    {
        Spool::ItemStateLedger sessionLedger;
        BrowseSessionController session(&sessionLedger, nullptr);
        const auto titles = libraryTitles(false);
        FakeServer server(session, titles);
        openLibrary(session, titles, false);
        server.loadViewport(1210, 1245);
        server.loadViewport(610, 645);
        server.titles[1222] += QStringLiteral(" renamed");
        server.titles[622] += QStringLiteral(" renamed");
        const auto refresh = [&] {
            session.beginRefresh();
            session.setPage(serverPage(server.titles, 0), session.cacheKey(), false);
        };
        session.noteContentChanged();
        refresh();
        require(server.requests.empty(), "a change to one item fetches the first page only");
        session.noteContentChanged(BrowseSessionController::Outdated::All);
        refresh();
        require(!server.requests.empty() && server.requests.front() == 600 && session.items()->isLoaded(622),
            "the rows on screen stay until they are fetched again");
        server.deliverAll();
        require(session.items()->movieAt(622).title == server.titles[622]
                && session.items()->movieAt(1222).title == titles[1222],
            "and then show what changed, before rows nobody looks at");
        session.prefetchVisibleRange(1210, 1245);
        server.awaitRequest();
        server.deliverAll();
        require(session.items()->movieAt(1222).title == server.titles[1222], "which follow once they are on screen");
        session.prefetchVisibleRange(2210, 2245);
        server.awaitRequest();
        const int older = server.requests.front();
        server.requests.pop_front();
        require(older == 2200, "the rows on screen are asked for first");
        server.deliverAll();
        const auto titlesThen = server.titles;
        server.titles[2222] += QStringLiteral(" renamed");
        session.noteContentChanged(BrowseSessionController::Outdated::All);
        refresh();
        server.deliverAll();
        session.applyBlock(older, serverPage(titlesThen, older), session.cacheKey());
        server.deliverAll();
        require(session.items()->movieAt(2222).title == server.titles[2222],
            "rows that were on their way are fetched again as well");
    }

    // A refresh leaves alone what is on its way. The rows on screen get what
    // they lack whether its own page arrives or not.
    {
        Spool::ItemStateLedger sessionLedger;
        BrowseSessionController session(&sessionLedger, nullptr);
        const auto titles = libraryTitles(false);
        FakeServer server(session, titles);
        openLibrary(session, titles, false);
        session.prefetchVisibleRange(610, 645);
        server.awaitRequest();
        const auto underway = server.requests;
        session.beginRefresh();
        session.setPage(serverPage(titles, 0), session.cacheKey(), false);
        require(server.requests == underway, "a refresh does not ask again for rows on their way");
        server.deliverAll();
        require(server.rangeLoaded(610, 645), "rows on screen that were on their way arrive after a refresh");
        server.titles[622] += QStringLiteral(" renamed");
        session.noteContentChanged(BrowseSessionController::Outdated::All);
        session.beginRefresh();
        session.failLoad(QStringLiteral("Offline"));
        server.deliverAll();
        require(session.items()->movieAt(622).title == server.titles[622],
            "rows on screen are fetched again even when the first page fails");
    }

    // The server's counts place every letter, ascending or descending.
    for (const bool descending : { false, true }) {
        Spool::ItemStateLedger sessionLedger;
        BrowseSessionController session(&sessionLedger, nullptr);
        const auto titles = libraryTitles(descending);
        FakeServer server(session, titles);
        openLibrary(session, titles, descending);
        session.setExactIndex(serverIndex(libraryTitles(false)), session.cacheKey());
        require(server.requests.empty(), "an exact index needs no anchor block");
        for (const QVariant& value : session.alphabet()) {
            const QVariantMap letter = value.toMap();
            const int row = letter.value(QStringLiteral("row")).toInt();
            const QString label = letter.value(QStringLiteral("label")).toString();
            require(titles[static_cast<size_t>(row)].left(1).toUpper() == label
                    || (label == QLatin1String("#") && !titles[static_cast<size_t>(row)].at(0).isLetter()),
                "an exact letter starts on its first title");
            require(row == 0 || titles[static_cast<size_t>(row - 1)].left(1).toUpper() != label,
                "an exact letter starts no later than its first title");
        }
        for (const QString& prefix : prefixes) {
            int fetches = 0;
            const int row = seek(server, prefix, &fetches);
            require(row == expectedRow(titles, prefix, descending), "seek lands on the first match");
            require(fetches <= (prefix.size() == 1 ? 1 : 5), "an exact index seeks a letter in one fetch");
        }
        require(session.labelAt(1777) == titles[1777].left(1).toUpper() || !titles[1777].at(0).isLetter(),
            "an unloaded row is labelled by the exact index");
    }

    // A listing without positions keeps paging from the top.
    {
        Spool::ItemStateLedger sessionLedger;
        BrowseSessionController session(&sessionLedger, nullptr);
        const auto titles = libraryTitles(false);
        openLibrary(session, titles, false);
        PagedMovieItems page = serverPage(titles, 0);
        page.seekable = false;
        session.setPage(page, session.cacheKey(), false);
        require(!session.sparse(), "an unseekable listing stays dense");
        require(session.hasMore(), "an unseekable listing pages sequentially");
        require(!session.seekPrefix(QStringLiteral("m")), "a partial dense listing leaves typing to the page");
    }
    return 0;
}
