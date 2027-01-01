#include "app/DownloadManager.h"
#include "../providers/ProviderFixture.h"
#include "TestLock.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/DownloadName.h"
#include "cache/DatabaseManager.h"
#include "common/DriveTask.h"
#include "common/MediaPath.h"
#include "common/UserErrorFormatter.h"
#include "platform/AndroidDownloadStorage.h"
#include "platform/CredentialStore.h"
#include "platform/NetworkInUse.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"
#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QSemaphore>
#include <QSet>
#include <QStorageInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUuid>
#include <algorithm>
#include <atomic>
#include <clocale>
#include <functional>
#include <iostream>
#include <memory>
#include <mpv/client.h>
#include <source_location>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
#include "platform/linux/LinuxFilePermissions.h"
#endif
#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
using SpoolTests::require;
void waitUntil(const std::function<bool()>& condition, const char *message)
{
    SpoolTests::waitForCondition(condition);
    require(condition(), message);
}

// File checks run on threads of their own. Windows moves a folder only when
// nobody has a file open in it, so give a check that is still reading its time.
void moveFolder(const QString& from, const QString& to, const char *message)
{
    bool moved = false;
    waitUntil([&] { return moved = moved || QDir().rename(from, to); }, message);
}

void removeAndWait(
    Spool::DownloadManager& downloads, const QString& id, std::source_location where = std::source_location::current())
{
    downloads.remove(id);
    waitUntil(
        [&] {
            return std::ranges::none_of(
                downloads.jobs(), [&](const QVariant& row) { return row.toMap().value("id") == id; });
        },
        qPrintable(QString("the drive confirms removal at line %1").arg(where.line())));
}
// Exercise a minute of list retries without waiting a minute.
void retryListSaves(Spool::DownloadManager& manager)
{
    for (int i = 0; i < 20; ++i) {
        QTimer *retry = nullptr;
        for (auto *timer : manager.findChildren<QTimer *>(QString(), Qt::FindDirectChildrenOnly))
            if (timer->interval() == 3000 && timer->isActive() && timer->isSingleShot())
                retry = timer;
        require(retry && QMetaObject::invokeMethod(retry, "timeout"), "the list save is retried");
    }
}
QStringList downloadFiles(const QString& root, const QStringList& filter = {})
{
    QStringList result;
    QDirIterator it(root, filter, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
        result.append(QDir(root).relativeFilePath(it.next()));
    return result;
}
QByteArray readFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
#ifdef Q_OS_WIN
        const auto code = GetLastError();
#endif
        QString message = QStringLiteral("Cannot open '%1': %2").arg(path, file.errorString());
#ifdef Q_OS_WIN
        message += QStringLiteral(" (GetLastError %1)").arg(code);
#endif
        if (!path.isEmpty()) {
            const auto folder = QFileInfo(path).dir();
            const auto entries
                = folder.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
            message += QStringLiteral("; folder contains [%1]").arg(entries.join(", "));
        }
        require(false, qPrintable(message));
    }
    return file.readAll();
}
void decodeOffline(const QString& url)
{
    mpv_handle *player = mpv_create();
    require(player, "offline decoder creates");
    require(mpv_set_option_string(player, "vo", "null") == 0 && mpv_set_option_string(player, "ao", "null") == 0
            && mpv_set_option_string(player, "audio", "no") == 0 && mpv_set_option_string(player, "hwdec", "no") == 0
            && mpv_set_option_string(player, "untimed", "yes") == 0 && mpv_initialize(player) == 0,
        "offline decoder initializes without network or GUI");
    const QByteArray bytes = url.toUtf8();
    const char *command[] = { "loadfile", bytes.constData(), nullptr };
    require(mpv_command(player, command) == 0, "offline file loads");
    bool loaded = false;
    bool decoded = false;
    bool ended = false;
    int endReason = -1;
    int endError = 0;
    constexpr int deadlineMs = 10000;
    QElapsedTimer timer;
    timer.start();
    while (!ended && timer.elapsed() < deadlineMs) {
        const mpv_event *event = mpv_wait_event(player, 0.1);
        if (event->event_id == MPV_EVENT_FILE_LOADED)
            loaded = true;
        if (event->event_id == MPV_EVENT_PLAYBACK_RESTART)
            decoded = true;
        if (event->event_id == MPV_EVENT_END_FILE) {
            const auto *end = static_cast<mpv_event_end_file *>(event->data);
            if (end) {
                endReason = end->reason;
                endError = end->error;
            }
            ended = true;
        }
    }
    const qint64 elapsedMs = timer.elapsed();
    mpv_terminate_destroy(player);
    const QByteArray result = QStringLiteral("downloaded media actually decodes to EOF offline (loaded=%1, decoded=%2, "
                                             "ended=%3, reason=%4, error=%5, ms=%6)")
                                  .arg(loaded)
                                  .arg(decoded)
                                  .arg(ended)
                                  .arg(endReason)
                                  .arg(endError)
                                  .arg(elapsedMs)
                                  .toUtf8();
    require(loaded && decoded && ended && endReason == MPV_END_FILE_REASON_EOF && endError == 0, result.constData());
}
}

namespace {
// How often a file in this folder was replaced since the last count.
class SavesOf {
public:
#ifdef Q_OS_LINUX
    SavesOf(const QString& folder, const QByteArray& name)
        : m_name(name)
        , m_descriptor(inotify_init1(IN_NONBLOCK))
    {
        require(inotify_add_watch(m_descriptor, QFile::encodeName(folder).constData(), IN_MOVED_TO) >= 0,
            "the download list folder can be watched");
    }
    ~SavesOf()
    {
        ::close(m_descriptor);
    }
    int count()
    {
        int saves = 0;
        alignas(inotify_event) char buffer[4096];
        for (ssize_t size = 0; (size = ::read(m_descriptor, buffer, sizeof buffer)) > 0;) {
            for (ssize_t at = 0; at < size;) {
                const auto *event = reinterpret_cast<const inotify_event *>(buffer + at);
                saves += event->len > 0 && m_name == event->name;
                at += ssize_t(sizeof(inotify_event)) + event->len;
            }
        }
        return saves;
    }

private:
    QByteArray m_name;
    int m_descriptor;
#else
    SavesOf(const QString&, const QByteArray&) { }
    int count()
    {
        return 1;
    }
#endif
};
}

static QByteArray savedBy012(const QByteArray& data)
{
    const auto current = QJsonDocument::fromJson(data).object();
    // Round-trip through 0.12.0, which writes only the fields it knows.
    const int version = current.value("version").toInt();
    require(version == 1 || version == 2, "0.12 accepts the saved list");
    QJsonArray rows;
    QSet<QString> ids;
    for (const auto& value : current.value("jobs").toArray()) {
        const auto row = value.toObject();
        const auto key = row.value("id").toString();
        require(!QUuid(key).isNull() && !row.value("itemId").toString().isEmpty() && !ids.contains(key),
            "0.12 accepts each download");
        ids.insert(key);
        QJsonObject old;
        for (const auto field : { "id", "itemId", "title", "option", "destination", "etag", "lastModified", "path",
                 "temporary", "metadata", "state", "error", "received", "total" })
            old.insert(field, row.value(field));
        if (old.value("state") == "queued")
            old.insert("state", "paused");
        rows.append(old);
    }
    return QJsonDocument(
        QJsonObject { { "version", 2 }, { "destination", current.value("destination") }, { "jobs", rows } })
        .toJson(QJsonDocument::Compact);
}

struct SavedFilms {
    QTemporaryDir root;
    QString folder = root.filePath("films");
    QJsonArray rows;

    QString add(const QString& name)
    {
        const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const auto path = folder + "/" + name + ".mp4";
        QFile film(path);
        require(QDir().mkpath(folder) && film.open(QIODevice::WriteOnly) && film.write("movie") == 5, "save a movie");
        rows.append(QJsonObject { { "id", id }, { "itemId", name }, { "destination", folder }, { "path", path },
            { "state", "complete" }, { "received", "5" } });
        return id;
    }

    void save()
    {
        QFile list(root.filePath("downloads.json"));
        require(list.open(QIODevice::WriteOnly), "open the download list");
        list.write(QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", rows } }).toJson());
    }
};

static void movedDownloadFolder(Spool::SourceHub& hub, const QString& movie, Spool::DownloadManager::Storage storage)
{
    using namespace Spool;
    QTemporaryDir root;
    const auto first = root.filePath("first");
    const auto second = root.filePath("second");
    const auto folder = first + "/downloads";
    const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto partId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString finished = folder + "/Film-" + id + ".mp4";
    const QString partial = folder + "/More-" + partId + ".mp4";
    const auto write = [](const QString& name, const QByteArray& bytes) {
        QFile file(name);
        require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "write download fixture");
    };
    require(root.isValid() && QDir().mkpath(folder), "the first container exists");
    write(finished, "movie");
    write(partial + ".part", "half");
    const QJsonArray jobs { QJsonObject { { "id", id }, { "destination", folder }, { "itemId", movie },
                                { "title", "Film" }, { "path", finished }, { "state", "complete" } },
        QJsonObject { { "id", partId }, { "destination", folder }, { "itemId", "other" }, { "path", partial },
            { "temporary", partial + ".part" }, { "state", "queued" } } };
    const auto save = [&](const QString& directory, const QJsonArray& rows) {
        write(directory + "/downloads.json",
            QJsonDocument(QJsonObject { { "version", 2 }, { "destination", folder }, { "jobs", rows } }).toJson());
    };
    const auto previousHome = qgetenv("SPOOL_DATA_HOME");
    qputenv("SPOOL_DATA_HOME", first.toUtf8());
    save(first, jobs);
    QString offline;
    {
        DownloadManager downloads(&hub, first, nullptr, nullptr, storage);
        downloads.pause(partId);
        const auto saved = QJsonDocument::fromJson(readFile(first + "/downloads.json")).object();
        const auto part = saved.value("jobs").toArray().at(1).toObject();
        require(saved.value("version") == 2 && saved.value("destination") == folder && part.value("state") == "paused"
                && part.value("destination") == folder && part.value("path") == partial
                && part.value("temporary") == partial + ".part",
            "version 2 keeps the absolute folder, film and part paths");
        waitUntil([&] { return !downloads.offlineItemId(id).isEmpty(); }, "the film has been checked");
        offline = downloads.offlineItemId(id);
        require(!offline.isEmpty(), "the finished film has an identity");
        LocalProvider local("spool-downloads", {}, nullptr, downloads.libraryFiles(), first + "/offline-state");
        local.scan();
        QCoro::waitFor(local.setItemPlaybackPosition(SourceHub::rawId(offline), 34567));
    }
    write(first + "/downloads.json", savedBy012(readFile(first + "/downloads.json")));
    {
        DownloadManager reopened(&hub, first, nullptr, nullptr, storage);
        require(reopened.jobs().size() == 2 && !reopened.checkingDestination()
                && reopened.statusFor(movie).value("state") == "complete"
                && reopened.statusFor("other").value("state") == "paused",
            "both rows survive a save without optional fields");
    }
    require(QThreadPool::globalInstance()->waitForDone(10000), "the first launch finishes saving playback progress");
    moveFolder(first, second, "the app container moves");
    qputenv("SPOOL_DATA_HOME", second.toUtf8());
    {
        DownloadManager downloads(&hub, second, nullptr, nullptr, storage);
        if (storage == DownloadManager::Storage::Selectable) {
            require(downloads.destination() == folder, "a selectable folder stays at its saved absolute path");
            qputenv("SPOOL_DATA_HOME", previousHome);
            return;
        }
        require(downloads.destination() == second + "/downloads" && downloads.offlineItemId(id) == offline,
            "a container move keeps the film and its identity under the new default");
        waitUntil([&] { return downloads.jobs().last().toMap().value("received").toLongLong() == 4; },
            "a moved part keeps its bytes");
        LocalProvider local("spool-downloads", {}, nullptr, downloads.libraryFiles(), second + "/offline-state");
        local.scan();
        require(QCoro::waitFor(local.fetchItemDetails(SourceHub::rawId(offline))).resumeTicks == 34567,
            "the film resumes from the same point after an update");
    }
    save(second, {});
    {
        DownloadManager downloads(&hub, second, nullptr, nullptr, storage);
        require(downloads.empty() && downloads.destination() == second + "/downloads",
            "an empty list cannot pin the old container");
    }
    qputenv("SPOOL_DATA_HOME", previousHome);
}

