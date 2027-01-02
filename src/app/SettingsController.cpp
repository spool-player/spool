#include "SettingsController.h"

#include "../cache/DatabaseManager.h"
#include "../common/AsyncTask.h"
#include "../common/QrCode.h"
#include "../diagnostics/InputLatencyMonitor.h"
#include "../platform/PlatformCapabilities.h"
#include "../platform/PlatformPaths.h"
#include "../platform/PlatformSettingsPolicy.h"
#include "../player/MpvOptionProfile.h"
#include "../player/PlayerController.h"
#include "../player/RenderTargetProfile.h"
#include "../provider/ProviderRegistry.h"
#include "ArtworkService.h"
#include "AudioChainFile.h"
#include "AudioFilterSharing.h"
#include "FilterCatalog.h"
#include "LocalizationManager.h"
#include "SettingsSchema.h"
#include "SettingsSyncController.h"
#include <QCoreApplication>
#include <QGuiApplication>
#if QT_CONFIG(clipboard)
#include <QClipboard>
#endif
#include <QCryptographicHash>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QUuid>
#include <stdexcept>

#include <QDebug>
#include <QLocale>
#include <QSet>

#include <iterator>

namespace Spool {

namespace {

    constexpr auto kPlayerControlTooltipSessionsKey = "player/controlTooltipSessions";
    constexpr int kPlayerControlTooltipSessionLimit = 3;
    constexpr auto kLegacyNightModeKey = "settings/nightMode";

    bool isNightFilter(const AudioFilters::Filter& filter)
    {
        return filter.id == QLatin1String(AudioFilters::NightModeId) || filter.tags.contains(QStringLiteral("night"));
    }

    QString keyString(const SettingSpec& spec)
    {
        return QString::fromLatin1(spec.key);
    }

    const SettingSpec& specForKey(const char *key)
    {
        const SettingSpec *spec = findSettingSpec(QString::fromLatin1(key));
        Q_ASSERT(spec);
        return *spec;
    }

    bool canReadStoredValue(const SettingSpec& spec, const QString& stored, const QVariant& normalized)
    {
        if (stored.isEmpty() || spec.target == SettingTarget::AudioFilters
            || serializedSettingValue(spec, normalized) == stored)
            return true;
        // Recognized spellings need not be the spelling we would write today.
        const auto text = stored.trimmed().toLower();
        if (spec.type == SettingType::Toggle)
            return text == QLatin1String("true") || text == QLatin1String("false") || text == QLatin1String("yes")
                || text == QLatin1String("no") || text == QLatin1String("1") || text == QLatin1String("0");
        if (spec.target == SettingTarget::AudioLanguage || spec.target == SettingTarget::SubtitleLanguage)
            return !normalized.toString().isEmpty();
        if (spec.normalizer == SettingNormalizer::SubtitleColor)
            return text == normalized.toString();
        return false;
    }

    bool rememberLevels()
    {
        // Apple mobile builds also accept Desktop settings, but have no volume bar.
        return platformCapabilities().hasDesktopPointer
            && settingSupportedOnPlatform(*findSettingSpec(QStringLiteral("playback/volume")));
    }

    bool externalStore(const SettingSpec& spec)
    {
        return spec.target == SettingTarget::Locale || spec.target == SettingTarget::LatencyGuard
            || spec.target == SettingTarget::LatencyOverlay;
    }

    bool trackDefault(const SettingSpec& spec)
    {
        return spec.nativePreference[0] != '\0';
    }

    QString applicationKey(const QString& key)
    {
        return QStringLiteral("settings/application/") + key;
    }

