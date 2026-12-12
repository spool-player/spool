#include "AudioLibrarySync.h"

#include "../player/AudioFilters.h"

#include <QCollator>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>

#include <algorithm>

namespace Spool::AudioLibrarySync {
namespace {
    namespace Doc = SettingsSyncDocument;
    const QString ChainPrefix = QStringLiteral("chain/");
    const QString OutputPrefix = QStringLiteral("output/");
    const QString StackKey = QStringLiteral("stack");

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

    QJsonArray stackRows(const QJsonValue& stack, const QSet<QString>& chains)
    {
        QJsonArray rows;
        for (const auto& row : stack.toArray())
            if (chains.contains(row.toObject().value(QStringLiteral("id")).toString()))
                rows.append(row);
        return rows;
    }
}

Parts split(const QString& profile)
{
    Parts parts;
    const auto object = root(profile);
    for (const auto& value : object.value(QStringLiteral("filters")).toArray()) {
        const auto filter = value.toObject();
        parts.library.insert(ChainPrefix + filter.value(QStringLiteral("id")).toString(), filter.toVariantMap());
    }
    parts.library.insert(StackKey, object.value(QStringLiteral("default")).toArray().toVariantList());
    const auto outputs = object.value(QStringLiteral("outputs")).toObject();
    for (auto it = outputs.cbegin(); it != outputs.cend(); ++it)
        parts.device.insert(OutputPrefix + it.key(), it.value().toObject().toVariantMap());
    return parts;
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

Entries pruned(Entries entries)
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

std::optional<QString> compose(
    const Entries& library, const std::optional<Entries>& device, const QString& local, QString& error)
{
    const auto localRoot = root(local);
    QStringList localOrder;
    QMap<QString, QJsonObject> localFilters;
    for (const auto& value : localRoot.value(QStringLiteral("filters")).toArray()) {
        const auto id = value.toObject().value(QStringLiteral("id")).toString();
        localOrder.append(id);
        localFilters.insert(id, value.toObject());
    }

    QList<QJsonObject> filters;
    QSet<QString> chains;
    for (auto it = library.cbegin(); it != library.cend(); ++it) {
        if (!it.key().startsWith(ChainPrefix) || tombstone(*it))
            continue;
        auto object = QJsonObject::fromVariantMap(it->value.toMap());
        const auto id = it.key().mid(ChainPrefix.size());
        QString rejected;
        if (object.value(QStringLiteral("id")).toString() != id || !object.value(QStringLiteral("starred")).isBool()
            || !AudioFilters::Filter::fromDefinition(object, rejected)) {
            // A version this device rejects never replaces the one it has.
            if (!localFilters.contains(id))
                continue;
            object = localFilters.value(id);
        }
        filters.append(object);
        chains.insert(id);
    }
    QCollator collator;
    std::stable_sort(filters.begin(), filters.end(), [&](const QJsonObject& left, const QJsonObject& right) {
        const auto leftIndex = localOrder.indexOf(left.value(QStringLiteral("id")).toString());
        const auto rightIndex = localOrder.indexOf(right.value(QStringLiteral("id")).toString());
        if (leftIndex >= 0 || rightIndex >= 0)
            return rightIndex < 0 || (leftIndex >= 0 && leftIndex < rightIndex);
        return collator.compare(
                   left.value(QStringLiteral("name")).toString(), right.value(QStringLiteral("name")).toString())
            < 0;
    });

    QJsonArray filterArray;
    for (const auto& filter : std::as_const(filters))
        filterArray.append(filter);
    const auto stack = library.constFind(StackKey);
    const auto defaultStack = stack != library.cend() && !tombstone(*stack)
        ? stackRows(QJsonValue::fromVariant(stack->value), chains)
        : QJsonArray {};

    QJsonObject outputs;
    if (device) {
        for (auto it = device->cbegin(); it != device->cend(); ++it) {
            if (!it.key().startsWith(OutputPrefix) || tombstone(*it))
                continue;
            auto output = QJsonObject::fromVariantMap(it->value.toMap());
            output.insert(QStringLiteral("stack"), stackRows(output.value(QStringLiteral("stack")), chains));
            outputs.insert(it.key().mid(OutputPrefix.size()), output);
        }
    } else {
        const auto localOutputs = localRoot.value(QStringLiteral("outputs")).toObject();
        for (auto it = localOutputs.cbegin(); it != localOutputs.cend(); ++it) {
            auto output = it.value().toObject();
            output.insert(QStringLiteral("stack"), stackRows(output.value(QStringLiteral("stack")), chains));
            outputs.insert(it.key(), output);
        }
    }

    const auto composed = QString::fromUtf8(
        QJsonDocument(QJsonObject { { QStringLiteral("format"), 2 }, { QStringLiteral("filters"), filterArray },
                          { QStringLiteral("default"), defaultStack }, { QStringLiteral("outputs"), outputs } })
            .toJson(QJsonDocument::Compact));
    const auto profile = AudioFilters::decodeProfile(composed, error);
    if (!profile)
        return std::nullopt;
    return AudioFilters::encodeProfile(*profile);
}

QString normalized(const QString& profile)
{
    QString error;
    const auto decoded = AudioFilters::decodeProfile(profile, error);
    return decoded ? AudioFilters::encodeProfile(*decoded) : QString();
}

bool sameLibrary(const QString& left, const QString& right)
{
    const auto leftParts = split(normalized(left)).library;
    const auto rightParts = split(normalized(right)).library;
    return bytes(leftParts) == bytes(rightParts);
}

} // namespace Spool::AudioLibrarySync
