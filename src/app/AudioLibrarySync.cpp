#include "AudioLibrarySync.h"

#include "../player/AudioFilters.h"

#include <QCollator>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageAuthenticationCode>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

namespace Spool::AudioLibrarySync {
namespace {
    namespace Doc = SettingsSyncDocument;
    namespace Filters = AudioFilters;
    const QString ChainPrefix = QStringLiteral("chain/");
    const QString OutputPrefix = QStringLiteral("output/");
    const QString StackKey = QStringLiteral("stack");
    const QString IdKey = QStringLiteral("id");

    QJsonObject root(const QString& profile)
    {
        return QJsonDocument::fromJson(profile.toUtf8()).object();
    }

    QByteArray bytes(const QVariant& value)
    {
        return QJsonDocument(QJsonArray { QJsonValue::fromVariant(value) }).toJson(QJsonDocument::Compact);
    }

    bool tombstone(const Doc::Entry& entry)
    {
        return entry.value.isNull();
    }

    QVariantList rowsOf(const QString& key, const QVariant& part)
    {
        return key == StackKey ? part.toList() : part.toMap().value(StackKey).toList();
    }

    QVariant withRows(const QString& key, const QVariant& part, const QVariantList& rows)
    {
        if (key == StackKey)
            return rows;
        auto object = part.toMap();
        object.insert(StackKey, rows);
        return object;
    }

    Filters::Stack stackOf(const QVariantList& rows, const QSet<QString>& chains)
    {
        Filters::Stack stack;
        QSet<QString> seen;
        for (const auto& value : rows) {
            const auto row = value.toMap();
            const auto id = row.value(IdKey).toString();
            if (!chains.contains(id) || seen.contains(id))
                continue;
            seen.insert(id);
            const auto enabled = row.value(QStringLiteral("enabled"));
            stack.entries.append({ id, enabled.metaType().id() == QMetaType::Bool && enabled.toBool() });
        }
        return stack;
    }

