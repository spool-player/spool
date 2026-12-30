#pragma once

#include <QByteArray>
#include <QCoroTask>
#include <QFuture>
#include <QHash>
#include <QJsonObject>
#include <QMetaObject>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QUrl>
#include <QVariant>

#include "../media/MediaTypes.h"

#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace Spool {

class DatabaseWorker;
struct StateCopyStore;

// The durable setting that holds every provider account. A state database
// that never stored it (nor a legacy profile) never had a sign-in, which is
// how startup tells a wrongly reset database from one the user emptied.
inline constexpr QLatin1StringView ProviderAccountsKey("providers/accounts/2");

// The plays a source has yet to hear of, by account ID.
inline constexpr QLatin1StringView PlayOutboxKey("playback/outbox/1");

// Explicit file and edition choices by local account, then scoped item or series.
inline constexpr QLatin1StringView VersionChoicesKey("playback/versionChoices/1");

// The playback settings that differ for one account, by account ID.
inline constexpr QLatin1StringView ServerOverridesKey("playback/serverOverrides-v2");

// Makes a value from the one saved now. No answer leaves that one alone.
using SettingChange = std::function<std::optional<QString>(const QString& saved)>;
using SettingChanges = QMap<QString, SettingChange>;

struct BackupAccount {
    QSet<std::pair<QString, QString>> identities;
    QList<QUrl> origins;
};
using BackupAccountOrigins = QHash<QString, BackupAccount>;

// The registry supplies the saved IDs and provider identities. The database
// adds matching IDs from damaged copies before the commit future completes.
struct AccountRemoval {
    QStringList ids;
    QSet<std::pair<QString, QString>> identities;
    // Viewers the committed list names, those another window added included.
    QSet<QString> live;
    // Viewers still named in a damaged copy once the removal commits.
    BackupAccountOrigins backedUp;
};

struct StartupState {
    QString deviceId;
    QVariantMap values;
};

class DatabaseManager final : public QObject {
    Q_OBJECT

public:
    explicit DatabaseManager(QObject *parent = nullptr);
    ~DatabaseManager() override;

    bool initialize(const QString& databasePath, std::shared_ptr<StateCopyStore> copy = {});
    void setPlaybackActive(bool active);
    QString stateDirectory() const
    {
        return m_stateDirectory;
    }
    // Written after each account removal, for other windows to watch. The
    // database itself changes all the time.
    QString removalNotice() const
    {
        return m_stateDirectory + QStringLiteral("/accounts.removed");
    }
    void shutdown();

    // Why this session saves nothing to durable state (a full disk, an I/O
    // error, a lock, a newer schema), for the user; empty when it saves. Such
    // a session leaves the file as it found it, so a change that must stay in
    // step with another store, such as an account and its credential, is
    // refused rather than made in one place only. Empty until initialized;
    // set at startup, or by the first durable write SQLite cannot make, and
    // never cleared.
    QString unsavedReason() const;
    // What the viewer can do about it. webOS sometimes leaves an app's folder to
    // root, and Spool cannot write there however often it is restarted.
    static QString unsavedAdvice(int sqliteCode, bool webOS);
    bool hasInitializationFailed() const;
    QString initializationError() const;

    // Sign-ins saved by the native Jellyfin client, for the one-time move to
    // provider accounts.
    QCoro::Task<QVariantList> loadLegacyAccountsAsync();
    QCoro::Task<QString> loadDeviceIdAsync();
    void saveDeviceId(const QString& deviceId);

    QCoro::Task<QJsonObject> loadHomePayloadAsync(QString key, int schemaVersion);
    // Deletes each saved Home whose key, account IDs joined by '+', names one not in owners.
    void retainHomePayloads(const QSet<QString>& owners);
    void saveHomePayload(const QString& key, int schemaVersion, const QJsonObject& payload);

    QCoro::Task<QString> loadSettingAsync(QString key, QString defaultValue = {});
    // Every key asked for, null when never saved; empty when the read failed.
    QCoro::Task<QVariantMap> loadValuesAsync(QStringList keys);
    QCoro::Task<std::optional<AccountRemoval>> pendingRemovals();
    QCoro::Task<StartupState> loadStartupStateAsync(QStringList keys);
    void saveSetting(const QString& key, const QString& value);
    // saveSetting, saying whether the value reached durable state. The future
    // finishes on the database thread, after every write queued before it;
    // false once the session saves nothing.
    QFuture<bool> commitSetting(const QString& key, const QString& value);
    // The same for a change to what is saved now, read and written in one
    // transaction: another window may have saved since this one read it.
    // `change` runs on the database thread.
    // For the account list, retire removed viewers' private data in the same transaction.
    QFuture<bool> updateSetting(const QString& key, SettingChange change, std::shared_ptr<AccountRemoval> removal = {});
    // One transaction; a key in `changes` is saved as updateSetting would.
    QCoro::Task<void> saveSettings(QVariantMap serializedValues, SettingChanges changes = {});
    // Blocking, for worker threads: what is saved now, null when it cannot be read.
    std::optional<QString> savedNow(const QString& key);
    // Returns once every write queued so far has run.
    void flush();
    void historySaved();

    QCoro::Task<SeriesTrackPreferences> loadSeriesTrackPreferences(SeriesTrackScope scope);
    void saveSeriesTrackPreference(
        const SeriesTrackScope& scope, TrackKind kind, const std::optional<SeriesTrackPreference>& preference);
    // Clears what was saved for a removed viewer since. Once done, forgets the removal.
    void finishAccountRemoval(const QString& id, bool removed, bool done);

    QCoro::Task<int> schemaVersionAsync();

signals:
    void initializationFailed(QString message);
    void recoveryNotice(QString message);

private:
    friend struct DatabaseManagerTestAccess;
    QCoro::Task<bool> awaitInitialization();
    template <typename Callback> void invokeOnWorkerAsync(Callback&& callback)
    {
        QMetaObject::invokeMethod(m_worker, std::forward<Callback>(callback), Qt::QueuedConnection);
    }

    bool (*m_networkDrive)(const QString&) = nullptr;
    QThread m_thread;
    QString m_stateDirectory;
    DatabaseWorker *m_worker = nullptr;
    QFuture<bool> m_initializationFuture;
    QString m_initializationError;
};

} // namespace Spool
