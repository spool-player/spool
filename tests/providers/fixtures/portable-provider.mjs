// Native adapter fixture: operation results and pending promises are controlled
// explicitly by the test, without network traffic or wall-clock delays.
export function createSource(config) {
    let rules = {};
    const calls = [];
    const pending = [];
    const source = {
        describe() { return {capabilities: config.capabilities || {}}; },
        configure(args) { rules = args; return {}; },
        // Drops operations so the host sees a source that never had them.
        remove(args) { for (const name of args.operations) delete source[name]; return {}; },
        state() { return {calls, pending: pending.length}; },
        release() {
            for (const finish of pending.splice(0)) finish();
            return {};
        }
    };
    for (const operation of ['browse', 'seasons', 'episodes', 'latest', 'resume', 'nextUp',
        'relatedMedia', 'personItems', 'items', 'details', 'libraries', 'browseIndex',
        'search', 'suggestions', 'favorite', 'played', 'progress', 'pastPlays', 'report', 'resolve', 'download']) {
        source[operation] = function(args) {
            calls.push({operation, args});
            const rule = rules[operation] || {};
            if (rule.windows) {
                const key = args.cursor || 'first';
                if (args.cursor && args.offset !== undefined) throw new Error('offset_with_cursor');
                if (!rule.windows[key]) throw new Error('invalid_cursor');
                return rule.windows[key];
            }
            if (rule.nonFiniteGain) return {url: 'https://fixture.invalid/file', loudness: {trackGainDb: Infinity}};
            if (rule.error) throw new Error(rule.error);
            if (rule.reject) return Promise.reject(rule.reject);
            // Chained pickers: ask for each step until its answer arrives.
            const step = (rule.chain || []).find(next => args[next.kind] === undefined);
            if (step) return {pick: step};
            const result = rule.result === undefined ? {items: [], exhausted: true} : rule.result;
            if (rule.block) return new Promise(resolve => pending.push(() => resolve(result)));
            return result;
        };
    }
    return source;
}
