#pragma once

#include "../cache/DatabaseManager.h"
#include "../common/SavedChanges.h"
#include "AccountState.h"
#include "LinkEstimate.h"
#include "ProviderExtensionData.h"
#include "ProviderMediaPage.h"
#include "ProviderPackage.h"
#include "ScriptRuntime.h"

#include <QCoroTask>
#include <QFileSystemWatcher>
#include <QFuture>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QPromise>
#include <QQueue>
#include <QSet>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <QVariantList>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace Spool {

class PortableProvider;
class Provider;
class ProviderUiContext;

// The store's record of where each installed package came from. The registry
// only reads it, before any account starts.
inline constexpr QLatin1StringView ProviderOriginsKey("providers/origins/1");

// What stands behind the optional capabilities of a package being installed
// (docs/providers.md, "Optional capabilities").
enum class ProviderApproval {
    // Nobody was asked: it keeps what the release it replaces could do.
    None,
    // The viewer chose this package, or reviewed what it adds.
    Viewer,
    // An official source, which also gets what a later host recognises.
    Official,
};

struct ProviderModule {
    ProviderManifest manifest;
    // qrc:/providers/<id>/ for bundled packages, a version directory for
    // installed ones; empty for native modules.
    QUrl root;
    bool bundled = false;
    // A newer installed package shadows the bundled one until removed.
    bool overridesBundled = false;
    using NativeFactory
        = std::function<Provider *(const QString& accountId, const QVariantMap& configuration, QObject *parent)>;
    NativeFactory native;
    ScriptRuntime *runtime = nullptr;
    bool failed = false;

    QUrl file(const QString& relative) const
    {
        return relative.isEmpty() || root.isEmpty() ? QUrl() : root.resolved(QUrl(relative));
    }
};

// One sign-in on one provider. `group` names accounts that are alternatives
// to one another, such as users of one server: using one sets the others
// aside, while accounts in different groups are shown together.
struct ProviderAccount {
    QString id;
    QString module;
    QString key;
    QString group;
    QString label;
    QString detail;
    bool enabled = true;
    QVariantMap configuration;
    QList<QUrl> origins;
    qint64 lastUsed = 0;
    // Provider-defined identity, scoped to this module; never authentication proof.
    QString activationFamily;
    QString activationIdentity;
};

// Every provider the app can run and every account signed in to one.
// Accounts persist with their configuration (credentials included, as the
// old per-server profiles did) and each enabled one runs as a Provider that
// SourceHub routes to.
class ProviderRegistry final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList modules READ modules NOTIFY modulesChanged)
    Q_PROPERTY(QVariantList accounts READ accounts NOTIFY accountsChanged)
    Q_PROPERTY(bool offline READ offline NOTIFY offlineChanged)
    Q_PROPERTY(bool restored READ restored NOTIFY restoredChanged)
    Q_PROPERTY(bool hasAccounts READ hasAccounts NOTIFY accountsChanged)
    Q_PROPERTY(QVariantList waitingAccounts READ waitingAccounts NOTIFY accountsChanged)
    Q_PROPERTY(QString keptAccountsNotice READ keptAccountsNotice NOTIFY accountsChanged)
    Q_PROPERTY(QVariantMap networkConsent READ networkConsent NOTIFY networkConsentChanged)
    // Some server's viewers wait for an explicit choice at startup.
    Q_PROPERTY(bool startupChoicePending READ startupChoicePending NOTIFY accountsChanged)

