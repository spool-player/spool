.pragma library

// The expanded page and the device menu can be on screen together.
const pages = new Set()

function update(page, visible) {
    if (visible)
        pages.add(page)
    else
        pages.delete(page)
    let chooser = false
    let queue = false
    for (const other of pages) {
        if (other.remote === page.remote) {
            chooser = chooser || other.choosing
            queue = queue || other.attached && other.queueOpen
        }
    }
    page.remote.setChooserVisible(chooser)
    page.remote.setQueueVisible(queue)
}
