#include "providers/local/LocalProvider.h"
#include "LocalLibraryFixture.h"
#include "TestWait.h"
#include "app/LocalThumbnail.h"
#include "cache/DatabaseManager.h"
#include "common/DriveTask.h"
#include "provider/Catalog.h"
#include "provider/PlaybackSource.h"
#include "provider/Provider.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderUiContext.h"
#include "provider/SearchSource.h"
#include "provider/UserItemStateSink.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoroTask>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSemaphore>
#include <QSet>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
#include <sys/resource.h>
#endif
#include <algorithm>
#include <atomic>
#include <clocale>
#include <cstdio>
#include <iostream>
#include <stdexcept>

namespace {

using SpoolTests::require;

bool hasTitle(const std::vector<Spool::MovieItem>& items, const QString& title)
{
    for (const auto& item : items) {
        if (item.title == title)
            return true;
    }
    return false;
}

template <typename Predicate> void waitUntil(Predicate predicate, const char *message)
{
    // Only bounds a hang: file-system watcher notices arrive late on loaded
    // macOS and Windows runners.
    QElapsedTimer timeout;
    timeout.start();
    SpoolTests::waitForCondition(predicate, 30000);
    if (!predicate())
        std::cerr << "waited " << timeout.elapsed() << " ms\n";
    require(predicate(), message);
}

void writeMedia(const QString& path, const QByteArray& bytes = "fixture")
{
    QFile file(path);
    require(file.open(QIODevice::WriteOnly), "media fixture opens");
    require(file.write(bytes) == bytes.size(), "media fixture writes");
}

QJsonObject storedStates(const QString& root)
{
    QJsonObject states;
    for (const QString& name : QDir(root).entryList({ "*.json" }, QDir::Files)) {
        QFile file(QDir(root).filePath(name));
        if (file.open(QIODevice::ReadOnly))
            states.insert(QFileInfo(name).completeBaseName(), QJsonDocument::fromJson(file.readAll()).object());
    }
    return states;
}

void downloadedLibrary()
{
    using namespace Spool;
    QTemporaryDir fixture;
    QVariantList files;
    for (int i : { 3, 1, 2, 4, 5 }) {
        const QString id = QString::number(i);
        const QString path = fixture.filePath(id + ".mp4");
        writeMedia(path);
        QVariantMap meta { { "type", i < 4 ? "Episode" : "Audio" }, { "title", QString::number(6 - i) },
            { "seriesId", "account:show" }, { "seriesName", "Rain" }, { "seasonNumber", i == 3 ? 2 : 1 },
            { "episodeNumber", i }, { "album", "Sun" }, { "artist", "Cloud" }, { "albumId", "account:album" } };
        if (i == 4)
            meta.insert("resumeTicks", "900000000");
        if (i >= 4)
            meta.insert("runtimeTicks", "2000000000");
        files.append(QVariantMap { { "path", path }, { "modified", QFileInfo(path).lastModified() },
            { "downloadId", id }, { "metadata", meta } });
    }
    LocalProvider local("downloads", {}, nullptr, files, fixture.filePath("state"));
    const auto library = BrowseDescriptor::library("local", "movies");
    auto roots = [&] { return QCoro::waitFor(local.fetchBrowsePage(library, 0, 30, {}, std::nullopt)).items; };
    const auto entries = roots();
    require(entries.size() == 2 && entries.front().itemType == "Series" && entries.back().itemType == "MusicAlbum",
        "first browse groups downloaded series and albums");
    const auto show = entries.front().id;
    auto seasons = QCoro::waitFor(local.fetchSeasons(show));
    require(seasons.size() == 2 && seasons.front().seasonNumber == 1, "only saved seasons in order");
    auto episodes = QCoro::waitFor(local.fetchEpisodes(show, seasons.front().id));
    require(episodes.size() == 2 && episodes.front().id == "1", "episodes in numeric order");
    require(QCoro::waitFor(local.playback()->fetchSeriesEpisodes(show)).size() == 3, "series queue");
    QCoro::waitFor(local.setItemPlayed("1", true, 0));
    auto next = QCoro::waitFor(local.fetchNextUpEpisodes());
    require(next.size() == 1 && next.front().id == "2", "next downloaded episode");
    auto tracks = QCoro::waitFor(
        local.fetchBrowsePage(BrowseDescriptor::folderChildren(entries.back().id), 0, 30, {}, std::nullopt))
                      .items;
    require(tracks.size() == 2 && tracks.front().id == "4" && tracks.front().albumArtist == "Cloud", "album order");
    QCoro::waitFor(local.setItemPlaybackPosition("5", 900000000));
    require(!tracks.front().resumeTicks && !QCoro::waitFor(local.fetchItemDetails("5")).resumeTicks
            && QCoro::waitFor(local.fetchResumeItems()).empty(),
        "downloaded songs ignore imported and new positions");
    files.append(QVariantMap { { "path", fixture.filePath("podcast.mp3") }, { "downloadId", "podcast" },
        { "modified", QFileInfo(fixture.filePath("podcast.mp3")).lastModified() },
        { "metadata",
            QVariantMap { { "type", "Audio" }, { "title", "Podcast" }, { "runtimeTicks", "108000000000" },
                { "resumeTicks", "60000000000" } } } });
    writeMedia(fixture.filePath("podcast.mp3"));
    LocalProvider spoken("downloads", {}, nullptr, files.mid(files.size() - 1), fixture.filePath("spoken"));
    spoken.scan();
    require(QCoro::waitFor(spoken.fetchItemDetails("podcast")).resumeTicks == 60'000'000'000,
        "a downloaded podcast brings its place");
    QCoro::waitFor(spoken.setItemPlaybackPosition("podcast", 900000000));
    require(QCoro::waitFor(spoken.fetchItemDetails("podcast")).resumeTicks == 900000000, "and keeps a new one");
    files.removeLast();
    const auto seasonPage = QCoro::waitFor(
        local.fetchBrowsePage(BrowseDescriptor::seasonEpisodes(show, seasons.front().id), 1, 1, {}, std::nullopt));
    require(seasonPage.items.size() == 1 && seasonPage.items.front().id == "2", "season page uses episode order");
    QCoro::waitFor(local.setItemPlaybackPosition("2", 1000));
    require(QCoro::waitFor(local.fetchNextUpEpisodes()).empty(), "resume takes priority over next up");
    require(QThreadPool::globalInstance()->waitForDone(10000), "local viewing dates reach disk");
    {
        LocalProvider reopened("downloads", {}, nullptr, files, fixture.filePath("state"));
        const auto again = QCoro::waitFor(reopened.fetchEpisodes(show, seasons.front().id));
        require(again.size() == 2 && QDateTime::fromString(again.front().datePlayed, Qt::ISODateWithMs).isValid()
                && QDateTime::fromString(again.back().datePlayed, Qt::ISODateWithMs).isValid(),
            "both a completed local file and a saved position retain their viewing dates");
        require(again.size() == 2 && again.front().played && again.back().resumeTicks == 1000,
            "restored hierarchy retains watched and resume state");
    }
    auto other = files.front().toMap();
    auto meta = other.value("metadata").toMap();
    meta.insert("seriesId", "another:show");
    other.insert("metadata", meta);
    other.insert("path", "content://fixture/other");
    other.insert("downloadId", "other");
    local.setDownloadedFiles(files + QVariantList { other });
    local.scan();
    require(roots().size() == 3 && QCoro::waitFor(local.fetchEpisodes(show)).size() == 3,
        "identically titled series from two sources stay separate");
    local.setDownloadedFiles(files.mid(3));
    local.scan();
    require(roots().size() == 1 && QCoro::waitFor(local.fetchSeasons(show)).empty(), "last episode removes series");
}

void searchWords()
{
    using namespace Spool;
    QTemporaryDir fixture;
    QVariantList files;
    const auto add = [&](const char *id, QVariantMap meta) {
        const QString path = fixture.filePath(QString::fromLatin1(id) + ".mp4");
        writeMedia(path);
        files.append(QVariantMap { { "path", path }, { "modified", QFileInfo(path).lastModified() },
            { "downloadId", id }, { "metadata", meta } });
    };
    add("spider", { { "type", "Movie" }, { "title", QString::fromUtf8("Spider-Man: Far from Home") } });
    add("ocean", { { "type", "Movie" }, { "title", QString::fromUtf8("Ocean’s Eleven") } });
    add("swat", { { "type", "Movie" }, { "title", "S.W.A.T." } });
    add("amelie", { { "type", "Movie" }, { "title", QString::fromUtf8("Le Fabuleux Destin d'Amélie Poulain") } });
    add("one",
        { { "type", "Episode" }, { "title", "Season of the Witch" }, { "seriesName", "Rain" }, { "seriesId", "a:rain" },
            { "seasonNumber", 1 }, { "episodeNumber", 1 } });
    LocalProvider local("downloads", {}, nullptr, files, fixture.filePath("state"));
    local.scan();
    const auto finds = [&](const char *text) {
        QStringList ids;
        for (const auto& item : QCoro::waitFor(local.searchItems(QString::fromUtf8(text))))
            ids += item.itemType == "Movie" || item.itemType == "Episode" ? item.id : item.itemType;
        return ids;
    };
    for (const char *text : { "home spider", "spiderman", "spider-man far", "Spider Man", "far  HOME" })
        require(finds(text) == QStringList { "spider" }, "words are found in any order, however they are joined");
    require(finds("oceans eleven") == QStringList { "ocean" } && finds("Ocean's") == QStringList { "ocean" }
            && finds("swat") == QStringList { "swat" } && finds("S.W.A.T") == QStringList { "swat" }
            && finds("poulain amelie") == QStringList { "amelie" },
        "punctuation and accents make no difference");
    require(finds("home eleven").isEmpty(), "every word has to be there");
    require(finds("season") == QStringList { "one" } && finds("rain") == QStringList { "Series" },
        "a bare season row is no answer");
}

void downloadedOrder()
{
    using namespace Spool;
    QTemporaryDir fixture;
    QVariantList files;
    const auto add = [&](const QString& id, QVariantMap meta) {
        const QString path = fixture.filePath(id + ".mp4");
        writeMedia(path);
        meta.insert("seriesName", "Rain");
        meta.insert("seriesId", "account:show");
        files.append(QVariantMap { { "path", path }, { "modified", QFileInfo(path).lastModified() },
            { "downloadId", id }, { "metadata", meta } });
    };
    add("extra", { { "type", "Episode" }, { "title", "Extra" }, { "episodeNumber", 8 } });
    add("special", { { "type", "Episode" }, { "title", "Special" }, { "seasonNumber", 0 }, { "episodeNumber", 1 } });
    add("one", { { "type", "Episode" }, { "title", "One" }, { "seasonNumber", 1 }, { "episodeNumber", 1 } });
    // A gap: the second and third seasons are not here.
    add("four", { { "type", "Episode" }, { "title", "Four" }, { "seasonNumber", 4 }, { "episodeNumber", 7 } });
    for (const auto& [id, title] : { std::pair("a", "Cedar"), std::pair("b", "Birch"), std::pair("c", "Aspen") })
        add(id, { { "type", "Audio" }, { "title", title }, { "album", "Trees" }, { "albumId", "account:album" } });
    LocalProvider local("downloads", {}, nullptr, files, fixture.filePath("state"));
    local.scan();
    const auto ids = [](const std::vector<MovieItem>& items) {
        QStringList result;
        for (const auto& item : items)
            result.append(item.id);
        return result;
    };
    const auto browse = [&](const BrowseDescriptor& descriptor, const QVariantMap& options = {}) {
        return QCoro::waitFor(local.fetchBrowsePage(descriptor, 0, 30, options, std::nullopt)).items;
    };
    const auto library = BrowseDescriptor::library("local", "movies");
    const auto roots = browse(library);
    require(roots.size() == 2, "one series and one album");
    const QString show = roots.front().id;
    require(ids(QCoro::waitFor(local.fetchEpisodes(show))) == QStringList { "one", "four", "extra", "special" },
        "specials play after the seasons");
    require(ids(QCoro::waitFor(local.fetchNextUpEpisodes())) == QStringList { "one" }, "a series starts at its first");
    require(ids(browse(BrowseDescriptor::folderChildren(roots.back().id))) == QStringList { "c", "b", "a" },
        "songs without a number are in order of title");
    const auto videos = browse(library, { { "includeItemTypes", QStringList { "Video" } } });
    require(videos.size() == 1 && videos.front().id == show, "an album is not a video");
    for (const auto& item : QCoro::waitFor(local.fetchSearchSuggestions()))
        require(item.itemType != "Season", "a season without its series says nothing");
    const auto watched = [&] { return QCoro::waitFor(local.fetchItemDetails(show)).played; };
    QCoro::waitFor(local.setItemPlayed(show, true, 0));
    require(QCoro::waitFor(local.fetchItemDetails("four")).played && watched()
            && QCoro::waitFor(local.fetchNextUpEpisodes()).empty(),
        "a series marked watched marks its episodes");
    QCoro::waitFor(local.setItemPlayed("one", false, 0));
    require(!watched(), "a series with an unwatched episode is not watched");
    QCoro::waitFor(local.setItemPlayed("one", true, 0));
    require(watched(), "a series is watched with its last episode");
}

void homeDoesNotWaitForFolders()
{
    using namespace Spool;
    QTemporaryDir media;
    writeMedia(media.filePath("film.mkv"));
    LocalProvider local("folders", { media.path() }, nullptr, {}, media.filePath("state"));
    auto resume = local.fetchResumeItems();
    auto next = local.fetchNextUpEpisodes();
    auto latest = local.fetchLatestItems();
    require(resume.isReady() && next.isReady() && latest.isReady(), "a slow folder does not hold up Home");
}

void savesWithoutAnEventLoop()
{
    using namespace Spool;
    QTemporaryDir fixture;
    const auto state = fixture.filePath("state");
    for (int i = 0; i < 32; ++i)
        writeMedia(fixture.filePath(QString::number(i) + ".mp4"));
    LocalProvider local("saving", { fixture.path() }, nullptr, {}, state);
    local.scan();
    const auto items = QCoro::waitFor(local.fetchLatestItems({}, 32));
    require(items.size() == 32, "all local files are present");
    for (const auto& item : items)
        QCoro::waitFor(local.setItemPlayed(item.id, true));
    auto *pool = QThreadPool::globalInstance();
    require(pool->waitForDone(10000) && storedStates(state).size() == 32,
        "changes reach disk without a timer, a return to the event loop or shutdown");

    const auto removed = fixture.filePath("removed");
    auto retiring
        = std::make_unique<LocalProvider>("removed", QStringList { fixture.path() }, nullptr, QVariantList {}, removed);
    retiring->scan();
    const auto previous = pool->maxThreadCount();
    pool->setMaxThreadCount(1);
    QSemaphore entered;
    QSemaphore release;
    QSemaphore timedOut;
    pool->start([&] {
        entered.release();
        if (!release.tryAcquire(1, 10000))
            timedOut.release();
    });
    require(entered.tryAcquire(1, 10000), "the disk worker is busy");
    const auto id = items.front().id;
    QCoro::waitFor(local.setItemPlaybackPosition(id, 123));
    QCoro::waitFor(local.setItemPlaybackPosition(id, 456));
    local.shutdown();
    QCoro::waitFor(retiring->setItemPlayed(id, true));
    retiring.reset();
    require(QDir(removed).removeRecursively(), "account removal clears its progress");
    require(!timedOut.available() && !storedStates(state).value(id).toObject().contains("resumeTicks"),
        "shutdown leaves pending writes to the worker");
    release.release();
    require(pool->waitForDone(10000), "the worker finishes without a running event loop");
    pool->setMaxThreadCount(previous);
    require(!QDir(removed).exists(), "a queued write cannot recreate a removed account's progress");
    require(storedStates(state).value(id).toObject().value("resumeTicks") == "456",
        "even the final change is saved in order");
}

// A paused film reports the same position again and again.
void unchangedPositionIsNotWritten()
{
    using namespace Spool;
    QTemporaryDir fixture;
    const auto state = fixture.filePath("state");
    writeMedia(fixture.filePath("film.mp4"));
    LocalProvider local("paused", { fixture.path() }, nullptr, {}, state);
    local.scan();
    const auto id = QCoro::waitFor(local.fetchLatestItems({}, 1)).front().id;
    auto *pool = QThreadPool::globalInstance();
    QCoro::waitFor(local.setItemPlaybackPosition(id, 5));
    require(pool->waitForDone(10000) && storedStates(state).size() == 1, "the position is saved");
    require(QFile::remove(QDir(state).filePath(id + ".json")), "the witness is cleared");
    QCoro::waitFor(local.setItemPlaybackPosition(id, 5));
    require(pool->waitForDone(10000) && storedStates(state).isEmpty(), "an unchanged position costs no write");
}

void clearDownloadedProgressBeforeFirstPlay(bool favorite)
{
    using namespace Spool;
    QTemporaryDir fixture;
    const auto path = fixture.filePath("film.mp4");
    writeMedia(path);
    const auto state = fixture.filePath("state");
    const QVariantMap metadata { { "title", "Film" }, { "resumeTicks", "600000000" } };
    const QVariantList files { QVariantMap { { "path", path }, { "downloadId", "film" },
        { "modified", QFileInfo(path).lastModified() }, { "metadata", metadata } } };
    {
        LocalProvider first("spool-downloads", {}, nullptr, files, state);
        first.scan();
        const auto rows = QCoro::waitFor(first.fetchResumeItems());
        require(rows.size() == 1, "the download inherits its original position");
        QCoro::waitFor(first.setItemPlaybackPosition(rows.front().id, rows.front().resumeTicks));
        require(QThreadPool::globalInstance()->waitForDone(10000) && storedStates(state).isEmpty(),
            "an unchanged imported position costs no write");
        if (favorite)
            QCoro::waitFor(first.setItemFavorite(rows.front().id, true));
        else
            QCoro::waitFor(first.setItemPlaybackPosition(rows.front().id, 0));
    }
    if (favorite) {
        LocalProvider reopened("spool-downloads", {}, nullptr, files, state);
        reopened.scan();
        const auto rows = QCoro::waitFor(reopened.fetchResumeItems());
        require(rows.size() == 1 && rows.front().favorite, "a sparse local edit keeps the imported position");
        QCoro::waitFor(reopened.setItemPlaybackPosition(rows.front().id, 0));
    }
    require(QThreadPool::globalInstance()->waitForDone(10000), "local saves settle");
    LocalProvider next("spool-downloads", {}, nullptr, files, state);
    next.scan();
    require(QCoro::waitFor(next.fetchResumeItems()).empty(), "cleared download progress stays cleared");
}

void persistentFoldersAndBrowsing()
{
    using namespace Spool;
    QTemporaryDir fixture;
    const QString media = fixture.filePath("media");
    const QString state = fixture.filePath("state");
    require(QDir().mkpath(media + "/nested"), "nested library exists");
    for (const QString& file : { QString("1 intro.mp4"), QString("Alpha.mp4"), QString("Alpine.mp4"),
             QString("Bravo.flac"), QString("nested/Delta.mkv"), QString("Zulu.mp4"), QString::fromUtf8("Éclair.mp4") })
        writeMedia(QDir(media).filePath(file));
    const auto library = BrowseDescriptor::library("local", "movies");
    QString alphaId;
    QString videoId;
    {
        LocalProvider local("durable-folders", { media }, nullptr, {}, state);
        local.scan();
        require(
            local.capabilities().testFlag(Provider::PlaybackReporting), "folders report playback with durable state");
        const auto all = QCoro::waitFor(local.fetchBrowsePage(library, 0, 30, {}, std::nullopt));
        require(all.totalRecordCount == 7 && all.items.size() == 7, "nested video and audio are indexed");
        require(all.items[0].title == "1 intro" && all.items[1].title == "Alpha"
                && all.items[5].title == QString::fromUtf8("Éclair"),
            "title order matches alphabet buckets and folds accents");
        alphaId = all.items[1].id;
        videoId = all.items[2].id;
        QCoro::waitFor(local.setItemFavorite(alphaId, true));
        QCoro::waitFor(local.setItemPlayed(alphaId, true));
        const auto session = QCoro::waitFor(local.playback()->resolvePlayback(all.items[2], false));
        QCoro::waitFor(local.playback()->reportPlaybackProgress(session, 76543210, false, 1.0, 0, false));
        require(QCoro::waitFor(local.fetchLibraries())[0].name == "media",
            "a folder with a state store retains its folder name");
        require(QThreadPool::globalInstance()->waitForDone(10000) && storedStates(state).size() == 2,
            "both edited items reach disk on the worker before closing");
        const auto options = QCoro::waitFor(local.fetchLibraryFilterOptions("local"));
        const auto supported = options.value("supported").toStringList();
        require(supported.contains("filters:IsUnplayed") && supported.contains("filters:IsFavorite")
                && supported.contains("includeItemTypes:Movie") && supported.contains("includeItemTypes:Audio"),
            "options advertise watched, favorites and both supported media types");
        const auto types = options.value("itemTypes").toList();
        require(types.size() == 2 && types[0].toMap().value("label") == "Video"
                && types[1].toMap().value("value") == "Audio",
            "media type choices use readable labels and query values");
        require(
            QCoro::waitFor(local.fetchLibraryFilterOptions("missing")).isEmpty(), "unknown libraries have no options");
        const auto browse = [&](QVariantMap query, int start = 0, int limit = 30, std::optional<QString> cursor = {}) {
            return QCoro::waitFor(local.fetchBrowsePage(library, start, limit, query, cursor));
        };
        const auto audio = browse({ { "includeItemTypes", QStringList { "Audio" } } });
        require(audio.totalRecordCount == 1 && audio.items[0].id == all.items[3].id,
            "audio filtering uses filtered totals");
        require(browse({ { "includeItemTypes", QVariantList { "Movie" } } }).totalRecordCount == 6,
            "video filtering accepts QML list values");
        require(browse({ { "filters", QStringList { "IsUnplayed" } } }).totalRecordCount == 6,
            "unwatched excludes played items");
        const auto favorites = browse({ { "filters", QStringList { "IsFavorite", "IsPlayed" } } });
        require(favorites.totalRecordCount == 1 && favorites.items[0].id == alphaId, "status filters intersect");
        require(browse({ { "filters", QStringList { "IsResumable" } } }).items[0].id == videoId,
            "resume filtering matches progress");
        require(browse({ { "filters", QStringList { "IsFavorite" } }, { "includeItemTypes", QStringList { "Audio" } } })
                    .items.empty(),
            "empty intersections have empty pages");
        require(browse({ { "alphabet", "e" } }).items[0].title == QString::fromUtf8("Éclair"),
            "alphabet filtering folds accents");
        const auto reverse = browse({ { "sortOrder", "Descending" } }, 0, 2);
        require(reverse.items[0].title == "Zulu" && reverse.items[1].title == QString::fromUtf8("Éclair")
                && reverse.nextCursor == "2",
            "descending sort precedes pagination");
        const auto continued = browse({ { "sortOrder", "Descending" } }, 0, 2, reverse.nextCursor);
        require(continued.items[0].title == "Delta", "cursor offsets address the sorted population");
        require(browse({}, 100).items.empty() && browse({}, 100).exhausted, "past-end pages are terminal");
        require(browse({ { "sortBy", "PlayCount" }, { "sortOrder", "Descending" } }).items[0].id == alphaId,
            "play count sorting uses persisted user state");
        const auto found = [&](const char *text) {
            QStringList titles;
            for (const auto& item : QCoro::waitFor(local.searchItems(QString::fromUtf8(text))))
                titles += item.title;
            return titles;
        };
        require(found("eclair") == QStringList { QString::fromUtf8("Éclair") }
                && found("ÉCL") == QStringList { QString::fromUtf8("Éclair") } && found("-").isEmpty(),
            "search ignores accents and case, and signs alone find nothing");
        const auto randomQuery = QVariantMap { { "sortBy", "Random" }, { "seed", "one" } };
        const auto randomAll = browse(randomQuery);
        const auto randomPage = browse(randomQuery, 2, 2);
        require(randomPage.items[0].id == randomAll.items[2].id, "random ordering remains stable across pages");
        const auto ids = [](const PagedMovieItems& page) {
            QStringList result;
            for (const auto& item : page.items)
                result += item.id;
            return result;
        };
        const auto next = ids(browse({ { "sortBy", "Random" }, { "seed", "two" } }));
        require(next != ids(randomAll) && QSet<QString>(next.cbegin(), next.cend()).size() == randomAll.items.size(),
            "another visit has another order of the same titles");
        const auto index = QCoro::waitFor(local.fetchBrowseIndex(library, {}));
        const std::vector<BrowseIndexEntry> expected { { "#", 1 }, { "A", 2 }, { "B", 1 }, { "D", 1 }, { "E", 1 },
            { "Z", 1 } };
        require(index == expected, "exact index counts give A-Z offsets over the sorted records");
        int offset = 0;
        for (const auto& entry : index) {
            const auto jumped = browse({}, offset, entry.count);
            require(static_cast<int>(jumped.items.size()) == entry.count, "letter count addresses a complete bucket");
            offset += entry.count;
        }
        require(QCoro::waitFor(local.fetchBrowseIndex(library, { { "filters", QStringList { "IsFavorite" } } }))
                == std::vector<BrowseIndexEntry> { { "A", 1 } },
            "index uses the filtered population");
        require(QCoro::waitFor(local.fetchBrowseIndex(BrowseDescriptor::person("none"), {})).empty(),
            "unsupported indexes are empty");
    }
    require(storedStates(state).size() == 2, "the last edits survive closing");
    {
        LocalProvider reloaded("durable-folders", { media }, nullptr, {}, state);
        reloaded.scan();
        const auto alpha = QCoro::waitFor(reloaded.fetchItemDetails(alphaId));
        const auto video = QCoro::waitFor(reloaded.fetchItemDetails(videoId));
        require(alpha.played && alpha.favorite && alpha.playCount == 1 && alpha.resumeTicks == 0,
            "folder watched, favorite and play count survive restart");
        require(video.resumeTicks == 76543210 && !video.played, "folder progress survives restart");
        require(QCoro::waitFor(reloaded.playback()->resolvePlayback(video, false)).startTimeTicks == video.resumeTicks,
            "reloaded playback resumes at durable position");
    }
    {
        LocalProvider defaultStore("default-store", { media });
        defaultStore.scan();
        QCoro::waitFor(defaultStore.setItemPlaybackPosition(videoId, 12345));
    }
    {
        LocalProvider defaultStore("default-store", { media });
        defaultStore.scan();
        require(QCoro::waitFor(defaultStore.fetchItemDetails(videoId)).resumeTicks == 12345,
            "folder accounts persist even without an explicit state path");
        LocalProvider otherAccount("separate-store", { media });
        otherAccount.scan();
        require(QCoro::waitFor(otherAccount.fetchItemDetails(videoId)).resumeTicks == 0,
            "default state paths isolate different accounts over the same folders");
    }
}

// Each item's saved file, as an earlier, a later and a damaged one.
void savedItemFiles()
{
    using namespace Spool;
    QTemporaryDir fixture;
    const QString media = fixture.filePath("media");
    const QString state = fixture.filePath("state");
    require(QDir().mkpath(media), "media folder exists");
    writeMedia(media + "/Alpha.mp4");
    QString id;
    // Loads the saved position, then plays on to the next one and saves it.
    const auto play = [&](qint64 next) {
        LocalProvider local("saved-items", { media }, nullptr, {}, state);
        local.scan();
        id = QCoro::waitFor(local.searchItems("Alpha"))[0].id;
        const qint64 loaded = QCoro::waitFor(local.fetchItemDetails(id)).resumeTicks;
        QCoro::waitFor(local.setItemPlaybackPosition(id, next));
        local.shutdown();
        require(QThreadPool::globalInstance()->waitForDone(10000), "the worker saves the new position");
        return loaded;
    };
    play(100);
    const QString path = QDir(state).filePath(id + ".json");
    const auto saved = [&] { return storedStates(state).value(id).toObject(); };
    const auto write = [&](const QByteArray& bytes) {
        QFile file(path);
        require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "saved item sample writes");
    };
    require(saved().value("version") == 1 && saved().value("resumeTicks") == "100", "saved items carry a version");

