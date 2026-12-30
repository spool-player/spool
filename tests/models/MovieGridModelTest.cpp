#include "models/MovieGridModel.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "app/BrowseIndex.h"

#include <QCoreApplication>
#include <QPersistentModelIndex>

#include <algorithm>
#include <optional>

using namespace Spool;
namespace {
using SpoolTests::require;
constexpr qint64 kTicksPerSecond = 10'000'000;

MovieItem movie(int id)
{
    MovieItem item;
    item.id = QString::number(id);
    item.title = QStringLiteral("Movie %1").arg(id);
    item.itemType = QStringLiteral("Movie");
    item.runtimeTicks = 100 * kTicksPerSecond;
    return item;
}

struct Change {
    int first;
    int last;
    QList<int> roles;
};

void sparseModel()
{
    MovieGridModel model { nullptr };
    int resets = 0, counts = 0, inserts = 0;
    QList<Change> changes;
    QObject::connect(&model, &QAbstractItemModel::modelReset, [&] { ++resets; });
    QObject::connect(&model, &MovieGridModel::countChanged, [&] { ++counts; });
    QObject::connect(&model, &QAbstractItemModel::rowsInserted, [&] { ++inserts; });
    QObject::connect(&model, &QAbstractItemModel::dataChanged,
        [&](const QModelIndex& first, const QModelIndex& last, const QList<int>& roles) {
            require(first.model() == &model && last.model() == &model && first.isValid() && last.isValid()
                    && first.row() <= last.row() && last.row() < model.count(),
                "dataChanged always names an ordered, valid model range");
            changes.append({ first.row(), last.row(), roles });
        });
    model.beginSparse(12);
    require(model.isSparse() && model.count() == 12 && model.rowCount() == 12 && model.loadedCount() == 0
            && model.movies().empty() && resets == 1 && counts == 1,
        "sparse allocation creates only placeholders in one reset");
    require(model.rowCount(model.index(0, 0)) == 0, "list model has no children");
    require(!model.data({}, MovieGridModel::ItemRole).isValid() && !model.isLoaded(-1) && !model.isLoaded(12)
            && model.get(-1).id.isEmpty() && model.movieAt(12).id.isEmpty(),
        "invalid indices never expose items");
    const QHash<int, QByteArray> roles { { MovieGridModel::ItemRole, "item" },
        { MovieGridModel::DisplayTitleRole, "displayTitle" },
        { MovieGridModel::DisplaySubtitleRole, "displaySubtitle" }, { MovieGridModel::ProgressRole, "progress" },
        { MovieGridModel::PlayActionLabelRole, "playActionLabel" }, { MovieGridModel::LoadedRole, "loaded" } };
    require(model.roleNames() == roles, "delegate role names are stable");
    const QModelIndex placeholder = model.index(4, 0);
    require(!model.data(placeholder, MovieGridModel::LoadedRole).toBool()
            && model.data(placeholder, MovieGridModel::ItemRole).value<MovieItem>() == MovieItem {}
            && model.data(placeholder, MovieGridModel::DisplayTitleRole).toString().isEmpty()
            && model.data(placeholder, MovieGridModel::DisplaySubtitleRole).toString().isEmpty()
            && model.data(placeholder, MovieGridModel::PlayActionLabelRole).toString().isEmpty()
            && model.data(placeholder, MovieGridModel::ProgressRole).toDouble() == 0.0
            && !model.data(placeholder, Qt::DisplayRole).isValid(),
        "placeholders provide neutral values for every delegate role");

    // Compare every row against a simple dense oracle after each sparse merge
    // and eviction. movies() is packed; its positions must never become rows.
    std::vector<std::optional<MovieItem>> expected(12);
    const auto verify = [&] {
        int slot = 0;
        std::vector<MovieItem> loaded;
        for (int row = 0; row < 12; ++row) {
            const auto& item = expected[static_cast<size_t>(row)];
            require(model.isLoaded(row) == item.has_value()
                    && model.data(model.index(row, 0), MovieGridModel::LoadedRole).toBool() == item.has_value()
                    && model.get(row) == item.value_or(MovieItem {}),
                "sparse lookup agrees with the dense row oracle, including placeholders");
            if (item) {
                require(model.rowOfSlot(slot) == row && model.movies()[static_cast<size_t>(slot)] == *item,
                    "movies positions map back to ascending loaded rows");
                loaded.push_back(*item);
                ++slot;
            }
        }
        require(model.loadedCount() == slot && model.loadedRange(-5, 100) == loaded,
            "loaded range clips boundaries and preserves row order");
        require(model.loadedRange(9, 3).empty() && model.loadedRange(12, 20).empty(),
            "empty or reversed loaded ranges return no items");
    };
    const auto load = [&](int first, int count, int id) {
        std::vector<MovieItem> items;
        for (int offset = 0; offset < count; ++offset) {
            items.push_back(movie(id + offset));
            if (first + offset < 12)
                expected[static_cast<size_t>(first + offset)] = items.back();
        }
        const int previous = changes.size();
        model.setRows(first, items);
        require(changes.size() == previous + 1 && changes.last().first == first
                && changes.last().last == std::min(11, first + count - 1) && changes.last().roles.isEmpty(),
            "page insertion emits precisely its inclusive changed range and all roles");
        verify();
    };
    load(7, 3, 70);
    load(1, 3, 10);
    load(3, 6, 30); // Overlap both pages and fill the hole between them.
    load(11, 3, 110); // Tail is clipped, never extending the listing.
    const QPersistentModelIndex retained(model.index(7, 0));
    const int beforeEviction = changes.size();
    model.unloadRows(3, 7);
    for (int row = 3; row <= 7; ++row)
        expected[static_cast<size_t>(row)].reset();
    verify();
    require(changes.size() == beforeEviction + 1 && changes.last().first == 3 && changes.last().last == 7
            && retained.isValid() && !model.data(retained, MovieGridModel::LoadedRole).toBool(),
        "inclusive eviction preserves persistent rows while returning them to placeholders");
    const int noOpChanges = changes.size();
    model.unloadRows(3, 7);
    model.unloadRows(10, 9);
    model.unloadRows(12, 100);
    model.setRows(-1, { movie(1) });
    model.setRows(12, { movie(1) });
    model.setRows(0, {});
    require(changes.size() == noOpChanges, "invalid and already empty sparse operations emit nothing");
    load(5, 3, 50);
    require(model.loadedRange(4, 6) == std::vector<MovieItem> { movie(50), movie(51) },
        "loadedRange uses rows rather than packed slots");
    model.unloadRows(-100, 100);
    expected.assign(12, std::nullopt);
    verify();
    require(changes.last().first == 0 && changes.last().last == 11 && model.count() == 12 && counts == 1 && resets == 1
            && inserts == 0,
        "clamped eviction releases all items without changing row count or resetting delegates");
    model.beginSparse(12);
    require(resets == 2 && counts == 1 && !retained.isValid(), "same-size sparse reset invalidates old indices");
    model.setMovies({ movie(1), movie(2) });
    require(!model.isSparse() && resets == 3 && counts == 2, "dense replacement retires sparse rows in one reset");
    model.beginSparse(-1);
    require(model.count() == 0 && model.isSparse(), "negative sparse counts clamp to zero");
    model.clear();
    require(!model.isSparse() && model.count() == 0 && counts == 3, "clearing an empty sparse model changes no count");
}

void denseAndMutationSignals()
{
    MovieGridModel model { nullptr };
    int resets = 0, counts = 0;
    QList<Change> changes, inserted;
    QObject::connect(&model, &QAbstractItemModel::modelReset, [&] { ++resets; });
    QObject::connect(&model, &MovieGridModel::countChanged, [&] { ++counts; });
    QObject::connect(&model, &QAbstractItemModel::dataChanged,
        [&](const QModelIndex& first, const QModelIndex& last, const QList<int>& roles) {
            changes.append({ first.row(), last.row(), roles });
        });
    QObject::connect(&model, &QAbstractItemModel::rowsInserted, [&](const QModelIndex& parent, int first, int last) {
        require(!parent.isValid() && model.count() > last, "inserted rows are visible when signalled");
        inserted.append({ first, last, {} });
    });
    auto items = std::vector<MovieItem> { movie(0), movie(1), movie(2), movie(3), movie(4) };
    model.setMovies(items);
    require(inserted.size() == 1 && inserted.last().first == 0 && inserted.last().last == 4 && counts == 1,
        "initial dense rows are inserted as one range");
    model.setMovies(items);
    require(changes.empty() && resets == 0 && counts == 1, "identical refresh leaves delegates untouched");
    items[1].title = "Updated";
    items[2].favorite = true;
    items[4].played = true;
    model.setMovies(items);
    require(changes.size() == 2 && changes[0].first == 1 && changes[0].last == 2 && changes[1].first == 4
            && changes[1].last == 4 && changes[0].roles.isEmpty() && counts == 1 && resets == 0,
        "same-size refresh emits only contiguous changed ranges");
    items.push_back(movie(5));
    model.setMovies(items);
    model.appendMovies({ movie(6), movie(7) });
    model.appendMovies({});
    require(inserted.size() == 3 && inserted[1].first == 5 && inserted[1].last == 5 && inserted[2].first == 6
            && inserted[2].last == 7 && counts == 3 && resets == 0,
        "unchanged prefix and explicit append preserve existing rows");
    model.setMovies({ movie(9) });
    require(resets == 1 && counts == 4 && model.rowOfSlot(0) == 0,
        "replacement with a different size resets the dense model");
    model.setRows(0, { movie(99) });
    model.unloadRows(0, 0);
    require(model.movieAt(0) == movie(9), "sparse-only operations do not mutate a dense listing");

    MovieItem episode = movie(10);
    episode.itemType = "Episode";
    episode.seriesName = "Series";
    episode.title = "Pilot";
    episode.seasonNumber = 1;
    episode.episodeNumber = 2;
    episode.resumeTicks = 25 * kTicksPerSecond;
    model.beginSparse(10);
    model.setRows(7, { episode });
    const QModelIndex row = model.index(7, 0);
    require(model.data(row, MovieGridModel::DisplayTitleRole).toString() == "Series"
            && model.data(row, MovieGridModel::DisplaySubtitleRole).toString() == "S01:E02 · Pilot"
            && model.data(row, MovieGridModel::ProgressRole).toDouble() == 0.25
            && model.data(row, MovieGridModel::PlayActionLabelRole).toString() == "Resume"
            && model.data(row, MovieGridModel::ItemRole).value<MovieItem>() == episode
            && !model.data(row, -1).isValid(),
        "loaded roles expose episode presentation, progress and the original item");
    changes.clear();
    model.applyUserState(episode.id, { .resumeTicks = 50 * kTicksPerSecond });
    require(model.movieAt(7).resumeTicks == 50 * kTicksPerSecond && changes.size() == 1 && changes.last().first == 7
            && changes.last().last == 7
            && changes.last().roles
                == QList<int> { MovieGridModel::ItemRole, MovieGridModel::ProgressRole,
                    MovieGridModel::PlayActionLabelRole },
        "resume mutation signals the sparse row rather than slot zero");
    model.applyUserState(episode.id, { .favorite = true });
    require(model.movieAt(7).favorite && changes.size() == 2 && changes.last().first == 7
            && changes.last().roles == QList<int> { MovieGridModel::ItemRole },
        "favorite changes only the item role at the loaded row");
    model.applyUserState(episode.id, { .played = true });
    require(model.movieAt(7).played && changes.size() == 3 && model.movieAt(7).resumeTicks == 0
            && model.data(row, MovieGridModel::ProgressRole).toDouble() == 0
            && model.data(row, MovieGridModel::PlayActionLabelRole).toString() == "Play",
        "played mutation clears resume presentation");
    model.applyUserState(episode.id, { .played = true });
    model.applyUserState(episode.id, { .favorite = true });
    model.applyUserState(episode.id, { .resumeTicks = 0 });
    model.applyUserState("missing", { .favorite = true });
    model.applyUserState({}, { .played = true });
    require(changes.size() == 3, "no-op and unknown item mutations emit no changes");
    model.applyUserState(episode.id, { .played = false, .favorite = false, .resumeTicks = 25 * kTicksPerSecond });
    require(changes.size() == 4 && !model.movieAt(7).played && !model.movieAt(7).favorite
            && model.movieAt(7).resumeTicks == 25 * kTicksPerSecond,
        "a state with several parts reaches its row in one change");
    require(!model.removeUnresumable() && model.count() == 10, "resume pruning never collapses sparse rows");
    model.appendMovies({ movie(11) });
    require(model.count() == 11 && model.rowOfSlot(1) == 10 && model.isLoaded(10) && !model.isLoaded(9),
        "sparse append adds loaded rows after the placeholder extent");
    model.clear();
    require(model.count() == 0 && model.movies().empty() && !model.isSparse(), "clear releases every loaded item");
}

void indexInvariants(const BrowseIndex& index)
{
    int previous = -1;
    const auto& letters = index.letters();
    for (size_t i = 0; i < letters.size(); ++i) {
        const auto& letter = letters[i];
        const auto span = index.spanForLabel(letter.label);
        const int end = i + 1 < letters.size() ? letters[i + 1].row : index.count();
        require(letter.row >= previous && letter.row >= 0 && letter.row < index.count()
                && index.rowForLabel(letter.label) == letter.row && span == std::pair(letter.row, end),
            "letter starts and half-open spans are ordered, bounded and consistent with lookup");
        for (int row = span.first; row < span.second; ++row)
            require(index.labelAt(row) == letter.label, "every nonempty span maps back to its letter");
        previous = letter.row;
    }
}

void browseIndex()
{
    require(BrowseIndex::labelFor({}) == "#" && BrowseIndex::labelFor("  ") == "#"
            && BrowseIndex::labelFor("  2001") == "#" && BrowseIndex::labelFor("!Film") == "#"
            && BrowseIndex::labelFor(QString::fromUtf8("  Émilie")) == "E"
            && BrowseIndex::labelFor(QString::fromUtf8("Ωμέγα")) == QString::fromUtf8("Ω")
            && BrowseIndex::labelFor(QString::fromUtf8("東京")) == QString::fromUtf8("東"),
        "empty, numeric, punctuation, accented and non-Latin leading buckets are explicit");
    require(BrowseIndex::sortKey(QString::fromUtf8("  ÉMILIE\t Café  ")) == "emilie cafe",
        "sort keys remove accents, fold case and simplify whitespace");
    BrowseIndex index;
    index.reset(-10, false);
    index.observe(0, "Apple");
    require(index.count() == 0 && index.letters().empty() && index.rowForLabel("A") == -1
            && index.spanForLabel("A") == std::pair(0, 0) && index.labelAt(99) == "#",
        "empty listings have no letter rows and a safe fallback label");
    for (bool descending : { false, true }) {
        for (int count : { 1, 3, 1000 }) {
            index.reset(count, descending);
            require(index.letters().empty() && index.labelAt(0).isEmpty(),
                "a listing of which no row is known claims no alphabet");
            index.observe(0, descending ? "Zebra" : "123");
            index.observe(count - 1, "Middle");
            require(!index.exact() && index.descending() == descending && index.letters().size() == 27
                    && index.letters().front().label == (descending ? "Z" : "#"),
                "estimated listings include all buckets in listing order even with zero-width letters");
            indexInvariants(index);
            require(index.labelAt(-1) == index.letters().front().label
                    && index.labelAt(count + 100) == index.letters().back().label,
                "row lookup clamps safely outside either boundary");
        }
        index.reset(30, descending);
        index.setExact({ { "", 5 }, { "#", 2 }, { "A", 3 }, { "B", 0 }, { "C", -1 }, { "E", 4 },
            { QString::fromUtf8("É"), 1 }, { "Z", 10 }, { QString::fromUtf8("Ω"), 10 } });
        require(index.exact() && index.letters().size() == 5, "exact counts merge adjacent accented buckets");
        for (const auto& letter : index.letters())
            require(letter.exact, "matching exact counts retain exact row markers");
        require(index.spanForLabel("E").second - index.spanForLabel("E").first == 5
                && index.spanForLabel("B").first == index.spanForLabel("B").second
                && index.rowForLabel("B") == index.rowForLabel(descending ? "A" : "E"),
            "missing letters jump to the next bucket in listing order with an empty span");
        indexInvariants(index);
        index.setExact({ { "A", 100 }, { "M", 100 }, { "Z", 100 } });
        require(index.letters()[0].row == 0 && index.letters()[1].row == 10 && index.letters()[2].row == 20,
            "stale server counts scale proportionally to the current listing");
        for (const auto& letter : index.letters())
            require(!letter.exact, "scaled counts no longer claim exact positions");
        indexInvariants(index);
        index.reset(1, descending);
        index.setExact({ { "A", 100 }, { "M", 1 }, { "Z", 1 } });
        indexInvariants(index);
        require(index.letters().back().row == 0, "scaled boundaries clamp to the last valid row");
    }
    index.reset(100, false);
    index.observe(99, "Zebra");
    const int initialB = index.rowForLabel("B");
    require(initialB > 0 && initialB < index.rowForLabel("Z"), "unobserved estimates distribute rows across letters");
    index.observe(9, "Apple");
    index.observe(10, "Banana");
    index.observe(0, "123");
    index.observe(99, "Zebra");
    require(index.rowForLabel("B") == 10 && index.labelAt(9) == "A" && index.labelAt(10) == "B",
        "adjacent observed letters pin the exact intervening boundary");
    const auto found = std::find_if(index.letters().begin(), index.letters().end(),
        [](const BrowseIndex::Letter& letter) { return letter.label == "B"; });
    require(found != index.letters().end() && found->exact, "adjacent observations mark their boundary exact");
    indexInvariants(index);
    const auto snapshot = index.letters();
    index.observe(-1, "Zebra");
    index.observe(100, "Apple");
    index.observe(10, "Banana");
    index.observe(50, QString::fromUtf8("東京"));
    for (size_t i = 0; i < snapshot.size(); ++i)
        require(index.letters()[i].row == snapshot[i].row, "invalid, repeated and non-Latin estimates do not drift");
    index.reset(100, true);
    index.observe(9, "Banana");
    index.observe(10, "Apple");
    require(index.rowForLabel("A") == 10 && index.labelAt(9) == "B", "descending observations pin reversed boundaries");
    indexInvariants(index);
    index.setExact({ { "", 5 }, { "A", 0 } });
    require(!index.exact() && index.letters().size() == 27, "empty exact metadata falls back to estimates");
}

QStringList labels(const BrowseIndex& index)
{
    QStringList result;
    for (const auto& letter : index.letters())
        result.push_back(letter.label);
    return result;
}

void otherAlphabets()
{
    const auto text = [](const char *utf8) { return QString::fromUtf8(utf8); };
    BrowseIndex index;
    index.reset(1000, false);
    index.observe(0, "12");
    require(index.letters().empty(), "digits alone are no index");
    index.observe(5, text("Анна"));
    index.observe(60, text("Борис"));
    index.observe(999, text("Ясень"));
    require(labels(index) == QStringList({ "#", text("А"), text("Б"), text("Я") }),
        "a Cyrillic library offers the letters seen, and no Latin ones");
    require(index.rowForLabel(text("Б")) == 60 && index.labelAt(30).isEmpty() && index.labelAt(500).isEmpty()
            && index.labelAt(999) == text("Я"),
        "rows between two letters seen are under neither for sure");
    index.observe(80, text("Борода"));
    require(index.labelAt(70) == text("Б"), "a row between two of one letter is under it");

    index.reset(1000, false);
    index.observe(0, "Apple");
    index.observe(90, "Dune");
    index.observe(300, text("Анна"));
    index.observe(999, text("Ясень"));
    require(index.letters().size() == 29 && index.rowForLabel("Z") < 300 && index.rowForLabel("Z") > 90
            && index.rowForLabel(text("А")) == 300,
        "in a mixed library A to Z share only the rows before the other alphabet");
    index.observe(100, text("Émile"));
    index.observe(95, text("Østers"));
    index.observe(50, text("Ωμέγα"));
    require(
        !labels(index).contains(text("Ω")) && !labels(index).contains(text("Ø")) && index.rowForLabel(text("А")) == 300,
        "one letter among the Latin titles starts no section");

    index.reset(1000, true);
    index.observe(0, text("Ясень"));
    index.observe(700, text("Анна"));
    index.observe(999, "Apple");
    require(labels(index).mid(0, 3) == QStringList({ text("Я"), text("А"), "Z" }) && index.rowForLabel("Z") > 700,
        "descending, the other alphabet comes first");

    index.reset(1000, false);
    index.observe(0, text("七人の侍"));
    index.observe(999, text("龍"));
    require(index.letters().empty() && index.labelAt(500).isEmpty(), "titles in Han characters have no letter bar");
}
} // namespace

SPOOL_TEST_MAIN("movie-grid-model")
{
    QCoreApplication application(argc, argv);
    sparseModel();
    denseAndMutationSignals();
    browseIndex();
    otherAlphabets();
    return 0;
}