    QString encodeApplication(const QVariantMap& record)
    {
        return QString::fromUtf8(QJsonDocument::fromVariant(record).toJson(QJsonDocument::Compact));
    }

} // namespace

SettingsController::SettingsController(
    DatabaseManager *database, PlayerController *player, ArtworkService *artwork, QObject *parent)
    : QObject(parent)
    , m_database(database)
    , m_player(player)
    , m_artwork(artwork)
    // A phone must not obey other devices even before its saved choice loads.
    , m_remoteControlTargetEnabled(platformDefaultRemoteControlTargetEnabled())
    , m_uiScalePercent(platformDefaultUiScalePercent())
{
    connect(this, &SettingsController::audioFiltersChanged, this, &SettingsController::audioFilterCatalogChanged);
    if (m_player && rememberLevels()) {
        m_saveLevels.setSingleShot(true);
        connect(&m_saveLevels, &QTimer::timeout, this, &SettingsController::flushLevels);
        // Record only explicit choices. A temporary level or a late mpv
        // observation can already have replaced either by the time we write.
        connect(m_player, &PlayerController::volumeChosen, this, [this](int value) {
            m_pendingLevels.insert(QStringLiteral("playback/volume"), value);
            m_saveLevels.start(400);
        });
        connect(m_player, &PlayerController::muteChosen, this, [this](bool value) {
            m_pendingLevels.insert(QStringLiteral("playback/muted"), value);
            m_saveLevels.start(400);
        });
    }
    if (m_player) {
        connect(this, &SettingsController::buttonRemapChanged, this, [this] {
            int step = kSeekStepSeconds;
            for (const auto& action :
                { m_redButtonAction, m_greenButtonAction, m_yellowButtonAction, m_blueButtonAction }) {
                if (action == QLatin1String("skipBack90"))
                    step = 90;
                else if (action == QLatin1String("skipBack30"))
                    step = std::max(step, 30);
            }
            m_player->setBackJumpSeconds(step);
        });
        connect(m_player, &PlayerController::audioFilterOutputChanged, this, [this] {
            refreshAudioFilterChain();
            emit audioFiltersChanged();
        });
        // A trial belongs to what is playing now: it ends with the file, and
        // with a graph the player rejected, which also drops the user's own
        // stack until a new chain is set.
        connect(m_player, &PlayerController::playbackStopped, this,
            [this] { endAudioFilterTrial(tr("Stopped trying the chain when playback ended.")); });
        connect(m_player, &PlayerController::localEntryEnded, this,
            [this] { endAudioFilterTrial(tr("Stopped trying the chain when playback ended.")); });
        // Queued: the player reports a rejection from inside its own filter
        // update, which must finish before a new chain is set.
        connect(
            m_player, &PlayerController::audioFilterBypassedChanged, this,
            [this] {
                if (m_player->audioFilterBypassed())
                    endAudioFilterTrial(tr("Playback could not use this chain. Your own filters are back."));
            },
            Qt::QueuedConnection);
        connect(m_player, &PlayerController::sessionActiveChanged, this, [this] {
            if (!m_player->sessionActive())
                endAudioFilterTrial(tr("Stopped trying the chain when playback ended."));
            if (!m_player->sessionActive())
                Async::runScoped(
                    this, applyDeferredTrackDefaults(), [] {},
                    [this](const std::exception_ptr& error) { emit errorOccurred(exceptionMessage(error)); },
                    "apply deferred track defaults");
        });
    }
}

void SettingsController::flushLevels()
{
    m_saveLevels.stop();
    if (m_database && !m_localReadFailed) {
        for (auto it = m_pendingLevels.cbegin(); it != m_pendingLevels.cend(); ++it) {
            m_values.insert(it.key(), it.value());
            m_database->saveSetting(it.key(), it.value().toString());
        }
    }
    m_pendingLevels.clear();
}

QStringList SettingsController::subtitleLanguageOptions() const
{
    loadSubtitleLanguages();
    if (!m_subtitleLanguageLabels.isEmpty())
        m_subtitleLanguageLabels[0] = tr("Any language");
    return m_subtitleLanguageLabels;
}
int SettingsController::subtitleLanguageIndex() const
{
    loadSubtitleLanguages();
    const int index = m_subtitleLanguageCodes.indexOf(m_subtitlePreferences.language);
    return index >= 0 ? index : 0;
}

int SettingsController::audioLanguageIndex() const
{
    loadSubtitleLanguages();
    return qMax(0, m_subtitleLanguageCodes.indexOf(m_subtitlePreferences.audioLanguage));
}

void SettingsController::setAudioLanguageIndex(int index)
{
    loadSubtitleLanguages();
    if (index < 0 || index >= m_subtitleLanguageCodes.size())
        return;
    QVariantMap values { { QStringLiteral("audio/language"), m_subtitleLanguageCodes.at(index) } };
    if (index > 0)
        values.insert(QStringLiteral("audio/trackMode"), QStringLiteral("Smart"));
    submitValues(std::move(values), ChangeOrigin::User);
}

void SettingsController::attachLocalization(LocalizationManager *localization)
{
    if (m_localization)
        disconnect(m_localization, nullptr, this, nullptr);
    m_localization = localization;
    if (!localization)
        return;
    const auto mirror = [this] {
        m_schema.clear();
        emit settingsSchemaChanged();
        mirrorExternalValue(QStringLiteral("i18n/locale"),
            m_localization->useSystemLocale() ? QStringLiteral("system") : m_localization->currentLocale());
    };
    connect(localization, &LocalizationManager::localeChanged, this, mirror);
    mirror();
}

void SettingsController::attachInputLatency(InputLatencyMonitor *monitor)
{
    if (m_inputLatency)
        disconnect(m_inputLatency, nullptr, this, nullptr);
    m_inputLatency = monitor;
    if (!monitor)
        return;
    connect(monitor, &InputLatencyMonitor::enabledChanged, this,
        [this] { mirrorExternalValue(QStringLiteral("shell/latencyGuard"), m_inputLatency->enabled()); });
    connect(monitor, &InputLatencyMonitor::overlayEnabledChanged, this,
        [this] { mirrorExternalValue(QStringLiteral("shell/latencyOverlay"), m_inputLatency->overlayEnabled()); });
    mirrorExternalValue(QStringLiteral("shell/latencyGuard"), monitor->enabled());
    mirrorExternalValue(QStringLiteral("shell/latencyOverlay"), monitor->overlayEnabled());
}

void SettingsController::attachSync(SettingsSyncController *sync)
{
    m_sync = sync;
}

void SettingsController::mirrorExternalValue(const QString& key, const QVariant& value)
{
    if (m_applyingExternal || m_values.value(key) == value)
        return;
    // Internal monitor/locale changes are not committed user edits.
    m_commitGenerations[key] = ++m_commitGeneration;
    m_values.insert(key, value);
    emit settingChanged(key);
    emit settingsValuesChanged();
}

void SettingsController::applyExternalValue(const SettingSpec& spec, const QVariant& value)
{
    m_applyingExternal = true;
    if (spec.target == SettingTarget::Locale && m_localization) {
        if (value.toString().isEmpty())
            m_localization->useSystemDefault();
        else
            m_localization->setLocale(value.toString());
    } else if (spec.target == SettingTarget::LatencyGuard && m_inputLatency) {
        m_inputLatency->setEnabled(value.toBool());
    } else if (spec.target == SettingTarget::LatencyOverlay && m_inputLatency) {
        m_inputLatency->setOverlayEnabled(value.toBool());
    }
    m_applyingExternal = false;
    QSettings settings;
    settings.sync();
    if (settings.status() != QSettings::NoError)
        throw std::runtime_error("Could not persist external settings");
}

bool SettingsController::supportsSyncValue(const QString& key, const QVariant& value) const
{
    const SettingSpec *spec = findSettingSpec(key);
    if (!spec || !settingAcceptsRemoteValue(*spec, value))
        return false;
    if (spec->target == SettingTarget::Locale)
        return m_localization
            && (value.toString().isEmpty() || m_localization->availableLocales().contains(value.toString()));
    if (spec->target == SettingTarget::SubtitleFont && value.toString().startsWith(QStringLiteral("system:")))
        return systemSubtitleFonts().contains(value.toString().mid(7));
    return true;
}

QStringList SettingsController::systemSubtitleFonts() const
{
    // Both CONSTANT list properties below must be cached: QML re-invokes the
    // READ accessor for every element access on value-type sequences, so an
    // uncached build turns a JS iteration into a full rebuild per element.
    static const QStringList families = platformSystemSubtitleFonts();
    return families;
}

QString SettingsController::subtitleAppearancePreset() const
{
    return Spool::subtitleAppearancePreset(m_values);
}

QVariantMap SettingsController::subtitlePreview() const
{
    const auto& prefs = m_subtitlePreview ? *m_subtitlePreview : m_subtitlePreferences;
    const auto style = MpvOptionProfile::subtitleTextStyle(prefs);
    const auto hdrStyle = MpvOptionProfile::subtitleTextStyle(prefs, true);
    return { { QStringLiteral("fontFamily"), QString::fromUtf8(style.fontFamily) },
        { QStringLiteral("fontSize"), SubtitleTextStyle::fontSize },
        { QStringLiteral("bold"), prefs.textWeight == QLatin1String("bold") },
        { QStringLiteral("italic"), prefs.textItalic },
        { QStringLiteral("textColor"), QString::fromLatin1(style.textColor) },
        { QStringLiteral("hdrTextColor"), QString::fromLatin1(hdrStyle.textColor) },
        { QStringLiteral("outlineColor"), QString::fromLatin1(style.outlineColor) },
        { QStringLiteral("outlineSize"), style.outlineSize },
        { QStringLiteral("backColor"), QString::fromLatin1(style.backColor) },
        { QStringLiteral("backgroundBox"), style.backgroundBox },
        { QStringLiteral("shadowOffset"), style.shadowOffset }, { QStringLiteral("scalePercent"), style.scalePercent },
        { QStringLiteral("verticalPosition"), style.verticalPosition },
        { QStringLiteral("textMargin"), style.textMargin } };
}

QVariantList SettingsController::settingsSchema() const
{
    // Cached for the same reason as the fonts above, and because the row set
    // is fixed once the provider is chosen.
    if (m_schema.isEmpty()) {
        m_schema = settingSchemaModel();
        // Volume and mute are edited directly in the player.
        m_schema.removeIf([](const QVariant& row) {
            const auto key = row.toMap().value(QStringLiteral("key"));
            return key == QLatin1String("playback/volume") || key == QLatin1String("playback/muted")
                || (key == QLatin1String("subtitles/releaseBitmapMemory")
                    && !MpvOptionProfile::supportsBitmapRelease());
        });
    }
    return m_schema;
}

QVariantMap SettingsController::values() const
{
    return m_values;
}

QVariant SettingsController::value(const QString& key) const
{
    if (key == QLatin1String("about/version"))
        return QCoreApplication::applicationVersion();
    if (key == QLatin1String("about/locale"))
        return m_localization ? m_localization->currentLocale() : QLocale().bcp47Name();
    if (key == QLatin1String("action/subtitleAppearancePreset"))
        return subtitleAppearancePreset();
    if (m_values.contains(key))
        return m_values.value(key);
    if (const SettingSpec *spec = findSettingSpec(key)) {
        // Before saved values load, report what the switch really does:
        // phones start with remote control off although the schema says on.
        if (spec->target == SettingTarget::RemoteControlTargetEnabled)
            return platformDefaultRemoteControlTargetEnabled();
        return settingDefaultValue(*spec);
    }
    return {};
}

namespace {
    QStringList overrideGroup(const QString& key)
    {
        if (key == QLatin1String("playback/manualStreamingBitrate")
            || key == QLatin1String("playback/maxStreamingBitrateMbps"))
            return { QStringLiteral("playback/manualStreamingBitrate"),
                QStringLiteral("playback/maxStreamingBitrateMbps") };
        if (key == QLatin1String("playback/manualStreamingMemory")
            || key == QLatin1String("playback/maxExtraStreamingMemoryMiB"))
            return { QStringLiteral("playback/manualStreamingMemory"),
                QStringLiteral("playback/maxExtraStreamingMemoryMiB") };
        return { key };
    }
}

QVariant SettingsController::effectiveValue(const QString& key, const QString& accountId) const
{
    const auto rows = m_serverOverrides.value(accountId).toMap();
    return rows.contains(key) ? rows.value(key) : value(key);
}

bool SettingsController::hasServerOverride(const QString& key, const QString& accountId) const
{
    return m_serverOverrides.value(accountId).toMap().contains(key);
}

void SettingsController::setServerValue(const QString& key, const QVariant& newValue, const QString& accountId)
{
    const auto *spec = findSettingSpec(key);
    if (accountId.isEmpty() || !spec || !spec->serverOverridable || !settingAcceptsValue(*spec, newValue))
        return;
    auto rows = m_serverOverrides.value(accountId).toMap();
    for (const auto& member : overrideGroup(key))
        rows.insert(
            member, member == key ? normalizedSettingValue(*spec, newValue) : effectiveValue(member, accountId));
    m_serverOverrides.insert(accountId, rows);
    persistServerOverrides();
}

void SettingsController::resetServerValue(const QString& key, const QString& accountId)
{
    auto rows = m_serverOverrides.value(accountId).toMap();
    for (const auto& member : overrideGroup(key))
        rows.remove(member);
    if (rows.isEmpty())
        m_serverOverrides.remove(accountId);
    else
        m_serverOverrides.insert(accountId, rows);
    persistServerOverrides();
}

void SettingsController::persistServerOverrides()
{
    if (m_database && !m_localReadFailed)
        m_database->updateSetting(
            ServerOverridesKey, m_savedServerOverrides.save(QJsonObject::fromVariantMap(m_serverOverrides)));
    emit serverOverridesChanged();
}

QString SettingsController::serverPlaybackSummary(const QString& accountId) const
{
    const auto rows = m_serverOverrides.value(accountId).toMap();
    if (rows.isEmpty())
        return tr("Using your defaults");
    QStringList labels;
    for (const auto& spec : settingSpecs()) {
        const QString key = keyString(spec);
        if (!rows.contains(key))
            continue;
        const bool manual = effectiveValue(QStringLiteral("playback/manualStreamingBitrate"), accountId).toBool();
        if ((key == QLatin1String("playback/maxStreamingBitrateMbps") && !manual)
            || (key == QLatin1String("playback/manualStreamingBitrate") && manual))
            continue;
        const bool manualMemory = effectiveValue(QStringLiteral("playback/manualStreamingMemory"), accountId).toBool();
        if ((key == QLatin1String("playback/maxExtraStreamingMemoryMiB") && !manualMemory)
            || (key == QLatin1String("playback/manualStreamingMemory") && manualMemory))
            continue;
        const QVariant current = rows.value(key);
        QString label;
        if (key == QLatin1String("playback/manualStreamingBitrate"))
            label = tr("Automatic bitrate limit");
        if (key == QLatin1String("playback/manualStreamingMemory"))
            label = tr("Automatic streaming memory");
        for (qsizetype i = 0; i < spec.choiceCount; ++i)
            if (current.toString() == QLatin1String(spec.choices[i].value))
                label = settingText(spec.choices[i].label);
        if (label.isEmpty())
            label = settingText(spec.title) + QStringLiteral(": ")
                + (spec.type == SettingType::Toggle ? (current.toBool() ? tr("On") : tr("Off"))
                                                    : current.toString() + QLatin1String(spec.unit));
        labels.append(label);
        if (labels.size() == 2)
            break;
    }
    return labels.isEmpty() ? tr("Custom playback settings") : labels.join(QStringLiteral(", "));
}

void SettingsController::preparePlayback(const QString& accountId)
{
    if (!m_player)
        return;
    const auto get = [&](const char *key) { return effectiveValue(QString::fromLatin1(key), accountId); };
    m_player->setForwardCacheSizeMiB(get("playback/forwardCacheSizeMiB").toInt());
    m_player->setThreadedStreaming(get("playback/threadedStreaming").toBool());
    m_player->setMaxStreamingThreads(get("playback/maxStreamingThreads").toInt());
    m_player->setForceStreamingThreads(get("playback/forceStreamingThreads").toBool());
    m_player->setStreamingExplore(get("playback/streamingExplore").toBool());
    m_player->setManualStreamingMemory(get("playback/manualStreamingMemory").toBool());
    m_player->setMaxExtraStreamingMemoryMiB(get("playback/maxExtraStreamingMemoryMiB").toInt());
    m_player->setStreamingHttpVersion(get("playback/streamingHttpVersion").toString());
    m_player->setStreamingReceiveWindowMode(get("playback/streamingReceiveWindowMode").toString());
}

QString SettingsController::audioDelayTargetLabel() const
{
    return platformAudioRouteDisplayName(m_currentAudioOutput);
}

QStringList SettingsController::localSettingKeys()
{
    QStringList keys;
    keys.reserve(static_cast<qsizetype>(settingSpecs().size()) + 1);
    for (const SettingSpec& spec : settingSpecs()) {
        if (!spec.persisted)
            continue;
        if (externalStore(spec) || trackDefault(spec))
            keys.append(applicationKey(keyString(spec)));
        if (!externalStore(spec) && !(platformUsesPerOutputAudioDelay() && spec.target == SettingTarget::AudioDelay))
            keys.append(keyString(spec));
    }
    keys.append(QString::fromLatin1(kPlayerControlTooltipSessionsKey));
    keys.append(QString(ServerOverridesKey));
    keys.append(QString::fromLatin1(kLegacyNightModeKey));
    return keys;
}

QCoro::Task<void> SettingsController::loadLocalAsync()
{
    const QPointer<SettingsController> guard(this);
    const auto values = co_await m_database->loadValuesAsync(localSettingKeys());
    if (guard)
        applyLocalValues(values);
}

QString SettingsController::stepDownRenderQuality()
{
    if (!m_autoAdjustRenderQuality)
        return {};
    // Ordered worst-effort-last; there is nowhere to go from the bottom.
    static constexpr const char *rungs[] = { "maximum", "high", "balanced", "fast" };
    constexpr int rungCount = static_cast<int>(std::size(rungs));
    int current = rungCount - 1;
    for (int index = 0; index < rungCount; ++index) {
        if (m_renderQuality == QLatin1String(rungs[index])) {
            current = index;
            break;
        }
    }
    if (current >= rungCount - 1) {
        // Nothing cheaper to render with. On a platform that can hand the
        // decoder its own surface, the next step is to stop rendering
        // ourselves at all.
        if (m_videoOutputMode == QLatin1String("direct") || !platformSupportsDirectVideoOutput())
            return {};
        submitValues({ { QStringLiteral("playback/videoOutput"), QStringLiteral("direct") } }, ChangeOrigin::Automatic);
        return QStringLiteral("direct");
    }
    const QString next = QString::fromLatin1(rungs[current + 1]);
    submitValues({ { QStringLiteral("playback/renderQuality"), next } }, ChangeOrigin::Automatic);
    return next;
}

void SettingsController::applyLocalValues(const QVariantMap& storedValues)
{
    // A successful snapshot includes even the keys that have never been saved.
    if (storedValues.isEmpty()) {
        if (!std::exchange(m_localReadFailed, true))
            emit errorOccurred(
                tr("Spool couldn’t read your settings. Changes won’t be saved. Restart Spool to try again."));
        return;
    }
    m_localReadFailed = false;
    const bool alreadyReported = !m_unreadableSettings.isEmpty();
    m_unreadableSettings.clear();
    m_serverOverrides.clear();
    const auto storedOverrides = QJsonDocument::fromJson(storedValues.value(QString(ServerOverridesKey)).toByteArray())
                                     .object()
                                     .toVariantMap();
    for (auto server = storedOverrides.cbegin(); server != storedOverrides.cend(); ++server) {
        QVariantMap accepted;
        const auto rows = server.value().toMap();
        for (auto row = rows.cbegin(); row != rows.cend(); ++row) {
            const auto *spec = findSettingSpec(row.key());
            if (spec && spec->serverOverridable && settingAcceptsValue(*spec, row.value()))
                accepted.insert(row.key(), normalizedSettingValue(*spec, row.value()));
        }
        if (!accepted.isEmpty())
            m_serverOverrides.insert(server.key(), accepted);
    }
    m_savedServerOverrides.read(QJsonObject::fromVariantMap(m_serverOverrides));
    emit serverOverridesChanged();

    for (const SettingSpec& spec : settingSpecs()) {
        if (!spec.persisted)
            continue;
        const QString key = keyString(spec);
        if (externalStore(spec) || trackDefault(spec)) {
            const auto record = QJsonDocument::fromJson(storedValues.value(applicationKey(key)).toString().toUtf8())
                                    .toVariant()
                                    .toMap();
            if (!record.isEmpty()) {
                m_pendingApplications.insert(key, record);
                const quint64 generation = record.value(QStringLiteral("generation")).toString().toULongLong();
                m_commitGeneration = qMax(m_commitGeneration, generation);
                m_commitGenerations.insert(key, generation);
            }
        }
        if (externalStore(spec))
            continue;
        if (platformUsesPerOutputAudioDelay() && spec.target == SettingTarget::AudioDelay) {
            const QVariant normalized = normalizedSettingValue(spec, settingDefaultValue(spec));
            m_values.insert(key, normalized);
            applySchemaValue(spec, normalized, false);
            continue;
        }
        const QVariant rawValue = storedValues.value(key);
        QVariant defaultValue = settingDefaultValue(spec);
        if (spec.target == SettingTarget::RemoteControlTargetEnabled)
            defaultValue = platformDefaultRemoteControlTargetEnabled();
        else if (spec.target == SettingTarget::RenderQuality)
            defaultValue = QString::fromLatin1(platformDefaultRenderQuality());
        else if (spec.target == SettingTarget::VideoOutputMode)
            defaultValue = QString::fromLatin1(platformDefaultVideoOutput());
        else if (spec.target == SettingTarget::AudioFilters) {
            const auto legacy = storedValues.value(QLatin1String(kLegacyNightModeKey)).toString().trimmed().toLower();
            const bool legacyEnabled
                = legacy == QLatin1String("true") || legacy == QLatin1String("1") || legacy == QLatin1String("yes");
            QString error;
            const auto profile = AudioFilters::decodeProfile(rawValue.toString(), error);
            const bool migrate = rawValue.toString().isEmpty() && legacyEnabled;
            m_hasSavedAudioFilterProfile = profile.has_value() || migrate;
            if (!profile) {
                if (!rawValue.toString().isEmpty())
                    m_unreadableSettings.insert(key);
                const QString encoded
                    = migrate ? AudioFilters::encodeProfile(AudioFilters::defaults(true)) : defaultValue.toString();
                m_values.insert(key, encoded);
                applySchemaValue(spec, encoded, false);
                if (migrate)
                    m_database->saveSetting(key, encoded);
                continue;
            }
        }
        const QVariant stored = !rawValue.isValid() || rawValue.toString().isEmpty() ? defaultValue : rawValue;
        QVariant normalized = normalizedSettingValue(spec, stored);
        // Never save a lossy conversion back over a newer build's choice.
        if (!canReadStoredValue(spec, rawValue.toString(), normalized)) {
            m_unreadableSettings.insert(key);
            normalized = normalizedSettingValue(spec, defaultValue);
        }
        m_values.insert(key, normalized);
        applySchemaValue(spec, normalized, false);
    }
    if (m_player && !m_localSettingsLoaded && rememberLevels()
        && value(QStringLiteral("playback/audioPassthrough")) == QLatin1String("off")) {
        const auto saved = [&](const QString& key) {
            return !storedValues.value(key).toString().isEmpty() && !m_unreadableSettings.contains(key);
        };
        const auto volume = QStringLiteral("playback/volume");
        const auto muted = QStringLiteral("playback/muted");
        m_player->loadLevels(saved(volume) ? std::optional(value(volume).toInt()) : std::nullopt,
            saved(muted) ? std::optional(value(muted).toBool()) : std::nullopt);
    }
    if (!alreadyReported && !m_unreadableSettings.isEmpty())
        emit errorOccurred(m_unreadableSettings.contains(QLatin1String(AudioFilters::ProfileKey))
                ? tr("Spool couldn’t read your saved audio chains. They’re unchanged and editing is off this session.")
                : tr("Spool couldn’t read some settings. Your saved values are kept until you change them."));
    bool tooltipCountValid = false;
    const int tooltipSessions
        = storedValues.value(QString::fromLatin1(kPlayerControlTooltipSessionsKey)).toInt(&tooltipCountValid);
    m_playerControlTooltipSessions
        = tooltipCountValid ? qBound(0, tooltipSessions, kPlayerControlTooltipSessionLimit) : 0;

    MpvConfigPolicy configPolicy = validatedPlatformMpvConfigPolicy(m_mpvConfigMode, m_mpvConfigDirectory);
    if (!configPolicy.valid) {
        if (m_mpvConfigMode == QLatin1String("custom") && !m_localSettingsLoaded)
            emit errorOccurred(
                tr("The mpv configuration folder is unavailable. Custom configuration is off for this session."));
        m_mpvConfigMode = QStringLiteral("disabled");
        m_values.insert(QStringLiteral("playback/mpvConfigMode"), m_mpvConfigMode);
        configPolicy = {};
    } else if (configPolicy.mode == MpvConfigPolicy::Mode::Custom && configPolicy.directory != m_mpvConfigDirectory) {
        m_mpvConfigDirectory = configPolicy.directory;
        m_values.insert(QStringLiteral("playback/mpvConfigDirectory"), m_mpvConfigDirectory);
    }

    m_localSettingsLoaded = true;
    if (platformUsesPerOutputAudioDelay())
        loadCurrentAudioDelay();

    if (m_player) {
        refreshAudioFilterChain();
        m_player->setToneMappingVisualizationEnabled(m_toneMappingVisualizationEnabled);
        applyAudioDelayToPlayer();
        m_player->setAudioOutputMode(m_audioOutputMode);
        m_player->setForwardCacheSizeMiB(m_forwardCacheSizeMiB);
        m_player->setMpvConfigPolicy(configPolicy);
    }
    applyArtworkEncoding();
    applyPlaybackPreferences();
    applySegmentPreferences();
    if (m_player)
        m_player->setSubtitlePreferences(m_subtitlePreferences);

    emit settingsValuesChanged();
    emit audioFiltersChanged();
    emit audioDelayChanged();
    emit subtitleSettingsChanged();
    emit subtitlePreviewChanged();
    emit buttonRemapChanged();
    emit appearanceChanged();
    emit remoteControlSettingsChanged();
}

void SettingsController::loadSubtitleLanguages() const
{
    if (m_subtitleLanguageCodes.size() > 1)
        return;
    // Every language Qt knows, by display name; the preference is stored as
    // the ISO 639-2 code players match against.
    QList<std::pair<QString, QString>> languages;
    for (int value = QLocale::Abkhazian; value <= QLocale::LastLanguage; ++value) {
        const auto language = static_cast<QLocale::Language>(value);
        const QString code = QLocale::languageToCode(language, QLocale::ISO639Part2);
        if (code.size() == 3)
            languages.append({ QLocale::languageToString(language), code });
    }
    std::sort(languages.begin(), languages.end(),
        [](const auto& a, const auto& b) { return a.first.localeAwareCompare(b.first) < 0; });
    for (const auto& [label, code] : std::as_const(languages)) {
        m_subtitleLanguageCodes.push_back(code);
        m_subtitleLanguageLabels.push_back(label);
    }
}

void SettingsController::completePlayerControlTooltipSession()
{
    if (m_localReadFailed || m_playerControlTooltipSessions >= kPlayerControlTooltipSessionLimit)
        return;
    ++m_playerControlTooltipSessions;
    m_database->saveSetting(
        QString::fromLatin1(kPlayerControlTooltipSessionsKey), QString::number(m_playerControlTooltipSessions));
    if (m_playerControlTooltipSessions == kPlayerControlTooltipSessionLimit)
        emit playerControlTooltipsEnabledChanged();
}

void SettingsController::setValue(const QString& key, const QVariant& value)
{
    submitValues({ { key, value } }, ChangeOrigin::User);
}

void SettingsController::submitValues(QVariantMap values, ChangeOrigin origin)
{
    Async::runScoped(
        this, applyValues(std::move(values), origin), [] {},
        [this](const std::exception_ptr& error) { emit errorOccurred(exceptionMessage(error)); }, "save settings");
}

QCoro::Task<void> SettingsController::applyValues(
    QVariantMap values, ChangeOrigin origin, QVariantMap additionalSerializedSettings)
{
    if (m_localReadFailed)
        co_return;
    if (origin == ChangeOrigin::Preview) {
        for (auto it = values.cbegin(); it != values.cend(); ++it)
            previewValue(it.key(), it.value());
        co_return;
    }
    QVariantMap normalized;
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        const SettingSpec *spec = findSettingSpec(it.key());
        if (!spec || !spec->persisted
            || (!settingReadable(it.key())
                && (origin != ChangeOrigin::User || spec->target == SettingTarget::AudioFilters)))
            continue;
        if (spec->target == SettingTarget::AudioFilters && !settingAcceptsValue(*spec, it.value()))
            continue;
        if (origin == ChangeOrigin::RemoteSync && !supportsSyncValue(it.key(), it.value()))
            continue;
        if (externalStore(*spec)
            && ((spec->target == SettingTarget::Locale && !m_localization)
                || (spec->target != SettingTarget::Locale && !m_inputLatency)))
            continue;
        QVariant result = normalizedSettingValue(*spec, it.value());
        if (spec->target == SettingTarget::MpvConfigDirectory) {
            const auto policy = validatedPlatformMpvConfigPolicy(QStringLiteral("custom"), result.toString());
            if (!policy.valid)
                throw std::runtime_error(policy.error.toStdString());
            result = policy.directory;
        }
        normalized.insert(it.key(), result);
    }
    if (normalized.contains(QStringLiteral("playback/mpvConfigMode"))) {
        const auto policy
            = validatedPlatformMpvConfigPolicy(normalized.value(QStringLiteral("playback/mpvConfigMode")).toString(),
                normalized.value(QStringLiteral("playback/mpvConfigDirectory"), m_mpvConfigDirectory).toString());
        if (!policy.valid)
            throw std::runtime_error(policy.error.toStdString());
    }

