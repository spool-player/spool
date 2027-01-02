// What Spool saved before, it still reads: tests/fixtures/state holds one
// sample of every saved format. Changing a format adds a sample, it never edits
// one. Newer and damaged files are never overwritten.
#include "../providers/ProviderFixture.h"
#include "TestLock.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/AccountCleanup.h"
#include "app/DownloadManager.h"
#include "app/PlayOutbox.h"
#include "app/SettingsController.h"
#include "app/SettingsSyncController.h"
#include "cache/DatabaseManager.h"
#include "cache/StateCopy.h"
#include "common/FileLock.h"
#include "common/PrivateFile.h"
#include "common/StateFile.h"
#include "diagnostics/Diagnostics.h"
#include "media/MediaTypes.h"
#include "models/WatchHistoryModel.h"
#include "platform/CredentialStore.h"
#include "platform/PlatformPaths.h"
#include "platform/common/CredentialStoreFileBackend.h"
#include "player/AudioFilters.h"
#include "player/PlayQueueController.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderStore.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QProcess>
#include <QSaveFile>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QTimeZone>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <future>
#include <optional>
#include <qcoro/qcorotask.h>
#include <thread>

#ifdef Q_OS_UNIX
#include <csignal>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace Qt::StringLiterals;
using namespace Spool;

namespace Spool {
struct StateFileTestAccess {
    static bool save(const StateFile& file, const QJsonObject& changed, const std::function<bool(QSaveFile&)>& commit)
    {
        return file.saveWith(changed, commit);
    }
};
}

namespace {
using SpoolTests::require;

// DownloadManager::restore leaves the inventory alone on tvOS, where
// televisionFolders() cannot supply a removable drive.
#ifdef Q_OS_TVOS
constexpr bool hasDownloads = false;
#else
constexpr bool hasDownloads = true;
#endif

const QString account = u"0123abcd-0000-4000-8000-000000000001"_s;

QByteArray read(const QString& path)
{
    QFile file(path);
    const bool opened = file.open(QIODevice::ReadOnly);
    const QByteArray bytes = opened ? file.readAll() : QByteArray {};
    require(opened && file.error() == QFileDevice::NoError,
        qPrintable(u"read a saved file %1: %2"_s.arg(path, file.errorString())));
    return bytes;
}

void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "write a saved file");
}

QByteArray sample(const char *name)
{
    return read(SpoolTests::fixturePath("tests/fixtures/state/") + QString::fromLatin1(name));
}

QStringList setAside(const QString& directory, const QString& name)
{
    return QDir(directory).entryList({ name + u".unreadable-*"_s }, QDir::Files, QDir::Name);
}

MovieItem film()
{
    MovieItem item;
    item.id = u"0123abcd:film"_s;
    item.title = u"Example Film"_s;
    return item;
}

QVariant field(const WatchHistoryModel& history, int row, WatchHistoryModel::Role role)
{
    return history.data(history.index(row), role);
}

void replacingState(const QString& directory)
{
    const QString path = QDir(directory).filePath(u"shared.json"_s);
    const QJsonObject first { { u"version"_s, 1 } };
    const QJsonObject next { { u"version"_s, 1 }, { u"saved"_s, true } };
    // QSaveFile rejects a directory at open, so block just the rename on each
    // attempt until the destination becomes available.
    int attempts = 0;
    const auto blocked = [&](QSaveFile& pending) {
        ++attempts;
        require(QDir().mkdir(path), "block the replacement after opening the temporary file");
        const bool saved = pending.commit();
        require(!saved && pending.error() == QFileDevice::RenameError, "only the rename failed");
        require(QDir().rmdir(path), "let the next temporary file open");
        return saved;
    };
    require(CredentialStore::FileBackend::saveToPath(path, u"fixture"_s,
                [&](QSaveFile& pending) { return attempts == 0 ? blocked(pending) : pending.commit(); }),
        "a briefly blocked credential replacement succeeds");
    QFile credential(path);
    require(
        credential.open(QIODevice::ReadOnly) && credential.readAll() == "fixture", "the whole credential was saved");
    credential.close();
    require(QFile::remove(path), "make room for the state file");
    attempts = 0;
    require(StateFileTestAccess::save(StateFile::open(path, 1), first,
                [&](QSaveFile& pending) {
                    // A disk so slow that one try takes longer than all pauses.
                    if (attempts == 0)
                        std::this_thread::sleep_for(std::chrono::milliseconds(250));
                    return attempts < 3 ? blocked(pending) : pending.commit();
                }),
        "a briefly blocked replacement succeeds");
    require(StateFile::read(path, 1).root == first, "the whole document was saved");

    // A QFile reader denies replacement on Windows. On Unix the open handle
    // can continue reading the old file while the new one takes its place.
    std::promise<void> opened;
    std::thread reader([&] {
        QFile held(path);
        require(held.open(QIODevice::ReadOnly), "a second window opens the saved file");
        opened.set_value();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        require(QJsonDocument::fromJson(held.readAll()).object() == first, "the reader keeps its own snapshot");
    });
    opened.get_future().wait();
    const bool saved = StateFile::open(path, 1).save(next);
    reader.join();
    require(saved && StateFile::read(path, 1).root == next, "a reader does not lose another window's save");

    require(QFile::remove(path), "make room for the persistent blocker");
    attempts = 0;
    require(!StateFileTestAccess::save(StateFile::open(path, 1), next, blocked) && attempts == 5,
        "a persistent replacement error is reported after five tries");

    attempts = 0;
    const bool cancelled = StateFileTestAccess::save(StateFile::open(path, 1), next, [&](QSaveFile& pending) {
        ++attempts;
        pending.cancelWriting();
        return pending.commit();
    });
    require(!cancelled && attempts == 1, "a write error is not retried");
}

void historyRules(const QString& directory)
{
    const QString name = u"watch-history.json"_s;
    const QString path = QDir(directory).filePath(name);
    const auto play = [](WatchHistoryModel& history) {
        history.setAccounts({ account }, { account });
        history.record(account, film(), 100, 200, false);
        history.record(account, film(), 200, 200, true);
    };

    const QByteArray newer = R"({"version":99,"entries":{"shape":"unknown"}})";
    write(path, newer);
    {
        WatchHistoryModel history(path);
        QStringList notices;
        int failures = 0;
        QObject::connect(&history, &WatchHistoryModel::savedHistoryLocked, &history,
            [&](const QString& notice) { notices.append(notice); });
        QObject::connect(&history, &WatchHistoryModel::saveFailed, &history, [&] { ++failures; });
        require(!history.hasHistory(), "a newer watch history starts empty");
        play(history);
        require(history.resumePosition(account, film().id) == 0, "this session still remembers what it played");
        history.setAccounts({}, {});
        require(
            !history.clearAccount(account), "what a newer version saved for a removed viewer is still to be cleared");
        history.clearAll();
        require(notices.size() == 1 && notices.front().contains(u"newer version"_s) && failures == 0,
            "the viewer is told once that the history was left unchanged");
    }
    require(read(path) == newer && setAside(directory, name).isEmpty(), "a newer watch history is left untouched");

    QFile::remove(path);
    {
        WatchHistoryModel history(path);
        play(history);
        write(path, newer);
        MovieItem another = film();
        another.id = u"0123abcd:another"_s;
        history.record(account, another, 9'000'000'000, 36'000'000'000, false);
        require(history.resumePosition(account, another.id) == 9'000'000'000, "playing on still works");
    }
    require(read(path) == newer, "what a newer Spool saves while this one runs is left untouched");

    // A folder in its place stands for a file that cannot be read for a moment.
    QFile::remove(path);
    require(QDir().mkpath(path), "block the watch history");
    {
        WatchHistoryModel history(path);
        play(history);
        require(QDir().rmdir(path) && !QFile::exists(path), "the way is free");
        auto another = film();
        another.id = u"0123abcd:another"_s;
        history.record(account, another, 100, 200, false);
        WatchHistoryModel reread(path);
        reread.setAccounts({ account }, { account });
        require(reread.rowCount() == 2, "a history that could not be read at the start is saved later");
    }
    QFile::remove(path);
    {
        WatchHistoryModel history(path);
        int failures = 0;
        QObject::connect(&history, &WatchHistoryModel::saveFailed, &history, [&] { ++failures; });
        history.setAccounts({ account }, { account });
        require(QDir().mkpath(path), "block the watch history");
        history.record(account, film(), 100, 200, false);
        history.record(account, film(), 150, 200, false);
        require(failures == 1 && QDir().rmdir(path), "a persistent save failure is reported only once");
        play(history);
        require(failures == 1 && QFile::exists(path), "the next save works again");
    }

    // A copy from a clock that was ahead must not push out the one just made.
    write(path + u".unreadable-29990101T000000000Z"_s, "ahead");
    for (const QByteArray& damaged : { QByteArray("{\"version\":1,"), QByteArray(), QByteArray("{\"entries\":[]}"),
             QByteArray("{\"version\":\"1\"}"), QByteArray("[1]") }) {
        write(path, damaged);
        {
            WatchHistoryModel history(path);
            play(history);
        }
        const QStringList copies = setAside(directory, name);
        require(!copies.isEmpty() && copies.size() <= StateFile::MaxSetAside
                && std::ranges::any_of(
                    copies, [&](const QString& copy) { return read(QDir(directory).filePath(copy)) == damaged; }),
            "a damaged watch history is set aside, and three copies are kept");
        WatchHistoryModel reloaded(path);
        reloaded.setAccounts({ account }, { account });
        require(reloaded.rowCount() == 1, "a new watch history is written after the damaged one");
    }
    require(setAside(directory, name).size() == StateFile::MaxSetAside, "older damaged copies are removed");
}

// Mobile rejects arbitrary local paths. Change the app storage root so resetting
// the folder really changes the list, even when it was empty.
void changeDownloadFolder(DownloadManager& downloads, const QString& directory)
{
    const auto previous = qgetenv("SPOOL_DATA_HOME");
    qputenv("SPOOL_DATA_HOME", directory.toUtf8());
    downloads.resetDestination();
    qputenv("SPOOL_DATA_HOME", previous);
}

void downloadRules(SourceHub& hub, const QString& directory)
{
    const QString name = u"downloads.json"_s;
    const QString path = QDir(directory).filePath(name);
    const QByteArray newer = R"({"version":99,"jobs":{"shape":"unknown"}})";
    write(path, newer);
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
        require(downloads.problem().contains(u"newer version"_s) && !downloads.lostNotice().isEmpty(),
            "a newer download list is reported");
        const QString destination = downloads.destination();
        downloads.setEnabled(false);
        downloads.setEnabled(true);
        require(downloads.problem().contains(u"newer version"_s), "turning downloads on keeps the report");
        QStringList toasts;
        QObject::connect(&downloads, &DownloadManager::toastRequested, &downloads,
            [&](const QString& message, bool) { toasts.append(message); });
        downloads.start(film().id, { { u"id"_s, u"original"_s } });
        require(toasts == QStringList { downloads.problem() } && downloads.problem().contains(u"newer version"_s),
            "a download is refused with the reason");
        require(downloads.jobs().isEmpty(), "no download starts that could not be remembered");
        downloads.setDestination(QUrl::fromLocalFile(QDir(directory).filePath(u"elsewhere"_s)));
        downloads.resetDestination();
        downloads.clearFinished();
        require(downloads.destination() == destination, "the download folder cannot change while the list is locked");
    }
    require(read(path) == newer && setAside(directory, name).isEmpty(), "a newer download list is left untouched");

    QFile::remove(path);
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
        write(path, newer);
        downloads.clearFinished();
    }
    require(read(path) == newer, "a list a newer Spool saves while this one runs is left untouched");

    const QByteArray damaged = "{\"version\":2,\"jobs\":[";
    write(path, damaged);
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
        require(downloads.problem().isEmpty(), "a damaged download list does not block downloads");
        require(downloads.lostNotice().contains(downloads.destination()), "the empty list says where the files are");
    }
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
        require(!downloads.lostNotice().isEmpty(), "and says so again at the next start");
        changeDownloadFolder(downloads, directory);
        require(downloads.lostNotice().isEmpty(), "until a new list is saved");
    }
    const QStringList copies = setAside(directory, name);
    require(copies.size() == 1 && read(QDir(directory).filePath(copies.front())) == damaged,
        "a damaged download list is set aside");
    require(QJsonDocument::fromJson(read(path)).object().value("version").toInt() == 2,
        "a new download list is written after the damaged one");
}

void downloadSamples(SourceHub& hub, const QString& directory)
{
    const QString list = QDir(directory).filePath(u"downloads.json"_s);
    write(list, sample("downloads-1.json"));
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::Storage::Selectable);
        const QVariantMap job = downloads.statusFor(u"0123abcd:film"_s);
        require(downloads.jobs().size() == 1 && job.value(u"title"_s) == u"Example Film"_s
                && job.value(u"state"_s) == u"paused"_s && job.value(u"total"_s).toLongLong() == 2048,
            "download list version 1 loads");
#ifdef Q_OS_UNIX
        require(downloads.destination() == u"/example/downloads"_s, "version 1 keeps the download folder");
#endif
    }
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    write(list, sample("downloads-2-pending.json"));
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::Storage::Selectable);
        require(downloads.checkingDestination() && downloads.destination() == u"/example/pending"_s
                && downloads.statusFor(u"0123abcd:pending"_s).value("state") == "queued",
            "version 2 rechecks an unfinished folder choice before resuming");
    }
#endif
    write(list, sample("downloads-2.json"));
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::Storage::Selectable);
        const QVariantMap episode = downloads.statusFor(u"0123abcd:episode-1"_s);
        require(downloads.jobs().size() == 2 && episode.value(u"state"_s) == u"queued"_s
                && episode.value(u"total"_s).toLongLong() == 2048,
            "download list version 2 loads, and an interrupted download goes on by itself");
        require(downloads.statusFor(u"0123abcd:episode-2"_s).value(u"id"_s) == episode.value(u"id"_s),
            "a download still covers every episode in its file");
        downloads.setMetered(true);
        SpoolTests::waitUntil(
            [&] { return !downloads.statusFor(u"0123abcd:gone"_s).value(u"error"_s).toString().isEmpty(); },
            "the unavailable drive answers");
        const QVariantMap gone = downloads.statusFor(u"0123abcd:gone"_s);
        require(gone.value(u"state"_s) == u"complete"_s
                && gone.value(u"error"_s).toString().contains(u"Drive not connected"_s),
            "a missing download stays complete with an availability notice");
        require(downloads.statusFor(u"0123abcd:episode-1"_s).value(u"waiting"_s) == u"wifi"_s,
            "an interrupted download does not go on over mobile data");
    }

    // Many downloads with long descriptions: large, not damaged.
    auto large = QJsonDocument::fromJson(sample("downloads-2.json")).object();
    large.insert("note", QString(20 * 1024 * 1024, u'x'));
    write(list, QJsonDocument(large).toJson());
    require(DownloadManager(&hub, directory, nullptr, nullptr, DownloadManager::localStorage()).jobs().size() == 2
            && setAside(directory, u"downloads.json"_s).isEmpty(),
        "a large download list loads");

    write(list, sample("downloads-2-season.json"));
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
        downloads.setMetered(true);
        const QVariantMap asked = downloads.statusFor(u"0123abcd:episode-3"_s);
        const QVariantMap paused = downloads.statusFor(u"0123abcd:episode-4"_s);
        require(asked.value(u"title"_s) == u"Example Show \u00B7 S01E03 \u00B7 Harbour"_s
                && asked.value(u"state"_s) == u"queued"_s && asked.value(u"waiting"_s).toString().isEmpty(),
            "a season's download goes on, on mobile data if it was asked for there");
        require(paused.value(u"state"_s) == u"paused"_s, "what the viewer paused stays paused");
    }

    write(list, sample("downloads-2-answer.json"));
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
        downloads.remove(u"no such download"_s);
        downloads.resetDestination();
        const auto row = QJsonDocument::fromJson(read(list)).object().value("jobs").toArray().first().toObject();
        require(row.value("answer").toObject() == QJsonObject { { "variantId", "edition-2" } },
            "the version that was chosen survives a restart and a save");
    }

    write(list, sample("downloads-2-part.json"));
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
        downloads.resetDestination();
        const auto row = QJsonDocument::fromJson(read(list)).object().value("jobs").toArray().first().toObject();
        require(
            row.value("partOf") == "cf0f18793ba5712c5efe371d8acd68e7", "a part still knows which choice it came from");
    }

    write(list, sample("downloads-2-space.json"));
    {
        const auto full = [](const QString&) {
            DownloadVolume volume;
            volume.available = 0;
            return volume;
        };
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage(), nullptr, full);
        downloads.resetDestination();
        const auto row = QJsonDocument::fromJson(read(list)).object().value("jobs").toArray().first().toObject();
        require(row.value("noSpace").toBool() && row.value("shortMs").toInt() == 1'560'000
                && row.value("state") == "paused",
            "a download still waits for room, and knows how far its last try got");
    }

    write(list, sample("downloads-2-whole.json"));
    {
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
        require(downloads.statusFor(u"0123abcd:episode-5"_s).value("keep").toBool(),
            "a whole file that is only short can still be kept");
        downloads.resetDestination();
        const auto row = QJsonDocument::fromJson(read(list)).object().value("jobs").toArray().first().toObject();
        require(row.value("whole").toBool(), "and that survives another save");
    }

    write(list, sample("downloads-2-library.json"));
    {
        const QDir folder(QDir(qEnvironmentVariable("SPOOL_DATA_HOME")).filePath(u"downloads"_s));
        require(folder.mkpath(u"."_s), "the offline library folder exists");
        write(folder.filePath(u"Crossing.mp4"_s), "complete");
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::Storage::Private);
        const auto files = downloads.libraryFiles();
        require(files.size() == 1
                && files.front().toMap().value(u"metadata"_s).toMap().value(u"seriesId"_s) == u"0123abcd:show"_s,
            "downloaded series identity survives restart");
    }

    const auto awaitingName = sample("downloads-2-publication.json");
    write(list, awaitingName);
    {
        const QDir folder(QDir(qEnvironmentVariable("SPOOL_DATA_HOME")).filePath(u"downloads"_s));
        require(folder.mkpath(u"."_s), "the private download folder exists");
        const auto row = QJsonDocument::fromJson(awaitingName).object().value("jobs").toArray().first().toObject();
        const auto file = folder.filePath(QFileInfo(row.value("path").toString()).fileName());
        write(file + u".part"_s, "complete");
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::Storage::Private);
        const auto state = [&] { return downloads.statusFor(u"0123abcd:finished"_s).value("state"); };
        SpoolTests::waitUntil([&] { return state() == "complete"; }, "a finished part gets its name");
        require(
            state() == "complete" && read(file) == "complete", "a saved finished part publishes without its account");
    }

    {
        // A failed row can have lost its part name while the drive was away.
        auto row = QJsonDocument::fromJson(awaitingName).object().value("jobs").toArray().first().toObject();
        row.remove("readyToPublish");
        row.insert("temporary", "");
        write(list, QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", QJsonArray { row } } }).toJson());
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::Storage::Private);
        SpoolTests::waitUntil([&] { return downloads.libraryFiles().size() == 1; }, "find the published film");
        require(downloads.statusFor(u"0123abcd:finished"_s).value("state") == "complete"
                && downloads.libraryFiles().size() == 1,
            "a failed row without a part finds the finished file when the drive returns");
    }

    for (const auto& bytes : { QByteArray(), QByteArray("short") }) {
        write(list, awaitingName);
        const QDir folder(QDir(qEnvironmentVariable("SPOOL_DATA_HOME")).filePath(u"downloads"_s));
        const auto row = QJsonDocument::fromJson(awaitingName).object().value("jobs").toArray().first().toObject();
        const auto file = folder.filePath(QFileInfo(row.value("path").toString()).fileName());
        if (QFile::exists(file))
            require(QFile::remove(file), "the finished file has been evicted");
        if (!bytes.isEmpty())
            write(file + u".part"_s, bytes);
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::Storage::Purgeable);
        const auto state = [&] { return downloads.statusFor(u"0123abcd:finished"_s).value("state"); };
        SpoolTests::waitUntil(
            [&] {
                return state() == "failed"
                    && !downloads.statusFor(u"0123abcd:finished"_s).value("error").toString().isEmpty();
            },
            "a lost finished part can be retried");
        const auto saved = QJsonDocument::fromJson(read(list)).object().value("jobs").toArray().first().toObject();
        // An empty mount point looks just like eviction. Only Try again may
        // discard the marker and start a new transfer, never startup itself.
        require(saved.value("readyToPublish").toBool() && saved.value("received").toString() == "8"
                && saved.value("temporary").toString() == file + u".part"_s,
            "startup keeps the finished marker and name until the viewer tries again");
        if (!bytes.isEmpty())
            require(read(file + u".part"_s) == bytes, "startup never deletes a damaged part");
        write(file + u".part"_s, "complete");
        downloads.retry(saved.value("id").toString());
        SpoolTests::waitUntil([&] { return state() == "complete"; }, "the restored share publishes on Try again");
        require(read(file) == "complete", "the original movie is recovered without its server");
    }

    {
        const QString tree = u"content://fixture/tree/usb"_s;
        const QString gone = tree + u"/document/missing"_s;
        const QString away = tree + u"/document/unknown"_s;
        const auto row = [&](const QString& path) {
            return QJsonObject { { "id", QUuid::createUuid().toString(QUuid::WithoutBraces) }, { "itemId", path },
                { "path", path }, { "destination", tree }, { "state", "complete" } };
        };
        write(list,
            QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", QJsonArray { row(gone), row(away) } } }).toJson());
        static std::atomic<int> listings;
        listings = 0;
        DownloadManager documents(&hub, directory, nullptr, nullptr, DownloadManager::Storage::Selectable,
            [](const QUrl&, const QStringList& names) {
                ++listings;
                require(names.size() == 2, "one query includes both unreachable documents");
                return QHash<QString, QUrl> { { u"content://fixture/tree/usb/document/missing"_s, QUrl() } };
            });
        const auto missing = [&](int row) { return documents.jobs().at(row).toMap().value("missing"); };
        require(missing(0).toString().isEmpty() && missing(1).toString().isEmpty(),
            "nothing counts as gone before the folder has been read");
        SpoolTests::waitUntil([&] { return missing(0) == "file"; }, "the folder is read");
        require(listings == 1 && missing(0) == "file" && missing(1) == "drive",
            "restore lists a folder once and distinguishes a missing document from an unknown one");
        documents.open();
        require(missing(0) == "file", "a file known to be gone stays so while the folder is read again");
        SpoolTests::waitUntil([&] { return listings == 2; }, "reopening Downloads reads the folder again");
    }
}

