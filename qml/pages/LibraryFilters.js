.pragma library

function watchedChoices() {
    return [{ value: "", label: qsTr("All") },
        { value: "unwatched", label: qsTr("Unwatched") },
        { value: "inProgress", label: qsTr("In Progress") },
        { value: "watched", label: qsTr("Watched") }]
}

function ratingText(value) {
    return qsTr("%1+ / 10").arg(value)
}

function yearText(from, to) {
    if (from && to)
        return from === to ? String(from) : qsTr("%1–%2").arg(from).arg(to)
    return from ? qsTr("From %1").arg(from) : qsTr("Through %1").arg(to)
}

function isNarrowingChoice(entry) {
    if (!entry || entry.section)
        return false
    if (entry.kind === "scalar")
        return entry.value !== null && entry.value !== undefined && entry.value !== ""
    if (entry.kind === "yearRange")
        return Boolean(entry.value || entry.to)
    return true
}

function selectionStyleFor(entry) {
    if (!entry)
        return "check"
    return entry.kind === "scalar" || entry.kind === "yearRange" ? "radio" : "check"
}

function richChoices(query, genres, years) {
    const entries = []
    function section(label) {
        entries.push({ section: true, label: label })
    }
    function scalar(sectionName, key, label, value, active) {
        entries.push({ kind: "scalar", selectionStyle: "radio", sectionName: sectionName, label: label, key: key,
                          value: value, checked: (query[key] || null) === value,
                          active: active && query[key] === value })
    }
    const status = qsTr("Watched state")
    section(status)
    for (const option of watchedChoices())
        scalar(status, "watched", option.label, option.value || null, Boolean(option.value))

    const genresTitle = qsTr("Genres")
    const selected = Array.from(query.genres || [])
    const options = Array.from(genres)
    for (const genre of selected) {
        if (!options.includes(genre))
            options.push(genre)
    }
    section(genresTitle)
    for (const genre of options) {
        const checked = selected.includes(genre)
        entries.push({ kind: "list", selectionStyle: "check", sectionName: genresTitle, label: genre, key: "genres",
                          value: genre, checked: checked, active: checked })
    }

    const decade = qsTr("Decade")
    section(decade)
    const from = Number(query.yearFrom || 0)
    const to = Number(query.yearTo || 0)
    function decadeChoice(start, end, label, checked) {
        entries.push({ kind: "yearRange", selectionStyle: "radio", sectionName: decade, label: label, value: start,
                          to: end, checked: checked })
    }
    decadeChoice(0, 0, qsTr("Any year"), !from && !to)
    const currentYear = Math.min(new Date().getFullYear(), 2200)
    const availableYears = Array.from(years, Number).filter(year => year >= 1800 && year <= 2200)
    const earliest = Math.min(1900, ...availableYears, from || 2200, to || 2200)
    const latest = Math.max(currentYear, ...availableYears, from, to)
    for (let start = Math.floor(latest / 10) * 10; start >= earliest - earliest % 10; start -= 10) {
        const end = Math.min(start + 9, 2200)
        decadeChoice(start, end, qsTr("%1s").arg(start), from === start && to === end)
    }

    const specificYears = qsTr("Specific years")
    const selectedYears = Array.from(query.years || [], Number)
    const candidates = [...new Set(availableYears.concat(selectedYears))].sort((a, b) => b - a)
    section(specificYears)
    for (const year of candidates) {
        entries.push({ kind: "list", selectionStyle: "check", sectionName: specificYears, label: String(year),
                          key: "years", value: String(year), checked: selectedYears.includes(year) })
    }

    function yearBounds(title, key) {
        section(title)
        scalar(title, key, qsTr("Any"), null, false)
        const candidates = availableYears.length ? [...new Set(availableYears.concat(from || [], to || []))] : []
        if (!availableYears.length) {
            for (let year = latest; year >= earliest; --year)
                candidates.push(year)
        }
        candidates.sort((a, b) => b - a)
        for (const year of candidates)
            scalar(title, key, String(year), year, false)
    }
    yearBounds(qsTr("From year"), "yearFrom")
    yearBounds(qsTr("Through year"), "yearTo")

    const minimum = qsTr("Minimum rating")
    section(minimum)
    scalar(minimum, "minRating", qsTr("Any rating"), null, false)
    const ratings = Array.from({ length: 19 }, (_, index) => 10 - index * 0.5)
    if (query.minRating && !ratings.includes(query.minRating)) {
        ratings.push(query.minRating)
        ratings.sort((a, b) => b - a)
    }
    for (const rating of ratings)
        scalar(minimum, "minRating", ratingText(rating), rating, true)
    return entries
}

function chips(query, choices) {
    const result = []
    const from = Number(query.yearFrom || 0)
    const to = Number(query.yearTo || 0)
    if (from || to)
        result.push({ label: yearText(from, to), sectionName: qsTr("Year range"), kind: "yearRange", value: 0, to: 0 })
    for (const entry of choices) {
        if (entry.checked && (entry.active || entry.kind === "list" || entry.kind === "bool"
                              || entry.kind === "nullableBool"))
            result.push(entry)
    }
    return result
}
