#include "provider/ProviderIssue.h"

#include "common/UserErrorFormatter.h"

#include <QCoreApplication>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

namespace Spool::ProviderIssue {
namespace {

    bool plainLine(const QString& text, int limit)
    {
        if (text.isEmpty() || text.size() > limit || !UserErrorFormatter::plainWords(text))
            return false;
        return std::none_of(text.cbegin(), text.cend(), [](QChar ch) {
            return ch.unicode() < 0x20 || ch.unicode() == 0x7f || ch.category() == QChar::Separator_Line
                || ch.category() == QChar::Separator_Paragraph;
        });
    }

    QString text(const QVariantMap& issue, const QString& key)
    {
        const QVariant field = issue.value(key);
        return field.metaType().id() == QMetaType::QString ? field.toString() : QString();
    }

} // namespace

QString defaultActionLabel(const QString& action)
{
    if (action == QLatin1String("settings"))
        return QCoreApplication::translate("ProviderIssue", "Open settings");
    if (action == QLatin1String("signIn"))
        return QCoreApplication::translate("ProviderIssue", "Sign in again");
    if (action == QLatin1String("retry"))
        return QCoreApplication::translate("ProviderIssue", "Try again");
    return {};
}

QVariantMap make(const QString& code, const QString& severity, const QString& summary, const QStringList& details,
    const QString& action)
{
    return { { QStringLiteral("code"), code }, { QStringLiteral("severity"), severity },
        { QStringLiteral("summary"), summary }, { QStringLiteral("details"), details },
        { QStringLiteral("action"), action }, { QStringLiteral("actionLabel"), defaultActionLabel(action) } };
}

std::optional<QVariantMap> decodeIssue(const QVariant& value)
{
    if (value.metaType().id() != QMetaType::QVariantMap)
        return std::nullopt;
    static const QRegularExpression codePattern(QStringLiteral("^[a-z][a-z0-9_]{0,%1}$").arg(MaximumCodeLength - 1));
    static const QStringList severities { QStringLiteral("info"), QStringLiteral("warning"), QStringLiteral("error") };
    static const QStringList actions { QStringLiteral("settings"), QStringLiteral("signIn"), QStringLiteral("retry") };
    const QVariantMap issue = value.toMap();
    const QString code = text(issue, QStringLiteral("code"));
    const QString severity = text(issue, QStringLiteral("severity"));
    QString summary = text(issue, QStringLiteral("summary")).trimmed();
    // An absent or empty action means none; any other value must be one Spool knows.
    const QVariant actionField = issue.value(QStringLiteral("action"));
    const QString action = text(issue, QStringLiteral("action"));
    const bool badAction = issue.contains(QStringLiteral("action"))
        && (actionField.metaType().id() != QMetaType::QString || (!action.isEmpty() && !actions.contains(action)));
    if (!codePattern.match(code).hasMatch() || !severities.contains(severity) || badAction)
        return std::nullopt;
    if (!plainLine(summary, MaximumSummaryLength)) {
        // The words may not be shown, but what helps is still offered.
        if (summary.isEmpty() || action.isEmpty())
            return std::nullopt;
        summary = action == QLatin1String("signIn")
            ? QCoreApplication::translate("ProviderIssue", "This account needs you to sign in again.")
            : action == QLatin1String("settings")
            ? QCoreApplication::translate("ProviderIssue", "This account’s settings need a look.")
            : QCoreApplication::translate("ProviderIssue", "That did not work this time. Try again.");
    }
    QStringList details;
    for (const QVariant& line : issue.value(QStringLiteral("details")).toList()) {
        if (details.size() >= MaximumDetails)
            break;
        const QString detail = line.metaType().id() == QMetaType::QString ? line.toString().trimmed() : QString();
        if (plainLine(detail, MaximumDetailLength))
            details.append(detail);
    }
    QVariantMap kept = make(code, severity, summary, details, action);
    const QString label = text(issue, QStringLiteral("actionLabel")).trimmed();
    if (!action.isEmpty() && plainLine(label, MaximumActionLabelLength))
        kept.insert(QStringLiteral("actionLabel"), label);
    return kept;
}

std::optional<QVariantList> decodeIssues(const QVariant& value)
{
    if (value.metaType().id() != QMetaType::QVariantList)
        return std::nullopt;
    QVariantList issues;
    QSet<QString> codes;
    for (const QVariant& entry : value.toList()) {
        if (issues.size() >= MaximumIssues)
            break;
        const auto issue = decodeIssue(entry);
        if (!issue)
            continue;
        const QString code = issue->value(QStringLiteral("code")).toString();
        if (codes.contains(code))
            continue;
        codes.insert(code);
        issues.append(*issue);
    }
    return issues;
}

PlaybackUnavailable::PlaybackUnavailable(QVariantMap issue)
    : std::runtime_error(issue.value(QStringLiteral("code")).toString().toStdString())
    , m_issue(std::move(issue))
{
}

void throwUnavailable(const QVariant& answer)
{
    if (auto issue = decodeIssue(answer))
        throw PlaybackUnavailable(std::move(*issue));
    throw std::runtime_error("nothing_to_play");
}

} // namespace Spool::ProviderIssue
