#include "app/PlayProblem.h"

#include "common/UserErrorFormatter.h"
#include "provider/ProviderIssue.h"

#include <QCoreApplication>
#include <QRegularExpression>

namespace Spool::PlayProblem {
namespace {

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

    const QString source = account.sourceName.isEmpty() ? QCoreApplication::translate("PlayProblem", "This account")
                                                        : account.sourceName;
    if (code == QLatin1String("nothing_to_play")) {
        Reason reason = own(
            code, QCoreApplication::translate("PlayProblem", "%1 has nothing it can play for this item.").arg(source));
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
    if (code == QLatin1String("mixed_source_queue"))
        return own(code,
            QCoreApplication::translate(
                "PlayProblem", "The group plays from another server, so %1 can’t play this for it.")
                .arg(source));
    if (code == QLatin1String("setup_required"))
        return own(code,
            QCoreApplication::translate("PlayProblem", "%1 needs more setup before it can play this.").arg(source), {},
            account.hasSettings ? QStringLiteral("settings") : QString());
    if (code == QLatin1String("stream_broken"))
        return own(code,
            QCoreApplication::translate("PlayProblem", "The stream from %1 stopped coming through.").arg(source), {},
            {}, true);

    // Whatever words the source used, read the way a toast would read them.
    const bool printable = printableCode(code);
    const auto named = [&](const char *fallback) { return printable ? code : QString::fromLatin1(fallback); };
    using Family = UserErrorFormatter::Family;
    const Family family = code == QLatin1String("sign_in_required") ? Family::SignIn
        : code == QLatin1String("media_failed")                     ? Family::Media
                                                                    : UserErrorFormatter::classify(code);
    switch (family) {
    case Family::SignIn:
        return own(named("sign_in_required"),
            QCoreApplication::translate("PlayProblem", "%1 needs you to sign in again.").arg(source), {},
            QStringLiteral("signIn"));
    case Family::Permission:
        // Signing in again cannot grant access, and trying again changes nothing.
        return own(named("permission_denied"),
            QCoreApplication::translate("PlayProblem", "%1 doesn’t allow this account to play this item.").arg(source));
    case Family::NotFound:
        return own(named("item_not_found"),
            QCoreApplication::translate("PlayProblem", "%1 no longer has this item.").arg(source));
    case Family::OriginDenied:
        // The viewer refused the server the stream is on, or its account may
        // not use it; asking again can be answered differently.
        return own(named("origin_denied"),
            QCoreApplication::translate(
                "PlayProblem", "Spool was not allowed to connect to the server %1 plays this from.")
                .arg(source),
            {}, {}, true);
    case Family::Certificate:
        return own(QStringLiteral("certificate_failed"),
            QCoreApplication::translate(
                "PlayProblem", "Spool could not verify %1’s certificate. Check the server’s security settings.")
                .arg(source),
            {}, {}, true);
    case Family::Timeout:
        return own(QStringLiteral("timeout"),
            QCoreApplication::translate(
                "PlayProblem", "%1 took too long to respond. Check your connection and try again.")
                .arg(source),
            {}, {}, true);
    case Family::Unreachable:
        return own(QStringLiteral("unreachable"),
            QCoreApplication::translate("PlayProblem", "Spool could not reach %1. Check your connection and try again.")
                .arg(source),
            {}, {}, true);
    case Family::BadRequest:
        return own(named("bad_request"),
            QCoreApplication::translate(
                "PlayProblem", "%1 could not accept this request. Check your choices and try again.")
                .arg(source),
            {}, {}, true);
    case Family::Media:
        return own(named("media_failed"),
            QCoreApplication::translate("PlayProblem", "Spool could not play the file %1 sent.").arg(source), {}, {},
            true);
    default:
        break;
    }
    QStringList details;
    if (printable)
        details << QCoreApplication::translate("PlayProblem", "Reason code: %1").arg(code);
    else if (UserErrorFormatter::readable(code))
        // What the toast would have said: the source's own sentence.
        details << code;
    return own(named("play_failed"), QCoreApplication::translate("PlayProblem", "%1 couldn’t start this.").arg(source),
        details, {}, true);
}

} // namespace Spool::PlayProblem