void historySample(const QString& directory)
{
    const QString path = QDir(directory).filePath(u"watch-history.json"_s);
    write(path, sample("watch-history-1.json"));
    WatchHistoryModel history(path);
    history.setAccounts({ account }, { account });
    require(history.rowCount() == 2 && field(history, 0, WatchHistoryModel::TitleRole) == u"Pilot"_s
            && field(history, 0, WatchHistoryModel::SeriesRole) == u"Example Show"_s
            && field(history, 0, WatchHistoryModel::EpisodeRole) == u"S1 E1"_s
            && field(history, 0, WatchHistoryModel::LastWatchedRole).toDateTime()
                == QDateTime::fromMSecsSinceEpoch(1'700'000'000'000, QTimeZone::UTC)
            && field(history, 1, WatchHistoryModel::CompletedRole).toBool()
            && history.resumePosition(account, u"0123abcd:episode-1"_s) == 6'000'000'000,
        "watch history version 1 loads");
}

void databaseSample(const QString& directory)
{
    {
        auto raw = QSqlDatabase::addDatabase(u"QSQLITE"_s, u"state-sample"_s);
        raw.setDatabaseName(QDir(directory).filePath(u"state.sqlite"_s));
        require(raw.open(), "sample database opens");
        for (const QString& line : QString::fromUtf8(sample("state-3.sql")).split(u'\n', Qt::SkipEmptyParts)) {
            QSqlQuery query(raw);
            if (!line.startsWith(u"--"_s))
                require(query.exec(line), "sample statement runs");
        }
        raw.close();
    }
    QSqlDatabase::removeDatabase(u"state-sample"_s);
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath(u"credentials"_s).toUtf8());

    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath(u"cache.sqlite"_s)), "state schema 3 opens");
    const auto tracks = QCoro::waitFor(database.loadSeriesTrackPreferences({ account, u"0123abcd:show"_s }));
    require(tracks.audio && tracks.audio->key == u"jpn"_s && tracks.audio->occurrence == 1 && !tracks.subtitle,
        "saved track choices load");

    const QString installs = QDir(directory).filePath(u"providers"_s);
    require(ProviderPackage::install(ProviderFixture::package(u"fixture.store"_s), installs).has_value(),
        "sample source installs");
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(installs);
    ProviderManifest native;
    native.id = u"fixture.native"_s;
    native.name = u"Example"_s;
    native.version = u"1.0.0"_s;
    registry.addNativeModule(native, [directory](const QString& id, const QVariantMap&, QObject *parent) {
        return new LocalProvider(id, { directory }, parent);
    });
    registry.loadModules();
    SourceHub hub(&registry);
    QCoro::waitFor(registry.restore());
    hub.loadVersionChoices(QString::fromUtf8(sample("version-choices-1.json")));
    MovieItem film;
    film.id = hub.scoped(account, u"film"_s);
    MediaSourceInfo hd;
    hd.id = u"hd"_s;
    film.mediaSources = { MediaSourceInfo {}, hd };
    require(hub.pickedVersion(film) == 1, "saved version choices load");
    for (const auto *name : { "play-outbox-1.json", "play-outbox-1-start.json", "play-outbox-1-song.json",
             "play-outbox-1-marks.json", "play-outbox-1-stop.json" }) {
        database.saveSetting(PlayOutboxKey, QString::fromUtf8(sample(name)));
        PlayOutbox outbox(&database, &hub, nullptr);
        outbox.setHeld(true);
        SpoolTests::waitUntil([&] { return QCoro::waitFor(database.loadSettingAsync(PlayOutboxKey)) == u"{}"_s; },
            "a future play already waiting over a month expires on load");
    }
    const QVariantList accounts = registry.accounts();
    require(accounts.size() == 1 && accounts.front().toMap().value(u"id"_s) == account
            && accounts.front().toMap().value(u"label"_s) == u"Viewer"_s,
        "saved accounts load");

    QNetworkAccessManager network;
    ProviderStore store(&registry, &database, &network, QUrl(u"https://store.example/"_s));
    const auto origin = [&store] {
        for (const QVariant& row : store.installedProviders())
            if (row.toMap().value(u"id"_s) == u"fixture.store"_s)
                return row.toMap().value(u"provenance"_s).toString();
        return QString();
    };
    SpoolTests::waitUntil([&] { return origin() == u"url"_s; }, "where a source came from loads");

    PlayQueueController queue(nullptr);
    queue.setPersistenceDatabase(&database);
    QCoro::waitFor(queue.restorePersistedQueue([](QStringList ids) -> QCoro::Task<PlayQueueController::ResolvedItems> {
        std::vector<MovieItem> items;
        for (const QString& id : ids) {
            MovieItem item;
            item.id = id;
            item.title = id;
            item.itemType = u"Movie"_s;
            item.playable = true;
            items.push_back(item);
        }
        co_return PlayQueueController::ResolvedItems { std::move(items), false };
    }));
    require(queue.count() == 3 && queue.currentIndex() == 1 && queue.shuffled() && queue.repeatMode() == u"RepeatAll"_s
            && queue.itemAt(0).playlistItemId == u"entry-a"_s && queue.isUserQueued(0) && !queue.isUserQueued(1),
        "the saved play queue loads");

    SettingsController settings(&database, nullptr, nullptr);
    SettingsSyncController sync(&settings, &database, &registry, nullptr, QByteArray("sample-device"));
    QCoro::waitFor(sync.loadLocalAsync());
    require(!sync.enabled() && sync.accountId() == account, "settings sync choices load");
}

void removeWaitingAccount(const QString& directory, bool uninstall = false)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath(u"credentials"_s).toUtf8());
    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath(u"cache.sqlite"_s)), "waiting account database opens");
    const QString key = QString(ProviderAccountsKey);
    const QJsonObject waiting { { "id", account }, { "module", "fixture.absent" }, { "label", "Robin" },
        { "detail", "Media" }, { "enabled", false } };
    database.saveSetting(key,
        QString::fromUtf8(
            QJsonDocument(QJsonObject { { "format", 2 }, { "accounts", QJsonArray { waiting } } }).toJson()));
    require(CredentialStore::save(account, u"{}"_s), "waiting account credential saved");
    {
        ProviderRegistry registry(&database);
        QCoro::waitFor(registry.restore());
        const auto rows = registry.waitingAccounts();
        require(rows.size() == 1 && rows.first().toMap().value("label") == "Robin on Media",
            "a waiting account is named without exposing its configuration");
        QString forgotten;
        QObject::connect(&registry, &ProviderRegistry::accountChanged, [&](const AccountTransition& change) {
            if (change.data == AccountData::Forget)
                forgotten = change.accountId;
        });
        bool cleared = false;
        QObject::connect(&registry, &ProviderRegistry::lastAccountRemoved, [&] { cleared = true; });
        if (uninstall)
            QCoro::waitFor(registry.uninstall("fixture.absent"));
        else
            registry.removeAccount(account);
        SpoolTests::waitUntil([&] { return cleared; }, "the last saved removal clears the shared pictures");
        require(registry.keptAccountIds().isEmpty() && forgotten == account,
            "even a disabled waiting account can be removed");
    }
    require(CredentialStore::load(account).isEmpty(), "the removed waiting account loses its credential");
    const auto saved = QJsonDocument::fromJson(QCoro::waitFor(database.loadSettingAsync(key)).toUtf8()).object();
    require(saved.value("accounts") == QJsonArray {}, "the waiting account does not return at the next start");
}

void removalClearsStores(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath(u"credentials"_s).toUtf8());
    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath("cache.sqlite")), "local state database opens");
    const QUrl origin("https://test.invalid");
    const QJsonObject row { { "id", account }, { "module", "spool.local" }, { "label", "Local" },
        { "origins", QJsonArray { origin.toString() } } };
    database.saveSetting(QString(ProviderAccountsKey),
        QString::fromUtf8(QJsonDocument(QJsonObject { { "format", 2 }, { "accounts", QJsonArray { row } } }).toJson()));
    ProviderRegistry registry(&database);
    SourceHub hub(&registry);
    LocalProvider siblingSource("second", { directory }, nullptr, {}, localStateDirectory(directory, "second"));
    hub.addSource(&siblingSource);
    const auto library = SourceHub::scoped(account, "library");
    const auto view = libraryViewSettingsKey(account, library);
    const auto legacy = u"browse/libraryViews/v1/legacy"_s;
    QSettings settings;
    settings.setValue(view, "saved");
    settings.setValue(legacy, "old");
    settings.setValue("home/libraryOrder", QStringList { library });
    settings.setValue("home/hiddenLibraries", QStringList { library });
    LibraryListModel libraries;
    TlsTrustController trust;
    const QSslCertificate cert(read(SpoolTests::fixturePath("tests/fixtures/tls-test-cert.pem")));
    trust.rememberCertificate(origin, cert);
    const auto bundle = writeTrustBundle(directory, trust.rememberedCertificatePems());
    require(trust.isTrusted(origin, cert) && read(bundle).contains(cert.toPem()), "playback trusts the saved endpoint");
    ArtworkService artwork(directory, 1024 * 1024, 1024 * 1024, 1, &trust);
    WatchHistoryModel history(QDir(directory).filePath("watch-history.json"));
    const auto picture = QDir(directory).filePath("pictures/title");
    require(QDir(directory).mkpath("pictures"), "a picture folder exists");
    write(picture, "art");
    connectAccountCleanup(registry, libraries, trust, artwork, history, directory, directory);
    QCoro::waitFor(registry.restore());
    const auto owned = localStateDirectory(directory, account);
    const auto sibling = localStateDirectory(directory, "second");
    const auto offline = QDir(directory).filePath("offline-state");
    for (const auto& path : { owned, sibling, offline }) {
        require(QDir().mkpath(path), "a local progress folder exists");
        write(QDir(path).filePath("position.json"), "{}");
    }
    registry.removeAccount(account);
    require(QDir(owned).exists(), "local progress remains until the removal commits");
    SpoolTests::waitUntil([&] { return registry.keptAccountIds().isEmpty(); }, "removed local folder account");
    require(!settings.contains(view) && !settings.contains(legacy), "one removal clears both generations of views");
    require(libraries.hiddenLibraryIds().isEmpty() && settings.value("home/libraryOrder").toStringList().isEmpty()
            && settings.value("home/hiddenLibraries").toStringList().isEmpty(),
        "the removed library loses its order and hidden slots");
    require(!trust.isTrusted(origin, cert) && (!QFile::exists(bundle) || !read(bundle).contains(cert.toPem())),
        "removal forgets both the endpoint and its playback trust");
    SpoolTests::waitUntil([&] { return !QFile::exists(picture); }, "the last saved removal clears the artwork cache");
    require(!QDir(owned).exists() && QDir(sibling).exists("position.json") && QDir(offline).exists("position.json"),
        "a saved removal erases only its local folder progress");
}

void sharedServerRemovals(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath(u"credentials"_s).toUtf8());
    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath(u"cache.sqlite"_s)), "shared server database opens");
    const auto second = u"89abcdef-0000-4000-8000-000000000002"_s;
    const QUrl server("https://media.invalid");
    QJsonObject row { { "id", account }, { "module", "fixture.absent" },
        { "origins", QJsonArray { server.toString() } } };
    QJsonArray accounts { row };
    row.insert("id", second);
    accounts.append(row);
    database.saveSetting(QString(ProviderAccountsKey),
        QString::fromUtf8(QJsonDocument(QJsonObject { { "format", 2 }, { "accounts", accounts } }).toJson()));
    ProviderRegistry registry(&database);
    QCoro::waitFor(registry.restore());
    QList<bool> shared;
    QObject::connect(&registry, &ProviderRegistry::accountOriginsRemoving, [&](const auto& removed, const auto& kept) {
        require(removed.contains(server), "the removed server is identified");
        shared.append(kept.contains(server));
    });
    registry.removeAccount(account);
    registry.removeAccount(second);
    SpoolTests::waitUntil(
        [&] { return shared.size() == 2 && registry.keptAccountIds().isEmpty(); }, "both account lists committed");
    require(shared == QList<bool> { true, false }, "only the second removal can forget the shared server");
}