static void reclaimedDownloads(Spool::SourceHub& hub, const QString& movie)
{
    using namespace Spool;
    QTemporaryDir root;
    require(root.isValid(), "private download directory");
    const auto previous = qgetenv("SPOOL_DATA_HOME");
    qputenv("SPOOL_DATA_HOME", root.path().toUtf8());
    const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString file = root.filePath("downloads/Film-" + id + ".mp4");
    const auto list = root.filePath("downloads.json");
    const auto write = [](const QString& path, const QByteArray& data) {
        QFile out(path);
        require(out.open(QIODevice::WriteOnly) && out.write(data) == data.size(), "write eviction fixture");
    };
    const QJsonObject row { { "id", id }, { "itemId", movie }, { "path", file }, { "state", "complete" } };
    write(list, QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", QJsonArray { row } } }).toJson());
    const auto storage = DownloadManager::Storage::Purgeable;
    {
        DownloadManager downloads(&hub, root.path(), nullptr, nullptr, storage);
        downloads.setMetered(true);
        waitUntil([&] { return downloads.statusFor(movie).value("missing") == "file"; },
            "a reclaimed folder offers Retry instead of waiting for a drive");
        downloads.retry(id);
        require(downloads.statusFor(movie).value("waiting") == "wifi", "Retry queues the missing film");
    }
    require(QDir().mkpath(root.filePath("downloads")), "download directory returns");
    write(file, "movie");
    const auto part = file + ".part";
    write(part, "part");
    const auto unrelated = root.filePath("downloads/Film.mp4");
    write(unrelated, "mine");
    write(list, QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", QJsonArray { row } } }).toJson());
    {
        DownloadManager listed(&hub, root.path(), nullptr, nullptr, storage);
    }
    require(QFile::exists(file) && QFile::exists(part), "a listed job keeps both files");
    write(list, R"({"version":99})");
    {
        DownloadManager newer(&hub, root.path(), nullptr, nullptr, storage);
    }
    require(QFile::exists(file) && QFile::exists(part), "a newer list keeps its files");
    require(QFile::remove(list), "the list is reclaimed");
    {
        DownloadManager selectable(&hub, root.path(), nullptr, nullptr, DownloadManager::Storage::Selectable);
    }
    require(QFile::exists(file) && QFile::exists(part), "selectable storage never sweeps unlisted files");
    {
        DownloadManager reclaimed(&hub, root.path(), nullptr, nullptr, storage);
    }
    require(!QFile::exists(file) && !QFile::exists(part) && QFile::exists(unrelated),
        "only orphaned job files in the private cache are removed");
    write(file, "movie");
    write(part, "part");
    write(list, R"({"version":2,"jobs":[)");
    {
        DownloadManager damaged(&hub, root.path(), nullptr, nullptr, storage);
    }
    require(QFile::exists(file) && QFile::exists(part), "a damaged list keeps both the film and its part");
    {
        DownloadManager restarted(&hub, root.path(), nullptr, nullptr, storage);
    }
    require(QFile::exists(file) && QFile::exists(part), "the files survive after the damaged list was set aside");
    qputenv("SPOOL_DATA_HOME", previous);
}

// Folders and files are named by title: a name can return, and a folder can go or be the viewer's own.
static void titledDownloads(Spool::SourceHub& hub, const QString& account, const QTemporaryDir& root)
{
    using namespace Spool;
    const QString ledger = root.filePath("titled-ledger");
    auto downloads = std::make_unique<DownloadManager>(&hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
    const QString movies = QDir(downloads->destination()).filePath("Movies");
    const auto fetch = [&](const char *name, bool converted = false) {
        const QString item = hub.scoped(account, QString::fromLatin1(name));
        downloads->start(item, hub.downloadOptions(item).at(converted ? 1 : 0).toMap());
        return item;
    };
    const auto id = [&](const QString& item) { return downloads->statusFor(item).value("id").toString(); };
    const auto completes = [&](const QString& item, const char *step) {
        if (SpoolTests::waitForCondition([&] { return downloads->statusFor(item).value("state") == "complete"; }))
            return;
        const auto row = downloads->statusFor(item);
        const auto message = QString("%1 did not finish (state=%2, waiting=%3, missing=%4, bytes=%5/%6, error=%7)")
                                 .arg(step, row.value("state").toString(), row.value("waiting").toString(),
                                     row.value("missing").toString(), row.value("received").toString(),
                                     row.value("total").toString(), row.value("error").toString());
        require(false, qPrintable(message));
    };

    const QString film = fetch("resume-titled");
    completes(film, "first download");
    LocalProvider local("spool-downloads", {}, nullptr, downloads->libraryFiles(), root.filePath("titled-state"));
    local.scan();
    require(QCoro::waitFor(local.fetchItemDetails(SourceHub::rawId(downloads->offlineItemId(id(film))))).played,
        "the offline film keeps its tick");
    const auto position = [&] {
        return QCoro::waitFor(local.fetchItemDetails(SourceHub::rawId(downloads->offlineItemId(id(film))))).resumeTicks;
    };
    QCoro::waitFor(local.setItemPlaybackPosition(SourceHub::rawId(downloads->offlineItemId(id(film))), 1000));
    require(position() == 1000, "the download keeps its own position");
    removeAndWait(*downloads, id(film));
    fetch("resume-titled");
    completes(film, "replacement download");
    local.setDownloadedFiles(downloads->libraryFiles());
    local.scan();
    require(position() == 0, "a new download of the same name does not take over the old position");

    const QString other = fetch("resume-beside");
    completes(other, "neighbouring film");
    require(QDir(movies + "/Offline resume-titled").removeRecursively(), "the viewer deletes the film's folder");
    downloads.reset();
    // A private folder has no separate mount lookup that could also wake the queue.
    downloads = std::make_unique<DownloadManager>(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Private);
    waitUntil([&] { return downloads->statusFor(film).value("missing") == "file"; },
        "a deleted folder is no unplugged drive");
    // Retry while Downloads is still checking the old file.
    downloads->refreshFiles();
    downloads->retry(id(film));
    completes(film, "retry after folder deletion");
    removeAndWait(*downloads, id(film));
    downloads->remove(id(other));
    {
        FileLock lock(ledger + "/downloads.json.lock");
        require(lock.take() == FileLock::State::Mine, "another window holds the list after Remove");
        waitUntil([&] { return id(other).isEmpty(); }, "the last file is removed");
        require(QDir(movies + "/Offline resume-beside").exists(), "its folder stays until the list is saved");
    }
    downloads->flush();
    waitUntil([&] { return !QFileInfo::exists(movies); }, "the last film takes its folders along");

#if !defined(Q_OS_WIN)
    const QString elsewhere = root.filePath("other-disk");
    require(QDir().mkpath(elsewhere) && QFile::link(elsewhere, movies), "the viewer keeps films on another disk");
    const QString linked = fetch("resume-linked");
    waitUntil(
        [&] {
            const auto state = downloads->statusFor(linked).value("state");
            return state == "complete" || state == "failed";
        },
        "the film ends");
    require(downloads->statusFor(linked).value("state") == "complete" && downloadFiles(elsewhere).size() == 1,
        "a linked folder of the viewer takes the film");
    moveFolder(elsewhere, elsewhere + "-out", "the other disk goes away");
    downloads.reset();
    downloads = std::make_unique<DownloadManager>(&hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
    waitUntil([&] { return downloads->statusFor(linked).value("missing") == "drive"; },
        "a link that leads nowhere is a disk away");
    moveFolder(elsewhere + "-out", elsewhere, "the other disk returns");
    downloads->open();
    waitUntil(
        [&] { return downloads->statusFor(linked).value("missing").toString().isEmpty(); }, "linked disk returns");
    removeAndWait(*downloads, id(linked));
    require(QFileInfo(movies).isSymLink() && downloadFiles(elsewhere).isEmpty() && QFile::remove(movies),
        "the link stays the viewer's");
#endif

    // Only the start of this one ever arrives.
    const QString wrong = fetch("queue-wrong-format", true);
    waitUntil([&] { return downloads->statusFor(wrong).value("state") == "failed"; },
        "a wrong format ends at its first bytes, not after the whole film");
    removeAndWait(*downloads, id(wrong));
}

SPOOL_TEST_MAIN("download-manager")
{
    QCoreApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    using namespace Spool;
    {
        require(windowsMediaPath("d:/movies", "//?/D:/Movies").path == "D:/Movies", "same drive takes disk case");
        require(windowsMediaPath("D:/MYMOVI~1", "//?/D:/My Movies").path == "D:/My Movies", "expand short names");
        require(windowsMediaPath("Z:/Movies", "//?/UNC/host/share/Movies").path == "Z:/Movies", "retain mapped drive");
        require(windowsMediaPath("S:/Films", "//?/D:/Media/Films").path == "S:/Films", "retain substituted drive");
        require(windowsMediaPath("//host/share/Films", "//?/UNC/host/share/Films").path == "//host/share/Films",
            "retain UNC");
        require(windowsMediaPath({}, {}).path.isEmpty(), "absent files have no canonical path");
        require(windowsMediaPath("z:\\MOVIES", "//?/UNC/host/share/Movies").key
                == windowsMediaPath("Z:/Movies", "//?/UNC/host/share/Movies").key,
            "mapped aliases compare by case and separators");
        require(windowsMediaPath("Z:/Missing", {}).path == "Z:/Missing", "retain the Qt spelling if resolution fails");
        MovieItem episode;
        episode.itemType = "Episode";
        episode.seriesName = "Show";
        episode.episodeNumber = 5;
        episode.title = "Rain";
        require(DownloadName::parts(episode, {}, 0) == QStringList { "Shows", "Show", "Show E05 Rain" },
            "an unknown season adds neither a folder nor a season code");
        MovieItem chapter;
        chapter.itemType = "AudioBook";
        chapter.albumArtist = "Ada Penn";
        chapter.album = "The Long Tide";
        chapter.episodeNumber = 3;
        chapter.title = "Harbour";
        require(
            DownloadName::parts(chapter, {}, 0) == QStringList { "Music", "Ada Penn", "The Long Tide", "03 Harbour" },
            "a book's chapters are kept together, in their order");
        MovieItem movie;
        movie.title = QString(68, QLatin1Char('t'));
        movie.year = 2026;
        const auto normal = DownloadName::parts(movie, {}, 0);
        require(normal.size() == 3 && normal.last().size() == 75, "keep the normal movie layout");
        MovieItem longTitle = movie;
        longTitle.title = QStringLiteral("电影🎬").repeated(30);
        DownloadRequest conversion;
        conversion.transcode = true;
        conversion.maxHeight = 1080;
        const auto names = DownloadName::parts(longTitle, conversion, 0);
        const auto part = DownloadName::collision(names.last(), QString(36, 'a'), "webm") + ".part";
        require(names.at(1).toUtf8().size() <= 140 && part.toUtf8().size() <= 140 && part.isValidUtf16()
                && part.contains(" (2026) - 1080p ["),
            "encrypted folders fit whole characters, year, quality, collision and part suffixes");
        const auto repeated
            = DownloadName::collision(QFileInfo(part.chopped(5)).completeBaseName(), QString(36, 'b'), "webm")
            + ".part";
        require(repeated.toUtf8().size() <= 140 && repeated.isValidUtf16(), "late collisions still fit the file limit");
        for (const int length : { 150, 200, 230, 245, 252 }) {
            auto parts = DownloadName::parts(movie, {}, 0, length);
            const auto stem = parts.takeLast();
            int prefix = length + 1;
            for (const auto& folder : parts)
                prefix += folder.size() + 1;
            const QString id(36, QLatin1Char('a'));
            require(!stem.isEmpty() && prefix + stem.size() + 5 <= 259, "a Windows file fits");
            require(prefix + DownloadName::collision(stem, id, "webm", prefix - 1).size() <= 259,
                "a disambiguated Windows file fits");
            require(prefix + DownloadName::partial(id, prefix - 1).size() <= 259, "a Windows part fits");
        }
        for (const auto& name : { "NUL", "con.mkv", "AuX.foo", "COM1", "LPT9", "NUL .live" })
            require(DownloadName::component(QString::fromLatin1(name)).startsWith('_'), "escape device stems");
        require(DownloadName::component("Movie. . ") == "Movie", "remove trailing dots and spaces");
    }
    QTemporaryDir root;
    require(root.isValid(), "isolated download data directory exists");
    qputenv("SPOOL_DATA_HOME", root.path().toUtf8());
    // Mobile destinations must be an app-storage choice, not an arbitrary
    // directory. Use the real default under our isolated application data root.
    QString destination = root.filePath("downloads");
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    umask(0027);
    Spool::LinuxFilePermissions::makePrivate();
    const auto shared = root.filePath("group");
    require(QDir().mkdir(shared) && chmod(QFile::encodeName(shared).constData(), 0750) == 0,
        "choose a group-readable parent for the default download folder");
    qputenv("SPOOL_DATA_HOME", shared.toUtf8());
    destination = shared + "/downloads";
#endif
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", root.filePath("credentials").toUtf8());
    const QByteArray media = readFile(SpoolTests::fixturePath("tests/media/fixtures/remux-h264.mp4"));
    require(media.size() > 1024, "real finite media fixture exists");
    QTcpServer server;
    QTcpServer foreign;
    require(server.listen(QHostAddress::LocalHost) && foreign.listen(QHostAddress::LocalHost), "media servers listen");
    int foreignRequests = 0;
    QObject::connect(&foreign, &QTcpServer::newConnection, &app, [&] {
        while (auto *socket = foreign.nextPendingConnection()) {
            ++foreignRequests;
            socket->disconnectFromHost();
            socket->deleteLater();
        }
    });
    QPointer<QTcpSocket> markerRequest;
    int authenticated = 0;
    bool transcodeRequested = false;
    int createdSessions = 0;
    QHash<QByteArray, QList<QVariantMap>> requests;
    QHash<QByteArray, QByteArray> etags;
    QSet<QByteArray> rejectRanges;
    QSet<QByteArray> ignoreRanges;
    QSet<QByteArray> badRanges;
    QSet<QByteArray> dropTransfers;
    QSet<QByteArray> omitResponseValidators;
    // Runs once, before the next answer.
    std::function<void(const QByteArray& path)> onRequest;
    QHash<QByteArray, QPointer<QTcpSocket>> queuedSockets;
    QStringList queueRequests;
    // Paths that may finish: a request that comes later, also one after a broken connection, gets all that is left.
    QSet<QByteArray> released;
    QObject::connect(&server, &QTcpServer::newConnection, &app, [&] {
        while (auto *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
                if (socket->property("answered").toBool())
                    return;
                const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                if (!request.contains("\r\n\r\n")) {
                    socket->setProperty("request", request);
                    return;
                }
                socket->setProperty("answered", true);
                if (request.startsWith("GET /hold-markers")) {
                    markerRequest = socket;
                    return;
                }
                if (request.startsWith("GET /picture")) {
                    QImage picture(16, 16, QImage::Format_RGB32);
                    picture.fill(Qt::blue);
                    QBuffer body;
                    body.open(QIODevice::WriteOnly);
                    require(picture.save(&body, "PNG"), "picture fixture encodes");
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: "
                        + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body.data());
                    socket->disconnectFromHost();
                    return;
                }
                require(request.contains("Authorization: Download account-secret"),
                    "download uses this plan's account headers");
                require(!request.toLower().contains("cookie:"), "download has no implicit cookies");
                ++authenticated;
                if (request.startsWith("GET /create-download-session")) {
                    ++createdSessions;
                    socket->write("HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    socket->disconnectFromHost();
                    return;
                }
                if (request.startsWith("GET /playlist")) {
                    const QByteArray body("#EXTM3U\n#EXT-X-ENDLIST\n");
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: "
                        + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                    socket->disconnectFromHost();
                    return;
                }
                if (request.startsWith("GET /redirect")) {
                    socket->write(
                        "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:" + QByteArray::number(foreign.serverPort())
                        + "/steal.mp4\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    socket->disconnectFromHost();
                    return;
                }
                if (request.startsWith("GET /fat-stream.mp4")) {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\nConnection: close\r\n\r\n" + media);
                    socket->disconnectFromHost();
                    return;
                }
                if (request.startsWith("GET /truncated")) {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\nContent-Length: "
                        + QByteArray::number(media.size()) + "\r\nConnection: close\r\n\r\n" + media.left(64));
                    socket->disconnectFromHost();
                    return;
                }
                transcodeRequested |= request.startsWith("GET /converted");
                const QByteArray path = request.split(' ').value(1);
                if (path.startsWith("/resume-") || path.startsWith("/queue-")) {
                    QByteArray range, validator;
                    for (const auto& line : request.split('\n')) {
                        if (line.toLower().startsWith("range:"))
                            range = line.mid(6).trimmed();
                        if (line.toLower().startsWith("if-range:"))
                            validator = line.mid(9).trimmed();
                    }
                    requests[path].push_back({ { "range", range }, { "validator", validator } });
                    if (const auto act = std::exchange(onRequest, {}))
                        act(path);
                    const QByteArray etag = etags.value(path, "\"version-1\"");
                    QByteArray body = media;
                    if (etag == "\"version-2\"")
                        body[body.size() - 1] = static_cast<char>(body.back() ^ 0x7f);
                    qint64 offset = range.isEmpty() ? 0 : range.mid(6).split('-').front().toLongLong();
                    if (!range.isEmpty() && rejectRanges.contains(path)) {
                        socket->write("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */"
                            + QByteArray::number(body.size()) + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                        socket->disconnectFromHost();
                        return;
                    }
                    const QByteArray lastModified = "Thu, 26 Nov 2026 10:00:00 GMT";
                    const QByteArray expectedValidator = etag.isEmpty() || etag.startsWith("W/") ? lastModified : etag;
                    const bool partial = offset > 0 && validator == expectedValidator && !ignoreRanges.contains(path);
                    QByteArray header = partial ? "HTTP/1.1 206 Partial Content\r\n" : "HTTP/1.1 200 OK\r\n";
                    if (partial) {
                        header += "Content-Range: bytes "
                            + QByteArray::number(offset + (badRanges.contains(path) ? 1 : 0)) + '-'
                            + QByteArray::number(body.size() - 1) + '/' + QByteArray::number(body.size()) + "\r\n";
                    } else {
                        offset = 0;
                    }
                    if (!partial || !omitResponseValidators.contains(path))
                        header += "ETag: " + etag + "\r\nLast-Modified: " + lastModified + "\r\n";
                    // A close-delimited 206 ends without a Qt error even when it falls short of Content-Range.
                    if (!partial || !dropTransfers.contains(path))
                        header += "Content-Length: " + QByteArray::number(body.size() - offset) + "\r\n";
                    header += "Content-Type: video/mp4\r\nConnection: close\r\n\r\n";
                    socket->write(header);
                    socket->setProperty("offset", offset);
                    if (path.startsWith("/queue-")) {
                        queuedSockets[path] = socket;
                        queueRequests.push_back(QString::fromLatin1(path));
                        socket->write(body.mid(offset, released.contains(path) ? -1 : 64));
                        if (released.contains(path))
                            socket->disconnectFromHost();
                        return;
                    }
                    if (dropTransfers.remove(path)) {
                        socket->write(body.mid(offset, 512));
                        socket->disconnectFromHost();
                        return;
                    }
                    auto *timer = new QTimer(socket);
                    timer->setInterval(10);
                    QObject::connect(timer, &QTimer::timeout, socket, [socket, timer, body] {
                        if (socket->state() != QAbstractSocket::ConnectedState) {
                            timer->stop();
                            return;
                        }
                        const qint64 offset = socket->property("offset").toLongLong();
                        const auto bytes = body.mid(offset, 512);
                        if (bytes.isEmpty()) {
                            timer->stop();
                            socket->disconnectFromHost();
                        } else {
                            socket->write(bytes);
                            socket->setProperty("offset", offset + bytes.size());
                        }
                    });
                    timer->start();
                    return;
                }
                // Unknown-length progressive output: real finite file bytes are paced
                // so progress and cancellation are observable before EOF.
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\nConnection: close\r\n\r\n");
                auto *timer = new QTimer(socket);
                timer->setInterval(10);
                QObject::connect(timer, &QTimer::timeout, socket, [&, socket, timer] {
                    if (socket->state() != QAbstractSocket::ConnectedState) {
                        timer->stop();
                        return;
                    }
                    const int offset = socket->property("offset").toInt();
                    const int count = std::min(1024, static_cast<int>(media.size()) - offset);
                    if (count > 0) {
                        socket->write(media.constData() + offset, count);
                        socket->setProperty("offset", offset + count);
                    } else {
                        timer->stop();
                        socket->disconnectFromHost();
                    }
                });
                timer->start();
            });
        }
    });
    const QString origin = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    DatabaseManager database;
    require(database.initialize(root.filePath("cache.sqlite")), "download database initializes");
    auto package = ProviderFixture::package();
    auto manifest = QJsonDocument::fromJson(package.files["manifest.json"]).object();
    manifest.insert("capabilities", QJsonArray { "downloads", "downloadTranscode", "segments" });
    manifest.insert("optionalCapabilities", QJsonArray { "browserDownload" });
    manifest.insert("origins", QJsonArray { origin });
    package.files["manifest.json"] = QJsonDocument(manifest).toJson();
    package.manifest = *ProviderManifest::parse(package.files["manifest.json"]);
    package.files["logic/provider.mjs"] = R"JS(
export function createSource(config, sourceHost) {
    let seriesAttempts = 0;
    const probed = new Set();
    return {
        describe: function() {
            if (config.offline) throw new Error('network_error');
            return {capabilities: {downloads:true, downloadTranscode:true, segments:true, browserDownload:!config.legacy}};
        },
        segments: function(args, host) {
            if (args.itemId.startsWith('slow-markers-'))
                return host.http(config.origin + '/hold-markers').then(() => ({segments: []}));
            return {segments:[{id:"one", type:"Intro", startTicks:"1000", endTicks:"2000"},
                              {id:"two", type:"Credits", startTicks:"8000000", endTicks:"9000000"}]};
        },
        details: function(args) {
            if (args.itemId === 'late-series') {
                if (++seriesAttempts === 1) throw new Error('network_error');
                return {item:{id:'late-series',type:'Series',title:'Late Show',year:2008}};
            }
            if (args.itemId.startsWith('late-episode-'))
                return {item:{id:args.itemId,title:'Story',type:'Episode',seriesId:'late-series',seriesName:'Late Show',
                    season:1,episode:Number(args.itemId.slice(-1))}};
            if (args.itemId === 'split')
                return {item:{id:'split',type:'Series',title:'Split Show',posterTag:config.origin+'/picture-cover',backdropTag:config.origin+'/picture-wide'}};
            if (args.itemId === 'multi-ep-3')
                return {item:{id:args.itemId,title:'Part Three',type:'Episode',seriesId:'split',seriesName:'Split Show',season:1,episode:3}};
            if (args.itemId === 'multi-ep-1')
                return {item:{id:args.itemId,title:'Part One / Part Two',type:'Episode',seriesId:'split',seriesName:'Split Show',season:1,episode:1,episodeEnd:2,mediaFileId:'file:shared-1-2',runtimeTicks:'10000000'}};
            if (args.itemId === 'multi-ep-2')
                return {item:{id:args.itemId,title:'Part Two',type:'Episode',seriesId:'split',seriesName:'Split Show',season:1,episode:2,mediaFileId:'file:shared-1-2',runtimeTicks:'10000000'}};
            if (args.itemId === 'queue-episode')
                return {item:{id:args.itemId,title:'Station Keeping',type:'Episode',seriesName:'Orbital Watch',season:1,episode:2}};
            if (args.itemId === 'queue-film')
                return {item:{id:args.itemId,title:'Fallen Garden',type:'Movie',year:2003}};
            if (args.itemId === 'queue-track')
                return {item:{id:args.itemId,title:'Prelude for Rain',type:'Audio',albumArtist:'Klara Lin'}};
            if (args.itemId.startsWith('resume-chapter-'))
                return {item:{id:args.itemId,title:'Chapter One',type:'AudioBook'}};
            if (args.itemId === 'queue-book')
                return {item:{id:args.itemId,title:'The Long Tide',type:'AudioBook',albumArtist:'Ada Penn'}};
            const episode = args.itemId.indexOf('queue-show-') === 0;
            return {item:{id:args.itemId,title:'Offline ' + args.itemId,played:args.itemId === 'resume-titled',type:episode ? 'Episode' : 'Movie',seriesName:episode ? 'Orbital Watch' : '',runtimeTicks:'10000000'}};
        },
        browse: function(args) {
            if (args.parentId === 'many')
                return {exhausted:true, items:Array.from({length:12}, function(_, i) { return {id:'queue-many-' + i,type:'Audio',title:'Song ' + i}; })};
            return {exhausted:true, items:[{id:'queue-track',type:'Audio',title:'Prelude'}, {id:'queue-film',type:'Movie',title:'Rain'},
                {id:'queue-track',type:'Audio',title:'Prelude'}, {id:'missing',type:'Audio',playable:false}]};
        },
        episodes: function(args) {
            // A special, a title without a file and an episode that will be
            // refused stand among the ordinary ones.
            const rows = [
                {id:'queue-show-0',title:'Behind the Scenes',season:0,episode:1},
                {id:'queue-show-1',title:'Pilot',season:1,episode:1},
                {id:'queue-show-2',title:'Station Keeping',season:1,episode:2},
                {id:'queue-show-3',title:'Unaired',season:1,episode:3,playable:false},
                {id:'refused-download_forbidden',title:'Long Watch',season:1,episode:4},
                {id:'queue-show-5',title:'Drift',season:2,episode:1}
            ];
            return {exhausted:true,items:rows.filter(function(row) { return !args.seasonId || args.seasonId === 'season-' + row.season; }).map(function(row) {
                return Object.assign({type:'Episode',seriesName:'Orbital Watch',playable:true,variants:[{id:'file-' + row.id,sizeBytes:'1000'}]}, row);
            })};
        },
        browserDownload: function(args) {
            if (args.itemId === 'denied') throw new Error('download_forbidden');
            if (args.itemId === 'editions') return {pick:{kind:'download',variants:[{id:'edition',label:'Edition'}]}};
            if (args.itemId === 'foreign') return {url:'https://foreign.invalid/private-link',signedIn:false};
            if (args.itemId === 'bad') return {url:'file:///private-link',signedIn:false};
            return {url:config.origin + '/private-link', signedIn:args.itemId !== 'public'};
        },
        download: function(args, host) {
            if (args.itemId.startsWith("probe-") && !probed.has(args.itemId)) {
                probed.add(args.itemId);
                throw new Error(args.itemId.slice(6));
            }
            if (args.itemId === 'wrong-format')
                return {url:config.origin + '/original.mp4',container:'mkv',headers:{Authorization:'Download account-secret'}};
            if (args.itemId === 'queue-wrong-format')
                return {url:config.origin + '/queue-wrong-format.mp4',container:'mkv',headers:{Authorization:'Download account-secret'}};
            if (args.itemId === 'resume-fat')
                return {url:config.origin + '/resume-fat.mp4',container:'mp4',size:'4294967296',headers:{Authorization:'Download account-secret'}};
            if (args.itemId === 'resume-no-space')
                return {url:config.origin + '/resume-no-space.mp4',container:'mp4',size:'9000000000000000',headers:{Authorization:'Download account-secret'},cleanup:{id:args.itemId}};
            if (args.itemId.indexOf('refused-') === 0) {
                sourceHost.emit('refused', {id:args.itemId});
                throw new Error(args.itemId.slice(8));
            }
            if (args.itemId.indexOf('picker-') === 0) {
                if (!args.variantId)
                    return {pick:{kind:'download',variants:[{id:'edition',label:'Edition'}]}};
                return host.http(config.origin + '/create-download-session', {headers:{Authorization:'Download account-secret'}}).then(function() {
                    return {url:config.origin + '/original.mp4',container:'mp4',headers:{Authorization:'Download account-secret'},cleanup:{id:args.itemId}};
                });
            }
            const path = args.itemId === 'movie' ? (args.mode === 'transcoded' ? 'converted.mp4' : 'original.mp4') : args.itemId + '.mp4';
            return {url:config.origin + '/' + path,container:'mp4',headers:{Authorization:'Download account-secret'},cleanup:{id:args.itemId}};
        },
        downloadRelease: function(args) { sourceHost.emit('released', {id:args.cleanup.id}); return {}; }
    };
}
)JS";
    require(ProviderPackage::install(package, root.filePath("providers")).has_value(), "download source installs");
    ProviderRegistry registry(&database);
    registry.setInstallDirectory(root.filePath("providers"));
    registry.loadModules();
    int opened = 0;
    SourceHub hub(&registry, nullptr, [&](const QUrl& url) {
        require(url == QUrl(origin + "/private-link"), "only the allowed browser link opens");
        ++opened;
        return true;
    });
    QCoro::waitFor(registry.restore());
    registry.approveCapabilities("fixture.test", { "browserDownload" });
    const QString account = registry.finishSetup({},
        { { "module", "fixture.test" }, { "account", "download-account" }, { "label", "Downloads fixture" },
            { "configuration", QVariantMap { { "origin", origin } } } });
    waitUntil([&] { return registry.sourceRunning(account); }, "download account activates");
    if (!DownloadManager::mobile()) {
        SavedFilms films;
        const auto id = films.add("film");
        films.save();
        {
            DownloadManager manager(&hub, films.root.path());
            waitUntil([&] { return manager.fileAvailable(manager.offlineItemId(id)) == true; }, "file date checked");
            manager.flush();
        }
        DownloadManager restored(&hub, films.root.path());
        require(restored.libraryFiles().first().toMap().value("modified").toDateTime()
                == QFileInfo(films.folder + "/film.mp4").lastModified(),
            "the first library snapshot has the saved file date");
    }
#ifdef Q_OS_LINUX
    if (!DownloadManager::mobile() && geteuid() != 0) {
        SavedFilms films;
        const auto id = films.add("film");
        auto row = films.rows.first().toObject();
        row.insert("metadata", QJsonObject { { "runtimeTicks", "600000000" } });
        films.rows = { row };
        films.save();
        // Let the mount lookup finish after the drive has refused the removal.
        static QSemaphore answer;
        const auto volume = [](const QString& folder) {
            require(answer.tryAcquire(1, SpoolTests::kHangGuardMs), "release the mount lookup");
            answer.release();
            return DownloadVolume { .mountPoint = folder };
        };
        DownloadManager manager(
            &hub, films.root.path(), nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
        waitUntil([&] { return manager.fileAvailable(manager.offlineItemId(id)) == true; }, "film is ready");
        LocalProvider local("spool-downloads", {}, nullptr, manager.libraryFiles(), films.root.filePath("state"));
        local.scan();
        QCoro::waitFor(local.setItemPlaybackPosition(id, 200000000));
        QCoro::waitFor(local.setItemFavorite(id, true));
        QObject::connect(&manager, &DownloadManager::libraryChanged, &local,
            [&] { local.setDownloadedFiles(manager.libraryFiles()); });
        require(::chmod(QFile::encodeName(films.folder).constData(), 0500) == 0, "make the film folder read-only");
        manager.open();
        manager.remove(id);
        QCoro::waitFor(local.setItemPlaybackPosition(id, 300000000));
        local.scan();
        require(QCoro::waitFor(local.fetchLatestItems()).empty(), "a pending removal leaves the library immediately");
        require(manager.playbackCopy("film").isEmpty() && manager.finishedCopy("film").isEmpty(),
            "the server title no longer uses the pending copy");
        waitUntil([&] { return manager.statusFor("film").value("state") == "complete"; },
            "the refused removal restores the row");
        require(manager.problem().contains("Could not remove"), "the drive refuses removal");
        answer.release();
        waitUntil(
            [&] {
                const auto saved = QJsonDocument::fromJson(readFile(films.root.filePath("downloads.json"))).object();
                return saved.value("mounts").toObject().value(films.folder) == films.folder;
            },
            "the late drive answer saves the mount");
        require(manager.problem().contains("Could not remove"), "saving the mount keeps the removal error visible");
        manager.close();
        require(manager.problem().isEmpty(), "closing Downloads dismisses the removal error");
        require(::chmod(QFile::encodeName(films.folder).constData(), 0700) == 0, "restore the film folder");
        local.scan();
        const auto film = QCoro::waitFor(local.fetchItemDetails(id));
        require(film.resumeTicks == 200000000 && film.favorite,
            "a failed removal restores the film with its place and mark");
        QFile list(films.root.filePath("downloads.json"));
        require(list.open(QIODevice::WriteOnly) && list.write(R"({"version":99})") > 0, "block changes to the list");
        list.close();
        manager.remove(id);
        local.scan();
        require(!manager.problem().isEmpty() && QCoro::waitFor(local.fetchItemDetails(id)).resumeTicks == 200000000,
            "a removal that cannot be saved leaves the film and its place in the library");
    }
    if (!DownloadManager::mobile()) {
        SavedFilms films;
        const auto first = films.add("first");
        const auto slow = films.add("slow");
        const auto last = films.add("last");
        films.save();
        const auto pipe = QFile::encodeName(films.folder + "/slow.mp4");
        require(QFile::remove(pipe) && mkfifo(pipe.constData(), 0600) == 0, "one file blocks on open");
        DownloadManager manager(&hub, films.root.path());
        const auto available = [&](const QString& id) { return manager.fileAvailable(manager.offlineItemId(id)); };
        waitUntil([&] { return available(first) == true; }, "a checked file answers before the next one");
        waitUntil([&] { return available(last) == true; }, "Play can ask ahead of the blocked file");
        require(!available(slow).has_value(), "the slow file is still waiting");
        int fd = -1;
        waitUntil([&] { return fd >= 0 || (fd = ::open(pipe.constData(), O_WRONLY | O_NONBLOCK)) >= 0; },
            "release the slow file");
        ::close(fd);
        waitUntil([&] { return available(slow).has_value(); }, "the slow file answers too");
    }
#endif
    if (!DownloadManager::mobile()) {
        SavedFilms films;
        const auto id = films.add("film");
        films.save();
        {
            DownloadManager manager(&hub, films.root.path());
            manager.remove(id);
            require(manager.statusFor("film").value("state") == "removing", "the row shows the pending deletion");
        }
        // Quitting stops the threads, as main() does. A deletion that came late
        // would find the next download under the same name.
        waitUntil([] { return Async::stopDriveThreads(); }, "the deletion ends with the app");
        const auto saved = QJsonDocument::fromJson(readFile(films.root.filePath("downloads.json"))).object();
        require(saved.value("jobs").toArray().first().toObject().value("removing").toBool(),
            "quit before the answer keeps the deletion");
        {
            DownloadManager restored(&hub, films.root.path());
            require(restored.libraryFiles().isEmpty(), "a saved removal stays out of the library on restart");
            waitUntil([&] { return restored.jobs().isEmpty(); }, "restore completes the deletion");
            require(!QFile::exists(films.folder + "/film.mp4"), "the file was removed");
        }

        // A later download has taken the original name.
        auto old = films.rows.first().toObject();
        old.insert("removing", true);
        films.rows = { old };
        const auto replacement = films.add("film");
        films.save();
        DownloadManager newer(&hub, films.root.path());
        waitUntil([&] { return newer.jobs().size() == 1; }, "only the old row is forgotten");
        require(newer.jobs().first().toMap().value("id") == replacement && QFile::exists(films.folder + "/film.mp4"),
            "restore leaves the replacement alone");
    }
    if (!DownloadManager::mobile()) {
        QTemporaryDir ledger;
        const auto slow = ledger.filePath("slow");
        const auto fast = ledger.filePath("fast");
        require(QDir().mkpath(slow) && QDir().mkpath(fast), "two independent drives");
        const auto row = [](const QString& folder) {
            return QJsonObject { { "id", QUuid::createUuid().toString(QUuid::WithoutBraces) }, { "itemId", folder },
                { "destination", folder }, { "path", folder + "/film.mp4" }, { "state", "complete" },
                { "received", "5" } };
        };
        const auto first = row(slow);
        const auto second = row(fast);
        auto deleting = row(slow);
        deleting["itemId"] = "deleting";
        deleting["path"] = slow + "/delete.mp4";
        QFile movie(deleting.value("path").toString());
        require(movie.open(QIODevice::WriteOnly) && movie.write("movie") == 5, "a remembered file to delete");
        movie.close();
        QFile list(ledger.filePath("downloads.json"));
        require(list.open(QIODevice::WriteOnly)
                && list.write(
                       QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", QJsonArray { first, second, deleting } },
                                         { "mounts", QJsonObject { { slow, slow }, { fast, fast } } } })
                           .toJson())
                    > 0,
            "write two remembered downloads");
        list.close();
        static QSemaphore blocked, releaseDrive;
        static QString waiting;
        waiting = slow;
        const auto volume = [](const QString& folder) {
            if (folder == waiting && !blocked.available()) {
                blocked.release();
                releaseDrive.acquire();
            }
            DownloadVolume result { true, "nfs" };
            result.mountPoint = folder;
            return result;
        };
        DownloadManager manager(
            &hub, ledger.path(), nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
        waitUntil([&] { return blocked.available() && manager.statusFor(fast).value("missing") == "file"; },
            "a drive that answers settles independently");
        const auto offline = manager.offlineItemId(first.value("id").toString());
        require(manager.libraryFiles().size() == 2 && !offline.isEmpty() && !manager.fileAvailable(offline).has_value(),
            "the waiting drive still shows its remembered movie");
        manager.remove(deleting.value("id").toString());
        releaseDrive.release();
        waitUntil([&] { return manager.statusFor("deleting").isEmpty(); }, "remove waits for the drive to answer");
        require(!movie.exists(), "the remembered file was removed");
        waitUntil([&] { return manager.libraryFiles().isEmpty() && manager.fileAvailable(offline) == false; },
            "the second answer settles its own row");
    }
    int releases = 0;
    QHash<QString, int> refusals;
    int retiredReleases = 0;
    QObject::connect(
        &hub, &SourceHub::accountEvent, &app, [&](const QString&, const QString& type, const QVariantMap& data) {
            if (type == "refused")
                ++refusals[data.value("id").toString()];
            if (type == "released") {
                ++releases;
                if (data.value("id") == "queue-retired-transfer")
                    ++retiredReleases;
            }
        });
    QList<QPointer<ProviderUiContext>> pickers;
    QObject::connect(&registry, &ProviderRegistry::componentRequested, &app,
        [&](QObject *context) { pickers.push_back(qobject_cast<ProviderUiContext *>(context)); });
    const QString movie = hub.scoped(account, "movie");
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN) || (defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS))
    {
        QObject context;
        static std::atomic_bool leaked = false;
        const auto previous = qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString& message) {
            if (message.contains("private-link"))
                leaked = true;
        });
        int questions = 0;
        int errors = 0;
        QString lastError;
        QObject::connect(&hub, &SourceHub::confirmBrowserDownload, &context, [&] { ++questions; });
        QObject::connect(&hub, &SourceHub::toastRequested, &context, [&](const QString& message, bool error) {
            require(error && !message.isEmpty() && !message.contains("private-link"), "safe browser error");
            ++errors;
            lastError = message;
        });
        require(hub.canDownloadInBrowser(movie), "optional browser download available");
        hub.downloadInBrowser(hub.scoped(account, "public"));
        waitUntil([&] { return opened == 1; }, "public link opens directly");
        hub.downloadInBrowser(movie);
        waitUntil([&] { return questions == 1; }, "asks before handing off a reusable sign-in");
        hub.answerBrowserDownload(false);
        require(opened == 1, "cancel keeps the link private");
        hub.downloadInBrowser(movie);
        waitUntil([&] { return questions == 2; }, "cancel does not approve");
        hub.answerBrowserDownload(true);
        hub.downloadInBrowser(movie);
        waitUntil([&] { return opened == 3; }, "approval lasts for this source");
        for (const auto id : { "bad", "foreign", "denied" }) {
            const int before = errors;
            hub.downloadInBrowser(hub.scoped(account, id));
            waitUntil([&] { return errors > before; }, "bad links and refusals explain the failure");
        }
        require(lastError == UserErrorFormatter::format("download_forbidden", UserErrorFormatter::Context::Download),
            "a refusal by the server says so");
        hub.downloadInBrowser(hub.scoped(account, "editions"));
        waitUntil([&] { return pickers.size() == 1; }, "browser download asks which edition");
        const int beforeNext = errors;
        pickers.takeFirst()->close();
        hub.downloadInBrowser(hub.scoped(account, "bad"));
        waitUntil([&] { return errors > beforeNext; }, "a later failure is reported");
        require(errors == beforeNext + 1, "closing the picker is not a failure");
        qInstallMessageHandler(previous);
        require(!leaked, "browser links never reach the log");
        require(questions == 2 && opened == 3, "unsafe links never reach the browser");
    }
