#include "player/PlayQueueController.h"
#include "TestWait.h"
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
#include <QRandomGenerator>
#include <QTemporaryDir>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <random>
#include <set>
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
        PlayQueueController queue(nullptr);
        require(queue.playNow(entries, 0), "first album plays");
        const auto album = queue.listId();
        queue.setRepeatMode(QStringLiteral("RepeatAll"));
        require(queue.addToQueue(entries.front()) && queue.repeatMode() == "RepeatAll" && queue.listId() == album,
            "adding keeps the list and its repeat mode");
        queue.setShuffled(true);
        require(queue.playNow(entries, 1) && queue.repeatMode() == "RepeatAll" && queue.listId() == album
                && queue.shuffled(),
            "another row of the same list keeps repeat");
        queue.setShuffled(false);
        require(queue.playNow({ entries[0], entries[1] }, 1) && queue.repeatMode() == "RepeatNone"
                && queue.listId() != album,
            "another list ends repeat even if it begins alike");
        auto song = [&](const char *id, const char *record) {
            auto track = item(QString::fromLatin1(id), QString::fromLatin1(id));
            track.itemType = "Audio";
            track.albumId = QString::fromLatin1(record);
            return track;
        };
        require(queue.playNow({ song("1", "record"), song("2", "record") }, 0), "an album plays");
        queue.setRepeatMode(QStringLiteral("RepeatAll"));
        require(queue.playNow(song("2", "record")) && queue.repeatMode() == "RepeatAll",
            "a song of the album that plays keeps repeat before its other pages are here");
        require(queue.playNow(song("3", "other")) && queue.repeatMode() == "RepeatNone", "another album ends it");
        queue.clear();
        queue.setPersistenceDatabase(&database);
        require(queue.playNow(entries, 2, true), "persistent queue accepts duplicate occurrences");
        queue.setShuffled(true);
        require(queue.next(), "shuffled queue advances before saving");
        queue.setRepeatMode(QStringLiteral("RepeatAll"));
        require(QCoro::waitFor(database.loadSettingAsync(key)).isEmpty(), "queue mutations are debounced");
        SpoolTests::waitForCondition(
            [&] {
                saved = QCoro::waitFor(database.loadSettingAsync(key));
                return !saved.isEmpty();
            },
            5000);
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
    PlayQueueController restored(nullptr);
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
    restored.forgetItems([](const QString& id) { return id.startsWith("89abcdef:"); });
    PlayQueueController afterGroup(nullptr);
    afterGroup.setPersistenceDatabase(&database);
    QCoro::waitFor(afterGroup.restorePersistedQueue(resolve));
    require(afterGroup.count() == 3 && afterGroup.shuffled() && afterGroup.repeatMode() == "RepeatOne"
            && afterGroup.itemAt(0).playlistItemId == "entry-a" && afterGroup.itemAt(1).playlistItemId == "duplicate-a"
            && afterGroup.itemAt(2).id == entries[3].id,
        "revocation during a group keeps every surviving occurrence in the saved queue");
    database.saveSetting(key, saved);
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
    restored.forgetItems([](const QString&) { return false; });
    require(stored() == saved, "revoking an unrelated account leaves the saved queue untouched after a group");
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
    restored.forgetItems([](const QString& id) { return id.startsWith("0123abcd:"); });
    require(stored().contains(entries[1].id) && !stored().contains(entries[0].id) && !stored().contains(entries[3].id)
            && restored.currentItem().id == "local-playlist:1",
        "revocation during local playback prunes only the revoked account from the saved queue");
    restored.forgetItems([](const QString&) { return true; });
    require(stored().isEmpty(), "logout wipes saved state even while a group or native playlist owns the model");
    restored.setPersistenceEnabled(true);
    restored.playNow(entries, 0);
    restored.flushPersistence();
    require(!stored().isEmpty(), "a new local replacement becomes persistable after external playback");

    QJsonObject pruneSnapshot = QJsonDocument::fromJson(saved.toUtf8()).object();
    pruneSnapshot.insert(QStringLiteral("order"), QJsonArray { 2, 1, 3, 0 });
    pruneSnapshot.insert(QStringLiteral("currentIndex"), 1);
    database.saveSetting(key, QString::fromUtf8(QJsonDocument(pruneSnapshot).toJson()));
    PlayQueueController pruned(nullptr);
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
    PlayQueueController empty(nullptr);
    empty.setPersistenceDatabase(&database);
    QCoro::waitFor(empty.restorePersistedQueue([](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
        co_return PlayQueueController::ResolvedItems {};
    }));
    require(empty.count() == 0 && stored().isEmpty(), "all-unavailable queues are discarded");

    database.saveSetting(key, saved);
    PlayQueueController offlineEmpty(nullptr);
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
    PlayQueueController offlinePartial(nullptr);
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

    // Playing on keeps the rows that wait, and the saved queue follows along.
    database.saveSetting(key, saved);
    PlayQueueController playedOn(nullptr);
    playedOn.setPersistenceDatabase(&database);
    bool playedOnRecovered = false;
    QCoro::waitFor(
        playedOn.restorePersistedQueue([&](QStringList ids) -> QCoro::Task<PlayQueueController::ResolvedItems> {
            if (!playedOnRecovered)
                co_return PlayQueueController::ResolvedItems { { entries[0] }, true,
                    { QStringLiteral("offline-account") } };
            co_return co_await resolve(std::move(ids));
        }));
    const bool wasShuffled = playedOn.shuffled();
    playedOn.setRepeatMode(QStringLiteral("RepeatAll"));
    playedOn.setShuffled(!wasShuffled);
    playedOn.setShuffled(wasShuffled);
    playedOn.playAt(playedOn.currentIndex() == 0 ? 1 : 0);
    const QString playing = playedOn.itemAt(playedOn.currentIndex()).playlistItemId;
    playedOn.flushPersistence();
    require(playedOn.hasDeferredRestore()
            && QJsonDocument::fromJson(stored().toUtf8()).object().value("items").toArray().size() == 4,
        "Repeat, Shuffle and the next item do not drop the rows of an offline account");
    playedOnRecovered = true;
    QCoro::waitFor(playedOn.retryDeferredRestore(QStringLiteral("offline-account")));
    require(playedOn.count() == 4 && playedOn.repeatMode() == QStringLiteral("RepeatAll")
            && playedOn.shuffled() == wasShuffled && playedOn.itemAt(playedOn.currentIndex()).playlistItemId == playing,
        "the rows come back around the item, Repeat and Shuffle the viewer chose meanwhile");

    // Editing keeps them too, each behind the row it followed.
    PlayQueueController *waitingOwner = nullptr;
    const auto savedIds = [&] {
        if (waitingOwner)
            waitingOwner->flushPersistence();
        QStringList ids;
        const auto state = QJsonDocument::fromJson(stored().toUtf8()).object();
        for (const auto& row : state.value("items").toArray())
            ids.append(row.toObject().value("playlistItemId").toString());
        return ids;
    };
    const auto waitingQueue = [&](PlayQueueController& queue, bool& recovered) {
        database.saveSetting(key, saved);
        waitingOwner = &queue;
        queue.setPersistenceDatabase(&database);
        QCoro::waitFor(
            queue.restorePersistedQueue([&](QStringList ids) -> QCoro::Task<PlayQueueController::ResolvedItems> {
                auto items = co_await resolve(std::move(ids));
                if (!recovered) {
                    items.items = { entries[0] };
                    items.hadTransientFailures = true;
                    items.deferredAccounts = { QStringLiteral("offline-account") };
                }
                co_return items;
            }));
        require(queue.count() == 2 && queue.hasDeferredRestore(), "two of four rows wait");
    };
    database.saveSetting(key, saved);
    const QStringList all = savedIds();
    {
        DatabaseManager other;
        require(other.initialize(databasePath), "the second window opens the same queue");
        PlayQueueController editor(nullptr), idle(nullptr);
        editor.setPersistenceDatabase(&other);
        idle.setPersistenceDatabase(&database);
        require(stored() == saved, "the shared queue is committed before either window opens");
        QCoro::waitFor(editor.restorePersistedQueue(resolve));
        QCoro::waitFor(idle.restorePersistedQueue(resolve));
        const auto removed = [&](const QString& id) { return id == entries[1].id; };
        require(stored() == saved, "both windows finish restoring before the edit");
        require(editor.removeItem(0), "the first window removes one occurrence");
        editor.flushPersistence();
        const auto latest = QCoro::waitFor(other.loadSettingAsync(key));
        idle.forgetItems([](const QString&) { return false; });
        require(stored() == latest, "an unrelated removal cannot replace a newer queue");
        require(idle.forgetItems(removed) && idle.count() == 3, "the idle window drops the revoked row locally");
        require(!idle.forgetItems(removed), "the repeated ownership notice changes nothing");
        idle.flushPersistence();
        require(savedIds() == QStringList { "duplicate-a", "" }, "revocation prunes the other window's latest queue");
        require(idle.removeItem(2), "the second window now makes its own edit");
        idle.forgetItems(removed);
        require(savedIds() == QStringList { "entry-a", "duplicate-a" }, "an unsaved edit survives revocation");
    }
    {
        PlayQueueController clearing(nullptr);
        bool recovered = false;
        waitingQueue(clearing, recovered);
        // B is hidden. A has two visible occurrences and a third still waiting for its server.
        clearing.setPersistenceDatabase(&database, [&](const QString& id) { return id == entries[1].id; });
        clearing.clear();
        require(!clearing.count() && savedIds() == QStringList { "entry-b" },
            "clear drops even the acting viewer's waiting rows and keeps only the hidden viewer's rows");
        waitingOwner = nullptr;
        database.saveSetting(key, saved);
    }
    {
        PlayQueueController mixed(nullptr);
        mixed.setPersistenceDatabase(&database);
        QCoro::waitFor(mixed.restorePersistedQueue(resolve));
        const auto ownsB = [&](const QString& id) { return id == entries[1].id; };
        mixed.suspendItems(ownsB, [](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
            co_return PlayQueueController::ResolvedItems { {}, true, {} };
        });
        require(mixed.count() == 3 && mixed.itemAt(1).playlistItemId == "duplicate-a" && stored() == saved,
            "locking one account keeps another account's queue visible and the original order saved");
        QCoro::waitFor(mixed.retryDeferredRestore());
        mixed.suspendItems([&](const QString& id) { return id == entries[0].id; }, resolve);
        require(mixed.count() == 1 && mixed.itemAt(0).id == entries[3].id && stored() == saved,
            "a second lock after a failed retry hides only its own rows");
        const QString survivingId = mixed.reportingEntryId(0);
        QCoro::waitFor(mixed.retryDeferredRestore());
        require(mixed.count() == 4 && mixed.currentIndex() == savedIndex && stored() == saved,
            "both accounts return around the original cursor");
        const auto order = mixed.nowPlayingQueue();
        for (int i = 0; i < mixed.count(); ++i) {
            if (order[static_cast<size_t>(i)].itemId == entries[3].id)
                require(mixed.reportingEntryId(i) == survivingId, "returning accounts keep visible occurrence IDs");
        }
    }
    {
        PlayQueueController continued(nullptr);
        bool recovered = false;
        waitingQueue(continued, recovered);
        continued.setShuffled(false);
        continued.removeItem(0);
        require(savedIds() == QStringList { "duplicate-a", "entry-b", "" },
            "a waiting occurrence whose predecessor went away stays after the playing row");
    }
    {
        PlayQueueController added(nullptr);
        bool recovered = false;
        waitingQueue(added, recovered);
        added.addToQueue(entries[1]);
        require(savedIds().count(entries[1].playlistItemId) == 1 && savedIds().size() == 4,
            "a waiting occurrence queued by the viewer is saved only once");
    }
    {
        PlayQueueController edited(nullptr);
        bool recovered = false;
        waitingQueue(edited, recovered);
        const QString removed = edited.itemAt(1).playlistItemId;
        edited.removeItem(1);
        QStringList left = all;
        left.removeOne(removed);
        require(edited.hasDeferredRestore() && savedIds() == left, "removing a row removes that row only");
        edited.addToQueue(item(QStringLiteral("0123abcd:added"), QStringLiteral("Added")));
        edited.setShuffled(!edited.shuffled());
        require(edited.hasDeferredRestore() && savedIds().size() == 4, "an added row joins the saved queue");
        const QString playing = edited.itemAt(edited.currentIndex()).id;
        edited.removeItem(edited.currentIndex() == 0 ? 1 : 0);
        recovered = true;
        QCoro::waitFor(edited.retryDeferredRestore(QStringLiteral("offline-account")));
        require(
            edited.count() == 3 && edited.itemAt(edited.currentIndex()).id == playing && !edited.hasDeferredRestore(),
            "an edited queue is whole again around what was playing");
    }
    {
        PlayQueueController any(nullptr);
        bool recovered = false;
        waitingQueue(any, recovered);
        QStringList waits = all;
        for (int row = 0; row < any.count(); ++row)
            waits.removeOne(any.itemAt(row).playlistItemId);
        // The saved place may be a waiting row; from here on it is what plays.
        any.playAt(any.currentIndex() == 0 ? 1 : 0);
        QRandomGenerator random(7);
        for (int step = 0; step < 400; ++step) {
            const int rows = any.count();
            switch (random.bounded(6)) {
            case 0:
                any.addToQueue(item(QStringLiteral("0123abcd:new-%1").arg(step), QStringLiteral("New")));
                break;
            case 1:
                if (rows > 0)
                    any.removeItem(random.bounded(rows));
                break;
            case 2:
                if (rows > 1)
                    any.moveItem(random.bounded(rows), random.bounded(rows));
                break;
            case 3:
                any.setShuffled(!any.shuffled());
                break;
            case 4:
                any.next();
                break;
            default:
                any.playNext(item(QStringLiteral("0123abcd:next-%1").arg(step), QStringLiteral("Next")));
            }
            any.flushPersistence();
            const auto state = QJsonDocument::fromJson(stored().toUtf8()).object();
            QSet<int> order;
            for (const auto& row : state.value("order").toArray())
                order.insert(row.toInt());
            const QStringList ids = savedIds();
            const int size = static_cast<int>(ids.size());
            const bool playingSaved = any.count() == 0
                || state.value("items").toArray().at(state.value("currentIndex").toInt()).toObject().value("id")
                    == any.itemAt(any.currentIndex()).id;
            require(any.hasDeferredRestore() && size == any.count() + waits.size() && order.size() == size
                    && std::ranges::all_of(order, [size](int row) { return row >= 0 && row < size; }) && playingSaved
                    && std::ranges::all_of(waits, [&](const QString& id) { return ids.contains(id); }),
                "no sequence of edits loses a waiting row or leaves an invalid queue");
        }
        PlayQueueController reread(nullptr);
        reread.setPersistenceDatabase(&database);
        qsizetype asked = 0;
        QCoro::waitFor(reread.restorePersistedQueue([&](QStringList ids) {
            asked = ids.size();
            return resolve(std::move(ids));
        }));
        require(asked == any.count() + waits.size(), "the next launch reads all of it");
    }
    {
        PlayQueueController signedOut(nullptr);
        bool recovered = false;
        waitingQueue(signedOut, recovered);
        const QString shown = signedOut.itemAt(0).id;
        signedOut.forgetItems([&](const QString& id) { return id == shown; });
        require(signedOut.count() == 0 && savedIds().size() == 2 && signedOut.hasDeferredRestore(),
            "signing out of one account leaves what waits for another");
        signedOut.forgetItems([](const QString&) { return true; });
        require(stored().isEmpty() && !signedOut.hasDeferredRestore(), "signing out of that one too clears it");
    }
    {
        // Signing out while the rows of that account are on their way back.
        database.saveSetting(key, saved);
        PlayQueueController racing(nullptr);
        waitingOwner = &racing;
        racing.setPersistenceDatabase(&database);
        QPromise<void> answer;
        answer.start();
        bool held = false;
        bool asked = false;
        QCoro::waitFor(
            racing.restorePersistedQueue([&](QStringList ids) -> QCoro::Task<PlayQueueController::ResolvedItems> {
                if (held) {
                    asked = true;
                    co_await answer.future();
                    co_return co_await resolve(std::move(ids));
                }
                co_return PlayQueueController::ResolvedItems { { entries[0] }, true,
                    { QStringLiteral("offline-account") } };
            }));
        held = true;
        auto retry = racing.retryDeferredRestore(QStringLiteral("offline-account"));
        SpoolTests::waitForEvent([&] { return asked; }, 5000);
        require(asked, "the retry asks for the waiting rows");
        racing.forgetItems([&](const QString& id) { return id == entries[1].id; });
        answer.finish();
        QCoro::waitFor(std::move(retry));
        bool shown = false;
        for (int row = 0; row < racing.count(); ++row)
            shown = shown || racing.itemAt(row).id == entries[1].id;
        require(!shown && savedIds().size() == 3 && !stored().contains(entries[1].id),
            "an answer that arrives after the sign-out does not bring its items back");
    }
    {
        PlayQueueController replaced(nullptr);
        bool recovered = false;
        waitingQueue(replaced, recovered);
        replaced.playNow(entries[0]);
        replaced.flushPersistence();
        require(savedIds().size() == 1 && !replaced.hasDeferredRestore(), "another queue replaces this one entirely");
    }

    database.saveSetting(key, saved);
    PlayQueueController late(nullptr);
    late.setPersistenceDatabase(&database);
    bool authorized = false;
    QCoro::waitFor(late.restorePersistedQueue([&](QStringList ids) -> QCoro::Task<PlayQueueController::ResolvedItems> {
        if (authorized)
            co_return co_await resolve(std::move(ids));
        co_return PlayQueueController::ResolvedItems { {}, true, { QStringLiteral("flapping-account") } };
    }));
    for (int i = 0; i < 8; ++i)
        QCoro::waitFor(late.retryDeferredRestore(QStringLiteral("flapping-account")));
    require(!late.count() && late.hasDeferredRestore() && stored() == saved,
        "repeated failed authorization keeps the private snapshot for this session");
    late.setRepeatMode(QStringLiteral("RepeatAll"));
    late.flushPersistence();
    require(QJsonDocument::fromJson(stored().toUtf8()).object().value("items").toArray().size() == 4,
        "also when the viewer changes Repeat after many retries");
    authorized = true;
    QCoro::waitFor(late.retryDeferredRestore(QStringLiteral("flapping-account")));
    require(late.count() == 4 && !late.hasDeferredRestore(), "a late authorization brings back the entire queue");

    database.saveSetting(key, saved);
    PlayQueueController userEdited(nullptr);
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

    PlayQueueController throwing(nullptr);
    throwing.setPersistenceDatabase(&database);
    QCoro::waitFor(throwing.restorePersistedQueue([](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
        throw std::runtime_error("network_error");
        co_return PlayQueueController::ResolvedItems {};
    }));
    require(throwing.count() == 0 && stored() == saved && throwing.hasDeferredRestore(),
        "a throwing resolver keeps the snapshot untouched and arms deferred retry");
    PlayQueueController recovered(nullptr);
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
        PlayQueueController invalid(nullptr);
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
        PlayQueueController natural(nullptr);
        natural.setPersistenceDatabase(&database);
        QCoro::waitFor(natural.restorePersistedQueue(resolve));
        require(!natural.shuffled() && natural.currentIndex() == 3 && natural.repeatMode() == repeat,
            "natural playback order and other repeat modes also round-trip");
    }

    for (int cancellation = 0; cancellation < 4; ++cancellation) {
        database.saveSetting(key, saved);
        PlayQueueController pending(nullptr);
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
        SpoolTests::waitForEvent([&] { return requested; }, 5000);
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
        SpoolTests::waitForEvent([&] { return finished; }, qMax(0LL, 5000 - timeout.elapsed()));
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
    QCoro::Task<PlaybackSession> resolvePlayback(MovieItem, bool, bool, StreamChoice) override
    {
        co_return PlaybackSession {};
    }
    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString, QString) override
    {
        co_return std::vector<MediaSegment> {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackStart(PlaybackSession, double, int, bool) override
    {
        co_return {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackProgress(PlaybackSession, qint64, bool, double, int, bool) override
    {
        co_return {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackStopped(PlaybackSession, qint64, bool, double) override
    {
        co_return {};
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
        SpoolTests::waitForEvent([&] { return completedRequests != previous; }, 5000);
        require(completedRequests > previous, "episode context request completes");
    }
    QString requestedSeries;
    int completedRequests = 0;
    std::unique_ptr<QPromise<std::vector<MovieItem>>> pending;
};
} // namespace

namespace {
// The next episode starts by itself. Nobody chose to give up what waits.
void testSuccessorsKeepWaitingRows()
{
    QTemporaryDir directory;
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "successor database opens");
    const QString key = QStringLiteral("playback/localQueue");
    MovieItem completed = item(QStringLiteral("0123abcd:episode-1"), QStringLiteral("First"));
    completed.seriesId = QStringLiteral("0123abcd:series");
    completed.seasonNumber = 1;
    completed.episodeNumber = 1;
    MovieItem successor = completed;
    successor.id = QStringLiteral("0123abcd:episode-2");
    successor.episodeNumber = 2;
    const MovieItem waiting = item(QStringLiteral("89abcdef:b"), QStringLiteral("On a server that is off"));
    {
        PlayQueueController before(nullptr);
        before.setPersistenceDatabase(&database);
        require(before.playNow({ waiting, completed }, 1), "two accounts share the queue");
        before.flushPersistence();
    }
    EpisodeSource source;
    PlayQueueController queue(nullptr, &source);
    queue.setPersistenceDatabase(&database);
    QCoro::waitFor(queue.restorePersistedQueue([&](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
        co_return PlayQueueController::ResolvedItems { { completed }, true, { QStringLiteral("offline-account") } };
    }));
    queue.enqueueEpisodeSuccessors(completed);
    source.reply({ completed, successor });
    queue.flushPersistence();
    const auto rows = QJsonDocument::fromJson(QCoro::waitFor(database.loadSettingAsync(key)).toUtf8())
                          .object()
                          .value("items")
                          .toArray();
    require(queue.count() == 1 && queue.currentItem().id == successor.id && queue.hasDeferredRestore(),
        "the next episode plays while the other server is still off");
    require(rows.size() == 2 && rows.at(0).toObject().value("id") == successor.id
            && rows.at(1).toObject().value("id") == waiting.id,
        "what waits is saved behind it");
}

MovieItem episodeOf(const QString& show, int season, int number)
{
    auto entry = item(QStringLiteral("%1-%2x%3").arg(show).arg(season).arg(number), QStringLiteral("Episode"));
    entry.itemType = QStringLiteral("Episode");
    entry.seriesId = show;
    entry.seasonNumber = season;
    entry.episodeNumber = number;
    return entry;
}

std::vector<MovieItem> seasonOf(const QString& show, int season, int episodes)
{
    std::vector<MovieItem> rows;
    for (int number = 1; number <= episodes; ++number)
        rows.push_back(episodeOf(show, season, number));
    return rows;
}

MovieItem filmNamed(const QString& id)
{
    auto entry = item(id, id);
    entry.itemType = QStringLiteral("Movie");
    return entry;
}

// Any order of presses and endings follows the one rule: what plays, then what
// the viewer picked, one press after the other, then what comes by itself.
// SPOOL_QUEUE_SEEDS=5000 tries more of them.
void testAnyOrderOfPicksFollowsTheRule()
{
    const int seeds = std::max(300, qEnvironmentVariableIntValue("SPOOL_QUEUE_SEEDS"));
    const std::vector<MovieItem> first = seasonOf("show", 1, 6);
    const std::vector<MovieItem> second = seasonOf("show", 2, 4);
    const std::vector<MovieItem> other = seasonOf("other", 1, 3);
    for (int seed = 1; seed <= seeds; ++seed) {
        std::mt19937 random(seed);
        const auto below = [&random](int bound) { return int(random() % unsigned(bound)); };
        PlayQueueController queue(nullptr);
        std::vector<MovieItem> series = first;
        series.insert(series.end(), second.begin(), second.end());
        // Prepare a mixed list. Dropping one source must keep every other
        // occurrence in order, including the selected one under shuffle.
        auto mixedList = series;
        for (const auto& item : other)
            mixedList.insert(mixedList.begin() + below(int(mixedList.size())), item);
        auto list = queue.prepare(mixedList, below(int(mixedList.size())), below(2), false);
        const auto removed
            = [&](const QString& id) { return std::ranges::find(other, id, &MovieItem::id) != other.end(); };
        QStringList kept;
        for (int row : list.order) {
            if (!removed(list.rows[size_t(row)].id))
                kept.append(list.rows[size_t(row)].id);
        }
        const auto selected = list.rows[size_t(list.row())].id;
        list.prune(removed);
        require(queue.playList(std::move(list), false) == !removed(selected), "the selected source decides the start");
        if (!removed(selected)) {
            QStringList actual;
            for (const auto& row : queue.nowPlayingQueue())
                actual.append(row.itemId);
            require(actual == kept && queue.currentItem().id == selected, "removal preserves order and cursor");
        }
        queue.setShuffled(false);
        require(queue.playNow(series, below(6)), "a series plays");
        // Rows by their reporting ID, in the order they are to play.
        QStringList picks;
        QStringList autos;
        QSet<QString> watched;
        bool mixed = false;
        QStringList steps { QStringLiteral("seed %1").arg(seed) };
        const auto upcoming = [&queue] {
            QStringList rows;
            for (int position = queue.nowPlayingIndex() + 1; position < queue.count(); ++position)
                rows.append(queue.reportingEntryId(position));
            return rows;
        };
        const auto itemOf = [&queue](const QString& entry) { return queue.itemAt(queue.rowOf(entry)); };
        const auto check = [&](bool holds) {
            if (!holds) {
                const auto names = [&](const QStringList& entries) {
                    QStringList list;
                    for (const QString& entry : entries)
                        list.append(itemOf(entry).id
                            + (queue.isUserQueued(queue.rowOf(entry)) ? QStringLiteral("*") : QString()));
                    return list.join(u' ');
                };
                std::cerr << qPrintable(steps.join(QStringLiteral("; ")) + QStringLiteral("\nplays ")
                    + queue.currentItem().id + QStringLiteral("\ncomes ") + names(upcoming())
                    + QStringLiteral("\nwanted ") + names(picks) + QStringLiteral(" | ") + names(autos))
                          << std::endl;
            }
            require(holds, "the queue follows the rule");
        };
        autos = upcoming();
        int count = queue.count();
        for (int step = 0; step < 30; ++step) {
            const int kind = below(10);
            if (kind < 5) {
                const bool next = below(2);
                std::vector<MovieItem> items;
                switch (below(5)) {
                case 0:
                    items = below(2) ? first : second;
                    break;
                case 1:
                    items = other;
                    break;
                case 2:
                    items = { series[size_t(below(int(series.size())))] };
                    break;
                default:
                    items = { filmNamed(QStringLiteral("film-%1").arg(below(4))) };
                }
                steps.append((next ? QStringLiteral("next ") : QStringLiteral("add ")) + items.front().id + u'+'
                    + QString::number(items.size()));
                // What is queued moves, what plays stays, and the rest is new.
                QStringList block;
                QStringList wanted;
                int added = 0;
                for (const MovieItem& entry : items) {
                    const bool episode = entry.itemType == u"Episode";
                    if (episode && entry.id == queue.currentItem().id)
                        continue;
                    QString row;
                    for (const QString& candidate : picks + autos) {
                        if (episode && itemOf(candidate).id == entry.id)
                            row = candidate;
                    }
                    picks.removeAll(row);
                    autos.removeAll(row);
                    added += row.isEmpty();
                    block.append(row);
                    wanted.append(entry.id);
                }
                const int row = queue.pick(items, next);
                count += added;
                check(queue.count() == count);
                const QStringList now = upcoming();
                const int at = next ? 0 : int(picks.size());
                for (int i = 0; i < block.size(); ++i) {
                    const QString entry = now.value(at + i);
                    check(itemOf(entry).id == wanted.at(i) && (block.at(i).isEmpty() || block.at(i) == entry));
                    block[i] = entry;
                }
                check(row == (block.isEmpty() ? queue.currentIndex() : queue.rowOf(block.front())));
                picks = picks.mid(0, at) + block + picks.mid(at);
            } else if (kind == 5) {
                steps.append(QStringLiteral("shuffle"));
                const auto titles = [&queue] {
                    QSet<QString> ids;
                    for (int row = 0; row < queue.count(); ++row)
                        ids.insert(queue.itemAt(row).id);
                    return ids;
                };
                const QSet<QString> before = titles();
                queue.setShuffled(!queue.shuffled());
                check(titles() == before);
                count = queue.count();
                const QStringList now = upcoming();
                bool automatic = false;
                for (int row = 0; row < queue.count(); ++row)
                    automatic |= row != queue.currentIndex() && !queue.isUserQueued(row);
                // With nothing but picks, those are what is shuffled, and what
                // goes back into the order they were picked in.
                if (!automatic) {
                    picks = now;
                    mixed = queue.shuffled();
                } else if (std::exchange(mixed, false)) {
                    const QStringList kept = now.mid(0, picks.size());
                    check(QSet(kept.begin(), kept.end()) == QSet(picks.begin(), picks.end()));
                    picks = kept;
                }
                autos = now.mid(picks.size());
                QSet<QString> once { queue.currentItem().id };
                for (const QString& entry : std::as_const(picks))
                    once.insert(itemOf(entry).id);
                for (const QString& entry : std::as_const(autos)) {
                    check(!queue.isUserQueued(queue.rowOf(entry)) && !once.contains(itemOf(entry).id));
                    once.insert(itemOf(entry).id);
                }
            } else if (kind == 6) {
                steps.append(QStringLiteral("repeat"));
                queue.setRepeatMode(below(2) ? QStringLiteral("RepeatNone") : QStringLiteral("RepeatOne"));
            } else if (kind == 7) {
                const MovieItem marked = series[size_t(below(int(series.size())))];
                steps.append(QStringLiteral("mark ") + marked.id);
                UserState state;
                state.played = true;
                queue.applyUserState(marked.id, state);
                watched.insert(marked.id);
            } else {
                steps.append(QStringLiteral("end"));
                const QString before = queue.reportingEntryId(queue.nowPlayingIndex());
                const bool again = queue.repeatMode() == QStringLiteral("RepeatOne");
                if (!again && picks.isEmpty() && !queue.shuffled()) {
                    while (!autos.isEmpty() && watched.contains(itemOf(autos.front()).id))
                        autos.removeFirst();
                }
                QStringList& from = picks.isEmpty() ? autos : picks;
                const QString expected = again ? before : from.isEmpty() ? QString() : from.takeFirst();
                check(queue.advanceAfterCompletion() == !expected.isEmpty());
                if (expected.isEmpty())
                    break;
                check(queue.reportingEntryId(queue.nowPlayingIndex()) == expected);
            }
            check(upcoming() == picks + autos);
            std::set<QString> entries;
            for (int position = 0; position < queue.count(); ++position)
                entries.insert(queue.reportingEntryId(position));
            check(int(entries.size()) == count);
        }
    }
}

// A row chosen but not playing yet is current when the episode ends. The start
// that waits for the next episodes still has to hear that there are none.
void testSuccessorsAnswerForARowThatIsNotCurrent()
{
    MovieItem ended = item(QStringLiteral("episode-1"), QStringLiteral("First"));
    ended.seriesId = QStringLiteral("series");
    ended.seasonNumber = ended.episodeNumber = 1;
    MovieItem chosen = ended;
    chosen.id = QStringLiteral("episode-3");
    chosen.episodeNumber = 3;
    EpisodeSource source;
    PlayQueueController queue(nullptr, &source);
    require(queue.playNow({ ended, chosen }, 1), "another row is chosen");
    QStringList answers;
    QObject::connect(&queue, &PlayQueueController::successorLookupFinished, &queue,
        [&](bool ready) { answers << (ready ? QStringLiteral("next") : QStringLiteral("none")); });
    queue.enqueueEpisodeSuccessors(ended);
    source.reply({ ended, chosen });
    require(answers == QStringList { QStringLiteral("none") }, "the lookup answers once");
    require(queue.count() == 2 && queue.currentItem().id == chosen.id, "the chosen row stays");
}
}

SPOOL_TEST_MAIN("play-queue-controller")
{
    QCoreApplication app(argc, argv);
    testPersistence();
    {
        PlayQueueController queue(nullptr);
        auto film = item("film", "Film");
        film.itemType = "Movie";
        require(queue.playNow({ film, film }, 1), "queue accepts the same film twice");
        const QString first = queue.reportingEntryId(0);
        const QString second = queue.reportingEntryId(1);
        require(!first.isEmpty() && !second.isEmpty() && first != second && !queue.hasPlaylistItems(),
            "reports distinguish ordinary occurrences without turning them into group playlist items");
        require(queue.moveItem(1, 0) && queue.reportingEntryId(0) == second && queue.reportingEntryId(1) == first,
            "each occurrence keeps its identity when moved");
        require(queue.playNext(film) && queue.addToQueue({ film, film }, false) && queue.removeItem(2),
            "insert and remove occurrences around the playing row");
        queue.setShuffled(true);
        QSet<QString> ids;
        for (int i = 0; i < queue.count(); ++i)
            ids.insert(queue.reportingEntryId(i));
        require(queue.reportingEntryId(queue.nowPlayingIndex()) == second && !ids.contains(first)
                && !ids.contains(QString()) && ids.size() == queue.count(),
            "shuffle follows the playing occurrence and removed IDs are not reused");
        film.playlistItemId = "provider-row";
        queue.setShuffled(false);
        require(queue.playNow(film) && queue.addToQueue(film) && queue.reportingEntryId(0) == film.playlistItemId
                && queue.reportingEntryId(1) != film.playlistItemId,
            "a provider row keeps its identity and a second copy gets its own");
    }
    {
        PlayQueueController queue(nullptr);
        const auto ids = [&] {
            QStringList list;
            for (int row = 0; row < queue.count(); ++row)
                list.append(queue.itemAt(row).id);
            return list;
        };
        const auto episode = [](const QString& id, int number) {
            auto entry = item(id, id);
            entry.itemType = "Episode";
            entry.seriesId = "show";
            entry.seasonNumber = 1;
            entry.episodeNumber = number;
            return entry;
        };
        const auto film = [](const QString& id) {
            auto entry = item(id, id);
            entry.itemType = "Movie";
            return entry;
        };
        require(queue.playNow({ episode("e1", 1), episode("e2", 2), episode("e3", 3), episode("e4", 4) }, 1),
            "a series plays");
        require(queue.addToQueue(film("a")) && queue.addToQueue(std::vector { film("b"), film("c") }, false)
                && ids() == QStringList({ "e1", "e2", "a", "b", "c", "e3", "e4" }),
            "what the viewer queues comes in order before the episodes that follow by themselves");
        require(queue.itemBefore(2).id == "e2" && queue.itemBefore(4).id == "b" && queue.itemBefore(0).id.isEmpty(),
            "the queue says what a row plays after");
        require(queue.advanceAfterCompletion() && queue.currentItem().id == "a" && queue.addToQueue(film("d"))
                && ids() == QStringList({ "e1", "e2", "a", "b", "c", "d", "e3", "e4" }),
            "also while a queued film plays");
        const QString third = queue.entryId(6);
        require(queue.pick({ episode("e4", 4), episode("e3", 3) }, false) == 6 && queue.entryId(7) == third
                && ids() == QStringList({ "e1", "e2", "a", "b", "c", "d", "e4", "e3" }) && queue.isUserQueued(7),
            "episodes that follow anyway move up behind the other picks, in the order picked, and stay the same rows");
        require(queue.pick({ film("b") }, true) == 3 && queue.itemBefore(3).id == "a" && queue.itemBefore(5).id == "b"
                && ids() == QStringList({ "e1", "e2", "a", "b", "b", "c", "d", "e4", "e3" }),
            "the same film twice is two rows, and the queue tells which one was added");
        require(queue.playNow({ film("x"), episode("e1", 1), episode("e2", 2) }, 0) && queue.addToQueue(film("a"))
                && ids().last() == "a",
            "a list the viewer started is not taken for a series that goes on by itself");
        const auto playing = [&] {
            QStringList list;
            for (int position = queue.nowPlayingIndex(); position < queue.count(); ++position)
                list.append(queue.itemAt(queue.rowOf(queue.reportingEntryId(position))).id);
            return list;
        };
        const std::vector<MovieItem> show = seasonOf("show", 1, 9);
        require(queue.playNow(show, 0) && queue.addToQueue(film("a")), "a film waits before a series is shuffled");
        queue.setShuffled(true);
        require(queue.addToQueue(film("b")) && queue.addToQueue({ show[4], show[3] }, false)
                && playing().mid(0, 5) == QStringList({ show[0].id, "a", "b", show[4].id, show[3].id })
                && queue.count() == 11,
            "shuffled, the picks still come before the series, in the order picked");
        queue.setShuffled(false);
        require(playing().mid(0, 5) == QStringList({ show[0].id, "a", "b", show[4].id, show[3].id }),
            "and once more in order");
        UserState seen;
        seen.played = true;
        require(queue.playNow(show, 0) && queue.addToQueue(film("a")) && queue.advanceAfterCompletion(),
            "a queued film plays");
        queue.applyUserState(show[1].id, seen);
        require(queue.advanceAfterCompletion() && queue.currentItem().id == show[2].id,
            "after it the series skips what was watched meanwhile");
    }
    {
        PlayQueueController album(nullptr);
        auto first = item("one", "First");
        first.itemType = "Audio";
        first.albumId = "record";
        first.album = "Record";
        first.episodeNumber = 1;
        auto second = first;
        second.id = "two";
        second.episodeNumber = 2;
        require(album.playNow(first) && !album.albumInOrder(), "one song uses track gain");
        require(!album.hasMultipleMusicTracks(), "one song keeps seek controls");
        auto book = second;
        book.itemType = "AudioBook";
        require(
            album.playNow({ first, book }, 0) && !album.hasMultipleMusicTracks(), "a book is not a second music track");
        require(album.playNow({ first, second }, 0) && album.albumInOrder(), "one ordered album");
        require(album.hasMultipleMusicTracks(), "two songs get track controls");
        album.setShuffled(true);
        require(!album.albumInOrder(), "shuffled album uses track gain");
        album.setShuffled(false);
        require(album.moveItem(1, 0) && !album.albumInOrder(), "reordered tracks use track gain");
        second.albumId = "other";
        require(album.playNow({ first, second }, 0) && !album.albumInOrder(), "mixed albums use track gain");
        second.albumId = first.albumId;
        first.album.clear();
        second.album.clear();
        require(album.playNow({ first, second }, 0) && !album.albumInOrder(), "loose songs of a folder are no album");
        first.albumId.clear();
        second.albumId.clear();
        require(album.playNow({ first, second }, 0) && !album.albumInOrder(), "no album identity is not an album");
    }
    testSuccessorsKeepWaitingRows();
    testSuccessorsAnswerForARowThatIsNotCurrent();
    testAnyOrderOfPicksFollowsTheRule();

    PlayQueueController queue(nullptr);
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
    queue.applyUserState(QStringLiteral("b"), { .resumeTicks = 350'000'000 });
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
    PlayQueueController episodicQueue(nullptr, &source);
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
    {
        MovieItem third = laterSeason;
        third.played = true;
        const std::vector<MovieItem> run { completed, successor, third };
        require(episodicQueue.playNow(run, 0) && episodicQueue.addToQueue(third)
                && episodicQueue.advanceAfterCompletion() && episodicQueue.currentItem().id == third.id
                && episodicQueue.advanceAfterCompletion() && episodicQueue.currentItem().id == successor.id,
            "the picked episode plays before the rest of the series");
        episodicQueue.enqueueEpisodeSuccessors(successor);
        source.reply(run);
        require(episodicQueue.currentItem().id == successor.id, "a previously watched pick cannot play twice");
    }
    MovieItem otherViewer = successor;
    otherViewer.id = QStringLiteral("89abcdef:episode-2");
    otherViewer.seriesId = QStringLiteral("89abcdef:series");
    MovieItem watched = successor;
    watched.id = QStringLiteral("0123abcd:watched");
    watched.played = true;
    require(episodicQueue.playNow({ completed, watched, laterSeason }, 0) && episodicQueue.advanceAfterCompletion()
            && episodicQueue.currentItem().id == watched.id && episodicQueue.advanceAfterCompletion()
            && episodicQueue.currentItem().id == laterSeason.id,
        "even in a partly watched series a rewatch continues in order");
    require(episodicQueue.playNow({ completed, successor, laterSeason }, 0), "three episodes start unwatched");
    episodicQueue.applyUserState(successor.id, { .played = true });
    require(episodicQueue.advanceAfterCompletion() && episodicQueue.currentItem().id == laterSeason.id,
        "automatic playback skips a newly watched episode");
    // The viewer fell asleep and goes back, in the credits of the last one.
    for (const bool previous : { false, true }) {
        MovieItem third = successor;
        third.id = QStringLiteral("0123abcd:episode-3");
        third.episodeNumber = 3;
        require(episodicQueue.playNow({ completed, successor, third, laterSeason }, 0), "a season plays");
        for (const auto& id : { completed.id, successor.id }) {
            episodicQueue.applyUserState(id, { .played = true });
            require(episodicQueue.advanceAfterCompletion(), "one after the other");
        }
        if (previous)
            require(episodicQueue.previous() && episodicQueue.previous(), "back by Previous");
        else
            require(episodicQueue.playAt(0), "back from the list");
        episodicQueue.applyUserState(third.id, { .played = true });
        require(episodicQueue.advanceAfterCompletion() && episodicQueue.currentItem().id == successor.id
                && episodicQueue.advanceAfterCompletion() && episodicQueue.currentItem().id == third.id,
            "the episodes come again in order");
        const auto watchThird = [&] {
            episodicQueue.applyUserState(third.id, { .played = false });
            episodicQueue.applyUserState(third.id, { .played = true });
        };
        require(episodicQueue.playAt(0) && episodicQueue.advanceAfterCompletion(), "once more from the first");
        watchThird();
        require(episodicQueue.advanceAfterCompletion() && episodicQueue.currentItem().id == laterSeason.id,
            "one watched elsewhere since is still skipped");
        require(episodicQueue.playAt(0), "and again");
        watchThird();
        require(episodicQueue.next() && episodicQueue.advanceAfterCompletion()
                && episodicQueue.currentItem().id == third.id,
            "but not after Next by hand");
    }
    {
        QTemporaryDir directory;
        DatabaseManager database;
        require(database.initialize(directory.filePath("cache.sqlite")), "a queue database opens");
        PlayQueueController before(nullptr);
        before.setPersistenceDatabase(&database);
        before.playNow({ completed, successor, laterSeason }, 0);
        before.flushPersistence();
        PlayQueueController after(nullptr);
        after.setPersistenceDatabase(&database);
        QCoro::waitFor(after.restorePersistedQueue([&](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
            co_return PlayQueueController::ResolvedItems { { completed, successor, laterSeason }, false };
        }));
        after.applyUserState(successor.id, { .played = true });
        require(after.advanceAfterCompletion() && after.currentItem().id == laterSeason.id,
            "an episode watched since queue restoration is skipped");
        PlayQueueController manual(nullptr);
        manual.setPersistenceDatabase(&database);
        require(manual.playNow({ completed, laterSeason, watched }, 0) && manual.moveItem(2, 1)
                && manual.itemAt(manual.advanceIndex()).id == watched.id,
            "a hand-ordered queue still offers the watched episode");
        manual.flushPersistence();
        PlayQueueController restored(nullptr);
        restored.setPersistenceDatabase(&database);
        QCoro::waitFor(
            restored.restorePersistedQueue([&](QStringList) -> QCoro::Task<PlayQueueController::ResolvedItems> {
                co_return PlayQueueController::ResolvedItems { { completed, watched, laterSeason }, false };
            }));
        require(restored.advanceAfterCompletion() && restored.currentItem().id == watched.id,
            "the viewer's order still counts after a restart");
    }
    require(episodicQueue.playNow({ laterSeason, otherViewer, watched, successor, completed }, 4),
        "manual queue order can differ from chronological Next Up");
    require(episodicQueue.nextUnplayedEpisode(completed).id == successor.id,
        "Next Up selects the nearest unplayed chronological episode from this scoped series, not queue order");
    MovieItem special = completed;
    special.id = QStringLiteral("0123abcd:special");
    special.seasonNumber = 0;
    require(episodicQueue.nextUnplayedEpisode(special).id.isEmpty(), "a special does not predict the next episode");
    episodicQueue.applyUserState(successor.id, { .played = true });
    require(episodicQueue.itemAt(3).played && episodicQueue.itemAt(3).resumeTicks == 0
            && episodicQueue.get(3).value(QStringLiteral("played")).toBool(),
        "completion must clear queue progress and publish watched state to item-details consumers");
    require(episodicQueue.nextUnplayedEpisode(completed).id == laterSeason.id,
        "a completed queue episode must not remain eligible as the nearest unplayed successor");
    require(!episodicQueue.itemAt(1).played, "completion must not change another account's queued episode");
    episodicQueue.applyUserState(successor.id, { .played = false });
    require(!episodicQueue.get(3).value(QStringLiteral("played")).toBool()
            && episodicQueue.nextUnplayedEpisode(completed).id == successor.id,
        "mark unwatched must restore queue successor eligibility without stale progress");
    MovieItem extra = successor;
    extra.id = QStringLiteral("0123abcd:extra");
    extra.seasonNumber = -1;
    require(episodicQueue.playNow({ laterSeason, extra }, 0)
            && episodicQueue.nextUnplayedEpisode(laterSeason).id == extra.id,
        "an unknown season follows the numbered seasons");
    MovieItem unavailable = successor;
    unavailable.id = QStringLiteral("0123abcd:missing");
    unavailable.itemType = QStringLiteral("Series");
    episodicQueue.playNow(completed);
    episodicQueue.enqueueEpisodeSuccessors(completed);
    source.reply({ completed, watched, laterSeason });
    require(episodicQueue.currentItem().id == watched.id, "new context retains a previously watched episode");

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

    // Multi-episode range & shared-file deduplication in PlayQueueController.
    {
        EpisodeSource multiSource;
        PlayQueueController multiQueue(nullptr, &multiSource);

        MovieItem ep1 = item(QStringLiteral("acc:ep-1"), QStringLiteral("Part One"));
        ep1.seriesId = QStringLiteral("acc:series");
        ep1.seasonNumber = 1;
        ep1.episodeNumber = 1;
        ep1.mediaFileId = QStringLiteral("acc:file:1-2");
        ep1.runtimeTicks = 2'000'000'000;

        MovieItem ep2 = ep1;
        ep2.id = QStringLiteral("acc:ep-2");
        ep2.episodeNumber = 2;
        ep2.title = QStringLiteral("Part Two");

        MovieItem ep3 = ep1;
        ep3.id = QStringLiteral("acc:ep-3");
        ep3.episodeNumber = 3;
        ep3.title = QStringLiteral("Aftermath");
        ep3.mediaFileId = QStringLiteral("acc:file:3");

        // Starting playback on the second split item collapses E1+E2 into one
        // queue row and lands directly on it, followed by E3 (no replay).
        require(multiQueue.playNow({ ep1, ep2, ep3 }, 1), "playNow should collapse split shared-file episodes");
        require(multiQueue.count() == 2 && multiQueue.currentIndex() == 0,
            "shared-file episodes collapse to one queue row and map startIndex to it");
        const MovieItem collapsed = multiQueue.currentItem();
        require(collapsed.episodeNumber == 1 && collapsed.episodeNumberEnd == 2
                && collapsed.coveredItemIds == QStringList({ ep1.id, ep2.id })
                && multiQueue.get(0).value(QStringLiteral("episodeCode")).toString()
                    == QStringLiteral("S01E01\u2013E02"),
            "collapsed queue row exposes the episode range and covered IDs");
        require(multiQueue.nextUnplayedEpisode(collapsed).id == ep3.id,
            "nextUnplayedEpisode advances past the full multi-episode range to E03");

        // Queuing another split item for the same file must not duplicate the row.
        require(multiQueue.addToQueue(ep2) && multiQueue.count() == 2,
            "addToQueue deduplicates an episode sharing mediaFileId with an existing queue entry");
        require(multiQueue.playNext(ep2) && multiQueue.count() == 2,
            "playNext deduplicates an episode sharing mediaFileId with an existing queue entry");

        // Played updates on a collapsed row require every covered episode ID to be played.
        multiQueue.applyUserState(ep2.id, { .played = true });
        require(!multiQueue.itemAt(0).played && multiQueue.itemAt(0).playedCoveredItemIds.contains(ep2.id),
            "marking only one covered episode played leaves the collapsed queue row unplayed");
        multiQueue.applyUserState(ep1.id, { .played = true });
        require(multiQueue.itemAt(0).played && multiQueue.itemAt(0).resumeTicks == 0,
            "marking all covered episodes played marks the collapsed queue row played");
        multiQueue.applyUserState(ep2.id, { .played = false });
        require(!multiQueue.itemAt(0).played, "unwatching a covered episode marks the collapsed queue row unplayed");

        // Cross-season split items sharing a file stay separate rows and next-episode never skips S02E02..S02E10.
        MovieItem s01e10 = item(QStringLiteral("acc:s1e10"), QStringLiteral("Season 1 Finale"));
        s01e10.seriesId = QStringLiteral("acc:cross");
        s01e10.seasonNumber = 1;
        s01e10.episodeNumber = 10;
        s01e10.mediaFileId = QStringLiteral("acc:file:cross-season");

        MovieItem s02e01 = s01e10;
        s02e01.id = QStringLiteral("acc:s2e01");
        s02e01.seasonNumber = 2;
        s02e01.episodeNumber = 1;
        s02e01.title = QStringLiteral("Season 2 Premiere");

        MovieItem s02e02 = s02e01;
        s02e02.id = QStringLiteral("acc:s2e02");
        s02e02.episodeNumber = 2;
        s02e02.title = QStringLiteral("Season 2 Episode 2");
        s02e02.mediaFileId = QStringLiteral("acc:file:s2e02");

        MovieItem s02e11 = s02e02;
        s02e11.id = QStringLiteral("acc:s2e11");
        s02e11.episodeNumber = 11;
        s02e11.title = QStringLiteral("Season 2 Episode 11");
        s02e11.mediaFileId = QStringLiteral("acc:file:s2e11");

        require(
            multiQueue.playNow({ s01e10, s02e01, s02e02, s02e11 }, 0), "playNow accepts cross-season split episodes");
        require(multiQueue.count() == 4 && multiQueue.itemAt(0).episodeCode() == QStringLiteral("S01E10")
                && multiQueue.itemAt(1).episodeCode() == QStringLiteral("S02E01"),
            "cross-season split episodes stay separate queue rows instead of forming S02E01-E10");
        require(multiQueue.nextUnplayedEpisode(s01e10).id == s02e02.id,
            "nextUnplayedEpisode after S01E10 skips the shared-file S02E01 without skipping S02E02");
        require(multiQueue.nextUnplayedEpisode(s02e01).id == s02e02.id,
            "nextUnplayedEpisode after S02E01 advances directly to S02E02");

        // Jellyfin-style single item with episodeNumberEnd skips past covered numbers
        // even if a stray item for E02 exists in the queue.
        MovieItem jfRange = item(QStringLiteral("jf:ep-1-2"), QStringLiteral("Double Premiere"));
        jfRange.seriesId = QStringLiteral("jf:series");
        jfRange.seasonNumber = 1;
        jfRange.episodeNumber = 1;
        jfRange.episodeNumberEnd = 2;
        MovieItem strayE2 = item(QStringLiteral("jf:ep-2"), QStringLiteral("Stray Two"));
        strayE2.seriesId = jfRange.seriesId;
        strayE2.seasonNumber = 1;
        strayE2.episodeNumber = 2;
        MovieItem jfE3 = item(QStringLiteral("jf:ep-3"), QStringLiteral("Episode Three"));
        jfE3.seriesId = jfRange.seriesId;
        jfE3.seasonNumber = 1;
        jfE3.episodeNumber = 3;
        require(multiQueue.playNow({ jfRange, strayE2, jfE3 }, 0), "queue accepts ranged and follow-up episodes");
        require(multiQueue.nextUnplayedEpisode(jfRange).id == jfE3.id,
            "nextUnplayedEpisode skips past episodeNumberEnd to the first episode after the range");

        // Successor expansion also skips past covered range and deduplicates shared files.
        int multiReady = 0;
        QObject::connect(&multiQueue, &PlayQueueController::successorLookupFinished, &multiQueue,
            [&](bool available) { multiReady += available; });
        require(multiQueue.playNow(jfRange), "isolated ranged episode starts without successors");
        multiQueue.enqueueEpisodeSuccessors(jfRange);
        multiSource.reply({ jfRange, strayE2, jfE3 });
        require(multiReady == 1 && multiQueue.count() == 1 && multiQueue.currentItem().id == jfE3.id,
            "enqueueEpisodeSuccessors skips covered episodes and advances to E03");

        // A queued episode joins only a row that is playing or still to play.
        // A file in played history is queued again, so playNext always moves
        // something, and a Plex split item behaves like a Jellyfin re-add.
        MovieItem later = item(QStringLiteral("acc:ep-5"), QStringLiteral("Later"));
        later.seriesId = ep1.seriesId;
        later.seasonNumber = 1;
        later.episodeNumber = 5;
        later.mediaFileId = QStringLiteral("acc:file:5");
        require(multiQueue.playNow({ ep1, ep3, later }, 1) && multiQueue.currentIndex() == 1,
            "queue starts after a played split item");
        require(multiQueue.playNext(ep2) && multiQueue.count() == 4 && multiQueue.itemAt(2).id == ep2.id
                && multiQueue.itemAt(0).episodeNumberEnd == 0 && multiQueue.itemAt(0).coveredItemIds.isEmpty(),
            "playNext of a sibling whose file is in played history queues it after the playing row");
        require(multiQueue.addToQueue(ep1) && multiQueue.count() == 4
                && multiQueue.itemAt(2).coveredItemIds == QStringList({ ep1.id, ep2.id })
                && multiQueue.itemAt(0).coveredItemIds.isEmpty(),
            "re-adding the played split item joins its file's upcoming row, not the history row");
        require(multiQueue.playNext(later) && multiQueue.count() == 4 && multiQueue.itemAt(2).id == later.id
                && multiQueue.itemAt(3).episodeNumberEnd == 2,
            "playNext of an episode queued further on moves that row up to play next");

        require(multiQueue.playNow({ jfE3, later, jfRange }, 0), "Jellyfin-style queue starts");
        require(multiQueue.addToQueue(jfRange) && multiQueue.count() == 3,
            "re-adding an upcoming Jellyfin episode joins its row, as a Plex split item does");
        require(multiQueue.playNext(jfRange) && multiQueue.count() == 3 && multiQueue.itemAt(1).id == jfRange.id,
            "playNext of an upcoming Jellyfin episode moves it up instead of duplicating it");

        // Explicit playlists with repeated occurrences of the same item ID (distinct entryIds) stay intact.
        MovieItem repeatA = ep1;
        repeatA.playlistItemId = QStringLiteral("pl-1");
        MovieItem repeatB = ep1;
        repeatB.playlistItemId = QStringLiteral("pl-2");
        require(multiQueue.playNow({ repeatA, repeatB }, 0) && multiQueue.count() == 2,
            "distinct playlist occurrences of the same item ID are preserved");
    }

    return EXIT_SUCCESS;
}
