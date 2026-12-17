#include "app/PlayProblem.h"

#include "provider/ProviderIssue.h"

#include <QRegularExpression>

namespace Spool::PlayProblem {
namespace {

    bool matches(const QString& text, const char *pattern)
    {
        return QRegularExpression(QString::fromLatin1(pattern), QRegularExpression::CaseInsensitiveOption)
            .match(text)
            .hasMatch();
    }

    // The same families UserErrorFormatter recognises, so a code reads the
    // same here as in a toast.
    bool certificateFailure(const QString& code)
    {
        return matches(code, R"(\b(?:tls|ssl|tls_error|ssl_error|certificate|cert_verify|handshake)\b)");
    }
    bool timeoutFailure(const QString& code)
    {
        return matches(code,
            R"(\b(?:timeout|timed out|timed_out|etimedout|operation_timeout|request_timeout|gateway_timeout|http_408|http_504)\b)");
    }
    bool unreachableFailure(const QString& code)
    {
        return matches(code,
            R"(\b(?:offline|network_error|network_offline|provider_offline|connection_error|connection_failed|connection_refused|connection_reset|econnrefused|econnreset|server_unreachable|host_not_found|enotfound|eai_again|dns_error|dns_failed|dns_failure|connection refused|connection reset|host not found|network is unreachable|could not resolve|couldn't connect|failed to connect|network request failed|no network|not connected)\b)");
    }

    // Codes the support report would keep: a short snake_case word, never
    // free text a native source may have put in its error.
    bool printableCode(const QString& code)
    {
        static const QRegularExpression pattern(
            QStringLiteral("^[a-z][a-z0-9_]{0,%1}$").arg(ProviderIssue::MaximumCodeLength - 1));
        return pattern.match(code).hasMatch();
    }

    Reason own(const QString& code, const QString& summary, const QStringList& details = {}, const QString& action = {},
        bool retry = false)
    {
        return { ProviderIssue::make(code, QStringLiteral("error"), summary, details, action), retry };
    }

    Reason fromIssue(const QVariantMap& issue)
    {
        return { issue, issue.value(QStringLiteral("action")).toString() == QLatin1String("retry") };
    }

} // namespace

bool cancelled(const QString& code)
{
    return code == QLatin1String("source_changed") || code == QLatin1String("playback_cancelled")
        || code == QLatin1String("action_cancelled") || code == QLatin1String("cancelled");
}

Reason reasonFor(const QString& rawCode, const std::optional<QVariantMap>& answer, const Account& account)
{
    if (answer)
        return fromIssue(*answer);
    const QString code = rawCode.trimmed();
    for (const QVariant& value : account.issues) {
        const QVariantMap issue = value.toMap();
        if (!code.isEmpty() && issue.value(QStringLiteral("code")).toString() == code)
            return fromIssue(issue);
    }

    const QString source = account.sourceName.isEmpty() ? QStringLiteral("This source") : account.sourceName;
    if (code == QLatin1String("http_401") || code == QLatin1String("sign_in_required"))
        return own(code, QStringLiteral("%1 needs you to sign in again.").arg(source), {}, QStringLiteral("signIn"));
    if (code == QLatin1String("nothing_to_play")) {
        Reason reason = own(code, QStringLiteral("%1 has nothing it can play for this title.").arg(source));
        // The account's own note usually says what to change.
        for (const QVariant& value : account.issues) {
            const QVariantMap issue = value.toMap();
            if (issue.value(QStringLiteral("action")).toString().isEmpty())
                continue;
            reason.issue.insert(QStringLiteral("action"), issue.value(QStringLiteral("action")));
            reason.issue.insert(QStringLiteral("actionLabel"), issue.value(QStringLiteral("actionLabel")));
            return reason;
        }
        if (account.hasSettings) {
            reason.issue.insert(QStringLiteral("action"), QStringLiteral("settings"));
            reason.issue.insert(
                QStringLiteral("actionLabel"), ProviderIssue::defaultActionLabel(QStringLiteral("settings")));
        }
        return reason;
    }
    if (code == QLatin1String("setup_required"))
        return own(code, QStringLiteral("%1 needs more setup before it can play this.").arg(source), {},
            account.hasSettings ? QStringLiteral("settings") : QString());
    if (code == QLatin1String("item_not_found") || code == QLatin1String("http_404"))
        return own(code, QStringLiteral("%1 no longer has this title.").arg(source));
    // Checked in the formatter's order: a TLS timeout is a certificate problem.
    if (certificateFailure(code))
        return own(QStringLiteral("certificate_failed"),
            QStringLiteral("Spool could not verify %1's certificate. Check the server's security settings.")
                .arg(source),
            {}, {}, true);
    if (timeoutFailure(code))
        return own(QStringLiteral("timeout"),
            QStringLiteral("%1 took too long to respond. Check your connection and try again.").arg(source), {}, {},
            true);
    if (unreachableFailure(code))
        return own(QStringLiteral("unreachable"),
            QStringLiteral("Spool could not reach %1. Check your connection and try again.").arg(source), {}, {}, true);
    const bool printable = printableCode(code);
    return own(printable ? code : QStringLiteral("play_failed"), QStringLiteral("%1 couldn't start this.").arg(source),
        printable ? QStringList { QStringLiteral("Reason code: %1").arg(code) } : QStringList {}, {}, true);
}

} // namespace Spool::PlayProblem
