#pragma once

#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <optional>

// Why a Play the viewer asked for could not start, as an issue in the shape
// of an account's health notes (ProviderIssue), so the same IssueLine shows
// it. Pure: no providers, no QObjects.
namespace Spool::PlayProblem {

// The account the title belongs to, as Providers lists it.
struct Account {
    // The name the source menu shows for the copy: server, else provider.
    QString sourceName;
    QVariantList issues;
    bool hasSettings = false;
};

struct Reason {
    QVariantMap issue;
    // Whether trying the same copy again can help.
    bool retry = false;
};

// First match wins: the provider's own `unavailable` answer; a standing issue
// of the account with the code that was thrown; Spool's own words for the
// codes every provider shares; and a fallback naming the code.
Reason reasonFor(const QString& code, const std::optional<QVariantMap>& answer, const Account& account);

// Codes that mean a newer request or the viewer ended the attempt; nothing
// failed, so nothing is explained.
bool cancelled(const QString& code);

} // namespace Spool::PlayProblem
