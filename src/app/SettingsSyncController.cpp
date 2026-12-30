#include "SettingsSyncController.h"
#include "../platform/DeviceIdentity.h"
#include "AudioLibrarySync.h"
#include "SettingsStorage.h"

#include "../cache/DatabaseManager.h"
#include "../common/AsyncTask.h"
#include "../provider/ProviderRegistry.h"
#include "SettingsController.h"
#include "SettingsSchema.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QPointer>
#include <QScopeGuard>
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace Spool {
namespace {
    namespace Doc = SettingsSyncDocument;
    const QString Preferences = QStringLiteral("playbackPreferences");
    const QString Storage = QStringLiteral("settingsStorage");
    const QString DocumentId = QStringLiteral("278fca80-aaf9-4d32-8458-388836790234");
    const QString Scope = QStringLiteral("settings-sync");
    const QString AudioFilterKey = QString::fromLatin1(AudioFilters::ProfileKey);
    const QString OverridesKey = QStringLiteral("settingsSync/overrides");
    const QString RecoveryStateKey = QStringLiteral("settingsSync/audioFilterRecovery");
    QString stateKey(const QString& account)
    {
        return QStringLiteral("settingsSync/state/") + account;
    }
    QString json(const QVariantMap& value)
    {
        return QString::fromUtf8(QJsonDocument::fromVariant(value).toJson(QJsonDocument::Compact));
    }
    QVariantMap parseMap(const QString& text, int maximum = 256 * 1024)
    {
        if (text.isEmpty())
            return {};
        const auto bytes = text.toUtf8();
        if (bytes.size() > maximum)
            throw std::runtime_error("oversized_local_sync_state");
        QJsonParseError error;
        const auto document = QJsonDocument::fromJson(bytes, &error);
        if (error.error != QJsonParseError::NoError || !document.isObject())
            throw std::runtime_error("invalid_local_sync_state");
        return document.object().toVariantMap();
    }
    QVariantMap entryMap(const Doc::Entry& entry)
    {
        return { { QStringLiteral("value"), entry.value }, { QStringLiteral("clock"), entry.clock },
            { QStringLiteral("nonce"), entry.nonce } };
    }
    Doc::Entry mapEntry(const QVariantMap& value)
    {
        return { value.value(QStringLiteral("value")), value.value(QStringLiteral("clock")).toString(),
            value.value(QStringLiteral("nonce")).toString() };
    }
    QString librarySalt(const Doc::Entries& entries)
    {
        const auto value = entries.value(QLatin1String(AudioLibrarySync::SaltKey)).value;
        return value.metaType().id() == QMetaType::QString && Doc::validNonce(value.toString()) ? value.toString()
                                                                                                : QString();
    }
    QVariantMap entriesMap(const Doc::Entries& entries)
    {
        QVariantMap rows;
        for (auto it = entries.cbegin(); it != entries.cend(); ++it)
            rows.insert(it.key(), entryMap(*it));
        return { { QStringLiteral("format"), 1 }, { QStringLiteral("entries"), rows } };
    }
    Doc::Entries mapEntries(const QVariant& value)
    {
        const auto decoded = Doc::decode(value);
        if (decoded.status != Doc::DecodeStatus::Valid)
            throw std::runtime_error("invalid_local_library_replica");
        return decoded.entries;
    }
    bool offlineProblem(const QString& problem)
    {
        return problem == QStringLiteral("network_error") || problem == QStringLiteral("network_offline")
            || problem == QStringLiteral("operation_timeout") || problem == QStringLiteral("source_unavailable");
    }
}

SettingsSyncController::SettingsSyncController(SettingsController *settings, DatabaseManager *database,
    ProviderRegistry *registry, QObject *parent, std::optional<QByteArray> testDeviceId)
    : QObject(parent)
    , m_settings(settings)
    , m_database(database)
    , m_registry(registry)
    , m_storage(registry ? providerSettingsStorage(*registry, Scope) : nullptr)
    , m_testDeviceId(std::move(testDeviceId))
{
    m_clock.start();
    m_debounce.setSingleShot(true);
    connect(&m_debounce, &QTimer::timeout, this, &SettingsSyncController::startCycle);
    m_refreshTimer.setInterval(60000);
    connect(&m_refreshTimer, &QTimer::timeout, this, &SettingsSyncController::refresh);
    connect(settings, &SettingsController::userValuesCommitted, this, &SettingsSyncController::committed);
    connect(settings, &SettingsController::settingsPersistenceFailed, this, &SettingsSyncController::persistenceFailed);
    connect(settings, &SettingsController::userValuesCommitFailed, this, [this] {
        if (m_pendingLocalCommits > 0)
            --m_pendingLocalCommits;
    });
    connect(registry, &ProviderRegistry::accountsChanged, this, &SettingsSyncController::reconcileAccounts);
    connect(registry, &ProviderRegistry::restoredChanged, this, &SettingsSyncController::reconcileAccounts);
    connect(registry, &ProviderRegistry::capabilitiesChanged, this, [this](const QString& account) {
        if (account == m_accountId) {
            invalidate();
            m_settings->cancelRemoteApplications({}, false);
            m_nativeKnown = false;
            m_nativeWritable.clear();
            m_confirmed.clear();
        }
        reconcileAccounts();
        if (account == m_accountId)
            schedule();
    });
    connect(registry, &ProviderRegistry::sourceStopped, this, [this](const QString& account) {
        if (account == m_accountId) {
            invalidate();
            m_settings->cancelRemoteApplications({}, false);
            m_lastConnectionState.clear();
            m_nativeKnown = false;
            m_nativeWritable.clear();
            m_confirmed.clear();
            emit changed();
        }
    });
}

SettingsSyncController::~SettingsSyncController()
{
    m_registry->cancelSourceScope(m_accountId, Scope);
}

QCoro::Task<void> SettingsSyncController::loadLocalAsync()
{
    if (std::exchange(m_loading, true))
        co_return;
    QPointer<SettingsSyncController> guard(this);
    const auto finished = qScopeGuard([guard] {
        if (guard)
            guard->m_loading = false;
    });
    const auto controls = co_await m_database->loadValuesAsync({ QStringLiteral("settingsSync/enabled"),
        QStringLiteral("settingsSync/accountId"), OverridesKey, RecoveryStateKey });
    if (!guard)
        co_return;
    if (controls.isEmpty()) {
        loadFailed();
        co_return;
    }
    const QString accountId = controls.value(QStringLiteral("settingsSync/accountId")).toString();
    const auto stored = co_await m_database->loadValuesAsync({ stateKey(accountId) });
    if (!guard)
        co_return;
    if (stored.isEmpty()) {
        loadFailed();
        co_return;
    }
    if (std::exchange(m_loadFailed, false)) {
        m_persistenceFailed = false;
        m_problem.clear();
    }
    m_enabled = controls.value(QStringLiteral("settingsSync/enabled"), QStringLiteral("true")).toString()
        != QStringLiteral("false");
    m_accountId = accountId;
    try {
        m_overrides = parseMap(controls.value(OverridesKey).toString(), 64 * 1024);
        m_audioFilterRecovery = parseMap(controls.value(RecoveryStateKey).toString(), 64 * 1024);
        m_savedOverrides.read(QJsonObject::fromVariantMap(m_overrides));
        m_savedRecovery.read(QJsonObject::fromVariantMap(m_audioFilterRecovery));
        m_savedControls = controlValues();
        if (!m_accountId.isEmpty())
            restoreLedger(stored.first().toString());
    } catch (const std::exception&) {
        // Retry must read the original controls and ledger again. A parse
        // error may have left only part of the replica in memory.
        m_keys.clear();
        m_replica.clear();
        m_counter = QStringLiteral("0");
        resetLibrary();
        loadFailed();
        co_return;
    }
    m_loaded = true;
    // Recovery consumes explicit unfinished applications, never a replica/local
    // difference. In particular an off -> local locale edit -> restart is inert.
    co_await m_settings->recoverUnfinishedApplications();
    if (!guard)
        co_return;
    reconcileAccounts();
    if ((m_enabled || deviceDocumentDeletionPending()) && m_foreground)
        m_refreshTimer.start();
    emit changed();
}

QVariantList SettingsSyncController::accounts() const
{
    QVariantList result;
    for (const auto& item : m_registry->accounts()) {
        auto row = item.toMap();
        const auto id = row.value(QStringLiteral("id")).toString();
        const QStringList granted = m_registry->grantedCapabilities(row.value(QStringLiteral("moduleId")).toString());
        const bool declared = granted.contains(Preferences) || granted.contains(Storage);
        row.insert(QStringLiteral("syncSupported"),
            row.value(QStringLiteral("connectionState")).toString() == QStringLiteral("active")
                ? m_registry->hasCapability(id, Preferences) || m_storage->available(id)
                : declared);
        row.insert(QStringLiteral("syncLabel"),
            row.value(QStringLiteral("providerName")).toString() + QStringLiteral(" — ")
                + row.value(QStringLiteral("label")).toString());
        result.append(row);
    }
    return result;
}

bool SettingsSyncController::accountActive(bool allowRetry) const
{
    for (const auto& item : m_registry->accounts()) {
        const auto row = item.toMap();
        if (row.value(QStringLiteral("id")).toString() == m_accountId)
            return row.value(QStringLiteral("enabled")).toBool()
                && (row.value(QStringLiteral("connectionState")).toString() == QStringLiteral("active")
                    || (allowRetry && row.value(QStringLiteral("running")).toBool()
                        && m_registry->phase(m_accountId) == AccountPhase::Failed));
    }
    return false;
}

bool SettingsSyncController::keyEnabled(const QString& key, const QVariant& value) const
{
    const auto *spec = findSettingSpec(key);
    if (!spec || !settingSupportedOnPlatform(*spec) || !m_settings->settingReadable(key))
        return false;
    const auto policy = settingSyncPolicy(*spec, value);
    if (policy == SettingSyncPolicy::Never)
        return false;
    const auto overrides = m_overrides.value(m_accountId).toMap();
    if (overrides.contains(key))
        return overrides.value(key).toBool();
    return policy == SettingSyncPolicy::PortableDefault;
}

bool SettingsSyncController::valueSupported(const QString& key, const QVariant& value) const
{
    return m_settings->supportsSyncValue(key, value);
}

bool SettingsSyncController::retainDocumentKey(const QString& key)
{
    // Leave existing output and consent entries untouched on the server.
    // No local value for these keys can be imported, seeded or repaired.
    if (const auto *spec = findSettingSpec(key))
        return spec->syncPolicy != SettingSyncPolicy::Never || deviceOutputOrConsent(key);
    // Unknown future settings survive round trips, but reserved stores are never
    // application settings even when a peer supplies them as document entries.
    for (const auto& prefix :
        { "settingsSync/", "settings/", "accounts/", "providers/", "credentials/", "origins/", "certificates/",
            "trust/", "tls/", "client/", "device/", "uiSession/", "session/", "cache/", "diagnostics/" })
        if (key.startsWith(QLatin1String(prefix)))
            return false;
    if (key == QStringLiteral("deviceId") || key == QStringLiteral("deviceIdentity")
        || key == QStringLiteral("providerAccounts") || key == QStringLiteral("token")
        || key == QStringLiteral("password"))
        return false;
    return true;
}

QString SettingsSyncController::backend(const QString& key) const
{
    const auto *spec = findSettingSpec(key);
    if (!spec || spec->syncPolicy == SettingSyncPolicy::Never)
        return QStringLiteral("none");
    // The audio library needs a document of its own beside the settings one.
    if (key == AudioFilterKey)
        return m_storageAvailable && (m_storageDocuments == 0 || m_storageDocuments >= 2) ? QStringLiteral("library")
                                                                                          : QStringLiteral("none");
    if (spec->nativePreference[0] && !m_nativeKnown)
        return QStringLiteral("none");
    if (m_nativeKnown && spec->nativePreference[0]
        && m_nativeWritable.contains(QString::fromLatin1(spec->nativePreference)))
        return QStringLiteral("native");
    if (m_storageAvailable)
        return QStringLiteral("spool");
    return QStringLiteral("none");
}

QVariantMap SettingsSyncController::states() const
{
    QVariantMap result;
    QString label;
    for (const auto& item : accounts()) {
        const auto row = item.toMap();
        if (row.value(QStringLiteral("id")).toString() == m_accountId) {
            label = row.value(QStringLiteral("syncLabel")).toString();
            break;
        }
    }
    const bool active = accountActive();
    for (const auto& spec : settingSpecs()) {
        const auto key = QString::fromLatin1(spec.key);
        const bool eligible = spec.syncPolicy != SettingSyncPolicy::Never && settingSupportedOnPlatform(spec);
        const bool on = eligible && keyEnabled(key, m_settings->value(key));
        const auto channel = eligible ? backend(key) : QStringLiteral("none");
        const bool library = channel == QStringLiteral("library");
        const auto record = m_keys.value(key).toMap();
        auto channelProblem = channel == QStringLiteral("native") ? m_nativeProblem : m_storageProblem;
        if (library && channelProblem.isEmpty())
            channelProblem = m_libraryProblem;
        QString status;
        QString help;
        if (!eligible || !m_enabled || !on)
            status = QStringLiteral("off");
        else if (m_accountId.isEmpty())
            status = QStringLiteral("unsupported");
        else if (!active)
            status = QStringLiteral("offline");
        else if (!m_persistenceFailed && !channelProblem.isEmpty()
            && (channel == QStringLiteral("native") ? m_nativeOffline : m_storageOffline))
            status = QStringLiteral("offline");
        else if (m_persistenceFailed || !m_problem.isEmpty()
            || (channel == QStringLiteral("native") && !m_nativeProblem.isEmpty())
            || ((channel == QStringLiteral("spool") || library) && !channelProblem.isEmpty()))
            status = QStringLiteral("error");
        else if (channel == QStringLiteral("none") && m_nativeKnown)
            status = QStringLiteral("unsupported");
        else if (library)
            status = m_busy                                     ? QStringLiteral("saving")
                : m_libraryConfirmed && !m_libraryChoicePending ? QStringLiteral("synced")
                                                                : QStringLiteral("pending");
        else if (m_replica.contains(key)
            && (!valueSupported(key, m_replica.value(key).value) || !keyEnabled(key, m_replica.value(key).value)))
            status = QStringLiteral("unsupported");
        else if (m_busy)
            status = QStringLiteral("saving");
        else if (!m_confirmed.contains(key) || record.value(QStringLiteral("bootstrap"), true).toBool()
            || record.contains(QStringLiteral("intent")))
            status = QStringLiteral("pending");
        else
            status = QStringLiteral("synced");
        if (channel == QStringLiteral("native"))
            help = tr("Changes the provider’s own preference.");
        else if (channel == QStringLiteral("spool") || library)
            help = tr("Spool-specific sync. Does not change the provider’s settings.");
        else
            help = tr("This account does not support synchronizing this setting.");
        if (!label.isEmpty())
            help += QLatin1Char(' ') + label;
        help += QLatin1Char(' ') + (status == QStringLiteral("off") ? tr("Local only.") : status);
        if (library && !m_libraryNotice.isEmpty())
            help += QLatin1Char(' ') + m_libraryNotice;
        if (library && m_libraryChoicePending)
            help += QLatin1Char(' ') + tr("Choose how to combine this device’s audio chains with the account’s.");
        if (!channelProblem.isEmpty())
            help += QLatin1Char(' ') + channelProblem;
        if (!m_problem.isEmpty())
            help += QLatin1Char(' ') + m_problem;
        result.insert(key,
            QVariantMap { { QStringLiteral("eligible"), eligible }, { QStringLiteral("enabled"), on },
                { QStringLiteral("backend"), channel }, { QStringLiteral("status"), status },
                { QStringLiteral("help"), help } });
    }
    return result;
}

bool SettingsSyncController::accountKept() const
{
    return !m_registry->accountListSaved() || m_registry->keepSyncState(m_accountId)
        || m_registry->keptAccountIds().contains(m_accountId);
}

QString SettingsSyncController::status() const
{
    if (m_loadFailed)
        return QStringLiteral("saveFailed");
    if (!m_enabled)
        return QStringLiteral("off");
    if (m_persistenceFailed)
        return QStringLiteral("saveFailed");
    if (m_accountId.isEmpty()) {
        for (const auto& item : accounts())
            if (item.toMap().value(QStringLiteral("syncSupported")).toBool()
                && item.toMap().value(QStringLiteral("connectionState")).toString() == QStringLiteral("starting"))
                return QStringLiteral("starting");
        return QStringLiteral("noAccount");
    }
    for (const auto& item : accounts()) {
        const auto row = item.toMap();
        if (row.value(QStringLiteral("id")).toString() != m_accountId)
            continue;
        if (row.value(QStringLiteral("needsSignIn")).toBool())
            return QStringLiteral("signedOut");
        const auto connection = row.value(QStringLiteral("connectionState")).toString();
        if (connection == QStringLiteral("starting"))
            return QStringLiteral("starting");
        if (connection == QStringLiteral("failed"))
            return QStringLiteral("failed");
        if (!accountActive())
            return QStringLiteral("inactive");
        if (!row.value(QStringLiteral("syncSupported")).toBool())
            return QStringLiteral("unsupported");
        if (m_nativeOffline || m_storageOffline)
            return QStringLiteral("offline");
        if (!m_problem.isEmpty() || !m_nativeProblem.isEmpty() || !m_storageProblem.isEmpty())
            return QStringLiteral("error");
        if (!m_conflicts.isEmpty())
            return QStringLiteral("conflict");
        if (busy())
            return QStringLiteral("syncing");
        for (auto it = m_keys.cbegin(); it != m_keys.cend(); ++it)
            if (it.value().toMap().contains(QStringLiteral("intent"))
                && keyEnabled(it.key(), m_settings->value(it.key())))
                return QStringLiteral("pending");
        return QStringLiteral("synced");
    }
    return accountKept() ? QStringLiteral("unloaded") : QStringLiteral("removed");
}

QString SettingsSyncController::summary() const
{
    const auto state = status();
    if (state == QStringLiteral("off"))
        return tr("Settings stay on this device.");
    if (state == QStringLiteral("noAccount"))
        return tr("Choose an account that supports settings sync.");
    if (state == QStringLiteral("removed"))
        return tr("Your sync account was removed. Choose another account.");
    if (state == QStringLiteral("unloaded"))
        return tr("The provider for your sync account did not load. Sync resumes when it is installed again.");
    if (state == QStringLiteral("signedOut"))
        return tr("Sign in to your sync account again to resume.");
    if (state == QStringLiteral("starting"))
        return tr("Connecting to your sync account…");
    if (state == QStringLiteral("inactive"))
        return tr("Sync is paused while this account is not the active profile.");
    if (state == QStringLiteral("failed"))
        return tr("Cannot reach your sync account. Reconnect to resume.");
    if (state == QStringLiteral("unsupported"))
        return tr("This account does not support settings sync.");
    if (state == QStringLiteral("offline"))
        return tr("Changes are kept on this device until you are back online.");
    if (state == QStringLiteral("saveFailed"))
        return tr("Could not save settings on this device. Try again to recover.");
    if (state == QStringLiteral("error"))
        return tr("Could not sync settings. Your local settings are kept.");
    if (state == QStringLiteral("syncing"))
        return tr("Synchronizing settings…");
    if (state == QStringLiteral("conflict"))
        return tr("Some settings changed on both devices. Choose which values to keep.");
    if (state == QStringLiteral("pending"))
        return tr("Local changes are waiting to sync.");
    return tr("Settings sync is up to date.");
}

QString SettingsSyncController::problemDetail() const
{
    QStringList details;
    for (const auto& problem : { m_problem, m_nativeProblem, m_storageProblem })
        if (!problem.isEmpty())
            details.append(problem);
    return details.join(QLatin1Char('\n'));
}

bool SettingsSyncController::customized() const
{
    return !m_overrides.value(m_accountId).toMap().isEmpty();
}

QString SettingsSyncController::accountChangeWarning() const
{
    return tr("Changing the settings sync account discards unsent changes for the previous account. "
              "The selected account’s saved settings will be loaded first. Continue?");
}

quint64 SettingsSyncController::keyGeneration(const QString& key) const
{
    return m_keys.value(key).toMap().value(QStringLiteral("generation")).toString().toULongLong();
}

QVariantMap SettingsSyncController::serializedLedger() const
{
    if (m_accountId.isEmpty() || m_loadFailed)
        return {};
    // A union of individually bounded remote winners can exceed the wire
    // budget. Keep that bounded local union durably; encoding for upload then
    // reports the size error without forgetting an acknowledged winner.
    QVariantMap replica;
    for (auto it = m_replica.cbegin(); it != m_replica.cend(); ++it)
        if (retainDocumentKey(it.key()))
            replica.insert(it.key(), entryMap(*it));
    QVariantMap state { { QStringLiteral("format"), 1 }, { QStringLiteral("counter"), m_counter },
        { QStringLiteral("keys"), m_keys },
        { QStringLiteral("replica"),
            QVariantMap { { QStringLiteral("format"), 1 }, { QStringLiteral("entries"), replica } } } };
    if (m_library.linked) {
        try {
            // A library too large to upload is relinked on the next start
            // rather than kept as a ledger that cannot be read back.
            Doc::encode(m_library.replica);
            Doc::encode(m_library.device);
            state.insert(QStringLiteral("library"),
                QVariantMap { { QStringLiteral("replica"), entriesMap(m_library.replica) },
                    { QStringLiteral("device"), entriesMap(m_library.device) } });
        } catch (const std::invalid_argument&) {
        }
    }
    const auto serialized = json(state);
    if (serialized.toUtf8().size() > 256 * 1024)
        throw std::runtime_error("oversized_local_sync_state");
    return { { stateKey(m_accountId), serialized } };
}

// Each window has its own replica. Compare with this window's last snapshot,
// but apply the changed keys to the row under the database writer lock.
QCoro::Task<void> SettingsSyncController::saveWithLedger(QVariantMap values, SettingChanges changes)
{
    const auto key = stateKey(m_accountId);
    const auto text = values.value(key).toByteArray();
    if (!text.isEmpty()) {
        values.remove(key);
        changes.insert(key,
            [before = m_savedLedger, now = QJsonDocument::fromJson(text).object()](
                const QString& stored) -> std::optional<QString> {
                if (*before == now)
                    return stored;
                const auto saved = QJsonDocument::fromJson(stored.toUtf8()).object();
                if (!stored.isEmpty()
                    && (saved.value("format").toInt() != 1
                        || saved.value("replica").toObject().value("format").toInt() != 1
                        || !Doc::validClock(saved.value("counter").toString()) || !saved.value("keys").isObject()
                        || !saved.value("replica").toObject().value("entries").isObject()))
                    return std::nullopt;
                auto next = now;
                if (!saved.isEmpty() && saved != *before) {
                    const auto entries = [](const QJsonObject& ledger) {
                        return ledger.value("replica").toObject().value("entries").toObject();
                    };
                    const auto previous = before->value("keys").toObject();
                    const auto current = now.value("keys").toObject();
                    const auto oldEntries = entries(*before);
                    const auto newEntries = entries(now);
                    const auto savedKeys = saved.value("keys").toObject();
                    const auto savedEntries = entries(saved);
                    auto keys = SavedChanges::apply(savedKeys, previous, current);
                    auto replica = SavedChanges::apply(savedEntries, oldEntries, newEntries);
                    // A reset or acknowledgement cannot retire another window's pending edit.
                    for (auto it = savedKeys.begin(); it != savedKeys.end(); ++it) {
                        const auto id = it.key();
                        const auto old = previous.value(id).toObject();
                        const auto row = it.value().toObject();
                        if (row.value("intent") != old.value("intent")
                            && current.value(id).toObject().value("generation") == old.value("generation")) {
                            keys.insert(id, row);
                            replica.insert(id, savedEntries.value(id));
                        }
                    }
                    // A later read in this window may have seen an earlier remote winner.
                    for (auto it = savedEntries.begin(); it != savedEntries.end(); ++it) {
                        const auto id = it.key();
                        if (it.value() == oldEntries.value(id) || it.value() == replica.value(id))
                            continue;
                        const auto held = mapEntry(it.value().toObject().toVariantMap());
                        if (!Doc::validClock(held.clock) || !Doc::validNonce(held.nonce))
                            return std::nullopt;
                        if (!replica.contains(id)
                            || Doc::compareStamps(held, mapEntry(replica.value(id).toObject().toVariantMap())) > 0)
                            replica.insert(id, it.value());
                    }
                    next.insert("keys", keys);
                    next.insert("replica", QJsonObject { { "format", 1 }, { "entries", replica } });
                    if (now.value("library") == before->value("library"))
                        next.insert("library", saved.value("library"));
                    if (Doc::compareClocks(saved.value("counter").toString(), now.value("counter").toString()) > 0)
                        next.insert("counter", saved.value("counter"));
                }
                const auto result = QJsonDocument(next).toJson(QJsonDocument::Compact);
                if (result.size() > 256 * 1024)
                    return std::nullopt;
                *before = now;
                return next == saved ? stored : QString::fromUtf8(result);
            });
    }
    return m_database->saveSettings(std::move(values), std::move(changes));
}

QVariantMap SettingsSyncController::controlValues() const
{
    return { { QStringLiteral("settingsSync/enabled"), m_enabled ? QStringLiteral("true") : QStringLiteral("false") },
        { QStringLiteral("settingsSync/accountId"), m_accountId } };
}

// Only what this window changed: another one may have turned sync off.
QVariantMap SettingsSyncController::serializedControls()
{
    auto changed = controlValues();
    const auto before = std::exchange(m_savedControls, changed);
    changed.removeIf([&](const auto& entry) { return before.value(entry.key()) == entry.value(); });
    return changed;
}

SettingChanges SettingsSyncController::controlChanges() const
{
    return { { OverridesKey, m_savedOverrides.save(QJsonObject::fromVariantMap(m_overrides)) },
        { RecoveryStateKey, m_savedRecovery.save(QJsonObject::fromVariantMap(m_audioFilterRecovery)) } };
}

void SettingsSyncController::restoreLedger(const QString& serialized)
{
    const auto state = parseMap(serialized);
    m_savedLedger = std::make_shared<QJsonObject>(QJsonObject::fromVariantMap(state));
    if (state.isEmpty())
        return;
    if (state.value(QStringLiteral("format")).toInt() != 1)
        throw std::runtime_error("invalid_local_sync_format");
    const auto counter = state.value(QStringLiteral("counter")).toString();
    const auto replica = state.value(QStringLiteral("replica")).toMap();
    const auto replicaRows = replica.value(QStringLiteral("entries")).toMap();
    if (!Doc::validClock(counter) || replica.value(QStringLiteral("format")).toInt() != 1 || replicaRows.size() > 512)
        throw std::runtime_error("invalid_local_sync_replica");
    m_counter = counter;
    for (auto it = replicaRows.cbegin(); it != replicaRows.cend(); ++it) {
        const auto decoded = Doc::decode(QVariantMap { { QStringLiteral("format"), 1 },
                                             { QStringLiteral("entries"), QVariantMap { { it.key(), it.value() } } } },
            retainDocumentKey);
        if (decoded.status != Doc::DecodeStatus::Valid)
            throw std::runtime_error("invalid_local_sync_entry");
        m_replica.insert(decoded.entries);
    }
    m_counter = Doc::maximumClock(m_replica, m_counter);
    if (const auto library = state.value(QStringLiteral("library")).toMap(); !library.isEmpty()) {
        m_library = { true, mapEntries(library.value(QStringLiteral("replica"))),
            mapEntries(library.value(QStringLiteral("device"))) };
        m_counter = Doc::maximumClock(m_library.device, Doc::maximumClock(m_library.replica, m_counter));
    }
    const auto keys = state.value(QStringLiteral("keys")).toMap();
    if (keys.size() > settingSpecs().size())
        throw std::runtime_error("invalid_local_sync_keys");
    for (auto it = keys.cbegin(); it != keys.cend(); ++it) {
        const auto *spec = findSettingSpec(it.key());
        if (!spec || spec->syncPolicy == SettingSyncPolicy::Never)
            continue;
        auto row = it.value().toMap();
        const auto intent = row.value(QStringLiteral("intent")).toMap();
        const auto seen = row.value(QStringLiteral("seen")).toMap();
        for (auto writer = seen.cbegin(); writer != seen.cend(); ++writer) {
            if (!Doc::validNonce(writer.key()) || !Doc::validClock(writer.value().toString()))
                throw std::runtime_error("invalid_local_writer_stamp");
        }
        if (row.contains(QStringLiteral("writer")) && !Doc::validNonce(row.value(QStringLiteral("writer")).toString()))
            throw std::runtime_error("invalid_local_writer");
        if (row.contains(QStringLiteral("generation"))) {
            bool valid = false;
            row.value(QStringLiteral("generation")).toString().toULongLong(&valid);
            if (!valid)
                throw std::runtime_error("invalid_local_commit_generation");
        }
        if (intent.contains(QStringLiteral("entry"))) {
            const auto stamp = mapEntry(intent.value(QStringLiteral("entry")).toMap());
            if (!Doc::validClock(stamp.clock) || !Doc::validNonce(stamp.nonce))
                throw std::runtime_error("invalid_local_intent_stamp");
        }
        if (!intent.isEmpty() && !valueSupported(it.key(), intent.value(QStringLiteral("value"))))
            row.remove(QStringLiteral("intent"));
        if (!m_enabled || !keyEnabled(it.key(), m_settings->value(it.key())))
            row.insert(QStringLiteral("bootstrap"), true);
        m_keys.insert(it.key(), row);
    }
}

void SettingsSyncController::resetKey(const QString& key)
{
    // Keep the last observed account entry and any pending local edit.
    // When sync resumes, compare both against that baseline before writing.
    auto row = m_keys.value(key).toMap();
    row.remove(QStringLiteral("policyPaused"));
    row.insert(QStringLiteral("bootstrap"), true);
    m_keys.insert(key, row);
    m_conflicts.remove(key);
    m_deferred.remove(key);
    m_confirmed.remove(key);
    // A deletion while paused is local until the viewer chooses how to rejoin.
    if (key == AudioFilterKey)
        resetLibrary();
    m_settings->cancelRemoteApplications(key);
}

void SettingsSyncController::resetLibrary()
{
    m_library = {};
    m_libraryChoice.clear();
    m_libraryChoicePending = false;
    m_libraryChoiceCounts.clear();
    m_libraryChoiceProblem.clear();
    m_deviceDocumentProblem.clear();
    m_libraryNotice.clear();
    if (m_settings)
        m_settings->setAudioFilterSyncNotes({});
    m_libraryConfirmed = false;
    m_libraryProblem.clear();
}

void SettingsSyncController::invalidate()
{
    m_generation.invalidate();
    m_deferred.clear();
    m_debounce.stop();
    m_registry->cancelSourceScope(m_accountId, Scope);
}

void SettingsSyncController::setEnabled(bool enabled)
{
    // A choice made now could not be saved: keep the notice and its Retry.
    if (m_loadFailed) {
        emit changed();
        return;
    }
    if (m_enabled == enabled)
        return;
    invalidate();
    m_enabled = enabled;
    m_problem.clear();
    m_nativeProblem.clear();
    m_storageProblem.clear();
    m_persistenceFailed = false;
    for (const auto& spec : settingSpecs())
        if (spec.syncPolicy != SettingSyncPolicy::Never)
            resetKey(QString::fromLatin1(spec.key));
    if ((enabled || deviceDocumentDeletionPending()) && m_foreground)
        m_refreshTimer.start();
    else
        m_refreshTimer.stop();
    persistControls(serializedLedger());
    emit changed();
}

void SettingsSyncController::setAccountId(const QString& id)
{
    if (m_loadFailed || m_registry->accountListUnreadable()) {
        emit changed();
        return;
    }
    if (id.isEmpty() || id == m_accountId)
        return;
    bool exists = false;
    for (const auto& account : m_registry->accountList())
        if (account.id == id)
            exists = true;
    if (!exists)
        return;
    if (m_accountId.isEmpty()) {
        selectAccount(id);
        return;
    }
    m_pendingAccountId = id;
    emit changed();
}

void SettingsSyncController::confirmAccountChange(bool approved)
{
    const auto id = std::exchange(m_pendingAccountId, {});
    if (approved && !id.isEmpty())
        selectAccount(id);
    emit changed();
}

void SettingsSyncController::selectAccount(const QString& id)
{
    invalidate();
    QVariantMap cleared;
    if (!m_accountId.isEmpty())
        cleared.insert(stateKey(m_accountId), QString());
    m_settings->cancelRemoteApplications();
    m_accountId = id;
    m_savedLedger = std::make_shared<QJsonObject>();
    m_conflicts.clear();
    m_keys.clear();
    m_replica.clear();
    resetLibrary();
    m_storageDocuments = 0;
    m_counter = QStringLiteral("0");
    m_confirmed.clear();
    m_deferred.clear();
    m_nativeKnown = false;
    m_nativeWritable.clear();
    m_storageAvailable = m_storage->available(id);
    m_lastConnectionState.clear();
    m_problem.clear();
    m_nativeProblem.clear();
    m_storageProblem.clear();
    m_persistenceFailed = false;
    cleared.insert(stateKey(id), QString());
    persistControls(cleared);
    emit changed();
}

void SettingsSyncController::setSettingEnabled(const QString& key, bool enabled)
{
    setSettingsEnabled({ key }, enabled);
}

void SettingsSyncController::setSettingsEnabled(const QStringList& keys, bool enabled)
{
    if (m_accountId.isEmpty())
        return;
    auto overrides = m_overrides.value(m_accountId).toMap();
    QStringList changedKeys;
    for (const auto& key : keys) {
        const auto *spec = findSettingSpec(key);
        if (!spec || spec->syncPolicy == SettingSyncPolicy::Never || !settingSupportedOnPlatform(*spec)
            || (overrides.contains(key) && overrides.value(key).toBool() == enabled))
            continue;
        overrides.insert(key, enabled);
        changedKeys.append(key);
    }
    if (changedKeys.isEmpty())
        return;
    invalidate();
    m_overrides.insert(m_accountId, overrides);
    for (const auto& key : changedKeys)
        resetKey(key);
    persistControls(serializedLedger());
    emit changed();
}

void SettingsSyncController::resetSettingOverrides()
{
    const auto overrides = m_overrides.value(m_accountId).toMap();
    if (overrides.isEmpty())
        return;
    invalidate();
    m_overrides.remove(m_accountId);
    for (auto it = overrides.cbegin(); it != overrides.cend(); ++it)
        resetKey(it.key());
    persistControls(serializedLedger());
    emit changed();
}

QVariantMap SettingsSyncController::settingConflicts() const
{
    QVariantMap choices;
    if (m_conflicts.isEmpty() || m_conflictsDeferred || !accountActive())
        return choices;
    for (auto it = m_conflicts.cbegin(); it != m_conflicts.cend(); ++it) {
        const auto& spec = *findSettingSpec(it.key());
        const auto label = [&spec](const QVariant& value) {
            if (spec.type == SettingType::Toggle)
                return value.toBool() ? tr("On") : tr("Off");
            const auto text = value.toString();
            if (spec.target == SettingTarget::AudioLanguage || spec.target == SettingTarget::SubtitleLanguage) {
                if (text.isEmpty())
                    return tr("Any language");
                return QLocale::languageToString(QLocale::codeToLanguage(text));
            }
            for (qsizetype i = 0; i < spec.choiceCount; ++i)
                if (text == QLatin1String(spec.choices[i].value))
                    return settingText(spec.choices[i].label).replace(QStringLiteral("%1"), tr("preferred language"));
            return text.isEmpty() ? tr("Default") : text + QString::fromUtf8(spec.unit);
        };
        const auto intent = m_keys.value(it.key()).toMap().value(QStringLiteral("intent")).toMap();
        choices.insert(it.key(),
            QVariantMap { { QStringLiteral("title"), settingText(spec.title) },
                { QStringLiteral("device"), label(intent.value(QStringLiteral("value"))) },
                { QStringLiteral("account"), label(it->value) } });
    }
    return choices;
}

void SettingsSyncController::deferSettingConflicts()
{
    m_conflictsDeferred = true;
    emit changed();
}

void SettingsSyncController::resolveSettingConflicts(const QStringList& keys, bool keepDevice)
{
    // Record one answer for the displayed setting or the remaining group
    // in a single save. Read again before sending any local winners.
    const auto before = m_conflicts.size();
    for (const auto& key : keys) {
        if (!m_conflicts.contains(key))
            continue;
        const auto observed = m_conflicts.take(key);
        auto row = m_keys.value(key).toMap();
        if (!keepDevice)
            row.remove(QStringLiteral("intent"));
        if (observed.clock.isEmpty())
            row.insert(QStringLiteral("nativeValue"), observed.value);
        else {
            auto seen = row.value(QStringLiteral("seen")).toMap();
            seen.insert(observed.nonce, observed.clock);
            row.insert(QStringLiteral("seen"), seen);
            m_replica.insert(key, observed);
        }
        m_keys.insert(key, row);
    }
    if (before == m_conflicts.size())
        return;
    persistControls(serializedLedger());
    emit changed();
}

bool SettingsSyncController::needsChoice(const QString& key, QVariantMap& row, const Doc::Entry& observed)
{
    const auto intent = row.value(QStringLiteral("intent")).toMap();
    if (intent.isEmpty())
        return false;
    const auto local = intent.value(QStringLiteral("value"));
    const bool native = observed.clock.isEmpty();
    const auto previous = native ? row.value(QStringLiteral("nativeValue")) : m_replica.value(key).value;
    // A reply can belong to our previous edit, even after a pause.
    const bool ownWrite = native ? row.value(QStringLiteral("sentNative")) == observed.value
                                 : row.value(QStringLiteral("sent")).toMap() == entryMap(observed);
    if (local == observed.value || (!ownWrite && local == previous)) {
        row.remove(QStringLiteral("intent"));
        return false;
    }
    if (ownWrite || previous == observed.value)
        return false;
    if (!m_conflicts.contains(key) || m_conflicts.value(key).value != observed.value)
        m_conflictsDeferred = false;
    m_conflicts.insert(key, observed);
    return true;
}

bool SettingsSyncController::audioFilterRecoveryAvailable() const
{
    return audioFilterRecoveryEnabled()
        || (m_enabled && m_storageAvailable && keyEnabled(AudioFilterKey, m_settings->value(AudioFilterKey)));
}

bool SettingsSyncController::audioFilterRecoveryEnabled() const
{
    return m_audioFilterRecovery.value(m_accountId).toMap().value(QStringLiteral("enabled")).toBool();
}

void SettingsSyncController::setAudioFilterRecoveryEnabled(bool enabled)
{
    if (m_accountId.isEmpty() || !audioFilterRecoveryAvailable() || audioFilterRecoveryEnabled() == enabled)
        return;
    if (!enabled)
        invalidate();
    auto recovery = m_audioFilterRecovery.value(m_accountId).toMap();
    if (enabled || recovery.contains(QStringLiteral("key"))) {
        recovery.insert(QStringLiteral("enabled"), enabled);
        m_audioFilterRecovery.insert(m_accountId, recovery);
    } else {
        m_audioFilterRecovery.remove(m_accountId);
    }
    persistControls();
    schedule();
    emit changed();
}

void SettingsSyncController::resolveAudioLibraryChoice(const QString& choice)
{
    if (!m_libraryChoicePending
        || (choice != QStringLiteral("account") && choice != QStringLiteral("device")
            && choice != QStringLiteral("merge")))
        return;
    m_libraryChoice = choice;
    m_libraryChoicePending = false;
    m_libraryChoiceProblem.clear();
    schedule(0, true);
    emit changed();
}

void SettingsSyncController::loadFailed()
{
    m_loaded = false;
    m_loadFailed = true;
    m_persistenceFailed = true;
    m_problem = tr("Saved settings sync state could not be read. Sync is paused; try again, or restart Spool.");
    emit changed();
}

void SettingsSyncController::persistControls(QVariantMap extra)
{
    if (m_loadFailed)
        return;
    auto serialized = serializedControls();
    for (auto it = extra.cbegin(); it != extra.cend(); ++it)
        serialized.insert(it.key(), it.value());
    ++m_controlWrites;
    Async::runScoped(
        this, saveWithLedger(serialized, controlChanges()),
        [this] {
            --m_controlWrites;
            schedule();
            emit changed();
        },
        [this](const std::exception_ptr&) {
            --m_controlWrites;
            persistenceFailed();
        },
        "settings sync controls");
}

void SettingsSyncController::reconcileAccounts()
{
    if (!m_loaded)
        return;
    // Controls outlive a switch of sync account. Retire them only after a
    // saved removal, including one that finished while sync was loading.
    QVariantMap cleared;
    if (m_registry->restored() && m_registry->accountListSaved() && !m_registry->accountListUnreadable()) {
        const auto kept = m_registry->keptAccountIds();
        for (const auto& id : m_overrides.keys() + m_audioFilterRecovery.keys()) {
            if (kept.contains(id) || m_registry->keepSyncState(id))
                continue;
            m_overrides.remove(id);
            m_audioFilterRecovery.remove(id);
            cleared.insert(stateKey(id), QString());
        }
    }
    if (m_accountId.isEmpty()) {
        // Prefer accounts that can store a complete document. Preserve
        // connection order among accounts offering the same channels.
        QString preferencesAccount;
        bool waitingForPreferences = false;
        bool waitingForStorage = false;
        for (const auto& item : m_registry->accounts()) {
            const auto row = item.toMap();
            if (!row.value(QStringLiteral("enabled")).toBool() && !row.value(QStringLiteral("pendingEnabled")).toBool())
                continue;
            const auto state = row.value(QStringLiteral("connectionState")).toString();
            if (state == QStringLiteral("starting")) {
                const QStringList granted
                    = m_registry->grantedCapabilities(row.value(QStringLiteral("moduleId")).toString());
                if (granted.contains(Storage)) {
                    waitingForStorage = true;
                    break;
                }
                if (granted.contains(Preferences) && preferencesAccount.isEmpty())
                    waitingForPreferences = true;
                continue;
            }
            const auto id = row.value(QStringLiteral("id")).toString();
            if (state != QStringLiteral("active"))
                continue;
            if (m_storage->available(id)) {
                selectAccount(id);
                break;
            }
            if (preferencesAccount.isEmpty() && !waitingForPreferences && m_registry->hasCapability(id, Preferences))
                preferencesAccount = id;
        }
        if (m_accountId.isEmpty() && !waitingForStorage && !preferencesAccount.isEmpty())
            selectAccount(preferencesAccount);
    } else {
        bool found = false;
        for (const auto& item : m_registry->accounts()) {
            const auto row = item.toMap();
            if (row.value(QStringLiteral("id")).toString() != m_accountId)
                continue;
            found = true;
            const auto state = row.value(QStringLiteral("connectionState")).toString();
            m_storageAvailable = m_storage->available(m_accountId);
            if (state != m_lastConnectionState) {
                invalidate();
                m_lastConnectionState = state;
                m_confirmed.clear();
                if (state != QStringLiteral("active"))
                    m_settings->cancelRemoteApplications({}, false);
                if (state == QStringLiteral("active"))
                    schedule();
            }
            break;
        }
        if (!found && accountKept()) {
            // Its source did not load. Keep everything until it is back.
            m_storageAvailable = false;
            const auto state = QStringLiteral("unloaded");
            if (m_lastConnectionState != state) {
                invalidate();
                m_lastConnectionState = state;
                m_confirmed.clear();
                m_settings->cancelRemoteApplications({}, false);
            }
        } else if (!found && m_registry->restored()) {
            invalidate();
            m_conflicts.clear();
            m_keys.clear();
            m_replica.clear();
            resetLibrary();
            m_deferred.clear();
            m_confirmed.clear();
            m_settings->cancelRemoteApplications();
            // Keep a selected-account tombstone so removal cannot silently
            // import a different person's settings on this or the next launch.
            m_problem = tr("The settings sync account was removed. Choose a new sync account.");
            cleared.insert(stateKey(m_accountId), QString());
        }
    }
    if (!cleared.isEmpty())
        persistControls(cleared);
    emit changed();
}

bool SettingsSyncController::current(Token token) const
{
    return m_generation.isCurrent(token) && m_enabled && m_foreground && accountActive(true);
}

void SettingsSyncController::schedule(int delay, bool manual)
{
    m_requested = true;
    m_manualRequested = m_manualRequested || manual;
    if (!m_loaded || (!m_enabled && !deviceDocumentDeletionPending()) || !m_foreground || !accountActive(true)
        || m_persistenceFailed || m_controlWrites || m_pendingLocalCommits || m_busy)
        return;
    if (!m_manualRequested)
        delay = std::max(delay, int(std::max<qint64>(0, FailurePause - (m_clock.elapsed() - m_lastFailure))));
    m_debounce.start(delay);
}

void SettingsSyncController::refresh()
{
    // The first timer tick can fall just short of a minute after startup.
    if (m_lastConnectionState == QStringLiteral("failed") || m_clock.elapsed() - m_lastAttempt >= 60000)
        schedule();
}

void SettingsSyncController::retry()
{
    if (std::exchange(m_conflictsDeferred, false))
        emit changed();
    if (m_loadFailed) {
        Async::runScoped(
            this, loadLocalAsync(), [this] { schedule(0, true); }, [this](const std::exception_ptr&) { loadFailed(); },
            "read settings sync state again");
        return;
    }
    if (m_persistenceFailed) {
        ++m_controlWrites;
        Async::runScoped(
            this, m_settings->retryPendingPersistence(),
            [this] {
                --m_controlWrites;
                m_persistenceFailed = false;
                m_problem.clear();
                persistControls(serializedLedger());
                schedule(0, true);
            },
            [this](const std::exception_ptr&) {
                --m_controlWrites;
                persistenceFailed();
            },
            "recover local settings transaction");
        return;
    }
    schedule(0, true);
}

void SettingsSyncController::setForeground(bool foreground)
{
    if (m_foreground == foreground)
        return;
    m_foreground = foreground;
    if (foreground) {
        if (m_enabled || deviceDocumentDeletionPending())
            m_refreshTimer.start();
        refresh();
    } else {
        invalidate();
        m_settings->cancelRemoteApplications({}, false);
        m_refreshTimer.stop();
    }
}

void SettingsSyncController::startCycle()
{
    if (m_busy || !m_loaded || (!m_enabled && !deviceDocumentDeletionPending()) || !m_foreground || !accountActive(true)
        || m_controlWrites || m_pendingLocalCommits || m_persistenceFailed)
        return;
    m_requested = false;
    m_manualRequested = false;
    m_busy = true;
    m_lastAttempt = m_clock.elapsed();
    m_problem.clear();
    m_nativeProblem.clear();
    m_storageProblem.clear();
    m_nativeOffline = false;
    m_storageOffline = false;
    m_libraryProblem.clear();
    const auto token = m_generation.current();
    emit changed();
    Async::runScoped(
        this, cycle(token), [this, token] { finishCycle(token); },
        [this, token](const std::exception_ptr&) { finishCycle(token, false); }, "settings sync");
}

void SettingsSyncController::finishCycle(Token token, bool success)
{
    m_busy = false;
    if (m_generation.isCurrent(token)) {
        if (!success)
            m_problem = tr("Settings could not be synchronized. Try again.");
        const bool failed = !m_problem.isEmpty() || !m_nativeProblem.isEmpty() || !m_storageProblem.isEmpty();
        m_lastFailure = failed ? m_clock.elapsed() : NoFailure;
    }
    emit changed();
    emit cycleFinished();
    if (m_requested)
        schedule(500);
}

void SettingsSyncController::setIntent(const QString& key, const QVariant& value, bool provisional)
{
    auto row = m_keys.value(key).toMap();
    QVariantMap intent { { QStringLiteral("value"), value },
        { QStringLiteral("generation"), row.value(QStringLiteral("generation"), QStringLiteral("0")) },
        { QStringLiteral("provisional"), provisional } };
    if (!provisional && backend(key) == QStringLiteral("spool")) {
        // The nonce names this key's writer for the life of its local ledger.
        // Starting over gets a new nonce and may start counting from zero.
        if (!row.contains(QStringLiteral("writer")))
            row.insert(QStringLiteral("writer"), Doc::randomNonce());
        const auto entry = Doc::makeEntry(value, m_counter, row.value(QStringLiteral("writer")).toString());
        m_counter = entry.clock;
        intent.insert(QStringLiteral("entry"), entryMap(entry));
    }
    row.insert(QStringLiteral("intent"), intent);
    m_keys.insert(key, row);
    m_confirmed.remove(key);
}

QVariantMap SettingsSyncController::prepareLocalCommit(const QVariantMap& values, const QVariantMap& previous)
{
    ++m_pendingLocalCommits;
    if (m_loadFailed)
        return {};
    // With nobody else switched on, offline edits still belong to the owner.
    // Both lists include saved accounts whose source did not load.
    const auto selected = m_registry->expectedAccountIds();
    const bool anotherViewer = !m_accountId.isEmpty() && !selected.isEmpty() && !selected.contains(m_accountId)
        && m_registry->keptAccountIds().contains(m_accountId);
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        const auto *spec = findSettingSpec(it.key());
        if (!spec || spec->syncPolicy == SettingSyncPolicy::Never)
            continue;
        auto row = m_keys.value(it.key()).toMap();
        if (anotherViewer) {
            // Bootstrap and the audio library also read the device value directly.
            // Keep the owner's copy across edits and restarts until they return.
            if (!row.contains(QStringLiteral("ownerValue")))
                row.insert(QStringLiteral("ownerValue"), previous.value(it.key()));
            m_keys.insert(it.key(), row);
            continue;
        }
        row.remove(QStringLiteral("ownerValue"));
        row.insert(QStringLiteral("generation"), QString::number(keyGeneration(it.key()) + 1));
        m_keys.insert(it.key(), row);
        m_deferred.remove(it.key());
        m_conflicts.remove(it.key());
        if (it.key() == AudioFilterKey) {
            // The library cycle stamps what changed against what it last composed.
            m_libraryConfirmed = false;
            continue;
        }
        if (m_accountId.isEmpty())
            continue;
        const bool enabled = keyEnabled(it.key(), it.value());
        // A device-only font is an automatic policy change. Returning to a
        // portable font still takes the remote baseline unless explicitly excluded.
        const bool deviceFont = !enabled && spec->syncPolicy == SettingSyncPolicy::PortableDefault
            && !m_overrides.value(m_accountId).toMap().contains(it.key())
            && settingSyncPolicy(*spec, it.value()) == SettingSyncPolicy::DeviceOptIn;
        if (deviceFont || (enabled && row.value(QStringLiteral("policyPaused")).toBool())) {
            row.remove(QStringLiteral("intent"));
            row.insert(QStringLiteral("bootstrap"), true);
            row.insert(QStringLiteral("policyPaused"), deviceFont);
            m_keys.insert(it.key(), row);
            m_replica.remove(it.key());
            m_confirmed.remove(it.key());
            continue;
        }
        const bool provisional = !m_enabled || !enabled || row.value(QStringLiteral("bootstrap"), true).toBool()
            || backend(it.key()) == QStringLiteral("none");
        setIntent(it.key(), it.value(), provisional);
    }
    return serializedLedger();
}

