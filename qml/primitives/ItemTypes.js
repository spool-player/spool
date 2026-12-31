.pragma library

// Human-readable words for every provider item type in sdk/provider.d.ts.
// Unknown types pass through unchanged so new provider kinds stay legible.
const TYPE_LABELS = {
    "Movie": QT_TR_NOOP("Film"),
    "Series": QT_TR_NOOP("Series"),
    "Season": QT_TR_NOOP("Season"),
    "Episode": QT_TR_NOOP("Episode"),
    "Audio": QT_TR_NOOP("Track"),
    "AudioBook": QT_TR_NOOP("Audiobook"),
    "MusicAlbum": QT_TR_NOOP("Album"),
    "MusicArtist": QT_TR_NOOP("Artist"),
    "Playlist": QT_TR_NOOP("Playlist"),
    "BoxSet": QT_TR_NOOP("Collection"),
    "Folder": QT_TR_NOOP("Folder"),
    "Video": QT_TR_NOOP("Video"),
    "MusicVideo": QT_TR_NOOP("Music video"),
    "Book": QT_TR_NOOP("Book"),
    "Photo": QT_TR_NOOP("Photo"),
    "PhotoAlbum": QT_TR_NOOP("Photo album"),
    "TvChannel": QT_TR_NOOP("TV channel"),
    "TvProgram": QT_TR_NOOP("TV programme"),
    "Trailer": QT_TR_NOOP("Trailer"),
    "Person": QT_TR_NOOP("Person")
}

// What stands in for missing artwork; any other type is a film.
const TYPE_ICONS = {
    "Audio": "music_note",
    "MusicAlbum": "music_note",
    "MusicArtist": "person",
    "Person": "person",
    "Episode": "tv",
    "Season": "tv",
    "Series": "tv"
}

const WATCHABLE_TYPES = ["Movie", "Episode", "Video", "MusicVideo", "Series", "Season", "BoxSet"]
const CONTAINER_TYPES = ["Series", "Season", "BoxSet"]

// What the play queue takes: the same list as isPlayableItem in
// src/media/MediaTypes.cpp. Live TV also needs its account to offer tuning.
const QUEUEABLE_TYPES = ["Movie", "Episode", "MusicVideo", "Video", "Audio", "AudioBook", "Trailer"]

function label(type) {
    const raw = String(type || "")
    if (raw.length === 0)
        return ""
    return Object.prototype.hasOwnProperty.call(TYPE_LABELS, raw) ? qsTr(TYPE_LABELS[raw]) : raw
}

function icon(type) {
    return TYPE_ICONS[String(type || "")] || "movie"
}

function supportsWatchedState(type) {
    return WATCHABLE_TYPES.indexOf(String(type || "")) >= 0
}

function unplayedCount(item) {
    if (!item || item.tunable || CONTAINER_TYPES.indexOf(String(item.itemType || "")) < 0
            || item.unplayedCount === undefined || item.unplayedCount === null)
        return -1
    const count = Number(item.unplayedCount)
    return Number.isFinite(count) && count >= 0 ? Math.floor(count) : -1
}

function unplayedLabel(item) {
    const count = unplayedCount(item)
    return count > 99 ? "99+" : count > 0 ? String(count) : ""
}

// Whether the play queue takes this item. One from a model says so itself;
// a stand-in for an item still loading is judged by its type. A title its
// source only lists has nothing to play.
function isPlayable(item) {
    if (!item || item.lookupOnly)
        return false
    if (item.playable !== undefined)
        return Boolean(item.playable)
    return QUEUEABLE_TYPES.indexOf(String(item.itemType || "")) >= 0
}

// The same rule as isMeaningfulResumePosition in src/media/MediaTypes.cpp.
function canResume(item) {
    const resumeTicks = Number(item && item.resumeTicks || 0)
    const runtimeTicks = Number(item && item.runtimeTicks || 0)
    return resumeTicks >= 50000000 && (runtimeTicks <= 0 || resumeTicks < runtimeTicks)
}

// The same rule as keepsPlace in src/media/MediaTypes.cpp.
function keepsPlace(item) {
    if (item.itemType !== "Audio")
        return true
    const runtimeTicks = Number(item.runtimeTicks || 0)
    return runtimeTicks > 0 ? runtimeTicks >= 12000000000 : Number(item.resumeTicks || 0) > 6000000000
}

// Some sources call both songs and long spoken recordings Audio.
function isSong(type, runtimeTicks) {
    return type === "Audio" && !keepsPlace({itemType: type, runtimeTicks})
}

// Audiobooks, trailers and long recordings resume like films but carry no watched mark.
function showsProgress(item) {
    return Boolean(item) && !item.tunable && keepsPlace(item)
            && (supportsWatchedState(item.itemType) || item.itemType === "AudioBook" || item.itemType === "Audio"
                || item.itemType === "Trailer")
}

// How much of the item has been played, 0 to 1; 0 when there is nothing to
// show. A bar also needs a known length.
function progress(item) {
    if (!showsProgress(item) || !canResume(item))
        return 0
    const runtimeTicks = Number(item.runtimeTicks || 0)
    return runtimeTicks > 0 ? Number(item.resumeTicks) / runtimeTicks : 0
}

function isWatched(item) {
    if (!item || item.tunable || !supportsWatchedState(item.itemType))
        return false
    const unplayed = unplayedCount(item)
    return unplayed >= 0 ? unplayed === 0 : Boolean(item.played)
}

function durationText(ticks) {
    const totalSeconds = Math.floor(Number(ticks || 0) / 10000000)
    if (totalSeconds <= 0)
        return ""
    const hours = Math.floor(totalSeconds / 3600)
    const minutes = Math.floor((totalSeconds % 3600) / 60)
    const seconds = totalSeconds % 60
    const sec = seconds < 10 ? "0" + seconds : String(seconds)
    if (hours > 0)
        return hours + ":" + (minutes < 10 ? "0" + minutes : String(minutes)) + ":" + sec
    return minutes + ":" + sec
}
