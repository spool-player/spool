#pragma once

#include "../cache/DatabaseManager.h"
#include "../common/RequestGeneration.h"
#include "../common/SavedChanges.h"
#include "AudioLibrarySync.h"
#include "SettingsSyncDocument.h"

#include <QCoroTask>
#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <memory>
#include <optional>

namespace Spool {
class SettingsController;
class DatabaseManager;
class ProviderRegistry;
class SettingsStorage;
struct SettingSpec;

// One selected account owns both channels. The local ledger is committed in
// the same database transaction as user values; network work never owns values.
class SettingsSyncController final : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool enabled READ enabled NOTIFY changed)
    Q_PROPERTY(QString accountId READ accountId NOTIFY changed)
    Q_PROPERTY(QVariantList accounts READ accounts NOTIFY changed)
    Q_PROPERTY(QVariantMap states READ states NOTIFY changed)
    Q_PROPERTY(QString summary READ summary NOTIFY changed)
    Q_PROPERTY(QString status READ status NOTIFY changed)
    Q_PROPERTY(QString problemDetail READ problemDetail NOTIFY changed)
    Q_PROPERTY(bool customized READ customized NOTIFY changed)
    Q_PROPERTY(QVariantMap settingConflicts READ settingConflicts NOTIFY changed)
    Q_PROPERTY(bool accountChangePending READ accountChangePending NOTIFY changed)
    Q_PROPERTY(QString pendingAccountId READ pendingAccountId NOTIFY changed)
    Q_PROPERTY(QString accountChangeWarning READ accountChangeWarning NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool audioFilterRecoveryAvailable READ audioFilterRecoveryAvailable NOTIFY changed)
    Q_PROPERTY(bool audioFilterRecoveryEnabled READ audioFilterRecoveryEnabled NOTIFY changed)
    Q_PROPERTY(bool audioLibraryChoicePending READ audioLibraryChoicePending NOTIFY changed)
    // What each first-contact choice removes: "account" is how many of this
    // device's chains "use the account's" drops here, "device" how many of the
    // account's chains "replace" drops from every device.
    Q_PROPERTY(QVariantMap audioLibraryChoiceCounts READ audioLibraryChoiceCounts NOTIFY changed)
    // Why the last choice could not be carried out, such as a merge past 64 chains.
    Q_PROPERTY(QString audioLibraryChoiceProblem READ audioLibraryChoiceProblem NOTIFY changed)
    // Why this device's output stacks are not in the account; the library
    // still syncs.
    Q_PROPERTY(QString deviceDocumentProblem READ deviceDocumentProblem NOTIFY changed)
    // What sync turned off or left out here to fit the budget, and why.
    Q_PROPERTY(QString audioLibraryNotice READ audioLibraryNotice NOTIFY changed)
