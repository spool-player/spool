#include "models/WatchHistoryModel.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "media/MediaTypes.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTimeZone>

using namespace Qt::StringLiterals;

namespace {
using Spool::MovieItem;
using Spool::WatchHistoryModel;
using SpoolTests::require;

constexpr qint64 second = 10'000'000;
const QDateTime first = QDateTime::fromMSecsSinceEpoch(1'700'000'000'000, QTimeZone::UTC);

MovieItem movie(const QString& id)
{
    MovieItem item;
    item.id = id;
    item.title = u"Title "_s + id;
    return item;
}

QVariant role(const WatchHistoryModel& history, int row, WatchHistoryModel::Role field)
{
    return history.data(history.index(row), field);
}

void writeFile(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(), "write history fixture");
}

void ordering(const QString& path)
{
    WatchHistoryModel history(path);
    const auto a = u"opaque:account"_s;
    const auto b = u"opaque"_s;
    history.setAccounts({ a, b }, { a, b });
    const auto x = movie(u"item::value/映画%"_s);
    // Concatenating the two fields with ':' would make these collide.
    const auto y = movie(u"account:item::value/映画%"_s);
    history.record(a, x, 20 * second, 90 * second, false, first.addSecs(2));
    history.record(b, y, 30 * second, 90 * second, false, first);
    history.record(b, x, 40 * second, 90 * second, false, first.addSecs(1));
    require(history.rowCount() == 3, "both full keys are part of identity");
    require(role(history, 0, WatchHistoryModel::AccountIdRole) == a
            && role(history, 1, WatchHistoryModel::ItemIdRole) == x.id
            && role(history, 2, WatchHistoryModel::ItemIdRole) == y.id,
        "sort by timestamp rather than insertion or ID");
    history.record(b, y, 35 * second, 90 * second, false, first.addSecs(3));
    history.record(b, y, 85 * second, 90 * second, false, first);
    require(history.rowCount() == 3 && role(history, 0, WatchHistoryModel::ItemIdRole) == y.id
            && history.resumePosition(b, y.id) == 35 * second && history.resumePosition(a, x.id) == 20 * second,
        "latest duplicate moves to the front, an old checkpoint cannot overwrite it");
    history.remove(b, x.id);
    require(history.rowCount() == 2 && !history.resumePosition(b, x.id) && history.resumePosition(a, x.id),
        "remove exactly the requested tuple");
}

void bounded(const QString& path)
{
    WatchHistoryModel history(path);
    const auto account = u"account"_s;
    history.setAccounts({ account }, { account });
    for (int i = 0; i <= WatchHistoryModel::MaxEntries; ++i)
        history.record(account, movie(QString::number(i)), 30 * second, 60 * second, false, first.addSecs(i));
    require(history.rowCount() == WatchHistoryModel::MaxEntries && !history.resumePosition(account, u"0"_s)
            && role(history, 0, WatchHistoryModel::ItemIdRole).toString()
                == QString::number(WatchHistoryModel::MaxEntries),
        "retain only the most recent records, up to the global bound");
    history.record(account, movie(u"expired"_s), second, 60 * second, false, first.addSecs(-1));
    WatchHistoryModel reread(path);
    reread.setAccounts({ account }, { account });
    require(reread.rowCount() == WatchHistoryModel::MaxEntries && !reread.resumePosition(account, u"expired"_s)
            && reread.resumePosition(account, u"1"_s) == 30 * second,
        "late old checkpoints do not displace recent history on disk");
}

