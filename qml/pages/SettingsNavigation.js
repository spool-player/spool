.pragma library

// `platform` is the Platform singleton. It is passed whole rather than as a
// growing list of booleans, because every caller has it and each new
// form-factor question would otherwise add another positional argument.
function platformSupported(row, platform) {
    if (!row)
        return false
    if (row.platform === "desktop" && platform.isTV)
        return false
    if (row.platform === "colourKeys" && !(platform.isWebOS || (platform.isAndroid && platform.isTV)))
        return false
    if (row.platform === "webos" && !platform.isWebOS)
        return false
    if (row.platform === "android" && !platform.isAndroid)
        return false
    if (row.platform === "macOS" && Qt.platform.os !== "osx")
        return false
    if (row.platform === "Apple" && !["osx", "ios", "tvos"].includes(Qt.platform.os))
        return false
    return true
}

function platformLabel(platform) {
    switch (platform) {
    case "desktop":
        return qsTr("Computers, phones and tablets")
    case "colourKeys":
        return qsTr("webOS and Android TV")
    case "webos":
        return qsTr("webOS")
    case "android":
        return qsTr("Android")
    case "Apple":
        return qsTr("Apple devices")
    case "macOS":
        return qsTr("macOS")
    }
    return ""
}

function cacheDescription(ahead, behind) {
    // At 8 megabits per second a film uses one decimal MB per second.
    const duration = mib => {
        const seconds = mib * 1.048576
        return seconds < 60 ? qsTr("%1 sec").arg(Math.round(seconds)) : qsTr("%1 min").arg(Math.round(seconds / 60))
    }
    return qsTr("Keeps about %1 behind (%2 MB) and loads about %3 ahead (%4 MB) for a typical film.")
        .arg(duration(behind)).arg(behind).arg(duration(ahead)).arg(ahead)
}

function dependencyLabel(row, value) {
    if (row.type === "toggle" || row.serverToggle)
        return String(value) === "true" ? qsTr("On") : qsTr("Off")
    const index = (row.choiceValues || []).indexOf(value)
    return (row.choiceLabels || [])[index] || ""
}

function rowAvailable(row, platform, hdrPlayback, valueForKey) {
    if (!platformSupported(row, platform))
        return false
    if (row.requiresHdrPlayback && !hdrPlayback)
        return false
    if (row.dependsOnKey && String(valueForKey(row.dependsOnKey)) !== String(row.dependsOnValue))
        return false
    return true
}

function rowsDependOnSetting(rowsByKey, key) {
    if (!key)
        return false
    for (const rowKey in rowsByKey) {
        const row = rowsByKey[rowKey]
        if (row && row.dependsOnKey === key)
            return true
    }
    return false
}

// Flatten hand-authored sections into a MenuListView model. resolve(key)
// returns the spec to show for a key, or a falsy value to leave it out; a
// section whose rows all drop out takes its header with it. Header entries are
// tagged so MenuListView's default rowEnabled skips over them.
function sectionedRows(sections, resolve) {
    const rows = []
    for (let s = 0; s < sections.length; ++s) {
        const section = sections[s]
        const visible = []
        for (let k = 0; k < section.keys.length; ++k) {
            const spec = resolve(section.keys[k])
            if (spec) {
                visible.push({
                                 "section": false,
                                 "spec": spec
                             })
            }
        }
        if (visible.length === 0)
            continue
        rows.push({
                      "section": true,
                      "spec": {
                          "title": section.title
                      }
                  })
        for (let v = 0; v < visible.length; ++v)
            rows.push(visible[v])
    }
    return rows
}

function firstActionableRow(rows, start) {
    for (let index = Math.max(0, start); index < rows.length; ++index) {
        if (!rows[index].section)
            return index
    }
    return -1
}

function detailLevel(row) {
    return row && row.level !== undefined ? Number(row.level) : 0
}

function clampIndex(index, count) {
    if (count <= 0)
        return -1
    return Math.max(0, Math.min(count - 1, index))
}