public:
    SettingsSyncController(SettingsController *, DatabaseManager *, ProviderRegistry *, QObject * = nullptr,
        std::optional<QByteArray> testDeviceId = std::nullopt);
    ~SettingsSyncController() override;
    QCoro::Task<void> loadLocalAsync();
    void loadFailed();
    // The sync account is saved, although this session does not have it.
    bool accountKept() const;
    bool enabled() const
    {
        return m_enabled;
    }
    QString accountId() const
    {
        return m_accountId;
    }
    QVariantList accounts() const;
    QVariantMap states() const;
    QString summary() const;
    QString status() const;
    QString problemDetail() const;
    bool customized() const;
    bool accountChangePending() const
    {
        return !m_pendingAccountId.isEmpty();
    }
    QString pendingAccountId() const
    {
        return m_pendingAccountId;
    }
    QString accountChangeWarning() const;
    bool busy() const
    {
        return m_busy || m_controlWrites != 0;
    }

    Q_INVOKABLE void setEnabled(bool enabled);
    Q_INVOKABLE void setAccountId(const QString& accountId);
    Q_INVOKABLE void confirmAccountChange(bool approved);
    Q_INVOKABLE void setSettingEnabled(const QString& key, bool enabled);
    Q_INVOKABLE void setSettingsEnabled(const QStringList& keys, bool enabled);
    Q_INVOKABLE void resetSettingOverrides();
    QVariantMap settingConflicts() const;
    Q_INVOKABLE void resolveSettingConflicts(const QStringList& keys, bool keepDevice);
    Q_INVOKABLE void deferSettingConflicts();
    Q_INVOKABLE void setAudioFilterRecoveryEnabled(bool enabled);
    // "account", "device" or "merge": how this device's audio chains meet the
    // account's when they first differ.
    Q_INVOKABLE void resolveAudioLibraryChoice(const QString& choice);
    Q_INVOKABLE void retry();
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void setForeground(bool foreground);
    Q_INVOKABLE void beginEdit(const QString& key);
    Q_INVOKABLE void endEdit(const QString& key, bool changed);
    bool audioFilterRecoveryAvailable() const;
    bool audioFilterRecoveryEnabled() const;
    bool audioLibraryChoicePending() const
    {
        return m_libraryChoicePending;
    }
    QVariantMap audioLibraryChoiceCounts() const
    {
        return m_libraryChoiceCounts;
    }
    QString audioLibraryChoiceProblem() const
    {
        return m_libraryChoiceProblem;
    }
    QString deviceDocumentProblem() const
    {
        return m_deviceDocumentProblem;
    }
    QString audioLibraryNotice() const
    {
        return m_libraryNotice;
    }

    // No I/O: SettingsController includes these serialized rows in its commit.
    QVariantMap prepareLocalCommit(const QVariantMap& normalizedValues, const QVariantMap& previous);
    QCoro::Task<void> saveWithLedger(QVariantMap values, SettingChanges changes = {});
    bool remoteApplicationAllowed(const QString& key, const QString& account) const;
    bool remoteApplicationReady() const
    {
        return m_loaded && m_enabled && m_foreground && accountActive();
    }

signals:
    void changed();
    void cycleFinished();