// A source that is missing for one start must not cost its accounts.
void missingSource(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath(u"credentials"_s).toUtf8());
    const QString other = u"4567cdef-0000-4000-8000-000000000002"_s;
    const QString group = u"[\"fixture.gone\",\"group\",\"server-2\"]"_s;
    const QJsonObject here { { "id", account }, { "module", "fixture.native" }, { "key", "user-1" },
        { "group", "server-1" }, { "label", "Viewer" }, { "enabled", true } };
    const QJsonObject gone { { "id", other }, { "module", "fixture.gone" }, { "key", "user-2" },
        { "group", "server-2" }, { "label", "Second viewer" }, { "enabled", true }, { "fromLater", "kept" } };
    const QString key = QString(ProviderAccountsKey);

    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath(u"cache.sqlite"_s)), "account database opens");
    database.commitSetting(key,
        QString::fromUtf8(
            QJsonDocument(QJsonObject { { "format", 2 }, { "accounts", QJsonArray { here, gone } },
                              { "startup", QJsonObject { { group, QJsonObject { { "mode", "ask" } } } } } })
                .toJson(QJsonDocument::Compact)));
    require(CredentialStore::save(other, u"{\"user\":\"second\"}"_s), "sample sign-in is stored");
    const QString syncKey = u"settingsSync/state/"_s + other;
    database.commitSetting(u"settingsSync/accountId"_s, other);
    database.commitSetting(u"settingsSync/enabled"_s, u"true"_s);
    const QString syncState = uR"({"counter":"7","format":1,"keys":{},"replica":{"entries":{},"format":1}})"_s;
    database.commitSetting(syncKey, syncState);
    const auto add = [&directory](ProviderRegistry& registry, const QString& id) {
        ProviderManifest manifest;
        manifest.id = id;
        manifest.name = u"Example"_s;
        manifest.version = u"1.0.0"_s;
        registry.addNativeModule(manifest, [directory](const QString& source, const QVariantMap&, QObject *parent) {
            return new LocalProvider(source, { directory }, parent);
        });
    };
    {
        ProviderRegistry registry(&database);
        add(registry, u"fixture.native"_s);
        SourceHub hub(&registry);
        const QStringList queued { SourceHub::scoped(account, u"film"_s), SourceHub::scoped(u"gone"_s, u"film"_s) };
        std::optional<SourceHub::ItemLookup> early;
        QObject::connect(&registry, &ProviderRegistry::restoredChanged, &hub,
            [&] { early = QCoro::waitFor(hub.fetchItemLookup(queued)); });
        QCoro::waitFor(registry.restore());
        require(early && early->transientFailedAccounts == QStringList { account } && early->hadTransientFailures,
            "items of an account wait until its source has started, those of an unknown account do not");
        require(!QCoro::waitFor(hub.fetchItemLookup(queued)).hadTransientFailures, "a started source answers for them");
        require(registry.accounts().size() == 1 && registry.keptAccountIds() == QSet<QString> { account, other },
            "an account without its source is not shown, but kept");
        require(!registry.keptAccountsNotice().isEmpty(), "the viewer is told that an account is waiting");
        const auto lookup = QCoro::waitFor(hub.fetchItemLookup({ SourceHub::scoped(other, u"film"_s) }));
        require(lookup.transientFailedAccounts == QStringList { other } && lookup.hadTransientFailures,
            "its items wait for it too, so the saved play queue keeps them");
        SettingsController settings(&database, nullptr, nullptr);
        SettingsSyncController sync(&settings, &database, &registry, nullptr, QByteArray("sample-device"));
        QCoro::waitFor(sync.loadLocalAsync());
        bool cleared = false;
        QObject::connect(&registry, &ProviderRegistry::lastAccountRemoved, [&] { cleared = true; });
        registry.removeAccount(account);
        SpoolTests::waitUntil([&] { return !registry.accountSaved(account); }, "another account is removed");
        require(!cleared && registry.accounts().isEmpty(), "a waiting account keeps the shared picture cache");
        QCoreApplication::processEvents();
        require(sync.accountId() == other && sync.status() == u"unloaded"_s,
            "settings sync waits for the kept account, and does not call it removed");
    }
    database.flush();
    const QJsonObject saved = QJsonDocument::fromJson(QCoro::waitFor(database.loadSettingAsync(key)).toUtf8()).object();
    require(saved.value("accounts").toArray() == QJsonArray { gone }, "the kept account is saved back unchanged");
    require(saved.value("startup").toObject().contains(group), "its startup choice is kept");
    require(CredentialStore::load(other).contains(u"second"_s), "its sign-in is kept");
    require(QCoro::waitFor(database.loadSettingAsync(syncKey)) == syncState, "its settings sync state is kept");

    ProviderRegistry registry(&database);
    registry.setInstallDirectory(QDir(directory).filePath(u"providers"_s));
    SourceHub hub(&registry);
    QCoro::waitFor(registry.restore());
    require(registry.accounts().isEmpty(), "the source is still missing");

    // An install given up after the sign-in could not be read changes nothing.
    const QString secret = CredentialStore::load(other);
    CredentialStore::remove(other);
    int asked = 0;
    bool refused = false;
    try {
        QCoro::waitFor(
            registry.install(ProviderFixture::package(u"fixture.gone"_s), [&asked] { return ++asked == 1; }));
    } catch (const std::exception&) {
        refused = true;
    }
    require(
        refused && asked == 2 && registry.accountList().empty() && registry.keptAccountIds() == QSet<QString> { other },
        "an install that is given up leaves the account kept");
    require(CredentialStore::save(other, secret), "the sign-in can be read again");
    QCoro::waitFor(registry.install(ProviderFixture::package(u"fixture.gone"_s)));
    const std::vector<ProviderAccount>& accounts = registry.accountList();
    require(accounts.size() == 1 && accounts.front().id == other && accounts.front().label == u"Second viewer"_s
            && accounts.front().configuration.value(u"user"_s) == u"second"_s,
        "the same account returns, signed in, when its source is installed");
    require(!accounts.front().enabled, "a profile that is asked for at startup is not chosen by an install");
    require(registry.keptAccountIds() == QSet<QString> { other } && registry.keptAccountsNotice().isEmpty(),
        "the returned account is there once");
    require(
        accounts.front().id == other && registry.accounts().front().toMap().value(u"connectionState"_s) != u"failed"_s,
        "an earlier unreadable sign-in does not block the account");
}

// Runs sql beside the app's own connection, as damage or another program would.
void alter(const QString& path, const QString& sql)
{
    {
        auto other = QSqlDatabase::addDatabase(u"QSQLITE"_s, u"alter"_s);
        other.setDatabaseName(path);
        require(other.open(), "the saved database opens a second time");
        QSqlQuery query(other);
        require(query.exec(sql), "the saved database is altered");
        other.close();
    }
    QSqlDatabase::removeDatabase(u"alter"_s);
}

void addNativeSource(ProviderRegistry& registry, const QString& directory, const QStringList& origins = {})
{
    ProviderManifest manifest;
    manifest.id = u"fixture.native"_s;
    manifest.name = u"Example"_s;
    manifest.version = u"1.0.0"_s;
    manifest.origins = origins;
    registry.addNativeModule(manifest, [directory](const QString& source, const QVariantMap&, QObject *parent) {
        return new LocalProvider(source, { directory }, parent);
    });
}

struct Connection {
    DatabaseManager database;

    explicit Connection(const QString& directory)
    {
        require(database.initialize(QDir(directory).filePath("cache.sqlite")), "the shared database opens");
    }
};

// One running Spool. Each has a connection of its own, as two processes do.
struct Window : Connection {
    ProviderRegistry registry { &database };
    SourceHub hub { &registry };
    LibraryListModel libraries;
    TlsTrustController trust;
    ArtworkService artwork;
    PlayOutbox outbox { &database, &hub, nullptr };
    WatchHistoryModel history;
    SettingsController settings { &database, nullptr, nullptr };

    explicit Window(const QString& directory, const QStringList& origins = {})
        : Connection(directory)
        , artwork(directory, 1024 * 1024, 1024 * 1024, 1, &trust)
        , history(QDir(directory).filePath("watch-history.json"))
    {
        outbox.setHeld(true);
        addNativeSource(registry, directory, origins);
        connectAccountCleanup(registry, libraries, trust, artwork, history, directory, directory);
        QCoro::waitFor(settings.loadLocalAsync());
        QCoro::waitFor(registry.restore());
    }

    QString signIn(const QString& name)
    {
        return registry.finishSetup({},
            { { "module", "fixture.native" }, { "account", name }, { "label", name },
                { "configuration", QVariantMap {} } });
    }

    QString addFolder(const QString& name)
    {
        const auto id = signIn(name);
        SpoolTests::waitUntil([&] { return registry.accountSaved(id); }, "the folder is saved");
        return id;
    }

    void remove(const QString& id)
    {
        registry.removeAccount(id);
        SpoolTests::waitUntil([&] { return !registry.keptAccountIds().contains(id); }, "the removal commits");
    }

    // Commits before any window, this one included, handles an event of it.
    void removeUnheard(const QString& id)
    {
        registry.removeAccount(id);
        database.flush();
    }

    // After everything this window has saved so far.
    QString saved(const QString& key)
    {
        return QCoro::waitFor(database.loadSettingAsync(key));
    }

    QStringList listed()
    {
        QStringList ids;
        const auto list = QJsonDocument::fromJson(saved(QString(ProviderAccountsKey)).toUtf8()).object();
        for (const auto& row : list.value("accounts").toArray())
            ids.append(row.toObject().value("id").toString());
        return ids;
    }
};

void queuePlay(PlayOutbox& outbox, const QString& id, const QString& item = "film")
{
    PastPlay play;
    play.itemId = SourceHub::scoped(id, item);
    play.deviceAtMs = QDateTime::currentMSecsSinceEpoch();
    play.played = true;
    outbox.add(play);
}

const auto httpVersion = u"playback/streamingHttpVersion"_s;

struct MemoryCopy final : StateCopyStore {
    QByteArray data;
    int writes = 0;
    int accepted = 0;
    qsizetype limit = 256 * 1024;
    bool failSave = false;
    bool failClear = false;
    std::function<void()> onRead;
    QByteArray read() override
    {
        if (onRead)
            onRead();
        return data;
    }
    bool write(const QByteArray& bytes) override
    {
        ++writes;
        if (bytes.isEmpty() ? failClear : failSave || bytes.size() > limit)
            return false;
        data = bytes;
        ++accepted;
        return true;
    }
};

void copyFailures(const QString& directory, const QByteArray& original)
{
    const auto store = std::make_shared<MemoryCopy>();
    store->data = original;
    const auto cache = QDir(directory).filePath("cache.sqlite");
    const auto state = QDir(directory).filePath("state.sqlite");
    const auto accounts = QString(ProviderAccountsKey);
    write(state, "broken");
    {
        DatabaseManager db;
        QString notice;
        QObject::connect(&db, &DatabaseManager::recoveryNotice, &db, [&](const QString& text) { notice = text; });
        db.initialize(cache, store);
        require(db.savedNow(accounts)->contains(account) && db.savedNow(PlayOutboxKey)->contains("waiting"),
            "a damaged database is set aside and replaced from the copy");
        SpoolTests::waitUntil([&] { return !notice.isEmpty(); }, "the viewer hears about the recovery");
        require(notice.contains("restored") && !notice.contains("reset"), "the notice describes the restoration");
        db.saveDeviceId("another-room");
        db.flush();
    }
    require(QFile::remove(state), "purge the recovered database");
    const auto recovered = store->data;
    const int writes = store->writes;
    // The file is missing at startup, but the rename cannot take place.
    store->onRead = [&] { require(QDir().mkdir(state), "block publication of the staged file"); };
    {
        DatabaseManager db;
        db.initialize(cache, store);
        require(QCoro::waitFor(db.loadDeviceIdAsync()) == "another-room" && db.savedNow(accounts)->contains(account)
                && db.savedNow(PlayOutboxKey)->contains("waiting"),
            "a failed restore keeps the device, accounts and waiting plays in memory");
        require(!db.unsavedReason().isEmpty() && !db.commitSetting("theme/accent", "red").result(),
            "the viewer is warned and changes are refused for the session");
    }
    require(store->writes == writes && store->data == recovered, "the failed restore leaves the copy alone");
    store->onRead = {};
    require(QDir().rmdir(state), "unblock publication");
    {
        DatabaseManager db;
        db.initialize(cache, store);
        require(db.savedNow(accounts)->contains(account) && db.unsavedReason().isEmpty(),
            "the next start restores the same account to disk");
        db.setPlaybackActive(true);
        db.saveSetting("theme/accent", "red");
        require(db.savedNow("theme/accent") == "red", "a preference is waiting to be copied");
        alter(state, "ALTER TABLE kv RENAME TO away");
        db.flush();
        require(store->writes == writes && store->data == recovered, "a failed snapshot cannot erase a good copy");
        alter(state, "ALTER TABLE away RENAME TO kv");
        db.flush();
        require(store->data != recovered, "the next flush retries a failed snapshot without another edit");
    }
    {
        auto database = QSqlDatabase::addDatabase("QSQLITE", "failed-removal");
        database.setDatabaseName(":memory:");
        require(database.open(), "open a database without the settings table");
        StateCopy copy;
        copy.store = store;
        require(!copy.save(database, StateCopy::Save::Removal) && store->data.isEmpty(),
            "a failed snapshot during removal clears the copy so the viewer cannot return");
    }
    QSqlDatabase::removeDatabase("failed-removal");

    require(QFile::remove(state), "start without local state");
    const auto newer = "S2"_ba + original.mid(2);
    store->data = newer;
    for (const auto device : { "first", "second" }) {
        DatabaseManager db;
        int notices = 0;
        QObject::connect(&db, &DatabaseManager::recoveryNotice, &db, [&](const QString&) { ++notices; });
        db.initialize(cache, store);
        db.saveDeviceId(device);
        db.flush();
        require(db.savedNow("client/deviceId") == device && store->data == newer,
            "a newer copy survives writes with and without a live database");
        SpoolTests::waitUntil([&] { return notices == 1; }, "one warning per launch for a newer copy");
    }
}