    const quint64 generation = ++m_commitGeneration;
    QVariantMap changed;
    QVariantMap previous;
    QVariantMap external;
    QVariantMap serialized = std::move(additionalSerializedSettings);
    SettingChanges lists;
    for (auto it = normalized.cbegin(); it != normalized.cend(); ++it) {
        const auto& spec = *findSettingSpec(it.key());
        const bool hadPending = m_pendingApplications.contains(it.key());
        if (hadPending && (!externalStore(spec) || origin == ChangeOrigin::User)) {
            m_pendingApplications.remove(it.key());
            serialized.insert(applicationKey(it.key()), QString());
        }
        // Picking the fallback explicitly also replaces an unreadable value.
        const bool replacing = m_unreadableSettings.remove(it.key());
        if (!replacing && value(it.key()) == it.value() && !hadPending)
            continue;
        m_commitGenerations.insert(it.key(), generation);
        if (origin == ChangeOrigin::User && m_sync)
            previous.insert(it.key(), value(it.key()));
        changed.insert(it.key(), it.value());
        const bool deferred
            = origin == ChangeOrigin::RemoteSync && trackDefault(spec) && m_player && m_player->sessionActive();
        if (externalStore(spec) || deferred) {
            const QVariantMap record { { QStringLiteral("value"), it.value() },
                { QStringLiteral("origin"), static_cast<int>(origin) },
                { QStringLiteral("generation"), QString::number(generation) },
                { QStringLiteral("accountId"), m_sync ? m_sync->accountId() : QString() },
                { QStringLiteral("deferred"), deferred } };
            m_pendingApplications.insert(it.key(), record);
            serialized.insert(applicationKey(it.key()), encodeApplication(record));
            if (!deferred)
                external.insert(it.key(), it.value());
        } else {
            const QString storageKey = spec.target == SettingTarget::AudioDelay && platformUsesPerOutputAudioDelay()
                ? platformAudioDelayStorageKey(m_currentAudioOutput)
                : it.key();
            const auto text = serializedSettingValue(spec, it.value());
            serialized.insert(storageKey, text);
            // Several windows may each add to these.
            const auto before = m_values.value(it.key()).toString();
            if (spec.target == SettingTarget::AudioFilters)
                lists.insert(storageKey,
                    [before, text](const QString& saved) { return AudioFilters::applyChanges(saved, before, text); });
            else if (it.key() == QLatin1String("home/hiddenProviderIds"))
                lists.insert(storageKey, [before, text](const QString& saved) {
                    const auto ids = [](const QString& list) { return list.split(u',', Qt::SkipEmptyParts); };
                    return SavedChanges::apply(ids(saved), ids(before), ids(text)).join(u',');
                });
            if (spec.target == SettingTarget::AudioDelay)
                m_audioOutputLoadGeneration.invalidate();
            if (spec.target == SettingTarget::AudioFilters)
                m_hasSavedAudioFilterProfile = true;
            m_values.insert(it.key(), it.value());
        }
    }
    // Mutate all members before applying effects, so each effect observes the
    // complete normalized batch rather than half of a preference pair.
    m_batchEffects = true;
    QVariantMap immediate;
    for (auto it = changed.cbegin(); it != changed.cend(); ++it) {
        if (external.contains(it.key()) || m_pendingApplications.contains(it.key()))
            continue;
        immediate.insert(it.key(), it.value());
        applySchemaValue(*findSettingSpec(it.key()), it.value(), false);
    }
    for (auto it = immediate.cbegin(); it != immediate.cend(); ++it)
        applySchemaValue(*findSettingSpec(it.key()), it.value(), true);
    m_batchEffects = false;
    bool subtitleEffects = false;
    bool artworkEffects = false;
    bool streamingEffects = false;
    bool segmentEffects = false;
    for (auto it = immediate.cbegin(); it != immediate.cend(); ++it) {
        const auto& spec = *findSettingSpec(it.key());
        subtitleEffects |= it.key().startsWith(QStringLiteral("subtitles/")) || trackDefault(spec);
        artworkEffects |= it.key().startsWith(QStringLiteral("artwork/"));
        streamingEffects |= spec.target == SettingTarget::MaxStreamingHeight
            || spec.target == SettingTarget::ManualStreamingBitrate || spec.target == SettingTarget::MaxStreamingBitrate
            || spec.target == SettingTarget::UnlimitedLocalBitrate || spec.target == SettingTarget::PreferRemux;
        segmentEffects |= spec.target == SettingTarget::AutoSkipIntro || spec.target == SettingTarget::AutoSkipCredits;
    }
    if (subtitleEffects)
        applySubtitlePreferencesToPlayer();
    if (artworkEffects)
        applyArtworkEncoding();
    if (streamingEffects)
        applyPlaybackPreferences();
    if (segmentEffects)
        applySegmentPreferences();