function rowCount(rows) {
    if (!rows)
        return 0
    return rows.count !== undefined ? Number(rows.count) : Number(rows.length || 0)
}

function rowAt(rows, index) {
    if (!rows || index < 0 || index >= rowCount(rows))
        return null
    return rows.get ? rows.get(index) : rows[index]
}

function indexForRowKey(rows, key) {
    for (let index = 0; index < rowCount(rows); ++index) {
        const row = rowAt(rows, index)
        if (row && row.rowKey === key)
            return index
    }
    return -1
}

function nearestRowKey(rows, sourceIndex) {
    let best = null
    let bestDistance = Number.POSITIVE_INFINITY
    for (let index = 0; index < rowCount(rows); ++index) {
        const row = rowAt(rows, index)
        if (!row)
            continue
        const distance = Math.abs(Number(row.sourceIndex) - Number(sourceIndex))
        const precedes = Number(row.sourceIndex) <= Number(sourceIndex)
        const bestPrecedes = best && Number(best.sourceIndex) <= Number(sourceIndex)
        if (distance < bestDistance || (distance === bestDistance && precedes && !bestPrecedes)) {
            best = row
            bestDistance = distance
        }
    }
    return best ? String(best.rowKey || "") : ""
}

function reconcileRows(model, nextRows) {
    const oldCount = rowCount(model)
    const nextCount = rowCount(nextRows)
    let prefix = 0
    while (prefix < oldCount && prefix < nextCount
           && rowAt(model, prefix).rowKey === rowAt(nextRows, prefix).rowKey)
        ++prefix

    let suffix = 0
    while (suffix < oldCount - prefix && suffix < nextCount - prefix
           && rowAt(model, oldCount - suffix - 1).rowKey === rowAt(nextRows, nextCount - suffix - 1).rowKey)
        ++suffix

    const removeCount = oldCount - prefix - suffix
    if (removeCount > 0)
        model.remove(prefix, removeCount)
    const insertCount = nextCount - prefix - suffix
    for (let index = 0; index < insertCount; ++index)
        model.insert(prefix + index, rowAt(nextRows, prefix + index))
    if (model.set) {
        for (let index = 0; index < prefix; ++index)
            model.set(index, rowAt(nextRows, index))
        for (let offset = 0; offset < suffix; ++offset) {
            const index = nextCount - suffix + offset
            model.set(index, rowAt(nextRows, index))
        }
    }
}

function valueRoute(mode, action, editsValue) {
    if (action === "up" || action === "down")
        return { "mode": "row", "effect": action === "up" ? "move-up" : "move-down" }
    if (mode === "value-editing") {
        if (action === "activate" || action === "back")
            return { "mode": "row", "effect": "end-edit" }
        return { "mode": mode, "effect": action === "left" || action === "right" ? "value" : "none" }
    }
    if (action === "activate")
        return editsValue ? { "mode": "value-editing", "effect": "begin-edit" }
                          : { "mode": "row", "effect": "activate" }
    if (action === "back")
        return { "mode": "row", "effect": "back" }
    return { "mode": "row", "effect": action === "left" || action === "right" ? "value" : "none" }
}

var categories = [
    { "id": "appearance", "title": QT_TR_NOOP("Appearance") },
    { "id": "playback", "title": QT_TR_NOOP("Playback") },
    { "id": "subtitles", "title": QT_TR_NOOP("Subtitles") },
    { "id": "streaming", "title": QT_TR_NOOP("Streaming") },
    { "id": "sources", "title": QT_TR_NOOP("Accounts") },
    { "id": "downloads", "title": QT_TR_NOOP("Downloads") },
    { "id": "diagnostics", "title": QT_TR_NOOP("Diagnostics & about") }
]

function categoryTitle(id) {
    for (let index = 0; index < categories.length; ++index)
        if (categories[index].id === id)
            return qsTr(categories[index].title)
    return qsTr("Settings")
}