void SettingsSyncController::committed(const QVariantMap&)
{
    if (m_pendingLocalCommits > 0)
        --m_pendingLocalCommits;
    schedule(500);
    emit changed();
}

void SettingsSyncController::persistenceFailed()
{
    m_persistenceFailed = true;
    invalidate();
    m_problem = tr("Settings could not be saved locally. Sync is paused; try again after storage is available.");
    emit changed();
}

bool SettingsSyncController::remoteApplicationAllowed(const QString& key, const QString& account) const
{
    return m_enabled && account == m_accountId && keyEnabled(key, m_settings->value(key));
}

void SettingsSyncController::beginEdit(const QString& key)
{
    m_editing.insert(key);
}

void SettingsSyncController::endEdit(const QString& key, bool changedValue)
{
    m_editing.remove(key);
    if (m_deferred.contains(key)) {
        const auto value = m_deferred.take(key);
        if (!changedValue && value.generation == keyGeneration(key)) {
            Async::runScoped(
                this, applyDeferred(key, value, m_generation.current()), [] {},
                [this](const std::exception_ptr&) { persistenceFailed(); }, "deferred settings sync");
        }
    }
    schedule(500);
}

QCoro::Task<void> SettingsSyncController::applyDeferred(QString key, Deferred value, Token token)
{
    if (!current(token) || value.generation != keyGeneration(key) || !keyEnabled(key, value.value)
        || !valueSupported(key, value.value))
        co_return;
    co_await m_settings->applyValues({ { key, value.value } }, ChangeOrigin::RemoteSync, serializedLedger());
}

