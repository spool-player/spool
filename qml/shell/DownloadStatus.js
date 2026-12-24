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
        return job.error ? "failed" : "done"
    return state === "cancelled" ? "" : state
}

function percent(job) {
    const total = Number(job && job.total)
    return total > 0 ? Math.min(100, Math.floor(Number(job.received) / total * 100)) : -1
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
    switch (phase(job)) {
    case "":
        return "Download"
    case "queued":
        return "Waiting to download"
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
