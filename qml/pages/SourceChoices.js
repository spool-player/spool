.pragma library

// A source menu row's second line: its quality, then why it may not play.
function detail(row) {
    return [row && row.quality, row && row.problem].filter(function (part) {
        return part && part.length > 0
    }).join(" · ")
}

// The rows reorder as each copy's quality arrives. Where the copy that was
// highlighted in `previous` now is in `next`, or -1.
function followHighlight(previous, highlightedIndex, next) {
    const row = previous && highlightedIndex >= 0 ? previous[highlightedIndex] : null
    const itemId = row ? String(row.itemId || "") : ""
    if (itemId.length <= 0 || !next)
        return -1
    for (let index = 0; index < next.length; ++index) {
        if (String(next[index].itemId || "") === itemId)
            return index
    }
    return -1
}
