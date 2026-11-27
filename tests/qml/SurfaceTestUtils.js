.pragma library

// Inspect the rendered visual tree without adding test hooks to production QML.
function all(root, predicate) {
    let found = []
    if (!root)
        return found
    if (predicate(root))
        found.push(root)
    const children = root.children || []
    for (let i = 0; i < children.length; ++i)
        found = found.concat(all(children[i], predicate))
    return found
}

function find(root, predicate) {
    return all(root, predicate)[0] || null
}

function text(root, value) {
    return find(root, item => item.text === value && item.visible)
}

function list(root) {
    return find(root, item => typeof item.itemAtIndex === "function" && item.currentIndex !== undefined)
}
