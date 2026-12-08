#include "player/PlayQueueController.h"
#include "cache/DatabaseManager.h"
#include "provider/PlaybackSource.h"

#include <QCoroFuture>

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPromise>
#include <QTemporaryDir>
#include <QThread>

#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

using namespace Spool;

namespace {

using SpoolTests::require;

MovieItem item(QString id, QString title, QString playlistItemId = {})
{
    MovieItem movie;
    movie.id = std::move(id);
    movie.title = std::move(title);
    movie.itemType = QStringLiteral("Episode");
    movie.playlistItemId = std::move(playlistItemId);
    return movie;
}

QString idAt(const PlayQueueController& queue, int index)
{
    return queue.get(index).value(QStringLiteral("movieId")).toString();
}

void testPersistence()
{
    QTemporaryDir directory;
    require(directory.isValid(), "queue persistence has isolated durable storage");
    const QString databasePath = directory.filePath(QStringLiteral("cache.sqlite"));
    const QString key = QStringLiteral("playback/localQueue");
    const std::vector<MovieItem> entries {
        item(QStringLiteral("0123abcd:a"), QStringLiteral("A"), QStringLiteral("entry-a")),
        item(QStringLiteral("89abcdef:b"), QStringLiteral("B"), QStringLiteral("entry-b")),
        item(QStringLiteral("0123abcd:a"), QStringLiteral("Duplicate A"), QStringLiteral("duplicate-a")),
        item(QStringLiteral("0123abcd:c"), QStringLiteral("C")),
    };
    const auto resolve = [entries](QStringList ids) -> QCoro::Task<PlayQueueController::ResolvedItems> {
        std::vector<MovieItem> found;
        for (const MovieItem& entry : entries) {
            if (ids.contains(entry.id))
                found.push_back(entry);
        }
        co_return PlayQueueController::ResolvedItems { std::move(found), false };
    };
    QString saved;
    int savedIndex = -1;
    std::vector<PlaybackQueueItem> savedOrder;
    {
        DatabaseManager database;
        require(database.initialize(databasePath), "queue state database initializes");
        require(QCoro::waitFor(database.loadSettingAsync(key)).isEmpty(), "new queue state starts empty");
        PlayQueueController queue;
        queue.setPersistenceDatabase(&database);
        require(queue.playNow(entries, 2, true), "persistent queue accepts duplicate occurrences");
        queue.setShuffled(true);
        require(queue.next(), "shuffled queue advances before saving");
        queue.setRepeatMode(QStringLiteral("RepeatAll"));
        require(QCoro::waitFor(database.loadSettingAsync(key)).isEmpty(), "queue mutations are debounced");
        QElapsedTimer timeout;
        timeout.start();
        do {
            saved = QCoro::waitFor(database.loadSettingAsync(key));
            QCoreApplication::processEvents();
        } while (saved.isEmpty() && timeout.elapsed() < 5000);
        require(!saved.isEmpty(), "debounce saves without an explicit flush");
        savedIndex = queue.currentIndex();
        savedOrder = queue.nowPlayingQueue();
        // A final mutation must reach durable storage even before the next debounce.
        queue.setRepeatMode(QStringLiteral("RepeatOne"));
        queue.flushPersistence();
        saved = QCoro::waitFor(database.loadSettingAsync(key));
    }
    DatabaseManager database;
    require(database.initialize(databasePath), "queue state survives database close and reopen");
    const auto stored = [&] { return QCoro::waitFor(database.loadSettingAsync(key)); };
    PlayQueueController restored;
    restored.setPersistenceDatabase(&database);
    int playbackRequests = 0;
    QObject::connect(
        &restored, &PlayQueueController::successorLookupFinished, &restored, [&](bool) { ++playbackRequests; });
    QCoro::waitFor(restored.restorePersistedQueue(resolve));
    require(restored.count() == 4 && restored.currentIndex() == savedIndex && restored.shuffled()
            && restored.repeatMode() == QStringLiteral("RepeatOne"),
        "restoration preserves natural current index, shuffle and repeat");
    for (int row = 0; row < restored.count(); ++row) {
        require(restored.itemAt(row).id == entries[static_cast<size_t>(row)].id
                && restored.itemAt(row).playlistItemId == entries[static_cast<size_t>(row)].playlistItemId
                && restored.isUserQueued(row),
            "restoration preserves natural order, duplicate occurrence IDs and queue provenance");
    }
    const auto order = restored.nowPlayingQueue();
    for (size_t i = 0; i < order.size(); ++i)
        require(order[i].itemId == savedOrder[i].itemId && order[i].playlistItemId == savedOrder[i].playlistItemId,
            "restoration preserves the exact shuffled playback order");
    require(playbackRequests == 0 && stored() == saved, "restoration emits no playback request and round-trips JSON");

    restored.setPersistenceEnabled(false); // A group takes ownership of the shared model.
    restored.playNow(item(QStringLiteral("0123abcd:group"), QStringLiteral("Group")));
    restored.setRepeatMode(QStringLiteral("RepeatNone"));
    restored.clear();
    restored.flushPersistence();
    require(stored() == saved, "group queue replacement and clear never overwrite local state");
    int resolutions = 0;
    QCoro::waitFor(restored.restorePersistedQueue([&](QStringList ids) {
        ++resolutions;
        return resolve(std::move(ids));
    }));
    require(resolutions == 0, "a group cannot restore the local queue");
    restored.playNow(item(QStringLiteral("0123abcd:group"), QStringLiteral("Group")));
    restored.setPersistenceEnabled(true);
    restored.addToQueue(item(QStringLiteral("0123abcd:still-group"), QStringLiteral("Former group")));
    restored.setRepeatMode(QStringLiteral("RepeatNone"));
    restored.flushPersistence();
    require(stored() == saved, "leaving a group cannot accidentally save its old queue");
    restored.clear();
    require(stored().isEmpty(), "explicit local clear wipes saved state");
    database.saveSetting(key, saved);
    restored.clear();
    require(stored().isEmpty(), "clearing an already empty model still wipes saved state");

    // Native file playlists use the same exclusion; remote-target queues live
    // outside this model and never call its persistence entry points.
    database.saveSetting(key, saved);
    restored.setPersistenceEnabled(false);
    restored.playNow(item(QStringLiteral("local-playlist:1"), QStringLiteral("Native file")));
    restored.flushPersistence();
    require(stored() == saved, "native file playlists do not overwrite the saved provider queue");
    restored.discardPersistedQueue(); // Logout also clears state during external playback.
    require(stored().isEmpty(), "logout wipes saved state even while a group or native playlist owns the model");
    restored.setPersistenceEnabled(true);
    restored.playNow(entries, 0);
    restored.flushPersistence();
    require(!stored().isEmpty(), "a new local replacement becomes persistable after external playback");

    QJsonObject pruneSnapshot = QJsonDocument::fromJson(saved.toUtf8()).object();
    pruneSnapshot.insert(QStringLiteral("order"), QJsonArray { 2, 1, 3, 0 });
    pruneSnapshot.insert(QStringLiteral("currentIndex"), 1);
    database.saveSetting(key, QString::fromUtf8(QJsonDocument(pruneSnapshot).toJson()));
    PlayQueueController pruned;
    pruned.setPersistenceDatabase(&database);
    QCoro::waitFor(pruned.restorePersistedQueue([&](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
        // One removed account and a deleted item from a remaining account.
        co_return PlayQueueController::ResolvedItems { { entries[0] }, false };
    }));
    require(pruned.count() == 2 && pruned.itemAt(0).playlistItemId == QStringLiteral("entry-a")
            && pruned.itemAt(1).playlistItemId == QStringLiteral("duplicate-a") && pruned.currentIndex() == 0
            && pruned.shuffled() && pruned.repeatMode() == QStringLiteral("RepeatOne"),
        "stale account and missing item rows are pruned while duplicate survivors retain their own identity");
    const auto prunedOrder = pruned.nowPlayingQueue();
    require(prunedOrder[0].playlistItemId == QStringLiteral("duplicate-a")
            && prunedOrder[1].playlistItemId == QStringLiteral("entry-a"),
        "pruning remaps shuffle order and selects the next surviving playback successor");
    const QJsonArray prunedItems = QJsonDocument::fromJson(stored().toUtf8()).object().value("items").toArray();
    require(prunedItems.size() == 2, "pruning also rewrites durable state");
    database.saveSetting(key, saved);
    PlayQueueController empty;
    empty.setPersistenceDatabase(&database);
    QCoro::waitFor(empty.restorePersistedQueue([](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
        co_return PlayQueueController::ResolvedItems {};
    }));
    require(empty.count() == 0 && stored().isEmpty(), "all-unavailable queues are discarded");

    database.saveSetting(key, saved);
    PlayQueueController offlineEmpty;
    offlineEmpty.setPersistenceDatabase(&database);
    bool offlineAccountRecovered = false;
    int emptyRetryCalls = 0;
    QCoro::waitFor(
        offlineEmpty.restorePersistedQueue([&](QStringList ids) -> QCoro::Task<PlayQueueController::ResolvedItems> {
            ++emptyRetryCalls;
            if (!offlineAccountRecovered)
                co_return PlayQueueController::ResolvedItems { {}, true, { QStringLiteral("offline-account") } };
            co_return co_await resolve(std::move(ids));
        }));
    require(offlineEmpty.count() == 0 && stored() == saved && offlineEmpty.hasDeferredRestore(),
        "transient failure with zero resolved items keeps the snapshot, leaves the queue empty and arms retry");
    QCoro::waitFor(offlineEmpty.retryDeferredRestore(QStringLiteral("unrelated-account")));
    require(emptyRetryCalls == 1 && offlineEmpty.count() == 0 && offlineEmpty.hasDeferredRestore(),
        "an unrelated account availability signal does not trigger a deferred retry");
    offlineAccountRecovered = true;
    QCoro::waitFor(offlineEmpty.retryDeferredRestore(QStringLiteral("offline-account")));
    require(emptyRetryCalls == 2 && offlineEmpty.count() == 4 && offlineEmpty.currentIndex() == savedIndex
            && !offlineEmpty.hasDeferredRestore() && stored() == saved,
        "in-session retry restores the full queue once the transiently failed account recovers");

    database.saveSetting(key, saved);
    PlayQueueController offlinePartial;
    offlinePartial.setPersistenceDatabase(&database);
    bool partialRecovered = false;
    QCoro::waitFor(
        offlinePartial.restorePersistedQueue([&](QStringList ids) -> QCoro::Task<PlayQueueController::ResolvedItems> {
            if (!partialRecovered)
                co_return PlayQueueController::ResolvedItems { { entries[0] }, true,
                    { QStringLiteral("offline-account") } };
            co_return co_await resolve(std::move(ids));
        }));
    require(offlinePartial.count() == 2 && offlinePartial.itemAt(0).playlistItemId == QStringLiteral("entry-a")
            && offlinePartial.itemAt(1).playlistItemId == QStringLiteral("duplicate-a") && stored() == saved
            && offlinePartial.hasDeferredRestore(),
        "transient failure with some resolved items restores resolvable items now while keeping the snapshot unpruned");
    partialRecovered = true;
    QCoro::waitFor(offlinePartial.retryDeferredRestore(QStringLiteral("offline-account")));
    require(offlinePartial.count() == 4 && offlinePartial.currentIndex() == savedIndex
            && !offlinePartial.hasDeferredRestore() && stored() == saved,
        "in-session retry upgrades a partial restore once the offline account comes back");

    database.saveSetting(key, saved);
    PlayQueueController bounded;
    bounded.setPersistenceDatabase(&database);
    int boundedCalls = 0;
    QCoro::waitFor(bounded.restorePersistedQueue([&](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
        ++boundedCalls;
        co_return PlayQueueController::ResolvedItems { {}, true, { QStringLiteral("flapping-account") } };
    }));
    for (int i = 0; i < PlayQueueController::kMaxDeferredRestoreRetries + 3; ++i)
        QCoro::waitFor(bounded.retryDeferredRestore(QStringLiteral("flapping-account")));
    require(boundedCalls == 1 + PlayQueueController::kMaxDeferredRestoreRetries && !bounded.hasDeferredRestore()
            && stored() == saved,
        "deferred in-session retries are strictly bounded and keep the snapshot for the next launch");

    database.saveSetting(key, saved);
    PlayQueueController userEdited;
    userEdited.setPersistenceDatabase(&database);
    int editedCalls = 0;
    QCoro::waitFor(
        userEdited.restorePersistedQueue([&](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
            ++editedCalls;
            co_return PlayQueueController::ResolvedItems { { entries[0] }, true,
                { QStringLiteral("offline-account") } };
        }));
    require(userEdited.count() == 2 && userEdited.hasDeferredRestore(), "partial restore arms deferred retry");
    userEdited.playNow(item(QStringLiteral("0123abcd:user-choice"), QStringLiteral("User choice")));
    require(!userEdited.hasDeferredRestore(), "user queue mutation cancels deferred retry");
    QCoro::waitFor(userEdited.retryDeferredRestore(QStringLiteral("offline-account")));
    require(editedCalls == 1 && userEdited.count() == 1
            && userEdited.itemAt(0).id == QStringLiteral("0123abcd:user-choice"),
        "a deferred retry cannot overwrite the user's new queue");
    database.saveSetting(key, saved);

    PlayQueueController throwing;
    throwing.setPersistenceDatabase(&database);
    QCoro::waitFor(throwing.restorePersistedQueue([](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
        throw std::runtime_error("network_error");
        co_return PlayQueueController::ResolvedItems {};
    }));
    require(throwing.count() == 0 && stored() == saved && throwing.hasDeferredRestore(),
        "a throwing resolver keeps the snapshot untouched and arms deferred retry");
    PlayQueueController recovered;
    recovered.setPersistenceDatabase(&database);
    QCoro::waitFor(recovered.restorePersistedQueue(resolve));
    require(recovered.count() == 4 && recovered.currentIndex() == savedIndex && stored() == saved,
        "a snapshot preserved across transient failures restores cleanly on the next launch");

    QJsonObject malformedOrder = QJsonDocument::fromJson(saved.toUtf8()).object();
    malformedOrder.insert(QStringLiteral("order"), QJsonArray { 0, 0, 2, 3 });
    QJsonObject incompatible = QJsonDocument::fromJson(saved.toUtf8()).object();
    incompatible.insert(QStringLiteral("version"), 999);
    for (const QString& corrupt : { QStringLiteral("{broken"), QStringLiteral("[]"), QStringLiteral("{}"),
             QString::fromUtf8(QJsonDocument(malformedOrder).toJson()),
             QString::fromUtf8(QJsonDocument(incompatible).toJson()) }) {
        database.saveSetting(key, corrupt);
        PlayQueueController invalid;
        invalid.setPersistenceDatabase(&database);
        QCoro::waitFor(invalid.restorePersistedQueue([&](QStringList ids) {
            ++resolutions;
            return resolve(std::move(ids));
        }));
        require(invalid.count() == 0 && stored().isEmpty() && resolutions == 0,
            "corrupt and incompatible snapshots are discarded before provider lookup");
    }

    for (const QString& repeat : { QStringLiteral("RepeatNone"), QStringLiteral("RepeatAll") }) {
        restored.playNow(entries, 3);
        restored.setShuffled(false);
        restored.setRepeatMode(repeat);
        restored.flushPersistence();
        PlayQueueController natural;
        natural.setPersistenceDatabase(&database);
        QCoro::waitFor(natural.restorePersistedQueue(resolve));
        require(!natural.shuffled() && natural.currentIndex() == 3 && natural.repeatMode() == repeat,
            "natural playback order and other repeat modes also round-trip");
    }

    for (int cancellation = 0; cancellation < 4; ++cancellation) {
        database.saveSetting(key, saved);
        PlayQueueController pending;
        pending.setPersistenceDatabase(&database);
        QPromise<PlayQueueController::ResolvedItems> promise;
        promise.start();
        bool requested = false;
        bool finished = false;
        auto task = pending.restorePersistedQueue([&](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
            requested = true;
            co_return co_await promise.future();
        });
        task.then([&] { finished = true; });
        QElapsedTimer timeout;
        timeout.start();
        while (!requested && timeout.elapsed() < 5000)
            QCoreApplication::processEvents();
        require(requested, "restoration reaches deferred provider lookup");
        if (cancellation == 0)
            pending.clear();
        else if (cancellation == 1)
            pending.playNow(item(QStringLiteral("0123abcd:new"), QStringLiteral("User selection")));
        else if (cancellation == 2)
            pending.setPersistenceEnabled(false);
        else
            pending.discardPersistedQueue();
        promise.addResult(PlayQueueController::ResolvedItems { entries, false });
        promise.finish();
        while (!finished && timeout.elapsed() < 5000)
            QCoreApplication::processEvents();
        require(finished && pending.count() == (cancellation == 1 ? 1 : 0),
            "late restoration cannot undo clear, a new local queue, group takeover or logout");
    }
}

} // namespace

