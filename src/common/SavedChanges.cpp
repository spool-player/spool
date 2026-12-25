#include "common/SavedChanges.h"

#include <QJsonDocument>

namespace Spool::SavedChanges {

QStringList apply(QStringList saved, const QStringList& before, const QStringList& now)
{
    saved.removeIf([&](const QString& entry) { return before.contains(entry) && !now.contains(entry); });
    for (const auto& entry : now)
        if (!before.contains(entry) && !saved.contains(entry))
            saved.append(entry);
    return saved;
}

QJsonObject apply(QJsonObject saved, const QJsonObject& before, const QJsonObject& now, bool nested)
{
    for (const auto& key : before.keys() + now.keys()) {
        auto value = now.value(key);
        if (value == before.value(key))
            continue;
        // An entry another window took out gets only the fields that changed here.
        if (const auto held = saved.value(key);
            nested && (value.isObject() || value.isUndefined()) && (held.isObject() || before.value(key).isObject()))
            value = apply(held.toObject(), before.value(key).toObject(), value.toObject(), true);
        if (value.isUndefined() || (value.isObject() && !now.contains(key) && value.toObject().isEmpty()))
            saved.remove(key);
        else
            saved.insert(key, value);
    }
    return saved;
}

QJsonArray apply(const QJsonArray& saved, const QJsonArray& before, const QJsonArray& now)
{
    const auto id = [](const QJsonValue& row) { return row.toObject().value(QStringLiteral("id")).toString(); };
    const auto byId = [&](const QJsonArray& rows) {
        QJsonObject entries;
        for (const auto& row : rows)
            entries.insert(id(row), row);
        return entries;
    };
    auto entries = apply(byId(saved), byId(before), byId(now));
    QJsonArray rows;
    for (const auto& source : { saved, now })
        for (const auto& row : source)
            if (const auto entry = entries.take(id(row)); entry.isObject())
                rows.append(entry);
    return rows;
}

std::function<std::optional<QString>(const QString&)> Object::save(const QJsonObject& now) const
{
    return [before = m_before, now](const QString& stored) {
        const auto document = QJsonDocument::fromJson(stored.toUtf8());
        const auto next = document.isObject() ? apply(document.object(), *before, now, true) : now;
        *before = now;
        return QString::fromUtf8(QJsonDocument(next).toJson(QJsonDocument::Compact));
    };
}

} // namespace Spool::SavedChanges