    QFile sample(SpoolTests::fixturePath("tests/fixtures/state/local-item-1.json"));
    require(sample.open(QIODevice::ReadOnly), "the dated local item sample opens");
    write(sample.readAll());
    require(play(600000000) == 600000000 && saved().value("datePlayed") == "2026-10-01T11:00:00.000Z",
        "a repeated position keeps the original viewing date");

    write(R"({"resumeTicks":"200","played":false,"favorite":true,"playCount":3,"fromLater":"kept"})");
    require(play(300) == 200, "an item saved before versions loads");
    require(saved().value("resumeTicks") == "300" && saved().value("version") == 1 && saved().value("favorite").toBool()
            && saved().value("fromLater") == "kept",
        "saving keeps what this build does not know");

    const QByteArray newer = R"({"version":99,"resumeTicks":{"shape":"unknown"}})";
    write(newer);
    require(play(400) == 0, "an item from a newer version starts empty");
    QFile file(path);
    require(
        file.open(QIODevice::ReadOnly) && file.readAll() == newer, "an item from a newer version is left untouched");
    file.close();

    write("{\"resumeTicks\":");
    require(play(500) == 0 && saved().value("resumeTicks") == "500", "a damaged item starts again");
    require(
        QDir(state).entryList({ id + ".json.unreadable-*" }, QDir::Files).size() == 1, "a damaged item is set aside");
}