void purgedState(const QString& directory, const std::shared_ptr<StateCopyStore>& store)
{
    const auto cache = QDir(directory).filePath("cache.sqlite");
    const auto accounts = QString(ProviderAccountsKey);
    const auto key = u"theme/accent"_s;
    const auto list = uR"({"format":2,"accounts":[{"id":"%1","module":"fixture.native"}]})"_s.arg(account);
    const auto play = uR"({"%1":[{"itemId":"waiting","played":true}]})"_s.arg(account);
    const auto empty = uR"({"format":2,"accounts":[]})"_s;
    const auto historyPath = QDir(directory).filePath("watch-history.json");
    const SeriesTrackScope scope { account, "0123abcd:series" };
    const SeriesTrackPreference audio { "eng", 2, false };
    const SeriesTrackPreference subtitle { "fra", 1, true };
    const auto ledgerKey = u"settingsSync/state/"_s + account;
    const auto ledger = uR"({
        "format":1,"counter":"12",
        "keys":{"theme/reducedMotion":{"bootstrap":false,"intent":{"value":true,"provisional":false,
            "entry":{"value":true,"clock":"12","nonce":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}}}},
        "replica":{"format":1,"entries":{"theme/reducedMotion":{
            "value":false,"clock":"11","nonce":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"}}}
    })"_s;
    const auto fake = std::dynamic_pointer_cast<MemoryCopy>(store);
    const auto purge = [&] { require(QDir(directory).removeRecursively(), "the cache is emptied"); };
    const auto remove = [&](DatabaseManager& db) {
        auto removal = std::make_shared<AccountRemoval>();
        removal->ids.append(account);
        require(db.updateSetting(
                      accounts, [&](const QString&) { return empty; }, removal)
                    .result(),
            "a removal commits even when the copy fails");
    };
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", (directory + "-credentials").toUtf8());
    {
        DatabaseManager db;
        db.initialize(cache, store);
        db.saveDeviceId("living-room");
        WatchHistoryModel history(historyPath);
        history.record(account, film(), 9'000'000'000, 36'000'000'000, false);
        db.saveSetting("settingsSync/accountId", account);
        db.saveSetting("theme/reducedMotion", "true");
        auto saved = QJsonDocument::fromJson(ledger.toUtf8()).object();
        saved.insert("library", QJsonObject { { "device", "private" } });
        db.saveSetting(ledgerKey, QString::fromUtf8(QJsonDocument(saved).toJson()));
        db.saveSeriesTrackPreference(scope, TrackKind::Audio, audio);
        db.saveSeriesTrackPreference(scope, TrackKind::Subtitle, subtitle);
        db.saveSetting(accounts, list);
        db.saveSetting(key, "blue");
        db.saveSetting("settingsSync/audioFilterRecovery", "private");
        db.saveSetting("playback/localQueue", "private");
        db.saveSetting(PlayOutboxKey, play);
        db.flush();
        require(!store->read().isEmpty(), "a copy is published");
        if (fake) {
            const int before = fake->writes;
            db.saveSetting(accounts, list);
            db.saveSetting(key, "blue");
            db.flush();
            require(fake->writes == before, "unchanged data does not rewrite the copy");
            db.setPlaybackActive(true);
            db.saveSetting(key, "red");
            db.saveSetting(accounts, list.chopped(1) + uR"(,"networkProfiles":{"sample":1}})"_s);
            require(db.savedNow(key) == "red" && fake->writes == before,
                "network samples do not flush preferences during playback");
            db.setPlaybackActive(false);
            db.flush();
            require(fake->writes == before + 1, "the deferred preference is copied once after playback");
            db.saveSetting(key, "blue");
            db.flush();
        }
    }
    const auto original = store->read();
    purge();
    {
        DatabaseManager db;
        db.initialize(cache, store);
        require(QCoro::waitFor(db.loadDeviceIdAsync()) == "living-room" && db.savedNow(key) == "blue"
                && db.savedNow(accounts)->contains(account) && db.savedNow(PlayOutboxKey)->contains("waiting"),
            "device, account scope, local preferences and waiting plays survive a purge");
        require(
            db.savedNow("settingsSync/audioFilterRecovery")->isEmpty() && db.savedNow("playback/localQueue")->isEmpty(),
            "secrets and queues never enter the copy");
        WatchHistoryModel history(historyPath);
        history.setAccounts({ account }, { account });
        const auto tracks = QCoro::waitFor(db.loadSeriesTrackPreferences(scope));
        require(history.resumePosition(account, film().id) == 9'000'000'000, "history restores the saved place");
        require(tracks.audio == audio && tracks.subtitle == subtitle, "both remembered tracks survive a purge");
        require(QJsonDocument::fromJson(db.savedNow(ledgerKey)->toUtf8()) == QJsonDocument::fromJson(ledger.toUtf8()),
            "the pending settings edit keeps its sync state");
        remove(db);
        const auto removed = store->read();
        require(removed != original, "removal reaches the copy before its future resolves");
        db.saveSetting(PlayOutboxKey, play);
        require(db.savedNow(PlayOutboxKey)->contains("waiting") && store->read() == removed,
            "a late play for the removed viewer reaches SQLite but stays out of the copy");
    }
    require(CredentialStore::save(account, "{}"), "simulate a kill before credential cleanup");
    purge();
    {
        DatabaseManager db;
        db.initialize(cache, store);
        require(!db.savedNow(accounts)->contains(account) && !db.savedNow(PlayOutboxKey)->contains("waiting"),
            "the removed viewer and their unsent play stay gone");
        WatchHistoryModel history(historyPath);
        history.setAccounts({ account }, { account });
        require(!history.hasHistory() && !QCoro::waitFor(db.loadSeriesTrackPreferences(scope)).audio
                && db.savedNow(ledgerKey)->isEmpty(),
            "removal excludes history, tracks and pending settings");
        ProviderRegistry registry(&db);
        QCoro::waitFor(registry.restore());
        SpoolTests::waitUntil([&] { return CredentialStore::load(account).isEmpty(); },
            "pending cleanup deletes the last credential on the first restored start");
    }
    if (!fake)
        return;
    purge();
    fake->data = original;
    {
        WatchHistoryModel history(historyPath);
        DatabaseManager db;
        db.initialize(cache, store);
        db.flush();
        history.reload();
        history.setAccounts({ account }, { account });
        require(history.resumePosition(account, film().id) == 9'000'000'000, "history opened before recovery reloads");
        QObject::connect(&history, &WatchHistoryModel::saved, &db, &DatabaseManager::historySaved);
        history.record(account, film(), 18'000'000'000, 36'000'000'000, false);
        db.flush();
    }
    require(QFile::remove(historyPath), "only history is evicted");
    {
        DatabaseManager db;
        db.initialize(cache, store);
        db.flush();
        WatchHistoryModel history(historyPath);
        history.setAccounts({ account }, { account });
        require(history.resumePosition(account, film().id) == 18'000'000'000, "the newer checkpoint survives");
        history.clearAll();
    }
    require(QFile::remove(QDir(directory).filePath("state.sqlite")), "only the database is evicted");
    {
        DatabaseManager db;
        db.initialize(cache, store);
        db.flush();
        WatchHistoryModel history(historyPath);
        history.setAccounts({ account }, { account });
        require(!history.hasHistory(), "a surviving empty history beats a stale copy");
        db.saveSeriesTrackPreference(scope, TrackKind::Audio, {});
        db.flush();
    }
    purge();
    {
        DatabaseManager db;
        db.initialize(cache, store);
        const auto tracks = QCoro::waitFor(db.loadSeriesTrackPreferences(scope));
        require(!tracks.audio && tracks.subtitle == subtitle, "an explicitly forgotten track stays forgotten");
        WatchHistoryModel history(historyPath);
        history.setAccounts({ account }, { account });
        require(!history.hasHistory(), "a cleared history stays empty after a full purge");
        const auto before = fake->writes;
        fake->limit = fake->data.size();
        auto item = film();
        item.title = QString(100000, 'x');
        QObject::connect(&history, &WatchHistoryModel::saved, &db, &DatabaseManager::historySaved);
        history.record(account, item, 9'000'000'000, 36'000'000'000, false);
        db.flush();
        require(fake->writes > before && !fake->data.isEmpty() && fake->data.size() <= fake->limit,
            "a full preferences domain falls back to a smaller copy");
    }
    purge();
    fake->limit = 256 * 1024;
    {
        DatabaseManager db;
        db.initialize(cache, store);
        require(db.savedNow(accounts)->contains(account) && db.savedNow(PlayOutboxKey)->contains("waiting")
                && db.savedNow(ledgerKey)->contains("intent"),
            "large history cannot crowd out accounts or pending work");
    }
    const auto start = [&](const std::function<void(DatabaseManager&, WatchHistoryModel&)>& use) {
        DatabaseManager db;
        db.initialize(cache, store);
        QCoro::waitFor(db.loadDeviceIdAsync());
        WatchHistoryModel history(historyPath);
        history.setAccounts({ account }, { account });
        QObject::connect(&history, &WatchHistoryModel::saved, &db, &DatabaseManager::historySaved);
        use(db, history);
        db.flush();
    };
    const SeriesTrackScope silent { account, "0123abcd:no-subtitles" };
    purge();
    fake->data = original;
    start([&](DatabaseManager& db, WatchHistoryModel&) {
        db.saveSeriesTrackPreference(silent, TrackKind::Subtitle, SeriesTrackPreference {});
    });
    purge();
    start([&](DatabaseManager& db, WatchHistoryModel& history) {
        require(db.unsavedReason().isEmpty() && db.savedNow(accounts)->contains(account)
                && QCoro::waitFor(db.loadSeriesTrackPreferences(silent)).subtitle == SeriesTrackPreference {},
            "subtitles turned off for a series survive a purge with the account");
        auto item = film();
        item.posterTag = u"https://art.example/personal-key/poster.jpg"_s;
        history.record(account, item, 9'000'000'000, 36'000'000'000, false);
    });
    write(historyPath, "broken");
    start([&](DatabaseManager&, WatchHistoryModel& history) {
        require(history.resumePosition(account, film().id) == 9'000'000'000, "a damaged history returns from the copy");
        require(field(history, 0, WatchHistoryModel::ArtworkRole).toMap().value("posterTag").toString().isEmpty(),
            "a picture address, which can hold a personal key, never enters the copy");
    });
    // A preferences domain without room for the history, start after start.
    fake->limit = fake->data.size() * 3 / 4;
    start([&](DatabaseManager& db, WatchHistoryModel&) { db.saveSetting(key, "red"); });
    const auto smaller = fake->data;
    const auto written = fake->accepted;
    start([](DatabaseManager&, WatchHistoryModel&) { });
    require(fake->data == smaller && fake->accepted == written, "an unchanged smaller copy is not written again");
    fake->limit = 256 * 1024;
    start([&](DatabaseManager& db, WatchHistoryModel& history) {
        require(history.hasHistory(), "there is history to bring back");
        db.flush();
        fake->failSave = fake->failClear = true;
        remove(db);
    });
    fake->failSave = fake->failClear = false;
    require(QFile::remove(historyPath), "only the removed viewer's history is evicted");
    start([](DatabaseManager&, WatchHistoryModel& history) {
        require(!history.hasHistory(), "a copy from before a removal does not bring the history back");
    });
    copyFailures(directory, original);
    for (auto bad : { original.first(original.size() - 1), original + "x", original + QByteArray(256 * 1024, 'x') }) {
        purge();
        fake->data = bad;
        DatabaseManager db;
        db.initialize(cache, store);
        require(QCoro::waitFor(db.loadDeviceIdAsync()).isEmpty(), "a damaged copy restores no rows");
    }
    purge();
    fake->data = original;
    {
        DatabaseManager db;
        db.initialize(cache, store);
        db.saveSetting(key, "green");
        db.flush();
    }
    fake->data = original;
    {
        DatabaseManager db;
        db.initialize(cache, store);
        require(db.savedNow(key) == "green", "a surviving database beats the older copy");
        fake->failSave = true;
        remove(db);
        require(fake->data.isEmpty(), "a failed removal copy is cleared");
        fake->failSave = false;
        db.finishAccountRemoval(account, true, true);
        db.saveSetting(accounts, list);
        db.flush();
        fake->failSave = true;
        fake->failClear = true;
        remove(db);
        require(db.savedNow("state/tvCopy") == "stale", "double failure records the need to retry");
    }
    fake->failSave = fake->failClear = false;
    {
        DatabaseManager db;
        db.initialize(cache, store);
        db.flush();
        require(db.savedNow("state/tvCopy") != "stale", "the next start replaces a stale copy");
    }
    purge();
    DatabaseManager checked;
    checked.initialize(cache, store);
    require(QJsonDocument::fromJson(checked.savedNow(accounts)->toUtf8()) == QJsonDocument::fromJson(empty.toUtf8()),
        "a purge after retry cannot resurrect the removed account");
}

enum class OlderList { Removal, Save, Recovery };

void newerViewerSurvives(const QString& directory, OlderList scenario)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    const auto state = QDir(directory).filePath("state.sqlite");
    QString old;
    {
        Window initial(directory);
        old = initial.addFolder("first");
        queuePlay(initial.outbox, old);
        initial.settings.setServerValue(httpVersion, "tcp", old);
        initial.history.record(old, film(), 100, 200, false);
    }
    if (scenario == OlderList::Recovery)
        require(QFile::copy(state, state + ".corrupt-20261220T000000000Z"), "a readable older copy exists");

    QSettings settings;
    const auto oldLibrary = SourceHub::scoped(old, "library");
    settings.setValue("home/hiddenLibraries", QStringList { oldLibrary });
    QString added, library, view, progress;
    {
        Window first(directory);
        Window second(directory);
        added = second.addFolder("second");
        library = SourceHub::scoped(added, "library");
        view = libraryViewSettingsKey(added, library);
        progress = localStateDirectory(directory, added);
        settings.setValue("home/hiddenLibraries", QStringList { oldLibrary, library });
        settings.setValue(view, "saved");
        settings.setValue("home/libraryOrder", QStringList { library });
        require(QDir().mkpath(progress), "the newer viewer has progress");
        second.database.saveSeriesTrackPreference(
            { added, "series" }, TrackKind::Audio, SeriesTrackPreference { "lang:en", 1, false });
        queuePlay(second.outbox, added);
        second.history.record(added, film(), 100, 200, false);
        second.settings.setServerValue(httpVersion, "http1", added);
        require(second.saved(PlayOutboxKey).contains(added), "a play is waiting for the new viewer");
        if (scenario != OlderList::Recovery) {
            if (scenario == OlderList::Removal) {
                first.remove(old);
                require(first.registry.retainedAccountIds() == QSet<QString> { added },
                    "the window that removed one viewer knows that the other's data is still theirs");
            } else {
                first.registry.setAccountEnabled(old, false);
                first.settings.setServerValue(httpVersion, "auto", old);
            }
            require(first.listed().contains(added), "an older window's save keeps the newer viewer");
            Window third(directory);
            require(third.registry.keptAccountIds().contains(added), "and the next start shows them");
            third.history.setAccounts({ added }, { added });
            require(third.history.rowCount() == 1 && third.settings.serverOverrides().contains(added),
                "with their watch history and playback settings");
            second.registry.setAccountEnabled(added, false);
            require(second.listed().contains(added), "the second window can still change its viewer");
            require(QCoro::waitFor(second.database.loadSeriesTrackPreferences({ added, "series" })).audio.has_value(),
                "an older list cannot erase another window's series choices");
            require(
                second.saved(PlayOutboxKey).contains(added), "an older window cannot overwrite a newer waiting play");
        }
    }
    if (scenario == OlderList::Recovery) {
        write(state, "not a database");
        Window recovered(directory);
        require(recovered.registry.keptAccountIds() == QSet<QString> { old }, "only the older viewer was recovered");
    }
    WatchHistoryModel history(QDir(directory).filePath("watch-history.json"));
    history.setAccounts({ added }, { added });
    require(history.rowCount() == 1, "an older list cannot retire the newer viewer's watch history");
    require(settings.contains(view) && settings.value("home/libraryOrder").toStringList().contains(library)
            && settings.value("home/hiddenLibraries").toStringList().contains(library) && QDir(progress).exists(),
        "an older list cannot retire the newer viewer's views, library slots or progress");
}

// Two first starts at the same moment create the same files.
void createdTogether(const QString& directory)
{
    for (int i = 0; i < 30; ++i) {
        const QString folder = QDir(directory).filePath(QString::number(i));
        require(QDir().mkpath(folder), "a new folder");
        Connection first(folder), second(folder);
        first.database.flush();
        second.database.flush();
        require(first.database.unsavedReason().isEmpty() && second.database.unsavedReason().isEmpty(),
            "both windows save what they are told");
    }
}

void removalReachesOpenWindows(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    Window first(directory);
    const auto gone = first.addFolder("leaving");
    const auto other = first.addFolder("staying");
    Window second(directory);
    Connection third(directory);
    ProviderRegistry waiting(&third.database);
    QCoro::waitFor(waiting.restore());
    require(waiting.waitingAccounts().size() == 2 && second.hub.source(gone), "both windows know the viewer");
    QStringList forgotten;
    QObject::connect(&second.registry, &ProviderRegistry::accountChanged, [&](const AccountTransition& change) {
        if (change.data == AccountData::Forget)
            forgotten.append(change.accountId);
    });
    first.remove(gone);
    SpoolTests::waitUntil(
        [&] { return second.registry.accounts().size() == 1 && waiting.waitingAccounts().size() == 1; },
        "a removal reaches both the running and waiting account lists without another edit");
    require(forgotten == QStringList { gone } && !second.hub.source(gone) && second.hub.source(other)
            && !second.registry.accountSaved(gone) && !second.registry.openSettings(gone)
            && !waiting.retainedAccountIds().contains(gone),
        "only the removed account leaves playback and settings");
    second.registry.retryAccount(gone);
    second.registry.setAccountEnabled(other, false);
    require(!second.hub.source(gone) && second.listed() == QStringList { other },
        "a stale retry and a later save leave the account gone");
}

void noticeReplaced(const QString& directory, bool replace)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    Window first(directory);
    const auto one = first.addFolder("first");
    const auto two = first.addFolder("second");
    Window second(directory);
    const auto path = first.database.removalNotice();
    if (replace) {
        // On Windows the other window reading the notice can block one try.
        require(savePrivateFile(path, "replacement"), "the notice is replaced atomically");
    } else {
        require(QFile::remove(path), "the notice is deleted");
        SpoolTests::waitUntil([&] { return QFile::exists(path); }, "a window recreates the missing notice");
    }
    // The first write can precede delivery of the replacement event. Once
    // the other window has caught up, the next write needs a working watch.
    first.removeUnheard(one);
    SpoolTests::waitUntil([&] { return !second.registry.accountSaved(one) && !first.registry.accountSaved(one); },
        "the first removal reaches the other window");
    first.remove(two);
    SpoolTests::waitUntil([&] { return !second.registry.accountSaved(two); }, "the next removal reaches it too");
}

// A window that finds the list damaged keeps a copy and starts a new list. That
// list names nobody from before, but nobody was removed.
void newListIsNoRemoval(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    QString kept;
    const auto progress = [&] { return localStateDirectory(directory, kept); };
    {
        Window first(directory);
        kept = first.addFolder("first");
        first.history.record(kept, film(), 100, 200, false);
        queuePlay(first.outbox, kept);
        require(first.saved(PlayOutboxKey).contains(kept) && QDir().mkpath(progress()), "the viewer has data");
        SpoolTests::waitUntil([&] { return !CredentialStore::load(kept).isEmpty(); }, "the sign-in is stored");
        alter(QDir(directory).filePath("state.sqlite"),
            u"UPDATE kv SET value = '{\"format\":2,\"accounts\":' WHERE key = '%1'"_s.arg(ProviderAccountsKey));
        Window second(directory);
        require(second.registry.accounts().isEmpty(), "the damaged list opens empty");
        second.addFolder("second");
        first.addFolder("third");
        second.remove(second.registry.accountList().front().id);
        require(!first.listed().contains(kept), "the new list does not name the viewer");
        require(first.saved(PlayOutboxKey).contains(kept), "a play not sent yet is kept");
        require(first.hub.source(kept), "and the viewer stays until this window closes");
    }
    require(!CredentialStore::load(kept).isEmpty() && QDir(progress()).exists()
            && read(QDir(directory).filePath("watch-history.json")).contains(kept.toUtf8()),
        "the sign-in, progress and history of a viewer nobody removed are kept");
}

void twoWindows(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    const QString key(ProviderAccountsKey);
    QString old, a, b;
    {
        Window initial(directory);
        old = initial.addFolder("first");
    }
    {
        const QUrl server(u"https://server.invalid"_s);
        Window first(directory, { server.toString() });
        Window second(directory, { server.toString() });
        a = first.addFolder("a");
        b = second.addFolder("b");
        require(second.listed() == QStringList { old, a, b }, "accounts added in two windows are both saved");
        const auto learned = [&] {
            const auto list = QJsonDocument::fromJson(first.saved(key).toUtf8()).object();
            return list.value("networkProfiles").toObject().size() + list.value("networkEndpoints").toObject().size();
        };
        const auto learn = [&](qint64 bitrate) {
            return second.registry.updateLinkEstimate(
                old, server, [bitrate](LinkEstimate& link, qint64 now) { return link.limited(bitrate, now); });
        };
        SpoolTests::waitUntil([&] { return second.registry.sourceRunning(old); }, "the second window opens the viewer");
        require(learn(8'000'000), "it learns something of their server");
        second.saved(key);
        require(learned() == 2, "and saves it");
        first.removeUnheard(old);
        require(learn(4'000'000), "it learns more before it hears of the removal");

        // The second window still shows the removed viewer, and saves again
        // with and without credentials.
        second.registry.setAccountEnabled(old, false);
        second.registry.restartAccount(old, { { "note", "late" } });
        second.registry.setAccountEnabled(b, false);
        require(first.listed() == QStringList { a, b }, "a removal takes only its own account from the list");
        require(second.listed() == QStringList { a, b }, "an older window cannot bring a removed viewer back");
        require(learned() == 0, "nor what was learned of a server that nobody uses any more");
        const auto rows = QJsonDocument::fromJson(second.saved(key).toUtf8()).object().value("accounts").toArray();
        require(rows[0].toObject().value("enabled").toBool() && !rows[1].toObject().value("enabled").toBool(),
            "and its own change is saved beside the other window's");
    }
    require(!CredentialStore::load(old).contains("late") && !CredentialStore::load(a).isEmpty()
            && !CredentialStore::load(b).isEmpty(),
        "nor their sign-in, while both new ones are stored");

    // As a slow keyring would, just after the removal.
    require(CredentialStore::save(old, "{}"), "the other window's last sign-in save lands late");
    Window first(directory);
    SpoolTests::waitUntil([&] { return CredentialStore::load(old).isEmpty(); }, "the next start removes it");
    Window second(directory);
    first.removeUnheard(a);
    require(second.signIn("a") == a, "the other window still knows the viewer who signs in again");
    SpoolTests::waitUntil([&] { return second.listed() == QStringList { b, a }; }, "that sign-in is saved");

    const auto newer = uR"({"format":3,"accounts":{"shape":"unknown"}})"_s;
    second.database.saveSetting(key, newer);
    second.registry.setAccountEnabled(a, false);
    require(second.saved(key) == newer && second.database.unsavedReason().isEmpty(),
        "a list from a newer version is left alone");
}

// Every list a window reads at its start and saves later: what the other
// window saved in between stays, and what it removed does not come back.
void windowsShareLists(const QString& directory, const QDir& folder)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    QStringList lost;
    const auto expect = [&lost](bool kept, const char *what) {
        if (!kept)
            lost.append(QString::fromLatin1(what));
    };
    const auto object = [](const QString& text) { return QJsonDocument::fromJson(text.toUtf8()).object(); };
    const auto installs = QDir(directory).filePath(u"providers"_s);
    const auto mediaPath = QDir(directory).filePath("film.mkv");
    write(mediaPath, "film");
    const auto states = QDir(directory).filePath("states");
    QString viewer;
    {
        Window initial(directory);
        viewer = initial.addFolder("viewer");
        initial.saved(QString(ProviderAccountsKey));
        initial.database.saveSetting(u"settingsSync/accountId"_s, viewer);
    }
    {
        Window first(directory);
        Window second(directory);

        const auto package = [](const QString& id) {
            return ProviderFixture::withManifest(
                ProviderFixture::package(id), { { "optionalCapabilities", QJsonArray { "settingsStorage" } } });
        };
        first.registry.setInstallDirectory(installs);
        second.registry.setInstallDirectory(installs);
        QCoro::waitFor(first.registry.install(package("fixture.a"), {}, {}, 0, ProviderApproval::Viewer));
        QCoro::waitFor(second.registry.install(package("fixture.b"), {}, {}, 0, ProviderApproval::Viewer));
        first.database.flush(); // saved() waits for its own window only
        expect(object(second.saved(u"providers/approvals/1"_s)).keys() == QStringList { "fixture.a", "fixture.b" },
            "what the viewer allowed a source");

        const auto origins = QString(ProviderOriginsKey);
        const auto origin = [](const QString& feed) { return QJsonObject { { "channel", "url" }, { "feed", feed } }; };
        const QJsonObject before { { "fixture.a", origin("https://a.example/") },
            { "fixture.b", origin("https://b.example/") } };
        first.database.saveSetting(origins, QString::fromUtf8(QJsonDocument(before).toJson()));
        first.database.flush();
        QNetworkAccessManager network;
        ProviderStore store(&second.registry, &second.database, &network, QUrl(u"https://store.example/"_s));
        SpoolTests::waitUntil([&] { return !store.installedProviders().isEmpty(); }, "installed sources load");
        second.database.flush();
        QCoreApplication::processEvents();
        auto after = before;
        after.insert("fixture.c", origin("https://c.example/"));
        first.database.saveSetting(origins, QString::fromUtf8(QJsonDocument(after).toJson()));
        first.database.flush();
        store.uninstall("fixture.b");
        SpoolTests::waitUntil(
            [&] { return !object(second.saved(origins)).contains("fixture.b"); }, "the removed source is forgotten");
        expect(object(second.saved(origins)).keys() == QStringList { "fixture.a", "fixture.c" },
            "where a source came from");

        const auto hidden = u"home/hiddenProviderIds"_s;
        first.settings.setValue(hidden, u"one"_s);
        SpoolTests::waitUntil([&] { return first.saved(hidden) == u"one"_s; }, "the first hidden source is saved");
        second.settings.setValue(hidden, u"two"_s);
        SpoolTests::waitUntil([&] { return second.saved(hidden).contains(u"two"_s); }, "the second one too");
        expect(second.saved(hidden).split(u',').size() == 2, "sources hidden from Home");

        auto chain = AudioFilters::defaults().filters.front().definition().toVariantMap();
        chain.insert("name", "First");
        auto another = chain;
        another.insert("name", "Second");
        const auto chains = QString::fromLatin1(AudioFilters::ProfileKey);
        require(first.settings.saveAudioFilter({}, chain).isEmpty(), "a chain is saved in the first window");
        SpoolTests::waitUntil([&] { return first.saved(chains).contains("First"); }, "the first chain is saved");
        require(second.settings.saveAudioFilter({}, another).isEmpty(), "and one in the second window");
        SpoolTests::waitUntil([&] { return second.saved(chains).contains("Second"); }, "the second chain is saved");
        expect(second.saved(chains).contains("First"), "saved audio chains");

        first.settings.setServerValue(u"playback/unlimitedLocalBitrate"_s, true, viewer);
        first.database.flush();
        second.settings.setServerValue(u"playback/preferRemux"_s, true, viewer);
        expect(object(second.saved(QString(ServerOverridesKey))).value(viewer).toObject().size() == 2,
            "playback settings of one account");

        SettingsSyncController firstSync(&first.settings, &first.database, &first.registry, nullptr, QByteArray("one"));
        SettingsSyncController secondSync(
            &second.settings, &second.database, &second.registry, nullptr, QByteArray("two"));
        QCoro::waitFor(firstSync.loadLocalAsync());
        QCoro::waitFor(secondSync.loadLocalAsync());
        const auto exclusions = u"settingsSync/overrides"_s;
        firstSync.setSettingEnabled(u"theme/accent"_s, false);
        SpoolTests::waitUntil([&] { return first.saved(exclusions).contains("theme/accent"); }, "exclusion is saved");
        secondSync.setSettingEnabled(u"i18n/locale"_s, false);
        SpoolTests::waitUntil([&] { return second.saved(exclusions).contains("i18n/locale"); }, "the other one too");
        expect(second.saved(exclusions).contains("theme/accent"), "settings kept out of sync");

        std::vector<LibraryItem> shown(2);
        shown[0].id = "library-1";
        shown[1].id = "library-2";
        first.libraries.setLibraries(shown);
        second.libraries.setLibraries(shown);
        first.libraries.hideLibrary("library-1");
        second.libraries.hideLibrary("library-2");
        LibraryListModel next;
        next.setLibraries(shown);
        expect(next.rowCount() == 0, "hidden libraries");

        // The older sign-in of a window that never saw the newer one.
        first.registry.restartAccount(viewer, { { "token", "newer" } });
        SpoolTests::waitUntil([&] { return CredentialStore::load(viewer).contains("newer"); }, "a sign-in is renewed");
        second.signIn("someone");
        const auto someone = second.registry.accountList().back().id;
        SpoolTests::waitUntil([&] { return !CredentialStore::load(someone).isEmpty(); }, "another sign-in is stored");
        QCoreApplication::processEvents();
        second.registry.setAccountEnabled(someone, false);
        second.database.flush();
        expect(CredentialStore::load(viewer).contains("newer"), "a renewed sign-in");
    }
    {
        LocalProvider first(viewer, { directory }, nullptr, {}, states);
        LocalProvider second(viewer, { directory }, nullptr, {}, states);
        first.scan();
        second.scan();
        const auto id = QCoro::waitFor(first.searchItems(u"film"_s, 1)).front().id;
        QCoro::waitFor(first.setItemFavorite(id, true));
        first.shutdown();
        QCoro::waitFor(second.setItemPlaybackPosition(id, 1234));
        second.shutdown();
        require(QThreadPool::globalInstance()->waitForDone(10000), "both local edits reach disk");
        const auto saved = QJsonDocument::fromJson(read(QDir(states).filePath(id + u".json"_s))).object();
        require(saved.value("resumeTicks").toString() == u"1234"_s, "the second window's own change is saved");
        expect(saved.value("favorite").toBool(), "a favourite among files on this device");
    }
    if (hasDownloads) {
        const auto list = QDir(directory).filePath("downloads.json");
        const auto rows = [&] {
            QStringList items;
            for (const auto& row : QJsonDocument::fromJson(read(list)).object().value("jobs").toArray())
                items.append(
                    row.toObject().value("itemId").toString() + u' ' + row.toObject().value("state").toString());
            return items;
        };
        const auto job = [&](const QString& item, const QString& state) {
            return QJsonObject { { "id", QUuid::createUuid().toString(QUuid::WithoutBraces) }, { "itemId", item },
                { "path", folder.filePath(item) }, { "state", state } };
        };
        QJsonArray jobs { job("kept", "complete"), job("gone", "failed"), job("done", "downloading") };
        const auto save
            = [&] { write(list, QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", jobs } }).toJson()); };
        save();
        DatabaseManager database;
        ProviderRegistry registry(&database);
        SourceHub hub(&registry);
        {
            DownloadManager second(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
            {
                DownloadManager third(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
                third.remove(third.statusFor("gone").value("id").toString());
            }
            auto finished = jobs[2].toObject();
            finished.insert("state", "complete");
            jobs = { jobs[0], finished, job("added", "complete") };
            save();
            changeDownloadFolder(second, directory);
        }
        require(
            QJsonDocument::fromJson(read(list)).object().value("destination") == QDir(directory).filePath("downloads"),
            "its own change is saved");
        expect(rows() == QStringList { "kept complete", "done complete", "added complete" }, "the list of downloads");
    }
    require(lost.isEmpty(), qPrintable(u"another window's save is kept, but lost: "_s + lost.join(u"; "_s)));
}

// One window acts between another's look at a list and its save, or while the
// other holds it: nothing removed comes back, and nothing newer is undone.
void windowsTakeTurns(const QString& directory, const QDir& folder)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    QStringList lost;
    const auto expect = [&lost](bool kept, const char *what) {
        if (!kept)
            lost.append(QString::fromLatin1(what));
    };
    const auto object = [](const QString& text) { return QJsonDocument::fromJson(text.toUtf8()).object(); };
    const auto settled = [] { SpoolTests::waitForEvent([] { return false; }, 300); };
    const auto chains = QString::fromLatin1(AudioFilters::ProfileKey);
    const auto overrides = QString(ServerOverridesKey);
    const auto remux = u"playback/preferRemux"_s, bitrate = u"playback/unlimitedLocalBitrate"_s;
    QString viewer, gone, chain;
    {
        Window initial(directory);
        viewer = initial.addFolder("viewer");
        gone = initial.addFolder("gone");
        initial.settings.setServerValue(bitrate, true, viewer);
        auto definition = AudioFilters::defaults().filters.front().definition().toVariantMap();
        definition.insert("name", "Mine");
        require(initial.settings.saveAudioFilter({}, definition).isEmpty(), "a chain is saved");
        for (const auto& row : initial.settings.audioFilters())
            if (row.toMap().value("name") == "Mine")
                chain = row.toMap().value("id").toString();
        require(initial.settings.setAudioFilterEnabled(chain, true).isEmpty(), "and used");
        SpoolTests::waitUntil([&] { return initial.saved(chains).contains("Mine"); }, "the chain is stored");
    }
    {
        Window first(directory);
        Window second(directory);
        first.registry.restartAccount(viewer, { { "token", "newer" } });
        SpoolTests::waitUntil([&] { return CredentialStore::load(viewer).contains("newer"); }, "a sign-in is renewed");
        second.registry.restartAccount(viewer, { { "option", true } });
        SpoolTests::waitUntil([&] { return CredentialStore::load(viewer).contains("option"); }, "an option is saved");
        expect(CredentialStore::load(viewer).contains("newer"), "2: a sign-in renewed before an option changed");

        // Corrupt the stored document through the same backend the window
        // uses. On Apple mobile the sign-in lives in Keychain, not a file.
        const auto stored = CredentialStore::load(viewer);
        require(CredentialStore::save(viewer, "?"), "make the saved sign-in unreadable");
        second.registry.restartAccount(viewer, { { "option", false } });
        settled();
        expect(CredentialStore::load(viewer) == "?", "2: an unreadable sign-in is not replaced by an old one");
        require(CredentialStore::save(viewer, stored), "restore the saved sign-in");

        // Nor can it read who is on the list.
        const auto database = QDir(directory).filePath("state.sqlite");
        alter(database, u"ALTER TABLE kv RENAME TO away"_s);
        second.registry.restartAccount(viewer, { { "option", "unlisted" } });
        settled();
        expect(CredentialStore::load(viewer) == stored, "1: without the list of accounts no sign-in is saved");
        alter(database, u"ALTER TABLE away RENAME TO kv"_s);
        second.registry.restartAccount(viewer, { { "option", "listed" } });
        // A save is still in flight. Use the store's reader, which shares the
        // writer's mutex: an open QFile can prevent replacement on Windows.
        SpoolTests::waitForEvent([&] { return CredentialStore::load(viewer).contains("listed"); }, 3000);
        const auto listed = CredentialStore::load(viewer);
        expect(listed.contains("listed") && listed.contains("newer"),
            "1: it is saved once the list can be read, with the newer sign-in");

        first.settings.resetServerValue(bitrate, viewer);
        first.database.flush();
        second.settings.setServerValue(remux, true, viewer);
        expect(object(second.saved(overrides)).value(viewer).toObject().keys() == QStringList { remux },
            "9: an account's last setting stays reset");

        require(first.settings.removeAudioFilter(chain).isEmpty(), "the chain is removed");
        SpoolTests::waitUntil([&] { return !first.saved(chains).contains("Mine"); }, "its removal is saved");
        const auto other = AudioFilters::defaults().filters.last().id;
        require(second.settings.setAudioFilterEnabled(other, true).isEmpty(), "another chain is used");
        SpoolTests::waitUntil(
            [&] {
                QString error;
                const auto profile = AudioFilters::decodeProfile(second.saved(chains), error);
                return profile && std::ranges::any_of(profile->defaultStack.entries, [&](const auto& entry) {
                    return entry.id == other && entry.enabled;
                });
            },
            "that is saved");
        expect(!second.saved(chains).contains("Mine"), "10: a removed audio chain stays removed");

        std::vector<LibraryItem> shown(3);
        shown[0].id = "shelf-1";
        shown[1].id = "shelf-2";
        shown[2].id = "shelf-3";
        first.libraries.setLibraries(shown);
        second.libraries.setLibraries(shown);
        first.libraries.moveLibrary(2, 0);
        second.libraries.hideLibrary("shelf-2");
        LibraryListModel next;
        next.setLibraries(shown);
        expect(next.rowCount() == 2 && next.libraryAt(0).id == u"shelf-3"_s, "11: the order of libraries");

        // The second window cannot save its list any more, and still shows
        // the viewer whom the first one removes.
        first.remove(gone);
        SpoolTests::waitUntil([&] { return CredentialStore::load(gone).isEmpty(); }, "the sign-in is removed");
        alter(QDir(directory).filePath("state.sqlite"),
            u"CREATE TRIGGER refuse BEFORE UPDATE ON kv BEGIN SELECT RAISE(ABORT, 'refused'); END"_s);
        second.registry.setAccountEnabled(viewer, false);
        second.registry.restartAccount(gone, { { "token", "late" } });
        settled();
        expect(CredentialStore::load(gone).isEmpty(), "1: a removed sign-in stays removed");
        alter(QDir(directory).filePath("state.sqlite"), u"DROP TRIGGER refuse"_s);
    }
    {
        const auto path = QDir(directory).filePath("watch-history.json");
        WatchHistoryModel history(path);
        history.setAccounts({ account }, { account });
        history.record(account, film(), 100, 200, false);
        const auto before = read(path);
        auto another = film();
        another.id = "0123abcd:another";
        another.title = "Another Film";
        {
            FileLock other(path + ".lock");
            require(other.take() == FileLock::State::Mine, "another window is about to save the history");
            history.clearAll();
            history.record(account, another, 100, 200, false);
            history.setCompleted(account, another.id, true);
            expect(read(path) == before, "5: a history is not cleared under another window's save");
            expect(history.rowCount() == 1, "5: but here it shows at once");
        }
        SpoolTests::waitForEvent([&] { return !read(path).contains("Example Film"); }, 3000);
        WatchHistoryModel reread(path);
        reread.setAccounts({ account }, { account });
        expect(reread.rowCount() == 1 && field(reread, 0, WatchHistoryModel::TitleRole) == "Another Film"
                && field(reread, 0, WatchHistoryModel::CompletedRole).toBool(),
            "5: what waited is saved by itself, in order");
        SpoolTests::whileBusy(path, [&] {
            WatchHistoryModel closing(path);
            closing.setAccounts({ account }, { account });
            closing.setCompleted(account, another.id, false);
        });
        expect(read(path).contains("\"completed\":false"), "a change just before closing is saved");
        {
            FileLock other(path + ".lock");
            require(other.take() == FileLock::State::Mine, "another window keeps the history");
            FileLock::closingLeftMs = 100;
            WatchHistoryModel(path).clearAll();
            expect(FileLock::closingLeftMs <= 0, "closing waits only so long");
            WatchHistoryModel(path).clearAll();
            FileLock::closingLeftMs = 1000;
        }
    }
    const auto list = QDir(directory).filePath("downloads.json");
    DatabaseManager database;
    ProviderRegistry registry(&database);
    SourceHub hub(&registry);
    {
        write(list, "{\"version\":2,");
        FileLock other(list + ".lock");
        require(other.take() == FileLock::State::Mine, "another window repairs a damaged list");
        DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
        expect(setAside(directory, "downloads.json").isEmpty(), "7: only the window with the lock sets a list aside");
    }
    const auto part = folder.filePath("paused.part");
    const auto failed = folder.filePath("failed.part");
    const auto watched = folder.filePath("watched");
    const auto rows = [&] {
        QStringList states;
        for (const auto& row : object(QString::fromUtf8(read(list))).value("jobs").toArray())
            states.append(row.toObject().value("state").toString());
        return states;
    };
    const auto job = [&](const QString& item, const QString& state) {
        return QJsonObject { { "id", QUuid::createUuid().toString(QUuid::WithoutBraces) }, { "itemId", item },
            { "path", folder.filePath(item) },
            { "temporary", state == "complete" ? QString() : folder.filePath(item + ".part") }, { "state", state } };
    };
    using Storage = DownloadManager::Storage;
    for (const auto storage : { Storage::Selectable, Storage::Private, Storage::Purgeable }) {
        if (!hasDownloads && storage != Storage::Selectable)
            continue;
        write(part, "part");
        write(failed, "failed");
        write(watched, "film");
        const QJsonArray jobs { job("paused", "paused"), job("failed", "failed"), job("watched", "complete") };
        write(list, QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", jobs } }).toJson());
        std::optional<DownloadManager> first(std::in_place, &hub, directory, nullptr, nullptr, storage);
        DownloadManager second(&hub, directory, nullptr, nullptr, storage);
        const auto row
            = [](const DownloadManager& downloads, const QString& item) { return downloads.statusFor(item); };
        SpoolTests::waitUntil(
            [&] {
                return row(second, "paused").value("received").toLongLong() == 4
                    && row(second, "failed").value("received").toLongLong() == 6;
            },
            "the second window checks the parts");
        require(row(second, "paused").value("received").toLongLong() == 4
                && row(second, "failed").value("received").toLongLong() == 6,
            "the second window finds both partial files");
        {
            FileLock other(list + ".lock");
            require(other.take() == FileLock::State::Mine, "another window saves the list");
            second.remove(row(second, "watched").value("id").toString());
            expect(QFile::exists(watched) && row(second, "watched").value("state") == "removing",
                "6: deletion waits until the list can record it");
            expect(rows().size() == 3, "6: no save without the lock");
        }
        SpoolTests::waitUntil([&] { return row(second, "watched").isEmpty(); }, "the watched file is removed");
        expect(!QFile::exists(watched), "6: removal takes effect after the lock is released");
        SpoolTests::waitForEvent([&] { return rows().size() == 2; }, 8000);
        expect(rows() == QStringList { "paused", "failed" }, "6: and the change is saved later by itself");
        const auto paused = row(second, "paused").value("id").toString();
        second.resume(paused);
        expect(row(second, "paused").value("state") == "paused", "3: a paused download goes on in one window only");
        second.cancel(paused);
        second.retry(row(second, "failed").value("id").toString());
        second.remove(row(second, "failed").value("id").toString());
        second.cancelAll();
        second.clearFinished();
        expect(QFile::exists(part) && QFile::exists(failed) && rows() == QStringList { "paused", "failed" },
            "4: the other window's partial files and rows stay");
        first->cancel(paused);
        first.reset();
        SpoolTests::waitForEvent([&] { return row(second, "paused").value("state") == "cancelled"; }, 8000);
        expect(row(second, "paused").value("state") == "cancelled" && row(second, "failed").contains("elsewhere")
                && !row(second, "failed").value("elsewhere").toBool(),
            "12: the window that is left takes over");
    }
    require(lost.isEmpty(), qPrintable(u"windows undo each other: "_s + lost.join(u"; "_s)));
}

// The system drops a lock with its process, and a file left behind means nothing.
void lockRules(const QString& directory)
{
    using State = FileLock::State;
    const auto path = QDir(directory).filePath("some.lock");
    write(path, "4711\nspool\nanother-host\n\n\n");
    {
        std::optional<FileLock> first(path);
        require(first->take() == State::Mine && first->take() == State::Mine, "an old file is no lock");
        require(FileLock(path).take(50) == State::Busy, "a lock is held once");
#if defined(Q_OS_UNIX) && QT_CONFIG(process)
        QProcess helper;
        helper.start("sleep", { "60" });
        require(helper.waitForStarted(), "a helper program starts");
        first.reset();
        FileLock second(path);
        require(second.take() == State::Mine, "a program that Spool started does not keep it");
        helper.kill();
        helper.waitForFinished();
#endif
    }
#if defined(Q_OS_UNIX) && QT_CONFIG(process) // Not on iOS and tvOS.
    int ready[2];
    require(pipe(ready) == 0, "a pipe");
    const pid_t child = fork();
    if (child == 0) {
        close(ready[0]);
        FileLock held(path);
        const char mine = held.take() == State::Mine ? 'y' : 'n';
        [[maybe_unused]] const auto told = ::write(ready[1], &mine, 1);
        for (;;)
            pause();
    }
    close(ready[1]); // Or a child that dies early is never noticed.
    char mine = 0;
    pollfd answer { ready[0], POLLIN, 0 };
    require(child > 0 && poll(&answer, 1, 30000) == 1 && ::read(ready[0], &mine, 1) == 1 && mine == 'y',
        "another process takes the lock");
    require(FileLock(path).take() == State::Busy, "and holds it");
    require(kill(child, SIGKILL) == 0 && waitpid(child, nullptr, 0) == child, "it is killed");
    close(ready[0]);
#endif
    require(FileLock(path).take() == State::Mine, "the lock is free again");
}

// One window among lock files that an earlier Spool left on a computer of
// another name, or empty, or in a folder that cannot lock at all.
void aloneWithLocks(const QString& directory, bool impossible)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    const QDir data(directory);
    const QStringList names { "watch-history.json.lock", "downloads.json.lock", "transfers.lock", "credentials.lock" };
    for (const auto& name : names)
        if (impossible)
            require(data.mkdir(name), "nothing can be locked");
        else
            write(data.filePath(name), name.startsWith('t') ? "" : "4711\nspool\nanother-host\n\n\n");
    const auto list = data.filePath("downloads.json"), part = data.filePath("film.mkv.part");
    write(part, "part");
    // The other one was renamed, and Spool ended before it could say so.
    write(data.filePath("done.mkv"), "whole");
    const auto job = [&](const QString& name, const QString& state) {
        return QJsonObject { { "id", QUuid::createUuid().toString(QUuid::WithoutBraces) }, { "itemId", name },
            { "path", data.filePath(name + ".mkv") }, { "temporary", data.filePath(name + ".mkv.part") },
            { "state", state } };
    };
    write(list,
        QJsonDocument(QJsonObject { { "version", 2 },
                          { "jobs", QJsonArray { job("film", "paused"), job("done", "downloading") } } })
            .toJson());
    Window window(directory);
    const auto viewer = window.addFolder("viewer");
    SpoolTests::waitForEvent([&] { return !CredentialStore::load(viewer).isEmpty(); }, 3000);
    require(!CredentialStore::load(viewer).isEmpty(), "the only window saves a sign-in");
    window.history.setAccounts({ account }, { account });
    window.history.record(account, film(), 100, 200, false);
    require(read(data.filePath("watch-history.json")).contains("Example Film"), "and what was watched");

    SourceHub hub(&window.registry);
    DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::Storage::Selectable);
    SpoolTests::waitUntil(
        [&] { return downloads.statusFor("done").value("state") == "complete"; }, "the renamed film is found");
    const auto done = downloads.statusFor("done");
    require(done.value("state") == "complete" && done.value("received").toLongLong() == 5
            && !read(list).contains("downloading"),
        "a film that was finished before the list was saved is there");
    const auto mine = [&] { return !downloads.statusFor("film").value("elsewhere").toBool(); };
    require(mine(), "and it goes on with its downloads");
    if (impossible) {
        for (const auto& name : names)
            require(data.rmdir(name), "locking works again");
        FileLock other(data.filePath("transfers.lock"));
        require(other.take() == FileLock::State::Mine, "another window comes first");
        SpoolTests::waitUntil([&] { return !mine(); }, "then the downloads are left to that one");
    }
    SpoolTests::waitUntil(
        [&] {
            downloads.cancel(downloads.statusFor("film").value("id").toString());
            return !QFile::exists(part);
        },
        "it can cancel its download");
}

void downloadNeedsSignIn(const QString& directory, const QDir& folder)
{
    const QDir data(directory);
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", data.filePath("credentials").toUtf8());
    const auto installs = data.filePath("providers");
    require(ProviderPackage::install(ProviderFixture::package("fixture.download"), installs).has_value(),
        "the saved download's provider is installed");
    Connection connection(directory);
    const QJsonObject saved { { "id", account }, { "module", "fixture.download" }, { "enabled", true } };
    connection.database.saveSetting(QString(ProviderAccountsKey),
        QString::fromUtf8(
            QJsonDocument(QJsonObject { { "format", 2 }, { "accounts", QJsonArray { saved } } }).toJson()));
    const auto item = SourceHub::scoped(account, "film");
    const auto part = folder.filePath("film.mkv.part");
    write(part, "part");
    const QJsonObject job { { "id", QUuid::createUuid().toString(QUuid::WithoutBraces) }, { "itemId", item },
        { "path", folder.filePath("film.mkv") }, { "temporary", part }, { "state", "downloading" } };
    write(data.filePath("downloads.json"),
        QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", QJsonArray { job } } }).toJson());
    ProviderRegistry registry(&connection.database);
    registry.setInstallDirectory(installs);
    registry.loadModules();
    SourceHub hub(&registry);
    DownloadManager downloads(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
    const auto row = [&] { return downloads.statusFor(item); };
    require(row().value("state") == "queued", "a restored download waits for startup");
    QCoro::waitFor(registry.restore());
    SpoolTests::waitUntil(
        [&] { return row().value("received").toLongLong() == 4; }, "the restored download finds the partial file");
    require(registry.credentialsUnavailable(account), "the restored account's sign-in cannot be read");
    require(row().value("waiting") == "credentials", "a stopped account tells the viewer how to resume the download");
    registry.removeAccount(account);
    SpoolTests::waitUntil([&] { return row().value("state") == "failed"; }, "a forgotten account ends the wait");
    require(read(part) == "part", "forgetting the account keeps the partial download");
}

void oneWindowDownloads(const QString& directory)
{
    write(QDir(directory).filePath(u"downloads.json"_s), sample("downloads-2.json"));
    Window window(directory);
    SourceHub hub(&window.registry);
    DownloadManager first(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
    DownloadManager second(&hub, directory, nullptr, nullptr, DownloadManager::localStorage());
    // With its account gone, a download that goes on ends there and then.
    emit hub.browseSourcesChanged();
    const auto state = [](const DownloadManager& downloads) {
        return downloads.statusFor(u"0123abcd:episode-1"_s).value("state").toString();
    };
    SpoolTests::waitUntil([&] { return state(first) == u"failed"_s; }, "the first window checks the drive");
    require(state(first) == u"failed"_s && state(second) == u"queued"_s,
        "a second window leaves the file the first one is writing alone");
}

// The list is read under the writer's lock, so a save that waited for another
// process builds on what that one wrote.
void waitsForAnotherProcess(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    Window window(directory);
    const auto id = window.addFolder("first");
    const QString key(ProviderAccountsKey);
    auto list = QJsonDocument::fromJson(window.saved(key).toUtf8()).object();
    auto rows = list.value("accounts").toArray();
    rows.append(QJsonObject { { "id", account }, { "module", "fixture.absent" } });
    list.insert("accounts", rows);
    {
        auto other = QSqlDatabase::addDatabase(u"QSQLITE"_s, u"other-process"_s);
        other.setDatabaseName(QDir(directory).filePath("state.sqlite"));
        require(other.open(), "another process opens the state database");
        QSqlQuery query(other);
        require(query.exec(u"BEGIN IMMEDIATE"_s) && query.prepare(u"UPDATE kv SET value = ? WHERE key = ?"_s),
            "it holds the writer lock");
        query.addBindValue(QString::fromUtf8(QJsonDocument(list).toJson(QJsonDocument::Compact)));
        query.addBindValue(key);
        require(query.exec(), "it changes the list");
        window.registry.setAccountEnabled(id, false);
        bool released = false;
        QTimer::singleShot(100, [&] { released = QSqlQuery(other).exec(u"COMMIT"_s); });
        SpoolTests::waitUntil([&] { return released; }, "it lets go of the lock");
    }
    QSqlDatabase::removeDatabase(u"other-process"_s);
    require(window.listed() == QStringList { id, account } && window.database.unsavedReason().isEmpty(),
        "a save that had to wait keeps what the other process added");
}

// A write already under way may land after both windows learn of a removal,
// and a folder may refuse to go. The next start that can finishes both.
void cleanupIsRepeated(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    const auto progress = [&](const QString& id) { return localStateDirectory(directory, id); };
    QString gone, kept;
    {
        Window initial(directory);
        gone = initial.addFolder("first");
        kept = initial.addFolder("second");
    }
    const auto marker = u"providers/removed/1/"_s + gone;
    const auto use = [&](Window& window, const QString& id, const QString& version = "http1") {
        window.history.record(id, film(), 100, 200, false);
        window.settings.setServerValue(httpVersion, version, id);
        window.database.saveSeriesTrackPreference(
            { id, "series" }, TrackKind::Audio, SeriesTrackPreference { "lang:en", 1, false });
        window.database.saveSetting("settingsSync/state/" + id, "ledger");
        queuePlay(window.outbox, id);
        QSettings().setValue(libraryViewSettingsKey(id, "library"), "saved");
        require(QDir().mkpath(progress(id)), "local progress exists");
        write(QDir(progress(id)).filePath("position.json"), "{}");
    };
    const auto traces = [&](Window& window, const QString& id) {
        WatchHistoryModel history(QDir(directory).filePath("watch-history.json"));
        history.setAccounts({ id }, { id });
        return QList<bool> { history.rowCount() > 0, window.saved(QString(ServerOverridesKey)).contains(id),
            QCoro::waitFor(window.database.loadSeriesTrackPreferences({ id, "series" })).audio.has_value(),
            window.saved(PlayOutboxKey).contains(id), !window.saved("settingsSync/state/" + id).isEmpty(),
            QSettings().contains(libraryViewSettingsKey(id, "library")) };
    };
    {
        Window first(directory);
        use(first, gone);
        use(first, kept);
        const auto earlierPlays = first.saved(PlayOutboxKey);
        Window second(directory);
        first.remove(gone);
        require(!traces(first, gone).contains(true) && !QDir(progress(gone)).exists(),
            "a removal clears the viewer's data at once");
        require(!traces(first, kept).contains(false), "and leaves the other viewer's");
        SpoolTests::waitUntil([&] { return !second.registry.accountSaved(gone); }, "both windows saw the removal");
        // Write directly to each store, as if a save started before removal
        // came in late. The outbox itself now refuses such an addition.
        use(second, gone, "tcp");
        require(!second.saved(PlayOutboxKey).contains(gone), "the second window refuses a new play for that viewer");
        second.database.saveSetting(PlayOutboxKey, earlierPlays);
        require(!traces(second, gone).contains(false), "all six late writes reached disk");
    }
    QFile::setPermissions(progress(gone), QFileDevice::ReadOwner | QFileDevice::ExeOwner);
    [[maybe_unused]] const bool locked = !QFileInfo(progress(gone)).isWritable();
    {
        Window start(directory);
        require(!traces(start, gone).contains(true), "the next start clears what came late");
        require(!traces(start, kept).contains(false) && QDir(progress(kept)).exists("position.json"),
            "and leaves the other viewer's data again");
#ifndef Q_OS_WIN // Which deletes a folder marked read-only all the same.
        require(QDir(progress(gone)).exists() == locked, "the folder cannot be deleted");
#endif
        SpoolTests::waitUntil([&] { return QDir(progress(gone)).exists() != start.saved(marker).isEmpty(); },
            "a folder that could not be deleted keeps the removal open");
    }
    QFile::setPermissions(progress(gone), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    Connection connection(directory);
    connection.database.saveSetting(marker, "1");
    const auto credential = QDir(directory).filePath(
        "credentials/" + QCryptographicHash::hash(gone.toUtf8(), QCryptographicHash::Sha256).toHex());
    require(QDir().mkpath(credential + "/in-the-way"), "a folder stands in the way of a credential file");
    // A store such as Keychain can delete the sign-in despite the folder.
    const bool blocked = !CredentialStore::remove(gone);
    {
        Window start(directory);
        // Credentials are deleted and saved in turn, so this comes after.
        const auto added = start.addFolder("third");
        SpoolTests::waitUntil([&] { return !CredentialStore::load(added).isEmpty(); }, "a later sign-in is stored");
        QCoreApplication::processEvents();
        require(!QDir(progress(gone)).exists(), "the progress folder is gone");
        SpoolTests::waitUntil([&] { return start.saved(marker).isEmpty() != blocked; },
            "only a sign-in that could not be deleted keeps the removal open");
    }
    require(QDir(credential).removeRecursively() && CredentialStore::save(gone, "{}"), "the sign-in can be deleted");
    if (!blocked)
        connection.database.saveSetting(marker, "1");
    Window start(directory);
    SpoolTests::waitUntil([&] { return start.saved(marker).isEmpty(); }, "a later start finishes it");
    require(CredentialStore::load(gone).isEmpty(), "and the sign-in is gone");
}

// A sign-in that has to wait for a removal brings its viewer back all the same.
// What the credential store refused for a while is made good in the same session.
void refusedSignIns(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    const auto pathOf = [&](const QString& id) {
        return QDir(directory).filePath(
            "credentials/" + QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256).toHex());
    };
    const auto obstruct = [&](const QString& id) {
        const auto path = pathOf(id);
        require((!QFile::exists(path) || QFile::remove(path)) && QDir().mkpath(path + "/in-the-way"),
            "a folder stands in the way of a credential file");
    };
    const auto allow = [&](const QString& id, const QString& secret) {
        require(QDir(pathOf(id)).removeRecursively() && CredentialStore::save(id, secret), "it can be reached again");
    };
    const auto renew = [](Window& window, const QString& id, const QString& token) {
        window.registry.restartAccount(id, { { "token", token } });
    };
    std::optional<Window> window(std::in_place, directory);
    const auto add = [&](const QString& name) {
        const auto id = window->addFolder(name);
        SpoolTests::waitUntil([&] { return !CredentialStore::load(id).isEmpty(); }, "a sign-in is stored");
        QCoreApplication::processEvents();
        return id;
    };
    const auto gone = add("first"), kept = add("second");
    obstruct(gone);
    const bool blockedRemoval = !CredentialStore::remove(gone);
    if (!blockedRemoval)
        allow(gone, "{}");
    window->remove(gone);
    const auto later = add("third"); // Stored in turn, so this comes after.
    if (blockedRemoval) {
        allow(gone, "{}");
        const auto timers = window->registry.findChildren<QTimer *>(Qt::FindDirectChildrenOnly);
        require(
            std::ranges::any_of(timers, &QTimer::isActive), "a removed sign-in that is still there is not forgotten");
        for (auto *timer : timers)
            QMetaObject::invokeMethod(timer, "timeout");
    }
    SpoolTests::waitUntil([&] { return CredentialStore::load(gone).isEmpty(); }, "it goes without a new start");

    const auto before = CredentialStore::load(kept);
    obstruct(kept);
    const bool blockedSave = !CredentialStore::save(kept, before);
    renew(*window, kept, "renewed");
    renew(*window, later, "renewed");
    // No event is handled here, so this window has not heard of the failure.
    for (int i = 0; i < 1000 && !CredentialStore::load(later).contains("renewed"); ++i)
        QThread::msleep(10);
    const auto lock = QDir(directory).filePath("credentials.lock");
    require(CredentialStore::load(later).contains("renewed") && FileLock(lock).take(10000) == FileLock::State::Mine,
        "the store has answered");
    if (blockedSave)
        allow(kept, before);
    window.reset();
    require(CredentialStore::load(kept).contains("renewed"), "a renewed sign-in is saved as Spool closes");

    window.emplace(directory);
    FileLock other(lock);
    SpoolTests::waitUntil([&] { return other.take() == FileLock::State::Mine; }, "another window uses the store");
    renew(*window, kept, "late");
    FileLock::closingLeftMs = 100;
    window.reset();
    require(FileLock::closingLeftMs <= 0 && CredentialStore::load(kept).contains("renewed"),
        "closing does not wait for that window to finish");
    FileLock::closingLeftMs = 1000;
}

void signInDuringRemoval(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    QString returning, leaving;
    {
        Window initial(directory);
        returning = initial.addFolder("returning");
        leaving = initial.addFolder("leaving");
    }
    {
        std::optional<Window> first(std::in_place, directory);
        Window second(directory);
        first->removeUnheard(returning);
        first.reset(); // with its last write to the credential store
        {
            auto other = QSqlDatabase::addDatabase(u"QSQLITE"_s, u"other-process"_s);
            other.setDatabaseName(QDir(directory).filePath("state.sqlite"));
            require(other.open() && QSqlQuery(other).exec(u"BEGIN IMMEDIATE"_s), "another process holds the lock");
            bool started = false;
            QObject::connect(&second.registry, &ProviderRegistry::sourceStarted, [&] { started = true; });
            second.registry.removeAccount(leaving);
            require(second.signIn("returning") == returning, "the viewer signs in again");
            SpoolTests::waitUntil([&] { return started; }, "their source starts");
            require(second.registry.removingAccount(leaving), "while the other removal waits");
            require(QSqlQuery(other).exec(u"COMMIT"_s), "it lets go of the lock");
        }
        QSqlDatabase::removeDatabase(u"other-process"_s);
        SpoolTests::waitUntil([&] { return !second.registry.removingAccount(leaving); }, "the removal commits");
        require(second.listed() == QStringList { returning }, "the sign-in is saved after it");
        SpoolTests::waitUntil([&] { return !CredentialStore::load(returning).isEmpty(); }, "with its credential");
        Window start(directory);
        require(start.registry.accountSaved(returning), "and the next start has the viewer");
        start.remove(returning);
        second.registry.setAccountEnabled(returning, false);
        require(second.listed().isEmpty(), "whom a later removal takes for good");
    }
}

// Another window removes a viewer just as this one reads the list.
void removedWhileStarting(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    QString id;
    {
        Window initial(directory);
        id = initial.addFolder("first");
    }
    const auto marker = u"providers/removed/1/"_s + id;
    Connection other(directory);
    {
        Connection starting(directory);
        QCoro::waitFor(starting.database.loadSettingAsync("ready"));
        ProviderRegistry registry(&starting.database);
        addNativeSource(registry, directory);
        auto restoring = registry.restore();
        starting.database.flush(); // its first read is done
        require(other.database
                    .updateSetting(
                        QString(ProviderAccountsKey), [](const QString&) { return uR"({"format":2,"accounts":[]})"_s; },
                        std::make_shared<AccountRemoval>(QStringList { id }))
                    .result(),
            "the removal commits between two reads");
        QCoro::waitFor(std::move(restoring));
    }
    require(!QCoro::waitFor(other.database.loadSettingAsync(marker)).isEmpty(), "an older list does not call it off");
    Window start(directory);
    SpoolTests::waitUntil([&] { return start.saved(marker).isEmpty(); }, "the next start finishes it");
    require(CredentialStore::load(id).isEmpty(), "with the sign-in");
}

void viewerReturns(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath("credentials").toUtf8());
    Connection connection(directory);
    DatabaseManager& database = connection.database;
    const QString key(ProviderAccountsKey);
    QString id, original;
    {
        Window first(directory);
        id = first.addFolder("first");
        original = QCoro::waitFor(database.loadSettingAsync(key));
        first.registry.removeAccount(id);
    }
    const auto removed = QCoro::waitFor(database.loadSettingAsync(key));
    require(original.contains(id) && !removed.contains(id), "the removal committed just before quitting");
    const auto progress = localStateDirectory(directory, id);
    require(QDir().mkpath(progress), "a returning viewer has progress");
    database.saveSeriesTrackPreference(
        { id, "series" }, TrackKind::Audio, SeriesTrackPreference { "lang:en", 1, false });
    for (const auto& list : { original, removed }) {
        database.saveSetting(key, list);
        database.flush();
        Window start(directory);
        require(QDir(progress).exists() && QCoro::waitFor(database.loadSeriesTrackPreferences({ id, "series" })).audio,
            "the restored viewer cancels the pending cleanup, even across a later stale save");
    }
}

void certificateRemoval(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath(u"credentials"_s).toUtf8());
    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath("cache.sqlite")), "account state opens");
    const QUrl server("https://removed.invalid"), shared("https://shared.invalid"), other("https://repository.invalid");
    const QUrl backup("https://earlier.invalid"), edge("https://cdn.example-media.net");
    const auto peer = u"89abcdef-0000-4000-8000-000000000002"_s;
    const auto earlier = u"bbbbabcd-0000-4000-8000-000000000004"_s;
    const auto row = [](const QString& id, const QJsonArray& origins) {
        return QJsonObject { { "id", id }, { "module", "fixture.absent" }, { "origins", origins } };
    };
    const QUrl apex("https://example-media.org");
    auto removed = row(
        account, { server.toString(), shared.toString(), backup.toString(), edge.toString(), apex.toString() + "/*" });
    removed.insert("key", "viewer");
    auto oldSignIn = removed;
    oldSignIn.insert("id", "ccccabcd-0000-4000-8000-000000000005");
    const QJsonArray rows { removed, row(peer, { shared.toString(), "https://example-media.net/*" }) };
    database.saveSetting(QString(ProviderAccountsKey),
        QString::fromUtf8(QJsonDocument(QJsonObject { { "format", 2 }, { "accounts", rows } }).toJson()));
    database.saveSetting(QString(ProviderAccountsKey) + "/invalid/copy",
        QString::fromUtf8(QJsonDocument(QJsonArray { row(earlier, { backup.toString() }), oldSignIn }).toJson()));
    const QSslCertificate cert(read(SpoolTests::fixturePath("tests/fixtures/tls-test-cert.pem")));
    for (const auto& origin : { server, shared, backup, other, edge, apex })
        TlsTrustController().rememberCertificate(origin, cert);
    for (int start = 0; start < 2; ++start) {
        ProviderRegistry registry(&database);
        SourceHub hub(&registry);
        LibraryListModel libraries;
        TlsTrustController trust;
        ArtworkService artwork(directory, 1024 * 1024, 1024 * 1024, 1, &trust);
        WatchHistoryModel history(QDir(directory).filePath("watch-history.json"));
        connectAccountCleanup(registry, libraries, trust, artwork, history, directory, directory);
        QCoro::waitFor(registry.restore());
        require(trust.isTrusted(other, cert), "two starts leave an exception with no account alone");
        require(trust.isTrusted(edge, cert), "another viewer's domain grant covers the shared host");
        require(registry.accountSaved(account) && trust.isTrusted(shared, cert) && trust.isTrusted(backup, cert),
            "another viewer and one in a damaged copy keep their shared certificates");
        if (start == 0) {
            // Stop the save at the boundary and quit without delivering its result.
            QObject::connect(&trust, &TlsTrustController::rememberedCertificatesChanged, [&] {
                alter(QDir(directory).filePath("state.sqlite"),
                    u"CREATE TRIGGER refuse BEFORE UPDATE ON kv WHEN old.key = 'providers/accounts/2' "
                    "BEGIN SELECT RAISE(ABORT, 'refuse removal'); END"_s);
            });
            registry.removeAccount(account);
            require(!trust.isTrusted(server, cert) && trust.isTrusted(other, cert),
                "only the unused certificate goes before the account list is saved");
        } else {
            require(!trust.isTrusted(apex, cert), "a domain grant forgets its own server");
            require(
                !trust.isTrusted(server, cert), "quitting before the save leaves the account without its exception");
        }
    }
}

void quitDuringRemoval(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath(u"credentials"_s).toUtf8());
    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath("cache.sqlite")), "account state opens");
    const auto off = u"89abcdef-0000-4000-8000-000000000002"_s;
    const auto downloads = u"spool-downloads"_s;
    const QUrl removed("https://removed.invalid"), kept("https://kept.invalid"), shared("https://shared.invalid");
    const auto row = [&](const QString& id, const QUrl& origin) {
        return QJsonObject { { "id", id }, { "module", "fixture.native" }, { "enabled", false },
            { "origins", QJsonArray { origin.toString(), shared.toString() } } };
    };
    const auto waiting = u"aaaaabcd-0000-4000-8000-000000000003"_s;
    const auto backup = u"bbbbabcd-0000-4000-8000-000000000004"_s;
    const QUrl unloadedOrigin("https://waiting.invalid"), backupOrigin("https://backup.invalid");
    const QUrl declared("https://declared.invalid");
    auto unloaded = row(waiting, unloadedOrigin);
    unloaded.insert("module", "fixture.absent");
    const QJsonArray rows { row(account, removed), row(off, kept), unloaded };
    database.saveSetting(QString(ProviderAccountsKey),
        QString::fromUtf8(QJsonDocument(QJsonObject { { "format", 2 }, { "accounts", rows } }).toJson()));
    const QSslCertificate cert(read(SpoolTests::fixturePath("tests/fixtures/tls-test-cert.pem")));
    QSettings settings;
    const auto view = [](const QString& id) { return libraryViewSettingsKey(id, SourceHub::scoped(id, "library")); };
    {
        ProviderRegistry registry(&database);
        addNativeSource(registry, directory);
        SourceHub hub(&registry);
        PlayOutbox outbox(&database, &hub, nullptr);
        outbox.setHeld(true);
        LibraryListModel libraries;
        TlsTrustController trust;
        ArtworkService artwork(directory, 1024 * 1024, 1024 * 1024, 1, &trust);
        WatchHistoryModel history(QDir(directory).filePath("watch-history.json"));
        connectAccountCleanup(registry, libraries, trust, artwork, history, directory, directory);
        QCoro::waitFor(registry.restore());
        for (const auto& origin : { removed, kept, shared, unloadedOrigin, backupOrigin, declared })
            trust.rememberCertificate(origin, cert);
        for (const auto& id : { account, off, downloads }) {
            database.saveSeriesTrackPreference(
                { id, "series" }, TrackKind::Audio, SeriesTrackPreference { "lang:en", 1, false });
            settings.setValue(view(id), "saved");
            require(QDir().mkpath(localStateDirectory(directory, id)), "local progress exists");
        }
        queuePlay(outbox, account);
        registry.removeAccount(account);
        queuePlay(outbox, account, "late"); // saved after the removal
        queuePlay(outbox, off);
        // Quit before the event loop delivers the result of the removal.
    }
    const auto traces = [&](const QString& id) {
        return QList<bool> { QCoro::waitFor(database.loadSeriesTrackPreferences({ id, "series" })).audio.has_value(),
            settings.contains(view(id)), QDir(localStateDirectory(directory, id)).exists() };
    };
    const auto plays = [&] { return QCoro::waitFor(database.loadSettingAsync(PlayOutboxKey)); };
    require(
        plays().contains(account) && plays().contains("late") && plays().contains(off), "the late play reached disk");
    require(plays().count("\"film\"") == 1, "a late save does not bring back what the removal cleared");
    require(!traces(account).contains(false), "the removal did not get its cleanup turn");
    database.saveSetting(QString(ProviderAccountsKey) + "/invalid/copy",
        QString::fromUtf8(QJsonDocument(QJsonArray { row(backup, backupOrigin) }).toJson()));
    database.flush();
    const auto state = QDir(directory).filePath("state.sqlite");
    const auto media = QDir(directory).filePath("local-state/media");
    require(QDir().mkpath(media), "a folder that is not account state exists");
    write(QDir(media).filePath("film.mp4"), "media");
#ifdef Q_OS_UNIX
    const auto link = localStateDirectory(directory, "link");
    require(QFile::link(media, link), "a link to media looks like a progress folder");
#endif
    for (const bool readable : { false, true }) {
        if (!readable)
            alter(state, u"ALTER TABLE kv RENAME TO kv_away"_s);
        ProviderRegistry registry(&database);
        addNativeSource(registry, directory, { declared.toString() });
        SourceHub hub(&registry);
        PlayOutbox outbox(&database, &hub, nullptr);
        outbox.setHeld(true);
        LocalProvider offline(downloads, {}, nullptr, {}, QDir(directory).filePath("offline-state"));
        hub.addSource(&offline);
        QSet<QString> owners;
        QObject::connect(&hub, &SourceHub::homeOwnersChanged, [&](const auto& ids) { owners = ids; });
        LibraryListModel libraries;
        TlsTrustController trust;
        ArtworkService artwork(directory, 1024 * 1024, 1024 * 1024, 1, &trust);
        WatchHistoryModel history(QDir(directory).filePath("watch-history.json"));
        connectAccountCleanup(registry, libraries, trust, artwork, history, directory, directory);
        QCoro::waitFor(registry.restore());
        require(read(QDir(media).filePath("film.mp4")) == "media", "cleanup leaves media files alone");
#ifdef Q_OS_UNIX
        require(QFileInfo(link).isSymLink(), "cleanup skips links in local state");
#endif
        require(!trust.isTrusted(removed, cert), "the certificate was forgotten before the removal committed");
        if (!readable)
            require(registry.accountListUnreadable() && owners.isEmpty() && !traces(account).contains(false),
                "an unreadable list cannot prove that any viewer is gone");
        require(!traces(off).contains(false) && trust.isTrusted(kept, cert) && trust.isTrusted(shared, cert),
            "a switched-off viewer keeps their settings, progress and both certificates");
        require(!traces(downloads).contains(false), "Downloads owns its data before restoration finishes");
        require(trust.isTrusted(unloadedOrigin, cert) && trust.isTrusted(backupOrigin, cert),
            "a missing provider and a viewer in a saved copy keep their certificates");
        require(trust.isTrusted(declared, cert), "the switched-off viewer also keeps their provider's declared origin");
        if (!readable) {
            alter(state, u"ALTER TABLE kv_away RENAME TO kv"_s);
            continue;
        }
        require(owners == QSet<QString> { off, downloads, waiting, backup } && !registry.accountList().empty()
                && !registry.accountList().front().enabled,
            "the saved removal left one switched-off viewer");
        require(!plays().contains(account) && plays().contains(off), "only the removed viewer's play goes");
        require(!traces(account).contains(true),
            "the next readable start clears the removed viewer's tracks, views and local state");
    }
}

