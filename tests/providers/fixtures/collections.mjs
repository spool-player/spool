export function createSource(config, sourceHost) {
    const capabilities = {collectionEditing: true, itemActions: true};
    const original = () => [
        {id: 'same', entryId: 'first', title: 'First occurrence', type: 'Movie'},
        {id: 'same', entryId: 'second', title: 'Second occurrence', type: 'Movie'},
        {id: 'third-media', entryId: 'third', title: 'Third', type: 'Movie'},
        {id: 'fourth-media', entryId: 'fourth', title: 'Fourth', type: 'Movie'},
        {id: 'fifth-media', entryId: 'fifth', title: 'Fifth', type: 'Movie'}
    ];
    let entries = original();
    let mode = '';
    let denied = false;
    let reads = [];
    let mutations = [];
    let editing = 0;
    let overlapped = false;
    let actionReads = 0;
    let actionRuns = 0;
    const ensureContainer = args => {
        if (args.containerId !== 'list') throw new Error('wrong_container');
    };
    const mutate = (args, move) => {
        ensureContainer(args);
        mutations.push(args);
        const from = entries.findIndex(row => row.entryId === args.entryId);
        if (from < 0) throw new Error('not_found');
        if (mode === 'denied' || mode === 'forbidden') {
            denied = true;
            throw new Error(mode === 'forbidden' ? 'forbidden' : 'http_403');
        }
        const removed = entries.splice(from, 1)[0];
        if (move) {
            const after = args.index === 0 ? null : entries[args.index - 1].entryId;
            if (after !== args.afterEntryId) throw new Error('inconsistent_destination');
            entries.splice(args.index, 0, removed);
        }
        if (mode === 'uncertain') throw new Error('network_lost_after_commit');
        return {};
    };
    // 'slow-edits' reads at once, so a read can overtake an edit.
    const edit = (args, host, move) => {
        if (mode !== 'slow' && mode !== 'slow-edits') return mutate(args, move);
        overlapped = overlapped || editing > 0;
        ++editing;
        return host.delay(100).then(() => {
            --editing;
            return mutate(args, move);
        });
    };
    return {
        describe() { return {capabilities}; },
        setup(args) {
            entries = args.mode === 'empty' ? [] : original();
            mode = args.mode || '';
            denied = false;
            reads = [];
            mutations = [];
            overlapped = false;
            return {};
        },
        stats() { return {reads, mutations, entries, overlapped, actionReads, actionRuns}; },
        collectionInfo(args) {
            ensureContainer(args);
            return {ordered: mode !== 'unordered', removable: mode === 'vague-info' ? 'no' : !denied && mode !== 'smart',
                moveMode: mode === 'smart' || mode === 'unordered' ? 'none' : mode === 'after' ? 'after' : 'index'};
        },
        collectionEntries(args, host) {
            ensureContainer(args);
            reads.push(args.cursor === undefined ? null : args.cursor);
            const get = () => {
                if (mode === 'forever') return {items: [], cursor: 'p:' + reads.length, exhausted: false};
                if (mode === 'missing') return {items: [], exhausted: false};
                if (mode === 'repeat') return {items: [], cursor: 'again', exhausted: false};
                if (args.cursor === 'gap') return {items: [], cursor: 'p:2', exhausted: false};
                const offset = args.cursor === undefined ? 0 : Number(args.cursor.slice(2));
                const rows = entries.slice(offset, offset + 2);
                if (mode === 'duplicate-entry' && rows.length > 1) rows[1] = rows[0];
                if (mode === 'blank-entry' && offset === 0) rows[0] = Object.assign({}, rows[0], {entryId: ''});
                if (mode === 'shared-entry' && offset === 4) rows[0] = Object.assign({}, rows[0], {entryId: 'fourth'});
                const exhausted = offset + rows.length >= entries.length;
                return {items: rows, cursor: exhausted ? null : offset === 0 ? 'gap' : 'p:' + (offset + rows.length), exhausted};
            };
            return mode === 'slow' ? host.delay(100).then(get) : get();
        },
        collectionRemove(args, host) { return edit(args, host, false); },
        collectionMove(args, host) { return edit(args, host, true); },
        itemActions(args, host) {
            ++actionReads;
            if (args.containerId && args.containerId !== 'list') throw new Error('wrong_container');
            const result = {actions: [
                {id: 'allowed', label: 'Allowed'},
                {id: 'denied', label: 'Denied', enabled: false, reason: 'Read only'}
            ]};
            return mode === 'slow' ? host.delay(100).then(() => result) : result;
        },
        runItemAction(args) {
            if (mode === 'forbidden') throw new Error('forbidden');
            if (args.action !== 'allowed') throw new Error('permission_denied');
            ++actionRuns;
            return {changed: true, itemId: args.itemId};
        },
        dropCapabilities() { sourceHost.emit('capabilitiesChanged', {capabilities: {}}); return {}; }
    };
}