#endif
    {
        QObject context;
        QSet<QString> answered;
        QObject::connect(
            &hub, &SourceHub::downloadSupportReady, &context, [&](const QString& id) { answered.insert(id); });
        const auto song = hub.scoped(account, "track");
        const auto refused = hub.scoped(account, "refused-download_unavailable");
        const auto choice = hub.scoped(account, "picker-track");
        for (const auto& id : { song, refused, choice })
            require(hub.downloadOptions(id, "Audio").isEmpty(), "a song waits for the source's answer");
        waitUntil([&] { return answered.size() == 3; }, "download support answers");
        require(!hub.downloadOptions(song, "Audio").isEmpty() && hub.downloadOptions(refused, "Audio").isEmpty()
                && !hub.downloadOptions(choice, "Audio").isEmpty(),
            "only the source decides which songs it offers");
        for (const auto error : { "network_error", "timeout", "sign_in_required", "http_503" }) {
            const auto id = hub.scoped(account, "probe-" + QString::fromLatin1(error));
            require(hub.downloadOptions(id, "Audio").isEmpty(), "the first answer is pending");
            // A lookup when the menu opens again can ask the source again.
            waitUntil([&] { return !hub.downloadOptions(id, "Audio").isEmpty(); },
                "a transient failure cannot hide a song for the rest of the session");
        }
        const auto changed = hub.scoped(account, "probe-download_unavailable");
        hub.downloadOptions(changed, "Audio");
        waitUntil([&] { return answered.contains(changed); }, "the source refuses a song");
        require(hub.downloadOptions(changed, "Audio").isEmpty(), "a refusal stays until support changes");
        emit registry.capabilitiesChanged(account);
        waitUntil(
            [&] { return !hub.downloadOptions(changed, "Audio").isEmpty(); }, "a capability change forgets refusals");
        emit registry.accountChanged({ account, AccountPhase::Running, AccountPhase::NeedsSignIn });
        require(hub.downloadOptions(song, "Audio").isEmpty(), "sign-in changes forget earlier answers");
    }
#ifdef Q_OS_TVOS
    {
        // televisionFolders() has no removable storage on tvOS.
        DownloadManager downloads(&hub, root.path());
        require(!downloads.supported() && !downloads.available() && !downloads.canChooseFolder()
                && !downloads.askDestination() && downloads.destinationChoices().isEmpty(),
            "Apple TV offers no download folder");
        const auto options = hub.downloadOptions(movie);
        require(!options.isEmpty(), "the source offers a movie to download");
        downloads.start(movie, options.front().toMap());
        require(downloads.empty() && !QFile::exists(root.filePath("downloads.json")),
            "Apple TV refuses the transfer without creating a download list");
        return 0;
    }
#endif
    {
        DownloadManager manager(&hub, root.filePath("slow-markers"), nullptr, nullptr, DownloadManager::localStorage());
        for (const auto action : { "finish", "cancel", "remove" }) {
            const auto id = hub.scoped(account, "slow-markers-" + QString::fromLatin1(action));
            manager.start(id, hub.downloadOptions(id).front().toMap());
            waitUntil([&] { return markerRequest; }, "the marker request reaches the server");
            const auto job = manager.statusFor(id).value("id").toString();
            if (QString::fromLatin1(action) == "finish") {
                require(SpoolTests::waitForCondition(
                            [&] { return manager.statusFor(id).value("state") == "complete"; }, 8000),
                    "a silent marker server cannot hold the file");
                removeAndWait(manager, job);
            } else if (QString::fromLatin1(action) == "cancel") {
                manager.cancel(job);
                require(manager.statusFor(id).value("state") == "cancelled", "cancel works during marker lookup");
            } else {
                removeAndWait(manager, job);
                require(manager.statusFor(id).isEmpty(), "removal works during marker lookup");
            }
            waitUntil([&] { return !markerRequest; }, "the unused marker request is closed");
        }
    }
    reclaimedDownloads(hub, movie);
    movedDownloadFolder(hub, movie, DownloadManager::Storage::Selectable);
    movedDownloadFolder(hub, movie, DownloadManager::Storage::Private);
    movedDownloadFolder(hub, movie, DownloadManager::Storage::Purgeable);
    {
        DownloadManager episodes(
            &hub, root.filePath("late-episodes"), nullptr, nullptr, DownloadManager::localStorage());
        for (const auto& raw : { "late-episode-1", "late-episode-2" }) {
            const auto episode = hub.scoped(account, raw);
            episodes.start(episode, hub.downloadOptions(episode).front().toMap());
            waitUntil([&] { return episodes.statusFor(episode).value("state") == "complete"; }, "episode completes");
        }
        int year = 0;
        for (const auto& file : episodes.libraryFiles()) {
            require(file.toMap().value("path").toString().contains("/Shows/Late Show/Season 01/"),
                "a later premiere year keeps the folder used by the first episode");
            year = std::max(year, file.toMap().value("metadata").toMap().value("seriesYear").toInt());
        }
        require(year == 2008, "the next episode tries the series lookup again");
        for (const auto& row : episodes.jobs())
            removeAndWait(episodes, row.toMap().value("id").toString());
    }
    titledDownloads(hub, account, root);

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    {
        // A second mount is available on ordinary Linux test hosts, and in
        // the private namespace used for the removable-drive check.
        QTemporaryDir drive("/dev/shm/spool-XXXXXX");
        if (drive.isValid() && QStorageInfo(drive.path()).rootPath() != QStorageInfo(root.path()).rootPath()) {
            const auto ledger = root.filePath("link-ledger");
            const auto link = root.filePath("linked-films");
            const auto target = drive.filePath("Films");
            const auto film = hub.scoped(account, "linked-drive");
            require(QDir().mkdir(target) && QFile::link(target, link), "link directly to a folder on another mount");
            {
                DownloadManager manager(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable);
                manager.setDestination(QUrl::fromLocalFile(link));
                waitUntil(
                    [&] { return !manager.checkingDestination() && manager.destination() == link; }, "choose the link");
                const auto saved = QJsonDocument::fromJson(readFile(ledger + "/downloads.json")).object();
                require(saved.value("mounts").toObject().value(link) == QStorageInfo(target).rootPath(),
                    "remember the link target's mount, not the link's parent");
            }
            require(QDir().rmdir(target), "leave a dangling folder link");
            DownloadManager manager(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable);
            manager.start(film, hub.downloadOptions(film).front().toMap());
            waitUntil([&] { return manager.statusFor(film).value("waiting") == "drive"; }, "dangling link waits");
            require(!QFileInfo::exists(target) && QFileInfo(link).isSymLink(), "never replace a dangling link");
            require(QDir().mkdir(target), "return the empty folder");
            for (auto *timer : manager.findChildren<QTimer *>())
                if (timer->isActive() && timer->interval() == 3000 && !timer->isSingleShot())
                    require(QMetaObject::invokeMethod(timer, "timeout"), "check returned folder link");
            waitUntil([&] { return manager.statusFor(film).value("state") == "complete"; }, "empty target returns");
            require(!downloadFiles(target).isEmpty(), "the film reached the linked drive");
        }
    }
#endif

#ifdef Q_OS_WIN
    {
        const auto folder = root.filePath("MixedCase");
        require(QDir().mkdir(folder), "create mixed case folder");
        DownloadManager manager(
            &hub, root.filePath("case-ledger"), nullptr, nullptr, DownloadManager::Storage::Selectable);
        manager.setDestination(QUrl::fromLocalFile(root.filePath("mixedcase")));
        const auto item = hub.scoped(account, "during-selection");
        manager.start(item, hub.downloadOptions(item).front().toMap());
        waitUntil(
            [&] { return manager.statusFor(item).value("state") == "complete"; }, "transfer started during selection");
        const auto files = manager.libraryFiles();
        require(files.size() == 1 && readFile(files.front().toMap().value("path").toString()) == media,
            "a normalized folder still receives the complete file");
    }
