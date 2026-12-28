#include "ProviderCapabilityContract.h"

#include <QRegularExpression>

#include <algorithm>
#include <iterator>
#include <stdexcept>

namespace Spool::ProviderCapabilityContract {
namespace {
    constexpr const char *kCapabilities[] = {
        "search",
        "searchItemTypes",
        "browserDownload",
        "userState",
        "reporting",
        "segments",
        "groupPlayback",
        "remoteControl",
        "streamQuality",
        "trickplay",
        "speedTest",
        "downloads",
        "downloadTranscode",
        "discovery",
        "artworkOwners",
        "suggestions",
        "playbackPreferences",
        "settingsStorage",
        "itemActions",
        "collectionEditing",
        "playbackQueueReporting",
        "remoteTargets",
        "httpMetadata",
        "originGrants",
        "lanProbe",
        "accountActivation",
        "liveTv",
    };

    // Every name a host knew before installs recorded what was approved.
    // Frozen: a name added to kCapabilities never belongs here, because no
    // viewer agreed to it when such a host installed the package.
    constexpr const char *kBeforeApprovalRecords[] = {
        "search",
        "userState",
        "reporting",
        "segments",
        "groupPlayback",
        "remoteControl",
        "streamQuality",
        "trickplay",
        "speedTest",
        "downloads",
        "downloadTranscode",
        "discovery",
        "artworkOwners",
        "suggestions",
        "playbackPreferences",
        "settingsStorage",
        "itemActions",
        "collectionEditing",
        "playbackQueueReporting",
        "remoteTargets",
        "httpMetadata",
        "originGrants",
        "lanProbe",
        "accountActivation",
        "liveTv",
    };

    template <qsizetype Size> bool contains(const char *const (&names)[Size], const QString& name)
    {
        return std::any_of(std::begin(names), std::end(names),
            [&name](const char *candidate) { return name == QLatin1String(candidate); });
    }
} // namespace

bool known(const QString& name)
{
    return contains(kCapabilities, name);
}

bool knownBeforeApprovalRecords(const QString& name)
{
    return contains(kBeforeApprovalRecords, name);
}

bool wellFormed(const QString& name)
{
    static const QRegularExpression pattern(QStringLiteral("\\A[a-z][A-Za-z0-9]{0,47}\\z"));
    return pattern.match(name).hasMatch();
}

qsizetype capabilityCount()
{
    return static_cast<qsizetype>(std::size(kCapabilities));
}

QVariantMap declarations(const QStringList& names)
{
    if (names.size() > static_cast<qsizetype>(std::size(kCapabilities)))
        throw std::runtime_error("invalid_capabilities");
    QVariantMap result;
    for (const QString& name : names) {
        if (!known(name) || result.contains(name))
            throw std::runtime_error("invalid_capabilities");
        result.insert(name, true);
    }
    return result;
}

void validateOptional(const QStringList& optional, const QStringList& required)
{
    if (optional.size() > maximumNames)
        throw std::runtime_error("invalid_capabilities");
    for (qsizetype i = 0; i < optional.size(); ++i) {
        if (!wellFormed(optional[i]) || required.contains(optional[i]) || optional.indexOf(optional[i]) != i)
            throw std::runtime_error("invalid_capabilities");
    }
}

QVariantMap decodeOffers(const QVariant& value)
{
    if (value.metaType().id() != QMetaType::QVariantMap)
        throw std::runtime_error("invalid_capabilities");
    const QVariantMap offers = value.toMap();
    if (offers.size() > maximumNames)
        throw std::runtime_error("invalid_capabilities");
    QVariantMap decoded;
    for (auto it = offers.cbegin(); it != offers.cend(); ++it) {
        // A name only a newer host knows says nothing about the ones this host does.
        if (!known(it.key()))
            continue;
        if (it.value().metaType().id() != QMetaType::Bool)
            throw std::runtime_error("invalid_capabilities");
        decoded.insert(it.key(), it.value());
    }
    return decoded;
}

QVariantMap intersect(const QVariantMap& declarations, const QVariantMap& offers)
{
    const QVariantMap decoded = decodeOffers(offers);
    QVariantMap result;
    for (auto it = declarations.cbegin(); it != declarations.cend(); ++it) {
        if (it.value().metaType().id() == QMetaType::Bool && it.value().toBool() && decoded.value(it.key()).toBool())
            result.insert(it.key(), true);
    }
    return result;
}

QString operationCapability(const QString& operation)
{
    struct Mapping {
        const char *operation;
        const char *capability;
    };
    static constexpr Mapping mappings[] = {
        { "search", "search" },
        { "favorite", "userState" },
        { "played", "userState" },
        { "progress", "userState" },
        { "pastPlays", "userState" },
        { "report", "reporting" },
        { "segments", "segments" },
        { "groups", "groupPlayback" },
        { "groupCreate", "groupPlayback" },
        { "groupJoin", "groupPlayback" },
        { "groupLeave", "groupPlayback" },
        { "groupSend", "groupPlayback" },
        { "clock", "groupPlayback" },
        { "browserDownload", "browserDownload" },
        { "download", "downloads" },
        { "discover", "discovery" },
        { "speedTest", "speedTest" },
        { "suggestions", "suggestions" },
        { "preferencesRead", "playbackPreferences" },
        { "preferencesWrite", "playbackPreferences" },
        { "dataInfo", "settingsStorage" },
        { "dataRead", "settingsStorage" },
        { "dataWrite", "settingsStorage" },
        { "dataDelete", "settingsStorage" },
        { "itemActions", "itemActions" },
        { "collectionInfo", "collectionEditing" },
        { "collectionEntries", "collectionEditing" },
        { "collectionRemove", "collectionEditing" },
        { "collectionMove", "collectionEditing" },
        { "remoteTargets", "remoteTargets" },
        { "remoteConnect", "remoteTargets" },
        { "remoteState", "remoteTargets" },
        { "remoteQueue", "remoteTargets" },
        { "remoteCommand", "remoteTargets" },
        { "discoverMore", "lanProbe" },
        { "activate", "accountActivation" },
        { "channels", "liveTv" },
        { "guide", "liveTv" },
        { "onNow", "liveTv" },
        { "guideRange", "liveTv" },
    };
    for (const Mapping& mapping : mappings) {
        if (operation == QLatin1String(mapping.operation))
            return QString::fromLatin1(mapping.capability);
    }
    return {};
}

} // namespace Spool::ProviderCapabilityContract
