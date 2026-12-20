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

const WATCHABLE_TYPES = ["Movie", "Episode", "Video", "MusicVideo", "Series", "Season", "BoxSet"]

function label(type) {
    const raw = String(type || "")
    if (raw.length === 0)
        return ""
    return Object.prototype.hasOwnProperty.call(TYPE_LABELS, raw) ? TYPE_LABELS[raw] : raw
}

function supportsWatchedState(type) {
    return WATCHABLE_TYPES.indexOf(String(type || "")) >= 0
}

// Audiobooks resume like films but carry no watched mark.
function showsProgress(item) {
    return Boolean(item) && !item.tunable && (supportsWatchedState(item.itemType) || item.itemType === "AudioBook")
}

// The same rule as isMeaningfulResumePosition in src/media/MediaTypes.cpp.
function isInProgress(item) {
    if (!showsProgress(item))
        return false
    const resumeTicks = Number(item.resumeTicks || 0)
    const runtimeTicks = Number(item.runtimeTicks || 0)
    return resumeTicks >= 50000000 && (runtimeTicks <= 0 || resumeTicks < runtimeTicks)
}

// How much of the item has been played, 0 to 1; 0 when there is nothing to show.
function progress(item) {
    const runtimeTicks = Number(item && item.runtimeTicks || 0)
    return isInProgress(item) && runtimeTicks > 0 ? Number(item.resumeTicks) / runtimeTicks : 0
}

function isWatched(item) {
    return Boolean(item) && !item.tunable && supportsWatchedState(item.itemType) && Boolean(item.played)
}
