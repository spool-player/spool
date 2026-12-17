.pragma library

// The words a title's page shows when Play can't start, or never could.

// One line under Play, led by the source's name: "Den Plex: these streams
// are torrents, …". A sentence that already starts with the name keeps it.
function lineIssue(problem) {
    const issue = problem && problem.issue ? problem.issue : {}
    const source = String(problem && problem.sourceName || "")
    let summary = String(issue.summary || "")
    if (source.length > 0 && summary.indexOf(source) !== 0) {
        // Lower the first letter unless the first word is an initialism.
        const lowered = summary.length > 1 && summary[1] === summary[1].toLowerCase() ? summary[0].toLowerCase()
                                                                                         + summary.slice(1) : summary
        summary = source + ": " + lowered
    }
    return Object.assign({}, issue, {
                             "summary": summary,
                             "details": []
                         })
}

// Why a title its source only lists has no Play: the account's first warning
// or error, else Spool's own sentence.
function lookupIssue(issues, sourceName) {
    const standing = (issues || []).find(issue => issue.severity === "warning" || issue.severity === "error")
    if (standing)
        return standing
    return {
        "code": "lookup_only",
        "severity": "info",
        "summary": (sourceName || "This source") + " only lists this title. None of its sources can play it.",
        "details": [],
        "action": "",
        "actionLabel": ""
    }
}

// The name the source menu gives a copy: its server, else its provider.
function sourceName(origin) {
    return String(origin && (origin.serverName || origin.providerName) || "")
}