    void removeRows(Filters::Profile& profile, const QString& id)
    {
        const auto drop = [&id](Filters::Stack& stack) {
            stack.entries.removeIf([&id](const auto& entry) { return entry.id == id; });
        };
        drop(profile.defaultStack);
        for (auto& stack : profile.outputs)
            drop(stack);
    }
}

QString outputDigest(const QString& output, const QString& salt)
{
    const auto mac = QMessageAuthenticationCode::hash(
        output.toUtf8(), QByteArray::fromHex(salt.toLatin1()), QCryptographicHash::Sha256);
    return QString::fromLatin1(mac.toHex().left(32));
}

Parts split(const QString& profile, const QString& salt)
{
    Parts parts;
    const auto object = root(profile);
    for (const auto& value : object.value(QStringLiteral("filters")).toArray()) {
        const auto filter = value.toObject();
        parts.library.insert(ChainPrefix + filter.value(IdKey).toString(), filter.toVariantMap());
    }
    parts.library.insert(StackKey, object.value(QStringLiteral("default")).toArray().toVariantList());
    if (salt.isEmpty())
        return parts;
    const auto outputs = object.value(QStringLiteral("outputs")).toObject();
    for (auto it = outputs.cbegin(); it != outputs.cend(); ++it)
        parts.device.insert(OutputPrefix + outputDigest(it.key(), salt),
            QVariantMap { { StackKey, it.value().toObject().value(StackKey).toArray().toVariantList() } });
    return parts;
}

QVariantMap uploadable(
    const QVariantMap& parts, const QVariantMap& composed, const Entries& replica, const QVariantMap& composedLibrary)
{
    QSet<QString> composedChains;
    for (auto it = composedLibrary.cbegin(); it != composedLibrary.cend(); ++it)
        if (it.key().startsWith(ChainPrefix))
            composedChains.insert(it.key().mid(ChainPrefix.size()));
    const auto live = [&replica](const QString& id) {
        const auto entry = replica.constFind(ChainPrefix + id);
        return entry != replica.cend() && !tombstone(*entry);
    };

    auto result = parts;
    for (auto it = parts.cbegin(); it != parts.cend(); ++it) {
        if (it.key() != StackKey && !it.key().startsWith(OutputPrefix))
            continue;
        const auto stored = replica.constFind(it.key());
        if (stored == replica.cend() || tombstone(*stored))
            continue;
        const auto remoteRows = rowsOf(it.key(), stored->value);
        QHash<QString, QVariantMap> remote;
        for (const auto& row : remoteRows)
            remote.insert(row.toMap().value(IdKey).toString(), row.toMap());
        QHash<QString, QVariantMap> previous;
        for (const auto& row : rowsOf(it.key(), composed.value(it.key())))
            previous.insert(row.toMap().value(IdKey).toString(), row.toMap());

        QVariantList rows;
        for (const auto& value : rowsOf(it.key(), it.value())) {
            const auto row = value.toMap();
            const auto id = row.value(IdKey).toString();
            const bool unchanged = previous.contains(id) && bytes(previous.value(id)) == bytes(row);
            rows.append(unchanged && remote.contains(id) ? remote.value(id) : row);
        }
        // Rows for chains this device could not compose stay where they were.
        qsizetype anchor = 0;
        for (const auto& value : remoteRows) {
            const auto id = value.toMap().value(IdKey).toString();
            const auto at = std::find_if(
                rows.cbegin(), rows.cend(), [&id](const QVariant& row) { return row.toMap().value(IdKey) == id; });
            if (at != rows.cend())
                anchor = std::distance(rows.cbegin(), at) + 1;
            else if (!composedChains.contains(id) && live(id))
                rows.insert(anchor++, value);
        }
        result.insert(it.key(), withRows(it.key(), it.value(), rows));
    }
    return result;
}

Entries changes(const QVariantMap& parts, const QVariantMap& base, QString& counter)
{
    Entries result;
    const auto stamp = [&](const QString& key, const QVariant& value) {
        const auto entry = Doc::makeEntry(value, counter);
        counter = entry.clock;
        result.insert(key, entry);
    };
    for (auto it = parts.cbegin(); it != parts.cend(); ++it)
        if (!base.contains(it.key()) || bytes(base.value(it.key())) != bytes(it.value()))
            stamp(it.key(), it.value());
    for (auto it = base.cbegin(); it != base.cend(); ++it)
        if (!parts.contains(it.key()))
            stamp(it.key(), QVariant::fromValue(nullptr));
    return result;
}

Entries pruned(Entries entries, QString& counter)
{
    qsizetype tombstones = 0;
    for (auto it = entries.cbegin(); it != entries.cend(); ++it)
        tombstones += tombstone(*it);
    if (tombstones <= MaximumTombstones)
        return entries;
    entries.removeIf([](Entries::iterator entry) { return tombstone(*entry); });
    const auto renewed = Doc::makeEntry(Doc::randomNonce(), counter);
    counter = renewed.clock;
    entries.insert(QLatin1String(EpochKey), renewed);
    return entries;
}

Entries withoutRawOutputs(Entries device)
{
    static const QRegularExpression digest(QStringLiteral("^[0-9a-f]{32}$"));
    device.removeIf([](Entries::iterator entry) {
        return entry.key().startsWith(OutputPrefix) && !digest.match(entry.key().mid(OutputPrefix.size())).hasMatch();
    });
    return device;
}

QString epoch(const Entries& entries)
{
    return entries.value(QLatin1String(EpochKey)).value.toString();
}

Entries prunedOldest(Entries entries)
{
    QList<QString> tombstones;
    for (auto it = entries.cbegin(); it != entries.cend(); ++it)
        if (tombstone(*it))
            tombstones.append(it.key());
    if (tombstones.size() <= MaximumTombstones)
        return entries;
    std::sort(tombstones.begin(), tombstones.end(), [&entries](const QString& left, const QString& right) {
        return Doc::compareStamps(entries.value(left), entries.value(right)) < 0;
    });
    for (qsizetype index = 0; index < tombstones.size() - MaximumTombstones; ++index)
        entries.remove(tombstones.at(index));
    return entries;
}

std::optional<Composition> compose(const Entries& library, const std::optional<Entries>& device, const QString& local,
    const QString& salt, const QVariantMap& outputs, QString& error)
{
    QString localError;
    const auto localProfile = Filters::decodeProfile(local, localError);
    QStringList localOrder;
    QHash<QString, Filters::Filter> localFilters;
    if (localProfile) {
        for (const auto& filter : localProfile->filters) {
            localOrder.append(filter.id);
            localFilters.insert(filter.id, filter);
        }
    }

    QList<Filters::Filter> filters;
    for (auto it = library.cbegin(); it != library.cend(); ++it) {
        if (!it.key().startsWith(ChainPrefix) || tombstone(*it))
            continue;
        const auto object = QJsonObject::fromVariantMap(it->value.toMap());
        const auto id = it.key().mid(ChainPrefix.size());
        const auto starred = object.value(QStringLiteral("starred"));
        QString rejected;
        auto filter = object.value(IdKey).toString() == id && starred.isBool()
            ? Filters::Filter::fromDefinition(object, rejected)
            : std::nullopt;
        if (filter) {
            filter->id = id;
            filter->starred = starred.toBool();
        } else if (localFilters.contains(id)) {
            // A version this device rejects never replaces the one it has.
            filter = localFilters.value(id);
        } else {
            continue;
        }
        filters.append(std::move(*filter));
    }
    QCollator collator;
    std::stable_sort(filters.begin(), filters.end(), [&](const Filters::Filter& left, const Filters::Filter& right) {
        const auto leftIndex = localOrder.indexOf(left.id);
        const auto rightIndex = localOrder.indexOf(right.id);
        if (leftIndex >= 0 || rightIndex >= 0)
            return rightIndex < 0 || (leftIndex >= 0 && leftIndex < rightIndex);
        return collator.compare(left.name, right.name) < 0;
    });

    Composition result;
    if (filters.size() > Filters::MaximumChains) {
        result.leftOut += static_cast<int>(filters.size() - Filters::MaximumChains);
        for (qsizetype index = Filters::MaximumChains; index < filters.size(); ++index)
            result.leftOutNames.append(filters.at(index).name);
        filters.resize(Filters::MaximumChains);
    }
    Filters::Profile profile;
    profile.filters = filters;
    QSet<QString> chains;
    for (const auto& filter : std::as_const(profile.filters))
        chains.insert(filter.id);

    const auto stack = library.constFind(StackKey);
    if (stack != library.cend() && !tombstone(*stack))
        profile.defaultStack = stackOf(stack->value.toList(), chains);
    if (device) {
        QHash<QString, QString> keys;
        for (auto it = outputs.cbegin(); it != outputs.cend(); ++it)
            keys.insert(outputDigest(it.key(), salt), it.key());
        for (auto it = device->cbegin(); it != device->cend(); ++it) {
            const auto key = keys.value(it.key().mid(OutputPrefix.size()));
            if (!it.key().startsWith(OutputPrefix) || tombstone(*it) || key.isEmpty())
                continue;
            auto output = stackOf(it->value.toMap().value(StackKey).toList(), chains);
            output.description = outputs.value(key).toString().left(160);
            profile.outputs.insert(key, std::move(output));
        }
    } else if (localProfile) {
        for (auto it = localProfile->outputs.cbegin(); it != localProfile->outputs.cend(); ++it) {
            QVariantList rows;
            for (const auto& entry : it->entries)
                rows.append(QVariantMap { { IdKey, entry.id }, { QStringLiteral("enabled"), entry.enabled } });
            auto output = stackOf(rows, chains);
            output.description = it->description;
            profile.outputs.insert(it.key(), std::move(output));
        }
    }
    while (profile.outputs.size() > Filters::MaximumOutputStacks)
        profile.outputs.erase(std::prev(profile.outputs.end()));

    result.disabled = Filters::disableOverBudget(profile);
    while (
        !profile.filters.isEmpty() && Filters::encodeProfile(profile).toUtf8().size() > Filters::MaximumProfileBytes) {
        const auto dropped = profile.filters.takeLast();
        removeRows(profile, dropped.id);
        result.leftOutNames.append(dropped.name);
        ++result.leftOut;
    }
    error = Filters::validateProfile(profile);
    if (!error.isEmpty())
        return std::nullopt;
    result.profile = Filters::encodeProfile(profile);
    return result;
}

QString normalized(const QString& profile)
{
    QString error;
    const auto decoded = Filters::decodeProfile(profile, error);
    return decoded ? Filters::encodeProfile(*decoded) : QString();
}

bool sameLibrary(const QString& left, const QString& right)
{
    const auto leftParts = split(normalized(left)).library;
    const auto rightParts = split(normalized(right)).library;
    return bytes(leftParts) == bytes(rightParts);
}

QStringList chainIds(const QString& profile)
{
    QStringList ids;
    for (const auto& value : root(profile).value(QStringLiteral("filters")).toArray())
        ids.append(value.toObject().value(IdKey).toString());
    return ids;
}

} // namespace Spool::AudioLibrarySync
