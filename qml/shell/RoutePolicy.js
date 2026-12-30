.pragma library
.import "../primitives/ItemTypes.js" as ItemTypes

function itemIdFor(item) {
    return item ? String(item.movieId || item.itemId || item.id || "") : ""
}

// Which copy of its item this is, in a list that can hold several.
function entryIdFor(item) {
    return item ? String(item.playlistItemId || item.entryId || "") : ""
}

// Where a page was left, kept with its route as text: the row, the card's
// position in it and its title.
function placeKey(zone, index, item) {
    return JSON.stringify([String(zone || ""), Math.max(0, Number(index) || 0), itemIdFor(item)])
}

function parsePlace(key) {
    if (String(key || "").charAt(0) !== "[")
        return null
    try {
        const parts = JSON.parse(key)
        return {
            zone: String(parts[0]),
            index: Number(parts[1]) || 0,
            id: String(parts[2] || "")
        }
    } catch (error) {
        return null
    }
}

// The row's card for a place, its own position first: a person can be in a
// cast twice. -1 when the title is not there.
function placeIndex(place, count, itemAt) {
    if (place.id.length <= 0)
        return -1
    if (place.index < count && itemIdFor(itemAt(place.index)) === place.id)
        return place.index
    for (let i = 0; i < count; ++i) {
        if (itemIdFor(itemAt(i)) === place.id)
            return i
    }
    return -1
}

function itemTypeFor(item) {
    return item ? String(item.itemType || item.type || "") : ""
}

function personContext(args) {
    const routeArgs = args || ({})
    return {
        id: String(routeArgs.personId || ""),
        name: String(routeArgs.personName || "Person"),
        role: String(routeArgs.personRole || ""),
        type: String(routeArgs.personType || "Person"),
        imageTag: String(routeArgs.personImageTag || "")
    }
}

function modelCount(model) {
    if (!model)
        return 0
    return model.count !== undefined ? Number(model.count) : model.rowCount ? model.rowCount() : 0
}

function modelItem(model, index) {
    return model && model.get && index >= 0 && index < modelCount(model) ? model.get(index) : ({})
}

// The row showing an item: with `entryId`, that copy of it and no other.
function modelIndexForItemId(model, itemId, fallbackIndex, entryId) {
    const count = modelCount(model)
    const id = String(itemId || "")
    if (id.length > 0) {
        const entry = String(entryId || "")
        const matches = item => itemIdFor(item) === id && (entry.length <= 0 || entryIdFor(item) === entry)
        // Its own row first, for a list that repeats titles without saying which is which.
        const own = Number(fallbackIndex || 0)
        if (matches(modelItem(model, own)))
            return own
        for (let i = 0; i < count; ++i) {
            if (matches(model.get(i)))
                return i
        }
        // A route's identity survives its source model being refreshed or
        // reused by another page. Never turn it into a different item.
        return -1
    }
    return count > 0 ? Math.max(0, Math.min(Number(fallbackIndex || 0), count - 1)) : -1
}

// The playlist or collection whose rows `model` holds, empty for any other
// model or listing. Every listing shares the one browse session.
function containerShown(model, browse) {
    return browse && model === browse.items ? String(browse.containerId || "") : ""
}

function detailsContext(args, browse) {
    const routeArgs = args || ({})
    const requested = routeArgs.model || (browse ? browse.items : null)
    const containerId = String(routeArgs.containerId || "")
    const entryId = String(routeArgs.entryId || "")
    // Once the session has moved on to another list, a row found there is not
    // the one this page was opened from. A route recovered after a restart no
    // longer says which list that was.
    const moved = routeArgs.containerId !== undefined && containerShown(requested, browse) !== containerId
    const model = moved ? null : requested
    const id = String(routeArgs.itemId || "")
    const index = modelIndexForItemId(model, id, routeArgs.focusIndex, entryId)
    let item = modelItem(model, index)
    if (itemIdFor(item).length <= 0 && id.length > 0) {
        // The row this was opened from can be refilled by the page itself --
        // a series' seasons become the season's episodes. Fall back to the
        // copy taken at navigation, not a bare title, so nothing on the page
        // disappears while the full details load.
        const snapshot = routeArgs.snapshot
        const itemType = String(routeArgs.itemType || "Video")
        item = snapshot && itemIdFor(snapshot) === id ? snapshot : {
                                                            movieId: id,
                                                            itemType: itemType,
                                                            title: String(routeArgs.title || qsTr("Selected item")),
                                                            seriesId: String(routeArgs.seriesId || ""),
                                                            seasonId: String(routeArgs.seasonId || ""),
                                                            playable: ItemTypes.isPlayable({
                                                                                               itemType: itemType
                                                                                           })
                                                        }
    }
    if (!item.seriesName && String(routeArgs.seriesName || "").length > 0)
        item = Object.assign({}, item, {
                                 seriesName: String(routeArgs.seriesName)
                             })
    return {
        model: model,
        index: index,
        item: item,
        containerId: containerId,
        entryId: entryId,
        source: String(routeArgs.source || "movies"),
        returnRoute: String(routeArgs.returnRoute || "libraryGrid")
    }
}

