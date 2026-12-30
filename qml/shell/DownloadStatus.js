.pragma library

// What a download is doing, in the words and icons every screen shares.
// `job` is a row of Downloads.jobs, or an empty object when there is none.

// What a list row says of a title before its details are fetched, under the
// names DownloadManager saves them by.
function about(item) {
    if (!item)
        return {}
    const source = (item.mediaSources || []).find(source => source.streams?.length)
    const video = source && source.streams.find(stream => stream.type === "Video")
    return {
        "size": item.mediaSources?.length === 1 ? Number(item.mediaSources[0].size || 0) : 0,
        "runtimeTicks": Number(item.runtimeTicks || 0),
        "videoHeight": video ? Number(video.height) : 0,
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
    const total = Number(job && (job.total > 0 ? job.total : job.estimated))
    return total > 0 ? Math.min(100, Math.floor(Number(job.received) / total * 100)) : -1
}

// What a queued download waits for, when it is not only its turn.
function waiting(job) {
    if (job.elsewhere)
        return qsTr("In your other Spool window")
    if (job.waiting === "checking")
        return qsTr("Checking the download folder…")
    if (job.waiting === "drive")
        return job.error || qsTr("Plug in the drive to continue.")
    if (job.waiting === "choice")
        return qsTr("Waiting for your choice")
    if (job.waiting === "server")
        return qsTr("Waiting for the server")
    if (job.waiting === "signIn")
        return qsTr("Waiting for sign-in")
    if (job.waiting === "credentials")
        return qsTr("Unlock your credential store to continue.")
    if (job.waiting === "certificate")
        return qsTr("Waiting until you trust the server’s certificate")
    if (job.waiting === "account")
        return qsTr("Waiting for the account to open")
    // Also true on a hotspot, which is Wi-Fi with somebody's data limit.
    return job.waiting === "wifi" ? qsTr("Waiting for Wi-Fi without a data limit") : job.waiting === "network" ? qsTr("Waiting for a connection") : ""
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

// Said before a pause and while it lasts.
function restartNotice() {
    return qsTr("A converted download starts again from the beginning.")
}

const actions = {
    "signIn": { "label": QT_TR_NOOP("Sign in again"), "icon": "login" },
    "unlock": { "label": QT_TR_NOOP("Try again"), "icon": "refresh" },
    "now": { "label": QT_TR_NOOP("Download now"), "icon": "download" },
    "pause": { "label": QT_TR_NOOP("Pause"), "icon": "pause" },
    "resume": { "label": QT_TR_NOOP("Resume"), "icon": "play_arrow" },
    "keep": { "label": QT_TR_NOOP("Keep it"), "icon": "check" },
    "retry": { "label": QT_TR_NOOP("Try again"), "icon": "refresh" },
    "play": { "label": QT_TR_NOOP("Play offline"), "icon": "play_arrow" },
    "cancel": { "label": QT_TR_NOOP("Cancel download"), "icon": "close" },
    "delete": { "label": QT_TR_NOOP("Delete downloaded file"), "icon": "delete" },
    "remove": { "label": QT_TR_NOOP("Remove"), "icon": "delete" }
}

function actionInfo(name) {
    const entry = actions[name]
    if (!entry)
        return { "label": "", "icon": "" }
    return { "label": qsTr(entry.label), "icon": entry.icon }
}

// The names of the actions one title has now, what ends it last.
function offers(job, enabled) {
    const state = String(job.state || "")
    if (!state || state === "removing" || job.elsewhere)
        return []
    const here = state === "complete" && job.missing !== "file"
    return [
        job.waiting === "signIn" && "signIn",
        job.waiting === "credentials" && "unlock",
        job.waiting === "wifi" && "now",
        unfinished(job) && state !== "paused" && "pause",
        enabled && state === "paused" && "resume",
        enabled && (ended(job) || (state === "complete" && !here)) && "retry",
        enabled && job.keep && "keep",
        here && !job.missing && "play",
        unfinished(job) ? "cancel" : here && !job.missing ? "delete" : "remove"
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
                          "title": qsTr("%1 · %2 of %3").arg(job.series).arg(done).arg(series.length),
                          "spoken": qsTr("%1, %2 of %3 downloaded").arg(job.series).arg(done).arg(series.length)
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
        return qsTr("Download")
    case "queued":
        return waiting(job) || qsTr("Waiting to download")
    case "preparing":
        return waiting(job) || qsTr("Preparing download")
    case "downloading":
        return percent(job) >= 0 ? qsTr("Downloading, %1%").arg(percent(job)) : qsTr("Downloading")
    case "paused":
        return job.error || qsTr("Download paused")
    case "removing":
        return qsTr("Removing…")
    case "done":
        return qsTr("Downloaded")
    default:
        return qsTr("Download failed")
    }
}