QVariantMap SettingsSyncController::applications(const QVariantMap& candidates)
{
    QVariantMap apply;
    for (auto it = candidates.cbegin(); it != candidates.cend(); ++it) {
        if (m_conflicts.contains(it.key()) || !keyEnabled(it.key(), m_settings->value(it.key()))
            || !keyEnabled(it.key(), it.value()) || !valueSupported(it.key(), it.value()))
            continue;
        const auto intent = m_keys.value(it.key()).toMap().value(QStringLiteral("intent")).toMap();
        if (!intent.isEmpty() && intent.value(QStringLiteral("value")) != it.value())
            continue;
        if (m_editing.contains(it.key())) {
            m_deferred.insert(it.key(), { it.value(), keyGeneration(it.key()) });
            continue;
        }
        apply.insert(it.key(), it.value());
    }
    return apply;
}

QCoro::Task<void> SettingsSyncController::persistReplica(QVariantMap candidates, Token token)
{
    if (!current(token))
        co_return;
    co_await m_settings->applyValues(applications(candidates), ChangeOrigin::RemoteSync, serializedLedger());
}

QCoro::Task<void> SettingsSyncController::cycle(Token token)
{
    QPointer<SettingsSyncController> guard(this);
    if (deviceDocumentDeletionPending()) {
        try {
            co_await deleteDeviceDocument(token);
        } catch (const std::exception&) {
            if (!guard || !m_generation.isCurrent(token))
                co_return;
            m_problem = tr("Could not remove this device’s audio filter backup. Try again to remove it.");
        }
        if (!guard || !m_generation.isCurrent(token))
            co_return;
    }
    if (!m_enabled)
        co_return;
    co_await m_settings->recoverUnfinishedApplications();
    if (!guard || !current(token))
        co_return;
    QVariantMap restore;
    for (auto it = m_keys.begin(); it != m_keys.end(); ++it) {
        auto row = it.value().toMap();
        const auto value = row.take(QStringLiteral("ownerValue"));
        if (!value.isValid() || !keyEnabled(it.key(), value) || !valueSupported(it.key(), value))
            continue;
        restore.insert(it.key(), value);
        it.value() = row;
    }
    if (!restore.isEmpty()) {
        co_await m_settings->applyValues(restore, ChangeOrigin::RemoteSync, serializedLedger());
        if (!guard || !current(token))
            co_return;
    }
    if (m_registry->hasCapability(m_accountId, Preferences)) {
        try {
            co_await nativeCycle(token);
        } catch (const std::exception& error) {
            if (!guard || !current(token))
                co_return;
            const QString code = QString::fromUtf8(error.what());
            m_nativeOffline = offlineProblem(code);
            if (code == QStringLiteral("preferences_unavailable") || code == QStringLiteral("permission_denied")) {
                // A known absent/read-denied native channel is not a writer.
                // The storage path performs its own remote-first bootstrap.
                m_nativeKnown = true;
                m_nativeWritable.clear();
            }
            m_nativeProblem = tr("Provider preferences are unavailable. Try again.");
        }
        if (!guard || !current(token))
            co_return;
    } else {
        m_nativeKnown = true;
        m_nativeWritable.clear();
    }
    if (m_storageAvailable) {
        try {
            co_await storageCycle(token);
        } catch (const std::exception& error) {
            if (!guard || !current(token))
                co_return;
            m_storageOffline = offlineProblem(QString::fromUtf8(error.what()));
            m_storageProblem = tr("Spool-specific sync is unavailable. Try again.");
            co_return;
        }
        if (!guard || !current(token))
            co_return;
        try {
            co_await libraryCycle(token);
        } catch (const std::invalid_argument&) {
            if (guard && current(token))
                m_libraryProblem = tr("The audio chain library is too large for this account. Remove some chains.");
        } catch (const std::exception& error) {
            if (!guard || !current(token))
                co_return;
            const auto code = QString::fromUtf8(error.what());
            m_storageOffline = offlineProblem(code);
            if (code == QStringLiteral("unsupported_library"))
                m_libraryProblem = tr("Update Spool to read this account’s audio chains.");
            else if (code == QStringLiteral("malformed_library"))
                m_libraryProblem = tr("The account’s audio chains are damaged. They have not been overwritten.");
            else
                m_libraryProblem = m_storageOffline
                    ? tr("Spool-specific sync is unavailable. Try again.")
                    : tr("The audio chain library could not be synchronized. Try again.");
        }
    }
}

