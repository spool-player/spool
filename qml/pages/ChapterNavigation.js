.pragma library

// mpv chapters are ordered by their start on the source timeline. A chapter
// covers its start up to (but not including) the next chapter's start.
function titleAt(chapters, seconds) {
    for (let index = chapters.length - 1; index >= 0; --index) {
        if (seconds >= chapters[index].start)
            return String(chapters[index].title || "").trim()
    }
    return ""
}
