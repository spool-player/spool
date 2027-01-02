#pragma once

#include "../common/RequestGeneration.h"
#include "../common/SavedChanges.h"
#include "../media/MediaTypes.h"
#include "../platform/MpvConfigPolicy.h"
#include "../player/AudioFilters.h"

#include <QCoroTask>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

namespace Spool {

enum class ChangeOrigin { User, RemoteSync, Initialization, Automatic, Preview };
class DatabaseManager;
class ArtworkService;
class PlayerController;
class LocalizationManager;
class InputLatencyMonitor;
class SettingsSyncController;
class FilterCatalog;
struct SettingSpec;

class SettingsController final : public QObject {
    Q_OBJECT
    // Everything the settings pages read and write goes through the generic
    // schema API below (values, setValue, settingsSchema). The named properties
    // here exist only for the handful of places that need one setting directly:
    // the player overlay, the shell zoom shortcut and the Metrics singleton.
    Q_PROPERTY(bool nightModeEnabled READ nightModeEnabled WRITE setNightModeEnabled NOTIFY audioFiltersChanged)
    Q_PROPERTY(bool nightModeAvailable READ nightModeAvailable NOTIFY audioFiltersChanged)
    Q_PROPERTY(QVariantList audioFilters READ audioFilters NOTIFY audioFiltersChanged)
    Q_PROPERTY(QVariantMap audioFilterOutputs READ audioFilterOutputs NOTIFY audioFiltersChanged)
    Q_PROPERTY(QString currentAudioFilterOutput READ currentAudioFilterOutput NOTIFY audioFiltersChanged)
    Q_PROPERTY(QStringList activeAudioFilterNames READ activeAudioFilterNames NOTIFY audioFiltersChanged)
    Q_PROPERTY(bool audioFilterClipboardAvailable READ audioFilterClipboardAvailable CONSTANT)
    Q_PROPERTY(QVariantList audioFilterCatalog READ audioFilterCatalog NOTIFY audioFilterCatalogChanged)
    Q_PROPERTY(bool audioFilterCatalogLoading READ audioFilterCatalogLoading NOTIFY audioFilterCatalogChanged)
    Q_PROPERTY(QString audioFilterCatalogError READ audioFilterCatalogError NOTIFY audioFilterCatalogChanged)
    // The catalog chain being tried on the current output, never saved.
    Q_PROPERTY(QString audioFilterTrial READ audioFilterTrial NOTIFY audioFiltersChanged)
    Q_PROPERTY(int audioDelayMs READ audioDelayMs WRITE setAudioDelayMs NOTIFY audioDelayChanged)
    Q_PROPERTY(int displayLatencyMs READ displayLatencyMs NOTIFY audioOutputDeviceChanged)
    Q_PROPERTY(QString audioDelayTargetLabel READ audioDelayTargetLabel NOTIFY audioOutputDeviceChanged)
    Q_PROPERTY(int uiScalePercent READ uiScalePercent WRITE setUiScalePercent NOTIFY appearanceChanged)
    Q_PROPERTY(QStringList subtitleLanguageOptions READ subtitleLanguageOptions NOTIFY subtitleSettingsChanged)
    Q_PROPERTY(int subtitleLanguageIndex READ subtitleLanguageIndex WRITE setSubtitleLanguageIndex NOTIFY
            subtitleSettingsChanged)
    Q_PROPERTY(int audioLanguageIndex READ audioLanguageIndex WRITE setAudioLanguageIndex NOTIFY settingsValuesChanged)
    Q_PROPERTY(QString redButtonAction MEMBER m_redButtonAction NOTIFY buttonRemapChanged)
    Q_PROPERTY(QString greenButtonAction MEMBER m_greenButtonAction NOTIFY buttonRemapChanged)
    Q_PROPERTY(QString yellowButtonAction MEMBER m_yellowButtonAction NOTIFY buttonRemapChanged)
    Q_PROPERTY(QString blueButtonAction MEMBER m_blueButtonAction NOTIFY buttonRemapChanged)
    Q_PROPERTY(QStringList systemSubtitleFonts READ systemSubtitleFonts CONSTANT)
    Q_PROPERTY(QString subtitleAppearancePreset READ subtitleAppearancePreset NOTIFY subtitleSettingsChanged)
    Q_PROPERTY(QVariantMap subtitlePreview READ subtitlePreview NOTIFY subtitlePreviewChanged)
    Q_PROPERTY(QVariantList settingsSchema READ settingsSchema NOTIFY settingsSchemaChanged)
    Q_PROPERTY(QVariantMap values READ values NOTIFY settingsValuesChanged)
    Q_PROPERTY(QVariantMap serverOverrides READ serverOverrides NOTIFY serverOverridesChanged)
    Q_PROPERTY(
        bool playerControlTooltipsEnabled READ playerControlTooltipsEnabled NOTIFY playerControlTooltipsEnabledChanged)
    Q_PROPERTY(bool remoteControlTargetEnabled READ remoteControlTargetEnabled NOTIFY remoteControlSettingsChanged)

public:
    // Emitted whenever the stored value is applied, including the first time
    // settings load. Whoever can actually install an update connects to it;
    // this class deliberately knows nothing about platform updaters.
    Q_SIGNAL void automaticUpdatesChanged(bool enabled);
    Q_SIGNAL void settingsSchemaChanged();

