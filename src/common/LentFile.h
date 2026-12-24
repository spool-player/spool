#pragma once

#include <QByteArray>
#include <QFile>
#include <QString>
#include <QUrl>

#include <memory>

namespace Spool {

// A file another app lends this one: what is behind an Android content
// address, or on iOS a path that is open to Spool while the file is held.
// Some can be opened only once and all may be slow to answer, so a worker
// opens it, once, and whoever needs it next is handed the open file.
struct LentFile {
    QUrl url;
    // What its owner calls it; a content address says nothing.
    QString name;
    // Belongs to no thread, so whoever holds it last may close it.
    std::shared_ptr<QFile> file;

    explicit operator bool() const
    {
        return file != nullptr;
    }
    // What mpv opens while the file is held.
    QByteArray location() const;

    static bool is(const QUrl& url);
    // Waits for the app that lends the file. Without a file if it cannot be read.
    static LentFile open(const QUrl& url);
};

} // namespace Spool
