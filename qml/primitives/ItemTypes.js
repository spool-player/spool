.pragma library

// Human-readable words for every provider item type in sdk/provider.d.ts.
// Unknown types pass through unchanged so new provider kinds stay legible.
const TYPE_LABELS = {
    "Movie": "Film",
    "Series": "Series",
    "Season": "Season",
    "Episode": "Episode",
    "Audio": "Track",
    "AudioBook": "Audiobook",
    "MusicAlbum": "Album",
    "MusicArtist": "Artist",
    "Playlist": "Playlist",
    "BoxSet": "Collection",
    "Folder": "Folder",
    "Video": "Video",
    "MusicVideo": "Music video",
    "Book": "Book",
    "Photo": "Photo",
    "PhotoAlbum": "Photo album",
    "TvChannel": "TV channel",
    "TvProgram": "TV programme",
    "Trailer": "Trailer",
    "Person": "Person"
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
    return Object.prototype.hasOwnProperty.call(TYPE_LABELS, raw) ? TYPE_LABELS[raw] : raw
}

function icon(type) {
    return TYPE_ICONS[String(type || "")] || "movie"
}

function supportsWatchedState(type) {
    return WATCHABLE_TYPES.indexOf(String(type || "")) >= 0
}

function isContainer(type) {
    return CONTAINER_TYPES.indexOf(String(type || "")) >= 0
}

function unplayedCount(item) {
    if (!item || item.tunable || !isContainer(item.itemType) || item.unplayedCount === undefined
            || item.unplayedCount === null)
        return -1
    const count = Number(item.unplayedCount)
    return Number.isFinite(count) && count >= 0 ? Math.floor(count) : -1
}

function unplayedLabel(count) {
    return count > 99 ? "99+" : count > 0 ? String(count) : ""
}

// Whether the play queue takes this item. One from a model says so itself;
// a stand-in for an item still loading is judged by its type.
function isPlayable(item) {
    if (!item)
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

// Audiobooks and trailers resume like films but carry no watched mark.
function showsProgress(item) {
    return Boolean(item) && !item.tunable && (supportsWatchedState(item.itemType) || item.itemType === "AudioBook"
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
    if (isContainer(item.itemType)) {
        if (Number(item.recursiveItemCount || 0) <= 0)
            return false
        const unplayed = unplayedCount(item)
        if (unplayed >= 0)
            return unplayed === 0
    }
    return Boolean(item.played)
}
