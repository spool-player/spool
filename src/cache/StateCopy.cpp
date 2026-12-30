#include "StateCopy.h"

#include "../app/SettingsController.h"
#include "../app/SettingsSchema.h"
#include "../common/StateFile.h"
#include "DatabaseManager.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>
#include <QtEndian>

namespace Spool {
namespace {
    using namespace Qt::StringLiterals;
    constexpr int MaxCopy = 256 * 1024;
    constexpr int MaxJson = 2 * 1024 * 1024;
    const auto Marker = u"state/tvCopy"_s;
    const auto Removed = u"providers/removed/1/"_s;
    const auto History = u"state/history"_s;
    const auto Tracks = u"state/tracks"_s;
    const auto SyncAccount = u"settingsSync/accountId"_s;

    QByteArray digest(QByteArrayView data)
    {
        return QCryptographicHash::hash(data, QCryptographicHash::Sha256);
    }

    QString encode(const QJsonObject& object)
    {
        return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
    }

    QJsonObject object(const QString& text)
    {
        return QJsonDocument::fromJson(text.toUtf8()).object();
    }

    // Only the current account metadata. Neither provider configurations nor
    // unknown fields preserved for an unloaded provider belong in defaults.
    bool selectAccounts(QJsonObject& rows, QSet<QString>& live)
    {
        const auto key = QString(ProviderAccountsKey);
        if (!rows.contains(key))
            return true;
        auto list = object(rows.value(key).toString());
        if (list["format"].toInt() != 2 || !list["accounts"].isArray())
            return false;
        QJsonArray accounts;
        for (const auto& value : list["accounts"].toArray()) {
            const auto row = value.toObject();
            const auto id = row["id"].toString();
            if (QUuid(id).isNull() || live.contains(id) || rows.contains(Removed + id))
                return false;
            live.insert(id);
            QJsonObject saved;
            for (const auto field : { "id", "module", "key", "group", "label", "detail", "enabled", "origins",
                     "lastUsed", "activationFamily", "activationIdentity" })
                saved.insert(field, row.value(field));
            accounts.append(saved);
        }
        QJsonObject saved { { "format", 2 }, { "accounts", accounts } };
        for (const auto field : { "activationOptions", "startup", "lanApproved" })
            saved.insert(field, list.value(field));
        rows.insert(key, encode(saved));
        return true;
    }