    // Drops the picture-quality setting one rung and reports the name it
    // landed on, or an empty string if it was already at the bottom or the
    // viewer has asked to be left alone. Persisted like any other change, so
    // the next playback starts where this one ended up.
    QString stepDownRenderQuality();

    SettingsController(
        DatabaseManager *database, PlayerController *player, ArtworkService *artwork, QObject *parent = nullptr);

    int uiScalePercent() const
    {
        return m_uiScalePercent;
    }
    int audioDelayMs() const
    {
        return m_audioDelayMs;
    }
    int displayLatencyMs() const
    {
        return m_displayLatencyMs;
    }
    QString audioDelayTargetLabel() const;
    int subtitleLanguageIndex() const;

    int audioLanguageIndex() const;
    Q_INVOKABLE void setAudioLanguageIndex(int index);
    QStringList subtitleLanguageOptions() const;
    QStringList systemSubtitleFonts() const;
    QString subtitleAppearancePreset() const;
    QVariantMap subtitlePreview() const;
    QVariantList settingsSchema() const;
    // The active provider's capabilities decide which rows exist (the
    // account rows need auth). Set before QML first reads the schema; the
    // schema is built once, on that first read.
    QVariantMap values() const;
    Q_INVOKABLE QVariant value(const QString& key) const;
    QVariantMap serverOverrides() const
    {
        return m_serverOverrides;
    }
    Q_INVOKABLE QVariant effectiveValue(const QString& key, const QString& accountId = {}) const;
    Q_INVOKABLE bool hasServerOverride(const QString& key, const QString& accountId) const;
    Q_INVOKABLE void setServerValue(const QString& key, const QVariant& value, const QString& accountId);
    Q_INVOKABLE void resetServerValue(const QString& key, const QString& accountId);
    Q_INVOKABLE QString serverPlaybackSummary(const QString& accountId) const;
    void preparePlayback(const QString& accountId);
    bool playerControlTooltipsEnabled() const
    {
        return m_playerControlTooltipSessions < 3;
    }
    bool remoteControlTargetEnabled() const
    {
        return m_remoteControlTargetEnabled;
    }

    static QStringList localSettingKeys();
    void applyLocalValues(const QVariantMap& storedValues);

