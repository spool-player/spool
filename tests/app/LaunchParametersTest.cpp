#include "app/LaunchParameters.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>

using namespace Spool;

namespace {

using SpoolTests::require;

const QString kHostile = QStringLiteral(R"("SPOOL_AUTOMATION_PORT":"0","SPOOL_AUTOMATION_INSTANCE":"measure",)"
                                        R"("LD_PRELOAD":"/tmp/x.so","SSL_CERT_FILE":"/tmp/ca.pem",)"
                                        R"("SPOOL_CREDENTIAL_STORE_DIR":"/tmp/steal","QT_QPA_PLATFORM":"offscreen")");

void requireOnlyAutomation(const LaunchParameters& launch, const char *shape)
{
    const QMap<QString, QString> expected { { QStringLiteral("SPOOL_AUTOMATION_PORT"), QStringLiteral("0") },
        { QStringLiteral("SPOOL_AUTOMATION_INSTANCE"), QStringLiteral("measure") } };
    require(launch.accepted == expected, shape);
    QStringList ignored = launch.ignored;
    ignored.sort();
    require(ignored
            == QStringList { QStringLiteral("LD_PRELOAD"), QStringLiteral("QT_QPA_PLATFORM"),
                QStringLiteral("SPOOL_CREDENTIAL_STORE_DIR"), QStringLiteral("SSL_CERT_FILE") },
        "every key outside the allowlist is reported as ignored, by name");
}

} // namespace

SPOOL_TEST_MAIN("launch-parameters")
{
    QCoreApplication app(argc, argv);

    requireOnlyAutomation(parseLaunchParameters(QLatin1Char('{') + kHostile + QLatin1Char('}')),
        "a bare object applies only the automation opt-in");
    requireOnlyAutomation(parseLaunchParameters(QStringLiteral(R"({"id":"com.sachk.spool","params":{)") + kHostile
                              + QStringLiteral("}}")),
        "an application-manager `params` object applies only the automation opt-in");
    requireOnlyAutomation(parseLaunchParameters(QStringLiteral(R"({"parameters":{)") + kHostile + QStringLiteral("}}")),
        "a `parameters` object applies only the automation opt-in");

    const LaunchParameters numeric = parseLaunchParameters(QStringLiteral(R"({"SPOOL_AUTOMATION_PORT":4567})"));
    require(numeric.accepted.value(QStringLiteral("SPOOL_AUTOMATION_PORT")) == QStringLiteral("4567"),
        "a numeric port is applied as its decimal string");
    const LaunchParameters empty = parseLaunchParameters(QStringLiteral(R"({"SPOOL_AUTOMATION_INSTANCE":""})"));
    require(empty.accepted.isEmpty() && empty.ignored.isEmpty(), "an empty value sets nothing");

    for (const QString& argument : { QStringLiteral("--instance"), QStringLiteral("{not json}"),
             QStringLiteral(R"(["SPOOL_AUTOMATION_PORT"])"), QStringLiteral(R"(x{"SPOOL_AUTOMATION_PORT":"0"})") }) {
        const LaunchParameters none = parseLaunchParameters(argument);
        require(
            none.accepted.isEmpty() && none.ignored.isEmpty(), "an argument that is not a JSON object sets nothing");
    }
    return 0;
}
