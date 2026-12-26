.pragma library

// What a download is doing, in the words and icons every screen shares.
// `job` is a row of Downloads.jobs, or an empty object when there is none.

// What a list row says of a title before its details are fetched, under the
// names DownloadManager saves them by.
function about(item) {
    if (!item)
        return {}
    return {
        "title": String(item.title || ""),
        "type": String(item.itemType || ""),
        "year": Number(item.year || 0),
        "seriesId": String(item.seriesId || ""),
        "seriesName": String(item.seriesName || ""),
        "seasonNumber": Number(item.seasonNumber || 0),
        "episodeNumber": Number(item.episodeNumber || 0),
        "episodeNumberEnd": Number(item.episodeNumberEnd || 0),
        "artist": String(item.albumArtist || ""),
        "coveredItemIds": Array.from(item.coveredItemIds || []),
        "mediaFileId": String(item.mediaFileId || "")
    }
}

// "" when there is nothing to show: no download, or one that was called off.
function phase(job) {
    const state = String(job && job.state || "")
    if (state === "complete")
        return job.missing === "file" ? "failed" : "done"
    return state === "cancelled" ? "" : state
}

function percent(job) {
    const total = Number(job && job.total)
    return total > 0 ? Math.min(100, Math.floor(Number(job.received) / total * 100)) : -1
}

// What a queued download waits for, when it is not only its turn.
function waiting(job) {
    if (job.elsewhere)
        return "In your other Spool window"
    // Also true on a hotspot, which is Wi-Fi with somebody's data limit.
    return job.waiting === "wifi" ? "Waiting for Wi-Fi without a data limit" : job.waiting === "network" ? "Waiting for a connection" : ""
}

// "Wait", "run" and "pause" all still have something to fetch.
function unfinished(job) {
    return !job.elsewhere && ["queued", "preparing", "downloading", "paused"].indexOf(String(job.state)) >= 0
}

function ended(job) {
    return !job.elsewhere && (job.state === "failed" || job.state === "cancelled")
}

// Bytes of an unfinished file, which are gone when the title is.
function partial(job) {
    return unfinished(job) || ended(job) ? Number(job.received) || 0 : 0
}

const actions = {
    "now": { "label": "Download now", "icon": "download" },
    "pause": { "label": "Pause", "icon": "pause" },
    "resume": { "label": "Resume", "icon": "play_arrow" },
    "retry": { "label": "Retry", "icon": "refresh" },
    "play": { "label": "Play offline", "icon": "play_arrow" },
    "cancel": { "label": "Cancel download", "icon": "close" },
    "delete": { "label": "Delete downloaded file", "icon": "delete" },
    "remove": { "label": "Remove", "icon": "delete" }
}

// The names of the actions one title has now, what ends it last.
function offers(job, enabled) {
    const state = String(job.state || "")
    if (!state || job.elsewhere)
        return []
    const here = state === "complete" && job.missing !== "file"
    return [
        job.waiting === "wifi" && "now",
        unfinished(job) && state !== "paused" && "pause",
        enabled && state === "paused" && "resume",
        enabled && (ended(job) || (state === "complete" && !here)) && "retry",
        here && !job.missing && "play",
        unfinished(job) ? "cancel" : here ? "delete" : "remove"
    ].filter(Boolean)
}

// The list's rows: titles of one series stand together under its name, where
// its first one is, when there is more than one of them.
function grouped(jobs) {
    const bySeries = {}
    for (const job of jobs) {
        if (job.series)
            (bySeries[job.series] = bySeries[job.series] || []).push(job)
    }
    const rows = []
    for (const job of jobs) {
        const series = bySeries[job.series]
        if (!series || series.length < 2) {
            rows.push(job)
        } else if (series[0] === job) {
            const done = series.filter(item => phase(item) === "done").length
            rows.push({
                          "id": "series:" + job.series,
                          "section": true,
                          "series": job.series,
                          "title": job.series + " \u00B7 " + done + " of " + series.length,
                          "spoken": job.series + ", " + done + " of " + series.length + " downloaded"
                      })
            rows.push(...series)
        }
    }
    return rows
}

// The details page's button.
function icon(job) {
    switch (phase(job)) {
    case "":
        return "download"
    case "done":
        return "download_done"
    case "failed":
        return "error"
    case "paused":
        return "pause_circle"
    default:
        return "downloading"
    }
}

function label(job) {
    if (job && job.elsewhere)
        return waiting(job)
    switch (phase(job)) {
    case "":
        return "Download"
    case "queued":
        return waiting(job) || "Waiting to download"
    case "preparing":
        return "Preparing download"
    case "downloading":
        return percent(job) >= 0 ? "Downloading, " + percent(job) + "%" : "Downloading"
    case "paused":
        return "Download paused"
    case "done":
        return "Downloaded"
    default:
        return "Download failed"
    }
}
