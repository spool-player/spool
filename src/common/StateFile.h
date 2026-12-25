#pragma once

#include <QJsonObject>
#include <QLockFile>
#include <QString>

#include <memory>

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

    // The store must not write its file for the rest of the session.
    bool locked() const
    {
        return status == Status::Newer || status == Status::Unavailable;
    }

    // Far more than any list Spool writes: 20,000 downloads take about 60 MB.
    static constexpr qint64 MaxSize = 256 * 1024 * 1024;
    static constexpr int MaxSetAside = 3;

    // Reads path, whose "version" may be 1 to newestVersion. A file that is not
    // such a document is renamed "<name>.unreadable-<UTC time>". Call it again
    // before each write: another Spool may have saved in the meantime.
    // unversioned is the version of a document without one, for a store that
    // was written before it had versions; 0 means there is no such document.
    static StateFile open(const QString& path, int newestVersion, int unversioned = 0);

    // Hold it from open() to the end of the write, so that no other window
    // saves in between. Where it cannot be had, the save goes on without it.
    static std::unique_ptr<QLockFile> lock(const QString& path);
};

} // namespace Spool
