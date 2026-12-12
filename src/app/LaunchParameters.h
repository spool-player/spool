#pragma once

#include <QMap>
#include <QString>
#include <QStringList>

namespace Spool {

// What one command-line entry contributes to the environment as a launch
// parameter. On webOS the application manager passes a launch's `params` as a
// JSON object in argv, and any app on the set can launch Spool with any params,
// so only the documented opt-ins are applied; every other key is ignored.
struct LaunchParameters {
    // Keys to set, with their non-empty values.
    QMap<QString, QString> accepted;
    // Keys that were offered but are not launch parameters. Log the name only,
    // never the value.
    QStringList ignored;
};

// Reads `{"parameters": {...}}`, `{"params": {...}}` or a bare object. Any
// other argument contributes nothing.
LaunchParameters parseLaunchParameters(const QString& argument);

} // namespace Spool