QCoro::Task<void> SettingsSyncController::nativeCycle(Token token)
{
    QPointer<SettingsSyncController> guard(this);
    QMap<QString, quint64> readGenerations;
    for (const auto& spec : settingSpecs())
        if (spec.nativePreference[0])
            readGenerations.insert(QString::fromLatin1(spec.key), keyGeneration(QString::fromLatin1(spec.key)));
    const auto response = co_await m_registry->callSource(m_accountId, QStringLiteral("preferencesRead"), {}, Scope);
    if (!guard || !current(token))
        co_return;
    m_nativeKnown = true;
    m_nativeWritable.clear();
    for (const auto& value : response.value(QStringLiteral("writable")).toList())
        m_nativeWritable.insert(value.toString());
    const auto observed = response.value(QStringLiteral("values")).toMap();
    QVariantMap candidates;
    for (const auto& spec : settingSpecs()) {
        if (!spec.nativePreference[0])
            continue;
        const auto key = QString::fromLatin1(spec.key);
        const auto field = QString::fromLatin1(spec.nativePreference);
        if (backend(key) != QStringLiteral("native") || !keyEnabled(key, m_settings->value(key)))
            continue;
        auto row = m_keys.value(key).toMap();
        if (row.value(QStringLiteral("backend")).toString() != QStringLiteral("native")) {
            row.insert(QStringLiteral("backend"), QStringLiteral("native"));
            row.insert(QStringLiteral("bootstrap"), true);
            m_replica.remove(key);
        }
        const bool bootstrap = row.value(QStringLiteral("bootstrap"), true).toBool();
        if (observed.contains(field) && needsChoice(key, row, { observed.value(field), {}, {} }))
            continue;
        if (observed.contains(field) && valueSupported(key, observed.value(field)))
            row.insert(QStringLiteral("nativeValue"), observed.value(field));
        else
            row.remove(QStringLiteral("nativeValue"));
        m_conflicts.remove(key);
        row.remove(QStringLiteral("sentNative"));
        row.insert(QStringLiteral("bootstrap"), false);
        m_keys.insert(key, row);
        auto intent = row.value(QStringLiteral("intent")).toMap();
        if (!intent.isEmpty()) {
            intent.insert(QStringLiteral("provisional"), false);
            intent.remove(QStringLiteral("entry"));
            row.insert(QStringLiteral("intent"), intent);
            m_keys.insert(key, row);
        } else if (observed.contains(field)) {
            if (readGenerations.value(key) == keyGeneration(key))
                candidates.insert(key, observed.value(field));
        } else if (bootstrap && valueSupported(key, m_settings->value(key))) {
            setIntent(key, m_settings->value(key), false);
        }
    }
    co_await persistReplica(candidates, token);
    if (!guard || !current(token))
        co_return;
    if (m_pendingLocalCommits || m_controlWrites) {
        m_requested = true;
        co_return;
    }

    QVariantMap writeValues;
    QMap<QString, quint64> captured;
    for (const auto& spec : settingSpecs()) {
        if (!spec.nativePreference[0])
            continue;
        const auto key = QString::fromLatin1(spec.key);
        if (backend(key) != QStringLiteral("native") || m_editing.contains(key) || m_conflicts.contains(key)
            || !keyEnabled(key, m_settings->value(key)))
            continue;
        const auto intent = m_keys.value(key).toMap().value(QStringLiteral("intent")).toMap();
        if (intent.isEmpty()) {
            if (observed.contains(QString::fromLatin1(spec.nativePreference))
                && valueSupported(key, observed.value(QString::fromLatin1(spec.nativePreference))))
                m_confirmed.insert(key);
            continue;
        }
        writeValues.insert(QString::fromLatin1(spec.nativePreference), intent.value(QStringLiteral("value")));
        captured.insert(key, keyGeneration(key));
    }
    if (writeValues.isEmpty())
        co_return;
    // The provider writes a patch, with no conditional revision. Reconsider a
    // changed snapshot on the next pass before sending any of these values.
    const auto latest = co_await m_registry->callSource(m_accountId, QStringLiteral("preferencesRead"), {}, Scope);
    if (!guard || !current(token))
        co_return;
    if (latest != response || m_pendingLocalCommits || m_controlWrites) {
        m_requested = true;
        co_return;
    }
    for (auto it = captured.cbegin(); it != captured.cend(); ++it) {
        if (keyGeneration(it.key()) != it.value() || m_editing.contains(it.key())) {
            m_requested = true;
            co_return;
        }
    }
    for (const auto& key : captured.keys()) {
        auto row = m_keys.value(key).toMap();
        row.insert(QStringLiteral("sentNative"),
            writeValues.value(QString::fromLatin1(findSettingSpec(key)->nativePreference)));
        m_keys.insert(key, row);
    }
    co_await m_registry->callSource(
        m_accountId, QStringLiteral("preferencesWrite"), { { QStringLiteral("values"), writeValues } }, Scope);
    if (!guard || !current(token))
        co_return;
    const auto readback = co_await m_registry->callSource(m_accountId, QStringLiteral("preferencesRead"), {}, Scope);
    if (!guard || !current(token))
        co_return;
    const auto actual = readback.value(QStringLiteral("values")).toMap();
    bool differed = false;
    QSet<QString> acknowledged;
    for (auto it = captured.cbegin(); it != captured.cend(); ++it) {
        const auto *spec = findSettingSpec(it.key());
        const auto field = QString::fromLatin1(spec->nativePreference);
        if (!actual.contains(field) || actual.value(field) != writeValues.value(field)) {
            differed = true;
            continue;
        }
        auto row = m_keys.value(it.key()).toMap();
        row.insert(QStringLiteral("nativeValue"), actual.value(field));
        row.remove(QStringLiteral("sentNative"));
        if (it.value() != keyGeneration(it.key())) {
            m_keys.insert(it.key(), row);
            continue;
        }
        row.remove(QStringLiteral("intent"));
        m_keys.insert(it.key(), row);
        acknowledged.insert(it.key());
    }
    // The exact generations are removed in the durable ledger before a green
    // state can appear. A commit during this await still has its own new intent.
    co_await persistReplica({}, token);
    if (!guard || !current(token))
        co_return;
    for (const auto& key : acknowledged)
        if (captured.value(key) == keyGeneration(key))
            m_confirmed.insert(key);
    if (differed)
        throw std::runtime_error("native_preference_readback_differed");
}

