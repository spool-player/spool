// createSource() builds the named collection by the given route. The routes are
// the ways a script can name a built-in; reachable() looks for a way round them.
const everything = Function('return this')();

const routes = {
    name(name) { return new (Function('return ' + name)())(); },
    evaluate(name) { return (0, eval)('new ' + name + '()'); },
    global(name) { return new everything[name](); },
    construct(name) { return Reflect.construct(everything[name], [], function() {}); }
};

// Names of the weak collections found by following every property and prototype
// from the global object and from values that only syntax creates.
function reachable() {
    const found = new Set(), seen = new Set();
    const queue = [everything, function*() {}, function*() {}(), [].values(), new Map().entries(),
        new Set().values(), ''[Symbol.iterator](), Promise.resolve(), new Proxy({}, {})];
    while (queue.length) {
        const value = queue.pop();
        if (value === null || (typeof value !== 'object' && typeof value !== 'function') || seen.has(value))
            continue;
        seen.add(value);
        queue.push(Object.getPrototypeOf(value));
        for (const key of Reflect.ownKeys(value)) {
            const property = Object.getOwnPropertyDescriptor(value, key);
            queue.push(property.value, property.get, property.set);
            if (key === 'name' || key === Symbol.toStringTag)
                found.add(String(property.value));
        }
    }
    return {
        weak: Array.from(found).filter(name => /^(Weak|FinalizationRegistry)/.test(name)),
        strong: ['Set', 'Map'].every(name => found.has(name))
    };
}

export function createSource(configuration) {
    if (configuration.name)
        routes[configuration.route](configuration.name);
    return { reachable: reachable };
}
