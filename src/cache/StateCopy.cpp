#include "StateCopy.h"

#include "../app/SettingsController.h"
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
        const auto ledger = object(rows[u"settingsSync/state/"_s + account].toString());
        const auto keys = ledger["keys"].toObject();
        const auto remote = ledger["replica"]["entries"].toObject();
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

QVariantMap StateCopy::read(QString& notice)
{
    const auto bytes = readHeader(notice);
    if (bytes.isEmpty())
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
    rows.insert(Marker, QString::fromLatin1(bytes.mid(2, 32).toHex()));
    notice.clear();
    return rows.toVariantMap();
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
    for (const QString& key : { QString(PlayOutboxKey), QString(ServerOverridesKey), u"settingsSync/overrides"_s }) {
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
    immediateDigest = current;
    auto copy = localSettings(rows);
    for (auto it = immediate.begin(); it != immediate.end(); ++it)
        copy.insert(it.key(), it.value());

    // The marker belongs to the removal transaction too. If neither writing
    // nor clearing worked, the next open must retry before accepting changes.
    const auto mark = [&](const QString& value) {
        if (!query.prepare(u"INSERT OR REPLACE INTO kv(key,value) VALUES(?,?)"_s))
            return false;
        query.addBindValue(Marker);
        query.addBindValue(value);
        return query.exec();
    };
    for (int tier = 0; valid && tier < 3; ++tier) {
        if (tier == 1)
            copy = immediate;
        else if (tier == 2)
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
        if (rows[Marker].toString() == QString::fromLatin1(hash.toHex()))
            return true;
        if (store->write(data))
            return mark(QString::fromLatin1(hash.toHex())) && tier == 0;
        rows.remove(Marker); // The store may have accepted the bytes but failed to flush.
        break;
    }
    if (valid && copy.isEmpty() && !rows.contains(Marker))
        return true;
    if (!complete || rows.value(Marker).toString() != "cleared")
        mark(store->write({}) ? u"cleared"_s : u"stale"_s);
    immediateDigest.clear();
    return false;
}

} // namespace Spool