// Storage that cannot be opened looks like a device without accounts. The
// history beside it belongs to accounts that will be back.
void missingDatabase(const QString& directory)
{
    const QString file = QDir(directory).filePath(u"watch-history.json"_s);
    write(file, sample("watch-history-1.json"));
    const QByteArray before = read(file);
    require(QDir(directory).mkpath(u"state.sqlite"_s), "the saved database is unavailable");
    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath(u"cache.sqlite"_s)), "the session starts without it");
    ProviderRegistry registry(&database);
    QCoro::waitFor(registry.restore());
    require(registry.restored() && registry.accounts().isEmpty() && !registry.accountListSaved(),
        "a session without saved accounts knows that it has no list");
    WatchHistoryModel history(file);
    history.setAccounts(registry.keptAccountIds(), {});
    require(read(file) == before, "history survives a session that could not read the accounts");
    require(!history.hasHistory(), "and is not shown to anyone meanwhile");
    const auto owner = QJsonDocument::fromJson(before).object().value("entries").toArray()[0].toObject();
    require(history.clearAccount(owner.value("accountId").toString()) && read(file) != before,
        "history of an account the viewer removed still goes");
}

// The earlier sign-in in the partial copy either has a scope of its own or
// shares the first eight characters of its ID with a viewer who stays.
void damagedAccountList(const QString& directory, const QString& prior)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath(u"credentials"_s).toUtf8());
    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath(u"cache.sqlite"_s)), "account database opens");
    const QString key(ProviderAccountsKey);
    const auto peer = u"4567cdef-0000-4000-8000-000000000002"_s;
    const auto damaged
        = uR"({"accounts":[{"id":"%1","key":"viewer","label":"Private name","module":"fixture.native"},)"
          R"({"id":"%2","key":"viewer","label":"Peer","module":"fixture.other"},{"id":"truncated)"_s.arg(account, peer);
    const auto keys = QStringList { u"settingsSync/overrides"_s, u"settingsSync/audioFilterRecovery"_s };
    const auto controls
        = uR"({"%1":{"key":"private","outputSecret":"secret"},"%2":{"key":"peer"},"gone":{"key":"other"}})"_s.arg(
            account, peer);
    for (const auto& control : keys)
        database.saveSetting(control, controls);
    database.saveSetting(u"settingsSync/enabled"_s, u"false"_s);
    database.saveSetting(key, damaged);
    SettingsController settings(&database, nullptr, nullptr);
    ProviderRegistry registry(&database);
    addNativeSource(registry, directory);
    QCoro::waitFor(registry.restore());
    require(
        registry.accountListUnreadable() && !registry.accountListSaved() && !registry.keptAccountsNotice().isEmpty(),
        "a damaged list is reported and cannot prove an account is gone");
    SettingsSyncController sync(&settings, &database, &registry, nullptr, QByteArray("damaged-list"));
    QCoro::waitFor(sync.loadLocalAsync());
    for (const auto& control : keys)
        require(QCoro::waitFor(database.loadSettingAsync(control)) == controls, "unreadable accounts keep sync state");
    const auto id = registry.finishSetup({},
        { { "module", "fixture.native" }, { "account", "new" }, { "label", "New" },
            { "configuration", QVariantMap {} } });
    SpoolTests::waitUntil([&] { return registry.accountSaved(id); }, "a new sign-in can be saved after making a copy");
    const auto digest = QCryptographicHash::hash(damaged.toUtf8(), QCryptographicHash::Sha256).toHex();
    const auto backup = key + u"/invalid/"_s + QString::fromLatin1(digest);
    require(QCoro::waitFor(database.loadSettingAsync(backup)) == damaged
            && QCoro::waitFor(database.loadSettingAsync(key)).contains(id),
        "the new list and the unparseable text both survive");
    const auto checkControls = [&] {
        for (const auto& control : keys) {
            const auto saved = QCoro::waitFor(database.loadSettingAsync(control));
            require(saved.contains(account) && saved.contains("secret") && !saved.contains("gone"),
                "only profiles named in the set-aside copy retain their sync exclusions and recovery secrets");
        }
    };
    emit registry.accountsChanged();
    checkControls();
    const auto returning = registry.finishSetup({},
        { { "module", "fixture.native" }, { "account", "viewer" }, { "label", "Returning" },
            { "configuration", QVariantMap {} } });
    SpoolTests::waitUntil([&] { return registry.accountSaved(returning); }, "a returning viewer signs in again");
    require(returning != account, "a new sign-in has a different local ID");
    require(CredentialStore::save(account, uR"({"token":"old"})"_s), "store the earlier sign-in");
    const SeriesTrackScope oldSeries { account, u"series"_s };
    database.saveSeriesTrackPreference(oldSeries, TrackKind::Audio, SeriesTrackPreference { u"lang:en"_s, 1, false });
    const auto ledger = u"settingsSync/state/"_s + account;
    database.saveSetting(ledger, "private ledger");
    const auto partial = key + u"/invalid/partial"_s;
    database.saveSetting(partial,
        uR"({"accounts":[{"id":"%1","key":"viewer","label":"Old account","module":"fixture.native","origins":[)"_s.arg(
            prior));
    const auto fragment = key + u"/invalid/fragment"_s;
    database.saveSetting(fragment, uR"({"accounts":[{"activationIdentity":"Private fragment","detail":)"_s);
    ProviderRegistry reopened(&database);
    addNativeSource(reopened, directory);
    QCoro::waitFor(reopened.restore());
    // Everything the earlier sign-in left outside the account list, beside
    // the same data of a viewer who has not been removed.
    SourceHub hub(&reopened);
    QObject::connect(&hub, &SourceHub::homeOwnersChanged, &database, &DatabaseManager::retainHomePayloads);
    QSettings views;
    QStringList saved;
    for (const auto& owner : { account, peer }) {
        saved.append(SourceHub::scoped(owner, "library"));
        views.setValue(libraryViewSettingsKey(owner, saved.last()), "saved");
        require(QDir().mkpath(localStateDirectory(directory, owner)), "local progress exists");
        database.saveHomePayload(owner, 1, QJsonObject { { "resumeItems", "Private title" } });
    }
    views.setValue("home/libraryOrder", saved);
    views.setValue("home/hiddenLibraries", saved);
    LibraryListModel libraries;
    TlsTrustController trust;
    ArtworkService artwork(directory, 1024 * 1024, 1024 * 1024, 1, &trust);
    WatchHistoryModel history(QDir(directory).filePath("watch-history.json"));
    connectAccountCleanup(reopened, libraries, trust, artwork, history, directory, directory);
    const auto traces = [&](const QString& owner) {
        const auto library = SourceHub::scoped(owner, "library");
        return QList<bool> { views.contains(libraryViewSettingsKey(owner, library)),
            views.value("home/libraryOrder").toStringList().contains(library),
            libraries.hiddenLibraryIds().contains(library), QDir(localStateDirectory(directory, owner)).exists(),
            !QCoro::waitFor(database.loadHomePayloadAsync(owner, 1)).isEmpty() };
    };
    require(!traces(account).contains(false), "the earlier sign-in left viewing data in every store");
    // No sync controller on this registry. The removal transaction itself
    // must clean the controls and ledger, even if sync never loads.
    checkControls();
    const auto state = QDir(directory).filePath(u"state.sqlite"_s);
    alter(state,
        u"CREATE TRIGGER reject_backup BEFORE UPDATE ON kv WHEN old.key GLOB 'providers/accounts/2/invalid/*' "
        "BEGIN SELECT RAISE(ABORT, 'cannot redact copy'); END"_s);
    reopened.removeAccount(returning);
    SpoolTests::waitUntil([&] { return !reopened.removingAccount(returning); }, "failed removal settles");
    require(reopened.accountSaved(returning) && QCoro::waitFor(database.loadSettingAsync(backup)) == damaged
            && QCoro::waitFor(database.loadSettingAsync(ledger)) == "private ledger"
            && !CredentialStore::load(account).isEmpty()
            && QCoro::waitFor(database.loadSeriesTrackPreferences(oldSeries)).audio && !traces(account).contains(false),
        "failure to scrub a damaged copy rolls back the entire removal");
    checkControls();
    alter(state, u"DROP TRIGGER reject_backup"_s);
    // Another connection can briefly own the writer lock. Reading the
    // backup first and then trying to upgrade skips SQLite's busy timeout.
    {
        auto writer = QSqlDatabase::addDatabase(u"QSQLITE"_s, u"other-writer"_s);
        writer.setDatabaseName(state);
        require(writer.open(), "a competing writer opens the state database");
        QSqlQuery transaction(writer);
        require(transaction.exec(u"BEGIN IMMEDIATE"_s), "a competing writer holds the lock");
        reopened.removeAccount(returning);
        bool released = false;
        QTimer::singleShot(100, [&] {
            require(transaction.exec(u"COMMIT"_s), "the competing writer releases the lock");
            released = true;
        });
        SpoolTests::waitUntil([&] { return released && !reopened.removingAccount(returning); }, "removal settles");
        require(!reopened.keptAccountIds().contains(returning), "a removal waits out a competing writer");
    }
    QSqlDatabase::removeDatabase(u"other-writer"_s);
    require(!QCoro::waitFor(database.loadSeriesTrackPreferences(oldSeries)).audio,
        "removing the viewer clears series tracks under the earlier sign-in");
    SpoolTests::waitUntil([&] { return CredentialStore::load(account).isEmpty(); },
        "removing the viewer clears the earlier sign-in credential");
    require(!traces(account).contains(true),
        "removing the viewer clears Home, local progress and library choices under the earlier sign-in");
    require(!traces(peer).contains(false), "another viewer in the damaged copy keeps theirs");
    const auto copy = QCoro::waitFor(database.loadSettingAsync(backup));
    require(!copy.contains(account) && !copy.contains("Private name") && copy.contains(peer) && copy.contains("Peer")
            && !reopened.keepSyncState(account) && reopened.keepSyncState(peer),
        "a new sign-in retires only that module and viewer from the damaged copy");
    require(!QCoro::waitFor(database.loadSettingAsync(partial)).contains(prior) && !reopened.keepSyncState(prior),
        "a truncated row with a complete module and key also identifies the viewer");
    require(!QCoro::waitFor(database.loadSettingAsync(fragment)).contains("Private fragment"),
        "removal drops private fragments that end before the viewer ID");
    for (const auto& control : keys) {
        const auto saved = QCoro::waitFor(database.loadSettingAsync(control));
        require(!saved.contains(account) && !saved.contains("secret") && saved.contains(peer),
            "the removed viewer's exclusions and output secret go before the last removal");
    }
    require(QCoro::waitFor(database.loadSettingAsync(ledger)).isEmpty(), "the removed viewer's sync ledger goes too");
    {
        ProviderRegistry restored(&database);
        addNativeSource(restored, directory);
        QCoro::waitFor(restored.restore());
        require(!restored.keepSyncState(account) && restored.keepSyncState(peer),
            "a restart cannot bring back the removed viewer from the damaged copy");
    }
    SettingsSyncController next(&settings, &database, &reopened, nullptr, QByteArray("next-session"));
    QCoro::waitFor(next.loadLocalAsync());
    reopened.removeAccount(id);
    SpoolTests::waitUntil([&] { return reopened.keptAccountIds().isEmpty(); }, "last removal committed");
    require(QCoro::waitFor(database.loadSettingAsync(backup, "missing")) == "missing",
        "the last saved removal deletes the set-aside account list");
    require(!traces(peer).contains(true), "and everything kept for the viewers it named");
    for (const auto& control : keys)
        require(!QCoro::waitFor(database.loadSettingAsync(control)).contains(peer),
            "the last removal retires the remaining sync data protected by the copy");
}

