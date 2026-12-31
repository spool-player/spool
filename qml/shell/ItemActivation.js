.pragma library
.import "RoutePolicy.js" as RoutePolicy
.import "../primitives/ItemTypes.js" as ItemTypes

// What activating an item means, in one place. Library grids, search
// results, home rows and the player's browse sheet used to each branch on
// itemType themselves, and had drifted: search opened a person's page,
// the library grid did not; search pushed a route after playing a
// container, the grid did not.
//
// This module decides and the caller acts. Keeping the decision a pure
// function of the item is what makes it testable, and what lets a caller
// with no shell -- the sheet over the player -- ask the same question and
// answer it its own way.

const CONTAINER_TYPES = ["Playlist", "Folder", "PhotoAlbum", "MusicArtist"]
const EPISODIC_TYPES = ["Series", "Season"]

function itemType(item) {
    return String((item && item.itemType) || "")
}

function watchActions(item, hasProgress) {
    const played = Boolean(item.played)
    const actions = [{
        action: "played", icon: played ? "visibility" : "visibility_off",
        label: played ? qsTr("Mark unwatched") : qsTr("Mark watched"), checkable: true, checked: played
    }]
    const type = itemType(item)
    if (!hasChildren(item) && (hasProgress || Number(item.resumeTicks) > 0))
        actions.push({ action: "clear", icon: "replay", label: qsTr("Clear progress") })
    if ((type === "Episode" || type === "Season") && item.seriesId)
        actions.push({ action: "series", icon: "live_tv", label: qsTr("Go to series") })
    return actions
}

function mark(item, action, state) {
    const covered = item.coveredItemIds || []
    if (action === "clear")
        state.clearProgress(item.movieId, covered)
    else
        state.setPlayed(item.movieId, !item.played, covered)
}

// Something whose children are played as a run rather than opened.
function isContainer(item) {
    return CONTAINER_TYPES.indexOf(itemType(item)) >= 0
}

// Something that holds episodes, so it can be drilled into or queued whole.
function isEpisodic(item) {
    return EPISODIC_TYPES.indexOf(itemType(item)) >= 0
}

// True where activating should descend rather than open a details page,
// which is what the compact sheet wants to know.
function hasChildren(item) {
    return isEpisodic(item) || isContainer(item) || itemType(item) === "MusicAlbum" || itemType(item) === "BoxSet"
}

// A Live TV library opens its own account's lineup, when that account offers
// Live TV; otherwise it is a library like any other and this says false.
function openLiveTvLibrary(library, liveTv, sources, shell) {
    const libraryId = String((library && library.libraryId) || "")
    if (!shell || String((library && library.collectionType) || "") !== "livetv" || !liveTv.offers(libraryId))
        return false
    const accountId = sources.accountOf(libraryId)
    // The page stays built, perhaps from another account's visit, and reads the route only once.
    liveTv.accountId = accountId
    shell.pushRoute("liveTv", {
        "accountId": accountId
    })
    return true
}

// context: { source, returnRoute, browseRoute }
// browseRoute is where to land after playing a container; empty means the
// caller is already looking at it.
function plan(item, context) {
    const ctx = context || ({})
    const type = itemType(item)
    if (type === "Audio")
        return {
            "action": "playModel",
            "browseRoute": ""
        }
    if (type === "Person")
        return {
            "action": "person",
            "person": {
                "id": String((item && item.movieId) || ""),
                "name": String((item && item.title) || ""),
                "type": "Person",
                "imageTag": String((item && (item.posterTag || item.imageTag)) || "")
            }
        }
    if (isContainer(item))
        return {
            "action": "playModel",
            "browseRoute": String(ctx.browseRoute || "")
        }
    // A channel, or a programme on now, tunes in when its own account offers
    // Live TV; a programme later on, or a channel from any other account,
    // opens its details as it always did.
    if ((type === "TvChannel" || type === "TvProgram") && item.playable === true)
        return {
            "action": "playModel",
            "browseRoute": ""
        }
    return {
        "action": "details",
        "source": type === "MusicAlbum" ? "album" : String(ctx.source || "movies"),
        "returnRoute": String(ctx.returnRoute || "")
    }
}

// App and shell arrive as arguments because a library module has no QML
// context of its own to find singletons in.
function perform(decision, app, shell, model, index) {
    if (!decision)
        return false
    if (decision.action === "person") {
        if (!shell || decision.person.id.length <= 0)
            return false
        shell.openPerson(decision.person)
        return true
    }
    if (decision.action === "playModel") {
        if (!app)
            return false
        app.playFromModel(model, index)
        if (decision.browseRoute.length > 0 && shell)
            shell.pushRoute(decision.browseRoute)
        return true
    }
    if (!shell)
        return false
    shell.openDetailsAt(model, index, decision.source, decision.returnRoute)
    return true
}

function open(item, context, app, shell, model, index) {
    return perform(plan(item, context), app, shell, model, index)
}

// What Play does for an item, on its page and in its menu: "item" plays it,
// "episodes" plays a show or season from its next episode, and "" is nothing.
function playKind(item) {
    const type = itemType(item)
    if (type === "Series")
        return RoutePolicy.itemIdFor(item).length > 0 ? "episodes" : ""
    if (type === "Season")
        return RoutePolicy.itemIdFor(item).length > 0 && item.seriesId ? "episodes" : ""
    return RoutePolicy.itemIdFor(item).length > 0 && ItemTypes.isPlayable(item) ? "item" : ""
}

// The list may have changed since the item was shown, so its row is found
// again by ID; an item that has left the list is fetched and played alone.
// `entryId` tells one copy in a playlist from another.
function playItem(app, itemId, entryId, model, index, fromStart, explicitSource) {
    const row = RoutePolicy.modelIndexForItemId(model, itemId, index, entryId)
    if (row >= 0)
        app.playFromModel(model, row, fromStart === true, explicitSource === true)
    else
        app.playItemId(itemId, fromStart === true, explicitSource === true)
}

function play(item, entryId, app, model, index, fromStart) {
    const kind = playKind(item)
    const itemId = RoutePolicy.itemIdFor(item)
    if (kind === "episodes") {
        const season = itemType(item) === "Season"
        app.playEpisodicContainer(season ? String(item.seriesId) : itemId, season ? itemId : "")
    } else if (kind === "item") {
        playItem(app, itemId, entryId, model, index, fromStart)
    }
    return kind.length > 0
}

// Queue a thing, or everything inside it. A season queued whole is the
// difference between one press and twenty-two.
// A season's own details need not name its series; the page that knows it says so.
function queue(app, item, next, seriesId) {
    const type = String(item.itemType || "")
    const id = String(item.movieId || item.id || "")
    if (type === "Season")
        app.queueEpisodicContainer(String(seriesId || item.seriesId || ""), id, next)
    else if (type === "Series")
        app.queueEpisodicContainer(id, "", next)
    else if (next)
        app.playNextFromItem(item)
    else
        app.addToQueueFromItem(item)
}