    // Copy only known local settings. A confirmed replica can be fetched again.
    // In particular settingsSync/audioFilterRecovery contains a device secret.
    QJsonObject localSettings(const QJsonObject& rows)
    {
        QJsonObject result;
        const auto account = rows[SyncAccount].toString();
        const auto ledgerKey = u"settingsSync/state/"_s + account;
        const auto ledger = object(rows[ledgerKey].toString());
        const auto keys = ledger["keys"].toObject();
        const auto remote = ledger["replica"]["entries"].toObject();
        // An unsent edit needs its original stamp and the value it was
        // compared with. Leave confirmed keys and the audio library behind.
        QJsonObject pending, baseline;
        for (auto it = keys.begin(); it != keys.end(); ++it) {
            const auto *spec = findSettingSpec(it.key());
            if (spec && spec->syncPolicy != SettingSyncPolicy::Never && it.value().toObject().contains("intent")) {
                auto row = it.value().toObject();
                // A provider's own preference has no stamp. If it changed since,
                // ask instead of letting an edit from an old copy replace it.
                if (row.value("backend").toString() == "native")
                    row.insert("bootstrap", true);
                pending.insert(it.key(), row);
                baseline.insert(it.key(), remote.value(it.key()));
            }
        }
        if (!account.isEmpty() && !pending.isEmpty() && ledger["format"].toInt() == 1)
            result.insert(ledgerKey,
                encode({ { "format", 1 }, { "counter", ledger["counter"] }, { "keys", pending },
                    { "replica", QJsonObject { { "format", 1 }, { "entries", baseline } } } }));
        const auto overrides = object(rows["settingsSync/overrides"].toString())[account].toObject();
        for (const auto& key : SettingsController::localSettingKeys()) {
            const auto status = keys[key].toObject();
            if (rows["settingsSync/enabled"].toString() != "false" && overrides[key].toBool(true)
                && !status["bootstrap"].toBool(true) && !status.contains("intent") && remote.contains(key))
                continue;
            result.insert(key, rows.value(key));
        }
        for (const auto field :
            { "settingsSync/enabled", "settingsSync/accountId", "settingsSync/overrides", "providers/approvals/1" })
            result.insert(field, rows.value(field));
        return result;
    }
} // namespace

QByteArray StateCopy::readHeader(QString& notice)
{
    const auto bytes = store->read();
    if (bytes.startsWith("S") && !bytes.startsWith("S1")) {
        notice = u"Spool could not read the saved copy. Another version may have written it."_s;
        store.reset();
        return {};
    }
    return bytes;
}

QVariantMap StateCopy::read(QString& notice, const QString& expected)
{
    const auto bytes = readHeader(notice);
    if (bytes.isEmpty())
        return {};
    const auto marker = QString::fromLatin1(bytes.mid(2, 32).toHex());
    if (!expected.isEmpty() && marker != expected)
        return {};
    notice = u"Spool could not recover its saved data."_s;
    if (!bytes.startsWith("S1") || bytes.size() < 38 || bytes.size() > MaxCopy)
        return {};
    const auto compressed = QByteArrayView(bytes).sliced(34);
    if (digest(compressed) != QByteArrayView(bytes).sliced(2, 32)
        || qFromBigEndian<quint32>(compressed.data()) > MaxJson)
        return {};
    const auto json = qUncompress(bytes.mid(34));
    auto rows = QJsonDocument::fromJson(json).object();
    QSet<QString> live;
    if (json.size() != qFromBigEndian<quint32>(compressed.data()) || rows.isEmpty() || !selectAccounts(rows, live))
        return {};
    for (auto it = rows.begin(); it != rows.end(); ++it)
        if (!it.value().isString() || (it.key().startsWith(Removed) && QUuid(it.key().sliced(Removed.size())).isNull()))
            return {};
    history = object(rows.take(History).toString());
    notice.clear();
    if (history["version"].toInt() == 1) {
        // The history page may be opening the file at the same moment.
        const auto file = StateFile::open(historyPath, 1, 0, 1000);
        if (file.status == StateFile::Status::Missing && !file.save(history))
            notice = u"Spool could not recover its saved data."_s;
    }
    // A live database may have lost just the history file.
    if (!expected.isEmpty())
        return {};
    tracks = QJsonDocument::fromJson(rows.take(Tracks).toString().toUtf8()).array();
    rows.insert(Marker, marker);
    return rows.toVariantMap();
}

bool StateCopy::restoreTracks(const QSqlDatabase& database) const
{
    if (tracks.isEmpty())
        return true;
    QSqlQuery query(database);
    if (!query.exec(u"BEGIN"_s)
        || !query.prepare(u"INSERT INTO series_track_preferences "
                          "(account_id,series_id,kind,track_key,occurrence,forced) VALUES (?,?,?,?,?,?)"_s))
        return false;
    for (const auto& value : tracks) {
        const auto row = value.toArray();
        if (row.size() != 6)
            return false;
        for (int i = 0; i < 6; ++i)
            query.bindValue(i, row[i].toVariant());
        if (!query.exec())
            return false;
    }
    return query.exec(u"COMMIT"_s);
}

bool StateCopy::save(const QSqlDatabase& database, Save mode)
{
    QSqlQuery query(database);
    QJsonObject rows, essential;
    const bool selected = query.exec(u"SELECT key,value FROM kv"_s);
    while (selected && query.next()) {
        const auto key = query.value(0).toString();
        rows.insert(key, query.value(1).toString());
        if (key.startsWith(Removed) || key == ProviderAccountsKey || key == "client/deviceId"
            || key == "state/accountSaved")
            essential.insert(key, rows.value(key));
    }
    // A failed snapshot says nothing about the last good copy. Only a
    // removal makes that copy unsafe to keep.
    const bool complete = selected && !query.lastError().isValid();
    if (!complete && mode != Save::Removal)
        return false;
    QSet<QString> live;
    const bool valid = complete && selectAccounts(essential, live);
    query.finish();
    if (!live.contains(rows[SyncAccount].toString()))
        rows.remove(SyncAccount);
    // A play queued before removal can reach SQLite after the removal commits but before cleanup runs.
    for (const QString& key : { QString(PlayOutboxKey), QString(ServerOverridesKey), QString(VersionChoicesKey),
             u"settingsSync/overrides"_s }) {
        if (!rows.contains(key))
            continue;
        auto grouped = object(rows[key].toString());
        for (const auto& id : grouped.keys())
            if (!live.contains(id))
                grouped.remove(id);
        rows.insert(key, encode(grouped));
    }
    auto immediate = essential;
    immediate.insert(QString(PlayOutboxKey), rows.value(QString(PlayOutboxKey)));
    // Periodic network measurements rewrite the account row during playback.
    // They must not flush a pending preference change along with them.
    const auto current = digest(QJsonDocument(immediate).toJson(QJsonDocument::Compact));
    if (mode == Save::Immediate && current == immediateDigest)
        return true;
    QJsonArray selections;
    qsizetype textSize = 0;
    bool selectedTracks = query.exec(u"SELECT account_id,series_id,kind,track_key,occurrence,forced "
                                     "FROM series_track_preferences ORDER BY account_id,series_id,kind"_s);
    while (selectedTracks && query.next()) {
        if (!live.contains(query.value(0).toString()))
            continue;
        QJsonArray row;
        for (int i = 0; i < 4; ++i) {
            const auto text = query.value(i).toString();
            textSize += text.size();
            row.append(text);
        }
        row.append(query.value(4).toInt());
        row.append(query.value(5).toInt());
        selections.append(row);
        // Once the text alone exceeds the JSON budget this tier cannot fit.
        if (textSize > MaxJson)
            break;
    }
    selectedTracks = selectedTracks && !query.lastError().isValid();
    query.finish();
    if (!selectedTracks && mode != Save::Removal)
        return false;
    immediateDigest = current;
    auto copy = localSettings(rows);
    for (auto it = immediate.begin(); it != immediate.end(); ++it)
        copy.insert(it.key(), it.value());

    if (selectedTracks && !selections.isEmpty())
        copy.insert(Tracks, QString::fromUtf8(QJsonDocument(selections).toJson(QJsonDocument::Compact)));
    const auto file = StateFile::read(historyPath, 1);
    // An unreadable file says nothing about the last good history.
    if (file.status == StateFile::Status::Ready)
        history = file.root;
    if (history["version"].toInt() == 1) {
        QJsonArray entries;
        for (const auto& entry : history["entries"].toArray()) {
            const auto row = entry.toObject();
            if (!live.contains(row["accountId"].toString()))
                continue;
            QJsonObject saved;
            for (const auto field : { "accountId", "itemId", "title", "series", "episode", "artworkId", "artworkTag",
                     "positionTicks", "durationTicks", "completed", "watchedAt" })
                saved.insert(field, row.value(field));
            // Some sources use a picture's address, which can hold a personal key.
            if (saved.value("artworkTag").toString().contains("://"))
                saved.remove("artworkTag");
            entries.append(saved);
        }
        history = { { "version", 1 }, { "entries", entries } };
        if (!entries.isEmpty())
            copy.insert(History, encode(history));
    }

    // The marker belongs to the removal transaction too. If neither writing
    // nor clearing worked, the next open must retry before accepting changes.
    const auto mark = [&](const QString& value) {
        if (!query.prepare(u"INSERT OR REPLACE INTO kv(key,value) VALUES(?,?)"_s))
            return false;
        query.addBindValue(Marker);
        query.addBindValue(value);
        return query.exec();
    };
    // The defaults domain can fill before we reach MaxCopy. Retry smaller
    // snapshots there too, keeping pending plays and accounts until last.
    const auto marker = rows[Marker].toString();
    for (int tier = 0; valid && tier < 5; ++tier) {
        if (tier == 1 && copy.take(Tracks).isUndefined())
            continue;
        if (tier == 2 && copy.take(History).isUndefined())
            continue;
        if (tier == 3)
            copy = immediate;
        else if (tier == 4)
            copy = essential;
        if (copy.isEmpty())
            break;
        const auto json = QJsonDocument(copy).toJson(QJsonDocument::Compact);
        if (json.size() > MaxJson)
            continue;
        const auto compressed = qCompress(json);
        const auto hash = digest(compressed);
        const auto data = "S1"_ba + hash + compressed;
        if (data.size() > MaxCopy)
            continue;
        // After a refused write only the store knows whether it still holds this copy.
        if (marker == QString::fromLatin1(hash.toHex()) && (rows.contains(Marker) || store->read() == data))
            return true;
        if (store->write(data))
            return mark(QString::fromLatin1(hash.toHex())) && tier == 0;
        rows.remove(Marker); // The store may have accepted the bytes but failed to flush.
    }
    if (valid && copy.isEmpty() && !rows.contains(Marker))
        return true;
    if (!complete || rows.value(Marker).toString() != "cleared")
        mark(store->write({}) ? u"cleared"_s : u"stale"_s);
    immediateDigest.clear();
    return false;
}

} // namespace Spool
