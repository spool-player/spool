#pragma once

#include "../provider/UserItemStateSink.h"

#include <QCoroTask>

#include <QDeadlineTimer>
#include <QFuture>
#include <QHash>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantMap>

#include <functional>
#include <vector>

namespace Spool {

class DatabaseManager;
class SourceHub;
class UserItemStateController;
class MovieItem;

// The plays a source has yet to hear of, kept across restarts: a film watched
// offline, or a last report that did not get through. The latest play of an
// item replaces an earlier one. Each is told to its source once that answers,
// unless the item was played or marked elsewhere since. In doubt the source is
// right: another device can still write between the look at it and the write.
class PlayOutbox final : public QObject {
    Q_OBJECT

public:
    PlayOutbox(
        DatabaseManager *database, SourceHub *sources, UserItemStateController *itemState, QObject *parent = nullptr);

    // A download of these items opens: asks what their source holds before.
    void begin(const QStringList& itemIds);
    // `reportId`: the stop report this play could not be told with, if any.
    void add(PastPlay play, quint64 reportId = 0);
    void remove(const QString& itemId);
    // Tells every source that can be asked now.
    void send();
    // Nothing is sent while something plays, whose own play may still be here.
    void setHeld(bool held);
    void finishSaving()
    {
        m_lastSave.waitForFinished();
    }

signals:
    // The source has this play, or something newer, or will never take it.
    void settled(const QString& itemId, quint64 reportId);

private:
    friend struct PlayOutboxTestAccess;
    struct Entry {
        QString account;
        PastPlay play;
        quint64 reportId = 0;
    };

    void load(const QVariantMap& values);
    void save();
    bool prune();
    QCoro::Task<void> sendAll();
    // Whether the source answered for any of them.
    QCoro::Task<bool> tellDated(const QString& account, const std::vector<Entry>& entries);
    QCoro::Task<void> tell(PastPlay play);
    // It is still the latest of its item, and nothing here is in its way.
    bool mayTell(const PastPlay& play) const;
    // Its source holds what it held as the play began, or an older play.
    bool leadsOver(const PastPlay& play, const MovieItem& held) const;
    std::vector<Entry>::iterator entryOf(const QString& itemId);
    void settle(const PastPlay& play);
    // Its source took nothing: asks again after a pause, longer each time.
    void postpone(const QString& account);

    DatabaseManager *m_database;
    SourceHub *m_sources;
    UserItemStateController *m_itemState;
    // Before the download that plays, by item.
    QHash<QString, PastPlay::Known> m_before;
    // Oldest first within an account.
    std::vector<Entry> m_entries;
    // The same as this window last read or saved them. Another window's plays
    // stay in the file for that window, or for the next start.
    std::vector<Entry> m_saved;
    QFuture<bool> m_lastSave;
    QTimer m_retry;
    std::function<qint64()> m_now = [] { return QDeadlineTimer::current().deadline(); };
    struct Pause {
        int ms = 0;
        qint64 until = 0;
        QString resumeAt;
    };
    // By account, while it keeps failing.
    QHash<QString, Pause> m_pauses;
    bool m_sending = false;
    bool m_sendAgain = false;
    bool m_held = false;
    // What is saved has been read. Until then nothing may replace it.
    bool m_loaded = false;
};

} // namespace Spool