// Library order and hidden libraries know a viewer only by the start of their
// ID. Removing one of several who share it must not cost the others.
void sharedScopeRemovals(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath(u"credentials"_s).toUtf8());
    const auto state = QDir(directory).filePath(u"state.sqlite"_s);
    const auto live = u"4567cdef-0000-4000-8000-000000000001"_s;
    const auto waiting = u"4567cdef-0000-4000-8000-000000000002"_s;
    const auto backedUp = u"4567cdef-0000-4000-8000-000000000003"_s;
    const auto row = [](const QString& id, const QString& module) {
        return QJsonObject { { "id", id }, { "module", module }, { "key", id }, { "label", "Viewer" } };
    };
    const auto list = [](const QJsonArray& rows) {
        return QString::fromUtf8(QJsonDocument(QJsonObject { { "format", 2 }, { "accounts", rows } }).toJson());
    };
    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath(u"cache.sqlite"_s)), "shared scope database opens");
    const QString key(ProviderAccountsKey);
    auto retiring = row(live, u"fixture.native"_s);
    const QUrl server("https://waiting-copy.invalid");
    retiring.insert("origins", QJsonArray { server.toString() });
    require(database
                .commitSetting(
                    key, list({ retiring, row(waiting, u"fixture.absent"_s), row(account, u"fixture.absent"_s) }))
                .result(),
        "accounts are saved");
    require(database.commitSetting(key + u"/invalid/copy"_s, list({ row(backedUp, u"fixture.other"_s) })).result(),
        "a damaged copy names one more viewer");

    // This launch cannot read the copy, so it does not know that viewer yet.
    alter(state, u"ALTER TABLE kv RENAME TO kv_away"_s);
    alter(state,
        u"CREATE VIEW kv AS SELECT key, CASE WHEN key GLOB 'providers/accounts/2/invalid/*' "
        "THEN abs(-9223372036854775808) ELSE value END AS value FROM kv_away"_s);
    ProviderRegistry registry(&database);
    addNativeSource(registry, directory);
    SourceHub hub(&registry);
    QCoro::waitFor(registry.restore());
    database.flush();
    alter(state, u"DROP VIEW kv"_s);
    alter(state, u"ALTER TABLE kv_away RENAME TO kv"_s);
    require(registry.keptAccountIds() == QSet<QString> { live, waiting, account } && registry.keepSyncState(u"any"_s),
        "the accounts load without the copy");

    QObject::connect(&hub, &SourceHub::homeOwnersChanged, &database, &DatabaseManager::retainHomePayloads);
    const auto library = SourceHub::scoped(live, u"library"_s);
    for (const auto& id : { live, waiting, backedUp })
        database.saveHomePayload(id, 1, QJsonObject { { "resumeItems", "Private title" } });
    const auto homes = [&] {
        QStringList ids;
        for (const auto& id : { live, waiting, backedUp })
            if (!QCoro::waitFor(database.loadHomePayloadAsync(id, 1)).isEmpty())
                ids.append(id);
        return ids;
    };
    QSettings settings;
    settings.setValue("home/libraryOrder", QStringList { library });
    settings.setValue("home/hiddenLibraries", QStringList { library });
    LibraryListModel libraries;
    TlsTrustController trust;
    ArtworkService artwork(directory, 1024 * 1024, 1024 * 1024, 1, &trust);
    WatchHistoryModel history(QDir(directory).filePath("watch-history.json"));
    connectAccountCleanup(registry, libraries, trust, artwork, history, directory, directory);
    const auto remove = [&](const QString& id) {
        const auto view = libraryViewSettingsKey(id, library);
        settings.setValue(view, "saved");
        registry.removeAccount(id);
        SpoolTests::waitUntil([&] { return !registry.keptAccountIds().contains(id); }, "a removal commits");
        require(!settings.contains(view), "removal clears what the full ID owns");
    };
    const auto kept = [&] {
        return libraries.hiddenLibraryIds() == QStringList { library }
        && settings.value("home/hiddenLibraries").toStringList() == QStringList { library }
        && settings.value("home/libraryOrder").toStringList() == QStringList { library };
    };
    const QSslCertificate cert(read(SpoolTests::fixturePath("tests/fixtures/tls-test-cert.pem")));
    trust.rememberCertificate(server, cert);
    remove(live);
    require(!trust.isTrusted(server, cert), "the commit can read the copy and forget the unused exception");
    require(kept() && homes() == QStringList { waiting, backedUp },
        "a waiting viewer with the same scope keeps their library choices and Home");
    remove(waiting);
    require(kept() && homes() == QStringList { backedUp } && registry.keepSyncState(backedUp)
            && !registry.keepSyncState(waiting),
        "so does one named only in a copy that this launch could not read");
    remove(account);
    require(libraries.hiddenLibraryIds().isEmpty() && settings.value("home/libraryOrder").toStringList().isEmpty()
            && settings.value("home/hiddenLibraries").toStringList().isEmpty() && homes().isEmpty(),
        "the last removal leaves nothing behind for any of them");
}