    void attachLocalization(LocalizationManager *localization);
    void attachInputLatency(InputLatencyMonitor *monitor);
    void attachSync(SettingsSyncController *sync);
    QCoro::Task<void> applyValues(
        QVariantMap values, ChangeOrigin origin, QVariantMap additionalSerializedSettings = {});
    bool settingReadable(const QString& key) const
    {
        return !m_localReadFailed && !m_unreadableSettings.contains(key);
    }
    bool supportsSyncValue(const QString& key, const QVariant& value) const;
    QCoro::Task<void> recoverUnfinishedApplications();
    QCoro::Task<void> retryPendingPersistence();
    QCoro::Task<void> applyDeferredTrackDefaults();
    void cancelRemoteApplications(const QString& key = {}, bool discardSyncLedger = true);
    QCoro::Task<void> loadLocalAsync();
    void flushLevels();
    Q_INVOKABLE void setValue(const QString& key, const QVariant& value);
    Q_INVOKABLE void previewValue(const QString& key, const QVariant& value);
    Q_INVOKABLE void clearSubtitlePreview();
    Q_INVOKABLE void completePlayerControlTooltipSession();
    bool nightModeEnabled() const;
    bool nightModeAvailable() const;
    QVariantList audioFilters() const;
    QVariantMap audioFilterOutputs() const;
    QString currentAudioFilterOutput() const;
    QStringList activeAudioFilterNames() const;
    bool hasSavedAudioFilterProfile() const
    {
        return m_hasSavedAudioFilterProfile;
    }
    Q_INVOKABLE void setNightModeEnabled(bool enabled);
    Q_INVOKABLE QString saveAudioFilter(const QString& id, const QVariantMap& definition);
    Q_INVOKABLE QVariantList audioFilterStack(const QString& output) const;
    Q_INVOKABLE bool hasAudioFilterStack(const QString& output) const;
    Q_INVOKABLE QString setAudioFilterStack(const QString& output, bool enabled);
    Q_INVOKABLE QString setAudioFilterEnabled(const QString& id, bool enabled, const QString& output = {});
    Q_INVOKABLE QString setAudioFilterStarred(const QString& id, bool starred);
    Q_INVOKABLE QString moveAudioFilter(const QString& id, int direction, const QString& output = {});
    Q_INVOKABLE QString removeAudioFilterFromStack(const QString& id, const QString& output);
    Q_INVOKABLE QStringList audioFilterSteps(const QString& chain) const;
    Q_INVOKABLE QString removeAudioFilter(const QString& id);
    Q_INVOKABLE QVariantMap previewAudioFilterCode(const QString& text) const;
    Q_INVOKABLE QVariantMap previewAudioFilterFile(const QUrl& url) const;
    Q_INVOKABLE QString exportAudioFilterFile(const QString& id, const QUrl& url) const;
    Q_INVOKABLE QString audioFilterShareCode(const QString& id) const;
    bool audioFilterClipboardAvailable() const;
    Q_INVOKABLE bool copyAudioFilterCode(const QString& id, bool asLink) const;
    Q_INVOKABLE void browseAudioFilterCatalog();
    // Each entry also says whether the library holds it: "", "installed" or "differs".
    QVariantList audioFilterCatalog() const;
    Q_INVOKABLE QString addAudioFilterFromCatalog(const QString& slug);
    // Plays a catalog chain at the end of the current output's stack until
    // the trial ends. Nothing is saved or synced. A trial that would take the
    // stack past its budget does not start; one that comes to (after an
    // output switch or an edit) ends, and so does any trial when playback
    // stops, the file changes or the player rejects the graph.
    Q_INVOKABLE QString tryAudioFilterFromCatalog(const QString& slug);
    Q_INVOKABLE void endAudioFilterTrial();
    QString audioFilterTrial() const
    {
        return m_audioFilterTrial ? m_audioFilterTrialSlug : QString();
    }
    // Checks a library chain for the public catalog and returns the file,
    // the submission link and a QR code for it, or an error.
    Q_INVOKABLE QVariantMap prepareAudioFilterSubmission(
        const QString& id, const QString& use, const QString& author) const;
    bool audioFilterCatalogLoading() const
    {
        return m_audioFilterCatalogLoading;
    }
    QString audioFilterCatalogError() const
    {
        return m_audioFilterCatalogError;
    }
    Q_INVOKABLE void setAudioDelayMs(int delayMs);
    Q_INVOKABLE void setUiScalePercent(int percent);
    Q_INVOKABLE void resetUiScale();
    Q_INVOKABLE void setSubtitleLanguageIndex(int index);

    Q_INVOKABLE void resetSubtitleAppearance();
    Q_INVOKABLE void applySubtitleAppearancePreset(const QString& preset);
    Q_INVOKABLE void restoreSubtitleAppearance(QVariantMap values);
    QString mpvConfigMode() const
    {
        return m_mpvConfigMode;
    }
    QString mpvConfigDirectory() const
    {
        return m_mpvConfigDirectory;
    }
    void updateAudioOutputRoute(const QString& output, int displayLatencyMs, int outputLatencyMs);

    // Why sync turned off stack rows here, keyed by output ("" for the
    // default stack) and chain ID. A row shows its reason while it stays off.
    void setAudioFilterSyncNotes(const QHash<QString, QString>& notes);
    static QString audioFilterNoteKey(const QString& output, const QString& id)
    {
        return output + u'\n' + id;
    }
signals:
    // Pushes toward the media source.
    void playbackPreferencesChanged(
        qint64 manualMaxStreamingBitrate, bool unlimitedLocalNetwork, bool preferRemux, int maxStreamingHeight);
    // Pulls from it.