    const bool userCommit = origin == ChangeOrigin::User && !changed.isEmpty();
    if (userCommit && m_sync) {
        const QVariantMap ledger = m_sync->prepareLocalCommit(changed, previous);
        for (auto it = ledger.cbegin(); it != ledger.cend(); ++it)
            serialized.insert(it.key(), it.value());
    }
    if (!immediate.isEmpty()) {
        for (auto it = immediate.cbegin(); it != immediate.cend(); ++it)
            emit settingChanged(it.key());
        emitBatchSignals(immediate);
        // Mixed external/SQLite batches notify after external application.
        if (external.isEmpty())
            emit settingsValuesChanged();
    }
    QPointer<SettingsController> guard(this);
    for (auto it = serialized.cbegin(); it != serialized.cend(); ++it)
        m_serializedGenerations.insert(it.key(), generation);
    try {
        if (!serialized.isEmpty())
            co_await (m_sync ? m_sync->saveWithLedger(serialized, lists) : m_database->saveSettings(serialized, lists));
        if (!guard)
            co_return;
        for (auto it = serialized.cbegin(); it != serialized.cend(); ++it) {
            if (m_serializedGenerations.value(it.key()) == generation)
                m_failedSerializedSettings.remove(it.key());
        }
        QVariantMap cleared;
        bool externalChanged = false;
        for (auto it = external.cbegin(); it != external.cend(); ++it) {
            if (m_commitGenerations.value(it.key()) != generation)
                continue;
            applyExternalValue(*findSettingSpec(it.key()), it.value());
            m_values.insert(it.key(), it.value());
            m_pendingApplications.remove(it.key());
            cleared.insert(applicationKey(it.key()), QString());
            externalChanged = true;
            emit settingChanged(it.key());
        }
        if (externalChanged || (!external.isEmpty() && !immediate.isEmpty()))
            emit settingsValuesChanged();
        if (!cleared.isEmpty()) {
            serialized = cleared;
            co_await m_database->saveSettings(std::move(cleared));
        }
        if (guard && userCommit)
            emit userValuesCommitted(changed);
    } catch (...) {
        if (guard) {
            for (auto it = serialized.cbegin(); it != serialized.cend(); ++it) {
                if (m_serializedGenerations.value(it.key()) != generation)
                    continue;
                m_failedSerializedSettings.insert(it.key(), it.value());
                if (it.key().startsWith(QStringLiteral("settings/application/")) && !it.value().toString().isEmpty()) {
                    const QString key = it.key().mid(21);
                    if (m_commitGenerations.value(key) == generation)
                        m_pendingApplications.insert(
                            key, QJsonDocument::fromJson(it.value().toString().toUtf8()).toVariant().toMap());
                }
            }
        }
        if (guard && userCommit) {
            emit userValuesCommitFailed();
            emit settingsPersistenceFailed(exceptionMessage(std::current_exception()));
        }
        throw;
    }
}

void SettingsController::cancelRemoteApplications(const QString& key, bool discardSyncLedger)
{
    // Control changes persist a new ledger through the sync controller. A
    // retry of an older failed settings transaction must not resurrect it.
    for (auto it = m_serializedGenerations.begin(); it != m_serializedGenerations.end(); ++it) {
        if (discardSyncLedger && it.key().startsWith(QStringLiteral("settingsSync/"))) {
            it.value() = ++m_commitGeneration;
            m_failedSerializedSettings.remove(it.key());
        }
    }
    QVariantMap cleared;
    for (auto it = m_pendingApplications.begin(); it != m_pendingApplications.end();) {
        const QVariantMap record = it.value().toMap();
        if ((key.isEmpty() || it.key() == key)
            && record.value(QStringLiteral("origin")).toInt() == static_cast<int>(ChangeOrigin::RemoteSync)) {
            m_commitGenerations[it.key()] = ++m_commitGeneration;
            cleared.insert(applicationKey(it.key()), QString());
            m_serializedGenerations[applicationKey(it.key())] = m_commitGeneration;
            m_failedSerializedSettings.remove(applicationKey(it.key()));
            it = m_pendingApplications.erase(it);
        } else {
            ++it;
        }
    }
    if (!cleared.isEmpty())
        Async::runScoped(
            this, applyValues({}, ChangeOrigin::Initialization, std::move(cleared)), [] {},
            [this](const std::exception_ptr& error) { emit settingsPersistenceFailed(exceptionMessage(error)); },
            "invalidate pending remote application");
}