void damagedSyncControls(const QString& directory)
{
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", QDir(directory).filePath(u"credentials"_s).toUtf8());
    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath(u"cache.sqlite"_s)), "damaged controls database opens");
    ProviderRegistry registry(&database);
    addNativeSource(registry, directory);
    QCoro::waitFor(registry.restore());
    const auto id = registry.finishSetup({},
        { { "module", "fixture.native" }, { "account", "viewer" }, { "label", "Viewer" },
            { "configuration", QVariantMap {} } });
    SpoolTests::waitUntil([&] { return registry.accountSaved(id); }, "save the viewer before damaging sync");
    const auto control = u"settingsSync/audioFilterRecovery"_s;
    database.saveSetting(control, uR"({"%1":{"outputSecret":"private")"_s.arg(id));
    registry.removeAccount(id);
    SpoolTests::waitUntil([&] { return !registry.removingAccount(id); }, "damaged controls removal settles");
    require(!registry.accountSaved(id) && !QCoro::waitFor(database.loadSettingAsync(control)).contains("private")
            && database.unsavedReason().isEmpty() && database.commitSetting("unrelated", "later").result(),
        "damaged sync controls cannot block removal or stop later saves");
}

// A read that fails says nothing about what was saved.
void unreadableDatabase(const QString& directory)
{
    const QString state = QDir(directory).filePath(u"state.sqlite"_s);
    const QString key = QString(ProviderAccountsKey);
    DatabaseManager database;
    require(database.initialize(QDir(directory).filePath(u"cache.sqlite"_s)), "account database opens");
    const QString saved = QString::fromUtf8(QJsonDocument(
        QJsonObject { { "format", 2 },
            { "accounts",
                QJsonArray { QJsonObject { { "id", account }, { "module", "fixture.native" }, { "key", "user-1" },
                    { "group", "server-1" }, { "label", "Viewer" }, { "enabled", true } } } } })
            .toJson(QJsonDocument::Compact));
    const QVariantMap controls { { u"settingsSync/accountId"_s, account }, { u"settingsSync/enabled"_s, u"true"_s },
        { u"settingsSync/overrides"_s, uR"({"playback/volume":false})"_s } };
    QCoro::waitFor(database.saveSettings(controls));
    require(database.commitSetting(key, saved).result(), "an account is saved");

    alter(state, u"ALTER TABLE kv RENAME TO kv_away"_s);
    ProviderRegistry registry(&database);
    addNativeSource(registry, directory);
    SourceHub hub(&registry);
    QString failure;
    QObject::connect(&registry, &ProviderRegistry::problem, [&](const QString& message) { failure = message; });
    QCoro::waitFor(registry.restore());
    require(registry.restored() && registry.accounts().isEmpty(), "the session starts without the unreadable accounts");
    require(!failure.isEmpty() && registry.keptAccountsNotice() == failure && !registry.accountListSaved(),
        "and says that they are unreadable, not that there are none");
    require(QCoro::waitFor(hub.fetchItemLookup({ SourceHub::scoped(account, u"film"_s) })).hadTransientFailures,
        "their play queue waits as well");
    SettingsController settings(&database, nullptr, nullptr);
    SettingsSyncController sync(&settings, &database, &registry, nullptr, QByteArray("sample-device"));
    QCoro::waitFor(sync.loadLocalAsync());
    require(sync.status() == u"saveFailed"_s, "settings sync stops when its state cannot be read");

    alter(state, u"ALTER TABLE kv_away RENAME TO kv"_s);
    registry.finishSetup({},
        { { u"module"_s, u"fixture.native"_s }, { u"account"_s, u"user-9"_s }, { u"label"_s, u"Added later"_s },
            { u"configuration"_s, QVariantMap {} } });
    sync.setEnabled(false);
    require(sync.enabled() && sync.status() == u"saveFailed"_s, "the notice and its Retry stay on screen");
    database.flush();
    require(QCoro::waitFor(database.loadSettingAsync(key)) == saved, "the unread account list is not overwritten");
    require(QCoro::waitFor(database.loadValuesAsync(controls.keys())) == controls,
        "nor is the choice of sync account, or what it leaves alone");
    sync.retry();
    SpoolTests::waitUntil([&] { return sync.accountId() == account; }, "Retry reads the sync state again");
    require(sync.status() == u"unloaded"_s, "its account is called unavailable, not removed");
}
}

