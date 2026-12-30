// createSource() resumes a generator by the given route; healthy sources use the engine's own iterators.
function* steps() { yield 1; }

const routes = {
    next() { steps().next(); },
    loop() { for (const step of steps()) return step; },
    spread() { return [...steps()]; },
    method() { ({ *steps() { yield 1; } }).steps().next(); },
    construct() { Object.getPrototypeOf(steps).constructor('yield 1')().next(); }
};

export function createSource(configuration) {
    if (configuration.route)
        routes[configuration.route]();
    return { iterate: () => ({ values: [...[1], ...new Set([2]), ...new Map([[3, 4]]).values()] }) };
}
