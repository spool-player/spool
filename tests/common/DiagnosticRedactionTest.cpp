#include "diagnostics/Diagnostics.h"
#include "media/MediaTypes.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <cstdlib>
#include <iostream>

using Spool::sanitizedDiagnosticUrl;
using Spool::sanitizedLogMessage;

namespace {

using SpoolTests::require;

} // namespace

SPOOL_TEST_MAIN("diagnostic-redaction")
{
    QCoreApplication app(argc, argv);
    const QString query = sanitizedDiagnosticUrl(
        QStringLiteral("https://server/QuickConnect/Connect?SeCrEt=first%26TOKEN%3Dsecond&api_key=third"));
    require(!query.contains(QStringLiteral("first")), "mixed-case query secret should be removed");
    require(!query.contains(QStringLiteral("second")), "URL-encoded duplicate token should be removed");
    require(!query.contains(QStringLiteral("third")), "duplicate API key should be removed");
    require(query == QStringLiteral("<redacted:url>"), "untrusted URL components are removed together");

    const QString headers
        = sanitizedDiagnosticUrl(QStringLiteral("Authorization: Bearer auth-secret\nX-Emby-Token=header-secret"));
    require(!headers.contains(QStringLiteral("auth-secret")), "authorization value should be removed");
    require(!headers.contains(QStringLiteral("header-secret")), "token header should be removed");
    const QString plex = sanitizedDiagnosticUrl(QStringLiteral(
        "https://server.plex.direct:32400/start.m3u8?X-Plex-Token=first%2Fsecret&token=second%2Bsecret"));
    require(!plex.contains(QStringLiteral("first")) && !plex.contains(QStringLiteral("second"))
            && !plex.contains(QStringLiteral("secret")),
        "Plex and percent-encoded URL credentials must be fully removed by default");
    require(!sanitizedDiagnosticUrl(QStringLiteral("X-Plex-Token: plex-header-secret"))
                .contains(QStringLiteral("plex-header-secret")),
        "Plex token headers must be removed");

    const QString json = sanitizedDiagnosticUrl(
        QStringLiteral(R"({"Password":"json-password","access_TOKEN":"json-token","Code":"123456"})"));
    require(!json.contains(QStringLiteral("json-password")), "JSON password should be removed");
    require(!json.contains(QStringLiteral("json-token")), "mixed-case JSON token should be removed");
    require(!json.contains(QStringLiteral("123456")), "Quick Connect code should be removed");

    // Error codes from the snake_case vocabulary name a failure; any other code value stays private.
    const QString failure = sanitizedLogMessage(
        QStringLiteral(R"({"addon":"Films","code":"http_404","operation":"browse"} code=redirect_origin_not_allowed)"));
    require(failure.contains(QStringLiteral(R"("code":"http_404")"))
            && failure.contains(QStringLiteral("code=redirect_origin_not_allowed")),
        "provider error codes survive log redaction");
    require(sanitizedLogMessage(failure) == failure, "an error code survives both log boundaries");
    for (const QString& secret :
        { QStringLiteral("a1b2c3d4e5f6a7b8c9d0e1f2a3b4c5d6"), QStringLiteral("7KQ2"), QStringLiteral("abc-def"),
            QStringLiteral("http_404_deadbeef0042"), QStringLiteral("x").repeated(42), QStringLiteral("pin_4821") }) {
        require(!sanitizedLogMessage(QStringLiteral(R"({"code":"%1"})").arg(secret)).contains(secret)
                && !sanitizedLogMessage(QStringLiteral("code=%1 status=200").arg(secret)).contains(secret),
            "a code value outside the error vocabulary is still redacted");
    }
    require(!sanitizedLogMessage(QStringLiteral(R"({"pin":"http_404","otp":"network_error"})")).contains("http_404")
            && !sanitizedLogMessage(QStringLiteral(R"({"pin":"http_404","otp":"network_error"})")).contains("network"),
        "other credential names never let a value through");
    require(Spool::isDiagnosticErrorCode(u"reason", u"network_error")
            && Spool::isDiagnosticErrorCode(u"error", u"http_404") && !Spool::isDiagnosticErrorCode(u"pin", u"http_404")
            && !Spool::isDiagnosticErrorCode(u"code", u"Http_404"),
        "only code, reason and error fields with a lowercase snake_case value are error codes");

    const QString personal = sanitizedLogMessage(QStringLiteral(
        R"(serverUrl=https://media.example:8096 userName=Alice title="Recognisable Show" itemId=0123456789abcdef0123456789abcdef address=192.168.1.25)"));
    require(!personal.contains(QStringLiteral("media.example")), "server URL should be removed");
    require(!personal.contains(QStringLiteral("Alice")), "user name should be removed");
    require(!personal.contains(QStringLiteral("Recognisable")), "media title should be removed");
    require(!personal.contains(QStringLiteral("0123456789abcdef")), "stable item ID should be removed");
    require(!personal.contains(QStringLiteral("192.168.1.25")), "network address should be removed");
    const QString rawUrl = QStringLiteral(
        "https://192.168.1.25:32400/video/:/transcode/universal/start.m3u8?X-Plex-Token=url-secret%2Fencoded"
        "&X-Plex-Client-Identifier=0123456789abcdef0123456789abcdef"
        "&X-Plex-Client-Profile-Extra=add-limitation%28scope%3DvideoCodec%26value%3D720%29");
    Spool::setDiagnosticUrlsUnredacted(true);
    require(sanitizedDiagnosticUrl(rawUrl, 20) == rawUrl,
        "explicit URL diagnostics preserve the entire reproducible URL, not a truncated prefix");
    const QString optIn = sanitizedLogMessage(QStringLiteral("mpv/curl failed url=\"") + rawUrl
        + QStringLiteral("\" Password=private-password\n"
                         "Authorization: Bearer private-auth\nX-Plex-Token: private-header"));
    require(optIn.contains(rawUrl), "global Qt log sanitization must preserve an opted-in URL verbatim");
    require(!optIn.contains(QStringLiteral("private-password")) && !optIn.contains(QStringLiteral("private-auth"))
            && !optIn.contains(QStringLiteral("private-header")),
        "URL disclosure must not expose unrelated password or authorization headers");
    const QList<std::pair<QString, QStringList>> inputs {
        { QStringLiteral(
              "Authorization: Bearer https://example.invalid/private-header-url\n  folded-private-value\nstatus=200"),
            { "private-header-url", "folded-private-value" } },
        { QStringLiteral("Authorization:\r\n\tfolded-header-private\nstatus=200"), { "folded-header-private" } },
        { QStringLiteral("headers={\"Set-Cookie\":[\"id=private-first\",\"renewal=private-second\"]}\nstatus=200"),
            { "private-first", "private-second" } },
        { QStringLiteral(
              R"({"Cookie":"session=private-session; id=private-cookie","refresh_TOKEN":"private-\"quoted","status":200})"),
            { "private-session", "private-cookie", "private-", "quoted" } },
        { QStringLiteral(R"(note="{\"Set-Cookie\":\"id=private-escaped-cookie; Secure\",\"status\":200}")"),
            { "private-escaped-cookie" } },
        { QStringLiteral("resource=/file?unknown=private-query&other=private-other status=200"),
            { "private-query", "private-other" } },
        { QStringLiteral(R"(resource=https:\/\/example.invalid\/segment?custom=private-escaped-url status=200)"),
            { "example.invalid", "private-escaped-url" } },
        { QStringLiteral("resource=https%3A%2F%2Fexample.invalid%2Fsegment%3Fname%3Dprivate-encoded-url status=200"),
            { "example.invalid", "private-encoded-url" } },
        { QStringLiteral("file=smb://viewer:private-user-info@example.invalid/media/clip status=200"),
            { "private-user-info", "example.invalid" } },
        { QStringLiteral("refreshTokens=[sample-private-token, other-private-token]\nstatus=200"),
            { "sample-private-token", "other-private-token" } },
    };
    for (const auto& [input, forbidden] : inputs) {
        const QString sanitized = sanitizedLogMessage(input);
        for (const QString& value : forbidden)
            require(
                !sanitized.contains(value), "credential and query variants stay private even with local URL opt-in");
        require(sanitized.contains("status") && sanitized.contains("200"),
            "redaction retains neighboring diagnostic metadata");
        require(sanitizedLogMessage(sanitized) == sanitized, "sanitizing at two log boundaries is idempotent");
    }
    require(!sanitizedLogMessage(rawUrl, false).contains("url-secret"),
        "strict provider and diagnostic sinks ignore the local URL opt-in");

    qputenv("SPOOL_DIAGNOSTICS", "1");
    QTemporaryDir root;
    require(root.isValid(), "an isolated diagnostics directory is available");
    if (QJsonDocument::fromJson(Spool::Diagnostics::supportReportPreview().toUtf8())
            .object()
            .value("diagnosticsOptIn")
            .toBool()) {
        QFile previous(root.filePath("current-instance.json"));
        require(previous.open(QIODevice::WriteOnly)
                && previous.write(R"({"cmdline":"legacy-command-private", "refresh_token":"legacy-refresh-private"})")
                    > 0,
            "a synthetic previous instance is available");
        previous.close();
        Spool::Diagnostics::initialize("org.spool.redaction-test", root.path());
        Spool::Diagnostics::logEvent("test", "error",
            { { "status", 401 }, { "error", "opaque-exception-private" }, { "message", rawUrl }, { "code", "http_404" },
                { "reason", "a1b2c3d4e5f6a7b8c9d0" },
                { "items",
                    QJsonArray { QJsonObject { { "RefreshToken", "diagnostic-refresh-private" },
                        { "Set-Cookie", "diagnostic-cookie-private" },
                        { "QueryString", "diagnostic-query-private" } } } } });
        Spool::Diagnostics::shutdown();
        QFile events(root.filePath("lifecycle.jsonl"));
        require(events.open(QIODevice::ReadOnly), "structured events reach the isolated diagnostics file");
        const QByteArray contents = events.readAll();
        require(contents.contains("\"status\":401") && !contents.contains("diagnostic-refresh-private")
                && !contents.contains("diagnostic-cookie-private") && !contents.contains("diagnostic-query-private")
                && !contents.contains("url-secret") && !contents.contains("opaque-exception-private"),
            "structured diagnostics redact nested credentials and URLs even with local URL opt-in");
        require(contents.contains("\"code\":\"http_404\"") && !contents.contains("a1b2c3d4e5f6a7b8c9d0"),
            "structured diagnostics keep error codes and redact other code-shaped values");
        QFile stale(root.filePath("stale-processes.json"));
        require(stale.open(QIODevice::ReadOnly) && !stale.readAll().contains("legacy-"),
            "previous instance diagnostics are sanitized before copying");
    }
    const QByteArray preview = Spool::Diagnostics::supportReportPreview().toUtf8();
    require(!preview.contains("url-secret") && !preview.contains("diagnostic-") && !preview.contains("legacy-"),
        "support export remains independent of raw diagnostic files and URL disclosure");
    const QString artworkWarning = QStringLiteral(
        "QML Image: Error reading image://artwork/https%3A%2F%2Fexample.test%2Fphotos%3Fsignature%3Dopaque-secret");
    require(!sanitizedLogMessage(artworkWarning).contains(QStringLiteral("opaque-secret")),
        "Qt Quick artwork warnings redact the encoded request even with URL disclosure enabled");
    Spool::setDiagnosticUrlsUnredacted(false);
    require(!sanitizedLogMessage(rawUrl).contains(QStringLiteral("192.168.1.25"))
            && !sanitizedLogMessage(rawUrl).contains(QStringLiteral("url-secret")),
        "normal diagnostics remain private after URL disclosure is disabled");
    const QJsonObject report = QJsonDocument::fromJson(Spool::Diagnostics::supportReportPreview().toUtf8()).object();
    QStringList keys = report.keys();
    keys.sort();
    const QStringList expectedKeys { QStringLiteral("accountIssues"), QStringLiteral("appVersion"),
        QStringLiteral("architecture"), QStringLiteral("diagnosticsOptIn"), QStringLiteral("disclosure"),
        QStringLiteral("errorCategories"), QStringLiteral("platform"), QStringLiteral("platformVersion"),
        QStringLiteral("providerErrors"), QStringLiteral("providers"), QStringLiteral("qtVersion"),
        QStringLiteral("schemaVersion"), QStringLiteral("updates"), QStringLiteral("uptimeSeconds") };
    require(keys == expectedKeys, "support report must expose only the reviewed allowlist");
    require(!report.value(QStringLiteral("disclosure")).toString().isEmpty(), "support report must explain disclosure");
    return EXIT_SUCCESS;
}
