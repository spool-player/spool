#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>
#include <optional>

// Several windows can run on one data folder, each with its own copy of what it
// read at its start. So a save starts from what is saved now and changes only
// what differs between `before`, as this window last read or saved it, and
// `now`, as it holds it. The rest is another window's.
namespace Spool::SavedChanges {

QStringList apply(QStringList saved, const QStringList& before, const QStringList& now);
// `nested`: an entry that is an object itself is compared field by field.
QJsonObject apply(QJsonObject saved, const QJsonObject& before, const QJsonObject& now, bool nested = false);
// Rows are told apart by their "id".
QJsonArray apply(const QJsonArray& saved, const QJsonArray& before, const QJsonArray& now);

// A JSON object under one settings key.
class Object {
public:
    // What this window holds after reading it.
    void read(const QJsonObject& now)
    {
        m_before = std::make_shared<QJsonObject>(now);
    }
    // The change for DatabaseManager that saves `now`. A save that fails is the
    // session's last, so what is compared with need not wait for the commit.
    std::function<std::optional<QString>(const QString&)> save(const QJsonObject& now) const;

private:
    // Once read, only the database thread uses it.
    std::shared_ptr<QJsonObject> m_before = std::make_shared<QJsonObject>();
};

} // namespace Spool::SavedChanges
