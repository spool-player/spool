#pragma once

#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QStringList>

#include <optional>

namespace Spool::AudioFilters {

inline constexpr auto ProfileKey = "settings/audioFilters";
inline constexpr auto NightModeId = "083f48cb-e8cf-4c4e-a155-c3d256a42ef2";
inline constexpr auto SpeakerEqId = "698291ea-a691-47f1-a50c-34fa63742527";
inline constexpr auto G2Id = "098a6bcd-b337-4989-b3c1-ac7be0f7e231";
// Library and device documents carry it as stamped parts within 64 KiB each.
inline constexpr qsizetype MaximumProfileBytes = 48 * 1024;
inline constexpr qsizetype MaximumChains = 64;
inline constexpr qsizetype MaximumOutputStacks = 32;

struct Filter {
    QString id;
    QString name;
    QString description;
    QString author;
    QString version;
    QStringList tags;
    QString chain;
    QString finalizer;
    bool starred = false;

    QJsonObject definition() const;
    QJsonObject toJson() const;
    static std::optional<Filter> fromDefinition(const QJsonObject& definition, QString& error);
};

struct StackEntry {
    QString id;
    bool enabled = false;
};

struct Stack {
    QString description;
    QList<StackEntry> entries;
};

struct Profile {
    QList<Filter> filters;
    Stack defaultStack;
    QMap<QString, Stack> outputs;

    const Stack& stack(const QString& output = {}) const;
    const Filter *find(const QString& id) const;
};

QStringList chainSteps(const QString& chain);
QString validateChain(const QString& chain);
QString validateProfile(const Profile& profile);
// Disables, in stack order, enabled rows that would take their stack past the
// gain or step budget, and keeps the rows. Rows naming no chain are left as
// they are. Returns a note per disabled row; `output` is empty for the
// default stack.
struct BudgetNote {
    QString output;
    QString id;
    QString reason;
};
QList<BudgetNote> disableOverBudget(Profile& profile);
Profile defaults(bool legacyNightMode = false);
QString encodeProfile(const Profile& profile);
// `saved` with what changed between the encoded profiles `before` and `now`
// (SavedChanges), or `now` when the two do not fit together.
QString applyChanges(const QString& saved, const QString& before, const QString& now);
std::optional<Profile> decodeProfile(const QString& json, QString& error);
QString outputKey(const QString& device);
struct ActiveChain {
    QString processing;
    QString finalizers;

    QString graph(
        const QString& mpvOutputLayout = {}, const std::optional<QString>& mixerOutputLayout = std::nullopt) const;
    bool operator==(const ActiveChain&) const = default;
};

ActiveChain composeStack(const Profile& profile, const QString& output = {});
QString activeChain(const Profile& profile, const QString& output = {});

} // namespace Spool::AudioFilters