void SettingsSyncController::observeDocument(const Entries& observed)
{
    m_counter = Doc::maximumClock(observed, m_counter);
    for (const auto& spec : settingSpecs()) {
        const auto key = QString::fromLatin1(spec.key);
        if (backend(key) != QStringLiteral("spool") || !keyEnabled(key, m_settings->value(key)))
            continue;
        auto row = m_keys.value(key).toMap();
        if (row.value(QStringLiteral("backend")).toString() != QStringLiteral("spool")) {
            row.insert(QStringLiteral("backend"), QStringLiteral("spool"));
            row.remove(QStringLiteral("nativeValue"));
            row.insert(QStringLiteral("bootstrap"), true);
        }
        const bool bootstrap = row.value(QStringLiteral("bootstrap"), true).toBool();
        if (observed.contains(key)) {
            const auto entry = observed.value(key);
            // A weak store can replay any earlier document from this writer.
            const auto previous = m_replica.value(key);
            auto seen = row.value(QStringLiteral("seen")).toMap();
            const auto highest = seen.value(entry.nonce).toString();
            if (!previous.clock.isEmpty() && Doc::compareStamps(previous, entry) != 0 && !highest.isEmpty()
                && Doc::compareClocks(entry.clock, highest) <= 0)
                continue;
            if (needsChoice(key, row, entry))
                continue;
            seen.insert(entry.nonce, entry.clock);
            row.insert(QStringLiteral("seen"), seen);
            m_replica.insert(key, entry);
            row.remove(QStringLiteral("sent"));
        }
        m_conflicts.remove(key);
        row.insert(QStringLiteral("bootstrap"), false);
        m_keys.insert(key, row);
        const auto intent = row.value(QStringLiteral("intent")).toMap();
        if (!intent.isEmpty()) {
            // Stamp the chosen value above the account copy only after deciding.
            const auto stamp = intent.value(QStringLiteral("entry")).toMap();
            if (stamp.isEmpty()
                || (observed.contains(key) && Doc::compareStamps(mapEntry(stamp), observed.value(key)) <= 0))
                setIntent(key, intent.value(QStringLiteral("value")), false);
        } else if (bootstrap && !observed.contains(key) && !m_replica.contains(key)
            && valueSupported(key, m_settings->value(key))) {
            setIntent(key, m_settings->value(key), false);
        }
    }
}