public:
    explicit ProviderRegistry(DatabaseManager *database, QObject *parent = nullptr);
    ~ProviderRegistry() override;

    void setRuntimeEnvironment(QVariantMap device, ScriptRuntime::NetworkHooks hooks);
    // The device name runtimes started from now on are given; running
    // providers keep the name they started with.
    void setDeviceName(const QString& name);
    // Left unset, nothing is installed or loaded from disk.
    void setInstallDirectory(const QString& path);
    QString installDirectory() const
    {
        return m_installDirectory;
    }
    // Registers every package bundled at qrc:/providers/ and every package
    // installed on disk; the newer version of a provider wins.
    void loadModules();
    void addNativeModule(ProviderManifest manifest, ProviderModule::NativeFactory factory, QUrl uiRoot = {});
    const ProviderModule *module(const QString& id) const;
    QStringList moduleIds() const;
    // A store offer targets this revision only. Absent or changing modules
    // cannot be targeted (revision zero).
    quint64 updateRevision(const QString& id) const;

    // Reads the saved accounts and starts the enabled ones in parallel.
    QCoro::Task<void> restore();
    bool offline() const
    {
        return m_offline;
    }
    Q_SLOT void networkChanged(bool connected);
    Q_INVOKABLE void tryToConnect();
    // Accounts something is playing from right now. A gap leaves them running:
    // a film's reports and a group's membership end with their source.
    void setInUse(std::function<QStringList()> accounts)
    {
        m_inUse = std::move(accounts);
    }
    bool restored() const
    {
        return m_restored;
    }
    // False while storage holds no account list, as when it is unavailable or
    // was reset: accounts missing here were then not removed by the viewer.
    bool accountListSaved() const
    {
        return m_accountListSaved;
    }
    bool accountSaved(const QString& id) const
    {
        return m_savedAccountIds.contains(id);
    }
    // The saved accounts could not be read, so their absence is not proof
    // of removal. A damaged list must be set aside before saving new ones.
    bool accountListUnreadable() const
    {
        return m_restoreFailed || m_invalidAccountList;
    }
    bool keepSyncState(const QString& id) const
    {
        return accountListUnreadable() || accountSaved(id) || m_backupAccounts.contains(id) || !m_backupsReadable;
    }
    // Where the account stands. An ID that names no account is Gone.
    AccountPhase phase(const QString& accountId) const;
    // Accounts whose source is meant to run: while it does not, what belongs to
    // them is unavailable, not gone.
    QStringList expectedAccountIds() const;
    bool anotherViewerSelected(const QString& accountId) const;
    bool hasAccounts() const
    {
        return !m_accounts.empty();
    }
    const std::vector<ProviderAccount>& accountList() const
    {
        return m_accounts;
    }
    // accountList() and the saved accounts whose source did not load: what is
    // kept per account is kept for these.
    QSet<QString> keptAccountIds() const;
    // Those, the viewers another window added, as of this one's last save, and
    // those named only in a copy of a damaged list.
    QSet<QString> retainedAccountIds() const
    {
        return keptAccountIds() | m_savedAccountIds
            | QSet<QString>(m_backupAccounts.keyBegin(), m_backupAccounts.keyEnd());
    }
    // Whether an account missing from retainedAccountIds() is known to be gone.
    bool retainedAccountsKnown() const
    {
        return m_accountListSaved && !accountListUnreadable() && m_backupsReadable;
    }
    // Says that saved accounts wait for their source; empty when none do.
    QString keptAccountsNotice() const;
    QVariantList waitingAccounts() const;

    // Replaces a module's code in place: running accounts restart on the new
    // version without the app restarting.
    QCoro::Task<void> install(ProviderPackageContents package, std::function<bool()> admission = {},
        std::function<void(qint64, qint64)> progress = {}, quint64 expectedRevision = 0,
        ProviderApproval approval = ProviderApproval::None);
    QCoro::Task<bool> uninstall(QString moduleId);

    // What a module may use: everything it requires, and the optional
    // capabilities this host has that its source or the viewer approved.
    QStringList grantedCapabilities(const QString& moduleId) const;
    // Optional capabilities this host has that wait for the viewer: named by
    // an update nobody reviewed, or unknown to the host that installed the
    // package. The provider runs without them meanwhile.
    QStringList capabilitiesAwaitingApproval(const QString& moduleId) const;
    // What `next` would use that the installed release was neither granted nor
    // already asks for; an unreviewed update that adds any should wait.
    QStringList addedCapabilities(const ProviderManifest& next) const;
    // The viewer's answer, for the names they were shown. Approving restarts
    // the provider's accounts; declining stops asking until it is approved.
    Q_INVOKABLE void approveCapabilities(const QString& moduleId, const QStringList& names);
    Q_INVOKABLE void declineCapabilities(const QString& moduleId, const QStringList& names);

    std::function<QCoro::Task<void>(qint64, bool)> reserveStop(const QString& sourceId, QVariantMap args);
    QCoro::Task<QVariantMap> callSource(
        QString sourceId, QString operation, QVariantMap arguments = {}, QString scope = {});
    QCoro::Task<ProviderMediaPage> callSourceMediaPage(
        QString sourceId, QString operation, QVariantMap arguments = {}, int maximumItems = 100, QString scope = {});
    QCoro::Task<MovieItem> callSourceItem(
        QString sourceId, QString operation, QVariantMap arguments = {}, QString scope = {});
    QCoro::Task<std::vector<LiveProgramme>> callSourceGuide(
        QString sourceId, QVariantMap arguments, QString scope = {});
    bool hasCapability(const QString& accountId, const QString& capability) const;
    QVariantMap capabilities(const QString& sourceId) const;
    void cancelSourceScope(const QString& sourceId, const QString& scope);
    void cancelSourceReadScope(const QString& sourceId, const QString& scope);
    bool sourceRunning(const QString& sourceId) const;
    bool removingAccount(const QString& id) const
    {
        return m_removingAccounts.contains(id);
    }
    int inFlightOperations() const;
    bool signInExpired(const QString& accountId) const
    {
        return m_expired.contains(accountId);
    }
    // Its saved sign-in cannot be read, as while the credential store is locked.
    bool credentialsUnavailable(const QString& accountId) const
    {
        return m_unavailableConfigurations.contains(accountId);
    }
    // Starts every enabled account that does not run, as when the network returns.
    void resume();
    // The server's clock minus this device's, in ms, or zero.
    qint64 serverClockOffset(const QString& accountId) const;
    bool needsPolling(const QString& accountId) const;
    bool accountOriginAllowed(const QString& accountId, const QUrl& url) const;
    QString deviceId() const
    {
        return m_device.value(QStringLiteral("id")).toString();
    }
    QVariantMap activationConfiguration(const QString& accountId) const;
    QVariantMap playbackNetworkProfile(const QString& accountId, const QUrl& origin = {}) const;
    void rememberPlaybackOrigin(const QString& accountId, const QUrl& origin);
    QUrl lastPlaybackOrigin(const QString& accountId) const;
    bool updatePlaybackNetworkProfile(const QString& accountId, const QUrl& origin, const QVariantMap& metrics);
    // The kind of network in use (Wi-Fi, cable, mobile), as a number, or zero
    // where the system does not say. Another kind is another line.
    static int networkKind();
    // What is known of the line to the account's media host on this network.
    LinkEstimate linkEstimate(const QString& accountId, const QUrl& origin = {}) const;
    // Changes it and keeps it when `change` says it did. Without an origin the
    // one the account last played from is meant.
    bool updateLinkEstimate(
        const QString& accountId, const QUrl& origin, const std::function<bool(LinkEstimate&, qint64 nowMs)>& change);
    bool recordSpeedTest(const QString& accountId, const QVariantMap& result);

    QVariantList modules() const;
    QVariantList accounts() const;

    // The digits of an account ID that scope everything it names in SourceHub.
    static QString accountScope(const QString& accountId);
    // A random account ID whose scope no existing account has.
    QString newAccountId(const std::function<QUuid()>& draw = &QUuid::createUuid) const;

    // Mounting provider QML. beginSetup returns a context for the module's
    // login component, or null after adding an account straight away for a
    // provider that needs no sign-in.
    Q_INVOKABLE QObject *beginSetup(
        const QString& moduleId, const QString& accountId = {}, const QString& purpose = QStringLiteral("addProfile"));
    Q_INVOKABLE QObject *openSettings(const QString& accountId);
    Q_INVOKABLE QObject *openPicker(const QString& accountId, const QVariantMap& arguments);
    // Shows the account's picker component and waits for the viewer's
    // choice; empty when they back out.
    QCoro::Task<QVariantMap> pick(QString accountId, QVariantMap arguments, QString scope = {});
    Q_INVOKABLE QUrl componentUrl(const QString& moduleId, const QString& role) const;
    Q_INVOKABLE void useAccount(const QString& accountId);
    Q_INVOKABLE void setAccountEnabled(const QString& accountId, bool enabled);
    Q_INVOKABLE void removeAccount(const QString& accountId);
    // Abandons a pending activation; the current viewer stays as it was.
    Q_INVOKABLE void cancelActivation(const QString& accountId);
    // What a profile set does at startup: "always" opens this account's
    // (authorized, active) profile; "ask" waits for an explicit choice.
    Q_INVOKABLE bool setStartupChoice(const QString& accountId, const QString& mode);
    // The new-account startup question was answered elsewhere or dismissed.
    Q_INVOKABLE void finishOnboarding(const QString& accountId);
    // Try again: restarts a provider that was turned off, or restarts the
    // account (opening it if it was set aside), and forgets its remembered
    // catalogue failures.
    Q_INVOKABLE void retryAccount(const QString& accountId);
    bool startupChoicePending() const
    {
        return !m_awaitingChoice.isEmpty();
    }

    // Called by ProviderUiContext.
    QCoro::Task<void> allowSetupOrigin(QString draftId, QUrl origin);
    // Resolves with what was granted: the exact origin, or with `domain` the
    // registrable domain's entry (`https://example.com/*`) when there is one.
    // The question says so when a plain HTTP name leads into the home network.
    QCoro::Task<QUrl> requestAccountOrigin(QString accountId, QUrl origin, QString scope = {}, bool domain = false);
    // Playback resolved to an origin this account was not granted: the same
    // consent as a provider's own request, unless it could never be granted
    // or the provider's `*` origin covers it (public HTTPS).
    QCoro::Task<void> requestMediaOrigin(QString accountId, QUrl url);
    // With an mpv configuration of the viewer's own, films may go through a
    // proxy Spool does not know of: no name of theirs is looked up beside it.
    void setOwnPlayerConfiguration(bool own)
    {
        m_ownPlayerConfiguration = own;
    }
    QCoro::Task<void> allowLanDiscovery(QString draftId, QString scope);
    void cancelLanDiscovery(const QString& draftId, const QString& scope);
    QVariantMap networkConsent() const
    {
        return m_networkConsent;
    }
    Q_INVOKABLE void resolveNetworkConsent(const QString& requestId, bool approved);
    QString finishSetup(const QString& draftId, const QVariantMap& result);
    void updateConfiguration(const QString& accountId, const QVariantMap& changes);
    void restartAccount(const QString& accountId, const QVariantMap& changes = {});
    void endContext(const QString& sourceId);

