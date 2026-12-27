#pragma once

#include "FileLock.h"

#include <QJsonObject>
#include <QString>

#include <functional>
#include <memory>
#include <utility>

class QSaveFile;

namespace Spool {

// A versioned JSON file that holds something the user would miss. Another build
// of Spool may have written it, so what this build cannot read is never
// overwritten.
struct StateFile {
    enum class Status {
        Missing, // Nothing saved yet, or the damaged file was set aside: start empty.
        Ready,
        Newer, // Written by a later Spool: left for that build.
        Unavailable, // There, but it could not be read or set aside.
    };

    Status status = Status::Missing;
    QJsonObject root;
    // Another window holds the file: this is only to read, try again shortly.
    bool busy = false;

    StateFile(Status found = Status::Missing, QJsonObject saved = {})
        : status(found)
        , root(std::move(saved))
    {
    }

    // Far more than any list Spool writes: 20,000 downloads take about 60 MB.
    static constexpr qint64 MaxSize = 256 * 1024 * 1024;
    static constexpr int MaxSetAside = 3;

    // Reads path, whose "version" may be 1 to newestVersion. unversioned is the
    // version of a document without one, for a store that was written before it
    // had versions; 0 means there is no such document.
    static StateFile read(const QString& path, int newestVersion, int unversioned = 0);

    // The same to change it: as long as this object lives, no other window can.
    // A file that is not such a document is renamed "<name>.unreadable-<UTC
    // time>". Open it again for each save: another Spool may have saved since.
    static StateFile open(
        const QString& path, int newestVersion, int unversioned = 0, int waitMs = 0, bool createDirectory = true);

    // Fails also when busy. Keep the change then, and try again.
    bool save(const QJsonObject& changed) const;

private:
    friend struct StateFileTestAccess;
    bool saveWith(const QJsonObject& changed, const std::function<bool(QSaveFile&)>& commit) const;
    bool m_damaged = false;
    QString m_path;
    std::shared_ptr<FileLock> m_lock;
};

} // namespace Spool