void refusedSaves()
{
    using namespace Spool;
    QTemporaryDir fixture;
    const QString media = fixture.filePath("media");
    const QString state = fixture.filePath("state");
    require(QDir().mkpath(media), "media folder exists");
    writeMedia(media + "/Alpha.mp4");
    writeMedia(media + "/Beta.mp4");
    LocalProvider local("refused-saves", { media }, nullptr, {}, state);
    local.scan();
    const QString alpha = QCoro::waitFor(local.searchItems("Alpha"))[0].id;
    const QString beta = QCoro::waitFor(local.searchItems("Beta"))[0].id;
    QCoro::waitFor(local.setItemPlaybackPosition(alpha, 100));
    QCoro::waitFor(local.setItemPlaybackPosition(beta, 100));
    waitUntil([&] { return storedStates(state).size() == 2; }, "both items are saved");

    int errors = 0;
    QObject::connect(&local, &LocalProvider::errorOccurred, &local, [&] { ++errors; });
    const QString path = QDir(state).filePath(alpha + ".json");
    require(QFile::remove(path) && QDir().mkpath(path), "one item cannot be saved");
    QCoro::waitFor(local.setItemPlaybackPosition(alpha, 200));
    waitUntil([&] { return errors > 0; }, "the refused save is reported");
    QFile other(QDir(state).filePath(beta + ".json"));
    require(other.open(QIODevice::WriteOnly) && other.write(R"({"version":1,"resumeTicks":"900"})") > 0,
        "another window saves the other item");
    other.close();
    SpoolTests::turn(1800);
    require(errors == 1, "and said once, not at every try");
    require(QDir().rmdir(path), "it can be saved again");
    waitUntil([&] { return storedStates(state).value(alpha).toObject().value("resumeTicks") == "200"; },
        "what was refused is saved after all");
    local.shutdown();
    require(storedStates(state).value(beta).toObject().value("resumeTicks") == "900",
        "without writing again what was not refused");
}

