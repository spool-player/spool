#include "LaunchParameters.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QVariant>

namespace Spool {

namespace {

    // The documented automation opt-in (docs/debug/lifecycle-diagnostics.md).
    // Never add credential, TLS, path, loader or Qt variables: whoever launches
    // the app chooses these values.
    bool isLaunchParameter(const QString& key)
    {
        return key == QLatin1String("SPOOL_AUTOMATION_PORT") || key == QLatin1String("SPOOL_AUTOMATION_INSTANCE");
    }

} // namespace

LaunchParameters parseLaunchParameters(const QString& argument)
{
    LaunchParameters result;
    if (!argument.startsWith(QLatin1Char('{')) || !argument.endsWith(QLatin1Char('}')))
        return result;
    const QJsonDocument document = QJsonDocument::fromJson(argument.toUtf8());
    if (!document.isObject())
        return result;
    const QJsonObject object = document.object();
    const QJsonObject parameters = object.contains(QStringLiteral("parameters"))
        ? object.value(QStringLiteral("parameters")).toObject()
        : (object.contains(QStringLiteral("params")) ? object.value(QStringLiteral("params")).toObject() : object);
    for (auto it = parameters.begin(); it != parameters.end(); ++it) {
        if (!isLaunchParameter(it.key())) {
            result.ignored.append(it.key());
            continue;
        }
        const QString value = it.value().toVariant().toString();
        if (!value.isEmpty())
            result.accepted.insert(it.key(), value);
    }
    return result;
}

} // namespace Spool