namespace {
class EpisodeSource final : public PlaybackSource {
public:
    QByteArray mediaRequestHeaders() const override
    {
        return {};
    }
    QUrl mediaOrigin() const override
    {
        return {};
    }
    bool signedIn() const override
    {
        return true;
    }
    QCoro::Task<PlaybackSession> resolvePlayback(MovieItem, bool) override
    {
        co_return PlaybackSession {};
    }
    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString) override
    {
        co_return std::vector<MediaSegment> {};
    }
    QCoro::Task<void> reportPlaybackStart(PlaybackSession, double, int, bool) override
    {
        co_return;
    }
    QCoro::Task<void> reportPlaybackProgress(PlaybackSession, qint64, bool, double, int, bool) override
    {
        co_return;
    }
    QCoro::Task<void> reportPlaybackStopped(PlaybackSession, qint64, bool, double) override
    {
        co_return;
    }

    QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString seriesId) override
    {
        requestedSeries = std::move(seriesId);
        pending = std::make_unique<QPromise<std::vector<MovieItem>>>();
        pending->start();
        auto awaitable = qCoro(pending->future());
        auto episodes = co_await awaitable.takeResult();
        ++completedRequests;
        co_return episodes;
    }
    void reply(const std::vector<MovieItem>& episodes)
    {
        const int previous = completedRequests;
        pending->addResult(episodes);
        pending->finish();
        QElapsedTimer timer;
        timer.start();
        while (completedRequests == previous && timer.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(1);
        }
        require(completedRequests > previous, "episode context request completes");
    }
    QString requestedSeries;
    int completedRequests = 0;
    std::unique_ptr<QPromise<std::vector<MovieItem>>> pending;
};
} // namespace

