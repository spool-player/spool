#include "diagnostics/Diagnostics.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThread>

#include <iostream>

namespace {

using SpoolTests::require;
namespace Diagnostics = Spool::Diagnostics;
namespace Report = Spool::Diagnostics::Report;

QJsonObject find(const QJsonArray& rows, const QString& key, const QString& value)
{
    for (const QJsonValue& row : rows) {
        if (row.toObject().value(key).toString() == value)
            return row.toObject();
    }
    return {};
}

// Rows shaped like ProviderRegistry::modules(), accounts() and
// ProviderStore::installedProviders(), carrying the identifying fields the
// real rows do, seeded with strings the report must never contain.
QVariantList fixtureModules()
{
    return {
        QVariantMap { { "id", "com.example.media" }, { "name", "Den Plex" }, { "version", "0.2.21" },
            { "publisher", "alex@example.com" }, { "homepage", "https://media.lan:8096/home" },
            { "iconUrl", "file:///home/alex/providers/icon.png" }, { "failed", false } },
        QVariantMap { { "id", "com.example.addon" }, { "name", "Example Add-on" }, { "version", "1.4.0-beta.2" },
            { "failed", true } },
        QVariantMap { { "id", "Den Plex" }, { "version", "/home/alex/v" }, { "failed", false } },
    };
}

QVariantList fixtureAccounts()
{
    const QVariantMap issue { { "code", "libraries_failing" }, { "severity", "warning" },
        { "summary", "Secret Title would not load from media.lan" },
        { "details", QStringList { "Libraries: tok_ABCDEF1234567890 /home/alex/Movies" } }, { "action", "retry" },
        { "actionLabel", "Den Plex" } };
    return {
        QVariantMap { { "id", "1a2b3c4d:alex" }, { "moduleId", "com.example.media" }, { "label", "Den Plex" },
            { "detail", "alex@example.com" }, { "address", "media.lan:8096" }, { "profileSet", "media.lan:8096" },
            { "providerName", "Den Plex" }, { "running", true }, { "needsSignIn", false },
            { "connectionState", "active" }, { "errorText", "Could not open /home/alex/Movies/Secret Title.mkv" },
            { "issues",
                QVariantList { issue,
                    QVariantMap { { "code", "Token tok_ABCDEF1234567890" }, { "severity", "critical" },
                        { "summary", "alex@example.com" } },
                    QVariantMap { { "code", "sign_in_required" }, { "severity", "error" } },
                    QVariantMap { { "code", "connection_failed" }, { "severity", "error" } },
                    QVariantMap { { "code", "fifth_issue" }, { "severity", "info" } } } } },
        QVariantMap { { "id", "1a2b3c4d:sam" }, { "moduleId", "com.example.media" }, { "label", "Den Plex" },
            { "running", false }, { "needsSignIn", true }, { "connectionState", "failed" } },
        QVariantMap { { "id", "5e6f7a8b:x" }, { "moduleId", "com.example.media" }, { "running", false },
            { "needsSignIn", false }, { "connectionState", "failed" } },
        QVariantMap { { "id", "9c0d1e2f:y" }, { "moduleId", "com.example.addon" }, { "label", "alex@example.com" },
            { "running", false }, { "needsSignIn", false }, { "connectionState", "starting" } },
    };
}

QVariantList fixtureInstalled()
{
    return {
        QVariantMap { { "id", "com.example.media" }, { "provenance", "official" } },
        QVariantMap { { "id", "com.example.addon" }, { "provenance", "https://media.lan/feed" } },
    };
}

void registerFixtureSections()
{
    Report::setSection(QStringLiteral("providers"),
        [] { return Report::providers(fixtureModules(), fixtureAccounts(), fixtureInstalled()); });
    Report::setSection(QStringLiteral("updates"), [] { return Report::updates(QStringLiteral("ask"), 2); });
    Report::setSection(QStringLiteral("accountIssues"), [] { return Report::accountIssues(fixtureAccounts()); });
}

void testUptimeWithoutOptIn()
{
    qunsetenv("SPOOL_DIAGNOSTICS");
    QElapsedTimer waited;
    waited.start();
    while (Report::build().value(QStringLiteral("uptimeSeconds")).toInteger() < 1 && waited.elapsed() < 3000)
        QThread::msleep(50);
    const QJsonObject report = Report::build();
    require(!report.value(QStringLiteral("diagnosticsOptIn")).toBool(), "the test must run without the opt-in");
    require(report.value(QStringLiteral("uptimeSeconds")).toInteger() >= 1,
        "uptime must count from process start without SPOOL_DIAGNOSTICS");
}

// Cancelled and superseded calls are ordinary browsing, not failures, and
// must not fill the tallies or push real codes out of them.
void testOutcomesThatAreNotErrors()
{
    for (const char *outcome : { "cancelled", "action_cancelled", "install_cancelled", "playback_cancelled",
             "download_cancelled", "source_changed", "source_removed", "runtime_shutdown", "account_locked" }) {
        Diagnostics::userError(QString::fromLatin1(outcome));
        Report::recordProviderError(QStringLiteral("com.example.media"), QString::fromLatin1(outcome));
    }
    const QJsonObject report = Report::build();
    require(report.value(QStringLiteral("errorCategories")).toArray().isEmpty(),
        "cancelled and superseded calls are not counted as shown errors");
    require(report.value(QStringLiteral("providerErrors")).toArray().isEmpty(),
        "cancelled and superseded calls are not counted as provider errors");
    Report::recordProviderError(QStringLiteral("com.example.media"), QStringLiteral("script_interrupted"));
    require(Report::build().value(QStringLiteral("providerErrors")).toArray().size() == 1,
        "a script stopped for its CPU budget is still a provider error");
}

void testErrorCategories()
{
    Diagnostics::userError(QStringLiteral("operation_timeout"));
    Diagnostics::userError(QStringLiteral("operation_timeout"));
    Diagnostics::userError(QStringLiteral("connection refused"));
    Diagnostics::userError(QStringLiteral("decoder_error"), Spool::UserErrorFormatter::Context::Playback);
    Diagnostics::userError(QStringLiteral("something odd happened"));
    Diagnostics::userError(QStringLiteral("   "));
    const QJsonArray categories = Report::build().value(QStringLiteral("errorCategories")).toArray();
    require(find(categories, "category", "timeout").value("count").toInteger() == 2, "timeouts are counted");
    require(find(categories, "category", "unreachable").value("count").toInteger() == 1, "unreachable is counted");
    require(find(categories, "category", "playback").value("count").toInteger() == 1, "playback is counted");
    require(find(categories, "category", "other").value("count").toInteger() == 1, "unknown text counts as other");
    require(categories.size() == 4, "a blank error is not shown, so it is not counted");
    require(find(categories, "category", "timeout").contains("lastSecondsAgo"), "entries say how long ago");
    require(categories.first().toObject().value("category") == QLatin1String("other"), "the newest error leads");

    // The tally itself is bounded, whatever the vocabulary grows to.
    Report::Tally tally(Report::kMaxErrorCategories);
    for (int index = 0; index < Report::kMaxErrorCategories + 1; ++index)
        tally.record(QStringLiteral("category_%1").arg(index), {}, index);
    require(tally.entries().size() == Report::kMaxErrorCategories, "a 17th category must not grow the tally");
}

void testProviderErrorBoundsAndSanitising()
{
    for (int index = 0; index < Report::kMaxProviderErrors; ++index)
        Report::recordProviderError(
            QStringLiteral("com.example.media"), QStringLiteral("failure_") + QChar(QLatin1Char('a' + index)));
    // failure_a is seen again, so failure_b is now the least recently recorded.
    Report::recordProviderError(QStringLiteral("com.example.media"), QStringLiteral("failure_a"));
    Report::recordProviderError(QStringLiteral("com.example.media"), QStringLiteral("failure_new"));
    QJsonArray errors = Report::build().value(QStringLiteral("providerErrors")).toArray();
    require(errors.size() == Report::kMaxProviderErrors, "a 25th provider error must not grow the tally");
    require(find(errors, "code", "failure_b").isEmpty(), "the least recently recorded provider error is dropped");
    require(find(errors, "code", "failure_a").value("count").toInteger() == 2, "a repeated provider error is kept");
    require(errors.first().toObject().value("code") == QLatin1String("failure_new"), "the newest error leads");

    // Every unsafe code lands on the one provider_error entry of a fresh provider.
    const QStringList unsafe { QStringLiteral("https://media.lan:8096/Items"), QStringLiteral("auth required"),
        QStringLiteral("Auth_Required"), QStringLiteral("a_code_that_is_far_longer_than_the_limit_allows"),
        QStringLiteral("error_12345"), QStringLiteral("_leading"), QStringLiteral("x"), QString() };
    for (const QString& code : unsafe)
        Report::recordProviderError(QStringLiteral("com.example.safe"), code);
    for (const char *code : { "auth_required", "http_404" })
        Report::recordProviderError(QStringLiteral("com.example.safe"), QString::fromLatin1(code));
    errors = Report::build().value(QStringLiteral("providerErrors")).toArray();
    int safeEntries = 0;
    for (const QJsonValue& value : errors) {
        const QJsonObject row = value.toObject();
        if (row.value("provider") != QLatin1String("com.example.safe"))
            continue;
        ++safeEntries;
        const QString code = row.value("code").toString();
        require(code == QLatin1String("provider_error") || code == QLatin1String("auth_required")
                || code == QLatin1String("http_404"),
            qPrintable(QStringLiteral("an unsafe code was kept: ") + code));
        if (code == QLatin1String("provider_error"))
            require(row.value("count").toInteger() == unsafe.size(), "every unsafe code counts as provider_error");
    }
    require(safeEntries == 3, "safe codes are kept as they are");

    Report::recordProviderError(QStringLiteral("Den Plex"), QStringLiteral("auth_required"));
    errors = Report::build().value(QStringLiteral("providerErrors")).toArray();
    require(errors.first().toObject().value("provider") == QLatin1String("unknown"),
        "an id that is not a package id is not copied");
}

void testSections()
{
    QJsonObject report = Report::build();
    require(report.value(QStringLiteral("providers")).toArray().isEmpty()
            && report.value(QStringLiteral("updates")).toObject().isEmpty()
            && report.value(QStringLiteral("accountIssues")).toArray().isEmpty(),
        "missing sections report as empty");

    registerFixtureSections();
    Report::setSection(QStringLiteral("servers"), [] { return QJsonValue(QStringLiteral("media.lan")); });
    report = Report::build();
    require(!report.contains(QStringLiteral("servers")), "only the documented sections are taken");

    const QJsonArray providers = report.value(QStringLiteral("providers")).toArray();
    require(providers.size() == 3, "every installed provider is listed");
    const QJsonObject media = find(providers, "id", "com.example.media");
    require(media.value("version") == QLatin1String("0.2.21") && media.value("channel") == QLatin1String("official")
            && media.value("state") == QLatin1String("ok"),
        "a provider reports its version, channel and state");
    const QJsonObject accounts = media.value("accounts").toObject();
    require(accounts.value("total").toInt() == 3 && accounts.value("running").toInt() == 1
            && accounts.value("needsSignIn").toInt() == 1 && accounts.value("failed").toInt() == 1,
        "account counts split running, sign-in and failed");
    const QJsonObject addon = find(providers, "id", "com.example.addon");
    require(addon.value("version") == QLatin1String("1.4.0-beta.2") && addon.value("state") == QLatin1String("stopped")
            && addon.value("channel") == QLatin1String("unknown"),
        "a stopped provider with an unknown channel says so");
    require(find(providers, "id", "unknown").value("version") == QLatin1String("unknown"),
        "an invalid id and version are not copied");

    const QJsonObject updates = report.value(QStringLiteral("updates")).toObject();
    require(updates.value("policy") == QLatin1String("ask") && updates.value("pending").toInt() == 2
            && updates.keys() == QStringList({ "pending", "policy" }),
        "updates report the policy and pending count");
    require(Report::updates({}, 0).toObject().value("policy") == QLatin1String("auto"), "unset policy is the default");
    const QJsonObject odd = Report::updates(QStringLiteral("media.lan"), -3).toObject();
    require(odd.value("policy") == QLatin1String("other") && odd.value("pending").toInt() == 0,
        "an unknown policy is not copied");

    const QJsonArray issues = report.value(QStringLiteral("accountIssues")).toArray();
    require(issues.size() == 1, "only providers with account issues are listed");
    const QJsonObject mediaIssues = issues.first().toObject();
    require(mediaIssues.value("provider") == QLatin1String("com.example.media"), "issues name the provider id");
    const QJsonArray list = mediaIssues.value("issues").toArray();
    require(list.size() == Report::kMaxIssuesPerAccount, "at most four issues per account");
    require(list.at(0).toObject() == QJsonObject({ { "code", "libraries_failing" }, { "severity", "warning" } }),
        "an issue is its code and severity only");
    require(list.at(1).toObject() == QJsonObject({ { "code", "issue" }, { "severity", "unknown" } }),
        "an unsafe code and severity are not copied");
    require(Report::accountIssues({ QVariantMap { { "moduleId", "com.example.media" } } }).toArray().isEmpty(),
        "rows without an issues list add nothing");
}

void testPrivacy()
{
    registerFixtureSections();
    Diagnostics::userError(
        QStringLiteral("GET https://media.lan:8096/Items/Secret%20Title?api_key=tok_ABCDEF1234567890 timed out"));
    Diagnostics::userError(QStringLiteral("Could not open /home/alex/Movies/Secret Title.mkv for Den Plex"));
    Report::recordProviderError(QStringLiteral("com.example.media"), QStringLiteral("token tok_ABCDEF1234567890"));
    Report::recordProviderError(
        QStringLiteral("com.example.media"), QStringLiteral("/home/alex/Movies/Secret Title.mkv"));
    Report::recordProviderError(QStringLiteral("alex@example.com"), QStringLiteral("media.lan"));

    const QString text = Diagnostics::supportReportPreview();
    for (const char *secret : { "Den Plex", "media.lan", "8096", "alex@example.com", "alex", "Secret Title",
             "tok_ABCDEF", "/home", "Movies", "api_key", "https", ".mkv" })
        require(!text.contains(QLatin1String(secret), Qt::CaseInsensitive),
            qPrintable(QStringLiteral("the report leaked: ") + QLatin1String(secret)));

    // The key allowlist itself is owned by diagnostic-redaction.
    const QJsonObject report = QJsonDocument::fromJson(text.toUtf8()).object();
    require(report.value(QStringLiteral("schemaVersion")).toInt() == 2, "the schema version is 2");
    require(report.value(QStringLiteral("disclosure"))
                .toString()
                .contains(QStringLiteral("the ids and versions of installed providers")),
        "the disclosure names the provider data");
}

} // namespace

SPOOL_TEST_MAIN("support-report")
{
    QCoreApplication app(argc, argv);
    testUptimeWithoutOptIn();
    testOutcomesThatAreNotErrors();
    testErrorCategories();
    testProviderErrorBoundsAndSanitising();
    testSections();
    testPrivacy();
    Report::clearSections();
    std::cout << "Support report uptime, tallies, sanitising, sections and privacy checks passed\n";
    return EXIT_SUCCESS;
}