signals:
    // An account changed phase, or its data needs handling in the phase it is
    // in. One is told at a time, in order, and stays true until everybody has heard
    // it: an account a listener asks to change does so in a turn of its own. A
    // source this takes away goes only then, so it still takes a last report.
    void accountChanged(const Spool::AccountTransition& change);
    void modulesChanged();
    void accountsChanged();
    void offlineChanged();
    void restoredChanged();
    // All startup source attempts have settled, including unavailable accounts.
    void startupSourcesReady();
    void capabilitiesChanged(const QString& accountId);
    void networkConsentChanged();
    void sourceStarted(Spool::Provider *provider);
    void catalogueRead(const QString& accountId);
    void sourceStopped(const QString& accountId);
    void sourceScopeCancelled(const QString& sourceId, const QString& scope);
    void activationConfigurationChanged(const QString& accountId);
    void accountAdded(const QString& accountId);
    // The account plays from another address now.
    void lineChanged(const QString& accountId);
    // A deliberate removal, once the new account list is on disk.
    // Clear what is kept for the account. A listener that could not clears
    // `done`, and the next start asks again.
    void accountRemoved(const QString& accountId, bool *done);
    void lastAccountRemoved();
    void accountOriginsRemoving(const QList<QUrl>& removed, const QList<QUrl>& kept);
    // Setup admission precedes activation so its pending/failed tile stays actionable.
    void accountSetupStarted(const QString& accountId);
    // Selection has committed or settled without changing the viewer.
    void accountSelectionFinished(const QString& accountId, bool selected);
    // `accountId` names the account whose request failed, when one did.
    void problem(const QString& message, bool background = false, const QString& accountId = {});
    // A provider component the shell should mount now (a picker).
    void componentRequested(QObject *context);
    // Includes private prepared sources, which are never announced to SourceHub.
    void contextSourceStopped(const QString& sourceId);