void filtersAndAccounts(const QString& path)
{
    WatchHistoryModel history(path);
    const auto a = u"account:a"_s;
    const auto b = u"account:b"_s;
    history.setAccounts({ a, b }, { a, b });
    const auto x = movie(u"server:episode:F:1"_s);
    const auto y = movie(u"server:movie:F:1"_s);
    history.record(a, x, 40 * second, 50 * second, false, first);
    history.record(a, y, 50 * second, 50 * second, true, first.addSecs(1));
    history.record(b, y, second, 60 * second, false, first.addSecs(2));
    history.record(b, x, 0, 60 * second, false, first.addSecs(3));
    require(history.rowCount() == 3, "a zero-position failed/empty watch is not a history entry");
    history.setFilter(WatchHistoryModel::InProgress);
    require(history.rowCount() == 1 && role(history, 0, WatchHistoryModel::ItemIdRole) == x.id,
        "only meaningful, non-completed progress appears in progress");
    history.setCompleted(a, x.id, true);
    require(history.rowCount() == 0 && history.resumePosition(a, x.id) == 0, "marking completed retires local resume");
    history.record(a, y, 15 * second, 50 * second, false, first.addSecs(4));
    history.setFilter(WatchHistoryModel::Completed);
    require(history.rowCount() == 2, "a short replay does not undo completion");
    history.setCompleted(a, y.id, false);
    require(history.rowCount() == 1 && history.resumePosition(a, y.id) == 0, "unwatch clears position and completion");
    history.setFilter(WatchHistoryModel::All);
    require(role(history, 0, WatchHistoryModel::PositionRole).toLongLong() == 0
            && role(history, 0, WatchHistoryModel::LastWatchedRole).toDateTime() == first.addSecs(4),
        "manual edits neither invent nor reorder actual viewing timestamps");
    history.setAccounts({ a, b }, { b });
    require(history.rowCount() == 1 && !history.resumePosition(a, y.id) && history.hasHistory(),
        "disabled profiles retain history without publishing their entries");
    history.setAccounts({ a, b }, { a, b });
    require(history.rowCount() == 3, "switching back restores the profile history");
    history.setAccounts({ b }, { a, b });
    history.record(a, x, 40 * second, 50 * second, false, first.addSecs(5));
    require(history.rowCount() == 1, "hide accounts that are not kept and ignore their in-flight final checkpoints");
    WatchHistoryModel another(path);
    another.setAccounts({ a, b }, { a, b });
    require(another.rowCount() == 3, "an account missing here can be another window's, so its history stays saved");
    require(history.clearAccount(a), "a removed account's history is cleared");
    WatchHistoryModel reread(path);
    reread.setAccounts({ a, b }, { a, b });
    require(reread.rowCount() == 1 && role(reread, 0, WatchHistoryModel::AccountIdRole) == b,
        "clearing a removed account is persistent");
    history.record(b, x, 40 * second, 50 * second, false, first.addSecs(5));
    const auto c = u"account:c"_s;
    history.setAccounts({ b, c }, { b, c });
    history.record(c, x, 10 * second, 50 * second, false, first.addSecs(6));
    history.clearAccount(b);
    require(history.rowCount() == 1 && role(history, 0, WatchHistoryModel::AccountIdRole) == c,
        "clear per account without affecting another account");
    history.clearAll();
    WatchHistoryModel cleared(path);
    cleared.setAccounts({ a, b, c }, { a, b, c });
    require(!history.hasHistory() && cleared.rowCount() == 0, "clear all persists an empty history");
}

