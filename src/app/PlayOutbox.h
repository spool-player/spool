#pragma once

#include "../provider/UserItemStateSink.h"

#include <QCoroTask>

#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QVariantMap>

#include <vector>

namespace Spool {

class DatabaseManager;
class SourceHub;

// The plays a source has yet to hear of, kept across restarts: a film watched
// offline, or a last report that did not get through. The latest play of an
// item replaces an earlier one. Each is told to its source once that answers,
// unless the source has something newer for the item.
class PlayOutbox final : public QObject {
    Q_OBJECT

public:
    PlayOutbox(DatabaseManager *database, SourceHub *sources, QObject *parent = nullptr);

    // `reportId`: the stop report this play could not be told with, if any.
    void add(const PastPlay& play, quint64 reportId = 0);
    void remove(const QString& itemId);
    // Tells every source that can be asked now.
    void send();
    // Nothing is sent while a film plays, whose own play may still be here.
    void setHeld(bool held);

signals:
    // The source has this play, or something newer, or will never take it.
    void settled(const QString& itemId, quint64 reportId);

private:
    struct Entry {
        QString account;
        PastPlay play;
        quint64 reportId = 0;
    };

    void load(const QVariantMap& values);
    void save();
    void prune();
    void scheduleRetry();
    QCoro::Task<void> sendTo(QString account);
    QCoro::Task<void> tellUnlessNewer(QString account, PastPlay play);
    bool holds(const PastPlay& play) const;
    void settle(const PastPlay& play);

    DatabaseManager *m_database;
    SourceHub *m_sources;
    // Oldest first within an account.
    std::vector<Entry> m_entries;
    QSet<QString> m_sending;
    QTimer m_retry;
    int m_failures = 0;
    bool m_held = false;
    // What is saved has been read. Until then nothing may replace it.
    bool m_loaded = false;
};

} // namespace Spool
