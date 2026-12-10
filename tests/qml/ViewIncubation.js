.pragma library

// Rows entering an item view's cache buffer are incubated asynchronously, and
// the view keeps the pending row's index until that finishes. Moving the view
// just far enough to bring one more row into the buffer, and nothing new into
// view, leaves exactly that row in flight. Returns the row.
function startBufferIncubation(test, view) {
    const grid = view.cellWidth !== undefined
    // GridView.FlowTopToBottom and ListView.Horizontal both scroll sideways.
    const horizontal = grid ? view.flow === 1 : view.orientation === 1
    const start = item => horizontal ? item.x : item.y
    const extent = item => horizontal ? item.width : item.height
    const perLine = grid ? Math.max(1, Math.floor(horizontal ? view.height / view.cellHeight : view.width
                                                               / view.cellWidth)) : 1
    test.tryVerify(() => view.itemAtIndex(perLine) !== null, 5000, "two lines are laid out")
    const first = start(view.itemAtIndex(0))
    const stride = start(view.itemAtIndex(perLine)) - first
    // How far the buffer must reach for `row` to be created. A list appends
    // after the row before it; a grid fills the cells of a line progressively
    // (QQuickGridViewPrivate::addVisibleItems).
    const reach = row => {
        if (!grid) {
            const previous = view.itemAtIndex(row - 1)
            return start(previous) + extent(previous) + view.spacing
        }
        const column = row % perLine
        return first + Math.floor(row / perLine) * stride - stride * (perLine - column) / (perLine + 1)
    }
    const end = () => (horizontal ? view.contentX + view.width : view.contentY + view.height) + view.cacheBuffer
    let pending = 0
    test.tryVerify(() => {
                       pending = 1
                       while (view.itemAtIndex(pending) !== null)
                       ++pending
                       return reach(pending) > end()
                   }, 5000, "the cache buffer is filled")
    test.verify(pending + 1 < view.count, "rows " + pending + " and later are past the cache buffer")
    const step = Math.floor(reach(pending) - end()) + 1
    test.verify(step < (grid ? stride / (perLine + 1) : extent(view.itemAtIndex(pending - 1))),
                "a step of " + step + " brings in one row")
    if (horizontal)
        view.contentX += step
    else
        view.contentY += step
    test.verify(view.itemAtIndex(pending) === null, "row " + pending + " is still incubating")
    return pending
}
