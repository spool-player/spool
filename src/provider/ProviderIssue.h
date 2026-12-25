#pragma once

#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <optional>
#include <stdexcept>

// One note about something a viewer may need to know or act on: an account's
// health, or why a title cannot play. Provider text is shown verbatim, so an
// issue is bounded, single-line and free of addresses before it is kept.
//
// Shape: {code, severity, summary, details, action, actionLabel}, where
// severity is info, warning or error and action is settings, signIn, retry or
// empty. actionLabel falls back to Spool's own label for the action.
namespace Spool::ProviderIssue {

inline constexpr int MaximumIssues = 4;
inline constexpr int MaximumCodeLength = 48;
inline constexpr int MaximumSummaryLength = 120;
inline constexpr int MaximumDetails = 8;
inline constexpr int MaximumDetailLength = 80;
inline constexpr int MaximumActionLabelLength = 24;

QString defaultActionLabel(const QString& action);
QVariantMap make(const QString& code, const QString& severity, const QString& summary, const QStringList& details = {},
    const QString& action = {});
// An issue as Spool keeps it, or nothing when its code, severity, action or
// summary is invalid. Invalid detail lines and labels are dropped on their own.
std::optional<QVariantMap> decodeIssue(const QVariant& value);
// Up to MaximumIssues valid issues with distinct codes, in order; nothing
// when the value is not a list.
std::optional<QVariantList> decodeIssues(const QVariant& value);

// A resolve answered with `{unavailable: AccountIssue}`: the provider's own
// reason a title cannot play. what() is the issue's code.
class PlaybackUnavailable final : public std::runtime_error {
public:
    explicit PlaybackUnavailable(QVariantMap issue);
    const QVariantMap& issue() const
    {
        return m_issue;
    }

private:
    QVariantMap m_issue;
};
// Throws PlaybackUnavailable for an answer that decodes as an issue, and the
// bare code nothing_to_play for any other answer.
[[noreturn]] void throwUnavailable(const QVariant& answer);

} // namespace Spool::ProviderIssue
