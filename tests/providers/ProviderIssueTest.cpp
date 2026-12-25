#include "provider/ProviderIssue.h"
#include "TestMain.h"
#include "TestRequire.h"

using SpoolTests::require;
namespace Issue = Spool::ProviderIssue;

namespace {

QVariantMap issue(const QString& code, const QString& severity, const QString& summary, QVariantMap extra = {})
{
    extra.insert(QStringLiteral("code"), code);
    extra.insert(QStringLiteral("severity"), severity);
    extra.insert(QStringLiteral("summary"), summary);
    return extra;
}

bool rejected(const QVariantMap& value)
{
    return !Issue::decodeIssue(value).has_value();
}

} // namespace

// Provider issues are shown verbatim on the Accounts page and, later, where a
// title cannot play, so the bounds here are what keeps provider text plain.
SPOOL_TEST_MAIN("provider-issue")
{
    const QString ok = QStringLiteral("Something is degraded.");

    // An issue is dropped whole when what identifies or ranks it is invalid.
    require(rejected(issue(QStringLiteral("Bad-Code"), QStringLiteral("warning"), ok)), "a code outside snake_case");
    require(rejected(issue(QString(Issue::MaximumCodeLength + 1, QLatin1Char('c')), QStringLiteral("info"), ok)),
        "a code over 48 characters");
    require(!rejected(issue(QString(Issue::MaximumCodeLength, QLatin1Char('c')), QStringLiteral("info"), ok)),
        "a code of exactly 48 characters");
    require(rejected(issue(QStringLiteral("fatal_one"), QStringLiteral("fatal"), ok)), "an unknown severity");
    require(rejected(issue(QStringLiteral("odd_action"), QStringLiteral("error"), ok,
                { { QStringLiteral("action"), QStringLiteral("open") } })),
        "an unknown action");
    require(rejected(issue(
                QStringLiteral("number_action"), QStringLiteral("error"), ok, { { QStringLiteral("action"), 3 } })),
        "an action that is not text");
    require(
        rejected(issue(QStringLiteral("has_url"), QStringLiteral("error"), QStringLiteral("Go to http://x.invalid"))),
        "a summary with an address");
    // An address needs no scheme to be one.
    for (const char *address : { "Failed at 192.0.2.1", "Failed at 192.0.2.1:8096.", "Failed at [2001:db8::1]",
             "Failed at 2001:db8:0:0:0:0:0:1", "Failed at media.example.net", "Failed at nas.local:8096",
             "Failed at localhost:8096", "Failed at viewer@nas", "Failed at /library/sections/4",
             "Failed at C:\\Media\\Film", "Failed at Items/42/PlaybackInfo", "Failed with ?api_key=1234",
             "Failed with token=1234&user=2", "Failed at x.example", "Failed at media.au", "Failed at nas.fritz.box",
             "Failed at media.example.museum", "Failed at \u043C\u0435\u0434\u0438\u0430.\u0440\u0444",
             "Failed at 192.168.1", "Failed at media\u3002example", "Failed at localhost.", "Failed in ../Films/One",
             "Failed with eyJhbGciOi1Ni", "Failed for 4f9a1c22b8d0", "Failed in Film.2020.mkv" }) {
        require(rejected(issue(QStringLiteral("has_address"), QStringLiteral("error"), QString::fromUtf8(address))),
            address);
    }
    // Plain sentences stay, with times, versions, initials and names in them.
    for (const char *words :
        { "Needs version 1.32.5 or later.", "At 9 a.m. the U.S. list changes, 10:30:15 at the latest.",
            "These streams are torrents, which need a streaming server.",
            "Watching in 4K needs a \u2018Premium\u2019 plan (v2).", "Maximum number of streams reached (2 of 2).",
            "All streams in use: 2/2", "Closed for maintenance until 10:30.", "Back at 10:30pm",
            "The server\u2019s sign-in ended \u2014 sign in again!", "Le serveur n'a pas r\u00E9pondu\u2026" }) {
        require(
            !rejected(issue(QStringLiteral("plain_words"), QStringLiteral("error"), QString::fromUtf8(words))), words);
    }
    require(rejected(issue(QStringLiteral("two_lines"), QStringLiteral("error"), QStringLiteral("One\nTwo"))),
        "a summary over two lines");
    require(rejected(issue(QStringLiteral("too_long"), QStringLiteral("error"),
                QString(Issue::MaximumSummaryLength + 1, QLatin1Char('s')))),
        "a summary over 120 characters");
    require(
        rejected(issue(QStringLiteral("empty"), QStringLiteral("error"), QStringLiteral("   "))), "a blank summary");
    require(!Issue::decodeIssue(QStringLiteral("not a map")).has_value(), "a value that is not an issue");
    // Words that may not be shown do not take a valid way out with them.
    for (const char *action : { "signIn", "settings", "retry" }) {
        const auto kept = Issue::decodeIssue(issue(QStringLiteral("busy_server"), QStringLiteral("error"),
            QStringLiteral("Ask at media.example.net"), { { QStringLiteral("action"), QLatin1String(action) } }));
        require(kept && kept->value(QStringLiteral("action")) == QLatin1String(action)
                && !kept->value(QStringLiteral("summary")).toString().isEmpty()
                && !kept->value(QStringLiteral("summary")).toString().contains(QStringLiteral("example")),
            "an action stays, with Spool's own words");
    }

    // Detail lines and labels are dropped on their own; the issue stays.
    const QVariantList details { QStringLiteral("One"), QStringLiteral("Two"), QStringLiteral("see https://x.invalid"),
        QString(Issue::MaximumDetailLength + 1, QLatin1Char('d')), QStringLiteral("Three\nlines"), 7,
        QStringLiteral("Four"), QStringLiteral("Five"), QStringLiteral("Six"), QStringLiteral("Seven"),
        QStringLiteral("Eight"), QStringLiteral("Nine") };
    const auto blocked = Issue::decodeIssue(issue(QStringLiteral("addons_blocked"), QStringLiteral("warning"),
        QStringLiteral("  2 add-ons can't be used.  "),
        { { QStringLiteral("details"), details }, { QStringLiteral("action"), QStringLiteral("settings") },
            { QStringLiteral("actionLabel"), QStringLiteral("Review add-ons") } }));
    require(blocked.has_value(), "a valid issue with some bad detail lines is kept");
    require(blocked->value(QStringLiteral("summary")) == QStringLiteral("2 add-ons can't be used."),
        "the summary is trimmed");
    require(blocked->value(QStringLiteral("details")).toStringList()
            == QStringList { "One", "Two", "Four", "Five", "Six", "Seven", "Eight", "Nine" },
        "detail lines with addresses, breaks, other types or over 80 characters go, and eight are kept");
    require(blocked->value(QStringLiteral("action")) == QStringLiteral("settings")
            && blocked->value(QStringLiteral("actionLabel")) == QStringLiteral("Review add-ons"),
        "a valid label is kept with its action");
    const auto longLabel = Issue::decodeIssue(issue(QStringLiteral("long_label"), QStringLiteral("warning"), ok,
        { { QStringLiteral("action"), QStringLiteral("retry") },
            { QStringLiteral("actionLabel"), QString(Issue::MaximumActionLabelLength + 1, QLatin1Char('l')) } }));
    require(longLabel && longLabel->value(QStringLiteral("actionLabel")) == QStringLiteral("Try again"),
        "a label over 24 characters falls back to Spool's own");
    const auto noAction = Issue::decodeIssue(issue(QStringLiteral("no_action"), QStringLiteral("info"), ok,
        { { QStringLiteral("actionLabel"), QStringLiteral("Ignored") } }));
    require(noAction && noAction->value(QStringLiteral("action")).toString().isEmpty()
            && noAction->value(QStringLiteral("actionLabel")).toString().isEmpty(),
        "a label without an action is dropped");

    // A list keeps at most four valid issues with distinct codes, in order.
    require(!Issue::decodeIssues(QStringLiteral("none")).has_value(), "a value that is not a list is refused whole");
    require(Issue::decodeIssues(QVariantList {})->isEmpty(), "an empty list is a valid, empty report");
    const auto kept = Issue::decodeIssues(QVariantList { issue(QStringLiteral("first"), QStringLiteral("info"), ok),
        issue(QStringLiteral("Bad"), QStringLiteral("info"), ok),
        issue(QStringLiteral("first"), QStringLiteral("error"), QStringLiteral("Duplicate code.")),
        issue(QStringLiteral("second"), QStringLiteral("warning"), ok),
        issue(QStringLiteral("third"), QStringLiteral("error"), ok),
        issue(QStringLiteral("fourth"), QStringLiteral("info"), ok),
        issue(QStringLiteral("fifth"), QStringLiteral("info"), ok) });
    QStringList codes;
    for (const QVariant& entry : *kept)
        codes.append(entry.toMap().value(QStringLiteral("code")).toString());
    require(codes == QStringList { "first", "second", "third", "fourth" },
        "invalid and repeated codes are skipped and four are kept");
    require(kept->first().toMap().value(QStringLiteral("severity")) == QStringLiteral("info"),
        "the first issue with a code wins");

    // Spool's own issues have the same shape and default labels.
    const QVariantMap made = Issue::make(QStringLiteral("sign_in_required"), QStringLiteral("error"),
        QStringLiteral("Sign in again to keep watching."), {}, QStringLiteral("signIn"));
    require(Issue::decodeIssue(made) == made, "a made issue survives decoding unchanged");
    require(made.value(QStringLiteral("actionLabel")) == QStringLiteral("Sign in again")
            && Issue::defaultActionLabel(QStringLiteral("settings")) == QStringLiteral("Open settings"),
        "each action has Spool's own label");
    return 0;
}