QCoro::Task<void> SettingsController::retryPendingPersistence()
{
    QPointer<SettingsController> guard(this);
    const QVariantMap retry = m_failedSerializedSettings;
    if (!retry.isEmpty())
        co_await (m_sync ? m_sync->saveWithLedger(retry) : m_database->saveSettings(retry));
    if (!guard)
        co_return;
    for (auto it = retry.cbegin(); it != retry.cend(); ++it) {
        if (m_failedSerializedSettings.value(it.key()) == it.value())
            m_failedSerializedSettings.remove(it.key());
    }
    co_await recoverUnfinishedApplications();
}

QCoro::Task<void> SettingsController::recoverUnfinishedApplications()
{
    QPointer<SettingsController> guard(this);
    const QVariantMap pending = m_pendingApplications;
    for (auto it = pending.cbegin(); it != pending.cend(); ++it) {
        if (!guard)
            co_return;
        const SettingSpec *spec = findSettingSpec(it.key());
        const QVariantMap record = it.value().toMap();
        const quint64 generation = record.value(QStringLiteral("generation")).toString().toULongLong();
        if (!spec || m_commitGenerations.value(it.key()) != generation)
            continue;
        const bool remote
            = record.value(QStringLiteral("origin")).toInt() == static_cast<int>(ChangeOrigin::RemoteSync);
        if (remote
            && (!m_sync
                || !m_sync->remoteApplicationAllowed(it.key(), record.value(QStringLiteral("accountId")).toString()))) {
            cancelRemoteApplications(it.key());
            continue;
        }
        if (remote && !m_sync->remoteApplicationReady())
            continue;
        if (record.value(QStringLiteral("deferred")).toBool() && m_player && m_player->sessionActive())
            continue;
        if (externalStore(*spec)) {
            if ((spec->target == SettingTarget::Locale && !m_localization)
                || (spec->target != SettingTarget::Locale && !m_inputLatency))
                continue;
            applyExternalValue(*spec, record.value(QStringLiteral("value")));
            m_values.insert(it.key(), record.value(QStringLiteral("value")));
            emit settingChanged(it.key());
            emit settingsValuesChanged();
        } else {
            m_pendingApplications.remove(it.key());
            co_await applyValues({ { it.key(), record.value(QStringLiteral("value")) } }, ChangeOrigin::Initialization,
                { { applicationKey(it.key()), QString() } });
            continue;
        }
        if (m_commitGenerations.value(it.key()) != generation && externalStore(*spec))
            continue;
        m_pendingApplications.remove(it.key());
        co_await applyValues({}, ChangeOrigin::Initialization, { { applicationKey(it.key()), QString() } });
    }
}

QCoro::Task<void> SettingsController::applyDeferredTrackDefaults()
{
    if (!m_sync || !m_sync->remoteApplicationReady())
        co_return;
    QVariantMap deferred;
    for (auto it = m_pendingApplications.cbegin(); it != m_pendingApplications.cend(); ++it) {
        const QVariantMap record = it.value().toMap();
        if (record.value(QStringLiteral("deferred")).toBool()
            && m_sync->remoteApplicationAllowed(it.key(), record.value(QStringLiteral("accountId")).toString()))
            deferred.insert(it.key(), record.value(QStringLiteral("value")));
    }
    if (deferred.isEmpty())
        co_return;
    // No suspension until applyValues has captured/invalidated every old
    // generation. Later local edits therefore win, including during its save.
    QVariantMap cleared;
    for (auto it = deferred.cbegin(); it != deferred.cend(); ++it) {
        m_pendingApplications.remove(it.key());
        cleared.insert(applicationKey(it.key()), QString());
    }
    co_await applyValues(std::move(deferred), ChangeOrigin::Initialization, std::move(cleared));
}

void SettingsController::previewValue(const QString& key, const QVariant& value)
{
    const SettingSpec *spec = findSettingSpec(key);
    if (!spec)
        return;

    SubtitlePreferences preview = m_subtitlePreferences;
    const QVariant normalized = normalizedSettingValue(*spec, value);
    switch (spec->target) {
    case SettingTarget::SubtitleVerticalPosition:
        preview.verticalPosition = normalized.toInt();
        break;
    case SettingTarget::SubtitleScale:
        preview.scalePercent = normalized.toInt();
        break;
    case SettingTarget::SubtitleOutlineSize:
        preview.outlineSizePercent = normalized.toInt();
        break;
    case SettingTarget::SubtitleBackgroundOpacity:
        preview.backgroundOpacityPercent = normalized.toInt();
        break;
    case SettingTarget::SubtitleTextMargin:
        preview.textMargin = normalized.toInt();
        break;
    case SettingTarget::SubtitleBitmapSharpness:
        preview.bitmapSharpnessPercent = normalized.toInt();
        break;
    case SettingTarget::SubtitleBitmapShadowCoreSize:
        preview.bitmapShadowCoreSize = normalized.toInt();
        break;
    case SettingTarget::SubtitleBitmapShadowCoreGrow:
        preview.bitmapShadowCoreGrow = normalized.toInt();
        break;
    case SettingTarget::SubtitleBitmapShadowCoreOpacity:
        preview.bitmapShadowCoreOpacityPercent = normalized.toInt();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadSize:
        preview.bitmapShadowSpreadSize = normalized.toInt();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadGrow:
        preview.bitmapShadowSpreadGrow = normalized.toInt();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadX:
        preview.bitmapShadowSpreadX = normalized.toInt();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadY:
        preview.bitmapShadowSpreadY = normalized.toInt();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadOpacity:
        preview.bitmapShadowSpreadOpacityPercent = normalized.toInt();
        break;
    case SettingTarget::SubtitleHdrBrightness:
        preview.hdrBrightnessPercent = normalized.toInt();
        break;
    default:
        return;
    }
    if (m_subtitlePreview == preview)
        return;
    m_subtitlePreview = preview;
    if (m_player)
        m_player->previewSubtitlePreferences(preview);
    emit subtitlePreviewChanged();
}

void SettingsController::clearSubtitlePreview()
{
    if (!m_subtitlePreview)
        return;
    m_subtitlePreview.reset();
    if (m_player)
        m_player->previewSubtitlePreferences(m_subtitlePreferences);
    emit subtitlePreviewChanged();
}

bool SettingsController::nightModeEnabled() const
{
    const auto& stack = m_audioFilters.stack(currentAudioFilterOutput());
    return std::any_of(stack.entries.cbegin(), stack.entries.cend(), [this](const auto& entry) {
        const auto *filter = m_audioFilters.find(entry.id);
        return entry.enabled && filter && isNightFilter(*filter);
    });
}

bool SettingsController::nightModeAvailable() const
{
    return std::any_of(m_audioFilters.filters.cbegin(), m_audioFilters.filters.cend(), isNightFilter);
}

QString SettingsController::currentAudioFilterOutput() const
{
    return m_player ? m_player->audioFilterOutput() : QString();
}

QVariantMap SettingsController::audioFilterOutputs() const
{
    QVariantMap outputs;
    for (auto it = m_audioFilters.outputs.cbegin(); it != m_audioFilters.outputs.cend(); ++it)
        outputs.insert(it.key(), it->description);
    if (m_player)
        outputs.insert(m_player->audioFilterOutputs());
    return outputs;
}

QVariantList SettingsController::audioFilters() const
{
    QVariantList result;
    result.reserve(m_audioFilters.filters.size());
    for (const auto& filter : m_audioFilters.filters)
        result.append(filter.toJson().toVariantMap());
    return result;
}

QVariantList SettingsController::audioFilterStack(const QString& output) const
{
    QVariantList result;
    const auto stackOutput = m_audioFilters.outputs.contains(output) ? output : QString();
    for (const auto& entry : m_audioFilters.stack(output).entries) {
        if (const auto *filter = m_audioFilters.find(entry.id)) {
            auto row = filter->toJson().toVariantMap();
            row.insert(QStringLiteral("enabled"), entry.enabled);
            const auto note = m_audioFilterSyncNotes.value(audioFilterNoteKey(stackOutput, entry.id));
            if (!entry.enabled && !note.isEmpty())
                row.insert(QStringLiteral("syncNote"), tr("Turned off: %1").arg(note));
            result.append(std::move(row));
        }
    }
    return result;
}

void SettingsController::setAudioFilterSyncNotes(const QHash<QString, QString>& notes)
{
    if (m_audioFilterSyncNotes == notes)
        return;
    m_audioFilterSyncNotes = notes;
    emit audioFiltersChanged();
}

bool SettingsController::hasAudioFilterStack(const QString& output) const
{
    return output.isEmpty() || m_audioFilters.outputs.contains(output);
}

void SettingsController::refreshAudioFilterChain()
{
    if (const auto trial = trialProfile()) {
        const auto reason = AudioFilters::validateProfile(*trial);
        if (!reason.isEmpty()) {
            // endAudioFilterTrial refreshes the chain again without the trial.
            endAudioFilterTrial(tr("Stopped trying %1: %2").arg(m_audioFilterTrial->name, reason));
            return;
        }
    }
    if (m_player)
        m_player->setAudioFilterChain(AudioFilters::composeStack(effectiveAudioFilters(), currentAudioFilterOutput()));
}

AudioFilters::Profile SettingsController::effectiveAudioFilters() const
{
    // Never play a trial past the stack budget, even for one call.
    auto trial = trialProfile();
    return trial && AudioFilters::validateProfile(*trial).isEmpty() ? std::move(*trial) : m_audioFilters;
}

std::optional<AudioFilters::Profile> SettingsController::trialProfile() const
{
    if (!m_audioFilterTrial)
        return std::nullopt;
    auto profile = m_audioFilters;
    const auto& trial = *m_audioFilterTrial;
    const auto it = std::find_if(
        profile.filters.begin(), profile.filters.end(), [&trial](const auto& row) { return row.id == trial.id; });
    if (it != profile.filters.end())
        *it = trial;
    else
        profile.filters.append(trial);
    const auto output = currentAudioFilterOutput();
    auto& stack = profile.outputs.contains(output) ? profile.outputs[output] : profile.defaultStack;
    stack.entries.removeIf([&trial](const auto& entry) { return entry.id == trial.id; });
    stack.entries.append({ trial.id, true });
    return profile;
}

QStringList SettingsController::activeAudioFilterNames() const
{
    const auto profile = effectiveAudioFilters();
    QStringList names;
    for (const auto& entry : profile.stack(currentAudioFilterOutput()).entries) {
        if (entry.enabled) {
            if (const auto *filter = profile.find(entry.id))
                names.append(filter->name);
        }
    }
    return names;
}

AudioFilters::Stack& SettingsController::editableAudioFilterStack(
    AudioFilters::Profile& profile, const QString& output) const
{
    if (output.isEmpty())
        return profile.defaultStack;
    if (!profile.outputs.contains(output))
        profile.outputs.insert(
            output, { audioFilterOutputs().value(output, output).toString().left(160), profile.defaultStack.entries });
    return profile.outputs[output];
}