#endif
    if (!DownloadManager::mobile()) {
        static QSemaphore gate;
        static std::atomic_bool block;
        static bool allow;
        const auto volume = [](const QString&) {
            if (block.exchange(false))
                gate.acquire();
            DownloadVolume result { allow, "ext4" };
            result.mountPoint = "/";
            return result;
        };
        for (const bool accept : { true, false }) {
            allow = accept;
            block = true;
            const auto folder = root.filePath(accept ? "chosen" : "refused");
            const auto item = hub.scoped(account, accept ? "chosen-now" : "refused-now");
            DownloadManager manager(
                &hub, folder + "-ledger", nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
            const auto previous = manager.destination();
            const auto before = downloadFiles(previous);
            manager.setDestination(QUrl::fromLocalFile(folder));
            manager.start(item, hub.downloadOptions(item).front().toMap());
            const bool shown = manager.destination() == folder && manager.freeBytes() == -1;
            gate.release();
            require(shown, "show the chosen folder while checking it");
            waitUntil([&] { return manager.statusFor(item).value("state") == (accept ? "complete" : "failed"); },
                "settle a download started during selection");
            require(downloadFiles(previous) == before, "the previous destination receives nothing");
            if (accept) {
                const auto files = downloadFiles(folder, { "*.mp4" });
                require(files.size() == 1 && readFile(QDir(folder).filePath(files.front())) == media,
                    "download into chosen folder");
            } else {
                require(manager.destination() == previous && manager.problem().contains("Plug in")
                        && !QFileInfo::exists(folder),
                    "restore the previous choice and report refusal");
                QString toast;
                QObject::connect(&manager, &DownloadManager::toastRequested, [&](const QString& message, bool error) {
                    if (error)
                        toast = message;
                });
                manager.setDestination(QUrl::fromLocalFile(folder));
                waitUntil([&] { return !manager.checkingDestination(); }, "refuse without a waiting job");
                require(toast.contains("Plug in"), "refusing a folder explains why in a toast");
            }
        }
    }
    if (!DownloadManager::mobile()) {
        static QSemaphore entered, release;
        static std::atomic_int checks;
        const auto volume = [](const QString&) {
            const int check = ++checks;
            if (check <= 2) {
                entered.release();
                release.acquire();
            }
            DownloadVolume drive { check != 1, "nfs" };
            drive.mountPoint = "/";
            return drive;
        };
        for (bool present : { true, false }) {
            checks = 0;
            const auto folder = root.filePath(present ? "pending-choice" : "vanished-choice");
            const auto ledger = folder + "-ledger";
            const auto item = hub.scoped(account, present ? "pending-choice" : "vanished-choice");
            require(QDir().mkdir(folder), "create selected folder");
            QString previous;
            {
                DownloadManager manager(
                    &hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
                previous = manager.destination();
                manager.setDestination(QUrl::fromLocalFile(folder));
                manager.start(item, hub.downloadOptions(item).front().toMap());
                waitUntil([&] { return entered.available() == 1; }, "first check is in flight");
                DownloadManager reader(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable);
                require(!reader.checkingDestination() && reader.destination() == previous,
                    "another window shows the accepted folder while the owner checks a new one");
            }
            {
                QTemporaryDir copy;
                QFile file(copy.filePath("downloads.json"));
                const auto old = savedBy012(readFile(ledger + "/downloads.json"));
                require(copy.isValid() && file.open(QIODevice::WriteOnly) && file.write(old) == old.size(),
                    "save the pending list with 0.12");
                file.close();
                DownloadManager reopened(&hub, copy.path(), nullptr, nullptr, DownloadManager::Storage::Selectable);
                require(!reopened.checkingDestination() && reopened.destination() == previous
                        && reopened.statusFor(item).value("state") == "paused",
                    "losing the folder check leaves its job paused and keeps the accepted folder");
            }
            if (!present)
                require(QDir().rmdir(folder), "remove share before restart");
            const auto before = downloadFiles(previous);
            DownloadManager restored(
                &hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
            require(
                restored.checkingDestination() && restored.destination() == folder, "restart checks the open choice");
            waitUntil([&] { return entered.available() == 2; }, "second check is in flight");
            require(restored.statusFor(item).value("state") == "queued" && downloadFiles(folder).isEmpty()
                    && downloadFiles(previous) == before,
                "neither folder receives a transfer during validation");
            entered.acquire(2);
            release.release(2);
            waitUntil([&] { return restored.statusFor(item).value("state") == (present ? "complete" : "failed"); },
                "settle the restarted selection");
            require(downloadFiles(previous) == before && restored.destination() == (present ? folder : previous),
                "restore the previous choice only on refusal");
            if (present)
                require(downloadFiles(folder, { "*.mp4" }).size() == 1, "download after rechecking the folder");
            else
                require(!QFileInfo::exists(folder), "never recreate a vanished share on the parent disk");
        }
    }
    if (!DownloadManager::mobile()) {
        static QSemaphore entered, release;
        static std::atomic_bool stale;
        const auto volume = [](const QString& path) {
            DownloadVolume drive { true, "ext4" };
            if (stale.exchange(false)) {
                entered.release();
                release.acquire();
                drive.connected = false;
            }
            drive.mountPoint = path;
            return drive;
        };
        const auto folder = root.filePath("stale-probe");
        const auto item = hub.scoped(account, "stale-probe");
        DownloadManager manager(
            &hub, folder + "-ledger", nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
        manager.setDestination(QUrl::fromLocalFile(folder));
        waitUntil([&] { return !manager.checkingDestination(); }, "choose removable drive");
        stale = true;
        manager.start(item, hub.downloadOptions(item).front().toMap());
        waitUntil([&] { return entered.available() > 0; }, "hold an old probe");
        manager.setDestination(QUrl::fromLocalFile(folder));
        waitUntil([&] { return !manager.checkingDestination(); }, "accept newer choice");
        release.release();
        waitUntil(
            [&] {
                const auto row = manager.statusFor(item);
                return row.value("state") == "complete" || row.value("waiting") == "drive";
            },
            "settle older drive probe");
        require(manager.statusFor(item).value("state") == "complete", "late drive answer cannot undo a choice");
    }
    if (!DownloadManager::mobile()) {
        static QString mount;
        static int disk;
        const auto volume = [](const QString&) {
            DownloadVolume result { true, disk ? "exfat" : "vfat" };
            result.mountPoint = mount;
            return result;
        };
        for (const bool home : { false, true }) {
            const auto folder = root.filePath(home ? "home" : "external");
            const auto ledger = folder + "-list";
            const auto films = folder + "/Films";
            const auto film = hub.scoped(account, home ? "new-home" : "new-drive");
            mount = home ? "/" : folder;
            disk = 0;
            {
                DownloadManager manager(
                    &hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
                manager.setDestination(QUrl::fromLocalFile(films));
                waitUntil([&] { return !manager.checkingDestination() && manager.destination() == films; },
                    "choose an empty folder");
            }
            mount = folder;
            disk = 1;
            DownloadManager manager(
                &hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
            manager.start(film, hub.downloadOptions(film).front().toMap());
            waitUntil(
                [&] {
                    const auto row = manager.statusFor(film);
                    return row.value("waiting") == "drive" || row.value("state") == "complete";
                },
                "check empty folder after reboot");
            require(manager.statusFor(film).value("state") == "complete",
                home ? "home gained its own partition" : "same mount point survives a changed device number");
            if (!home) {
                require(QDir().rename(folder, folder + "-away") && QDir().mkdir(folder), "expose an empty directory");
                mount = "/";
                const auto pending = hub.scoped(account, "empty-drive");
                manager.start(pending, hub.downloadOptions(pending).front().toMap());
                waitUntil(
                    [&] { return manager.statusFor(pending).value("waiting") == "drive"; }, "missing mount waits");
                require(QDir(folder).isEmpty(), "do not create a folder on the shorter mount");
                manager.setDestination(QUrl::fromLocalFile(films));
                waitUntil([&] { return !manager.checkingDestination(); }, "refuse the missing folder");
                require(manager.statusFor(pending).value("waiting") == "drive"
                        && manager.statusFor(pending).value("state") == "queued",
                    "refusing the current folder preserves earlier waiting jobs");
                manager.pause(manager.statusFor(pending).value("id").toString());
                bool stopped = false;
                for (auto *timer : manager.findChildren<QTimer *>()) {
                    if (timer->isActive() && timer->interval() == 3000 && !timer->isSingleShot()) {
                        require(QMetaObject::invokeMethod(timer, "timeout"), "tick with no more waiting transfers");
                        stopped = !timer->isActive();
                    }
                }
                require(stopped, "the drive timer stops when its last transfer leaves the queue");
                require(QDir().mkdir(films), "choose the underlying directory explicitly");
                manager.setDestination(QUrl::fromLocalFile(films));
                waitUntil(
                    [&] {
                        return QJsonDocument::fromJson(readFile(ledger + "/downloads.json"))
                                   .object()
                                   .value("mounts")
                                   .toObject()
                                   .value(films)
                            == "/";
                    },
                    "explicit choice replaces old mount");
                manager.resume(manager.statusFor(pending).value("id").toString());
                waitUntil(
                    [&] { return manager.statusFor(pending).value("state") == "complete"; }, "selected drive is back");
            }
        }
    }
    if (!DownloadManager::mobile()) {
        const auto ledger = root.filePath("share-ledger");
        const auto share = root.filePath("share");
        const auto films = share + "/Films";
        const auto film = hub.scoped(account, "resume-share");
        const auto done = hub.scoped(account, "share-complete");
        static std::atomic_int device;
        static QSemaphore probing, answer;
        device = 0;
        const auto volume = [](const QString&) {
            if (device == 3) {
                require(QThread::currentThread() != QCoreApplication::instance()->thread(), "probe off the UI thread");
                require(!QThreadPool::globalInstance()->contains(QThread::currentThread()),
                    "a blocked mount cannot hold the global pool at exit");
                probing.release();
                answer.acquire();
            }
            DownloadVolume result { true, "nfs" };
            const auto disk = device.load();
            result.mountPoint = disk == 0 ? "/share" : disk == 1 ? "/" : "/new-share";
            return result;
        };
        QString id;
        qint64 bytes = 0;
        {
            DownloadManager manager(
                &hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
            manager.setDestination(QUrl::fromLocalFile(films));
            waitUntil([&] { return !manager.checkingDestination() && manager.destination() == films; }, "choose share");
            manager.start(done, hub.downloadOptions(done).front().toMap());
            waitUntil([&] { return manager.statusFor(done).value("state") == "complete"; }, "film on share");
            manager.start(film, hub.downloadOptions(film).front().toMap());
            waitUntil([&] { return manager.statusFor(film).value("received").toLongLong() >= 256; }, "prefix on share");
            id = manager.statusFor(film).value("id").toString();
            manager.pause(id);
            bytes = manager.statusFor(film).value("received").toLongLong();
        }
        require(QDir().rename(share, share + "-away") && QDir().mkdir(share), "expose writable mount point");
        device = 1;
        DownloadManager manager(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
        manager.resume(id);
        waitUntil([&] { return manager.statusFor(film).value("waiting") == "drive"; }, "check disconnected share");
        require(manager.statusFor(film).value("waiting") == "drive"
                && manager.statusFor(film).value("received").toLongLong() == bytes,
            "an unmounted share keeps the saved offset and waits");
        const auto next = hub.scoped(account, "share-next");
        manager.start(next, hub.downloadOptions(next).front().toMap());
        require(!QFileInfo::exists(films) && requests["/resume-share.mp4"].size() == 1,
            "starting and resuming leave the wrong disk alone");
        require(QDir().mkpath(films + "/unrelated"), "unrelated folder on system disk");
        manager.open();
        require(manager.statusFor(done).value("missing") == "drive", "a different drive cannot prove deletion");
        QTimer *poll = nullptr;
        for (auto *timer : manager.findChildren<QTimer *>())
            if (timer->isActive() && timer->interval() == 3000 && !timer->isSingleShot())
                poll = timer;
        require(poll, "one timer for the missing mount");
        device = 3;
        require(QMetaObject::invokeMethod(poll, "timeout"), "start a stalled automount probe");
        waitUntil([&] { return probing.available() == 1; }, "probe starts without blocking the event loop");
        for (int tick = 0; tick < 21; ++tick)
            require(QMetaObject::invokeMethod(poll, "timeout"), "tick while the mount is asleep");
        require(probing.available() == 1 && poll->isActive() && manager.statusFor(film).value("waiting") == "drive",
            "a stalled mount keeps one probe and waits past one minute");
        require(QDir().rename(share, share + "-system") && QDir().rename(share + "-away", share), "return share");
        device = 2;
        answer.release();
        waitUntil(
            [&] {
                return manager.statusFor(film).value("state") == "complete"
                    && manager.statusFor(next).value("state") == "complete";
            },
            "own files identify remounted share");
        require(requests["/resume-share.mp4"].last().value("range").toByteArray()
                == "bytes=" + QByteArray::number(bytes) + '-',
            "share resumes from saved bytes");
        const auto saved = QJsonDocument::fromJson(readFile(ledger + "/downloads.json")).object();
        require(saved.value("mounts").toObject().value(films) == "/new-share", "learn the moved mount from own files");
    }
    queueRequests.clear();
    {
        const auto ledger = root.filePath("usb-ledger");
        const auto usb = root.filePath("usb-volume");
        static bool connected = false;
        const auto volume = [](const QString&) { return DownloadVolume { connected, "ext4" }; };
        DownloadManager manager(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable, nullptr, volume);
        if (!DownloadManager::mobile()) {
            manager.setDestination(QUrl::fromLocalFile(usb));
            waitUntil([&] { return manager.problem().contains("Plug in"); }, "check absent USB");
            require(!QFileInfo::exists(usb) && manager.problem().contains("Plug in"),
                "choosing an unplugged drive never creates a local folder");
            connected = true;
            manager.setDestination(QUrl::fromLocalFile(usb));
            waitUntil(
                [&] { return !manager.checkingDestination() && manager.destination() == usb; }, "choose USB drive");
            require(QDir().rmdir(usb), "disconnect the selected drive");
            connected = false;
            const auto film = hub.scoped(account, "resume-usb");
            manager.start(film, hub.downloadOptions(film).front().toMap());
            waitUntil(
                [&] { return !manager.jobs().isEmpty() && manager.jobs().first().toMap().value("waiting") == "drive"; },
                "a download waits for its USB drive");
            require(!QFileInfo::exists(usb) && requests["/resume-usb.mp4"].isEmpty(),
                "the absent mount gets neither files nor requests");
            connected = true;
            waitUntil([&] { return manager.statusFor(film).value("state") == "complete"; },
                "a reconnected drive lets the queue continue");
            removeAndWait(manager, manager.statusFor(film).value("id").toString());
            require(requests["/resume-usb.mp4"].size() == 1, "a drive returning starts one transfer");

            const auto next = hub.scoped(account, "resume-usb-timeout");
            manager.start(next, hub.downloadOptions(next).front().toMap());
            const auto status = [&] { return manager.statusFor(next); };
            waitUntil([&] { return status().value("received").toLongLong() >= 256; }, "save a USB prefix");
            const auto id = status().value("id").toString();
            manager.pause(id);
            const auto bytes = status().value("received").toLongLong();
            connected = false;
            manager.resume(id);
            require(status().value("waiting") == "drive", "an interrupted movie waits for its drive");
            // Deliver the minute of drive checks without making the suite sleep.
            QTimer *poll = nullptr;
            for (auto *timer : manager.findChildren<QTimer *>(QString(), Qt::FindDirectChildrenOnly))
                if (timer->isActive() && timer->interval() == 3000 && !timer->isSingleShot())
                    poll = timer;
            require(poll, "a missing USB drive has a bounded poll");
            for (int i = 0; i < 20; ++i) {
                require(status().value("state") == "queued", "wait for a minute before pausing");
                require(QMetaObject::invokeMethod(poll, "timeout"), "check the disconnected drive");
            }
            require(status().value("state") == "paused" && !status().value("error").toString().isEmpty()
                    && status().value("received").toLongLong() == bytes && !poll->isActive(),
                "a hidden USB drive pauses with an explanation and keeps the part");
            manager.resume(id);
            require(status().value("waiting") == "drive", "Resume checks again even after a timeout");
            connected = true;
            waitUntil([&] { return status().value("state") == "complete"; }, "the movie resumes after reconnection");
            require(requests["/resume-usb-timeout.mp4"].last().value("range").toByteArray()
                    == "bytes=" + QByteArray::number(bytes) + '-',
                "reconnecting resumes at the saved prefix");
            removeAndWait(manager, id);
        }
    }
    {
        const auto film = hub.scoped(account, "resume-fat");
        DownloadManager fat(&hub, root.filePath("fat-ledger"), nullptr, nullptr, DownloadManager::Storage::Selectable,
            nullptr, [](const QString&) { return DownloadVolume { true, "vfat" }; });
        fat.start(film, hub.downloadOptions(film).front().toMap());
        waitUntil(
            [&] { return fat.statusFor(film).value("state") == "failed" || !requests["/resume-fat.mp4"].isEmpty(); },
            "check the FAT32 limit before asking for media");
        const auto error = fat.statusFor(film).value("error").toString();
        require(requests["/resume-fat.mp4"].isEmpty() && error.contains("FAT32") && error.contains("4 GB"),
            "a single film at the FAT32 limit is refused before the first request");
        require(downloadFiles(destination).isEmpty(), "the size check leaves no empty part behind");
    }
    {
        const auto film = hub.scoped(account, "fat-stream");
        DownloadManager fat(&hub, root.filePath("fat-stream-ledger"), nullptr, nullptr,
            DownloadManager::Storage::Selectable, nullptr,
            [](const QString&) { return DownloadVolume { true, "vfat", 512 }; });
        fat.start(film, hub.downloadOptions(film).at(1).toMap());
        waitUntil(
            [&] {
                const auto state = fat.statusFor(film).value("state");
                return state == "complete" || state == "failed";
            },
            "conversion without a length finishes");
        require(fat.statusFor(film).value("error").toString().contains("FAT32") && downloadFiles(destination).isEmpty(),
            "a conversion reaching the FAT limit explains the limit and discards its part");
    }
    QString completedId;
    QString completedPath;
    {
        const QString ledger = root.filePath("resume-ledger");
        auto downloads
            = std::make_unique<DownloadManager>(&hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
        auto start = [&](const QByteArray& name) {
            const QString item = hub.scoped(account, QString::fromLatin1(name));
            downloads->start(item, hub.downloadOptions(item).front().toMap());
            waitUntil([&] { return downloads->statusFor(item).value("received").toLongLong() >= 256; },
                "resumable transfer writes a prefix");
            return item;
        };
        auto idFor = [&](const QString& item) { return downloads->statusFor(item).value("id").toString(); };
        auto manifestRow = [&](const QString& id) {
            const auto rows = QJsonDocument::fromJson(readFile(QDir(ledger).filePath("downloads.json")))
                                  .object()
                                  .value("jobs")
                                  .toArray();
            for (const auto& row : rows)
                if (row.toObject().value("id").toString() == id)
                    return row.toObject();
            return QJsonObject {};
        };
        auto completedBytes = [&](const QString& item) {
            waitUntil([&] { return downloads->statusFor(item).value("state").toString() == "complete"; },
                "resumed transfer completes");
            const QByteArray body = readFile(manifestRow(idFor(item)).value("path").toString());
            removeAndWait(*downloads, idFor(item));
            return body;
        };
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
        {
            const QString film = start("resume-shared");
            waitUntil([&] { return downloads->statusFor(film).value("state") == "complete"; },
                "movie in the shared directory completes");
            const auto mode = [](const QString& path) {
                struct stat info {};
                return stat(QFile::encodeName(path).constData(), &info) == 0 ? info.st_mode & 0777 : 0;
            };
            const auto parent = root.filePath("public");
            require(QDir().mkdir(parent) && chmod(QFile::encodeName(parent).constData(), 0777) == 0,
                "make a public parent for a new download folder");
            DownloadManager chosen(
                &hub, root.filePath("private"), nullptr, nullptr, DownloadManager::Storage::Selectable);
            chosen.setDestination(QUrl::fromLocalFile(parent + "/Videos/Spool"));
            waitUntil([&] { return !chosen.checkingDestination() && chosen.destination() == parent + "/Videos/Spool"; },
                "choose public parent");
            require(mode(parent) == 0777 && mode(parent + "/Videos") == 0750 && mode(parent + "/Videos/Spool") == 0750
                    && mode(root.filePath("private")) == 0700,
                "create download folders within the session mask");
            const QFileInfo published(manifestRow(idFor(film)).value("path").toString());
            require(mode(published.filePath()) == 0640 && mode(published.absolutePath()) == 0750
                    && mode(destination) == 0750 && mode(destination + "/Movies") == 0750
                    && mode(QDir(ledger).filePath("downloads.json")) == 0600,
                "publish only the movie and new folders with the chosen folder's sharing permissions");
            removeAndWait(*downloads, idFor(film));
        }
#endif
        {
            const QString folder = destination + "/Movies/Offline resume-collision";
            require(QDir().mkpath(folder), "create a user-owned movie folder");
            QFile existing(folder + "/Offline resume-collision.mp4");
            require(existing.open(QIODevice::WriteOnly) && existing.write(media) == media.size(), "create a namesake");
            existing.close();
            const QString film = start("resume-collision");
            require(manifestRow(idFor(film)).value("path").toString() != existing.fileName()
                    && completedBytes(film) == media && readFile(existing.fileName()) == media,
                "a namesake of the same size survives download and removal");
            require(existing.remove() && QDir(folder).exists(), "keep a folder the viewer made");
        }
        {
            const QString film = start("resume-late-collision");
            QFile namesake(manifestRow(idFor(film)).value("path").toString());
            require(namesake.open(QIODevice::NewOnly | QIODevice::WriteOnly) && namesake.write("mine") == 4,
                "another file takes the final name during transfer");
            namesake.close();
            waitUntil(
                [&] {
                    const auto state = downloads->statusFor(film).value("state");
                    return state == "complete" || state == "failed";
                },
                "a late name collision settles");
            require(downloads->statusFor(film).value("state") == "complete" && completedBytes(film) == media
                    && readFile(namesake.fileName()) == "mine" && requests["/resume-late-collision.mp4"].size() == 1,
                "publish once under a free name and preserve the viewer's file");
            require(namesake.remove(), "remove the viewer's fixture file");
        }
        for (const QByteArray& name : { QByteArray("resume-publish-retry"), QByteArray("resume-publish-restart"),
                 QByteArray("resume-publish-transient"), QByteArray("resume-publish-lost"),
                 QByteArray("resume-publish-short"), QByteArray("resume-publish-offline"),
                 QByteArray("resume-publish-renamed") }) {
            const QString film = start(name);
            const QString id = idFor(film);
            const QString finalPath = manifestRow(id).value("path").toString();
            require(finalPath.endsWith("/Movies/Offline " + name + "/Offline " + name + ".mp4"),
                "movie folder and filename match");
            const QString part = manifestRow(id).value("temporary").toString();
            require(QDir().mkdir(finalPath), "block publication while the movie is downloading");
            const bool transient = name.endsWith("transient");
            if (transient) {
                waitUntil([&] { return manifestRow(id).value("readyToPublish").toBool(); },
                    "a finished file is marked before the rename");
                // The marker precedes the worker's move. Keep the destination blocked until
                // that attempt returns, so opening the part cannot race MoveFile on Windows.
                const QDeadlineTimer deadline(SpoolTests::kHangGuardMs);
                for (auto *thread : std::as_const(Async::driveThreads))
                    require(thread->wait(deadline), "the first publication attempt finishes");
            } else
                waitUntil([&] { return downloads->statusFor(film).value("state") == "failed"; },
                    "a persistent conflict offers Try again");
            require(manifestRow(id).value("temporary") == part && QFileInfo(part).isFile() && readFile(part) == media,
                "a failed rename keeps every byte of the finished part");
            require(QDir().rmdir(finalPath), "unblock publication");
            const bool lost = name.endsWith("lost") || name.endsWith("short");
            if (lost) {
                require(name.endsWith("lost") ? QFile::remove(part) : QFile::resize(part, 8),
                    "a finished part vanishes or loses bytes before Try again");
            } else if (name.endsWith("renamed")) {
                // The native rename succeeded just before Spool stopped, leaving the old list.
                downloads.reset();
                require(QFile::rename(part, finalPath) && QDir().rename(destination, destination + "-out"),
                    "disconnect after the rename and before saving the list");
                downloads = std::make_unique<DownloadManager>(
                    &hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
                waitUntil([&] { return downloads->statusFor(film).value("state") == "failed"; },
                    "the renamed movie is unavailable at the next start");
                require(QDir().rename(destination + "-out", destination), "reconnect the drive with the renamed film");
                downloads->open();
            } else if (name.endsWith("offline")) {
                require(
                    QDir().rename(destination, destination + "-out"), "disconnect the drive holding a finished part");
                downloads->retry(id);
                waitUntil([&] { return downloads->statusFor(film).value("state") == "failed"; },
                    "the disconnected folder offers another retry");
                require(manifestRow(id).value("readyToPublish").toBool() && requests["/" + name + ".mp4"].size() == 1,
                    "a disconnection keeps the marker without another transfer");
                require(QDir().rename(destination + "-out", destination), "reattach the folder");
            }
            if (name.endsWith("restart")) {
                downloads.reset();
                downloads = std::make_unique<DownloadManager>(
                    &hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
            } else if (!transient) {
                downloads->retry(id);
                if (name.endsWith("renamed")) {
                    waitUntil(
                        [&] {
                            return downloads->statusFor(film).value("state") == "complete"
                                || requests["/" + name + ".mp4"].size() > 1;
                        },
                        "find the renamed film on retry");
                    require(requests["/" + name + ".mp4"].size() == 1, "retry never downloads a renamed movie twice");
                }
            }
            require(completedBytes(film) == media && !QFileInfo::exists(part),
                "publication or replacement delivers the complete film");
            waitUntil([&] { return !QFileInfo(finalPath).dir().exists(); }, "remove prunes the empty movie folder");
            const auto transfers = requests["/" + name + ".mp4"];
            require(transfers.size() == (lost ? 2 : 1) && transfers.last().value("range").toByteArray().isEmpty(),
                "only confirmed loss triggers a new transfer from zero");
        }
#ifdef Q_OS_ANDROID
        const auto folder = [&](const QString& tree) {
            downloads->setDestination(QUrl(QStringLiteral("content://com.sachk.spool.tests.downloads/tree/") + tree));
        };
        const auto beginDocument = [&](const QString& name) {
            const QString item = hub.scoped(account, name);
            downloads->start(item, hub.downloadOptions(item).front().toMap());
            return item;
        };
        const auto stateOf = [&](const QString& item) { return downloads->statusFor(item).value("state").toString(); };
        const auto ended = [&](const QString& item) {
            waitUntil(
                [&] { return stateOf(item) == "complete" || stateOf(item) == "failed"; }, "document transfer ends");
        };
        folder("books");
        const auto firstBook = beginDocument("resume-chapter-one");
        const auto secondBook = beginDocument("resume-chapter-two");
        ended(firstBook);
        ended(secondBook);
        require(stateOf(firstBook) == "complete" && stateOf(secondBook) == "complete",
            "two concurrent chapters both finish in the picked folder");
        const auto firstPath = manifestRow(idFor(firstBook)).value("path").toString();
        const auto secondPath = manifestRow(idFor(secondBook)).value("path").toString();
        require(firstPath != secondPath && readFile(firstPath) == media && readFile(secondPath) == media,
            "same-named chapters without album data have separate documents");
        downloads.reset();
        downloads = std::make_unique<DownloadManager>(&hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
        require(completedBytes(firstBook) == media && completedBytes(secondBook) == media,
            "both chapters survive restart and removing one leaves the other intact");

        folder("external");
        const QString external = beginDocument("resume-external");
        ended(external);
        const auto externalId = idFor(external);
        const auto externalUri = QUrl(manifestRow(externalId).value("path").toString());
        require(stateOf(external) == "complete" && AndroidDownloadStorage::removeFile(externalUri),
            "another app deletes the document");
        removeAndWait(*downloads, externalId);
        require(idFor(external).isEmpty(), "a listed Android folder confirms the deleted document is gone");

        folder("fixed");
        const QString fixed = beginDocument("resume-fixed");
        ended(fixed);
        require(stateOf(fixed) == "failed" && requests["/resume-fixed.mp4"].isEmpty()
                && downloads->statusFor(fixed).value("error").toString().contains("rename"),
            "a folder that cannot rename refuses a download before any media request");
        removeAndWait(*downloads, idFor(fixed));

        folder("locked");
        const QString locked = beginDocument("resume-locked");
        ended(locked);
        const auto lockedRow = manifestRow(idFor(locked));
        require(stateOf(locked) == "failed" && lockedRow.value("readyToPublish").toBool()
                && readFile(lockedRow.value("temporary").toString()) == media,
            "an Android rename failure keeps the complete document");
        downloads.reset();
        downloads = std::make_unique<DownloadManager>(&hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
        require(completedBytes(locked) == media && requests["/resume-locked.mp4"].size() == 1,
            "a restart publishes an Android document with no second transfer");

        folder("evicted");
        const auto evicted = beginDocument("resume-evicted");
        ended(evicted);
        const auto evictedId = idFor(evicted);
        const auto part = manifestRow(evictedId).value("temporary").toString();
        require(stateOf(evicted) == "failed" && AndroidDownloadStorage::removeFile(QUrl(part)),
            "a finished Android part disappears before Try again");
        downloads->retry(evictedId);
        require(completedBytes(evicted) == media && requests["/resume-evicted.mp4"].size() == 2,
            "Try again downloads a confirmed missing document from the beginning");

        folder("resume");
        const QString document = start("resume-document");
        downloads->pause(idFor(document));
        const auto length = downloads->statusFor(document).value("received").toLongLong();
        downloads->resume(idFor(document));
        require(completedBytes(document) == media && requests["/resume-document.mp4"].size() == 2
                && requests["/resume-document.mp4"].last().value("range").toByteArray()
                    == "bytes=" + QByteArray::number(length) + '-',
            "the resolver reopens a document without truncating its prefix");

        {
            folder("card");
            const auto film = start("resume-document-card");
            const auto id = idFor(film);
            const auto list = QDir(ledger).filePath("downloads.json");
            const auto snapshot = readFile(list);
            const auto row = manifestRow(id);
            const QUrl part(row.value("temporary").toString());
            downloads.reset();
            const auto offset = readFile(part.toString(QUrl::FullyEncoded)).size();
            require(
                offset > row.value("received").toString().toLongLong(), "the card holds more than the last checkpoint");
            QFile saved(list);
            require(saved.open(QIODevice::WriteOnly) && saved.write(snapshot) == snapshot.size(),
                "restore the last checkpoint before the interruption");
            saved.close();
            // The file-backed provider hides the document while the card is out.
            const auto hidden = AndroidDownloadStorage::renameFile(part, "away-" + id);
            require(!hidden.isEmpty(), "disconnect the card");
            downloads
                = std::make_unique<DownloadManager>(&hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
            ended(film);
            require(stateOf(film) == "failed" && manifestRow(id).value("temporary") == row.value("temporary"),
                "the missing card keeps the saved document address");
            require(AndroidDownloadStorage::renameFile(hidden, row.value("path").toString() + ".part") == part,
                "restore the card at the same document address");
            downloads->retry(id);
            ended(film);
            require(stateOf(film) == "complete" && requests["/resume-document-card.mp4"].size() == 2
                    && requests["/resume-document-card.mp4"].last().value("range").toByteArray()
                        == "bytes=" + QByteArray::number(offset) + '-'
                    && completedBytes(film) == media,
                "Try again uses the card's actual prefix after an interrupted download");
        }
        {
            folder("changed");
            const auto film = start("resume-document-short");
            downloads->pause(idFor(film));
            const auto saved = downloads->statusFor(film).value("received").toLongLong();
            downloads->resume(idFor(film));
            require(completedBytes(film) == media
                    && requests["/resume-document-short.mp4"].last().value("range").toByteArray()
                        == "bytes=" + QByteArray::number(saved - 1) + '-',
                "a card that lost the last byte resumes at its shorter length");
        }
        {
            folder("pipe");
            const QByteArray name("resume-document-pipe");
            const QString interrupted = start(name);
            downloads->pause(idFor(interrupted));
            downloads->resume(idFor(interrupted));
            ended(interrupted);
            const auto row = downloads->statusFor(interrupted);
            require(stateOf(interrupted) == "failed" && row.value("received").toLongLong() == 0
                    && row.value("error").toString().contains("restart") && requests["/" + name + ".mp4"].size() == 1,
                "a pipe resets the partial download before requesting more bytes");
            downloads->retry(idFor(interrupted));
            require(completedBytes(interrupted) == media
                    && requests["/" + name + ".mp4"].last().value("range").toByteArray().isEmpty(),
                "a retry starts the document from zero");
        }

        folder("resume");
        const QString busy = beginDocument("queue-document-running");
        waitUntil([&] { return downloads->statusFor(busy).value("received").toLongLong() == 64; },
            "one transfer occupies a slot while the other runs out of space");
        folder("full");
        const QString full = beginDocument("resume-full");
        const QString behind = beginDocument("queue-document-behind");
        waitUntil([&] { return stateOf(full) == "paused"; }, "the full document store pauses the transfer");
        require(downloads->statusFor(full).value("error").toString().contains("Not enough space")
                && stateOf(behind) == "paused" && requests["/queue-document-behind.mp4"].isEmpty(),
            "a full document store pauses queued work and explains the lack of space");
        downloads->cancel(idFor(busy));
        downloads->cancel(idFor(full));
        downloads->cancel(idFor(behind));
        downloads->clearFinished();
        queueRequests.clear();

        const auto refusedLedger = root.filePath("refused-deletion");
        const auto deniedPart = hub.scoped(account, "resume-denied-part");
        const auto waitForRefusal = [&](DownloadManager& manager) {
            waitUntil(
                [&] {
                    const auto row = manager.statusFor(deniedPart);
                    return row.value("state") == "failed" && row.value("error").toString().contains("Could not remove")
                        && manager.fileAvailable(row.value("id").toString()).has_value();
                },
                "the refused partial stays listed with the reason it could not be removed");
        };
        {
            DownloadManager denied(&hub, refusedLedger, nullptr, nullptr, DownloadManager::localStorage());
            denied.setDestination(QUrl("content://com.sachk.spool.tests.downloads/tree/denied"));
            const auto film = hub.scoped(account, "resume-denied");
            denied.start(film, hub.downloadOptions(film).front().toMap());
            const auto status = [&] { return denied.statusFor(film); };
            waitUntil([&] { return status().value("state") == "complete"; }, "download to a read-only provider");
            denied.remove(status().value("id").toString());
            waitUntil([&] { return !denied.problem().isEmpty(); }, "the drive answers");
            require(status().value("state") == "complete" && denied.problem().contains("Could not remove"),
                "a provider that refuses to delete a film leaves its row and an explanation");

            denied.start(deniedPart, hub.downloadOptions(deniedPart).front().toMap());
            waitUntil([&] { return denied.statusFor(deniedPart).value("received").toLongLong() >= 256; },
                "a partial document exists before cancellation");
            denied.cancel(denied.statusFor(deniedPart).value("id").toString());
            waitForRefusal(denied);
            denied.clearFinished();
            require(denied.statusFor(deniedPart).value("state") == "removing", "the row shows the pending deletion");
            waitForRefusal(denied);

            // Quit before the drive answers the next removal.
            denied.clearFinished();
            require(denied.statusFor(deniedPart).value("state") == "removing", "the second removal is pending");
        }
        {
            DownloadManager restored(&hub, refusedLedger, nullptr, nullptr, DownloadManager::localStorage());
            require(
                restored.statusFor(deniedPart).value("state") == "removing", "restart resumes the pending deletion");
            waitForRefusal(restored);
        }
        downloads->resetDestination();
#endif
        const QByteArray path = "/resume-pause.mp4";
        QString item = start("resume-pause");
        const QString pausedId = idFor(item);
        downloads->pause(pausedId);
        const qint64 offset = downloads->statusFor(item).value("received").toLongLong();
        auto saved = manifestRow(pausedId);
        require(saved.value("state") == "paused" && saved.value("received").toString().toLongLong() == offset
                && saved.value("etag") == "\"version-1\"" && !saved.value("lastModified").toString().isEmpty()
                && QFileInfo(saved.value("temporary").toString()).size() == offset,
            "pause persists partial file, offset and validators");
        require(!readFile(QDir(ledger).filePath("downloads.json")).contains("account-secret"),
            "manifest never retains negotiated credentials");
        downloads->setEnabled(false);
        require(QFileInfo(saved.value("temporary").toString()).size() == offset
                && downloads->statusFor(item).value("state") == "paused",
            "turning Allow downloads off keeps a partial download and its row");
        downloads->setEnabled(true);
        downloads->resume(pausedId);
        require(completedBytes(item) == media, "206 pause/resume appends exact bytes");
        require(requests[path].size() == 2
                && requests[path].back().value("range").toByteArray() == "bytes=" + QByteArray::number(offset) + '-'
                && requests[path].back().value("validator").toByteArray() == "\"version-1\"",
            "resume sends Range and If-Range with the persisted ETag");

        omitResponseValidators.insert("/resume-omitted.mp4");
        item = start("resume-omitted");
        downloads->pause(idFor(item));
        const qint64 firstOffset = downloads->statusFor(item).value("received").toLongLong();
        downloads->resume(idFor(item));
        waitUntil([&] { return downloads->statusFor(item).value("received").toLongLong() > firstOffset; },
            "206 without redundant validators advances the download");
        downloads->pause(idFor(item));
        const qint64 secondOffset = downloads->statusFor(item).value("received").toLongLong();
        downloads->resume(idFor(item));
        require(completedBytes(item) == media && requests["/resume-omitted.mp4"].size() == 3
                && requests["/resume-omitted.mp4"].back().value("range").toByteArray()
                    == "bytes=" + QByteArray::number(secondOffset) + '-',
            "multiple pauses retain the validator when 206 omits it");

        item = start("resume-restart");
        const QString restartId = idFor(item);
        const qint64 restartOffset = downloads->statusFor(item).value("received").toLongLong();
        downloads.reset();
        // Simulate a crash between progress checkpoints: the part reached disk
        // after the last offset/state was committed to the ledger.
        const QString manifestPath = QDir(ledger).filePath("downloads.json");
        auto interruptedManifest = QJsonDocument::fromJson(readFile(manifestPath)).object();
        auto interruptedRows = interruptedManifest.value("jobs").toArray();
        for (qsizetype index = 0; index < interruptedRows.size(); ++index) {
            auto row = interruptedRows[index].toObject();
            if (row.value("id").toString() == restartId) {
                require(row.value("state") == "queued", "a clean shutdown leaves the transfer to go on");
                row.insert("received", "1");
                row.insert("state", "downloading");
                interruptedRows[index] = row;
            }
        }
        interruptedManifest.insert("jobs", interruptedRows);
        QFile interruptedFile(manifestPath);
        require(interruptedFile.open(QIODevice::WriteOnly | QIODevice::Truncate)
                && interruptedFile.write(QJsonDocument(interruptedManifest).toJson()) > 0,
            "interrupted ledger fixture writes");
        interruptedFile.close();
        downloads = std::make_unique<DownloadManager>(&hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
        // Hold admission while the saved mount is checked off the UI thread.
        downloads->setMetered(true);
        waitUntil([&] { return downloads->statusFor(item).value("received").toLongLong() == restartOffset; },
            "read the restored part size");
        require(downloads->statusFor(item).value("state") == "queued"
                && downloads->statusFor(item).value("received").toLongLong() == restartOffset,
            "restart queues an interrupted transfer again using the actual file length");
        downloads->setMetered(false);
        require(completedBytes(item) == media
                && requests["/resume-restart.mp4"].back().value("range").toByteArray()
                    == "bytes=" + QByteArray::number(restartOffset) + '-',
            "a restarted transfer goes on by itself at the durable file length");

        item = start("resume-detached");
        const QString detachedId = idFor(item);
        downloads->pause(detachedId);
        const qint64 detachedOffset = downloads->statusFor(item).value("received").toLongLong();
        downloads.reset();
        // A removable download folder may mount after Spool starts.
        const QString detached = root.filePath("detached-downloads");
        require(QDir().rename(destination, detached), "download folder detaches before restart");
        downloads = std::make_unique<DownloadManager>(&hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
        require(downloads->statusFor(item).value("state") == "paused", "a part unreadable at startup stays paused");
        require(QDir().rename(detached, destination), "download folder returns");
        downloads->resume(detachedId);
        require(completedBytes(item) == media
                && requests["/resume-detached.mp4"].back().value("range").toByteArray()
                    == "bytes=" + QByteArray::number(detachedOffset) + '-',
            "a part unreadable at startup resumes from its length once its folder returns");

        item = start("resume-changed");
        downloads->pause(idFor(item));
        etags["/resume-changed.mp4"] = "\"version-2\"";
        downloads->resume(idFor(item));
        QByteArray changedMedia = media;
        changedMedia[changedMedia.size() - 1] = static_cast<char>(changedMedia.back() ^ 0x7f);
        require(completedBytes(item) == changedMedia, "200 after ETag change truncates the old prefix safely");
        require(!requests["/resume-changed.mp4"].back().value("range").toByteArray().isEmpty(),
            "ETag mismatch exercises a real ranged request");

        // Spool can end at any moment: a part never holds bytes of one version
        // while the list on disk names another, or does not name it at all.
        const QString listPath = QDir(ledger).filePath("downloads.json");
        std::optional<FileLock> other;
        item = start("resume-busy");
        const QString busyId = idFor(item);
        downloads->pause(busyId);
        etags["/resume-busy.mp4"] = "\"version-2\"";
        onRequest = [&](const QByteArray&) {
            require(other.emplace(listPath + ".lock").take() == FileLock::State::Mine, "another window saves");
        };
        downloads->resume(busyId);
        const auto received = [&] { return downloads->statusFor(item).value("received").toLongLong(); };
        waitUntil([&] { return other && received() == 0; }, "the old version is dropped");
        require(!SpoolTests::waitForEvent([&] { return received() > 0; }, 1000)
                && manifestRow(busyId).value("etag") == "\"version-1\"",
            "nothing of the new version is kept while the list still names the old one");
        other.reset();
        require(completedBytes(item) == changedMedia, "then the new version is loaded from its start");

        other.emplace(listPath + ".lock");
        require(other->take() == FileLock::State::Mine, "another window saves");
        const QString unlisted = hub.scoped(account, "resume-unlisted");
        downloads->start(unlisted, hub.downloadOptions(unlisted).front().toMap());
        require(!SpoolTests::waitForEvent([&] { return !requests["/resume-unlisted.mp4"].isEmpty(); }, 1000),
            "nothing is loaded that the list on disk does not name");
        onRequest = [&](const QByteArray&) {
            require(
                !manifestRow(idFor(unlisted)).value("temporary").toString().isEmpty(), "first the list, then the file");
        };
        other.reset();
        require(completedBytes(unlisted) == media && !onRequest, "and it goes on once it does");

        item = start("resume-closing");
        const QString closingId = idFor(item);
        SpoolTests::whileBusy(listPath, [&] {
            downloads->pause(closingId);
            downloads.reset();
        });
        require(manifestRow(closingId).value("state") == "paused", "a pause just before closing is saved");
        downloads = std::make_unique<DownloadManager>(&hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
        waitUntil(
            [&] {
                return downloads->fileAvailable(closingId).has_value()
                    && downloads->statusFor(item).value("missing").toString().isEmpty();
            },
            "check the paused part before removing it");
        downloads->cancel(closingId);
        removeAndWait(*downloads, closingId);

        item = start("resume-ignored");
        downloads->pause(idFor(item));
        ignoreRanges.insert("/resume-ignored.mp4");
        downloads->resume(idFor(item));
        require(completedBytes(item) == media, "200 when Range is ignored restarts without duplicating the prefix");

        etags["/resume-modified.mp4"] = "W/\"weak-validator\"";
        item = start("resume-modified");
        downloads->pause(idFor(item));
        downloads->resume(idFor(item));
        require(completedBytes(item) == media
                && requests["/resume-modified.mp4"].back().value("validator").toByteArray()
                    == "Thu, 26 Nov 2026 10:00:00 GMT",
            "Last-Modified provides If-Range when the ETag is weak");

        const QString noSpaceItem = hub.scoped(account, "resume-no-space");
        downloads->start(noSpaceItem, hub.downloadOptions(noSpaceItem).front().toMap());
        waitUntil([&] { return downloads->statusFor(noSpaceItem).value("state") == "paused"; },
            "known oversized download waits after its storage preflight");
        require(downloads->statusFor(noSpaceItem)
                    .value("error")
                    .toString()
                    .startsWith("Not enough space: needs 8185.5 TB, ")
                && requests["/resume-no-space.mp4"].isEmpty(),
            "storage preflight explains the problem before making a media request");
        removeAndWait(*downloads, idFor(noSpaceItem));

        item = start("resume-unsatisfied");
        downloads->pause(idFor(item));
        rejectRanges.insert("/resume-unsatisfied.mp4");
        downloads->resume(idFor(item));
        require(completedBytes(item) == media && requests["/resume-unsatisfied.mp4"].size() == 3
                && requests["/resume-unsatisfied.mp4"].back().value("range").toByteArray().isEmpty(),
            "416 restarts once at zero and completes exact bytes");

        item = start("resume-invalid");
        downloads->pause(idFor(item));
        const qint64 validPrefix = downloads->statusFor(item).value("received").toLongLong();
        badRanges.insert("/resume-invalid.mp4");
        downloads->resume(idFor(item));
        waitUntil([&] { return downloads->statusFor(item).value("state") == "failed"; },
            "mismatched Content-Range fails visibly");
        require(downloads->statusFor(item).value("received").toLongLong() == validPrefix
                && readFile(manifestRow(idFor(item)).value("temporary").toString()) == media.left(validPrefix),
            "invalid range never appends bytes to the valid prefix");
        downloads->cancel(idFor(item));
        removeAndWait(*downloads, idFor(item));

        dropTransfers.insert("/resume-disconnect.mp4");
        item = start("resume-disconnect");
        waitUntil([&] { return downloads->statusFor(item).value("waiting") == "network"; },
            "a transfer that breaks off waits for a connection");
        require(downloads->statusFor(item).value("received").toLongLong() == 512, "disconnect retains bytes on disk");
        require(completedBytes(item) == media
                && requests["/resume-disconnect.mp4"].back().value("range").toByteArray() == "bytes=512-",
            "a transfer that broke off goes on by itself from its partial");

        item = start("resume-short-range");
        downloads->pause(idFor(item));
        const qint64 prefix = downloads->statusFor(item).value("received").toLongLong();
        dropTransfers.insert("/resume-short-range.mp4");
        downloads->resume(idFor(item));
        waitUntil([&] { return downloads->statusFor(item).value("waiting") == "network"; },
            "a clean close before the end of a range waits for a connection");
        require(completedBytes(item) == media
                && requests["/resume-short-range.mp4"].back().value("range").toByteArray()
                    == "bytes=" + QByteArray::number(prefix + 512) + '-',
            "a short range resumes automatically from the last byte saved");

        QStringList queueItems;
        for (int index = 0; index < 4; ++index) {
            const QString queuedItem = hub.scoped(account, QStringLiteral("queue-%1").arg(index));
            downloads->start(queuedItem, hub.downloadOptions(queuedItem).front().toMap());
            queueItems.push_back(queuedItem);
        }
        waitUntil([&] { return queueRequests.size() == 2; }, "two active transfers acquire HTTP connections");
        require(downloads->statusFor(queueItems[2]).value("state") == "queued"
                && downloads->statusFor(queueItems[3]).value("state") == "queued",
            "additional downloads remain queued at the default concurrency cap");
        auto completeQueued = [&](const QByteArray& queuePath) {
            auto socket = queuedSockets.value(queuePath);
            require(socket && socket->state() == QAbstractSocket::ConnectedState, "queued transfer has a live socket");
            socket->write(media.mid(64));
            socket->disconnectFromHost();
        };
        completeQueued("/queue-0.mp4");
        waitUntil([&] { return queueRequests.size() == 3; }, "completion starts the oldest queued transfer");
        require(
            queueRequests.back() == "/queue-2.mp4" && downloads->statusFor(queueItems[3]).value("state") == "queued",
            "queue drains FIFO without exceeding two active transfers");
        downloads->pause(idFor(queueItems[1]));
        waitUntil([&] { return queueRequests.size() == 4; }, "pause frees a slot for the next queued transfer");
        require(queueRequests.back() == "/queue-3.mp4", "pause also preserves FIFO order");
        const QString cancelledPart = manifestRow(idFor(queueItems[1])).value("temporary").toString();
        downloads->cancel(idFor(queueItems[1]));
        require(!QFileInfo::exists(cancelledPart) && downloads->statusFor(queueItems[1]).value("state") == "cancelled",
            "explicit cancel deletes even a paused partial");
        waitUntil([&] { return downloads->statusFor(queueItems[0]).value("state") == "complete"; },
            "the first transfer is in its place");
        downloads->cancelAll();
        for (const auto& queueItem : queueItems)
            removeAndWait(*downloads, idFor(queueItem));
        require(downloadFiles(destination).isEmpty(), "cancel and remove clean every test partial");

        // The list cannot be saved when a download finishes: a newer Spool
        // wrote it meanwhile, or it cannot be read (a folder in its place).
        for (const bool newer : { true, false }) {
            const QString unsavedLedger = root.filePath(newer ? "newer-ledger" : "unreadable-ledger");
            const QString listPath = QDir(unsavedLedger).filePath("downloads.json");
            DownloadManager unsaved(&hub, unsavedLedger, nullptr, nullptr, DownloadManager::localStorage());
            unsaved.setDestination(QUrl::fromLocalFile(destination));
            const QString& item = queueItems[0];
            unsaved.start(item, hub.downloadOptions(item).front().toMap());
            waitUntil([&] { return unsaved.statusFor(item).value("received").toLongLong() == 64; },
                "a transfer writes its prefix before the list is blocked");
            const QByteArray newerList = R"({"version":99,"jobs":{}})";
            require(QFile::remove(listPath), "the download list exists");
            if (newer) {
                QFile list(listPath);
                require(list.open(QIODevice::WriteOnly) && list.write(newerList) == newerList.size(),
                    "a newer download list is written");
            } else {
                require(QDir().mkpath(listPath), "the download list is blocked");
            }
            completeQueued("/queue-0.mp4");
            const auto status = [&] { return unsaved.statusFor(item); };
            waitUntil([&] { return status().value("received").toLongLong() == media.size(); }, "all bytes arrive");
            const auto id = status().value("id").toString();
            waitUntil([&] { return !unsaved.problem().isEmpty(); }, "the list is blocked");
            if (!newer)
                retryListSaves(unsaved);
            require(status().value("state") == "failed", "the song reports the blocked list");
            const auto parts = downloadFiles(destination, { "*.part" });
            require(!status().value("error").toString().isEmpty() && downloadFiles(destination, { "*.mp4" }).isEmpty()
                    && parts.size() == 1 && readFile(QDir(destination).filePath(parts.front())) == media,
                "a failed save keeps the whole part without publishing it");
            if (!newer) {
                require(QDir().rmdir(listPath), "the download list is free again");
                unsaved.retry(id);
                waitUntil([&] { return status().value("state") == "complete"; }, "retry publishes the part");
                require(downloadFiles(destination, { "*.mp4" }).size() == 1, "one song is published");
            }
            if (newer) {
                unsaved.remove(id);
                require(status().value("state") == "failed" && !unsaved.problem().isEmpty()
                        && readFile(QDir(destination).filePath(parts.front())) == media,
                    "a deletion that cannot be recorded leaves the file and reports the list problem");
                unsaved.cancel(id);
            } else {
                removeAndWait(unsaved, id);
            }
            require(downloadFiles(destination).isEmpty(), "a kept part can be cancelled and a finished song removed");
            if (newer)
                require(readFile(listPath) == newerList, "even removal leaves a newer list alone");
        }
    }
    // The server is unreachable when the saved account opens at startup.
    {
        const auto ledger = root.filePath("offline-start");
        const auto resume = hub.scoped(account, "queue-reopen");
        const auto cancel = hub.scoped(account, "queue-cancel");
        {
            DownloadManager first(&hub, ledger, nullptr, nullptr, DownloadManager::localStorage());
            for (const auto& item : { resume, cancel })
                first.start(item, hub.downloadOptions(item).front().toMap());
            waitUntil(
                [&] {
                    return first.statusFor(resume).value("received").toLongLong() == 64
                        && first.statusFor(cancel).value("received").toLongLong() == 64;
                },
                "two transfers have written partial files before shutdown");
        }
        registry.updateConfiguration(account, { { "offline", true } });
        waitUntil(
            [&] { return CredentialStore::load(account).contains("offline"); }, "startup will find the server offline");
        ProviderRegistry restored(&database);
        restored.setInstallDirectory(root.filePath("providers"));
        restored.loadModules();
        SourceHub restarted(&restored);
        DownloadManager downloads(&restarted, ledger, nullptr, nullptr, DownloadManager::localStorage());
        QCoro::waitFor(restored.restore());
        require(restored.phase(account) == AccountPhase::Failed && !restarted.source(account),
            "the saved account could not open while offline");
        for (const auto& item : { resume, cancel }) {
            const auto row = downloads.statusFor(item);
            require(row.value("state") == "queued" && row.value("waiting") == "account",
                "an interrupted transfer waits for the offline account to open");
        }
        waitUntil(
            [&] { return downloads.fileAvailable(downloads.statusFor(cancel).value("id").toString()).has_value(); },
            "the drive holding the part answers");
        downloads.cancel(downloads.statusFor(cancel).value("id").toString());
        require(downloads.statusFor(cancel).value("state") == "cancelled", "a waiting transfer can be cancelled");
        released.insert("/queue-reopen.mp4");
        restored.restartAccount(account, { { "offline", false } });
        waitUntil([&] { return downloads.statusFor(resume).value("state") == "complete"; },
            "opening the account resumes its download without a retry");
        require(requests["/queue-reopen.mp4"].last().value("range").toByteArray() == "bytes=64-",
            "the remaining transfer resumes from its saved offset");
        require(requests["/queue-cancel.mp4"].size() == 1 && downloads.statusFor(cancel).value("state") == "cancelled",
            "the cancelled transfer stays cancelled after the account opens");
        removeAndWait(downloads, downloads.statusFor(resume).value("id").toString());
    }
    // A server that goes away holds the queue, and everything finishes once it
    // is back. A full disk stops what has not started.
    {
        DownloadManager downloads(
            &hub, root.filePath("away-ledger"), nullptr, nullptr, DownloadManager::localStorage());
        downloads.setDestination(QUrl::fromLocalFile(destination));
        QStringList toasts;
        QObject::connect(&downloads, &DownloadManager::toastRequested, &downloads,
            [&](const QString& message, bool) { toasts.append(message); });
        const auto begin = [&](const QString& name) {
            const QString item = hub.scoped(account, name);
            downloads.start(item, hub.downloadOptions(item).front().toMap(), { { "title", name } });
            return item;
        };
        const auto field = [&](const QString& item, const char *key) { return downloads.statusFor(item).value(key); };
        QStringList items;
        queueRequests.clear();
        const quint16 port = server.serverPort();
        for (int index = 0; index < 3; ++index)
            items.append(begin(QStringLiteral("queue-away-%1").arg(index)));
        waitUntil(
            [&] {
                return queueRequests.size() == 2 && field(items[0], "received").toLongLong() == 64
                    && field(items[1], "received").toLongLong() == 64;
            },
            "two transfers run when the server goes away");
        server.close();
        queuedSockets.value("/queue-away-1.mp4")->abort();
        waitUntil([&] { return field(items[1], "state") == "queued"; }, "the second transfer disconnects first");
        queuedSockets.value("/queue-away-0.mp4")->abort();
        waitUntil(
            [&] {
                return std::all_of(items.cbegin(), items.cend(),
                    [&](const QString& item) { return field(item, "waiting") == "network"; });
            },
            "every download of the lost server says that it waits for a connection");
        QEventLoop away;
        QTimer::singleShot(2500, &away, &QEventLoop::quit);
        away.exec();
        require(toasts.isEmpty() && queueRequests.size() == 2 && field(items[2], "state") != "failed",
            "a lost server fails nothing and reports nothing");
        // Serve whichever two come back first. Holding both open until a particular
        // file starts can leave that file waiting for a free slot forever.
        for (int index = 0; index < 3; ++index)
            released.insert("/queue-away-" + QByteArray::number(index) + ".mp4");
        require(server.listen(QHostAddress::LocalHost, port), "the server comes back");
        for (int index = 0; index < 3; ++index) {
            const QByteArray path = "/queue-away-" + QByteArray::number(index) + ".mp4";
            waitUntil([&] { return field(items[index], "state") == "complete"; }, "each download goes on by itself");
            require(index == 2 || requests[path].back().value("range").toByteArray() == "bytes=64-",
                "what had arrived is not fetched again");
        }
        for (const QString& item : items)
            removeAndWait(downloads, field(item, "id").toString());

        toasts.clear();
        const QString unreachable = begin("refused-network_error");
        const QString reachable = begin("movie");
        waitUntil([&] { return field(reachable, "state") == "complete"; },
            "one title that cannot be reached does not hold the others for ever");
        waitUntil([&] { return field(unreachable, "state") == "failed"; }, "and fails in the end");
        require(field(unreachable, "error") == "Connection lost. Try again to carry on.", "with its reason");
        removeAndWait(downloads, field(reachable, "id").toString());
        removeAndWait(downloads, field(unreachable, "id").toString());

        // The last titles left cannot be reached, but their server was there for the one before.
        const auto besideTransfer = [&](const QStringList& names) {
            const QString transfer = begin("queue-before");
            waitUntil([&] { return field(transfer, "received").toLongLong() == 64; }, "a transfer runs");
            refusals.clear();
            for (const QString& name : names)
                begin(name);
            waitUntil(
                [&] {
                    return std::ranges::all_of(names, [&](const QString& name) {
                        return refusals.value(name) > 0 && field(hub.scoped(account, name), "state") == "queued";
                    });
                },
                "the titles beside it cannot be had");
            queuedSockets.value("/queue-before.mp4")->write(media.mid(64));
            queuedSockets.value("/queue-before.mp4")->disconnectFromHost();
            waitUntil([&] { return field(transfer, "state") == "complete"; }, "the transfer completes");
            removeAndWait(downloads, field(transfer, "id").toString());
        };
        const QStringList gone { "refused-network_error", "refused-timeout" };
        besideTransfer(gone);
        waitUntil(
            [&] {
                downloads.retryWaiting();
                return std::ranges::all_of(
                    gone, [&](const QString& name) { return field(hub.scoped(account, name), "state") == "failed"; });
            },
            "the last titles do not wait for ever");
        for (const QString& name : gone)
            removeAndWait(downloads, field(hub.scoped(account, name), "id").toString());
        const QString busy = "refused-http_503";
        besideTransfer({ busy });
        waitUntil(
            [&] {
                downloads.retryWaiting();
                return refusals.value(busy) > 5;
            },
            "a server that says it is busy is waited for");
        const QString busyId = field(hub.scoped(account, busy), "id").toString();
        downloads.cancel(busyId);
        removeAndWait(downloads, busyId);
        // Its last refusal may have come at once and left the account waiting.
        downloads.retryWaiting();

        // On mobile data only what the viewer asks for goes ahead.
        QStringList news;
        QObject::connect(
            &downloads, &DownloadManager::announced, &downloads, [&](const QString& message) { news.append(message); });
        const QString atHome = begin("queue-wifi-0");
        waitUntil([&] { return field(atHome, "received").toLongLong() == 64; }, "a transfer runs on Wi-Fi");
        downloads.setMetered(true);
        require(field(atHome, "waiting") == "wifi" && field(atHome, "received").toLongLong() == 64,
            "a running transfer waits for Wi-Fi and keeps what it has");
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(
            "import QtQml\nQtObject { property var downloads; property int rows: downloads.jobs.length }", {});
        const std::unique_ptr<QObject> screen(
            component.createWithInitialProperties({ { "downloads", QVariant::fromValue<QObject *>(&downloads) } }));
        const int rows = screen->property("rows").toInt();
        const QString onTheWay = begin("queue-wifi-1");
        require(screen->property("rows").toInt() == rows + 1, "a screen shows a new download that only waits");
        require(field(onTheWay, "waiting") == "wifi"
                && news.back() == "queue-wifi-1 will download on Wi-Fi without a data limit",
            "a new download says that it waits for Wi-Fi");
        downloads.downloadNow(field(onTheWay, "id").toString());
        waitUntil([&] { return field(onTheWay, "state") == "downloading"; }, "Download now does not wait");
        require(field(atHome, "waiting") == "wifi", "and starts only the one asked for");
        downloads.pause(field(onTheWay, "id").toString());
        downloads.resume(field(onTheWay, "id").toString());
        require(field(onTheWay, "waiting") == "wifi", "Download now ends with a pause");
        downloads.downloadNow(field(onTheWay, "id").toString());
        const QString refused = begin("refused-download_forbidden");
        downloads.downloadNow(field(refused, "id").toString());
        waitUntil([&] { return field(refused, "state") == "failed"; }, "a download asked for now can fail");
        downloads.retry(field(refused, "id").toString());
        require(field(refused, "waiting") == "wifi", "Download now ends with a failure");
        require(!downloads.empty(), "a failure keeps the list in reach");
        downloads.cancel(field(refused, "id").toString());
        waitUntil([&] { return field(onTheWay, "state") == "downloading"; }, "the first one goes on");
        downloads.setAllowMobileData(true);
        waitUntil([&] { return field(atHome, "state") == "downloading"; }, "allowing mobile data starts the rest");
        downloads.setAllowMobileData(false);
        require(field(atHome, "waiting") == "wifi" && field(onTheWay, "state") == "downloading",
            "forbidding it again holds the rest");
        downloads.setMetered(false);
        waitUntil([&] { return field(atHome, "state") == "downloading"; }, "Wi-Fi starts what waited for it");
        downloads.cancelAll();
        downloads.clearFinished();

        toasts.clear();
        // Hold the queue until both followers are in it. The oversized
        // download can fail as soon as its provider replies.
        downloads.setMetered(true);
        const QString running = begin("queue-away-3");
        downloads.downloadNow(field(running, "id").toString());
        waitUntil([&] { return field(running, "received").toLongLong() == 64; }, "a transfer runs");
        const QString oversized = begin("resume-no-space");
        const QStringList behind { begin("queue-away-4"), begin("queue-away-5") };
        require(field(oversized, "state") == "queued" && field(behind[0], "state") == "queued"
                && field(behind[1], "state") == "queued",
            "all three downloads wait before the space check");
        downloads.setMetered(false);
        waitUntil([&] { return field(oversized, "state") == "paused"; }, "a download that cannot fit is paused");
        waitUntil([&] { return field(behind[0], "state") == "downloading"; }, "what fits behind it goes on");
        require(field(running, "state") == "downloading" && field(behind[1], "state") == "queued",
            "and the rest keeps its turn");
        require(
            toasts == QStringList { "Not enough space for Offline resume-no-space. It is paused." }, "it is said once");
        downloads.cancelAll();
        downloads.clearFinished();
    }
    // What ran when Spool closed waits for Wi-Fi when it opens on mobile data.
    {
        const QString restartFolder = root.filePath("restart-ledger");
        const QString item = hub.scoped(account, "queue-restart");
        {
            DownloadManager downloads(&hub, restartFolder, nullptr, nullptr, DownloadManager::localStorage());
            downloads.setDestination(QUrl::fromLocalFile(destination));
            downloads.start(item, hub.downloadOptions(item).front().toMap());
            waitUntil([&] { return downloads.statusFor(item).value("received").toLongLong() == 64; },
                "a transfer runs when Spool closes");
        }
        const qsizetype asked = requests["/queue-restart.mp4"].size();
        DownloadManager downloads(&hub, restartFolder, nullptr, nullptr, DownloadManager::localStorage());
        downloads.setMetered(true);
        QEventLoop settled;
        QTimer::singleShot(300, &settled, &QEventLoop::quit);
        settled.exec();
        require(downloads.statusFor(item).value("waiting") == "wifi"
                && downloads.statusFor(item).value("received").toLongLong() == 64
                && requests["/queue-restart.mp4"].size() == asked,
            "a restart on mobile data asks the server for nothing");
        waitUntil([&] { return downloads.fileAvailable(downloads.statusFor(item).value("id").toString()).has_value(); },
            "the drive holding the part answers");
        downloads.cancelAll();
        require(downloads.statusFor(item).value("state") == "cancelled", "the waiting transfer takes its part along");
    }
    // A failed download that turns out to be here already takes its part along.
    {
        DownloadManager downloads(
            &hub, root.filePath("fold-ledger"), nullptr, nullptr, DownloadManager::localStorage());
        downloads.setDestination(QUrl::fromLocalFile(destination));
        const QString item = hub.scoped(account, "resume-fold");
        const auto options = hub.downloadOptions(item);
        const auto last = [&] { return downloads.jobs().back().toMap(); };
        badRanges.insert("/resume-fold.mp4");
        downloads.start(item, options.front().toMap());
        waitUntil([&] { return last().value("received").toLongLong() > 0; }, "a part arrives");
        const QString failed = last().value("id").toString();
        downloads.pause(failed);
        downloads.resume(failed);
        waitUntil([&] { return last().value("state") == "failed"; }, "and its download fails");
        badRanges.remove("/resume-fold.mp4");
        downloads.start(item, options.front().toMap());
        require(downloads.jobs().size() == 2, "a failed title can be downloaded again");
        downloads.pause(last().value("id").toString());
        downloads.retry(failed);
        waitUntil([&] { return downloads.jobs().size() == 1; }, "the old row gives way to the new one");
        require(downloadFiles(destination, { failed + ".part" }).isEmpty(), "and leaves no file behind");
        downloads.cancelAll();
    }
    {
        using Medium = QNetworkInformation::TransportMedium;
        require(mayCostData(Medium::WiFi, true, true), "metered Wi-Fi also waits for permission");
        require(mayCostData(Medium::Unknown, false, true), "a phone takes a network without a name for mobile data");
        require(!mayCostData(Medium::Unknown, false, false) && mayCostData(Medium::Unknown, true, false),
            "anything else goes by its price");
        require(mayCostData(Medium::Cellular, false, true) && !mayCostData(Medium::WiFi, false, true),
            "a network with a name is what it is");
    }
    // The list a viewer reads: what each file is, why one failed, and a whole
    // list called off or tidied in one save.
    {
        const QString listFolder = root.filePath("list-ledger");
        DownloadManager downloads(&hub, listFolder, nullptr, nullptr, DownloadManager::localStorage());
        downloads.setDestination(QUrl::fromLocalFile(destination));
        const auto begin = [&](const QString& name) {
            const QString item = hub.scoped(account, name);
            downloads.start(item, hub.downloadOptions(item).front().toMap());
            return item;
        };
        const QList<std::pair<QString, QString>> labels {
            { "queue-episode", QString::fromUtf8("Orbital Watch · S01E02 · Station Keeping") },
            { "queue-film", "Fallen Garden (2003)" },
            { "queue-track", QString::fromUtf8("Klara Lin · Prelude for Rain") },
            { "queue-book", QString::fromUtf8("Ada Penn · The Long Tide") },
        };
        for (const auto& [name, label] : labels) {
            const QString item = begin(name);
            waitUntil([&] { return downloads.statusFor(item).value("state") == "downloading"; }, "a title starts");
            require(downloads.statusFor(item).value("title") == label, "a row says what the file is without artwork");
            downloads.cancel(downloads.statusFor(item).value("id").toString());
        }
        const QString refused = begin("refused-download_forbidden");
        waitUntil([&] { return downloads.statusFor(refused).value("state") == "failed"; }, "a refusal fails");
        require(downloads.statusFor(refused).value("error") == "This server does not let this account download.",
            "a refused download says why");
        for (int index = 0; index < 4; ++index)
            begin(QStringLiteral("queue-bulk-%1").arg(index));
        int changes = 0;
        QObject::connect(&downloads, &DownloadManager::changed, &downloads, [&] { ++changes; });
        SavesOf saves(listFolder, "downloads.json");
        downloads.cancelAll();
        require(changes == 1 && saves.count() == 1, "cancelling every download saves and redraws once");
        for (const auto& value : downloads.jobs())
            require(value.toMap().value("state") == "cancelled" || value.toMap().value("state") == "failed",
                "Cancel all ends what was unfinished and leaves failures as they are");
        changes = 0;
        downloads.clearFinished();
        require(changes == 1 && saves.count() == 1 && !downloads.jobs().isEmpty(),
            "recording the whole batch saves and redraws once");
        for (const auto& value : downloads.jobs())
            require(value.toMap().value("state") == "removing", "each remaining row is being removed");
        changes = 0;
        waitUntil([&] { return downloads.jobs().isEmpty(); }, "the drive removes the whole batch");
        const auto completedSaves = saves.count();
        require(changes == 1 && completedSaves == 1 && downloads.jobs().isEmpty(),
            qPrintable(QString("finishing the batch took %1 saves and %2 redraws").arg(completedSaves).arg(changes)));
    }
    // A whole series is asked for once and ends with one message.
    {
        const QString showLedger = root.filePath("show-ledger");
        DownloadManager downloads(&hub, showLedger, nullptr, nullptr, DownloadManager::localStorage());
        downloads.setDestination(QUrl::fromLocalFile(destination));
        QStringList announced;
        QStringList toasts;
        int marked = 0;
        QObject::connect(&downloads, &DownloadManager::marksChanged, &downloads, [&] { ++marked; });
        QObject::connect(&downloads, &DownloadManager::announced, &downloads,
            [&](const QString& message) { announced.append(message); });
        QObject::connect(&downloads, &DownloadManager::toastRequested, &downloads,
            [&](const QString& message, bool) { toasts.append(message); });
        const auto item = [&](const char *name) { return hub.scoped(account, QString::fromLatin1(name)); };
        const auto episodeState = [&](const char *name) { return downloads.statusFor(item(name)).value("state"); };
        const auto finishEpisode = [&](const QByteArray& path) {
            released.insert(path);
            if (const auto socket = queuedSockets.value(path)) {
                socket->write(media.mid(64));
                socket->disconnectFromHost();
            }
        };
        const QVariantMap original = hub.downloadOptions(item("show")).front().toMap();
        queueRequests.clear();
        const QString pilot = item("queue-show-1");
        require(downloads.markFor(pilot).isEmpty(), "an unknown title has no mark");
        downloads.start(pilot, original);
        require(marked == 1 && downloads.markFor(pilot) == "busy", "a title on its way is marked at once");
        waitUntil([&] { return downloads.statusFor(pilot).value("received").toLongLong() == 64; }, "bytes arrive");
        require(marked == 1, "bytes and states on the way leave the marks alone");
        downloads.pause(downloads.statusFor(pilot).value("id").toString());
        released.insert("/queue-show-1.mp4");
        downloads.resume(downloads.statusFor(pilot).value("id").toString());
        require(marked == 1 && downloads.markFor(pilot) == "busy", "pausing leaves the marks alone");
        waitUntil(
            [&] { return episodeState("queue-show-1") == "complete" || episodeState("queue-show-1") == "failed"; },
            "a resumed episode ends");
        require(episodeState("queue-show-1") == "complete",
            qPrintable("one episode is already here: " + downloads.statusFor(pilot).value("error").toString()));
        require(marked == 2 && downloads.markFor(pilot) == "done", "a title on this device is marked");
        announced.clear();
        toasts.clear();

        const auto counted = [&] { return downloads.selectionEpisodes().value("total").toInt() > 0; };
        for (const auto type : { "MusicAlbum", "Playlist" }) {
            downloads.open(item("list"), { { "type", type } });
            waitUntil(counted, "a music list is counted");
            require(downloads.selectionEpisodes().value("total").toInt() == 2, "all playable entries are offered");
        }
        downloads.open(item("season-1"), { { "type", "Season" }, { "seriesId", item("show") } });
        waitUntil(counted, "a season's episodes are counted");
        require(downloads.selectionEpisodes()
                == QVariantMap { { "total", 3 }, { "present", 1 }, { "bytes", qint64(2000) } },
            "a season says how many episodes it has, how many are here and what the rest needs");
        downloads.open(item("show"), { { "type", "Series" } });
        waitUntil([&] { return downloads.selectionEpisodes().value("total").toInt() == 5; }, "a series is counted");

        SavesOf saves(showLedger, "downloads.json");
        downloads.startEpisodes(original);
        QStringList order;
        for (const auto& job : downloads.jobs())
            order.append(SourceHub::rawId(job.toMap().value("itemId").toString()));
        require(order
                == QStringList(
                    { "queue-show-1", "queue-show-2", "refused-download_forbidden", "queue-show-5", "queue-show-0" }),
            "a series queues one download per episode in watching order, specials last, without what is here");
        const QVariantMap listed = downloads.statusFor(item("queue-show-2"));
        require(listed.value("title").toString() == "Orbital Watch \u00B7 " + listed.value("titleInSeries").toString(),
            "an episode has a name for the list under its series");
        require(announced == QStringList { "Downloading 4 episodes of Orbital Watch" } && !downloads.opened(),
            "the viewer is told once and is back on the page");
        require(saves.count() <= 3, "a series is saved once, not once per episode");

        const QString last = downloads.statusFor(item("queue-show-0")).value("id").toString();
        downloads.pause(last);
        for (const QByteArray path : { "/queue-show-2.mp4", "/queue-show-5.mp4" })
            finishEpisode(path);
        waitUntil(
            [&] { return episodeState("queue-show-2") == "complete" && episodeState("queue-show-5") == "complete"; },
            "the other episodes arrive");
        require(announced.size() == 1, "a series with a paused episode has not ended");
        downloads.resume(last);
        finishEpisode("/queue-show-0.mp4");
        waitUntil([&] { return announced.size() > 1; }, "the end of a series is announced");
        require(
            announced.size() == 2 && announced.back() == "Orbital Watch: 3 downloaded, 1 failed" && toasts.isEmpty(),
            "a series ends with one message whatever failed in it");
        require(episodeState("refused-download_forbidden") == "failed" && episodeState("queue-show-0") == "complete",
            "one refused episode does not stop the others");
        require(downloads.markFor(item("refused-download_forbidden")).isEmpty(), "a failed title has no mark");
        for (const auto& job : downloads.jobs())
            removeAndWait(downloads, job.toMap().value("id").toString());
        require(downloads.markFor(pilot).isEmpty(), "deleting a title takes its mark");
    }
    // Give each list its own internal storage, an offered destination on phones.
    const auto previousHome = qgetenv("SPOOL_DATA_HOME");
    const auto songFolder = [&](const QString& name) {
        const QString home = root.filePath(name);
        qputenv("SPOOL_DATA_HOME", home.toUtf8());
        return home + "/downloads";
    };
    // The songs of a list share their saves, and none is on this device before the saved list names it.
    {
        const QString songs = root.filePath("song-ledger");
        const QString folder = songFolder("song-files");
        require(QDir().mkpath(folder), "a folder for songs");
        auto first
            = std::make_unique<DownloadManager>(&hub, songs, nullptr, nullptr, DownloadManager::Storage::Selectable);
        auto& downloads = *first;
        downloads.setDestination(QUrl::fromLocalFile(folder));
        waitUntil([&] { return downloads.destination() == folder; }, "the songs have their folder");
        for (int i = 0; i < 12; ++i)
            released.insert("/queue-many-" + QByteArray::number(i) + ".mp4");
        downloads.open(hub.scoped(account, "many"), { { "type", "Playlist" }, { "title", "Many" } });
        waitUntil([&] { return downloads.selectionEpisodes().value("total").toInt() == 12; }, "the songs are counted");
        const auto files = [&] {
            QStringList paths;
            for (QDirIterator it(folder, QDir::Files, QDirIterator::Subdirectories); it.hasNext();) {
                const QString path = it.next();
                if (!path.endsWith(".part"))
                    paths.append(path);
            }
            return paths;
        };
        const auto named = [&] {
            QStringList paths;
            const auto list = QJsonDocument::fromJson(readFile(songs + "/downloads.json")).object();
            for (const auto& job : list.value("jobs").toArray())
                paths.append(job.toObject().value("path").toString());
            return paths;
        };
        bool safe = true;
        QObject::connect(&downloads, &DownloadManager::changed, &downloads, [&] {
            const auto known = named();
            for (const auto& path : files())
                safe = safe && known.contains(path);
        });
        SavesOf saves(songs, "downloads.json");
        downloads.startEpisodes(hub.downloadOptions(hub.scoped(account, "many")).front().toMap());
        waitUntil([&] { return files().size() == 12; }, "the songs arrive");
        waitUntil(
            [&] {
                const auto rows = downloads.jobs();
                return std::ranges::all_of(
                    rows, [](const QVariant& row) { return row.toMap().value("state") == "complete"; });
            },
            "every song is complete");
        require(saves.count() <= 12, "a song costs less than one save of the whole list");
        require(safe, "a finished song is always in the saved list");
        const auto list = QJsonDocument::fromJson(readFile(songs + "/downloads.json")).object();
        for (const auto& job : list.value("jobs").toArray())
            require(job.toObject().value("state") == "complete", "the last song saves the end of its list");
        // One of two songs ends just before Spool goes to the background.
        const auto again = downloads.jobs().first().toMap();
        const auto stays = downloads.jobs().last().toMap();
        removeAndWait(downloads, again.value("id").toString());
        removeAndWait(downloads, stays.value("id").toString());
        const QByteArray slow = "/" + SourceHub::rawId(stays.value("itemId").toString()).toUtf8() + ".mp4";
        released.remove(slow);
        downloads.open(hub.scoped(account, "many"), { { "type", "Playlist" }, { "title", "Many" } });
        waitUntil([&] { return downloads.selectionEpisodes().value("total").toInt() == 12; }, "counted again");
        require(downloads.selectionEpisodes().value("present").toInt() == 10, "what is here is not loaded twice");
        downloads.startEpisodes(hub.downloadOptions(hub.scoped(account, "many")).front().toMap());
        const QString crashed = root.filePath("song-crash");
        require(QDir().mkpath(crashed) && QFile::copy(songs + "/downloads.json", crashed + "/downloads.json"),
            "the list as a crash would leave it");
        const auto received = [&](const QVariantMap& job) {
            return downloads.statusFor(job.value("itemId").toString()).value("received").toLongLong();
        };
        waitUntil([&] { return received(again) == media.size() && received(stays) == 64; }, "one song is through");
        downloads.flush();
        require(!named().contains(QString()), "going to the background saves the list at once");
        waitUntil([&] { return files().size() == 11; }, "and the song gets its name");
        released.insert(slow);
        if (const auto socket = queuedSockets.value(slow)) {
            socket->write(media.mid(64));
            socket->disconnectFromHost();
        }
        waitUntil([&] { return files().size() == 12; }, "the last song ends the list");
        // Spool ended before a shared save: the list knows two songs, but not their parts.
        waitUntil(
            [&] {
                return !named().contains(QString())
                    && downloads.statusFor(stays.value("itemId").toString()).value("state") == "complete";
            },
            "all are listed");
        const auto done = named();
        first.reset();
        const auto lost
            = QJsonDocument::fromJson(readFile(crashed + "/downloads.json")).object().value("jobs").toArray();
        for (qsizetype row = 0; row < lost.size(); ++row) {
            if (!lost[row]["path"].toString().isEmpty())
                continue;
            const QString path = done[row];
            require(QFile::remove(path), "a song goes");
            QFile part(QFileInfo(path).dir().filePath(lost[row]["id"].toString() + ".part"));
            require(part.open(QIODevice::WriteOnly) && part.write("half a song") > 0, "its part stays");
        }
        require(files().size() == 10, "two songs were on their way");
        DownloadManager after(&hub, crashed, nullptr, nullptr, DownloadManager::Storage::Selectable);
        waitUntil([&] { return files().size() == 12; }, "they arrive after the restart");
        auto now = files(), before = done;
        now.sort();
        before.sort();
        require(now == before, "under the same names");
    }
    // The list cannot be saved for a while, but the folder of the songs still takes files.
    {
        const QString songs = root.filePath("full-ledger");
        const QString folder = songFolder("full-files");
        require(QDir().mkpath(folder), "a folder for songs");
        const auto many = hub.scoped(account, "many");
        const auto song = [&](int i) { return hub.scoped(account, QStringLiteral("queue-many-%1").arg(i)); };
        const auto held = [](int i) { return "/queue-many-" + QByteArray::number(i) + ".mp4"; };
        for (int i = 0; i < 12; ++i)
            released.remove(held(i));
        const auto send = [&](int i) {
            released.insert(held(i));
            if (const auto socket = queuedSockets.value(held(i))) {
                socket->write(media.mid(64));
                socket->disconnectFromHost();
            }
        };
        const auto writable = [&](const QString& path, bool on) {
            const auto mode = QFileDevice::ReadOwner | QFileDevice::ExeOwner;
            QFile::setPermissions(path, on ? mode | QFileDevice::WriteOwner : mode);
            return QFileInfo(path).isWritable();
        };
        const auto files = [&](bool parts = false) {
            QStringList paths;
            for (QDirIterator it(folder, QDir::Files, QDirIterator::Subdirectories); it.hasNext();)
                if (const QString path = it.next(); path.endsWith(".part") == parts)
                    paths.append(path);
            return paths;
        };
        auto first
            = std::make_unique<DownloadManager>(&hub, songs, nullptr, nullptr, DownloadManager::Storage::Selectable);
        const auto status = [&](int i) { return first->statusFor(song(i)); };
        const auto complete = [&](int i) { return status(i).value("state") == "complete"; };
        first->setDestination(QUrl::fromLocalFile(folder));
        waitUntil([&] { return first->destination() == folder; }, "the songs have their folder");
        first->open(many, { { "type", "Playlist" }, { "title", "Many" } });
        waitUntil([&] { return first->selectionEpisodes().value("total").toInt() == 12; }, "the songs are counted");
        first->startEpisodes(hub.downloadOptions(many).front().toMap());
        waitUntil([&] { return status(0).value("received") == 64 && status(1).value("received") == 64; },
            "two songs are on their way");
        if (!writable(songs, false)) {
            send(0);
            waitUntil([&] { return status(0).value("received").toLongLong() == media.size(); }, "one is through");
            first->flush();
            SpoolTests::waitForEvent([] { return false; }, 500);
            require(files().isEmpty() && status(0).value("state") == "downloading",
                "a song gets no name while the list on disk does not know it");
            retryListSaves(*first);
            require(status(0).value("state") == "failed" && !status(0).value("error").toString().isEmpty(),
                "a lasting write failure is visible on the song");
            writable(songs, true);
            waitUntil([&] { return complete(0); }, "the list is saved again without being asked");
            require(files().size() == 1, "and the song gets its name");

            writable(songs, false);
            send(1);
            waitUntil([&] { return status(1).value("received").toLongLong() == media.size(); }, "the next one ends");
            first->flush();
            SpoolTests::waitForEvent([] { return false; }, 500);
            first.reset();
            require(files().size() == 1, "Spool ends before that song is in the list");
            writable(songs, true);
            // Nothing is left of it to send.
            rejectRanges.insert(held(1));
            for (int i = 2; i < 12; ++i)
                released.insert(held(i));
            first = std::make_unique<DownloadManager>(
                &hub, songs, nullptr, nullptr, DownloadManager::Storage::Selectable);
            const auto settled = [&] {
                return std::ranges::all_of(first->jobs(), [](const QVariant& row) {
                    const auto state = row.toMap().value("state");
                    return state == "complete" || state == "failed";
                });
            };
            waitUntil(settled, "the rest settles");
            for (int i = 0; i < 12; ++i)
                if (!complete(i))
                    first->retry(status(i).value("id").toString());
            waitUntil([&] { return settled() && files().size() >= 12; }, "every song is here");
            QStringList known;
            for (const auto& row : first->libraryFiles())
                known.append(row.toMap().value("path").toString());
            auto here = files();
            known.sort();
            here.sort();
            require(here == known && here.size() == 12 && files(true).isEmpty(),
                "after the restart every song is here once and in the list");

            // The other way round: the list is saved, the folder takes no new name.
            const auto id = status(3).value("id").toString();
            released.remove(held(3));
            removeAndWait(*first, id);
            first->start(song(3), hub.downloadOptions(song(3)).front().toMap());
            waitUntil([&] { return status(3).value("received") == 64; }, "a song alone is on its way");
            const auto own = QFileInfo(files(true).value(0)).absolutePath();
            require(!writable(own, false), "its folder is read only");
            send(3);
            waitUntil([&] { return status(3).value("state") == "failed"; }, "it cannot get its name");
            require(files(true).size() == 1 && files().size() == 11, "but is not lost");
            first.reset();
            writable(own, true);
            first = std::make_unique<DownloadManager>(
                &hub, songs, nullptr, nullptr, DownloadManager::Storage::Selectable);
            const auto asked = queueRequests.size();
            first->retry(status(3).value("id").toString());
            waitUntil([&] { return complete(3); }, "after the restart it gets it");
            require(queueRequests.size() == asked, "without the server");
            require(files().size() == 12 && files(true).isEmpty(), "without another copy");
        }
        writable(songs, true);
    }
    qputenv("SPOOL_DATA_HOME", previousHome);
    const int resumableReleases = releases;
    const int resumableRequests = authenticated;
    {
        QList<bool> toastErrors;
        DownloadManager downloads(&hub, root.filePath("ledger"), nullptr, nullptr, DownloadManager::localStorage());
        QObject::connect(&downloads, &DownloadManager::toastRequested,
            [&](const QString&, bool isError) { toastErrors.append(isError); });
        downloads.setDestination(QUrl::fromLocalFile(destination));
        downloads.setEnabled(false);
        downloads.start(movie, hub.downloadOptions(movie).front().toMap());
        require(downloads.jobs().isEmpty() && authenticated == resumableRequests,
            "disabled downloads cannot create a job or start a media request");
        require(toastErrors == QList<bool> { true }, "a blocked download reports an error toast");
        downloads.setEnabled(true);
        const QString pickerCancelledItem = hub.scoped(account, "picker-cancelled");
        const QString pickerOtherItem = hub.scoped(account, "picker-other");
        downloads.start(pickerCancelledItem, hub.downloadOptions(pickerCancelledItem).front().toMap());
        waitUntil([&] { return pickers.size() == 1; }, "download opens its provider picker");
        const QPointer<ProviderUiContext> cancelledPicker = pickers.front();
        downloads.start(pickerOtherItem, hub.downloadOptions(pickerOtherItem).front().toMap());
        waitUntil([&] { return pickers.size() == 2; }, "another scoped download opens independently");
        const QPointer<ProviderUiContext> otherPicker = pickers.back();
        bool ordinarySubmitted = false;
        registry.pick(account, { { "kind", "ordinary-playback" } }).then([&](QVariantMap result) {
            ordinarySubmitted = result.value("variantId").toString() == "edition";
        });
        waitUntil([&] { return pickers.size() == 3; }, "ordinary playback picker opens without download scope");
        const QPointer<ProviderUiContext> ordinaryPicker = pickers.back();
        downloads.cancel(downloads.statusFor(pickerCancelledItem).value("id").toString());
        if (cancelledPicker)
            cancelledPicker->complete({ { "variantId", "edition" } });
        // Drain the real worker/network result of a stale picker submission.
        QEventLoop staleSubmission;
        QTimer::singleShot(500, &staleSubmission, &QEventLoop::quit);
        staleSubmission.exec();
        require(createdSessions == 0, "a cancelled picker cannot create a server download session");
        require(!cancelledPicker || cancelledPicker->closed(), "cancel retires its pending picker");
        require(otherPicker && !otherPicker->closed(), "cancelling one download preserves another picker");
        require(
            ordinaryPicker && !ordinaryPicker->closed(), "download cancellation leaves ordinary playback picker open");
        ordinaryPicker->complete({ { "variantId", "edition" } });
        waitUntil([&] { return ordinarySubmitted; }, "ordinary playback submission still completes");
        otherPicker->complete({ { "variantId", "edition" } });
        waitUntil([&] { return downloads.statusFor(pickerOtherItem).value("state").toString() == "complete"; },
            "independent picker still starts and completes its transfer");
        require(createdSessions == 1, "only the submitted live download creates a server session");
        removeAndWait(downloads, downloads.statusFor(pickerOtherItem).value("id").toString());
        const QString pickerUserCancelledItem = hub.scoped(account, "picker-user-cancelled");
        const qsizetype beforeUserCancel = pickers.size();
        downloads.start(pickerUserCancelledItem, hub.downloadOptions(pickerUserCancelledItem).front().toMap());
        waitUntil([&] { return pickers.size() > beforeUserCancel; }, "viewer file picker opens");
        pickers.back()->close();
        waitUntil([&] { return downloads.statusFor(pickerUserCancelledItem).value("state").toString() == "cancelled"; },
            "provider picker Cancel is a cancelled download, not a server failure");
        require(createdSessions == 1, "viewer cancellation never creates a server conversion session");
        const auto options = hub.downloadOptions(movie);
        require(options.size() > 1, "server quality offered for this account");
        const auto quality = options[1].toMap();
        toastErrors.clear();
        const auto wrong = hub.scoped(account, "wrong-format");
        downloads.start(wrong, quality);
        waitUntil(
            [&] {
                return downloads.statusFor(wrong).value("state") == "failed"
                    || downloads.statusFor(wrong).value("state") == "complete";
            },
            "conversion finishes");
        require(downloads.statusFor(wrong).value("state") == "failed" && downloads.libraryFiles().isEmpty(),
            "a converted MP4 advertised as Matroska is rejected");
        removeAndWait(downloads, downloads.statusFor(wrong).value("id").toString());
        toastErrors.clear();
        downloads.start(movie, quality);
        waitUntil([&] { return downloads.statusFor(movie).value("received").toLongLong() > 0; },
            "native streaming reports progress before completion");
        require(downloads.statusFor(movie).value("state").toString() == "downloading",
            "progress is visible while finite output streams");
        waitUntil([&] { return downloads.statusFor(movie).value("state").toString() == "complete"; },
            "finite transcode download completes");
        require(toastErrors == QList<bool> { false }, "a completed download reports an informational toast");
        completedId = downloads.statusFor(movie).value("id").toString();
        completedPath = downloads.libraryFiles().front().toMap().value("path").toString();
        require(completedPath.endsWith(
                    QString("/Movies/Offline movie/Offline movie - %1p.mp4").arg(quality.value("maxHeight").toInt())),
            "converted versions follow the title and year");
        require(readFile(completedPath) == media && transcodeRequested,
            "server output is stored exactly, not a playlist or client encode");
        require(downloads.offlineItemId(completedId).startsWith(hub.scoped("spool-downloads", "")),
            "offline id crosses the existing scoped provider seam");
        require(downloads.playbackCopy(movie).isEmpty(), "a conversion stays on disk at home");
        downloads.setMetered(true);
        require(downloads.playbackCopy(movie) == downloads.offlineItemId(completedId),
            "mobile data prefers the conversion");
        downloads.setMetered(false);
        require(downloads.lastTransferProgressMs() < 0, "a completed transfer releases sleep");
        const QString cancelItem = hub.scoped(account, "cancel");
        downloads.start(cancelItem, hub.downloadOptions(cancelItem).front().toMap());
        waitUntil([&] { return downloads.statusFor(cancelItem).value("received").toLongLong() > 0; },
            "cancel transfer starts");
        require(downloads.lastTransferProgressMs() >= 0, "only actual writes mark a transfer active");
        const QString cancelledId = downloads.statusFor(cancelItem).value("id").toString();
        const auto received = downloads.statusFor(cancelItem).value("received");
        downloads.setEnabled(false);
        downloads.resume(cancelledId);
        require(downloads.statusFor(cancelItem).value("state") == "paused"
                && downloads.statusFor(cancelItem).value("received") == received,
            "turning downloads off pauses a transfer and blocks resume without losing progress");
        require(downloads.lastTransferProgressMs() < 0, "pausing releases sleep even with partial data");
        downloads.cancel(cancelledId);
        require(downloads.statusFor(cancelItem).value("state").toString() == "cancelled",
            "cancel is explicit and terminal");
        require(
            downloadFiles(destination).size() == 1, "cancel deletes partial output without damaging completed files");
        downloads.retry(cancelledId);
        require(downloads.statusFor(cancelItem).value("id").toString() == cancelledId
                && downloads.statusFor(cancelItem).value("state").toString() == "cancelled",
            "disabled downloads cannot retry a cancelled transfer");
        require(downloads.offlineItemId(completedId).startsWith(hub.scoped("spool-downloads", "")),
            "turning downloads off preserves completed offline media");
        downloads.setEnabled(true);
        for (const QString& failure :
            { QStringLiteral("playlist"), QStringLiteral("redirect"), QStringLiteral("truncated") }) {
            const QString item = hub.scoped(account, failure);
            toastErrors.clear();
            downloads.start(item, hub.downloadOptions(item).front().toMap());
            waitUntil([&] { return downloads.statusFor(item).value("state").toString() == "failed"; },
                "invalid download fails visibly");
            require(toastErrors == QList<bool> { true }, "a failed download reports an error toast");
            require(!downloads.statusFor(item).value("error").toString().isEmpty(),
                "failed transfer exposes an actionable status");
            require(downloads.libraryFiles().size() == 1, "failure never publishes a partial to the offline library");
            if (failure == QStringLiteral("truncated")) {
                require(downloadFiles(destination, { "*.part" }).size() == 1,
                    "interrupted transfer retains its partial for retry");
                removeAndWait(downloads, downloads.statusFor(item).value("id").toString());
            }
        }
        require(foreignRequests == 0, "redirect never leaks download authentication to a foreign origin");
        waitUntil([&] { return releases >= resumableReleases + 6; },
            "every negotiated session releases after success cancellation and failure");
        {
            const QString item = SourceHub::scoped(account, QStringLiteral("queue-retired-transfer"));
            const QString retiredLedger = root.filePath("retired-ledger");
            auto discarded = std::make_unique<DownloadManager>(
                &hub, retiredLedger, nullptr, nullptr, DownloadManager::localStorage());
            discarded->setDestination(QUrl::fromLocalFile(destination));
            discarded->setEnabled(true);
            QObject::connect(discarded.get(), &DownloadManager::changed, &app, [&] {
                if (discarded->statusFor(item).value("received").toLongLong() > 0)
                    discarded.reset();
            });
            discarded->start(item, hub.downloadOptions(item).front().toMap());
            waitUntil(
                [&] {
                    return !discarded && retiredReleases > 0 && !queuedSockets.value("/queue-retired-transfer.mp4");
                },
                "destruction in a transfer observer aborts the reply and releases the negotiation");
            DownloadManager restored(&hub, retiredLedger, nullptr, nullptr, DownloadManager::localStorage());
            restored.setMetered(true);
            waitUntil([&] { return restored.statusFor(item).value("received").toLongLong() == 64; },
                "read the interrupted part");
            const auto status = restored.statusFor(item);
            require(retiredReleases == 1 && status.value("state") == "queued"
                    && status.value("received").toLongLong() == 64 && restored.libraryFiles().isEmpty(),
                "destruction releases exactly once and keeps the interrupted bytes resumable");
            restored.cancel(status.value("id").toString());
        }
        // Multi-episode download deduplication and offline episode range restoration.
        {
            const QString multiEp1 = hub.scoped(account, "multi-ep-1");
            const QString multiEp2 = hub.scoped(account, "multi-ep-2");
            const QVariantMap multiOption = hub.downloadOptions(multiEp1).front().toMap();
            downloads.start(multiEp1, multiOption);
            waitUntil([&] { return downloads.statusFor(multiEp1).value("state").toString() == "complete"; },
                "first multi-episode download completes");
            const QString multiJobId = downloads.statusFor(multiEp1).value("id").toString();
            require(downloadFiles(destination)
                        .contains("Shows/Split Show/Season 01/Split Show S01E01-E02 Part One _ Part Two.mp4"),
                "a double episode includes both episode numbers and a safe title");
            const int jobsBeforeDuplicate = downloads.jobs().size();
            downloads.start(multiEp2, multiOption);
            waitUntil(
                [&] {
                    return downloads.jobs().size() == jobsBeforeDuplicate
                        && downloads.statusFor(multiEp2).value("id").toString() == multiJobId;
                },
                "second episode sharing mediaFileId deduplicates onto the existing download job");
            require(downloads.statusFor(multiEp2).value("state").toString() == "complete",
                "shared multi-episode file is never downloaded twice");
            require(downloads.originItemIds(downloads.offlineItemId(multiJobId)) == QStringList { multiEp1, multiEp2 }
                    && downloads.originItemIds(multiEp1).isEmpty() && downloads.originItemIds({}).isEmpty(),
                "a download knows the items it holds, the one chosen first");
            const auto pictures = [&] {
                for (const auto& file : downloads.libraryFiles()) {
                    auto row = file.toMap();
                    if (row.value("metadata").toMap().value("seriesName") == "Split Show")
                        return row;
                }
                return QVariantMap {};
            };
            waitUntil(
                [&] {
                    return !pictures().value("poster").toString().isEmpty()
                        && !pictures().value("backdrop").toString().isEmpty();
                },
                "download keeps both pictures");
            require(QFileInfo(pictures().value("poster").toString()).fileName() == multiJobId + "poster.jpg",
                "a picture is found by the download's ID alone");
            LocalProvider multiOffline(
                "spool-downloads", {}, nullptr, downloads.libraryFiles(), root.filePath("offline-state-multi"));
            multiOffline.scan();
            const MovieItem offlineMulti
                = QCoro::waitFor(multiOffline.fetchItemDetails(SourceHub::rawId(downloads.offlineItemId(multiJobId))));
            require(!offlineMulti.seriesId.isEmpty() && !offlineMulti.seasonId.isEmpty()
                    && offlineMulti.episodeNumber == 1 && offlineMulti.episodeNumberEnd == 2
                    && offlineMulti.episodeCode() == QStringLiteral("S01E01\u2013E02"),
                "offline local provider restores multi-episode range metadata");
            const MovieItem show = QCoro::waitFor(multiOffline.fetchItemDetails(offlineMulti.seriesId));
            const QUrl cover(multiOffline.imageUrl({ show.id, show.posterTag, "Primary" }));
            const QUrl wide(multiOffline.imageUrl({ show.id, show.backdropTag, "Backdrop" }));
            require(cover != wide && multiOffline.allowsLocalArtwork(cover) && multiOffline.allowsLocalArtwork(wide)
                    && !QImage(cover.toLocalFile()).isNull() && !QImage(wide.toLocalFile()).isNull(),
                "offline series pictures are readable private files");
            QStringList changes;
            QObject::connect(&multiOffline, &Provider::contentChanged, &multiOffline,
                [&](const QString& id) { changes.append(id); });
            multiOffline.setDownloadPicture(multiJobId, wide.toLocalFile(), false);
            require(changes.contains(offlineMulti.seriesId) && !changes.contains(QString())
                    && QCoro::waitFor(multiOffline.fetchItemDetails(offlineMulti.seriesId)).posterTag
                        == QFileInfo(wide.toLocalFile()).fileName(),
                "late artwork updates the series without invalidating Home");
            const auto third = hub.scoped(account, "multi-ep-3");
            downloads.start(third, multiOption);
            waitUntil(
                [&] { return downloads.statusFor(third).value("state") == "complete"; }, "another episode completes");
            removeAndWait(downloads, multiJobId);
            require(pictures().value("poster") == cover.toLocalFile()
                    && pictures().value("backdrop") == wide.toLocalFile() && QFileInfo::exists(cover.toLocalFile())
                    && QFileInfo::exists(wide.toLocalFile()),
                "another episode keeps the same series artwork after the first is removed");
            removeAndWait(downloads, downloads.statusFor(third).value("id").toString());
            require(!QFileInfo::exists(cover.toLocalFile()) && !QFileInfo::exists(wide.toLocalFile()),
                "removing the download deletes both pictures");

            // Opened from a row that names its file, a download of the other
            // item joins the job already holding that file: no second job
            // appears, and that job's own prepare keeps both items.
            const QString sharedFile = hub.scoped(account, "file:shared-1-2");
            const int jobsBefore = downloads.jobs().size();
            int jobsSeen = jobsBefore;
            const auto counter = QObject::connect(&downloads, &DownloadManager::changed, &app,
                [&] { jobsSeen = std::max(jobsSeen, static_cast<int>(downloads.jobs().size())); });
            downloads.open(multiEp1, { { "mediaFileId", sharedFile } });
            downloads.start(multiEp1, multiOption);
            downloads.open(multiEp2, { { "mediaFileId", sharedFile } });
            downloads.start(multiEp2, multiOption);
            const QString joinedJobId = downloads.statusFor(multiEp1).value("id").toString();
            waitUntil([&] { return downloads.statusFor(multiEp1).value("state").toString() == "complete"; },
                "the joined multi-episode download completes");
            QObject::disconnect(counter);
            downloads.close();
            require(jobsSeen == jobsBefore + 1 && downloads.statusFor(multiEp2).value("id").toString() == joinedJobId,
                "a download of the other item of a file in progress joins that job at once");
            removeAndWait(downloads, joinedJobId);

            // A download made before file IDs existed names only its item.
            const QString legacyLedger = root.filePath("legacy-ledger");
            require(QDir().mkpath(legacyLedger), "legacy download ledger directory");
            const QString legacyPath = QDir(destination).filePath("legacy-part-two.mp4");
            {
                QFile legacyFile(legacyPath);
                require(
                    legacyFile.open(QIODevice::WriteOnly) && legacyFile.write("legacy") == 6, "legacy download file");
            }
            const QString legacyJobId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            const QJsonObject legacyJob { { "id", legacyJobId }, { "itemId", multiEp2 }, { "title", "Part Two" },
                { "option", QJsonObject::fromVariantMap(multiOption) }, { "destination", destination },
                { "path", legacyPath }, { "state", "complete" }, { "received", "6" }, { "total", "6" },
                { "metadata", QJsonObject { { "title", "Part Two" }, { "type", "Episode" } } } };
            {
                QFile ledger(QDir(legacyLedger).filePath("downloads.json"));
                require(ledger.open(QIODevice::WriteOnly)
                        && ledger.write(QJsonDocument(QJsonObject { { "version", 2 }, { "destination", destination },
                                                          { "jobs", QJsonArray { legacyJob } } })
                                   .toJson())
                            > 0,
                    "legacy download ledger");
            }
            DownloadManager legacy(&hub, legacyLedger, nullptr, nullptr, DownloadManager::localStorage());
            legacy.setEnabled(true);
            require(legacy.statusFor(multiEp1, { multiEp1, multiEp2 }).value("id").toString() == legacyJobId,
                "a multi-episode row finds its file's download made before file IDs existed");
            legacy.open(
                multiEp1, { { "coveredItemIds", QStringList { multiEp1, multiEp2 } }, { "mediaFileId", sharedFile } });
            legacy.start(multiEp1, multiOption);
            legacy.close();
            require(legacy.jobs().size() == 1 && legacy.statusFor(multiEp1).value("id").toString() == legacyJobId,
                "downloading from that row joins the old download instead of fetching the file again");
        }
        // A crash after rename leaves the final display name and the old part URI
        // in the ledger. Neither the tree nor the document ID is a filesystem path.
        {
            const QString ledger = root.filePath("published-document");
            require(QDir().mkpath(ledger), "published document ledger directory");
            const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            const QString tree = QStringLiteral("content://fixture/tree/usb");
            const QString part = tree + QStringLiteral("/document/part");
            const QJsonObject job { { "id", id }, { "itemId", movie }, { "destination", tree }, { "path", "Film.mp4" },
                { "temporary", part }, { "state", "downloading" }, { "total", "2048" },
                { "metadata", QJsonObject { { "container", "mp4" } } } };
            QJsonArray jobs { job };
            for (const auto& state : { "downloading", "queued", "paused" }) {
                auto other = job;
                other["id"] = QUuid::createUuid().toString(QUuid::WithoutBraces);
                other["itemId"] = movie + state;
                other["state"] = state;
                other["path"] = QString(state) + ".mp4";
                other["temporary"] = part + state;
                jobs.append(other);
            }
            const auto path = QDir(ledger).filePath("downloads.json");
            QFile list(path);
            require(list.open(QIODevice::WriteOnly)
                    && list.write(QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", jobs } }).toJson()) > 0,
                "interrupted publication writes");
            list.close();
            const auto saved = [&] {
                return QJsonDocument::fromJson(readFile(path)).object().value("jobs").toArray().first().toObject();
            };
            const auto intact = [&](DownloadManager& manager) {
                return manager.statusFor(movie + "downloading").value("state") == "queued"
                    && manager.statusFor(movie + "queued").value("state") == "queued"
                    && manager.statusFor(movie + "paused").value("state") == "paused";
            };
            {
                QJsonArray separate;
                for (const auto& value : jobs) {
                    auto row = value.toObject();
                    row["destination"] = tree + "/document/" + row.value("id").toString();
                    separate.append(row);
                }
                require(list.open(QIODevice::WriteOnly)
                        && list.write(QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", separate } }).toJson())
                            > 0,
                    "write separate folders on a detached card");
                list.close();
                constexpr int deadline = 31001;
                DownloadManager card(
                    &hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable,
                    [](const QUrl&, const QStringList&) { return QHash<QString, QUrl>(); }, nullptr, deadline);
                waitUntil(
                    [&] {
                        return std::ranges::any_of(
                            card.findChildren<QTimer *>(), [](QTimer *timer) { return timer->interval() == deadline; });
                    },
                    "the drive answers");
                const auto timers = card.findChildren<QTimer *>();
                require(std::ranges::count_if(timers, [](QTimer *timer) { return timer->interval() == deadline; }) == 1,
                    "only one missing folder has a lookup in flight");
                waitUntil(
                    [&] {
                        return card.statusFor(movie).value("state") == "failed"
                            && card.statusFor(movie + "queued").value("state") == "failed";
                    },
                    "each missing folder gets a turn");
            }
            require(list.open(QIODevice::WriteOnly)
                    && list.write(QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", jobs } }).toJson()) > 0,
                "restore the shared folder");
            list.close();
            static std::atomic<int> listings, turns;
            {
                DownloadManager detached(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable,
                    [](const QUrl&, const QStringList&) {
                        ++(QThread::isMainThread() ? turns : listings);
                        return QHash<QString, QUrl>();
                    });
                require(intact(detached) && detached.statusFor(movie).value("state") == "queued"
                        && saved().value("temporary") == part && saved().value("path") == "Film.mp4",
                    "an unavailable folder preserves unfinished downloads and both names");
                // Its turn comes while the folder is still away.
                waitUntil([&] { return detached.statusFor(movie).value("state") == "failed"; },
                    "a transfer without its folder fails");
                require(turns == 0 && saved().value("temporary") == part && saved().value("path") == "Film.mp4",
                    "a transfer without its folder keeps the part and both names");
                require(listings == 2, "one shared folder lookup and one off-thread recheck before transfer");
            }
            require(list.open(QIODevice::WriteOnly)
                    && list.write(QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", jobs } }).toJson()) > 0,
                "interrupted publication writes again");
            list.close();
            {
                // The folder comes back between the start and the transfer.
                static std::atomic<int> looks;
                DownloadManager late(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable,
                    [](const QUrl&, const QStringList& names) {
                        QHash<QString, QUrl> files;
                        if (looks++ > 0) {
                            for (const auto& name : names)
                                files.insert(name, QUrl("content://fixture/tree/usb/document/" + name));
                        }
                        return files;
                    });
                waitUntil([&] { return late.statusFor(movie).value("state") == "complete"; },
                    "a published file found before its transfer finishes the download");
                require(saved().value("temporary").toString().isEmpty(), "the found file is saved");
            }
            require(list.open(QIODevice::WriteOnly)
                    && list.write(QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", jobs } }).toJson()) > 0,
                "interrupted publication writes once more");
            list.close();
            static QSemaphore hung, returned, retryAnswer;
            static std::atomic<int> attempts;
            const auto cloud = [](const QUrl&, const QStringList&) {
                require(!QThread::isMainThread(), "a cloud folder never blocks the interface");
                if (++attempts != 2) {
                    hung.acquire();
                    returned.release();
                    return QHash<QString, QUrl> { { "Film.mp4", QUrl("content://fixture/stale") } };
                }
                retryAnswer.acquire();
                return QHash<QString, QUrl> { { "Film.mp4", QUrl("content://fixture/recovered") } };
            };
            {
                DownloadManager cloudJobs(
                    &hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable, cloud, nullptr, 500);
                require(SpoolTests::waitForEvent(
                            [&] { return cloudJobs.statusFor(movie).value("state") == "failed"; }, 2000),
                    "a hung folder releases the job at its deadline");
                require(cloudJobs.statusFor(movie).value("error").toString().contains("Cannot read the download folder")
                        && saved().value("temporary") == part && saved().value("path") == "Film.mp4",
                    "an unreadable folder preserves both names");
                cloudJobs.retry(id);
                waitUntil([&] { return attempts == 2; }, "Retry starts a fresh listing");
                hung.release();
                waitUntil([&] { return returned.available(); }, "the stale answer returns");
                SpoolTests::waitForEvent([] { return false; }, 50);
                require(saved().value("path") == "Film.mp4" && cloudJobs.statusFor(movie).value("state") == "queued",
                    "the old lookup cannot answer for the new one");
                retryAnswer.release();
                waitUntil([&] { return saved().value("path") == "content://fixture/recovered"; },
                    "Retry finds the published film");
                cloudJobs.open();
                waitUntil([&] { return attempts >= 3; }, "opening Downloads looks again");
            }
            hung.release();
            waitUntil([&] { return returned.available() == 2; }, "a lookup can outlive the manager");
            require(list.open(QIODevice::WriteOnly)
                    && list.write(QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", jobs } }).toJson()) > 0,
                "restore the interrupted downloads");
            list.close();
            static std::atomic<bool> blocked;
            static QSemaphore slowFolder;
            DownloadManager restarted(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable,
                [](const QUrl& folder, const QStringList& names) {
                    if (QThread::isMainThread())
                        blocked = true;
                    else
                        slowFolder.acquire();
                    require(folder == QUrl("content://fixture/tree/usb"), "publication uses the original tree");
                    QHash<QString, QUrl> files;
                    for (const auto& name : names)
                        files.insert(
                            name, name == "Film.mp4" ? QUrl("content://fixture/tree/usb/document/opaque") : QUrl());
                    return files;
                });
            require(!blocked, "a folder of thousands of files does not hold up the start");
            restarted.retryWaiting();
            QEventLoop reading;
            QTimer::singleShot(300, &reading, &QEventLoop::quit);
            reading.exec();
            require(intact(restarted) && restarted.statusFor(movie).value("state") == "queued",
                "nothing starts, or counts as gone, before the folder has been read");
            const QString film = saved().value("id").toString();
            restarted.cancel(film);
            restarted.remove(film);
            require(
                restarted.statusFor(movie).value("state") == "queued", "nor does it go: it may be the finished film");
            slowFolder.release();
            waitUntil([&] { return restarted.statusFor(movie).value("state") == "complete"; },
                "the film published before the restart is found");
            require(restarted.statusFor(movie + "paused").value("state") == "paused", "paused downloads stay paused");
            const auto files = restarted.libraryFiles();
            require(files.size() == 1
                    && files.first().toMap().value("path") == "content://fixture/tree/usb/document/opaque"
                    && saved().value("path").toString() == files.first().toMap().value("path").toString()
                    && saved().value("temporary").toString().isEmpty(),
                "a restart publishes the provider's actual document URI without downloading again");
            waitUntil([&] { return restarted.statusFor(movie + "queued").value("state") == "failed"; },
                "the others have their turn");
            require(!blocked, "and do not read the folder again for it");
        }
        const QString removedItem = hub.scoped(account, "picker-account-removed");
        const qsizetype beforeAccountRemoval = pickers.size();
        downloads.start(removedItem, hub.downloadOptions(removedItem).front().toMap());
        waitUntil(
            [&] { return pickers.size() > beforeAccountRemoval; }, "download picker waits when account is removed");
        const QPointer<ProviderUiContext> removedPicker = pickers.back();
        registry.removeAccount(account);
        // Account removal first awaits best-effort server sign-out.
        waitUntil([&] { return !registry.sourceRunning(account) && (!removedPicker || removedPicker->closed()); },
            "completed account removal retires pending download picker");
        if (removedPicker)
            removedPicker->complete({ { "variantId", "edition" } });
        QEventLoop removedSubmission;
        QTimer::singleShot(500, &removedSubmission, &QEventLoop::quit);
        removedSubmission.exec();
        require(createdSessions == 1, "removed account cannot create a download session from a stale picker");
        require(downloads.statusFor(removedItem).value("state").toString() == "failed",
            "account removal exposes download failure rather than retaining preparation");
    }
    require(authenticated >= resumableRequests + 5, "actual authenticated streaming requests exercised");
    const QString legacy = registry.finishSetup({},
        { { "module", "fixture.test" }, { "account", "legacy" }, { "label", "Legacy" },
            { "configuration", QVariantMap { { "legacy", true }, { "origin", origin } } } });
    waitUntil([&] { return registry.sourceRunning(legacy); }, "legacy download account activates");
    require(!hub.canDownloadInBrowser(hub.scoped(legacy, "movie")), "older source has no browser entry");
    server.close();
    {
        DownloadManager restarted(&hub, root.filePath("ledger"), nullptr, nullptr, DownloadManager::localStorage());
        require(restarted.statusFor(movie).value("state").toString() == "complete",
            "completed download persists across restart without the account");
        waitUntil([&] { return !restarted.offlineItemId(completedId).isEmpty(); }, "restore the finished film's mount");
        const QString offline = restarted.offlineItemId(completedId);
        require(restarted.playbackCopy(movie) == offline, "a conversion plays while its source is away");
        {
            LocalProvider local(
                "spool-downloads", {}, nullptr, restarted.libraryFiles(), root.filePath("offline-state"));
            local.scan();
            hub.addSource(&local);
            const MovieItem item = QCoro::waitFor(hub.fetchItemDetails(offline));
            require(item.title == "Offline movie", "offline metadata preserves remote title without a remote request");
            const auto session = QCoro::waitFor(hub.playback()->resolvePlayback(item, false));
            require(QUrl(session.url).isLocalFile() && hub.playback()->mediaRequestHeaders().isEmpty(),
                "offline playback uses only the local file with no stale account headers");
            const auto markers = QCoro::waitFor(hub.playback()->fetchMediaSegments(offline));
            require(markers.size() == 2 && markers.front().type == "Intro" && markers.front().startTicks == 1000
                    && markers.back().kind() == MediaSegment::Kind::Outro && markers.back().endTicks == 9000000,
                "skip markers survive a restart without the source");
            decodeOffline(session.url);
            QCoro::waitFor(hub.setItemPlaybackPosition(offline, 5000000));
            hub.removeSource("spool-downloads");
        }
        LocalProvider second("spool-downloads", {}, nullptr, restarted.libraryFiles(), root.filePath("offline-state"));
        second.scan();
        const MovieItem details = QCoro::waitFor(second.fetchItemDetails(SourceHub::rawId(offline)));
        require(details.resumeTicks == 5000000, "offline progress survives a local provider restart");

#if !defined(Q_OS_WIN)
        {
            // An older name holds the job's ID and is the key to its progress.
            // A symlinked downloads folder re-pointed at another drive changes
            // the canonical path LocalProvider keys items by, while the stored
            // path still opens. Each launch must follow the current target.
            const QString fileName = QStringLiteral("Film-") + completedId + QStringLiteral(".mp4");
            const QString firstTarget = root.filePath("relinked-a");
            const QString secondTarget = root.filePath("relinked-b");
            const QString link = root.filePath("relinked-downloads");
            const QString relinkedLedger = root.filePath("relinked-ledger");
            require(QDir().mkpath(firstTarget) && QDir().mkpath(secondTarget) && QDir().mkpath(relinkedLedger)
                    && QFile::copy(completedPath, QDir(firstTarget).filePath(fileName))
                    && QFile::copy(completedPath, QDir(secondTarget).filePath(fileName))
                    && QFile::link(firstTarget, link),
                "relinked download fixture writes");
            auto manifest
                = QJsonDocument::fromJson(readFile(QDir(root.filePath("ledger")).filePath("downloads.json"))).object();
            QJsonArray rows;
            for (const QJsonValue& value : manifest.value("jobs").toArray()) {
                auto row = value.toObject();
                if (row.value("id").toString() != completedId)
                    continue;
                row.insert("path", QDir(link).filePath(fileName));
                rows.push_back(row);
            }
            manifest.insert("jobs", rows);
            QFile ledgerFile(QDir(relinkedLedger).filePath("downloads.json"));
            require(ledgerFile.open(QIODevice::WriteOnly | QIODevice::Truncate)
                    && ledgerFile.write(QJsonDocument(manifest).toJson()) > 0,
                "relinked download ledger writes");
            ledgerFile.close();
            const auto playableOffline = [&](DownloadManager& manager) {
                const QString offline = manager.offlineItemId(completedId);
                LocalProvider local(
                    "spool-downloads", {}, nullptr, manager.libraryFiles(), root.filePath("relinked-state"));
                local.scan();
                try {
                    return QCoro::waitFor(local.fetchItemDetails(SourceHub::rawId(offline))).title == "Offline movie";
                } catch (const std::exception&) {
                    return false;
                }
            };
            {
                DownloadManager first(&hub, relinkedLedger, nullptr, nullptr, DownloadManager::Storage::Selectable);
                waitUntil([&] { return !first.offlineItemId(completedId).isEmpty(); }, "check first link target");
                require(playableOffline(first), "offline id resolves through the symlinked folder");
                // Anything the first launch records must not pin its target.
                first.setDestination(QUrl::fromLocalFile(destination));
            }
            require(QFile::remove(link) && QFile::link(secondTarget, link), "download folder link moves");
            DownloadManager second(&hub, relinkedLedger, nullptr, nullptr, DownloadManager::Storage::Selectable);
            waitUntil([&] { return !second.offlineItemId(completedId).isEmpty(); }, "check new link target");
            require(playableOffline(second), "a later launch keys offline media by the folder's current target");
        }
#endif

        removeAndWait(restarted, completedId);
        require(!QFileInfo::exists(completedPath) && restarted.libraryFiles().isEmpty(),
            "remove deletes downloaded media and offline inventory");
    }
    // A download folder that is only unmounted: the finished file must not become
    // something "Clear finished" throws away.
    {
        const QString ledger = root.filePath("unmounted-ledger");
        require(QDir().mkpath(ledger), "unmounted ledger directory exists");
        const QString folder = root.filePath("usb-downloads");
        require(QDir().mkpath(folder), "usb download folder exists");
        const QString file = folder + QStringLiteral("/kept.mkv");
        {
            QFile out(file);
            require(out.open(QIODevice::WriteOnly) && out.write(media) == media.size(), "finished download file");
        }
        const QString detached = root.filePath("unmounted");
        require(QDir().rename(folder, detached), "disconnect the download drive");
        const QJsonObject job { { "id", QUuid::createUuid().toString(QUuid::WithoutBraces) },
            { "itemId", "unmounted-item" }, { "title", "Kept" }, { "destination", folder }, { "path", file },
            { "state", "complete" }, { "received", QString::number(media.size()) },
            { "total", QString::number(media.size()) } };
        const QByteArray ledgerBytes = QJsonDocument(
            QJsonObject { { QStringLiteral("version"), 2 }, { QStringLiteral("destination"), folder },
                { QStringLiteral("jobs"),
                    QJsonArray { job } } }).toJson();
        QFile list(QDir(ledger).filePath("downloads.json"));
        require(list.open(QIODevice::WriteOnly) && list.write(ledgerBytes) > 0, "unmounted download ledger");
        list.close();
        int refreshes = 0;
        DownloadManager unmounted(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable);
        require(unmounted.jobs().size() == 1, "the unmounted download is listed");
        const auto id = job.value("id").toString();
        // The initial file check schedules a library refresh after it marks the drive unavailable.
        QObject::connect(&unmounted, &DownloadManager::libraryChanged, [&] { ++refreshes; });
        waitUntil([&] { return refreshes > 0; }, "the library drops the disconnected file");
        const auto before = unmounted.jobs().first().toMap();
        require(before.value("state") == "complete" && before.value("error").toString().contains("Drive not connected")
                && unmounted.offlineItemId(id).isEmpty(),
            "an unavailable download is still complete");
        require(unmounted.libraryFiles().isEmpty(), "unavailable files stay out of the offline library");
        unmounted.retry(id);
        unmounted.clearFinished();
        require(unmounted.jobs().size() == 1 && unmounted.jobs().first().toMap() == before,
            "retry and clear leave an unavailable download alone");
        unmounted.remove(id);
        waitUntil([&] { return !unmounted.problem().isEmpty(); }, "the drive answers");
        require(unmounted.jobs().size() == 1 && unmounted.problem().contains("Could not remove"),
            "Delete keeps a film on an absent drive in the list");
        require(QDir().rename(detached, folder), "reconnect the download drive");
        refreshes = 0;
        unmounted.open();
        waitUntil([&] { return !unmounted.offlineItemId(id).isEmpty(); },
            "opening downloads makes a reconnected file playable without restarting");
        require(unmounted.jobs().first().toMap().value("error").toString().isEmpty(),
            "the playable download no longer shows a drive error");
        waitUntil([&] { return refreshes > 0; }, "the reconnected file returns to the library");
        require(refreshes == 1, "opening downloads refreshes the library only once");
        unmounted.clearFinished();
        require(unmounted.jobs().size() == 1 && unmounted.libraryFiles().size() == 1 && QFileInfo::exists(file),
            "clearing finished downloads keeps a file whose folder was only unmounted");

        QFile sidecar(file + QStringLiteral(".spool.json"));
        require(sidecar.open(QIODevice::WriteOnly), "create download metadata");
        sidecar.close();
        require(QDir().rename(folder, detached), "disconnect before opening Downloads");
        DownloadManager openList(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable);
        openList.open();
        waitUntil([&] { return openList.libraryFiles().isEmpty(); }, "the drive is missing when Downloads opens");
        require(QDir().rename(detached, folder), "reconnect while Downloads stays open");
        // A second list tests the answer to an already open question.
        const auto separate = root.filePath("missing-entry");
        require(QDir().mkpath(separate), "second ledger folder");
        QFile copy(QDir(separate).filePath("downloads.json"));
        require(copy.open(QIODevice::WriteOnly) && copy.write(ledgerBytes) > 0, "copy the absent drive row");
        copy.close();
        require(QDir().rename(folder, detached), "disconnect before asking to remove from the list");
        {
            DownloadManager entry(&hub, separate, nullptr, nullptr, DownloadManager::Storage::Selectable);
            waitUntil([&] { return entry.jobs().first().toMap().value("missing") == "drive"; },
                "confirm only removal from the list");
            require(QDir().rename(detached, folder), "the drive returns before the answer");
            entry.remove(id, true);
            require(entry.jobs().isEmpty() && readFile(file) == media && sidecar.exists(),
                "removing the entry leaves a reconnected film and metadata alone");
        }
        DownloadManager reopened(&hub, separate, nullptr, nullptr, DownloadManager::Storage::Selectable);
        require(reopened.jobs().isEmpty(), "removal from the list survives restart");
        // A drive pulled without ejecting often comes back read-only.
        QFile::setPermissions(folder, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
        if (!QFileInfo(folder).isWritable()) {
            openList.remove(id);
            waitUntil([&] { return !openList.problem().isEmpty(); }, "the drive answers");
            require(openList.jobs().size() == 1 && QFileInfo::exists(file) && !openList.problem().isEmpty(),
                "Remove keeps and reports a file that a read-only drive would not delete");
        }
        QFile::setPermissions(folder, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        openList.remove(id);
        waitUntil([&] { return openList.jobs().isEmpty(); }, "the drive answers");
        require(openList.jobs().isEmpty() && !QFileInfo::exists(file) && !sidecar.exists(),
            "Remove deletes the file and metadata from a drive reconnected while Downloads was open");
    }
    {
        const QString ledger = root.filePath("lost-parts");
        const QString folder = root.filePath("missing-drive");
        const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QString other = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const auto row = [&](const QString& key, const QString& state) {
            return QJsonObject { { "id", key }, { "itemId", key }, { "destination", folder },
                { "path", folder + "/" + key }, { "temporary", folder + "/" + key + ".part" }, { "state", state },
                { "received", "5" } };
        };
        require(QDir().mkpath(ledger), "lost parts ledger");
        QFile list(QDir(ledger).filePath("downloads.json"));
        require(list.open(QIODevice::WriteOnly)
                && list.write(QJsonDocument(QJsonObject { { "version", 2 },
                                                { "jobs", QJsonArray { row(id, "failed"), row(other, "cancelled") } } })
                           .toJson())
                    > 0,
            "write missing drive parts");
        list.close();
        DownloadManager lost(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable);
        waitUntil(
            [&] {
                return lost.statusFor(id).value("missing") == "drive"
                    && lost.statusFor(other).value("missing") == "drive";
            },
            "both parts answer");
        require(lost.jobs().size() == 2 && lost.jobs().first().toMap().value("missing") == "drive"
                && lost.jobs().last().toMap().value("missing") == "drive",
            "failed and cancelled parts on a lost drive offer removal from the list");
        lost.clearFinished();
        require(lost.jobs().size() == 2, "without confirmation a missing drive keeps its rows");
        require(QDir().mkpath(folder), "the drive returns during confirmation");
        for (const auto& key : { id, other }) {
            QFile part(folder + "/" + key + ".part");
            require(part.open(QIODevice::WriteOnly) && part.write("saved") == 5, "the part is back");
        }
        lost.clearFinished({ id, other });
        require(lost.jobs().isEmpty() && readFile(folder + "/" + id + ".part") == "saved"
                && readFile(folder + "/" + other + ".part") == "saved",
            "confirmed list removal never deletes a reconnected part");
    }
    {
        const auto ledger = root.filePath("missing-document");
        require(QDir().mkpath(ledger), "missing document ledger directory");
        const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QJsonObject job { { "id", id }, { "itemId", "missing" }, { "path", "content://fixture/gone" },
            { "state", "complete" } };
        QFile list(QDir(ledger).filePath("downloads.json"));
        require(list.open(QIODevice::WriteOnly)
                && list.write(QJsonDocument(QJsonObject { { "version", 2 }, { "jobs", QJsonArray { job } } }).toJson())
                    > 0,
            "missing document ledger");
        list.close();
        DownloadManager missing(&hub, ledger, nullptr, nullptr, DownloadManager::Storage::Selectable);
        require(missing.jobs().size() == 1, "the missing document can be managed");
        missing.remove(id);
        waitUntil([&] { return !missing.problem().isEmpty(); }, "the drive answers");
        require(missing.jobs().size() == 1 && missing.statusFor("missing").value("state") == "complete"
                && missing.problem().contains("Could not remove"),
            "an inaccessible Android document stays listed when deletion fails");
        missing.remove(id, true);
        require(missing.jobs().isEmpty() && missing.problem().isEmpty(),
            "an inaccessible document can be removed from the list after confirmation");
    }
    return 0;
}
