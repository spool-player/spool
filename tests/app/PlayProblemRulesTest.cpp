#include "TestMain.h"
#include "TestRequire.h"
#include "app/PlayProblem.h"

#include <iostream>

// Spool's own words for the codes every provider shares, as the table in the
// accounts redesign gives them, and for the words a toast recognised. The provider's answer, standing issues and
// nothing_to_play are covered end to end by play-problem.
using namespace Spool;

SPOOL_TEST_MAIN("play-problem-rules")
{
    using SpoolTests::require;
    const PlayProblem::Account den { QStringLiteral("Den Plex"), {}, true };
    struct Row {
        const char *code;
        const char *summary;
        const char *action;
        bool retry;
        QStringList details;
    };
    const Row rows[] = {
        { "http_401", "Den Plex needs you to sign in again.", "signIn", false, {} },
        { "sign_in_required", "Den Plex needs you to sign in again.", "signIn", false, {} },
        { "setup_required", "Den Plex needs more setup before it can play this.", "settings", false, {} },
        { "operation_timeout", "Den Plex took too long to respond. Check your connection and try again.", "", true,
            {} },
        { "server_unreachable", "Spool could not reach Den Plex. Check your connection and try again.", "", true, {} },
        { "tls_error", "Spool could not verify Den Plex's certificate. Check the server's security settings.", "", true,
            {} },
        { "origin_denied", "Spool was not allowed to connect to the server Den Plex plays this from.", "", true, {} },
        { "item_not_found", "Den Plex no longer has this title.", "", false, {} },
        { "http_404", "Den Plex no longer has this title.", "", false, {} },
        // Each family through a word that is not the exact code, as the
        // toast it replaces recognised them.
        { "auth_required", "Den Plex needs you to sign in again.", "signIn", false, {} },
        { "invalid_token", "Den Plex needs you to sign in again.", "signIn", false, {} },
        { "unauthorized", "Den Plex needs you to sign in again.", "signIn", false, {} },
        { "Authentication failed for this profile", "Den Plex needs you to sign in again.", "signIn", false, {} },
        { "http_403", "Den Plex doesn't allow this account to play this title.", "", false, {} },
        { "permission_denied", "Den Plex doesn't allow this account to play this title.", "", false, {} },
        { "media_unavailable", "Den Plex no longer has this title.", "", false, {} },
        { "Connection timed out", "Den Plex took too long to respond. Check your connection and try again.", "", true,
            {} },
        { "econnrefused", "Spool could not reach Den Plex. Check your connection and try again.", "", true, {} },
        { "SSL certificate expired",
            "Spool could not verify Den Plex's certificate. Check the server's security settings.", "", true, {} },
        // What the server refused or the file holds; asking again unchanged
        // can still be answered differently.
        { "http_400", "Den Plex could not accept this request. Check your choices and try again.", "", true, {} },
        { "http_422", "Den Plex could not accept this request. Check your choices and try again.", "", true, {} },
        { "unsupported codec", "Spool could not play the file Den Plex sent.", "", true, {} },
        { "media_failed", "Spool could not play the file Den Plex sent.", "", true, {} },
        { "stream_broken", "The stream from Den Plex stopped coming through.", "", true, {} },
        { "provider_error", "Den Plex couldn't start this.", "", true,
            { QStringLiteral("Reason code: provider_error") } },
        // A readable sentence from the server is what the toast showed; it
        // stays as the detail.
        { "This title is only available in another region.", "Den Plex couldn't start this.", "", true,
            { QStringLiteral("This title is only available in another region.") } },
        // Free text that is not safe to show never is.
        { "The server said: /library/42 failed", "Den Plex couldn't start this.", "", true, {} },
        { "Failed at 192.0.2.1", "Den Plex couldn't start this.", "", true, {} },
        { "Could not open media.example.net today", "Den Plex couldn't start this.", "", true, {} },
        { "See https://media.example/help for more", "Den Plex couldn't start this.", "", true, {} },
    };
    for (const Row& row : rows) {
        const auto reason = PlayProblem::reasonFor(QLatin1String(row.code), std::nullopt, den);
        const QString what = QStringLiteral("the %1 row").arg(QLatin1String(row.code));
        require(reason.issue.value(QStringLiteral("summary")).toString() == QLatin1String(row.summary),
            qPrintable(what + QStringLiteral(" reads: ") + reason.issue.value(QStringLiteral("summary")).toString()));
        require(reason.issue.value(QStringLiteral("action")).toString() == QLatin1String(row.action)
                && reason.retry == row.retry,
            qPrintable(what + QStringLiteral(" offers its button")));
        require(reason.issue.value(QStringLiteral("details")).toStringList() == row.details,
            qPrintable(what + QStringLiteral(" lists its details")));
    }

    // Settings are offered only by a provider that has a settings screen.
    const PlayProblem::Account bare { QStringLiteral("Loft"), {}, false };
    require(PlayProblem::reasonFor(QStringLiteral("setup_required"), std::nullopt, bare)
                .issue.value(QStringLiteral("action"))
                .toString()
                .isEmpty(),
        "setup with no settings screen offers no button");
    require(PlayProblem::reasonFor(QStringLiteral("nothing_to_play"), std::nullopt, den)
                .issue.value(QStringLiteral("actionLabel"))
                .toString()
            == QStringLiteral("Open settings"),
        "nothing to play opens settings when the account has no note with an action");
    require(PlayProblem::cancelled(QStringLiteral("source_changed"))
            && PlayProblem::cancelled(QStringLiteral("playback_cancelled"))
            && !PlayProblem::cancelled(QStringLiteral("nothing_to_play")),
        "a superseded or abandoned play is not a failure");
    std::cout << "play-problem-rules: every shared code reads in Spool's words\n";
    return 0;
}