SPOOL_TEST_MAIN("state-files")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir root;
    require(root.isValid(), "isolated state directory exists");
    const auto directory = [&root](const QString& name) {
        require(QDir(root.path()).mkpath(name), "state directory exists");
        return root.filePath(name);
    };
    qputenv("SPOOL_DATA_HOME", root.path().toUtf8());
    qputenv("SPOOL_CACHE_HOME", root.path().toUtf8());
    QCoreApplication::setOrganizationName("SpoolTests");
    QCoreApplication::setApplicationName("StateFiles");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, root.path());
    purgedState(directory("purge"), std::make_shared<MemoryCopy>());
#ifdef Q_OS_TVOS
    const auto store = tvStateCopy("SpoolStateTest");
    require(store->write({}), "clear the isolated test default");
    purgedState(directory("defaults"), store);
    require(store->write({}) && store->read().isEmpty(), "remove the isolated test default");
#endif
    newerViewerSurvives(directory("other-removed"), OlderList::Removal);
    newerViewerSurvives(directory("other-saved"), OlderList::Save);
    newerViewerSurvives(directory("recovered"), OlderList::Recovery);
    replacingState(directory(u"replace"_s));
    historyRules(directory(u"history"_s));
    databaseSample(directory(u"database"_s));
    missingSource(directory(u"missing-source"_s));
    removeWaitingAccount(directory(u"remove-waiting"_s));
    removeWaitingAccount(directory(u"uninstall-waiting"_s), true);
    removalClearsStores(directory(u"local-folders"_s));
    sharedServerRemovals(directory(u"shared-server"_s));
    missingDatabase(directory(u"missing-database"_s));
    damagedSyncControls(directory(u"damaged-controls"_s));
    damagedAccountList(directory(u"damaged-account-list"_s), u"89abcdef-0000-4000-8000-000000000003"_s);
    damagedAccountList(directory(u"damaged-shared-scope"_s), u"4567cdef-0000-4000-8000-000000000003"_s);
    sharedScopeRemovals(directory(u"shared-scope"_s));
    unreadableDatabase(directory(u"unreadable-database"_s));
    certificateRemoval(directory(u"certificate-removal"_s));
    quitDuringRemoval(directory(u"quit-during-removal"_s));
    viewerReturns(directory("returned"));
    createdTogether(directory("created-together"));
    removalReachesOpenWindows(directory("live-removal"));
    noticeReplaced(directory("replace-notice"), true);
    noticeReplaced(directory("delete-notice"), false);
    newListIsNoRemoval(directory("new-list"));
    twoWindows(directory("two-windows"));
    // Private and purgeable storage resolve file names under the current app data root.
    const QDir downloadFolder(directory("downloads"));
    windowsShareLists(directory("shared-lists"), downloadFolder);
    lockRules(directory("locks"));
    aloneWithLocks(directory("old-locks"), false);
    aloneWithLocks(directory("no-locks"), true);
    if (hasDownloads) {
        downloadNeedsSignIn(directory("needs-sign-in"), downloadFolder);
        oneWindowDownloads(directory("one-window-downloads"));
    }
    windowsTakeTurns(directory("take-turns"), downloadFolder);
    waitsForAnotherProcess(directory("another-process"));
    signInDuringRemoval(directory("sign-in-during-removal"));
    removedWhileStarting(directory("removed-while-starting"));
    cleanupIsRepeated(directory("repeated-cleanup"));
    refusedSignIns(directory("refused-sign-ins"));

    DatabaseManager database;
    require(database.initialize(QDir(directory(u"empty"_s)).filePath(u"cache.sqlite"_s)), "empty database opens");
    ProviderRegistry registry(&database);
    SourceHub hub(&registry);
#ifdef Q_OS_TVOS
    qunsetenv("SPOOL_DATA_HOME");
    const auto folder = directory("tv-downloads");
    const auto list = QDir(folder).filePath(u"downloads.json"_s);
    const auto saved = sample("downloads-2.json");
    write(list, saved);
    {
        DownloadManager downloads(&hub, folder);
        require(downloads.destination().isEmpty() && downloads.empty(), "Apple TV leaves saved downloads offline");
    }
    require(read(list) == saved, "Apple TV leaves the saved download list untouched");
    qputenv("SPOOL_DATA_HOME", root.path().toUtf8());
    const auto data = QDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation)).filePath(u"data"_s);
    require(persistentDataRoot() == data, "tvOS keeps state under the writable cache root");
    const auto report = Diagnostics::saveSupportReport();
    require(QFileInfo(report).absolutePath() == data && QFileInfo(report).size() > 0,
        "diagnostics export writes a report under the writable tvOS data root");
    QFile::remove(report);
#elif defined(Q_OS_IOS)
    const auto report = Diagnostics::saveSupportReport();
    require(QFileInfo(report).absoluteDir() == QDir::temp() && QFileInfo(report).size() > 0,
        "the iOS share sheet gets a temporary file");
    QFile::remove(report);
#endif
    downloadRules(hub, directory(u"downloads-rules"_s));
    const auto samples = directory(u"samples"_s);
    if (hasDownloads)
        downloadSamples(hub, samples);
    historySample(samples);
    return 0;
}