QString SettingsController::commitAudioFilters(const AudioFilters::Profile& profile)
{
    if (!settingReadable(QLatin1String(AudioFilters::ProfileKey)))
        return tr("Your saved audio chains couldn’t be read. Changes can’t be saved.");
    const QString error = AudioFilters::validateProfile(profile);
    if (error.isEmpty())
        setValue(QLatin1String(AudioFilters::ProfileKey), AudioFilters::encodeProfile(profile));
    return error;
}

void SettingsController::setNightModeEnabled(bool enabled)
{
    const QString output = currentAudioFilterOutput();
    auto profile = m_audioFilters;
    auto& stack = editableAudioFilterStack(profile, output);
    auto first = stack.entries.end();
    for (auto it = stack.entries.begin(); it != stack.entries.end(); ++it) {
        const auto *filter = profile.find(it->id);
        if (filter && isNightFilter(*filter)) {
            if (first == stack.entries.end())
                first = it;
            if (!enabled)
                it->enabled = false;
        }
    }
    if (enabled && first != stack.entries.end())
        first->enabled = true;
    else if (enabled) {
        auto preset = profile.find(QString::fromLatin1(AudioFilters::NightModeId));
        if (!preset) {
            const auto next = std::find_if(profile.filters.cbegin(), profile.filters.cend(), isNightFilter);
            if (next != profile.filters.cend())
                preset = &*next;
        }
        if (preset)
            stack.entries.prepend({ preset->id, true });
    }
    const QString error = commitAudioFilters(profile);
    if (!error.isEmpty())
        emit errorOccurred(error);
}

QString SettingsController::saveAudioFilter(const QString& id, const QVariantMap& definition)
{
    QString error;
    auto filter = AudioFilters::Filter::fromDefinition(QJsonObject::fromVariantMap(definition), error);
    if (!filter)
        return error;
    auto profile = m_audioFilters;
    if (id.isEmpty()) {
        filter->id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        profile.filters.append(std::move(*filter));
    } else {
        const auto it = std::find_if(
            profile.filters.begin(), profile.filters.end(), [&id](const auto& row) { return row.id == id; });
        if (it == profile.filters.end())
            return tr("This audio chain has been removed.");
        filter->id = id;
        filter->starred = it->starred;
        *it = std::move(*filter);
    }
    return commitAudioFilters(profile);
}

QString SettingsController::setAudioFilterStack(const QString& output, bool enabled)
{
    if (output.isEmpty() || (!hasAudioFilterStack(output) && !audioFilterOutputs().contains(output)))
        return tr("This audio output is unavailable.");
    auto profile = m_audioFilters;
    if (enabled)
        editableAudioFilterStack(profile, output);
    else
        profile.outputs.remove(output);
    return commitAudioFilters(profile);
}

QString SettingsController::setAudioFilterEnabled(const QString& id, bool enabled, const QString& output)
{
    if (!m_audioFilters.find(id))
        return tr("This audio chain has been removed.");
    auto profile = m_audioFilters;
    auto& stack = editableAudioFilterStack(profile, output);
    const auto it
        = std::find_if(stack.entries.begin(), stack.entries.end(), [&id](const auto& row) { return row.id == id; });
    if (it == stack.entries.end())
        stack.entries.append({ id, enabled });
    else
        it->enabled = enabled;
    return commitAudioFilters(profile);
}

QString SettingsController::setAudioFilterStarred(const QString& id, bool starred)
{
    auto profile = m_audioFilters;
    const auto it
        = std::find_if(profile.filters.begin(), profile.filters.end(), [&id](const auto& row) { return row.id == id; });
    if (it == profile.filters.end())
        return tr("This audio chain has been removed.");
    it->starred = starred;
    return commitAudioFilters(profile);
}

QString SettingsController::moveAudioFilter(const QString& id, int direction, const QString& output)
{
    auto profile = m_audioFilters;
    auto& entries = editableAudioFilterStack(profile, output).entries;
    const auto it = std::find_if(entries.cbegin(), entries.cend(), [&id](const auto& row) { return row.id == id; });
    const qsizetype index = std::distance(entries.cbegin(), it);
    const qsizetype next = index + direction;
    if (it == entries.cend() || (direction != -1 && direction != 1) || next < 0 || next >= entries.size())
        return tr("This audio chain cannot move in that direction.");
    entries.move(index, next);
    return commitAudioFilters(profile);
}

QString SettingsController::removeAudioFilterFromStack(const QString& id, const QString& output)
{
    auto profile = m_audioFilters;
    editableAudioFilterStack(profile, output).entries.removeIf([&id](const auto& row) { return row.id == id; });
    return commitAudioFilters(profile);
}

QString SettingsController::removeAudioFilter(const QString& id)
{
    auto profile = m_audioFilters;
    if (!profile.filters.removeIf([&id](const auto& filter) { return filter.id == id; }))
        return tr("This audio chain has been removed.");
    const auto remove = [&id](AudioFilters::Stack& stack) {
        stack.entries.removeIf([&id](const auto& row) { return row.id == id; });
    };
    remove(profile.defaultStack);
    for (auto& stack : profile.outputs)
        remove(stack);
    return commitAudioFilters(profile);
}

QStringList SettingsController::audioFilterSteps(const QString& chain) const
{
    return AudioFilters::chainSteps(chain);
}

QVariantMap SettingsController::previewAudioFilterCode(const QString& text) const
{
    QString error;
    const auto filter = AudioFilterSharing::fromShareCode(text, error);
    return filter ? filter->definition().toVariantMap() : QVariantMap { { QStringLiteral("error"), error } };
}

QVariantMap SettingsController::previewAudioFilterFile(const QUrl& url) const
{
    QString error;
    QStringList notes;
    const auto filter = AudioFilterSharing::readFile(url, error, &notes);
    if (!filter)
        return { { QStringLiteral("error"), error } };
    auto definition = filter->definition().toVariantMap();
    definition.insert(QStringLiteral("importNotes"), notes);
    return definition;
}

QString SettingsController::exportAudioFilterFile(const QString& id, const QUrl& url) const
{
    const auto *filter = m_audioFilters.find(id);
    return filter ? AudioFilterSharing::writeFile(url, *filter) : tr("This audio chain has been removed.");
}

QString SettingsController::audioFilterShareCode(const QString& id) const
{
    const auto *filter = m_audioFilters.find(id);
    return filter ? AudioFilterSharing::shareCode(*filter) : QString();
}

bool SettingsController::audioFilterClipboardAvailable() const
{
    return QT_CONFIG(clipboard);
}

bool SettingsController::copyAudioFilterCode(const QString& id, bool asLink) const
{
#if QT_CONFIG(clipboard)
    const auto code = audioFilterShareCode(id);
    auto *clipboard = QGuiApplication::clipboard();
    if (!clipboard || code.isEmpty())
        return false;
    clipboard->setText(asLink ? QStringLiteral("spool://audio-filter/") + code : code);
    return true;
#else
    Q_UNUSED(id);
    Q_UNUSED(asLink);
    return false;
#endif
}

void SettingsController::browseAudioFilterCatalog()
{
    if (!m_filterCatalog) {
        m_filterCatalog = new FilterCatalog(
            QDir(startupCacheRoot({})).filePath(QStringLiteral("audio-chains")), FilterCatalog::indexUrl(), this);
        connect(
            m_filterCatalog, &FilterCatalog::finished, this, [this](const QVariantList& chains, const QString& error) {
                m_audioFilterCatalog = chains;
                m_audioFilterCatalogError = error;
                m_audioFilterCatalogLoading = false;
                emit audioFilterCatalogChanged();
            });
    }
    m_audioFilterCatalogError.clear();
    m_audioFilterCatalogLoading = true;
    emit audioFilterCatalogChanged();
    m_filterCatalog->browse();
}

namespace {
    QString catalogSha(const AudioFilters::Filter& filter, const QString& slug, const QString& use)
    {
        const auto bytes = AudioChainFile::canonical({ slug, use, filter });
        return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
    }
}

// TODO(ui): every read hashes each installed filter (SHA-256) to compare it with the catalogue; count reads while the
// filter page opens and keep the states until a filter or the catalogue changes.
QVariantList SettingsController::audioFilterCatalog() const
{
    QVariantList result;
    result.reserve(m_audioFilterCatalog.size());
    for (const auto& value : m_audioFilterCatalog) {
        auto entry = value.toMap();
        QString state;
        if (const auto *local = m_audioFilters.find(entry.value(QStringLiteral("libraryId")).toString())) {
            const auto slug = entry.value(QStringLiteral("slug")).toString();
            const auto use = entry.value(QStringLiteral("use")).toString();
            state = catalogSha(*local, slug, use) == entry.value(QStringLiteral("sha256")).toString()
                ? QStringLiteral("installed")
                : QStringLiteral("differs");
        }
        entry.insert(QStringLiteral("libraryState"), state);
        result.append(entry);
    }
    return result;
}

std::optional<AudioFilters::Filter> SettingsController::catalogFilter(const QString& slug, QString& error) const
{
    for (const auto& value : m_audioFilterCatalog) {
        const auto entry = value.toMap();
        if (entry.value(QStringLiteral("slug")).toString() != slug)
            continue;
        auto filter = AudioFilters::Filter::fromDefinition(QJsonObject::fromVariantMap(entry), error);
        if (filter)
            filter->id = entry.value(QStringLiteral("libraryId")).toString();
        return filter;
    }
    error = tr("This chain is no longer in the catalog.");
    return std::nullopt;
}

QString SettingsController::tryAudioFilterFromCatalog(const QString& slug)
{
    QString error;
    auto filter = catalogFilter(slug, error);
    if (!filter)
        return error;
    auto previous = std::exchange(m_audioFilterTrial, std::move(filter));
    const auto reason = AudioFilters::validateProfile(*trialProfile());
    if (!reason.isEmpty()) {
        m_audioFilterTrial = std::move(previous);
        return reason;
    }
    m_audioFilterTrialSlug = slug;
    refreshAudioFilterChain();
    emit audioFiltersChanged();
    return {};
}

void SettingsController::endAudioFilterTrial()
{
    endAudioFilterTrial(QString());
}

void SettingsController::endAudioFilterTrial(const QString& reason)
{
    if (!m_audioFilterTrial)
        return;
    m_audioFilterTrial.reset();
    m_audioFilterTrialSlug.clear();
    refreshAudioFilterChain();
    emit audioFiltersChanged();
    emit audioFilterTrialEnded(reason);
}