// Two items change at once and one of them cannot be saved: the other is not
// written a second time over what another window saved since.
void halfRefusedBatch()
{
    using namespace Spool;
    QTemporaryDir fixture;
    const QString media = fixture.filePath("media");
    const QString state = fixture.filePath("state");
    require(QDir().mkpath(media), "media folder exists");
    writeMedia(media + "/Alpha.mp4");
    writeMedia(media + "/Beta.mp4");
    LocalProvider local("half-refused", { media }, nullptr, {}, state);
    local.scan();
    QStringList ids { QCoro::waitFor(local.searchItems("Alpha"))[0].id,
        QCoro::waitFor(local.searchItems("Beta"))[0].id };
    ids.sort();
    const QString refused = QDir(state).filePath(ids[1] + ".json");
    require(QDir().mkpath(refused), "the second item cannot be saved");
    int errors = 0;
    QObject::connect(&local, &LocalProvider::errorOccurred, &local, [&] { ++errors; });
    for (const auto& id : std::as_const(ids))
        QCoro::waitFor(local.setItemFavorite(id, true));
    waitUntil([&] { return errors > 0; }, "the refused save is reported");
    require(storedStates(state).value(ids[0]).toObject().value("favorite").toBool(), "the first item is saved");
    QFile other(QDir(state).filePath(ids[0] + ".json"));
    require(other.open(QIODevice::WriteOnly) && other.write(R"({"version":1,"favorite":false})") > 0,
        "another window takes that favourite back");
    other.close();
    require(QDir().rmdir(refused), "the second item can be saved again");
    waitUntil([&] { return storedStates(state).value(ids[1]).toObject().value("favorite").toBool(); },
        "what was refused is saved after all");
    require(!storedStates(state).value(ids[0]).toObject().value("favorite").toBool(),
        "and what the other window took back stays so");
}

void backgroundBatchesAndWatcher()
{
    using namespace Spool;
    QTemporaryDir fixture;
    const QString media = fixture.filePath("media");
    const QString state = fixture.filePath("state");
    require(QDir().mkpath(media + "/nested"), "live library exists");
    writeMedia(media + "/Alpha.mp4");
    QString id;
    {
        auto local
            = std::make_unique<LocalProvider>("live-folders", QStringList { media }, nullptr, QVariantList {}, state);
        local->scan();
#ifdef Q_OS_WIN
        require(std::ranges::any_of(local->findChildren<QTimer *>(),
                    [](auto *timer) { return timer->isSingleShot() && timer->interval() == 200 && timer->isActive(); }),
            "arming a new watch schedules a walk across the unwatched interval");
#endif
        id = QCoro::waitFor(local->searchItems("Alpha"))[0].id;
        auto *pool = QThreadPool::globalInstance();
        pool->waitForDone();
        const int previousThreads = pool->maxThreadCount();
        pool->setMaxThreadCount(1);
        QSemaphore entered;
        QSemaphore release;
        pool->start([&] {
            entered.release();
            release.acquire();
        });
        require(entered.tryAcquire(1, 5000), "background worker gate starts");
        local->rescan();
        for (int tick = 1; tick <= 100; ++tick)
            QCoro::waitFor(local->setItemPlaybackPosition(id, tick));
        bool windowElapsed = false;
        QTimer::singleShot(700, local.get(), [&] { windowElapsed = true; });
        waitUntil([&] { return windowElapsed; }, "GUI event loop remains responsive while disk workers are blocked");
        require(
            storedStates(state).isEmpty(), "save I/O queues behind worker work instead of running on the GUI thread");
        require(QCoro::waitFor(local->fetchItemDetails(id)).resumeTicks == 100,
            "progress remains immediately visible while I/O is queued");
        release.release();
        pool->setMaxThreadCount(previousThreads);
        waitUntil([&] { return storedStates(state).value(id).toObject().value("resumeTicks").toString() == "100"; },
            "one background batch eventually persists the latest tick");
        require(QDir(state).entryList({ "*.json" }, QDir::Files).size() == 1,
            "one dirty item produces one state file despite one hundred progress ticks");
        waitUntil([&] { return !pool->activeThreadCount(); }, "background scan and batch complete");
        QCoreApplication::processEvents();
        require(QCoro::waitFor(local->fetchItemDetails(id)).resumeTicks == 100,
            "a concurrent rescan cannot overwrite newer progress");
        int changes = 0;
        QObject::connect(local.get(), &Provider::contentChanged, [&] { ++changes; });
        writeMedia(media + "/nested/Bravo.flac");
        waitUntil([&] { return QCoro::waitFor(local->searchItems("Bravo")).size() == 1; },
            "watcher discovers nested file additions");
        require(changes > 0, "live updates emit contentChanged");
        const auto oldTag = QCoro::waitFor(local->fetchItemDetails(id)).posterTag;
        writeMedia(media + "/Alpha.mp4", "changed media bytes");
        waitUntil([&] { return QCoro::waitFor(local->fetchItemDetails(id)).posterTag != oldTag; },
            "file watch refreshes modified media revisions");
        require(QFile::remove(media + "/nested/Bravo.flac"), "live file is removed");
        waitUntil([&] { return QCoro::waitFor(local->searchItems("Bravo")).empty(); }, "watcher removes deleted files");
        require(QDir(media).mkpath("new/deep"), "new subdirectories exist");
        writeMedia(media + "/new/deep/Charlie.mkv");
        waitUntil([&] { return QCoro::waitFor(local->searchItems("Charlie")).size() == 1; },
            "watcher discovers new subdirectories");
        writeMedia(media + "/new/deep/Delta.mp4");
        waitUntil([&] { return QCoro::waitFor(local->searchItems("Delta")).size() == 1; },
            "newly discovered subdirectories are watched");
        require(QDir().rename(media, fixture.filePath("away")), "library root can temporarily disappear");
        waitUntil([&] { return QCoro::waitFor(local->searchItems("Alpha")).empty(); },
            "watcher removes files when the root disappears");
        require(QDir().rename(fixture.filePath("away"), media), "library root returns");
        waitUntil([&] { return QCoro::waitFor(local->searchItems("Alpha")).size() == 1; },
            "watcher detects a root returning through its parent");
        require(QCoro::waitFor(local->fetchItemDetails(id)).resumeTicks == 100,
            "temporarily missing media retains its user state");
        const int before = changes;
        local->rescan();
        waitUntil([&] { return changes > before; }, "explicit rescan completes asynchronously and announces content");
        // Non-media churn wakes the watcher, but an unchanged library must not
        // make the app reload every account's libraries and home rows.
        const int quiet = changes;
        writeMedia(media + "/notes.txt", "not media");
        writeMedia(fixture.filePath("sibling.txt"), "unrelated");
        bool quietElapsed = false;
        QTimer::singleShot(1500, local.get(), [&] { quietElapsed = true; });
        waitUntil([&] { return quietElapsed; }, "watch-driven rescans of non-media churn settle");
        require(changes == quiet, "watch-driven rescans announce only real library changes");
        writeMedia(media + "/Echo.mkv");
        waitUntil([&] { return changes > quiet; }, "a real media addition is still announced");
        pool->waitForDone();
        pool->setMaxThreadCount(1);
        pool->start([&] {
            entered.release();
            release.acquire();
        });
        require(entered.tryAcquire(1, 5000), "final save gate starts");
        QCoro::waitFor(local->setItemPlaybackPosition(id, 111));
        windowElapsed = false;
        QTimer::singleShot(700, local.get(), [&] { windowElapsed = true; });
        waitUntil([&] { return windowElapsed; }, "an older save snapshot queues on the worker");
        QCoro::waitFor(local->setItemPlaybackPosition(id, 987654321));
        local->rescan();
        release.release();
        // The worker must finish in order even when the event loop stops.
        local->shutdown();
        const int retiredChanges = changes;
        local->rescan();
        pool->waitForDone();
        QCoreApplication::processEvents();
        require(changes == retiredChanges, "a retired source never publishes or restarts a queued scan");
        local.reset();
        pool->setMaxThreadCount(previousThreads);
    }
    LocalProvider reloaded("live-folders", { media }, nullptr, {}, state);
    reloaded.scan();
    require(QCoro::waitFor(reloaded.fetchItemDetails(id)).resumeTicks == 987654321,
        "shutdown flushes final pending progress without an event loop");
}

} // namespace