SettingsSyncController::Entries SettingsSyncController::documentToWrite(const Entries& observed) const
{
    Entries result = observed;
    for (const auto& spec : settingSpecs()) {
        const auto key = QString::fromLatin1(spec.key);
        if (!retainDocumentKey(key) || backend(key) == QStringLiteral("native")) {
            result.remove(key);
            continue;
        }
        if (backend(key) != QStringLiteral("spool") || !keyEnabled(key, m_settings->value(key))
            || m_editing.contains(key) || m_conflicts.contains(key))
            continue;
        const auto intent = m_keys.value(key).toMap().value(QStringLiteral("intent")).toMap();
        const auto entry = intent.contains(QStringLiteral("entry"))
            ? mapEntry(intent.value(QStringLiteral("entry")).toMap())
            : m_replica.value(key);
        // A system font without explicit opt-in is carried only from this
        // latest server read; it must never be repaired from a retained copy.
        if (entry.clock.isEmpty() || !keyEnabled(key, entry.value))
            continue;
        result.insert(key, entry);
    }
    return result;
}

bool SettingsSyncController::libraryEnabled() const
{
    return m_enabled && backend(AudioFilterKey) == QStringLiteral("library")
        && keyEnabled(AudioFilterKey, m_settings->value(AudioFilterKey));
}

bool SettingsSyncController::deviceDocumentAllowed() const
{
    return m_enabled && audioFilterRecoveryEnabled() && keyEnabled(AudioFilterKey, m_settings->value(AudioFilterKey));
}

bool SettingsSyncController::deviceDocumentDeletionPending() const
{
    // A read failure alone cannot revoke consent. Explicit opt-outs still do.
    const bool revoked = !m_enabled || !audioFilterRecoveryEnabled()
        || !m_overrides.value(m_accountId).toMap().value(AudioFilterKey, true).toBool();
    return revoked && m_storageAvailable
        && m_audioFilterRecovery.value(m_accountId).toMap().contains(QStringLiteral("key"));
}

