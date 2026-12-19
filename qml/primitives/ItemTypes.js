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