function normalizeDetailsRoute(request, browse, currentRoute) {
    const nextModel = request && request.model ? request.model : browse ? browse.items : null
    const focusIndex = Math.max(0, Number(request && request.focusIndex !== undefined ? request.focusIndex : 0))
    const row = modelItem(nextModel, focusIndex)
    const requestedItemId = request ? String(request.itemId || "") : ""
    const fallbackItem = !requestedItemId || itemIdFor(row) === requestedItemId ? row : ({})
    const itemId = requestedItemId.length > 0 ? requestedItemId : itemIdFor(fallbackItem)
    if (itemId.length <= 0)
        return null

    const own = itemIdFor(fallbackItem) === itemId
    return {
        model: nextModel,
        itemId: itemId,
        entryId: own ? entryIdFor(fallbackItem) : "",
        containerId: containerShown(nextModel, browse),
        itemType: request && request.itemType ? String(request.itemType) : itemTypeFor(fallbackItem),
        source: request && request.source ? String(request.source) : "movies",
        returnRoute: request && request.returnRoute ? String(request.returnRoute) : (currentRoute || "libraryGrid"),
        focusIndex: focusIndex,
        title: request && request.title ? String(request.title) : String(fallbackItem.title || fallbackItem.seriesName
                                                                         || ""),
        seriesId: request && request.seriesId ? String(request.seriesId) : String(fallbackItem.seriesId || ""),
        seriesName: request && request.seriesName ? String(request.seriesName) : String(fallbackItem.seriesName || ""),
        seasonId: request && request.seasonId ? String(request.seasonId) : String(fallbackItem.seasonId || ""),
        snapshot: own ? fallbackItem : null
    }
}

// Whether opening a details page from wherever we are should go on the stack
// or take the current frame's place.
//
// Details to details is a step further into the library -- an episode to its
// series, an item to something similar -- so it is pushed and Back comes back
// to where it was opened from. Landing back on details after playback is not a
// step: it stands in for the page playback was started from, and pushing it
// would put a page nobody navigated to between Back and the library. Reopening
// the same item is not a step either.
function detailsNavigationMode(currentRoute, currentArgs, nextArgs, source) {
    if (String(currentRoute || "") !== "itemDetails")
        return "push"
    if (String(source || "") === "playback")
        return "replace"
    const currentId = String((currentArgs || ({})).itemId || "")
    const nextId = String((nextArgs || ({})).itemId || "")
    return currentId.length > 0 && currentId === nextId ? "replace" : "push"
}

// `parent` names what the item belongs to when its own row may not say, as a
// series page does for its seasons.
function detailsRouteAt(model, index, source, returnRoute, currentRoute, parent, browse) {
    const focusIndex = Math.max(0, Number(index || 0))
    const item = modelItem(model, focusIndex)
    return normalizeDetailsRoute({
                                     model: model,
                                     itemId: itemIdFor(item),
                                     itemType: itemTypeFor(item),
                                     title: String(item.title || item.seriesName || ""),
                                     seriesId: String(item.seriesId || (parent && parent.seriesId) || ""),
                                     seriesName: String(item.seriesName || (parent && parent.seriesName) || ""),
                                     seasonId: String(item.seasonId || ""),
                                     source: source || "movies",
                                     returnRoute: returnRoute || currentRoute || "libraryGrid",
                                     focusIndex: focusIndex
                                 }, browse, currentRoute)
}