SPOOL_TEST_MAIN("play-queue-controller")
{
    QCoreApplication app(argc, argv);
    testPersistence();

    PlayQueueController queue;
    std::vector<MovieItem> entries = {
        item(QStringLiteral("a"), QStringLiteral("Episode A"), QStringLiteral("pl-a")),
        item(QStringLiteral("b"), QStringLiteral("Episode B"), QStringLiteral("pl-b")),
        item(QStringLiteral("c"), QStringLiteral("Episode C"), QStringLiteral("pl-c")),
    };
    entries[1].seriesName = QStringLiteral("Queue Show");
    entries[1].year = 2024;
    entries[1].seasonNumber = 3;
    entries[1].episodeNumber = 7;
    entries[1].title = QStringLiteral("Episode 7");
    entries[1].runtimeTicks = 1'000'000'000;
    entries[1].resumeTicks = 200'000'000;
    entries[1].album = QStringLiteral("Queue Album");
    entries[1].albumId = QStringLiteral("album-id");
    entries[1].albumArtist = QStringLiteral("Queue Artist");
    entries[1].albumPrimaryImageTag = QStringLiteral("album-tag");

    require(queue.playNow(entries, 1), "playNow should accept a playable item vector");
    require(queue.count() == 3, "playNow should keep all playable items");
    require(queue.currentIndex() == 1, "playNow should start at requested natural index");
    require(queue.currentItem().id == QStringLiteral("b"), "current item should be requested item");
    const QVariantMap episodeSnapshot = queue.get(1);
    require(episodeSnapshot.value(QStringLiteral("seriesName")).toString() == QStringLiteral("Queue Show")
            && episodeSnapshot.value(QStringLiteral("episodeCode")).toString() == QStringLiteral("S03E07")
            && episodeSnapshot.value(QStringLiteral("year")).toInt() == 2024,
        "queue snapshots should expose series context, episode code, and year");
    require(episodeSnapshot.value(QStringLiteral("genericEpisodeTitle")).toBool(),
        "queue snapshots should identify generic episode titles");
    require(episodeSnapshot.value(QStringLiteral("album")).toString() == QStringLiteral("Queue Album")
            && episodeSnapshot.value(QStringLiteral("albumId")).toString() == QStringLiteral("album-id")
            && episodeSnapshot.value(QStringLiteral("albumArtist")).toString() == QStringLiteral("Queue Artist")
            && episodeSnapshot.value(QStringLiteral("albumPrimaryImageTag")).toString() == QStringLiteral("album-tag"),
        "queue snapshots should preserve album metadata and artwork");
    require(queue.data(queue.index(1), PlayQueueController::YearRole).toInt() == 2024,
        "the queue model should expose the production year role");

    PersonItem director;
    director.name = QStringLiteral("Jane Director");
    director.type = QStringLiteral("Director");
    PersonItem actor;
    actor.name = QStringLiteral("Alex Actor");
    actor.type = QStringLiteral("Actor");
    PersonItem coDirector;
    coDirector.name = QStringLiteral("Sam Co-Director");
    coDirector.type = QStringLiteral("Director");
    PersonItem thirdDirector;
    thirdDirector.name = QStringLiteral("Pat Third");
    thirdDirector.type = QStringLiteral("Director");
    PersonItem fourthDirector;
    fourthDirector.name = QStringLiteral("Robin Fourth");
    fourthDirector.type = QStringLiteral("Director");
    require(queue.updatePeople(QStringLiteral("b"), { director, actor, coDirector, thirdDirector, fourthDirector }),
        "movie credits should update matching queue items");
    require(queue.get(1).value(QStringLiteral("director")).toString()
            == QStringLiteral("Jane Director, Sam Co-Director, Pat Third +1 more"),
        "queue snapshots should cap long director lists and exclude cast members");

    PersonItem joel;
    joel.name = QStringLiteral("Joel Coen");
    joel.type = QStringLiteral("Director");
    PersonItem ethan;
    ethan.name = QStringLiteral("Ethan Coen");
    ethan.type = QStringLiteral("Director");
    require(queue.updatePeople(QStringLiteral("b"), { joel, actor, ethan }),
        "movie credits should update matching queue items");
    require(queue.get(1).value(QStringLiteral("director")).toString() == QStringLiteral("Joel and Ethan Coen"),
        "directors sharing a family name should read as one credit in listed order");

    require(queue.updatePeople(QStringLiteral("b"), { director, coDirector }),
        "movie credits should update matching queue items");
    require(queue.get(1).value(QStringLiteral("director")).toString()
            == QStringLiteral("Jane Director and Sam Co-Director"),
        "two unrelated directors should both be named");

    require(queue.updatePeople(QStringLiteral("b"), { director, actor }),
        "movie credits should update matching queue items");
    require(queue.get(1).value(QStringLiteral("director")).toString() == QStringLiteral("Jane Director"),
        "a single director should read as the name alone");
    require(queue.canGoPrevious() && queue.canGoNext(), "middle current item should allow both directions");
    require(queue.nextIndex() == 2 && queue.currentIndex() == 1, "peeking at the successor keeps the current row");
    require(episodeSnapshot.value(QStringLiteral("resumeTicks")).toLongLong() == 200'000'000
            && episodeSnapshot.value(QStringLiteral("runtimeTicks")).toLongLong() == 1'000'000'000,
        "queue snapshots should expose playback progress");
    require(
        queue.updateResumeTicks(QStringLiteral("b"), 350'000'000), "queue progress should update the matching item");
    require(queue.currentItem().resumeTicks == 350'000'000
            && queue.get(1).value(QStringLiteral("resumeTicks")).toLongLong() == 350'000'000,
        "queue playback should use the current resume position");

    const std::vector<PlaybackQueueItem> reported = queue.nowPlayingQueue();
    require(reported.size() == 3, "reported queue should include all queued entries");
    require(reported[1].itemId == QStringLiteral("b") && reported[1].playlistItemId == QStringLiteral("pl-b"),
        "reported queue should preserve item and playlist ids");
    require(episodeSnapshot.value(QStringLiteral("displayTitle")).toString() == QStringLiteral("Episode 7"),
        "episode queue rows should use episode titles rather than series names");

    require(queue.playNext(item(QStringLiteral("d"), QStringLiteral("Episode D"), QStringLiteral("pl-d"))),
        "playNext should accept playable item");
    require(queue.addToQueue(item(QStringLiteral("e"), QStringLiteral("Episode E"), QStringLiteral("pl-e"))),
        "addToQueue should accept playable item");
    require(queue.count() == 5, "queue additions should append rows");
    require(idAt(queue, 2) == QStringLiteral("d"),
        "playNext should land beside the playing row so list order matches play order");
    require(idAt(queue, 4) == QStringLiteral("e"), "addToQueue should land at the end of the list");
    require(idAt(queue, queue.nextIndex()) == QStringLiteral("d"), "peek follows the queue after an insertion");
    require(queue.next(), "next should move to playNext item");
    require(queue.currentItem().id == QStringLiteral("d"), "playNext item should be first upcoming item");
    require(queue.next(), "next should move past playNext item");
    require(queue.currentItem().id == QStringLiteral("c"), "natural successor should follow inserted playNext item");
    require(queue.next(), "next should move to appended queue item");
    require(queue.currentItem().id == QStringLiteral("e"), "addToQueue item should play after existing upcoming items");
    require(queue.nextIndex() == -1, "the final row has no successor without repeat");
    queue.setRepeatMode(QStringLiteral("RepeatAll"));
    require(queue.nextIndex() == 0, "peek wraps to the first row in RepeatAll");
    queue.setRepeatMode(QStringLiteral("RepeatNone"));
    require(queue.previous(), "previous should move to prior queue entry");
    require(queue.currentItem().id == QStringLiteral("c"), "previous should restore the prior queue entry");
    require(queue.playAt(0), "playAt should accept natural row indexes");
    require(queue.currentItem().id == QStringLiteral("a"), "playAt should switch to requested row");
    require(!queue.playAt(99), "playAt should reject out-of-range rows");
    require(queue.playAt(3), "playAt should restore the natural successor");

    require(queue.moveItem(3, 0), "queue rows should be reorderable");
    require(idAt(queue, 0) == QStringLiteral("c") && queue.currentIndex() == 0,
        "moving the current row should preserve the active item at its new index");
    require(queue.moveItem(2, 1), "non-current queue rows should be reorderable");
    require(idAt(queue, 1) == QStringLiteral("b") && queue.currentItem().id == QStringLiteral("c"),
        "reordering another row should preserve the active item");
    require(queue.removeItem(1), "non-current queue rows should be removable");
    require(
        queue.count() == 4 && idAt(queue, 1) == QStringLiteral("a"), "removing a queue row should close the model gap");
    queue.setShuffled(true);
    require(queue.shuffled(), "setShuffled(true) should enable shuffled mode");
    require(queue.currentItem().id == QStringLiteral("c"), "shuffle should keep current item active");
    queue.setShuffled(false);
    require(!queue.shuffled(), "setShuffled(false) should disable shuffled mode");
    require(queue.currentIndex() == 0, "unshuffle should restore the reordered current index");
    require(idAt(queue, 0) == QStringLiteral("c") && idAt(queue, 3) == QStringLiteral("e"),
        "unshuffle should preserve the explicitly reordered rows");

    require(queue.data(queue.index(0), PlayQueueController::ItemRole).value<MovieItem>().id == QStringLiteral("c"),
        "the item role should carry the whole MovieItem so artwork can resolve every tag");

    // A visible queue has to let you drop the row you are on; refusing left the
    // panel with a row it could not delete and no reason the user could see.
    require(queue.removeItem(queue.currentIndex()), "the active queue row should be removable");
    require(queue.count() == 3 && queue.currentItem().id == QStringLiteral("a"),
        "removing the active row should hand the slot to the following entry");
    require(queue.playAt(2), "playAt should select the final row");
    require(queue.removeItem(2), "the final row should be removable while it is playing");
    require(queue.count() == 2 && queue.currentItem().id == QStringLiteral("d"),
        "removing the final row should fall back to its predecessor");

    queue.setShuffled(true);
    require(queue.removeItem(0), "shuffled queues should still accept removals");
    require(queue.shuffled(), "removing a row should not silently end shuffle");

    // A group broadcast that echoes an edit made here must not rebuild the
    // model, or every row in the queue panel is torn down to end up unchanged.
    require(queue.playNow(entries, 1), "a fresh queue should accept the sample entries");
    // playNow keeps whatever shuffle was set; a group forces it off before
    // hydrating, which is the state matchesQueue is written against.
    queue.setShuffled(false);
    std::vector<MovieItem> mirrored;
    for (int row = 0; row < queue.count(); ++row)
        mirrored.push_back(queue.itemAt(row));
    require(queue.matchesQueue(mirrored, queue.currentIndex()),
        "an identical server queue should be recognised as already held");
    require(!queue.matchesQueue(mirrored, queue.currentIndex() + 1),
        "a different playing position should not count as identical");
    std::vector<MovieItem> reordered = mirrored;
    std::reverse(reordered.begin(), reordered.end());
    require(
        !queue.matchesQueue(reordered, queue.currentIndex()), "a reordered server queue should not count as identical");
    std::vector<MovieItem> shorter = mirrored;
    shorter.pop_back();
    require(!queue.matchesQueue(shorter, queue.currentIndex()), "a shorter server queue should not count as identical");
    queue.setShuffled(true);
    require(!queue.matchesQueue(mirrored, queue.currentIndex()),
        "a shuffled queue plays in a different order than its rows, so it never matches");

    // Starting one thing straight after another leaves the playing row where
    // it was, so nothing about the index changes. The overlay titles itself
    // from currentEntry for exactly this: it has to name the new item.
    std::vector<MovieItem> firstRun = { item(QStringLiteral("s1"), QStringLiteral("First")) };
    firstRun[0].seriesName = QStringLiteral("First Show");
    std::vector<MovieItem> secondRun = { item(QStringLiteral("s2"), QStringLiteral("Second")) };
    secondRun[0].seriesName = QStringLiteral("Second Show");
    require(queue.playNow(firstRun, 0), "a single-item queue should be accepted");
    require(queue.currentEntry().value(QStringLiteral("movieId")).toString() == QStringLiteral("s1"),
        "currentEntry should name the playing item");
    int queueNotifications = 0;
    QObject::connect(
        &queue, &PlayQueueController::queueChanged, &queue, [&queueNotifications]() { ++queueNotifications; });
    const int unchangedIndex = queue.currentIndex();
    require(queue.playNow(secondRun, 0), "a replacement queue should be accepted");
    require(queue.currentIndex() == unchangedIndex, "the replacement should keep the playing row where it was");
    require(queueNotifications > 0, "replacing the queue should notify currentEntry even with the index unmoved");
    require(queue.currentEntry().value(QStringLiteral("movieId")).toString() == QStringLiteral("s2")
            && queue.currentEntry().value(QStringLiteral("seriesName")).toString() == QStringLiteral("Second Show"),
        "currentEntry should follow a queue swapped under an unchanged index");

    require(queue.playNow(entries, 1), "a fresh queue should accept the sample entries");
    require(queue.hasPlaylistItems(), "a queue built from playlist rows should say so");
    require(queue.playNow(secondRun, 0), "a replacement queue should be accepted");
    require(!queue.hasPlaylistItems(), "a queue of plain episodes carries no playlist rows");

    queue.clear();
    require(queue.count() == 0 && queue.currentIndex() == -1, "clear should empty queue and reset current index");
    require(queue.currentEntry().isEmpty(), "an empty queue should have no current entry");

    MovieItem blocked = item(QStringLiteral("x"), QStringLiteral("Blocked"));
    blocked.itemType = QStringLiteral("Series");
    require(!queue.playNow(blocked), "unplayable item should not become the queue");

    EpisodeSource source;
    PlayQueueController episodicQueue(&source);
    MovieItem completed = item(QStringLiteral("0123abcd:episode-1"), QStringLiteral("First"));
    completed.seriesId = QStringLiteral("0123abcd:series");
    completed.seasonNumber = 1;
    completed.episodeNumber = 1;
    MovieItem successor = item(QStringLiteral("0123abcd:episode-2"), QStringLiteral("Next"));
    successor.seriesId = completed.seriesId;
    successor.seasonNumber = 1;
    successor.episodeNumber = 2;
    successor.resumeTicks = 100'000'000;
    MovieItem laterSeason = successor;
    laterSeason.id = QStringLiteral("0123abcd:season-2-first");
    laterSeason.seasonNumber = 2;
    laterSeason.episodeNumber = 1;
    MovieItem otherViewer = successor;
    otherViewer.id = QStringLiteral("89abcdef:episode-2");
    otherViewer.seriesId = QStringLiteral("89abcdef:series");
    MovieItem watched = successor;
    watched.id = QStringLiteral("0123abcd:watched");
    watched.played = true;
    require(episodicQueue.playNow({ laterSeason, otherViewer, watched, successor, completed }, 4),
        "manual queue order can differ from chronological Next Up");
    require(episodicQueue.nextUnplayedEpisode(completed).id == successor.id,
        "Next Up selects the nearest unplayed chronological episode from this scoped series, not queue order");
    require(episodicQueue.updatePlayed(successor.id, true), "completed queue episode must accept played state");
    require(episodicQueue.itemAt(3).played && episodicQueue.itemAt(3).resumeTicks == 0
            && episodicQueue.get(3).value(QStringLiteral("played")).toBool(),
        "completion must clear queue progress and publish watched state to item-details consumers");
    require(episodicQueue.nextUnplayedEpisode(completed).id == laterSeason.id,
        "a completed queue episode must not remain eligible as the nearest unplayed successor");
    require(!episodicQueue.itemAt(1).played, "completion must not change another account's queued episode");
    require(episodicQueue.updatePlayed(successor.id, false)
            && !episodicQueue.get(3).value(QStringLiteral("played")).toBool()
            && episodicQueue.nextUnplayedEpisode(completed).id == successor.id,
        "mark unwatched must restore queue successor eligibility without stale progress");
    MovieItem unavailable = successor;
    unavailable.id = QStringLiteral("0123abcd:missing");
    unavailable.itemType = QStringLiteral("Series");
    const std::vector<MovieItem> context { completed, unavailable, successor };
    int lookups = 0;
    int ready = 0;
    QObject::connect(
        &episodicQueue, &PlayQueueController::successorLookupFinished, &episodicQueue, [&](bool available) {
            ++lookups;
            ready += available;
        });
    require(episodicQueue.playNow(completed), "isolated episode starts with no successor in its queue");
    episodicQueue.enqueueEpisodeSuccessors(completed);
    require(source.requestedSeries == completed.seriesId, "successor lookup retains the provider-scoped series ID");
    source.reply(context);
    require(ready == 1 && episodicQueue.currentItem().id == successor.id && episodicQueue.count() == 1,
        "episode context selects the next playable scoped episode");

    episodicQueue.enqueueEpisodeSuccessors(successor);
    source.reply(context);
    require(lookups == 2 && ready == 1 && episodicQueue.currentItem().id == successor.id,
        "the final episode finishes its lookup without replaying or clearing the current item");

    require(episodicQueue.playNow(completed), "completed episode starts a deferred lookup");
    episodicQueue.enqueueEpisodeSuccessors(completed);
    const MovieItem explicitlyQueued = item(QStringLiteral("89abcdef:manual-next"), QStringLiteral("Manual next"));
    require(episodicQueue.addToQueue(explicitlyQueued), "a pending user queue request completes during lookup");
    require(ready == 2 && episodicQueue.currentItem().id == explicitlyQueued.id,
        "a newly queued successor must settle automatic advancement immediately");
    source.reply(context);
    require(ready == 2 && episodicQueue.currentItem().id == explicitlyQueued.id && episodicQueue.count() == 2,
        "late automatic context must not replace the explicitly queued successor");

    for (int cancellation = 0; cancellation < 3; ++cancellation) {
        require(episodicQueue.playNow(completed), "completed episode is restored for delayed lookup");
        episodicQueue.enqueueEpisodeSuccessors(completed);
        if (cancellation == 0)
            episodicQueue.cancelEpisodeSuccessors();
        else if (cancellation == 1)
            episodicQueue.clear();
        else
            require(episodicQueue.playNow(item(QStringLiteral("89abcdef:other"), QStringLiteral("Other account"))),
                "another provider replaces the queue during lookup");
        const QString expected = episodicQueue.currentItem().id;
        source.reply(context);
        require(ready == 2 && episodicQueue.currentItem().id == expected,
            "manual stop, clear, or replacement prevents late episode context from restarting playback");
    }

    return EXIT_SUCCESS;
}