private:
    void reportProblem(const QString& message, bool background = false, const QString& accountId = {});
    struct CapabilityCall {
        QString capability;
        QString scope;
    };
    struct Running {
        QString module;
        QString runtimeId;
        QString accountId;
        quint64 generation = 0;
        QPointer<Provider> provider;
        QList<QUrl> origins;
        // Those of a sign-in that the viewer was asked about, and allowed.
        QList<QUrl> askedOrigins;
        bool draft = false;
        // Being stopped: attached for a last report, but no longer in use.
        bool leaving = false;
        bool serverRefused = false;
        QVariantMap setupConfiguration;
        bool enableOnCommit = false;
        QVariantMap declaredCapabilities;
        bool pastPlays = false;
        QVariantMap capabilities;
        QHash<QString, quint64> capabilityRevisions;
        QHash<quint64, CapabilityCall> capabilityCalls;
        std::optional<ProviderExtensionData::StorageInfo> storageInfo;
        bool lanConsent = false;
        quint64 networkRevision = 0;
        QVariantMap pendingConfiguration;
        QVariantMap pendingOptions;
        QList<QPair<QString, QVariantMap>> pendingEvents;
        std::shared_ptr<std::atomic_bool> activationApproval;
    };

    ProviderAccount *account(const QString& id);
    // phase() of an account with a source, not counting a removal still being saved.
    AccountPhase sourcePhase(const ProviderAccount& account) const;
    ScriptRuntime *runtimeFor(ProviderModule& module);
    QCoro::Task<void> start(QString accountId, QString reason = QStringLiteral("startup"), bool select = false,
        std::optional<ProviderAccount> replacement = {});
    QCoro::Task<bool> removeAccounts(QStringList ids, bool signOut);
    void readSavedAccounts();
    void savedAccounts(const QSet<QString>& ids);
    void finishRemoval(const QString& id, bool starting);
    void forgetRemovedOrigins(const AccountRemoval& removal, const QSet<QString>& live);
    void forgetAccount(const QString& accountId, bool signOut);
    void followServer(const ProviderAccount& entry, const QVariantMap& before);
    // Adds the account a sign-in ended with, as `newId` unless it is already here.
    QString admit(const Running& draft, const QVariantMap& result, const QString& newId);
    void retireProfile(const ProviderAccount& gone, const QStringList& removed, QVariantMap& startup,
        QVariantMap& options, QVariantMap& endpoints) const;
    // Announces where an account stands once what decides its phase is written.
    void transition(const QString& accountId, AccountData data = AccountData::Keep);
    // The same for every account that moved.
    void transitionAll();
    // True while a transition is being told: `request` then runs afterwards, so
    // a listener must not wait for it. Begins every request that can add, move
    // or remove an account.
    bool postponed(std::function<void()> request);
    // Tells listeners who have more to do than keep the data, while the source is there.
    void announceStop(const QString& sourceId, AccountData data);
    void stop(const QString& sourceId, AccountData data = AccountData::Keep);
    // Stops a source whose code is being replaced, or stopped responding.
    void stopForReplacement(const QString& sourceId);
    void stopPublished(const QString& accountId, bool signOut = false);
    QString runtimeSourceId(const QString& sourceId) const;
    bool lastUsedIdentity(const ProviderAccount& candidate) const;
    void commitSelection(const ProviderAccount& candidate);
    struct PickerResult {
        bool submitted = false;
        QVariantMap values;
    };
    QCoro::Task<PickerResult> pickResult(
        QString sourceId, QVariantMap arguments, bool activation = false, QString scope = {});
    struct ActivationGrant {
        QString identity;
        QPointer<ScriptRuntime> runtime;
        quint64 generation = 0;
        QVariant value;
    };
    QString familyKey(const ProviderAccount& candidate) const;
    // Viewers that are alternatives to one another: one activation family, or
    // else one provider group (the users of one server).
    QString profileSet(const ProviderAccount& candidate) const;
    bool sameProfile(const ProviderAccount& a, const ProviderAccount& b) const;
    bool startupDefault(const ProviderAccount& candidate) const;
    // For every source, or the one just installed.
    void applyStartupChoices(const QString& moduleId = {});
    void clearGrants(const QString& moduleId, const QString& family = {});
    enum class Connection { Initial, Connected, Offline, Overridden };
    Connection m_connection = Connection::Initial;
    QTimer m_loss;
    bool m_offline = false;
    std::function<QStringList()> m_inUse;
    void setConnection(Connection next);
    void updateOffline();
    void shareApprovedServers();
    QCoro::Task<void> startEnabled();
    QCoro::Task<void> startRestored(QStringList ids);
    // Adds the stored configuration to each account, or marks it unavailable.
    QCoro::Task<std::vector<ProviderAccount>> withConfigurations(std::vector<ProviderAccount> accounts);
    void restartModule(const QString& moduleId, bool retryInterrupted = false);
    // Account metadata goes to the database; configuration, which holds
    // credentials, goes to the platform credential store when it changed.
    // Saves only what changed here since the last save.
    QFuture<bool> persist(
        bool credentials = false, std::shared_ptr<AccountRemoval> removal = {}, const QString& signIn = {});
    void handleCredentialSaveResults(const QStringList& succeeded, const QStringList& failed);
    void registerPackage(ProviderManifest manifest, QUrl root, bool bundled);
    // What was agreed for one installed package's optional capabilities.
    struct Approval {
        bool official = false;
        // Unset for a package installed before approvals were recorded.
        std::optional<QStringList> approved;
        QStringList declined;
    };
    QCoro::Task<void> loadApprovals();
    void saveApprovals();
    QJsonObject approvalList() const;
    void handleEvent(const QString& sourceId, const QString& type, const QVariantMap& payload);
    void handleInterrupted(const QString& moduleId);
    ProviderUiContext *createContext(const QString& sourceId, const QString& role, const QString& moduleId);
    enum class CallKind { Local, Read, Write };
    template <typename T, typename Call>
    QCoro::Task<T> guarded(
        QString sourceId, Call call, QString capability, QString scope, CallKind kind = CallKind::Read);
    bool sourceHasCapability(const QString& sourceId, const QString& capability) const;
    void updateCapabilities(const QString& sourceId, QVariantMap offers);
    QCoro::Task<bool> requestNetworkConsent(
        QString sourceId, QString scope, QString kind, QUrl origin = {}, bool leadsHome = false);
    void cancelNetworkConsent(const QString& sourceId, const QString& scope = {});
    void storeNetworkProfile(const QString& key, QVariantMap profile);
    void cancelRuntimeScope(const QString& sourceId, const QString& scope);
    // Account health: the host's own issues first, then the provider's.
    QVariantList accountIssues(const ProviderAccount& account) const;
    void handleStatus(const Running& state, const QVariantMap& payload);
    // Remembers or forgets the failure of one catalogue operation of a
    // published account; `error` null means it succeeded.
    void recordOperation(const QString& sourceId, quint64 generation, const QString& operation,
        const QVariantMap& arguments, const std::exception *error);
    QStringList failingOperations(const QString& accountId) const;

    QPointer<DatabaseManager> m_database;
    QString m_installDirectory;
    QVariantMap m_device;
    ScriptRuntime::NetworkHooks m_hooks;
    QHash<QString, ProviderModule> m_modules;
    QHash<QString, quint64> m_installRevisions;
    QHash<QString, Approval> m_approvals;
    SavedChanges::Object m_savedApprovals;
    bool m_approvalsLoaded = false;
    // Installs and removals serialize per module so a pending directory
    // removal can never land on top of a newer explicit install.
    QHash<QString, QFuture<void>> m_installTails;
    std::vector<ProviderAccount> m_accounts;
    // Saved accounts whose source is missing or unreadable in this session, as
    // stored. They are saved back unchanged until install() brings the source.
    std::vector<QJsonObject> m_unloadedAccounts;
    QHash<QString, Running> m_running;
    QHash<QString, QString> m_runtimeSources;
    QHash<QString, QString> m_preparing;
    QHash<QString, ActivationGrant> m_activationGrants;
    QHash<QString, quint64> m_familyEpochs;
    QVariantMap m_activationOptions;
    // Device-local, by profile set: { mode: "always" | "ask", account }.
    QVariantMap m_startupChoices;
    QSet<QString> m_awaitingChoice;
    QSet<QString> m_onboarding;
    QSet<QString> m_lockedAccounts;
    quint64 m_nextGeneration = 0;
    quint64 m_nextCapabilityCall = 0;
    QVariantMap m_networkConsent;
    // Only endpoint hashes and bounded numeric observations, never URLs or credentials.
    QVariantMap m_networkProfiles;
    QVariantMap m_networkEndpoints;
    // Providers the viewer has let search the local network once; a later
    // sign-in with the same provider is not asked again.
    QStringList m_lanApprovedModules;
    QHash<QString, QPair<quint64, quint64>> m_networkFeedback;
    QHash<QString, QHash<QString, quint64>> m_networkPointSamples;
    QTimer m_networkSaveTimer;
    QSet<QString> m_removingAccounts;
    // The phase last announced for each account that is not Gone.
    QHash<QString, AccountPhase> m_announced;
    // The transition being told, and those that follow it.
    QQueue<AccountTransition> m_transitions;
    int m_postponed = 0;
    std::shared_ptr<QPromise<bool>> m_consentPromise;
    QString m_consentSource;
    QString m_consentScope;
    QSet<QString> m_failedAccounts;
    QHash<QString, QString> m_accountErrors;
    // Accounts whose required configuration is not a valid JSON object,
    // rather than accounts whose valid configuration happens to be empty.
    QSet<QString> m_unavailableConfigurations;
    bool m_restored = false;
    bool m_restoreFailed = false;
    bool m_ownPlayerConfiguration = false;
    bool m_invalidAccountList = false;
    bool m_backupsReadable = false;
    BackupAccountOrigins m_backupAccounts;
    bool m_accountListSaved = false;
    QFuture<void> m_removalTail;
    std::optional<QFuture<bool>> m_removalSave;
    bool m_saveAgain = false;
    // The list as restored, then as this window last committed it. Each save
    // compares with it, on the database thread.
    std::shared_ptr<QJsonObject> m_savedList = std::make_shared<QJsonObject>();
    // Viewers who signed in again since. A save names them even if another
    // window removed them, and a save that waits or fails leaves them here.
    QSet<QString> m_signedIn;
    // Accounts durable state holds: as restored, then as each account save
    // commits. A save that does not commit writes credentials for these
    // alone and removes none, so the credential store never runs ahead of
    // the account list it will be read with.
    QSet<QString> m_savedAccountIds;
    // Of those, the ones the last list read or saved does not name. They stay
    // saved until the mark of a removal is found.
    QSet<QString> m_missingAccounts;
    QFileSystemWatcher m_removalNotice;
    QSet<QString> m_expired;
    // Provider-reported health, by account, with the generation that sent it:
    // a replacement's report survives the old generation stopping.
    struct ReportedIssues {
        quint64 generation = 0;
        QVariantList issues;
    };
    QHash<QString, ReportedIssues> m_reportedIssues;
    // The last failure code of each catalogue operation, by account.
    // Catalogue reads that keep failing, per account, least recent first.
    struct OperationFailure {
        QString operation;
        QString parentId;
        QString code;
    };
    static constexpr int kMaxOperationFailures = 16;
    QHash<QString, QList<OperationFailure>> m_operationFailures;
    // By account, what this window last read from the credential store or put
    // there. Only the credential thread uses it.
    std::shared_ptr<QHash<QString, QString>> m_storedSecrets = std::make_shared<QHash<QString, QString>>();
    // Under the lock all windows share, on m_credentialPool: `work` learns who is
    // on the saved account list. False, without it, when another window keeps
    // the lock or the list cannot be read.
    bool withCredentials(const std::function<void(const QSet<QString>& listed)>& work);
    void removeSecret(const QString& id, bool last);
    // Runs while a sign-in is not saved, or one of a removed account not deleted.
    QTimer m_credentialRetry { this };
    QHash<QString, bool> m_secretsLeft;
    std::atomic<bool> m_secretsUnsaved = false;
    std::atomic<bool> m_closing = false;
    QThreadPool m_credentialPool;
};

} // namespace Spool