// The folder-of-files provider against the media fixtures: the one library,
// its page, details, search, item state and a playable session, all from
// nothing but a directory listing.
SPOOL_TEST_MAIN("local-provider")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir profile;
    qputenv("XDG_DATA_HOME", profile.path().toUtf8());
    // Match the application's libmpv startup requirement.
    std::setlocale(LC_NUMERIC, "C");
    using namespace Spool;

    downloadedLibrary();
    {
        QTemporaryDir music;
        require(QDir(music.path()).mkdir("other"), "second album folder");
        for (const auto file : { "10 End.flac", "2 Intro.mp3", "2 Bridge.mp3", "other/3 Out.mp3", "1 Film.mp4" })
            writeMedia(music.filePath(file));
        Spool::LocalProvider local("folder-songs", { music.path() }, nullptr, {}, music.filePath("state"));
        local.scan();
        const auto song = QCoro::waitFor(local.searchItems("Intro")).at(0);
        const auto tracks = QCoro::waitFor(
            local.fetchBrowsePage(Spool::BrowseDescriptor::folderChildren(song.albumId), 0, 30, {}, std::nullopt))
                                .items;
        require(!song.albumId.isEmpty() && tracks.size() == 3 && tracks[0].title == "2 Bridge"
                && tracks[1].id == song.id && tracks[2].title == "10 End",
            "a search result brings only its folder's songs in numeric filename order");
        QCoro::waitFor(local.setItemPlaybackPosition(song.id, 900000000));
        require(!QCoro::waitFor(local.fetchItemDetails(song.id)).resumeTicks, "folder songs never resume");
        QCoro::waitFor(local.setItemPlaybackPosition(song.id, 60'000'000'000));
        require(QCoro::waitFor(local.fetchItemDetails(song.id)).resumeTicks == 60'000'000'000,
            "a file heard for over an hour keeps its place");
        local.shutdown();
        require(QThreadPool::globalInstance()->waitForDone(10000), "the place is saved");
        Spool::LocalProvider reopened("folder-songs", { music.path() }, nullptr, {}, music.filePath("state"));
        reopened.scan();
        require(QCoro::waitFor(reopened.fetchItemDetails(song.id)).resumeTicks == 60'000'000'000,
            "and still has it after a restart");
    }
    {
        QTemporaryDir music;
        writeMedia(music.filePath("1 Rain.flac"), "the larger file");
        for (const auto file : { "1 Rain.mp3", "1 rain.ogg", "2 Rain.mp3" })
            writeMedia(music.filePath(file));
        Spool::LocalProvider local("folder-formats", { music.path() }, nullptr, {}, music.filePath("state"));
        local.scan();
        auto album = Spool::BrowseDescriptor::folderChildren(QCoro::waitFor(local.searchItems("2 Rain")).at(0).albumId);
        const auto files = [&] {
            QStringList names;
            for (const auto& item : QCoro::waitFor(local.fetchBrowsePage(album, 0, 30, {}, std::nullopt)).items)
                names.append(QFileInfo(item.path).fileName());
            names.sort();
            return names;
        };
        require(files() == QStringList { "1 Rain.flac", "1 rain.ogg", "2 Rain.mp3" },
            "a song in two formats plays once, from the larger file");
        for (const auto& item : QCoro::waitFor(local.searchItems("1 Rain")))
            if (item.path.endsWith("mp3"))
                album.openedFrom = item.id;
        require(files() == QStringList { "1 Rain.mp3", "1 rain.ogg", "2 Rain.mp3" }, "or from the one that was chosen");
        album.openedFrom.clear();
        require(files() == QStringList { "1 Rain.flac", "1 rain.ogg", "2 Rain.mp3" }, "for that one play");
        QFile::remove(music.filePath("1 Rain.flac"));
        writeMedia(music.filePath("3 Rain.mp3"));
        local.scan();
        require(
            files() == QStringList { "1 Rain.mp3", "1 rain.ogg", "2 Rain.mp3", "3 Rain.mp3" }, "the next scan counts");
    }
    {
        QTemporaryDir music;
        constexpr int songs = 6000;
        for (int i = 1; i <= songs; ++i)
            writeMedia(music.filePath(QStringLiteral("%1 Song.mp3").arg(i)));
        writeMedia(music.filePath("4321 Song.flac"), "the larger file");
        Spool::LocalProvider local("folder-large", { music.path() }, nullptr, {}, music.filePath("state"));
        local.scan();
        const auto small = QCoro::waitFor(local.searchItems("4321 Song"));
        auto album = Spool::BrowseDescriptor::folderChildren(small.at(0).albumId);
        for (const auto& item : small)
            if (item.path.endsWith("mp3"))
                album.openedFrom = item.id;
        QElapsedTimer timer;
        timer.start();
        std::optional<QString> cursor;
        std::vector<Spool::MovieItem> all;
        do {
            const auto page
                = QCoro::waitFor(local.fetchBrowsePage(album, int(all.size()), 100, {}, std::exchange(cursor, {})));
            all.insert(all.end(), page.items.begin(), page.items.end());
            cursor = page.nextCursor;
        } while (cursor);
        std::cout << "a folder of " << songs << " songs read in pages: " << timer.elapsed() << " ms\n";
        require(all.size() == songs && all[4320].id == album.openedFrom && all[4319].title == "4320 Song"
                && all[4321].title == "4322 Song",
            "a large folder keeps its order and the chosen file over all pages");
    }
    downloadedOrder();
    searchWords();
    homeDoesNotWaitForFolders();
    savesWithoutAnEventLoop();
    clearDownloadedProgressBeforeFirstPlay(false);
    clearDownloadedProgressBeforeFirstPlay(true);
    unchangedPositionIsNotWritten();
    const QString fixtures = SpoolTests::localLibraryFixture(profile);
    LocalProvider provider(QStringLiteral("local-account"), { fixtures });
    bool scanned = false;
    QObject::connect(&provider, &Provider::contentChanged, &app, [&scanned] { scanned = true; });
    require(provider.id() == QStringLiteral("local-account"), "the provider is named after its account");
    require(provider.signedIn() && !provider.ready(), "a folder needs no sign-in while opening");
    require(provider.capabilities()
            == (Provider::Search | Provider::SearchItemTypes | Provider::UserItemState | Provider::PlaybackReporting),
        "a folder searches, remembers state and reports progress");
    require(
        provider.catalog() && provider.playback() && provider.artwork() && provider.search() && provider.itemState(),
        "the required and the claimed optional interfaces are served");
    require(!provider.streamQuality(), "unclaimed capabilities have no object");

    // The folder is walked off the GUI thread; the library is announced once known.
    SpoolTests::waitForEvent([&] { return scanned; }, 5000);
    require(scanned && provider.ready(), "the background scan announces the library");

    Catalog *catalog = provider.catalog();
    const auto libraries = QCoro::waitFor(catalog->fetchLibraries());
    require(libraries.size() == 1, "one library per folder");
    require(libraries.front().id == QStringLiteral("local"), "the library id is fixed");
    require(libraries.front().name == QStringLiteral("fixtures"), "the library is named after the folder");

    // Media files only: the playlist and the subtitle sidecar are not items.
    const auto page = QCoro::waitFor(catalog->fetchBrowsePage(
        BrowseDescriptor::library(libraries.front().id, libraries.front().collectionType), 0, 72, {}, std::nullopt));
    require(page.totalRecordCount == 4, "four media files in the fixtures");
    require(page.items.size() == 4, "the first page holds them all");
    require(hasTitle(page.items, QStringLiteral("audio")), "the flac is listed");
    require(hasTitle(page.items, QStringLiteral("direct-mpeg2")), "the mkv is listed");
    require(hasTitle(page.items, QStringLiteral("remux-h264")), "the mp4 is listed");
    require(hasTitle(page.items, QStringLiteral("transcode-0")), "the transport stream is listed");
    require(!hasTitle(page.items, QStringLiteral("subtitle")) && !hasTitle(page.items, QStringLiteral("transcode")),
        "sidecars and playlists are not items");
    require(page.items.front().title == QStringLiteral("audio"), "items are sorted by title");
    require(page.items.front().itemType == QStringLiteral("Audio"), "audio files are audio items");
    require(page.items[1].itemType == QStringLiteral("Movie"), "video files are movies");
    require(page.items[1].isPlayable(), "video items are playable");

    const auto paged = QCoro::waitFor(catalog->fetchBrowsePage(
        BrowseDescriptor::library(QStringLiteral("local"), QStringLiteral("movies")), 1, 2, {}, std::nullopt));
    require(paged.items.size() == 2 && paged.startIndex == 1 && paged.totalRecordCount == 4, "paging is honoured");
    require(paged.items.front().title == QStringLiteral("direct-mpeg2"), "paging starts where asked");
    require(!paged.exhausted && paged.nextCursor == QStringLiteral("3"), "local pages expose continuation");
    const auto last = QCoro::waitFor(catalog->fetchBrowsePage(
        BrowseDescriptor::library(QStringLiteral("local"), QStringLiteral("movies")), 3, 1, {}, paged.nextCursor));
    require(last.items.size() == 1 && last.exhausted && !last.nextCursor, "a full final page is terminal");

    const QVariantMap descending { { QStringLiteral("sortBy"), QStringLiteral("SortName") },
        { QStringLiteral("sortOrder"), QStringLiteral("Descending") } };
    const auto reversed = QCoro::waitFor(catalog->fetchBrowsePage(
        BrowseDescriptor::library(QStringLiteral("local"), QStringLiteral("movies")), 0, 2, descending, std::nullopt));
    const auto reversedTail = QCoro::waitFor(
        catalog->fetchBrowsePage(BrowseDescriptor::library(QStringLiteral("local"), QStringLiteral("movies")), 2, 2,
            descending, reversed.nextCursor));
    require(reversed.seekable && reversed.items.front().id == page.items.back().id && reversedTail.exhausted
            && reversedTail.items.back().id == page.items.front().id,
        "descending name order is applied to the entire local library before paging");

    const auto other = QCoro::waitFor(
        catalog->fetchBrowsePage(BrowseDescriptor::person(QStringLiteral("nobody")), 0, 72, {}, std::nullopt));
    require(other.items.empty() && other.totalRecordCount == 0, "browse shapes a folder cannot serve are empty");

    const MovieItem mkv = page.items[1];
    const MovieItem details = QCoro::waitFor(catalog->fetchItemDetails(mkv.id));
    require(details.id == mkv.id && details.title == mkv.title, "details return the listed item");
    require(details.mediaSources.size() == 1 && details.mediaSources.front().container == QStringLiteral("mkv"),
        "the file is its own media source");
    bool missingThrows = false;
    try {
        QCoro::waitFor(catalog->fetchItemDetails(QStringLiteral("nope.mkv")));
    } catch (const std::runtime_error&) {
        missingThrows = true;
    }
    require(missingThrows, "an unknown id is an error, not an empty item");

    const auto byIds = QCoro::waitFor(catalog->fetchItemsByIds({ mkv.id, QStringLiteral("nope.mkv") }));
    require(byIds.size() == 1 && byIds.front().id == mkv.id, "lookup by ids skips unknown ones");
    {
        LocalProvider starting(QStringLiteral("starting-account"), { fixtures });
        const auto restored = QCoro::waitFor(starting.fetchItemsByIds({ mkv.id, QStringLiteral("gone") }));
        require(restored.size() == 1 && restored.front().id == mkv.id,
            "queue restoration waits for the initial folder scan before pruning saved IDs");
    }
    require(QCoro::waitFor(catalog->fetchLatestItems({}, 2)).size() == 2, "latest items honour the limit");
    require(QCoro::waitFor(catalog->fetchResumeItems()).empty(), "nothing is resumable before anything played");

    SearchSource *search = provider.search();
    const auto hits = QCoro::waitFor(search->searchItems(QStringLiteral("H264")));
    require(hits.size() == 1 && hits.front().title == QStringLiteral("remux-h264"), "search matches titles, any case");
    require(QCoro::waitFor(
                search->searchItemsInScope(QStringLiteral("H264"), 10, {}, { { QStringLiteral("Episode") }, {} }))
                .empty(),
        "local search honours includeItemTypes");
    require(QCoro::waitFor(search->searchItemsInScope("H264", 10, {}, { {}, { hits.front().itemType } })).empty(),
        "local search honours excludeItemTypes");
    require(QCoro::waitFor(search->searchItems(QStringLiteral("zzz"))).empty(), "search misses cleanly");
    require(QCoro::waitFor(search->fetchSearchSuggestions(3)).size() == 3, "suggestions honour the limit");

    UserItemStateSink *state = provider.itemState();
    QCoro::waitFor(state->setItemPlaybackPosition(mkv.id, 5'000'000));
    require(QCoro::waitFor(catalog->fetchItemDetails(mkv.id)).resumeTicks == 5'000'000, "position is remembered");
    require(QCoro::waitFor(catalog->fetchResumeItems()).size() == 1, "a started item is resumable");
    QCoro::waitFor(state->setItemFavorite(mkv.id, true));
    require(QCoro::waitFor(catalog->fetchItemDetails(mkv.id)).favorite, "favourite is remembered");
    QCoro::waitFor(state->setItemPlayed(mkv.id, true));
    const MovieItem played = QCoro::waitFor(catalog->fetchItemDetails(mkv.id));
    require(played.played && played.resumeTicks == 0 && played.playCount == 1, "played clears the resume point");
    require(QCoro::waitFor(catalog->fetchResumeItems()).empty(), "a finished item is no longer resumable");

    PlaybackSource *playback = provider.playback();
    require(playback->signedIn() && playback->mediaRequestHeaders().isEmpty() && playback->mediaOrigin().isEmpty(),
        "local playback needs no headers and no trusted origin");
    const PlaybackSession session = QCoro::waitFor(playback->resolvePlayback(mkv, false));
    require(session.itemId == mkv.id && session.title == mkv.title, "the session names the item");
    const QUrl url(session.url);
    const QString expectedPath
        = QFileInfo(QDir(fixtures).filePath(QStringLiteral("direct-mpeg2.mkv"))).canonicalFilePath();
    require(!expectedPath.isEmpty() && url.isLocalFile() && url.toLocalFile() == expectedPath,
        "the session URL is the canonical file itself");
    require(session.container == QStringLiteral("mkv"), "the container is the file's suffix");
    MovieItem historyItem = mkv;
    historyItem.resumeTicks = 120'000'000;
    require(QCoro::waitFor(playback->resolvePlayback(historyItem, false)).startTimeTicks == historyItem.resumeTicks,
        "local playback uses the requested history position instead of provider state");
    QCoro::waitFor(state->setItemPlaybackPosition(mkv.id, 90'000'000));
    historyItem.resumeTicks = 0;
    require(QCoro::waitFor(playback->resolvePlayback(historyItem, false)).startTimeTicks == 0,
        "an explicit start over does not use an old provider bookmark");
    require(QCoro::waitFor(playback->fetchMediaSegments(mkv.id)).empty(), "a folder has no segments");

    QTemporaryDir combined;
    require(combined.isValid(), "combined-folder fixture exists");
    QDir(combined.path()).mkpath("one/nested");
    QDir(combined.path()).mkpath("two");
    for (const QString& relative :
        { QString("one/same.mp4"), QString("one/nested/child.mkv"), QString("two/same.mp4") }) {
        QFile file(combined.filePath(relative));
        require(file.open(QIODevice::WriteOnly), "folder fixture opens");
        file.write("fixture");
    }
    {
        const QString one = combined.filePath("one"), two = combined.filePath("two");
        const auto state = combined.filePath("progress");
        QString id;
        {
            LocalProvider both("missing", { one, two }, nullptr, {}, state);
            both.scan();
            for (const auto& entry : QCoro::waitFor(both.fetchLatestItems()))
                if (entry.path == QFileInfo(two + "/same.mp4").canonicalFilePath())
                    id = entry.id;
            require(!id.isEmpty(), "find film on second drive");
            QCoro::waitFor(both.setItemPlaybackPosition(id, 12345));
        }
        require(QDir().rename(two, two + "-away"), "unmount second folder");
        LocalProvider partial("missing", { one, two }, nullptr, {}, state);
        partial.scan();
        require(QCoro::waitFor(partial.fetchLatestItems()).size() == 2, "available folder stays open");
        require(partial.property("folderNotice").toString().contains(two), "settings name the missing folder");
        require(QDir().rename(two + "-away", two), "remount second folder");
        auto *poll = partial.findChild<QTimer *>("folderPoll");
        require(poll && poll->isActive() && QMetaObject::invokeMethod(poll, "timeout"), "poll absent folders");
        waitUntil([&] { return QCoro::waitFor(partial.fetchLatestItems()).size() == 3; }, "folder returns");
        require(partial.property("folderNotice").toString().isEmpty()
                && QCoro::waitFor(partial.fetchItemDetails(id)).resumeTicks == 12345,
            "return clears the notice and keeps the saved place");
    }
    {
        LocalProvider absent("absent", { combined.filePath("absent") }, nullptr, {}, combined.filePath("empty-state"));
        absent.scan();
        require(
            absent.folderNotice() == "A selected media folder is unavailable.", "all missing keeps the explanation");
        LocalProvider late("late", { combined.filePath("one") }, nullptr, {}, combined.filePath("late-state"));
        late.scan();
        auto *poll = late.findChild<QTimer *>("folderPoll");
        require(poll && poll->isActive() && poll->interval() == 30000, "even a watched folder checks for a late mount");
    }
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    {
        // A recursive iterator holds a descriptor for every ancestor. Exhaust
        // its budget below either branch, leaving the other branch readable.
        QTemporaryDir deep;
        for (const auto name : { "first", "second" }) {
            auto path = deep.filePath(name);
            require(QDir().mkpath(path), "create branch");
            writeMedia(path + "/film.mkv");
            for (int i = 0; i < 70; ++i)
                path += "/child";
            require(QDir().mkpath(path), "create deep subfolder");
        }
        struct rlimit limit {};
        require(getrlimit(RLIMIT_NOFILE, &limit) == 0, "read descriptor budget");
        auto reduced = limit;
        reduced.rlim_cur = std::min<rlim_t>(64, limit.rlim_cur);
        LocalProvider branches(
            "deep", { deep.path() }, nullptr, {}, combined.filePath("deep-state"), [](const QString&) { return true; });
        require(setrlimit(RLIMIT_NOFILE, &reduced) == 0, "limit open directories");
        branches.scan();
        require(setrlimit(RLIMIT_NOFILE, &limit) == 0, "restore descriptor budget");
        require(QCoro::waitFor(branches.fetchLatestItems()).size() == 2, "one deep branch cannot hide its sibling");
    }
    {
        QTemporaryDir raw;
        const auto bad = QFile::encodeName(raw.path()) + "/Am\xe9lie.mkv";
        auto *file = std::fopen(bad.constData(), "w");
        require(file, "create Latin-1 media name");
        std::fclose(file);
        writeMedia(raw.filePath(QStringLiteral("电影.mkv")));
        LocalProvider local("raw", { raw.path() }, nullptr, {}, combined.filePath("raw-state"));
        local.scan();
        const auto items = QCoro::waitFor(local.fetchLatestItems());
        const auto nested = raw.filePath("nested");
        require(QDir().mkdir(nested), "nested media root");
        const auto moved = QFile::encodeName(nested) + "/Am\xe9lie.mkv";
        require(std::rename(bad.constData(), moved.constData()) == 0, "move raw fixture");
        LocalProvider overlap("overlap", { raw.path(), nested }, nullptr, {}, combined.filePath("overlap-state"));
        overlap.scan();
        require(overlap.folderNotice().endsWith("1"), "overlapping roots count each skipped path once");
        require(std::remove(moved.constData()) == 0, "remove raw fixture");
        require(items.size() == 1 && items.front().title == QStringLiteral("电影") && local.folderNotice().contains("1")
                && local.folderNotice().contains("UTF-8"),
            "skip and count unrepresentable file names");
        local.scan();
        require(local.folderNotice().isEmpty(), "the notice clears after a rename or removal");
    }
#endif
    {
        QTemporaryDir fixture;
        const auto slow = fixture.filePath("share"), fast = fixture.filePath("local");
        require(QDir().mkdir(slow) && QDir().mkdir(fast), "two independent roots");
        writeMedia(fast + "/Local.mkv");
        writeMedia(slow + "/Remote.mkv");
        LocalProvider previous("previous", { slow }, nullptr, {}, fixture.filePath("previous-state"));
        previous.scan();
        const auto savedId = QCoro::waitFor(previous.fetchLatestItems()).front().id;
        {
            QSemaphore slowWalk;
            LocalProvider opening(
                "opening", { slow, fast }, nullptr, {}, fixture.filePath("opening-state"), [&](const QString& path) {
                    if (path != slow)
                        return false;
                    slowWalk.acquire();
                    return true;
                });
            auto restored = opening.fetchItemsByIds({ savedId });
            waitUntil(
                [&] { return hasTitle(QCoro::waitFor(opening.fetchLatestItems()), "Local"); }, "first root arrives");
            const bool waiting = !restored.isReady();
            slowWalk.release();
            const auto found = QCoro::waitFor(std::move(restored));
            require(waiting && opening.ready() && found.size() == 1 && found.front().id == savedId,
                "a saved queue entry waits for its own root");
        }
        QSemaphore entered, release;
        std::atomic_int probes = 0;
        LocalProvider folders(
            "shares", { slow, fast }, nullptr, {}, fixture.filePath("state"), [&](const QString& path) {
                if (path != slow)
                    return false;
                if (++probes == 1) {
                    entered.release();
                    release.acquire();
                }
                return true;
            });
        const auto rows = [&] { return QCoro::waitFor(folders.fetchLatestItems()); };
        waitUntil([&] { return entered.available() && hasTitle(rows(), "Local"); },
            "a stalled share does not hold up another folder");
        const auto known = rows().front().id;
        auto available = folders.fetchItemsByIds({ known });
        require(available.isReady() && QCoro::waitFor(std::move(available)).size() == 1,
            "known IDs do not wait for the slow root");
        auto lookup = folders.fetchItemsByIds({ "unknown" });
        const bool held = !lookup.isReady() && !folders.ready();
        auto *deadline = folders.findChild<QTimer *>("initialFolderDeadline");
        require(deadline && deadline->isActive() && deadline->interval() == 30000
                && QMetaObject::invokeMethod(deadline, "timeout"),
            "expire the initial walk");
        waitUntil([&] { return lookup.isReady(); }, "unknown IDs settle at the deadline");
        require(folders.ready() && folders.folderNotice().contains(slow), "a hanging folder counts as missing");
        release.release();
        require(held, "a slow root can still contain saved queue entries");
        waitUntil([&] { return hasTitle(rows(), "Remote"); }, "share joins the library");
        require(folders.folderNotice().isEmpty(), "late answer clears missing notice");
        writeMedia(slow + "/New.mkv");
        auto *poll = folders.findChild<QTimer *>("folderPoll");
        require(poll && QMetaObject::invokeMethod(poll, "timeout"), "poll network root");
        folders.scan(); // Finish the local mount probe.
        require(probes == 1, "an early poll skips the network walk");
        folders.setWindowVisible(false);
        require(QMetaObject::invokeMethod(poll, "timeout"), "poll while minimized");
        folders.scan();
        require(probes == 1, "hidden window leaves the share alone");
        folders.setWindowVisible(true);
        folders.setWindowVisible(true);
        waitUntil([&] { return hasTitle(rows(), "New"); }, "return picks up remote changes without a watch");
        require(probes == 2, "one scan on return");
    }
#ifdef Q_OS_UNIX
    {
        const auto link = combined.filePath("link");
        require(QFile::link(combined.filePath("one"), link), "link media folder");
        LocalProvider linked("linked", { link });
        linked.scan();
        ArtworkSource::ImageRequest request;
        request.itemId = QCoro::waitFor(linked.fetchLatestItems()).front().id;
        request.imageType = "Primary";
        require(linked.allowsLocalArtwork(QUrl(linked.imageUrl(request))), "allow pictures through linked root");
    }
#endif
    LocalProvider multi(
        "combined", { combined.filePath("one"), combined.filePath("two"), combined.filePath("one/nested") });
    multi.scan();
    const auto merged = QCoro::waitFor(multi.fetchLatestItems({}, 20));
    require(merged.size() == 3,
        "overlapping roots do not duplicate files; same filenames in different folders remain distinct");
    QSet<QString> identities;
    for (const auto& entry : merged)
        identities.insert(entry.id);
    require(identities.size() == 3, "combined folders cannot alias same-named media");
    bool emptyRejected = false;
    try {
        LocalProvider empty("empty", {});
    } catch (const std::runtime_error&) {
        emptyRejected = true;
    }
    require(emptyRejected, "no media directory is chosen implicitly");

    QTemporaryDir thumbnails;
    LocalProvider colored("colored", { SpoolTests::fixturePath("tests/fixtures") });
    colored.scan();
    const auto coloredItems = QCoro::waitFor(colored.searchItems(QStringLiteral("local-thumbnail")));
    require(coloredItems.size() == 1, "the colored video fixture is indexed");
    const auto& coloredItem = coloredItems.front();
    const QUrl thumbnail(
        colored.artwork()->imageUrl({ coloredItem.id, coloredItem.posterTag, QStringLiteral("Primary"), 300 }));
    QString thumbnailError;
    const QByteArray bytes = localThumbnail(thumbnail, thumbnails.path(), thumbnailError);
    const QImage image = QImage::fromData(bytes);
    require(!image.isNull() && image.width() <= 640 && image.height() <= 360,
        "local video produces a bounded decoded thumbnail");
    const QColor center = image.pixelColor(image.width() / 2, image.height() / 2);
    require(center.red() > 180 && center.green() < 40 && center.blue() < 40,
        "thumbnail contains the decoded red video frame, not an initial black render");
    require(localThumbnail(thumbnail, thumbnails.path(), thumbnailError) == bytes
            && QDir(thumbnails.path()).entryList({ QStringLiteral("*.jpg") }, QDir::Files).size() == 1,
        "repeated thumbnail requests reuse the frame persisted in the given directory");
    // The thumbnail directory holds at most 32 MiB: a new thumbnail pushes
    // out the oldest ones.
    const QDir bounded(thumbnails.filePath(QStringLiteral("bounded")));
    require(QDir().mkpath(bounded.path()), "bounded thumbnail directory");
    const QDateTime now = QDateTime::currentDateTime();
    const QByteArray mebibyte(1024 * 1024, 'x');
    for (int age = 1; age <= 33; ++age) {
        QFile file(bounded.filePath(QStringLiteral("old-%1.jpg").arg(age)));
        require(file.open(QIODevice::WriteOnly) && file.write(mebibyte) == mebibyte.size() && file.flush()
                && file.setFileTime(now.addSecs(-60 * age), QFileDevice::FileModificationTime),
            "aged thumbnail fixture");
    }
    require(!localThumbnail(thumbnail, bounded.path(), thumbnailError).isEmpty(), "the thumbnail is generated again");
    qint64 keptBytes = 0;
    const QFileInfoList kept = bounded.entryInfoList({ QStringLiteral("*.jpg") }, QDir::Files);
    for (const QFileInfo& file : kept)
        keptBytes += file.size();
    require(keptBytes <= 32 * 1024 * 1024 && kept.size() == 32 && bounded.exists(QStringLiteral("old-1.jpg"))
            && !bounded.exists(QStringLiteral("old-32.jpg")) && !bounded.exists(QStringLiteral("old-33.jpg")),
        "a new thumbnail keeps the directory within its bound by removing the oldest");

    qputenv("SPOOL_CREDENTIAL_STORE_DIR", combined.filePath("credentials").toUtf8());
    DatabaseManager database;
    require(database.initialize(combined.filePath("accounts.sqlite")), "local account database opens");
    ProviderRegistry registry(&database);
    ProviderManifest module;
    module.id = "fixture.local";
    module.name = "Local files";
    module.version = "1.0.0";
    module.ui = { { "login", "LocalFolders.qml" }, { "settings", "LocalFolders.qml" } };
    QPointer<LocalProvider> activeLocal;
    registry.addNativeModule(
        module,
        [&](const QString& id, const QVariantMap& configuration, QObject *parent) {
            activeLocal = new LocalProvider(id, configuration.value("folders").toStringList(), parent);
            return activeLocal.data();
        },
        QUrl("qrc:/qt/qml/Spool/qml/pages/"));
    QCoro::waitFor(registry.restore());
    require(!registry.hasAccounts() && !activeLocal, "restoring a fresh profile never adds local files");
    auto *cancelled = qobject_cast<ProviderUiContext *>(registry.beginSetup(module.id));
    require(cancelled && !activeLocal, "opening folder setup neither scans nor creates an account");
    cancelled->close();
    require(!registry.hasAccounts(), "cancelling folder setup leaves the profile empty");
    auto *setup = qobject_cast<ProviderUiContext *>(registry.beginSetup(module.id));
    require(setup, "native folder setup opens without a script runtime");
    setup->complete({ { "account", "local-library" }, { "label", "Local files" },
        { "configuration",
            QVariantMap { { "folders", QStringList { combined.filePath("one"), combined.filePath("two") } } } } });
    require(
        registry.accountList().size() == 1 && activeLocal, "explicit folder confirmation activates one local account");
    const QString localAccount = registry.accountList().front().id;
    activeLocal->scan();
    const auto beforeDisable = QCoro::waitFor(activeLocal->fetchLatestItems());
    for (const auto& item : beforeDisable)
        QCoro::waitFor(activeLocal->setItemPlaybackPosition(item.id, 24680));
    registry.setAccountEnabled(localAccount, false);
    auto *settings = qobject_cast<ProviderUiContext *>(registry.openSettings(localAccount));
    require(
        settings && settings->arguments().value("configuration").toMap().value("folders").toStringList().size() == 2,
        "disabled local accounts retain editable folder configuration");
    settings->complete(
        { { "configuration", QVariantMap { { "folders", QStringList { combined.filePath("two") } } } } });
    require(!registry.accountList().front().enabled && !registry.sourceRunning(localAccount),
        "editing a disabled local library does not silently enable it");
    registry.setAccountEnabled(localAccount, true);
    require(registry.sourceRunning(localAccount) && activeLocal, "the configured library can be enabled again");
    activeLocal->scan();
    const auto reconfigured = QCoro::waitFor(activeLocal->fetchLatestItems({}, 20));
    require(reconfigured.size() == 1
            && reconfigured.front().path == QFileInfo(combined.filePath("two/same.mp4")).canonicalFilePath(),
        "reenabling uses only the newly selected folder set");
    require(reconfigured.front().resumeTicks == 24680, "a replacement reads the progress left by the retired source");
    auto *liveSettings = qobject_cast<ProviderUiContext *>(registry.openSettings(localAccount));
    require(liveSettings && liveSettings->arguments().value("nativeProvider").value<Provider *>() == activeLocal,
        "enabled folder settings receive the live library status");
    QCoro::waitFor(activeLocal->setItemPlaybackPosition(reconfigured.front().id, 13579));
    liveSettings->complete(
        { { "configuration", QVariantMap { { "folders", QStringList { combined.filePath("two") } } } } });
    bool replacementReady = false;
    QObject::connect(activeLocal, &Provider::contentChanged, &app, [&] { replacementReady = true; });
    waitUntil([&] { return replacementReady; }, "replacement performs its deferred initial background scan");
    require(QCoro::waitFor(activeLocal->fetchLatestItems())[0].resumeTicks == 13579,
        "active account replacement reads progress only after the old source shuts down");

    persistentFoldersAndBrowsing();
    savedItemFiles();
    refusedSaves();
    halfRefusedBatch();
    backgroundBatchesAndWatcher();

    {
        const QStringList roots { QStringLiteral("//fileserver/Movies"), QStringLiteral("\\\\nas\\TV\\") };
        const QStringList downloads { QStringLiteral("//fileserver/Downloads/only-this-file.mkv") };
        require(LocalProvider::isLocalArtworkAllowedForRoots(
                    QUrl(QStringLiteral("spool-thumbnail://fileserver/Movies/Sci-Fi/film.mkv?revision=1")), roots,
                    downloads),
            "UNC thumbnail inside a viewer-added folder is accepted");
        require(LocalProvider::isLocalArtworkAllowedForRoots(
                    QUrl(QStringLiteral("file://nas/TV/Show/episode.jpg")), roots, downloads),
            "UNC file inside a normalized viewer-added folder is accepted");
        require(LocalProvider::isLocalArtworkAllowedForRoots(
                    QUrl(QStringLiteral("spool-thumbnail://fileserver/Downloads/only-this-file.mkv?revision=1")), roots,
                    downloads),
            "UNC thumbnail for an explicit downloaded file is accepted");
        for (const QString& rejected : {
                 QStringLiteral("spool-thumbnail://evil.invalid/Movies/film.mkv?revision=1"),
                 QStringLiteral("spool-thumbnail://fileserver/MoviesTwo/film.mkv?revision=1"),
                 QStringLiteral("spool-thumbnail://fileserver/Movies/../Secrets/film.mkv?revision=1"),
                 QStringLiteral("spool-thumbnail://fileserver/Movies/%2e%2e/Secrets/film.mkv?revision=1"),
                 QStringLiteral("spool-thumbnail://fileserver/Downloads/other-file.mkv?revision=1"),
                 QStringLiteral("spool-thumbnail://user@fileserver/Movies/film.mkv?revision=1"),
                 QStringLiteral("spool-thumbnail://fileserver:445/Movies/film.mkv?revision=1"),
                 QStringLiteral("https://fileserver/Movies/film.jpg"),
             }) {
            require(!LocalProvider::isLocalArtworkAllowedForRoots(QUrl(rejected), roots, downloads),
                QStringLiteral("disallowed UNC or traversal URL is rejected: %1").arg(rejected).toUtf8().constData());
        }
        require(!LocalProvider::isLocalArtworkAllowedForRoots(
                    QUrl(QStringLiteral("spool-thumbnail://localhost/tmp/media/film.mkv?revision=1")),
                    { QStringLiteral("/tmp/media") }, {}),
            "a POSIX local root must not authorize a UNC host URL");
    }

    // The owner can disappear with a walk still inside a mount probe.
    QSemaphore entered;
    std::atomic_bool stopped = false;
    {
        LocalProvider quitting(
            "quit", { combined.path() }, nullptr, {}, combined.filePath("quit-state"), [&](const QString&) {
                entered.release();
                while (!Async::driveStopping())
                    QThread::msleep(1);
                stopped = true;
                return true;
            });
        waitUntil([&] { return entered.available() > 0; }, "walk reached the drive");
    }
    require(Async::stopDriveThreads() && stopped, "quit interrupts and joins the orphaned walk");

    std::cout << "local provider ok\n";
    return 0;
}