QString SettingsController::addAudioFilterFromCatalog(const QString& slug)
{
    QString error;
    auto filter = catalogFilter(slug, error);
    if (!filter)
        return error;
    auto profile = m_audioFilters;
    const auto it = std::find_if(
        profile.filters.begin(), profile.filters.end(), [&filter](const auto& row) { return row.id == filter->id; });
    if (it != profile.filters.end()) {
        // Replacing keeps the star; stacks refer to the chain by id and keep using it.
        filter->starred = it->starred;
        *it = std::move(*filter);
    } else
        profile.filters.append(std::move(*filter));
    return commitAudioFilters(profile);
}

QVariantMap SettingsController::prepareAudioFilterSubmission(
    const QString& id, const QString& use, const QString& author) const
{
    const auto failure = [](const QString& error) { return QVariantMap { { QStringLiteral("error"), error } }; };
    const auto *local = m_audioFilters.find(id);
    if (!local)
        return failure(tr("This audio chain has been removed."));
    auto filter = *local;
    filter.author = author.trimmed();
    if (filter.description.trimmed().isEmpty())
        return failure(tr("Add a description first, so people know when to use this chain."));
    const auto slug = AudioChainFile::slugFor(filter.name);
    if (!AudioChainFile::validSlug(slug))
        return failure(tr("Give the chain a name with at least three Latin letters or digits."));
    if (!AudioChainFile::uses().contains(use))
        return failure(tr("Choose what the chain is for."));
    for (const auto& value : m_audioFilterCatalog) {
        const auto entry = value.toMap();
        if (entry.value(QStringLiteral("libraryId")).toString() == id)
            return failure(tr("This chain came from the catalog. Maintainers update published chains."));
        if (entry.value(QStringLiteral("slug")).toString() == slug
            || AudioChainFile::foldName(entry.value(QStringLiteral("name")).toString())
                == AudioChainFile::foldName(filter.name))
            return failure(tr("The catalog already has a chain called %1. Rename yours or describe how it differs.")
                    .arg(entry.value(QStringLiteral("name")).toString()));
    }
    const AudioChainFile::ChainFile file { slug, use, filter };
    const auto bytes = AudioChainFile::canonical(file);
    QString error;
    if (!AudioChainFile::parse(bytes, error))
        return failure(error);
    const auto url = AudioChainFile::submitUrl(file);
    return QVariantMap { { QStringLiteral("slug"), slug }, { QStringLiteral("file"), QString::fromUtf8(bytes) },
        { QStringLiteral("url"), url.toString(QUrl::FullyEncoded) },
        { QStringLiteral("qr"), QrCode::svgDataUrl(url.toEncoded()) },
        { QStringLiteral("catalogChecked"), !m_audioFilterCatalog.isEmpty() } };
}
void SettingsController::setAudioDelayMs(int delayMs)
{
    setValue(QStringLiteral("settings/audioDelayMs"), delayMs);
}
void SettingsController::resetUiScale()
{
    setUiScalePercent(platformDefaultUiScalePercent());
}
void SettingsController::setUiScalePercent(int percent)
{
    setValue(QStringLiteral("appearance/uiScalePercent"), percent);
}
void SettingsController::setSubtitleLanguageIndex(int index)
{
    loadSubtitleLanguages();
    if (index >= 0 && index < m_subtitleLanguageCodes.size())
        setValue(QStringLiteral("subtitles/language"), m_subtitleLanguageCodes.at(index));
}

void SettingsController::resetSubtitleAppearance()
{
    QVariantMap defaults;
    for (const SettingSpec& spec : settingSpecs()) {
        if (spec.persisted && QLatin1String(spec.group) == QLatin1String("Subtitle Appearance"))
            defaults.insert(keyString(spec), settingDefaultValue(spec));
    }
    submitValues(std::move(defaults), ChangeOrigin::User);
}

void SettingsController::applySubtitleAppearancePreset(const QString& preset)
{
    auto values = subtitleAppearancePresetValues(preset);
    if (!values.isEmpty())
        submitValues(std::move(values), ChangeOrigin::User);
}

void SettingsController::restoreSubtitleAppearance(QVariantMap values)
{
    for (auto it = values.begin(); it != values.end();) {
        const auto *spec = findSettingSpec(it.key());
        if (!spec || !spec->persisted || QLatin1String(spec->group) != QLatin1String("Subtitle Appearance"))
            it = values.erase(it);
        else
            ++it;
    }
    submitValues(std::move(values), ChangeOrigin::User);
}

void SettingsController::applySchemaValue(const SettingSpec& spec, const QVariant& value, bool apply)
{
    switch (spec.target) {
    case SettingTarget::External:
        break;
    case SettingTarget::Locale:
    case SettingTarget::LatencyGuard:
    case SettingTarget::LatencyOverlay:
        break;
    case SettingTarget::AudioLanguage:
        m_subtitlePreferences.audioLanguage = value.toString();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::AudioFilters: {
        if (!apply) {
            QString error;
            if (auto filters = AudioFilters::decodeProfile(value.toString(), error))
                m_audioFilters = std::move(*filters);
        } else {
            refreshAudioFilterChain();
        }
        break;
    }
    case SettingTarget::RemoteControlTargetEnabled:
        m_remoteControlTargetEnabled = value.toBool();
        break;
    case SettingTarget::ToneMappingVisualization:
        m_toneMappingVisualizationEnabled = value.toBool();
        if (apply && m_player)
            m_player->setToneMappingVisualizationEnabled(m_toneMappingVisualizationEnabled);
        break;
    case SettingTarget::MaxStreamingHeight:
        m_maxStreamingHeight = value.toInt();
        if (apply)
            applyPlaybackPreferences();
        break;
    case SettingTarget::ManualStreamingBitrate:
        m_manualStreamingBitrate = value.toBool();
        if (apply)
            applyPlaybackPreferences();
        break;
    case SettingTarget::MaxStreamingBitrate:
        m_maxStreamingBitrateMbps = value.toInt();
        if (apply)
            applyPlaybackPreferences();
        break;
    case SettingTarget::UnlimitedLocalBitrate:
        m_unlimitedLocalBitrate = value.toBool();
        if (apply)
            applyPlaybackPreferences();
        break;
    case SettingTarget::PreferRemux:
        m_preferRemux = value.toBool();
        if (apply)
            applyPlaybackPreferences();
        break;
    case SettingTarget::ForwardCacheSize:
        m_forwardCacheSizeMiB = value.toInt();
        if (apply && m_player)
            m_player->setForwardCacheSizeMiB(m_forwardCacheSizeMiB);
        break;
    case SettingTarget::ThreadedStreaming:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setThreadedStreaming(value.toBool());
        break;
    case SettingTarget::MaxStreamingThreads:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setMaxStreamingThreads(value.toInt());
        break;
    case SettingTarget::ForceStreamingThreads:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setForceStreamingThreads(value.toBool());
        break;
    case SettingTarget::StreamingExplore:
        if (m_player)
            m_player->setStreamingExplore(value.toBool());
        break;
    case SettingTarget::ManualStreamingMemory:
        if (m_player)
            m_player->setManualStreamingMemory(value.toBool());
        break;
    case SettingTarget::MaxExtraStreamingMemory:
        if (m_player)
            m_player->setMaxExtraStreamingMemoryMiB(value.toInt());
        break;
    case SettingTarget::StreamingHttpVersion:
        if (m_player)
            m_player->setStreamingHttpVersion(value.toString());
        break;
    case SettingTarget::StreamingReceiveWindowMode:
        if (m_player)
            m_player->setStreamingReceiveWindowMode(value.toString());
        break;
    case SettingTarget::LogStreamingPerformance:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setLogStreamingPerformance(value.toBool());
        break;
    case SettingTarget::MpvLogLevel:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setMpvLogLevel(value.toString());
        break;
    case SettingTarget::LogPlayerStats:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setLogPlayerStats(value.toBool());
        break;
    case SettingTarget::PlayerVolumeSlider:
        break;
    case SettingTarget::AudioDelay:
        m_audioDelayMs = value.toInt();
        if (apply)
            applyAudioDelayToPlayer();
        break;
    case SettingTarget::AudioOutput:
        m_audioOutputMode = value.toString();
        if (apply && m_player)
            m_player->setAudioOutputMode(m_audioOutputMode);
        break;
    case SettingTarget::AlsaBuffer:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setAlsaBufferMs(value.toInt());
        break;
    case SettingTarget::VolumeLevelling:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setVolumeLevelling(value.toBool());
        break;
    case SettingTarget::AudioPassthrough:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setAudioPassthrough(value.toString());
        break;
    case SettingTarget::VideoOutputMode:
        m_videoOutputMode = value.toString();
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setDirectVideoOutput(m_videoOutputMode == QLatin1String("direct"));
        break;
    case SettingTarget::SoftwareRenderer:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setSoftwareRenderer(value.toString().toLatin1());
        break;
    case SettingTarget::AutoAdjustRenderQuality:
        m_autoAdjustRenderQuality = value.toBool();
        break;
    case SettingTarget::RenderQuality:
        m_renderQuality = value.toString();
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setRenderQuality(MpvOptionProfile::renderQualityFromName(m_renderQuality));
        break;
    case SettingTarget::HardwareDecoding:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setHardwareDecoding(value.toBool());
        break;
    case SettingTarget::HdrOutputMode:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setHdrOutputPreference(value.toString());
        // The mpv side of this applies immediately; the swapchain side cannot,
        // because Qt fixes a window's format when the window is created. Keep
        // it somewhere readable before the next window exists.
        if (apply || !m_localSettingsLoaded)
            RenderTargetPolicy::rememberPreference(RenderTargetPolicy::preferenceFromName(value.toString()));
        break;
    case SettingTarget::GraphicsApi:
        // Qt fixes the scene graph's backend for the life of the process, so
        // like the swapchain format this is recorded for the next launch and
        // read back before QGuiApplication exists.
        if (apply || !m_localSettingsLoaded)
            RenderTargetPolicy::rememberGraphicsApi(RenderTargetPolicy::graphicsApiFromName(value.toString()));
        break;
    case SettingTarget::HdrPeakBrightness:
        if (m_player && (apply || !m_localSettingsLoaded))
            m_player->setHdrPeakNits(value.toInt());
        break;
    case SettingTarget::UiScale:
        m_uiScalePercent = value.toInt();
        break;
    case SettingTarget::AutomaticUpdates:
        // Announced even on the initial load, which is what starts the first
        // check: nothing checks for updates until settings have said it may.
        if (apply || !m_localSettingsLoaded)
            emit automaticUpdatesChanged(value.toBool());
        break;
    case SettingTarget::ArtworkFormat:
        m_artworkFormat = value.toString();
        if (apply)
            applyArtworkEncoding();
        break;
    case SettingTarget::ArtworkWebpQuality:
        m_artworkWebpQuality = value.toInt();
        if (apply)
            applyArtworkEncoding();
        break;
    case SettingTarget::ArtworkJpegQuality:
        m_artworkJpegQuality = value.toInt();
        if (apply)
            applyArtworkEncoding();
        break;
    case SettingTarget::ArtworkDownloads:
        // Applied on load too: the worker starts adaptive and must hear a
        // fixed choice before its first request.
        if (m_artwork)
            m_artwork->setDownloadLimit(value.toString() == QLatin1String("auto") ? 0 : value.toInt());
        break;
    case SettingTarget::AudioTrackMode:
        m_subtitlePreferences.audioMode = value.toString();
        if (apply) {
            applySubtitlePreferencesToPlayer();
        }
        break;
    case SettingTarget::RememberSeriesAudioTrack:
    case SettingTarget::AutoSkipIntro:
    case SettingTarget::AutoSkipCredits:
        break;
    case SettingTarget::SubtitleLanguage:
        m_subtitlePreferences.language = value.toString();
        if (apply) {
            applySubtitlePreferencesToPlayer();
        }
        break;
    case SettingTarget::SubtitleMode:
        m_subtitlePreferences.mode = value.toString();
        if (apply) {
            applySubtitlePreferencesToPlayer();
        }
        break;
    case SettingTarget::SubtitleStyling:
        m_subtitlePreferences.styling = value.toString();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleTextWeight:
        m_subtitlePreferences.textWeight = value.toString();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleTextItalic:
        m_subtitlePreferences.textItalic = value.toBool();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleFont:
        m_subtitlePreferences.font = value.toString();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleTextColor:
        m_subtitlePreferences.textColor = value.toString();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleTextColorOverride:
        m_subtitlePreferences.overrideTextColor = value.toBool();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleDropShadow:
        m_subtitlePreferences.dropShadow = value.toString();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleOutlineColor:
        m_subtitlePreferences.outlineColor = value.toString();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleOutlineSize:
        m_subtitlePreferences.outlineSizePercent = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleTextBackground:
        m_subtitlePreferences.textBackground = value.toString();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBackgroundColor:
        m_subtitlePreferences.backgroundColor = value.toString();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBackgroundOpacity:
        m_subtitlePreferences.backgroundOpacityPercent = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleVerticalPosition:
        m_subtitlePreferences.verticalPosition = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleTextMargin:
        m_subtitlePreferences.textMargin = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleScale:
        m_subtitlePreferences.scalePercent = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitlePositionAndSizeOverride:
        m_subtitlePreferences.alwaysOverridePositionAndSize = value.toBool();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapSharpness:
        m_subtitlePreferences.bitmapSharpnessPercent = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleRecolorImages:
        m_subtitlePreferences.recolorImageSubtitles = value.toBool();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleReleaseBitmapMemory:
        m_subtitlePreferences.releaseBitmapMemory = value.toBool();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowEnabled:
        m_subtitlePreferences.bitmapShadowEnabled = value.toBool();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowCoreSize:
        m_subtitlePreferences.bitmapShadowCoreSize = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowCoreGrow:
        m_subtitlePreferences.bitmapShadowCoreGrow = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowCoreOpacity:
        m_subtitlePreferences.bitmapShadowCoreOpacityPercent = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadEnabled:
        m_subtitlePreferences.bitmapShadowSpreadEnabled = value.toBool();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadSize:
        m_subtitlePreferences.bitmapShadowSpreadSize = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadGrow:
        m_subtitlePreferences.bitmapShadowSpreadGrow = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadX:
        m_subtitlePreferences.bitmapShadowSpreadX = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadY:
        m_subtitlePreferences.bitmapShadowSpreadY = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowSpreadOpacity:
        m_subtitlePreferences.bitmapShadowSpreadOpacityPercent = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleBitmapShadowDither:
        m_subtitlePreferences.bitmapShadowDither = value.toBool();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleAllowInBlackBars:
        m_subtitlePreferences.allowSubtitlesInBlackBars = value.toBool();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::SubtitleHdrBrightness:
        m_subtitlePreferences.hdrBrightnessPercent = value.toInt();
        if (apply)
            applySubtitlePreferencesToPlayer();
        break;
    case SettingTarget::RedButton:
        m_redButtonAction = value.toString();
        break;
    case SettingTarget::GreenButton:
        m_greenButtonAction = value.toString();
        break;
    case SettingTarget::YellowButton:
        m_yellowButtonAction = value.toString();
        break;
    case SettingTarget::BlueButton:
        m_blueButtonAction = value.toString();
        break;
    case SettingTarget::MpvConfigMode:
        m_mpvConfigMode = value.toString();
        if (apply)
            applyMpvConfigPolicy();
        break;
    case SettingTarget::MpvConfigDirectory:
        m_mpvConfigDirectory = value.toString();
        if (apply)
            applyMpvConfigPolicy();
        break;
    }
}