QCoro::Task<void> SettingsSyncController::deleteDeviceDocument(Token token)
{
    QPointer<SettingsSyncController> guard(this);
    const auto account = m_accountId;
    auto recovery = m_audioFilterRecovery.value(account).toMap();
    const auto key = recovery.value(QStringLiteral("key")).toString();
    if (key.isEmpty())
        co_return;
    co_await m_storage->remove(account, key);
    if (!guard || !m_generation.isCurrent(token))
        co_return;
    recovery = m_audioFilterRecovery.value(account).toMap();
    recovery.remove(QStringLiteral("key"));
    recovery.remove(QStringLiteral("salt"));
    if (recovery.value(QStringLiteral("enabled")).toBool())
        m_audioFilterRecovery.insert(account, recovery);
    else
        m_audioFilterRecovery.remove(account);
    m_library.device.clear();
    if (!m_enabled)
        m_refreshTimer.stop();
    co_await m_database->saveSettings(serializedControls(), controlChanges());
}

QCoro::Task<QString> SettingsSyncController::deviceDocumentKey(QString salt, Token token)
{
    QPointer<SettingsSyncController> guard(this);
    auto recovery = m_audioFilterRecovery.value(m_accountId).toMap();
    if (recovery.value(QStringLiteral("salt")).toString() == salt && recovery.contains(QStringLiteral("outputSecret")))
        co_return recovery.value(QStringLiteral("key")).toString();
    if (recovery.contains(QStringLiteral("key"))) {
        // A new salt means the account library was replaced: the old key is orphaned.
        co_await deleteDeviceDocument(token);
        if (!guard || !current(token) || !deviceDocumentAllowed())
            co_return {};
        recovery = m_audioFilterRecovery.value(m_accountId).toMap();
    }
    QByteArray scope;
    for (const auto& account : m_registry->accountList()) {
        if (account.id == m_accountId) {
            scope = QJsonDocument(QJsonArray { account.module, account.key }).toJson(QJsonDocument::Compact);
            break;
        }
    }
    const auto bytes = QByteArray::fromHex(salt.toLatin1());
    const auto deviceId = m_testDeviceId;
    const auto readKey = [bytes, scope, deviceId] {
        return deviceId ? QStringList { DeviceIdentity::audioDeviceDocumentKey(*deviceId, bytes, scope),
            DeviceIdentity::audioOutputSecret(*deviceId, bytes, scope) }
                        : QStringList { DeviceIdentity::readAudioDeviceDocumentKey(bytes, scope),
                              DeviceIdentity::readAudioOutputSecret(bytes, scope) };
    };
    const auto keys = co_await Async::deferred(Async::background(readKey));
    const auto key = keys.value(0);
    if (!guard || !current(token) || !deviceDocumentAllowed() || key.isEmpty() || keys.value(1).isEmpty())
        co_return {};
    recovery.insert(QStringLiteral("salt"), salt);
    recovery.insert(QStringLiteral("key"), key);
    recovery.insert(QStringLiteral("outputSecret"), keys.value(1));
    m_audioFilterRecovery.insert(m_accountId, recovery);
    // Keep the key locally before sending it so revocation can remove
    // the document even after an interrupted write or a restart.
    try {
        co_await m_database->saveSettings(serializedControls(), controlChanges());
    } catch (const std::exception&) {
        if (guard && current(token))
            persistenceFailed();
        co_return {};
    }
    if (!guard || !current(token))
        co_return {};
    co_return key;
}

void SettingsSyncController::publishComposition(const AudioLibrarySync::Composition& composition)
{
    QString error;
    const auto profile = AudioFilters::decodeProfile(composition.profile, error);
    QHash<QString, QString> notes;
    QStringList lines;
    for (const auto& note : composition.disabled) {
        notes.insert(SettingsController::audioFilterNoteKey(note.output, note.id), note.reason);
        const auto *filter = profile ? profile->find(note.id) : nullptr;
        const auto name = filter ? filter->name : note.id;
        lines.append(note.output.isEmpty()
                ? tr("%1 turned off: %2.").arg(name, note.reason)
                : tr("%1 turned off on %2: %3.")
                      .arg(name, profile->outputs.value(note.output).description, note.reason));
    }
    if (!composition.leftOutNames.isEmpty())
        lines.append(
            tr("Left out to fit Spool’s limits: %1.").arg(composition.leftOutNames.join(QStringLiteral(", "))));
    m_settings->setAudioFilterSyncNotes(notes);
    m_libraryNotice = lines.join(QLatin1Char(' '));
}

SettingsSyncController::DocumentTarget SettingsSyncController::documentTarget()
{
    return { this, m_storage.get(), m_accountId, m_storageMaximum, m_storageConditional };
}

QCoro::Task<SettingsSyncController::StoredDocument> SettingsSyncController::readDocument(
    DocumentTarget target, QString key)
{
    const auto data = co_await target.storage->read(target.account, key);
    if (!target.owner)
        throw std::runtime_error("cancelled");
    if (!data)
        co_return StoredDocument {};
    const auto document = Doc::decode(data->payload, {}, target.maximum);
    if (document.status == Doc::DecodeStatus::UnsupportedFormat)
        throw std::runtime_error("unsupported_library");
    if (document.status != Doc::DecodeStatus::Valid)
        throw std::runtime_error("malformed_library");
    co_return StoredDocument { true, data->revision, document.entries };
}

QCoro::Task<SettingsSyncController::StoredDocument> SettingsSyncController::writeDocument(
    DocumentTarget target, QString key, StoredDocument observed, Entries desired)
{
    std::optional<QString> revision;
    if (target.conditional)
        revision = observed.found ? observed.revision : QString();
    try {
        co_await target.storage->write(target.account, key, Doc::encode(desired, {}, target.maximum), revision);
    } catch (const std::invalid_argument&) {
        throw;
    } catch (const std::exception& error) {
        if (!target.conditional || !QString::fromUtf8(error.what()).contains(QStringLiteral("conflict")))
            throw;
    }
    if (!target.owner)
        throw std::runtime_error("cancelled");
    co_return co_await readDocument(target, key);
}

QCoro::Task<void> SettingsSyncController::libraryCycle(Token token)
{
    namespace Library = AudioLibrarySync;
    QPointer<SettingsSyncController> guard(this);
    if (!libraryEnabled() || m_storageDocuments < 2) {
        m_libraryConfirmed = false;
        co_return;
    }
    if (m_pendingLocalCommits || m_controlWrites) {
        m_requested = true;
        co_return;
    }
    const auto target = documentTarget();
    const auto generation = keyGeneration(AudioFilterKey);
    const auto local = Library::normalized(m_settings->value(AudioFilterKey).toString());
    if (local.isEmpty())
        throw std::runtime_error("invalid_local_profile");
    const bool saved = m_settings->hasSavedAudioFilterProfile();
    const auto parts = Library::split(local);
    const auto outputs = m_settings->audioFilterOutputs();
    QString error;
    const auto composeLibrary
        = [&](const Entries& library) { return Library::compose(library, std::nullopt, local, {}, outputs, error); };
    const auto hasLibrary = [](const Entries& entries) {
        for (auto it = entries.cbegin(); it != entries.cend(); ++it)
            if (it.key() != QLatin1String(Library::SaltKey) && it.key() != QLatin1String(Library::EpochKey)
                && !it->value.isNull())
                return true;
        return false;
    };
    const auto same = [&target](const Entries& left, const Entries& right) {
        return Doc::encode(left, {}, target.maximum) == Doc::encode(right, {}, target.maximum);
    };

    const QString libraryKey = QLatin1String(Library::LibraryDocument);
    auto stored = co_await readDocument(target, libraryKey);
    if (!guard || !current(token))
        co_return;
    m_counter = Doc::maximumClock(stored.entries, m_counter);

    // A replica from before a prune cannot be merged: what it still holds may
    // be a deletion pruned since. Such a device takes the account's library.
    const bool resync = m_library.linked && Library::epoch(m_library.replica) != Library::epoch(stored.entries);
    const bool linked = m_library.linked && !resync;
    auto replica = linked ? m_library.replica : stored.entries;
    QString choice;
    if (!linked) {
        const auto remote = composeLibrary(stored.entries);
        if (resync || !saved)
            choice = QStringLiteral("account");
        else if (!hasLibrary(stored.entries))
            choice = QStringLiteral("device");
        else if (remote && Library::sameLibrary(remote->profile, local))
            choice = QStringLiteral("account");
        else if (!m_libraryChoice.isEmpty())
            choice = m_libraryChoice;
        else {
            const auto localIds = Library::chainIds(local);
            const auto remoteIds = remote ? Library::chainIds(remote->profile) : QStringList {};
            const auto missing = [](const QStringList& from, const QStringList& in) {
                return static_cast<int>(
                    std::count_if(from.cbegin(), from.cend(), [&in](const QString& id) { return !in.contains(id); }));
            };
            m_libraryChoiceCounts = { { QStringLiteral("account"), missing(localIds, remoteIds) },
                { QStringLiteral("device"), missing(remoteIds, localIds) } };
            m_libraryChoicePending = true;
            co_return;
        }
    }
    if (saved && (resync || choice != QStringLiteral("account"))) {
        // Diff against what this device last composed from the replica,
        // never against nothing: a part it could not compose is not deleted.
        // A resync diffs against the replica from before the prune, so edits
        // made while away are stamped onto the account's library.
        const auto& previous = resync ? m_library.replica : replica;
        const auto composed = composeLibrary(previous);
        const auto known = composed ? Library::split(composed->profile).library : parts.library;
        const auto upload = Library::uploadable(parts.library, known, previous, known);
        const auto base = Library::uploadable(known, known, previous, known);
        auto stamped = Library::changes(upload, base, m_counter);
        // Merging adds what the account lacks; the account's stamped parts win.
        if (!linked && choice == QStringLiteral("merge"))
            stamped.removeIf(
                [&base](Entries::iterator entry) { return entry->value.isNull() || base.contains(entry.key()); });
        replica = Doc::merge(replica, stamped);
    }
    replica = Doc::merge(replica, stored.entries);
    if (!linked && choice == QStringLiteral("merge")) {
        // A merge never writes a union no device could compose whole.
        const auto whole = composeLibrary(replica);
        if (!whole || whole->leftOut > 0) {
            m_libraryChoice.clear();
            m_libraryChoicePending = true;
            m_libraryChoiceProblem = tr("Together the account and this device have more chains than Spool keeps "
                                        "(64). Use one of them, or remove some chains first.");
            co_return;
        }
    }
    const bool deviceSync = deviceDocumentAllowed() && m_storageDocuments >= 3;
    if (deviceSync && librarySalt(replica).isEmpty()) {
        const auto salt = Doc::makeEntry(Doc::randomNonce(), m_counter);
        m_counter = salt.clock;
        replica.insert(QLatin1String(Library::SaltKey), salt);
    }
    replica = Library::pruned(replica, m_counter);
    for (int attempt = 0; attempt != 2 && !same(replica, stored.entries); ++attempt) {
        stored = co_await writeDocument(target, libraryKey, stored, replica);
        if (!guard || !current(token))
            co_return;
        replica = Library::pruned(Doc::merge(replica, stored.entries), m_counter);
    }
    const bool converged = same(replica, stored.entries);

    // The replica only advances together with the local profile it composes,
    // so an application deferred by an edit is never mistaken for a local edit.
    if (m_pendingLocalCommits || m_controlWrites || m_editing.contains(AudioFilterKey)
        || keyGeneration(AudioFilterKey) != generation
        || Library::normalized(m_settings->value(AudioFilterKey).toString()) != local)
        co_return;
    // The library applies first; this device's output stacks follow, best effort.
    const auto composed = composeLibrary(replica);
    if (!composed)
        throw std::runtime_error("invalid_library_composition");
    // The device document has no epoch: a resync keeps it.
    const bool known = linked || resync;
    m_library = { true, replica, known ? m_library.device : Entries {} };
    m_libraryChoice.clear();
    m_libraryChoicePending = false;
    m_libraryChoiceCounts.clear();
    m_libraryChoiceProblem.clear();
    // An account without chains never empties a device that has not saved any.
    publishComposition(*composed);
    if (composed->profile != local && (saved || hasLibrary(replica)))
        co_await m_settings->applyValues(
            { { AudioFilterKey, composed->profile } }, ChangeOrigin::RemoteSync, serializedLedger());
    else
        co_await saveWithLedger(serializedLedger());
    if (!guard || !current(token))
        co_return;
    m_libraryConfirmed = converged;

    if (deviceSync) {
        try {
            co_await deviceCycle(token, replica, !known, resync ? QString() : choice);
            if (guard)
                m_deviceDocumentProblem.clear();
        } catch (const std::exception& failure) {
            if (!guard || !current(token))
                co_return;
            const auto code = QString::fromUtf8(failure.what());
            m_deviceDocumentProblem = code.contains(QStringLiteral("full")) || code.contains(QStringLiteral("limit"))
                    || code.contains(QStringLiteral("quota"))
                ? tr("This account has no room for another device’s output chains (it keeps %n documents). "
                     "They stay on this device.",
                      nullptr, static_cast<int>(m_storageDocuments))
                : tr("This device’s output chains could not be synced. They stay on this device.");
        }
    } else {
        m_deviceDocumentProblem.clear();
    }
    if (!converged)
        throw std::runtime_error("library_readback_differed");
}