private:
    using Entries = SettingsSyncDocument::Entries;
    using Token = RequestGeneration::Token;
    struct Deferred {
        QVariant value;
        quint64 generation = 0;
    };
    bool current(Token token) const;
    bool accountActive(bool allowRetry = false) const;
    bool keyEnabled(const QString& key, const QVariant& value) const;
    bool valueSupported(const QString& key, const QVariant& value) const;
    static bool retainDocumentKey(const QString& key);
    QString backend(const QString& key) const;
    quint64 keyGeneration(const QString& key) const;
    QVariantMap serializedLedger() const;
    QVariantMap controlValues() const;
    QVariantMap serializedControls();
    SettingChanges controlChanges() const;
    void restoreLedger(const QString& serialized);
    void resetKey(const QString& key);
    void invalidate();
    void reconcileAccounts();
    void selectAccount(const QString& accountId);
    void persistControls(QVariantMap extra = {});
    void schedule(int delay = 0, bool manual = false);
    void startCycle();
    void finishCycle(Token token, bool success = true);
    void committed(const QVariantMap& values);
    void persistenceFailed();
    void setIntent(const QString& key, const QVariant& value, bool provisional);
    bool needsChoice(const QString& key, QVariantMap& row, const SettingsSyncDocument::Entry& observed);
    void observeDocument(const Entries& observed, const QMap<QString, quint64>& readGenerations);
    Entries documentToWrite(const Entries& observed) const;
    QVariantMap applications(const QVariantMap& candidates);
    QCoro::Task<void> persistReplica(QVariantMap candidates, Token token);
    QCoro::Task<void> cycle(Token token);
    QCoro::Task<void> nativeCycle(Token token);
    QCoro::Task<void> storageCycle(Token token);
    struct StoredDocument {
        bool found = false;
        QString revision;
        Entries entries;
    };
    // The audio library: chains and the default stack in one account document,
    // and with consent this device's output stacks in a document of its own.
    struct Library {
        bool linked = false;
        Entries replica;
        Entries device;
    };
    bool libraryEnabled() const;
    bool deviceDocumentAllowed() const;
    bool deviceDocumentDeletionPending() const;
    void resetLibrary();
    QCoro::Task<void> deleteDeviceDocument(Token token);
    QCoro::Task<QString> deviceDocumentKey(QString salt, Token token);
    // Everything a document read or write needs, taken by value when it
    // starts, so an account switch mid-write cannot redirect the read-back.
    struct DocumentTarget {
        QPointer<SettingsSyncController> owner;
        SettingsStorage *storage = nullptr;
        QString account;
        qsizetype maximum = 0;
        bool conditional = false;
    };
    DocumentTarget documentTarget();
    static QCoro::Task<StoredDocument> readDocument(DocumentTarget target, QString key);
    static QCoro::Task<StoredDocument> writeDocument(
        DocumentTarget target, QString key, StoredDocument observed, Entries desired);
    QCoro::Task<void> libraryCycle(Token token);
    QCoro::Task<void> deviceCycle(Token token, Entries replica, bool firstContact, QString choice);
    void publishComposition(const AudioLibrarySync::Composition& composition);
    QCoro::Task<void> applyDeferred(QString key, Deferred value, Token token);

    SettingsController *m_settings;
    DatabaseManager *m_database;
    ProviderRegistry *m_registry;
    std::unique_ptr<SettingsStorage> m_storage;
    RequestGeneration m_generation;
    QTimer m_debounce;
    QTimer m_refreshTimer;
    QElapsedTimer m_clock;
    qint64 m_lastAttempt = -60000;
    static constexpr qint64 FailurePause = 30000;
    static constexpr qint64 NoFailure = -FailurePause;
    qint64 m_lastFailure = NoFailure;
    bool m_enabled = true;
    bool m_loaded = false;
    // What was saved could not be read: it is neither used nor replaced.
    bool m_loading = false;
    bool m_loadFailed = false;
    bool m_foreground = true;
    bool m_busy = false;
    bool m_requested = false;
    bool m_manualRequested = false;
    bool m_persistenceFailed = false;
    int m_controlWrites = 0;
    int m_pendingLocalCommits = 0;
    QString m_accountId;
    QString m_pendingAccountId;
    QString m_problem;
    QString m_nativeProblem;
    QString m_storageProblem;
    QVariantMap m_overrides;
    // As read or last saved here.
    QVariantMap m_savedControls;
    SavedChanges::Object m_savedOverrides;
    SavedChanges::Object m_savedRecovery;
    std::shared_ptr<QJsonObject> m_savedLedger = std::make_shared<QJsonObject>();
    QVariantMap m_keys;
    // Only observed account entries belong here. Pending local stamps live
    // with their intents so a pause cannot hide the last account clock.
    Entries m_replica;
    Entries m_conflicts;
    bool m_conflictsDeferred = false;
    QString m_counter = QStringLiteral("0");
    QSet<QString> m_nativeWritable;
    bool m_nativeKnown = false;
    bool m_storageAvailable = false;
    bool m_nativeOffline = false;
    bool m_storageOffline = false;
    QSet<QString> m_editing;
    QVariantMap m_audioFilterRecovery;
    std::optional<QByteArray> m_testDeviceId;
    Library m_library;
    QString m_libraryChoice;
    bool m_libraryChoicePending = false;
    QVariantMap m_libraryChoiceCounts;
    QString m_libraryChoiceProblem;
    QString m_deviceDocumentProblem;
    QString m_libraryNotice;
    bool m_libraryConfirmed = false;
    QString m_libraryProblem;
    qsizetype m_storageMaximum = 0;
    bool m_storageConditional = false;
    qsizetype m_storageDocuments = 0;
    QMap<QString, Deferred> m_deferred;
    QSet<QString> m_confirmed;
    QString m_lastConnectionState;
};
} // namespace Spool
