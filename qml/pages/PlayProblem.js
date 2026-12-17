.pragma library

// The words a title's page shows when Play can't start, or never could.

// One line under Play, led by the source's name: "Den Plex: These streams
// are torrents, …". The sentence stays as its source wrote it; one that
// already starts with the name is not led again.
function lineIssue(problem) {
    const issue = problem && problem.issue ? problem.issue : {}
    const source = String(problem && problem.sourceName || "")
    let summary = String(issue.summary || "")
    if (source.length > 0 && summary.indexOf(source) !== 0)
        summary = source + ": " + summary
    return Object.assign({}, issue, {
                             "summary": summary,
                             "details": []
                         })
}

// Why a title its source only lists has no Play, always naming the source.
function lookupLine(sourceName) {
    return {
        "code": "lookup_only",
        "severity": "info",
        "summary": (sourceName || "This source") + " lists this title but has nothing to play for it.",
        "details": [],
        "action": "",
        "actionLabel": ""
    }
}

// The account's first warning or error, which usually says why, or null.
function lookupAccountIssue(issues) {
    return (issues || []).find(issue => issue.severity === "warning" || issue.severity === "error") || null
}

// The name the source menu gives a copy: its server, else its provider.
function sourceName(origin) {
    return String(origin && (origin.serverName || origin.providerName) || "")
}