function matchesSearch(row, query, choices) {
    const terms = String(query || "").toLocaleLowerCase().trim().split(/\s+/)
    const text = [row.title, row.description, row.key, row.searchKeywords, categoryTitle(row.categoryId)]
          .concat(row.choiceValues || [], choices || row.choiceLabels || []).join(" ").toLocaleLowerCase()
    for (let index = 0; index < terms.length; ++index)
        if (text.indexOf(terms[index]) < 0)
            return false
    return true
}

// Recover in the viewport that the pointer left behind, never scroll back to
// an old anchor. InputKeys owns candidate preference and visibility threshold.
function recoverVisibleSelection(view, clipItem, inputKeys) {
    if (inputKeys.selectionVisiblyUsable(view, clipItem))
        return false
    const candidate = inputKeys.topLeftVisibleCandidate(view, clipItem)
    if (candidate)
        inputKeys.focusIndexWithoutScrolling(view, candidate.index)
    return true
}

// A recovery press is not an edit gesture. Qt may send synthetic releases
// between repeats; only the physical release permits the next action.
function consumeRecoveryGesture(view, clipItem, inputKeys, gesture, key, phase, repeat) {
    if (inputKeys.consumeRecoveryGesture(gesture, key, phase, repeat, false))
        return true
    if (!recoverVisibleSelection(view, clipItem, inputKeys))
        return false
    return inputKeys.consumeRecoveryGesture(gesture, key, phase, repeat, true)
}

var subtitlePresetKey = "action/subtitleAppearancePreset"
var subtitleSections = [
    { "title": qsTr("Appearance"), "keys": [subtitlePresetKey, "subtitles/scalePercent", "subtitles/verticalPositionPercent",
        "subtitles/alwaysOverridePositionAndSize", "subtitles/allowInBlackBars"] },
    { "title": qsTr("Colour"), "keys": ["subtitles/overrideTextColor", "subtitles/textColor"] },
    { "title": qsTr("Which subtitles"), "keys": ["subtitles/language", "subtitles/mode"] }
]
var subtitleAdvancedSections = [
    { "title": qsTr("Text style"), "keys": ["subtitles/styling", "subtitles/font", "subtitles/textWeight", "subtitles/textItalic",
        "subtitles/dropShadow", "subtitles/outlineColor", "subtitles/outlineSizePercent", "subtitles/textBackground",
        "subtitles/backgroundColor", "subtitles/backgroundOpacityPercent", "subtitles/textMargin"] },
    { "title": qsTr("Image subtitles"), "keys": ["subtitles/recolorImageSubtitles", "subtitles/bitmapSharpnessPercent",
        "subtitles/bitmapShadowEnabled", "subtitles/releaseBitmapMemory"] },
    { "title": qsTr("Image subtitle shadow"), "keys": ["subtitles/bitmapShadowCoreSize", "subtitles/bitmapShadowCoreGrow",
        "subtitles/bitmapShadowCoreOpacityPercent", "subtitles/bitmapShadowSpreadEnabled",
        "subtitles/bitmapShadowSpreadSize", "subtitles/bitmapShadowSpreadGrow", "subtitles/bitmapShadowSpreadX",
        "subtitles/bitmapShadowSpreadY", "subtitles/bitmapShadowSpreadOpacityPercent", "subtitles/bitmapShadowDither"] },
    { "title": qsTr("HDR"), "keys": ["subtitles/hdrBrightnessPercent"] },
    { "title": qsTr("Start over"), "keys": ["action/resetSubtitleAppearance"] }
]

function subtitleReachableKeys(schema, platform, hdrPlayback, valueForKey) {
    const keys = {}
    const sections = subtitleSections.concat(subtitleAdvancedSections)
    for (let s = 0; s < sections.length; ++s)
        for (let k = 0; k < sections[s].keys.length; ++k)
            keys[sections[s].keys[k]] = true
    const result = []
    for (let index = 0; index < schema.length; ++index) {
        const row = schema[index]
        if (keys[row.key] && rowAvailable(row, platform, hdrPlayback, valueForKey))
            result.push(row.key)
    }
    return result
}