    void audioFiltersChanged();
    void audioFilterCatalogChanged();
    // Why a trial ended without being asked to; empty when it was asked to.
    void audioFilterTrialEnded(const QString& reason);
    void audioDelayChanged();
    void audioOutputDeviceChanged();
    void subtitleSettingsChanged();
    void subtitlePreviewChanged();
    void buttonRemapChanged();
    void appearanceChanged();
    void settingChanged(const QString& key);
    void settingsValuesChanged();
    void serverOverridesChanged();
    void userValuesCommitted(QVariantMap values);
    void userValuesCommitFailed();
    void settingsPersistenceFailed(QString message);
    void playerControlTooltipsEnabledChanged();
    void remoteControlSettingsChanged();
    void errorOccurred(const QString& message);

private:
    AudioFilters::Stack& editableAudioFilterStack(AudioFilters::Profile& profile, const QString& output) const;
    void refreshAudioFilterChain();
    AudioFilters::Profile effectiveAudioFilters() const;
    std::optional<AudioFilters::Profile> trialProfile() const;
    void endAudioFilterTrial(const QString& reason);
    std::optional<AudioFilters::Filter> catalogFilter(const QString& slug, QString& error) const;
    QString commitAudioFilters(const AudioFilters::Profile& filters);
    void persistServerOverrides();
    void submitValues(QVariantMap values, ChangeOrigin origin);
    void mirrorExternalValue(const QString& key, const QVariant& value);
    void applyExternalValue(const SettingSpec& spec, const QVariant& value);
    void applySchemaValue(const SettingSpec& spec, const QVariant& value, bool apply);
    void emitBatchSignals(const QVariantMap& values);
    void applyPlaybackPreferences();
    void applySegmentPreferences();
    void applyArtworkEncoding();
    void applyAudioDelayToPlayer();
    void loadCurrentAudioDelay();
    void applyLoadedAudioDelay(const QString& output, int delayMs);
    void loadSubtitleLanguages() const;
    void applySubtitlePreferencesToPlayer();
    void applyMpvConfigPolicy();

    QTimer m_saveLevels;
    QVariantMap m_pendingLevels;
    DatabaseManager *m_database = nullptr;
    PlayerController *m_player = nullptr;
    ArtworkService *m_artwork = nullptr;
    LocalizationManager *m_localization = nullptr;
    InputLatencyMonitor *m_inputLatency = nullptr;
    SettingsSyncController *m_sync = nullptr;
    QHash<QString, quint64> m_commitGenerations;
    QVariantMap m_pendingApplications;
    QHash<QString, quint64> m_serializedGenerations;
    QVariantMap m_failedSerializedSettings;
    quint64 m_commitGeneration = 0;
    bool m_applyingExternal = false;
    bool m_batchEffects = false;
    mutable QVariantList m_schema;
    QString m_artworkFormat = QStringLiteral("auto");
    int m_artworkWebpQuality = 75;
    int m_artworkJpegQuality = 82;
    QVariantMap m_values;
    QSet<QString> m_unreadableSettings;
    QVariantMap m_serverOverrides;
    SavedChanges::Object m_savedServerOverrides;
    AudioFilters::Profile m_audioFilters = AudioFilters::defaults();
    bool m_hasSavedAudioFilterProfile = false;
    FilterCatalog *m_filterCatalog = nullptr;
    std::optional<AudioFilters::Filter> m_audioFilterTrial;
    QHash<QString, QString> m_audioFilterSyncNotes;
    QString m_audioFilterTrialSlug;
    QVariantList m_audioFilterCatalog;
    bool m_audioFilterCatalogLoading = false;
    QString m_audioFilterCatalogError;
    bool m_remoteControlTargetEnabled = true;
    bool m_toneMappingVisualizationEnabled = false;
    int m_maxStreamingHeight = 0;
    bool m_manualStreamingBitrate = false;
    int m_maxStreamingBitrateMbps = 120;
    bool m_unlimitedLocalBitrate = false;
    bool m_preferRemux = true;
    int m_forwardCacheSizeMiB = 32;
    int m_audioDelayMs = 0;
    int m_automaticAudioDelayMs = 0;
    int m_displayLatencyMs = 0;
    QString m_currentAudioOutput;
    bool m_localSettingsLoaded = false;
    bool m_localReadFailed = false;
    RequestGeneration m_audioOutputLoadGeneration;
    QString m_audioOutputMode = QStringLiteral("auto");
    QString m_renderQuality = QStringLiteral("balanced");
    bool m_autoAdjustRenderQuality = true;
    QString m_videoOutputMode = QStringLiteral("enhanced");
    QString m_mpvConfigMode = QStringLiteral("disabled");
    QString m_mpvConfigDirectory;
    int m_uiScalePercent;
    int m_playerControlTooltipSessions = 0;
    SubtitlePreferences m_subtitlePreferences;
    std::optional<SubtitlePreferences> m_subtitlePreview;
    mutable QStringList m_subtitleLanguageCodes { QString() };
    mutable QStringList m_subtitleLanguageLabels { QStringLiteral("Any language") };
    QString m_redButtonAction = QStringLiteral("none");
    QString m_greenButtonAction = QStringLiteral("skipBackAndEnableSubs");
    QString m_yellowButtonAction = QStringLiteral("none");
    QString m_blueButtonAction = QStringLiteral("none");
};

} // namespace Spool