void SettingsController::emitBatchSignals(const QVariantMap& values)
{
    bool subtitle = false;
    bool buttons = false;
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        const auto& spec = *findSettingSpec(it.key());
        switch (spec.target) {
        case SettingTarget::AudioFilters:
            emit audioFiltersChanged();
            break;
        case SettingTarget::RemoteControlTargetEnabled:
            emit remoteControlSettingsChanged();
            break;
        case SettingTarget::AudioDelay:
            emit audioDelayChanged();
            break;
        case SettingTarget::UiScale:
            emit appearanceChanged();
            break;
        default:
            break;
        }
        subtitle |= it.key().startsWith(QStringLiteral("subtitles/"));
        buttons |= QLatin1String(spec.group) == QLatin1String("Remote buttons");
    }
    if (subtitle) {
        emit subtitleSettingsChanged();
        emit subtitlePreviewChanged();
    }
    if (buttons)
        emit buttonRemapChanged();
}

void SettingsController::applyArtworkEncoding()
{
    if (!m_artwork || m_batchEffects)
        return;
    // "auto" is resolved here rather than in the schema so the stored value
    // stays portable: the same profile restored on a TV and on a desktop asks
    // each for the format that suits it.
    const QString format = m_artworkFormat == QLatin1String("auto")
        ? QString::fromLatin1(platformDefaultArtworkFormat())
        : m_artworkFormat;
    m_artwork->setArtworkEncoding(format, m_artworkWebpQuality, m_artworkJpegQuality);
}

void SettingsController::applyPlaybackPreferences()
{
    if (m_batchEffects)
        return;
    const qint64 manualBitrate
        = m_manualStreamingBitrate ? static_cast<qint64>(m_maxStreamingBitrateMbps) * 1'000'000 : 0;
    emit playbackPreferencesChanged(manualBitrate, m_unlimitedLocalBitrate, m_preferRemux, m_maxStreamingHeight);
}

void SettingsController::applySegmentPreferences()
{
    if (m_player)
        m_player->setAutoSkipSegments(m_values.value(QStringLiteral("playback/autoSkipIntro")).toBool(),
            m_values.value(QStringLiteral("playback/autoSkipCredits")).toBool());
}

void SettingsController::applyAudioDelayToPlayer()
{
    if (!m_player)
        return;
    m_player->setAudioDelayMs(qBound(-2000, m_automaticAudioDelayMs + m_audioDelayMs, 2000));
}

void SettingsController::updateAudioOutputRoute(const QString& output, int displayLatencyMs, int outputLatencyMs)
{
    const QString normalizedOutput = normalizedPlatformAudioRoute(output);
    const int automaticDelay = platformAutomaticAudioDelayMs(normalizedOutput, displayLatencyMs, outputLatencyMs);
    const bool outputChanged = normalizedOutput != m_currentAudioOutput;
    const bool automaticDelayChanged = automaticDelay != m_automaticAudioDelayMs;
    const bool displayLatencyChanged = displayLatencyMs != m_displayLatencyMs;
    if (!outputChanged && !automaticDelayChanged && !displayLatencyChanged)
        return;

    qInfo() << "app: audio output" << normalizedOutput << "display latency" << displayLatencyMs << "ms; output latency"
            << outputLatencyMs << "ms; automatic delay" << automaticDelay << "ms";

    m_currentAudioOutput = normalizedOutput;
    m_automaticAudioDelayMs = automaticDelay;
    m_displayLatencyMs = displayLatencyMs;
    if (outputChanged) {
        m_audioOutputLoadGeneration.invalidate();
        m_audioDelayMs = 0;
        m_values.insert(QStringLiteral("settings/audioDelayMs"), m_audioDelayMs);
    }
    applyAudioDelayToPlayer();

    emit audioOutputDeviceChanged();
    if (outputChanged) {
        emit settingChanged(QStringLiteral("settings/audioDelayMs"));
        emit settingsValuesChanged();
        emit audioDelayChanged();
        if (m_localSettingsLoaded && platformUsesPerOutputAudioDelay())
            loadCurrentAudioDelay();
    }
}

void SettingsController::loadCurrentAudioDelay()
{
    if (!platformUsesPerOutputAudioDelay())
        return;
    const QString output = normalizedPlatformAudioRoute(m_currentAudioOutput);
    const auto token = m_audioOutputLoadGeneration.next();
    Async::runLatest(
        this, m_database->loadSettingAsync(platformAudioDelayStorageKey(output), QStringLiteral("0")),
        m_audioOutputLoadGeneration, token,
        [this, output](const QString& stored) {
            const SettingSpec& spec = specForKey("settings/audioDelayMs");
            applyLoadedAudioDelay(output, normalizedSettingValue(spec, stored).toInt());
        },
        [](const std::exception_ptr& error) {
            qWarning() << "app: failed to load per-output audio delay trim:" << exceptionMessage(error);
        },
        "load per-output audio delay trim");
}

void SettingsController::applyLoadedAudioDelay(const QString& output, int delayMs)
{
    if (normalizedPlatformAudioRoute(output) != m_currentAudioOutput)
        return;

    m_audioDelayMs = delayMs;
    m_values.insert(QStringLiteral("settings/audioDelayMs"), delayMs);
    applyAudioDelayToPlayer();
    qInfo() << "app: loaded audio delay trim for" << m_currentAudioOutput << delayMs << "ms; automatic"
            << m_automaticAudioDelayMs << "ms; effective"
            << qBound(-2000, m_automaticAudioDelayMs + m_audioDelayMs, 2000) << "ms";
    emit settingChanged(QStringLiteral("settings/audioDelayMs"));
    emit settingsValuesChanged();
    emit audioDelayChanged();
}

void SettingsController::applyMpvConfigPolicy()
{
    const MpvConfigPolicy policy = validatedPlatformMpvConfigPolicy(m_mpvConfigMode, m_mpvConfigDirectory);
    if (policy.valid && m_player)
        m_player->setMpvConfigPolicy(policy);
}

void SettingsController::applySubtitlePreferencesToPlayer()
{
    if (m_batchEffects)
        return;
    const bool hadPreview = m_subtitlePreview.has_value();
    m_subtitlePreview.reset();
    if (m_player)
        m_player->setSubtitlePreferences(m_subtitlePreferences);
    if (hadPreview)
        emit subtitlePreviewChanged();
}

} // namespace Spool
