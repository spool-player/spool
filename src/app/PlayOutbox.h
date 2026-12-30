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
#include <memory>
#include <optional>
#include <vector>

namespace Spool {

class DatabaseManager;
class FileLock;
class SourceHub;
class UserItemStateController;
class MovieItem;
struct PlaybackPlace;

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
    // A checkpoint belongs to a running stream until its stop replaces it.
    void add(PastPlay play, quint64 reportId = 0, bool checkpoint = false);
    bool pending(const QString& id)
    {
        return (m_database && !m_loaded) || entryOf(id) != m_entries.end()
            || entryOf(id, Mark::Played) != m_entries.end();
    }
    void remove(const QString& itemId);
    // Hearts and watched marks can both wait for the same title.
    enum class Mark { None, Played, Favorite };
    bool disconnected(const QString& account) const;
    bool hasMark(const QString& itemId) const;
    // Only for the next start, while the mark is on its way to its source.
    std::shared_ptr<FileLock> lockMark(const QString& itemId);
    void saveMark(const QString& itemId, Mark mark, bool value, qint64 at);
    void keepMark(const QString& itemId, Mark mark, bool value, qint64 at);
    void clearMark(const QString& itemId, Mark mark);
    // A live retry must give way to the same changes as a saved stop.
    QCoro::Task<PlaybackPlace> checkPlace(PastPlay play, bool newPause, bool once = false);
    // The same for a title about to go on. A downloaded copy is looked up at
    // its `origin`, which has not been told of this play yet. A server is asked
    // once, and one known to be out of reach not at all for a copy that plays
    // without it.
    QCoro::Task<PlaybackPlace> lookElsewhere(PastPlay play, QString origin);
    // The viewer has seen this place of a downloaded copy's `origin` and goes
    // on. What is watched from here on follows it.
    void follow(const QString& origin, const PastPlay::Known& held);
    QCoro::Task<void> rememberStop(QString itemId, qint64 ticks);
    // Tells every source that can be asked now.
    void send();
    // Nothing is sent while something plays, whose own play may still be here.
    void setHeld(bool held);
    // As Spool ends: waits for the last save, a second at most in all. A disk
    // that hangs must keep neither the window open nor the stop from its source.
    void finishSaving();

signals:
    // The source has this play, or something newer, or will never take it.
    void markDeferred();
    void markRefused(const QString& error);
    void settled(const QString& itemId, quint64 reportId);

private:
    friend struct PlayOutboxTestAccess;
    struct Entry {
        QString account;
        PastPlay play;
        quint64 reportId = 0;
        bool checkpoint = false;
        qint64 futureSince = 0;
        Mark mark = Mark::None;
        bool value = false;
    };

    void load(const QVariantMap& values);
    void save();
    bool prune();
    QCoro::Task<void> sendAll();
    QCoro::Task<void> sendAccount(const QString& account, const std::vector<Entry>& entries, bool dated);
    // False when its source failed on this mark, but may take others.
    QCoro::Task<bool> tellMark(const Entry& entry);
    QCoro::Task<void> tellDated(const QString& account, std::vector<PastPlay> plays);
    enum class Read { Skipped, Send, Settled, Missing, Forbidden };
    QCoro::Task<Read> check(const Entry& entry);
    QCoro::Task<void> tell(const QString& account, const PastPlay& play);
    QString lockPath(const QString& itemId, bool mark = false) const;
    // It is still the latest of its item, and nothing here is in its way.
    bool mayTell(const PastPlay& play, Mark mark = Mark::None) const;
    // Its source holds what it held as the play began, or an older play.
    bool leadsOver(const Entry& entry, const MovieItem& held, qint64 offset) const;
    std::vector<Entry>::iterator entryOf(const QString& itemId, Mark mark = Mark::None);
    void settle(const PastPlay& play, Mark mark = Mark::None);
    // Its source took nothing: asks again after a pause, longer each time.
    void postpone(const QString& account);

    DatabaseManager *m_database;
    SourceHub *m_sources;
    UserItemStateController *m_itemState;
    // Before the download that plays, by item.
    QHash<QString, PastPlay::Known> m_before;
    qint64 m_retryOpeningReadAt = 0;
    // Oldest first within an account, refused lookups moved to the back.
    std::vector<Entry> m_entries;
    // The same as this window last read or saved them. Another window's plays
    // stay in the file for that window, or for the next start.
    std::vector<Entry> m_saved;
    QFuture<bool> m_lastSave;
    std::optional<QDeadlineTimer> m_lastSaveLimit;
    QString m_playing;
    std::shared_ptr<FileLock> m_playLock;
    QHash<QString, std::weak_ptr<FileLock>> m_markLocks;
    QTimer m_retry;
    std::function<qint64()> m_wallNow;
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