void persistence(const QString& path)
{
    const auto account = u"a::b"_s;
    auto episode = movie(u"1:二"_s);
    episode.seriesId = u"1:series"_s;
    episode.seriesName = u"Some series"_s;
    episode.seasonNumber = 2;
    episode.episodeNumber = 5;
    episode.seriesPrimaryImageTag = u"version:a:b"_s;
    episode.path = u"not-saved-media-path"_s;
    constexpr qint64 position = 110'033'444'555LL;
    constexpr qint64 duration = 220'566'777'888LL;
    {
        WatchHistoryModel history(path);
        history.record(account, episode, position, duration, false, first);
    }
    WatchHistoryModel history(path);
    require(history.rowCount() == 0 && !history.resumePosition(account, episode.id),
        "don't expose persisted contents before profiles are resolved");
    history.setAccounts({ account }, { account });
    require(history.resumePosition(account, episode.id) == position
            && role(history, 0, WatchHistoryModel::DurationRole).toLongLong() == duration,
        "round-trip exact ticks without integer truncation");
    require(role(history, 0, WatchHistoryModel::SeriesRole) == episode.seriesName
            && role(history, 0, WatchHistoryModel::EpisodeRole) == u"S2 E5"_s
            && role(history, 0, WatchHistoryModel::LastWatchedRole).toDateTime() == first,
        "round-trip episode context and timestamp");
    const auto art = role(history, 0, WatchHistoryModel::ArtworkRole).toMap();
    require(art.value(u"movieId"_s) == episode.seriesId && art.value(u"posterTag"_s) == episode.seriesPrimaryImageTag,
        "persist the opaque artwork key, not a resolved URL");
    QFile raw(path);
    require(raw.open(QIODevice::ReadOnly), "read JSON to inject damaged rows");
    const auto bytes = raw.readAll();
    require(!bytes.contains("not-saved-media-path"), "never persist playback paths or full provider items");
    raw.close();
    auto document = QJsonDocument::fromJson(bytes).object();
    auto rows = document.value(u"entries"_s).toArray();
    auto older = rows[0].toObject();
    older.insert(u"watchedAt"_s, first.addSecs(-1).toMSecsSinceEpoch());
    older.insert(u"positionTicks"_s, position - second);
    rows.prepend(older);
    rows.append(QJsonObject { { u"accountId"_s, account }, { u"itemId"_s, u"corrupt"_s } });
    document.insert(u"entries"_s, rows);
    writeFile(path, QJsonDocument(document).toJson());
    WatchHistoryModel recoveredRows(path);
    recoveredRows.setAccounts({ account }, { account });
    require(recoveredRows.rowCount() == 1 && recoveredRows.resumePosition(account, episode.id) == position,
        "ignore invalid rows and keep latest duplicate in a readable file");
    document.insert(u"version"_s, 99);
    writeFile(path, QJsonDocument(document).toJson());
    WatchHistoryModel unknown(path);
    unknown.setAccounts({ account }, { account });
    require(unknown.rowCount() == 0, "unknown schema starts empty");
    writeFile(path, "{\"version\":1,\"entries\":[");
    WatchHistoryModel recoveredFile(path);
    recoveredFile.setAccounts({ account }, { account });
    require(recoveredFile.rowCount() == 0, "an incomplete document starts empty");
    recoveredFile.record(account, episode, position, duration, false, first);
    WatchHistoryModel reloaded(path);
    reloaded.setAccounts({ account }, { account });
    require(reloaded.rowCount() == 1, "next checkpoint atomically replaces damaged history");

    MovieItem multiEpisode;
    multiEpisode.id = account + u":ep-1-2"_s;
    multiEpisode.itemType = u"Episode"_s;
    multiEpisode.title = u"Part One / Part Two"_s;
    multiEpisode.seriesName = u"Double Show"_s;
    multiEpisode.seasonNumber = 1;
    multiEpisode.episodeNumber = 1;
    multiEpisode.episodeNumberEnd = 2;
    reloaded.record(account, multiEpisode, 200, 400, false, first.addSecs(60));
    require(role(reloaded, 0, WatchHistoryModel::EpisodeRole).toString() == QStringLiteral("S1 E1\u2013E2"),
        "watch history formats multi-episode entries with an episode range");
    multiEpisode.id = account + u":ep-seasonless"_s;
    multiEpisode.seasonNumber = 0;
    reloaded.record(account, multiEpisode, 200, 400, false, first.addSecs(120));
    require(role(reloaded, 0, WatchHistoryModel::EpisodeRole).toString() == QStringLiteral("Episodes 1\u20132"),
        "seasonless multi-episode watch history entries format as an episode range");
}

} // namespace

SPOOL_TEST_MAIN("watch-history-model")
{
    QTemporaryDir directory;
    require(directory.isValid(), "watch history test directory");
    ordering(directory.filePath(u"ordering.json"_s));
    bounded(directory.filePath(u"bounded.json"_s));
    filtersAndAccounts(directory.filePath(u"accounts.json"_s));
    persistence(directory.filePath(u"persistence.json"_s));
    return 0;
}
