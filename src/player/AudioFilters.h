#pragma once

#include <QJsonObject>
#include <QList>
#include <QStringList>

#include <optional>

namespace Spool::AudioFilters {

inline constexpr auto ProfileKey = "settings/audioFilters";
inline constexpr auto NightModeId = "083f48cb-e8cf-4c4e-a155-c3d256a42ef2";
inline constexpr auto SpeakerEqId = "698291ea-a691-47f1-a50c-34fa63742527";
inline constexpr qsizetype MaximumProfileBytes = 20 * 1024;

struct Filter {
    QString id;
    QString name;
    QString description;
    QString author;
    QString version;
    QStringList tags;
    QString chain;
    QString finalizer;
    bool enabled = false;
    bool starred = false;

    QJsonObject definition() const;
    QJsonObject toJson() const;
    static std::optional<Filter> fromDefinition(const QJsonObject& definition, QString& error);
};

using Profile = QList<Filter>;

QString validateChain(const QString& chain);
QString validateProfile(const Profile& filters);
Profile defaults(bool legacyNightMode = false);
QString encodeProfile(const Profile& filters);
std::optional<Profile> decodeProfile(const QString& json, QString& error);
QString activeChain(const Profile& filters);

} // namespace Spool::AudioFilters