QCoro::Task<void> SettingsSyncController::deviceCycle(Token token, Entries replica, bool firstContact, QString choice)
{
    namespace Library = AudioLibrarySync;
    QPointer<SettingsSyncController> guard(this);
    const auto key = co_await deviceDocumentKey(librarySalt(replica), token);
    if (!guard || !current(token) || key.isEmpty())
        co_return;
    // Output names are keyed with device-local material, not the account salt.
    const auto salt = m_audioFilterRecovery.value(m_accountId).toMap().value(QStringLiteral("outputSecret")).toString();
    const auto target = documentTarget();
    const auto generation = keyGeneration(AudioFilterKey);
    const auto local = Library::normalized(m_settings->value(AudioFilterKey).toString());
    const auto outputs = m_settings->audioFilterOutputs();
    QString error;
    const auto composeWith = [&](const std::optional<Entries>& device) {
        return Library::compose(replica, device, local, salt, outputs, error);
    };
    const auto same = [&target](const Entries& left, const Entries& right) {
        return Doc::encode(left, {}, target.maximum) == Doc::encode(right, {}, target.maximum);
    };

    auto stored = co_await readDocument(target, key);
    if (!guard || !current(token))
        co_return;
    m_counter = Doc::maximumClock(stored.entries, m_counter);
    auto device = firstContact ? Entries {} : m_library.device;
    if (m_settings->hasSavedAudioFilterProfile() && choice != QStringLiteral("account")) {
        const auto composed = composeWith(device);
        const auto composedParts = composed ? Library::split(composed->profile, salt) : Library::split(local, salt);
        const auto parts = Library::split(local, salt);
        const auto upload = Library::uploadable(parts.device, composedParts.device, device, composedParts.library);
        const auto base
            = Library::uploadable(composedParts.device, composedParts.device, device, composedParts.library);
        auto stamped = Library::changes(upload, base, m_counter);
        if (firstContact && choice == QStringLiteral("merge"))
            stamped.removeIf(
                [&base](Entries::iterator entry) { return entry->value.isNull() || base.contains(entry.key()); });
        device = Doc::merge(device, stamped);
    }
    device = Library::withoutRawOutputs(Library::prunedOldest(Doc::merge(device, stored.entries)));
    for (int attempt = 0; attempt != 2 && !same(device, stored.entries); ++attempt) {
        stored = co_await writeDocument(target, key, stored, device);
        if (!guard || !current(token))
            co_return;
        device = Library::withoutRawOutputs(Library::prunedOldest(Doc::merge(device, stored.entries)));
    }
    if (!same(device, stored.entries))
        throw std::runtime_error("device_readback_differed");

    if (m_pendingLocalCommits || m_controlWrites || m_editing.contains(AudioFilterKey)
        || keyGeneration(AudioFilterKey) != generation
        || Library::normalized(m_settings->value(AudioFilterKey).toString()) != local)
        co_return;
    const auto composed = composeWith(device);
    if (!composed)
        throw std::runtime_error("invalid_device_composition");
    m_library.device = device;
    publishComposition(*composed);
    if (composed->profile != local)
        co_await m_settings->applyValues(
            { { AudioFilterKey, composed->profile } }, ChangeOrigin::RemoteSync, serializedLedger());
    else
        co_await saveWithLedger(serializedLedger());
}

QCoro::Task<void> SettingsSyncController::storageCycle(Token token)
{
    QPointer<SettingsSyncController> guard(this);
    const auto info = co_await m_storage->limits(m_accountId);
    if (!guard || !current(token))
        co_return;
    const auto maximum = std::min(Doc::MaximumBytes, info.maximumBytes);
    if (maximum <= 0)
        throw std::runtime_error("invalid_storage_limit");
    const bool conditional = info.conditionalWrites;
    m_storageMaximum = maximum;
    m_storageConditional = conditional;
    m_storageDocuments = info.maximumDocuments;
    auto response = co_await m_storage->read(m_accountId, DocumentId);
    if (!guard || !current(token))
        co_return;
    const auto decode = [maximum](const std::optional<SettingsStorage::Document>& data) {
        if (!data)
            return Entries {};
        const auto document = Doc::decode(data->payload, retainDocumentKey, maximum);
        if (document.status == Doc::DecodeStatus::UnsupportedFormat)
            throw std::runtime_error("Update Spool to read this settings document.");
        if (document.status != Doc::DecodeStatus::Valid)
            throw std::runtime_error("Malformed settings document; it has not been overwritten.");
        return document.entries;
    };
    auto observed = decode(response);
    bool accountAgrees = false;
    for (int attempt = 0; attempt != 2; ++attempt) {
        observeDocument(observed);
        QVariantMap candidates;
        for (auto it = m_replica.cbegin(); it != m_replica.cend(); ++it)
            candidates.insert(it.key(), it->value);
        co_await persistReplica(candidates, token);
        if (!guard || !current(token))
            co_return;
        if (m_pendingLocalCommits || m_controlWrites) {
            m_requested = true;
            co_return;
        }
        // Saving the local replica may take long enough for another device
        // to finish syncing. Merge again without yielding before replacement.
        if (Doc::encode(documentToWrite(observed), retainDocumentKey, maximum)
            != Doc::encode(observed, retainDocumentKey, maximum)) {
            response = co_await m_storage->read(m_accountId, DocumentId);
            if (!guard || !current(token))
                co_return;
            if (m_pendingLocalCommits || m_controlWrites) {
                m_requested = true;
                co_return;
            }
            observed = decode(response);
            observeDocument(observed);
        }
        const auto desired = documentToWrite(observed);
        const auto encoded = Doc::encode(desired, retainDocumentKey, maximum);
        const bool needsWrite = encoded != Doc::encode(observed, retainDocumentKey, maximum);
        QMap<QString, quint64> captured;
        for (auto it = desired.cbegin(); it != desired.cend(); ++it)
            if (backend(it.key()) == QStringLiteral("spool") && keyEnabled(it.key(), m_settings->value(it.key()))
                && !m_editing.contains(it.key()) && !m_conflicts.contains(it.key()))
                captured.insert(it.key(), keyGeneration(it.key()));
        bool conflict = false;
        if (needsWrite) {
            std::optional<QString> revision;
            if (conditional) {
                if (response && response->revision.isEmpty())
                    throw std::runtime_error("missing_storage_revision");
                revision = response ? response->revision : QString();
            }
            // A pause can cancel the reply after the account accepted the
            // write. Keep the sent stamp across later edits and the pause.
            for (auto it = captured.cbegin(); it != captured.cend(); ++it) {
                auto row = m_keys.value(it.key()).toMap();
                const auto sent = row.value(QStringLiteral("intent")).toMap().value(QStringLiteral("entry"));
                if (sent.isValid() && sent.toMap() == entryMap(desired.value(it.key()))) {
                    row.insert(QStringLiteral("sent"), sent);
                    m_keys.insert(it.key(), row);
                }
            }
            try {
                co_await m_storage->write(m_accountId, DocumentId, encoded, revision);
            } catch (const std::exception& error) {
                if (!conditional || !QString::fromUtf8(error.what()).contains(QStringLiteral("conflict")))
                    throw;
                conflict = true;
            }
            if (!guard || !current(token))
                co_return;
            response = co_await m_storage->read(m_accountId, DocumentId);
            if (!guard || !current(token))
                co_return;
            observed = decode(response);
        }
        // Always merge the readback before acknowledging. A lower or missing
        // weak-store readback is not permission to forget the local maximum.
        observeDocument(observed);
        QSet<QString> acknowledged;
        for (auto it = captured.cbegin(); it != captured.cend(); ++it) {
            const auto entry = desired.constFind(it.key());
            const auto actual = observed.constFind(it.key());
            if (conflict || entry == desired.cend() || actual == observed.cend()
                || Doc::compareStamps(*entry, *actual) != 0 || entry->value != actual->value
                || it.value() != keyGeneration(it.key()))
                continue;
            auto row = m_keys.value(it.key()).toMap();
            const auto intent = row.value(QStringLiteral("intent")).toMap();
            if (!intent.isEmpty()
                && (intent.value(QStringLiteral("value")) != entry->value || !intent.contains(QStringLiteral("entry"))
                    || Doc::compareStamps(mapEntry(intent.value(QStringLiteral("entry")).toMap()), *entry) != 0))
                continue;
            row.remove(QStringLiteral("intent"));
            row.remove(QStringLiteral("sent"));
            m_keys.insert(it.key(), row);
            if (keyEnabled(it.key(), actual->value) && valueSupported(it.key(), actual->value))
                acknowledged.insert(it.key());
        }
        QVariantMap readbackCandidates;
        for (auto it = m_replica.cbegin(); it != m_replica.cend(); ++it)
            readbackCandidates.insert(it.key(), it->value);
        co_await persistReplica(readbackCandidates, token);
        if (!guard || !current(token))
            co_return;
        for (const auto& key : acknowledged)
            if (captured.value(key) == keyGeneration(key))
                m_confirmed.insert(key);
        const auto stored = Doc::encode(observed, retainDocumentKey, maximum);
        if (!conflict && Doc::encode(documentToWrite(observed), retainDocumentKey, maximum) == stored)
            co_return;
        accountAgrees = !conflict && stored == encoded;
        if (m_pendingLocalCommits) {
            m_requested = true;
            co_return;
        }
    }
    // The account keeps what it is sent, so what is left was changed here
    // meanwhile. The round that change asked for sends it.
    if (accountAgrees && m_requested)
        co_return;
    throw std::runtime_error("Settings changed concurrently. Pending changes are retained; try again to converge.");
}

} // namespace Spool
