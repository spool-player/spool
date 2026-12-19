#pragma once

#include <QJsonObject>
#include <QString>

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

    static constexpr qint64 MaxSize = 16 * 1024 * 1024;
    static constexpr int MaxSetAside = 3;

    // Reads path, whose "version" may be 1 to newestVersion. A file that is not
    // such a document is renamed "<name>.unreadable-<UTC time>". Call it again
    // before each write: another Spool may have saved in the meantime.
    static StateFile open(const QString& path, int newestVersion);
};

} // namespace Spool
