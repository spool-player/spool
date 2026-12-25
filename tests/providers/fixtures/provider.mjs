// Operations held open until another source lets one go, in order: they stand
// in for a burst of slow requests, and record the order the host starts them.
const held = [];
const started = [];

export function createSource(config, sourceHost) {
    let calls = 0;
    const searchCalls = { episodes: 0, other: 0 };
    const batches = [];
    let activeBatches = 0;
    let maximumBatches = 0;
    let queueCalls = 0;
    let queue = [];
    const reports = [];
    const pendingPages = new Map();
    const homeFeeds = {resume: 0, nextUp: 0, latest: 0};
    const item = function(id) {
        const row = {id: id, title: config.label + ' ' + id, type: 'Movie'};
        if (config.pagination)
            row.entryId = 'entry:' + id;
        if (config.inheritedArtwork) {
            row.thumbTag = 'thumb-tag';
            row.thumbItemId = 'parent-thumb';
            row.backdropTag = 'backdrop-tag';
            row.backdropItemId = 'parent-backdrop';
        }
        return row;
    };
    let failureCode = config.failing ? 'offline' : (config.failureCode || '');
    const failing = function() { if (failureCode) throw new Error(failureCode); };
    const paginated = function(args) {
        const kind = args.seriesId || args.personId || args.parentId;
        const index = args.cursor === undefined ? 0 : Number(args.cursor.slice(2));
        if (args.cursor !== undefined && args.cursor !== 's:' + index)
            throw new Error('invalid_pagination');
        if (kind === 'missing')
            return {items: [], exhausted: false};
        if (kind === 'repeat')
            return {items: [], cursor: 's:1', exhausted: false};
        if (kind === 'empty-forever')
            return {items: [], cursor: 's:' + (index + 1), exhausted: false};
        if (kind === 'sparse') {
            if (index === 0)
                return {items: [item('first'), item('second')], cursor: 's:1', exhausted: false};
            if (index === 1)
                return {items: [], cursor: 's:2', exhausted: false};
            return {items: [item('last')], cursor: null, exhausted: true};
        }
        const total = kind === 'too-many' ? 10001 : 205;
        const end = Math.min(index + args.limit, total);
        const rows = [];
        for (let i = index; i < end; ++i)
            rows.push(item(String(i)));
        return {items: rows, cursor: end < total ? 's:' + end : null, exhausted: end >= total};
    };
    return {
        deviceIdentity: function() {
            return {id: sourceHost.device.id, name: sourceHost.device.name};
        },
        testResult: function(args) {
            switch (args.kind) {
            case 'page': return args.page;
            case 'item': return args.item === undefined ? {} : {item: args.item};
            case 'rejection': throw new Error(args.message);
            case 'nan': return {ticks: NaN};
            case 'infinite': return {ticks: Infinity};
            case 'too-deep': {
                let value = {};
                for (let i = 0; i < 21; ++i)
                    value = {child: value};
                return value;
            }
            }
        },
        awaitPage: function(args) {
            return new Promise(function(resolve) { pendingPages.set(args.id, resolve); });
        },
        releasePage: function(args) {
            const resolve = pendingPages.get(args.id);
            pendingPages.delete(args.id);
            if (resolve)
                resolve({items: [item(args.id)], exhausted: true});
            return {released: !!resolve};
        },
        setupPrivate: function(args, host) {
            host.emit('configuration', args.configuration || {token: 'ui-private-token'});
            return {account: args.account, group: args.group, label: args.label};
        },
        signOut: function() {
            return config.signOutDelay ? sourceHost.delay(config.signOutDelay).then(function() { return {}; }) : {};
        },
        describe: function() {
            if (config.describeFailure)
                throw new Error(config.describeFailure);
            if (config.describeDelay)
                return sourceHost.delay(config.describeDelay).then(function() { return {}; });
            const description = {artwork: 'https://img.invalid/{itemId}/{type}?w={width}',
                capabilities: {search: true, searchItemTypes: !!config.searchItemTypes, reporting: true,
                    groupPlayback: true, suggestions: !!config.catalogueCapabilities,
                    playbackQueueReporting: !!config.catalogueCapabilities}};
            // The line under the account's name, any type, as a provider might answer it.
            if ('describeDetail' in config)
                description.detail = config.describeDetail;
            return description;
        },
        suggestions: function(args) {
            return {items: [item('suggestion')].slice(0, args.limit), cursor: null, exhausted: true};
        },
        report: function(args) {
            if (args.queue && !Array.isArray(args.queue.items))
                throw new Error('invalid_queue');
            reports.push(args);
            return {};
        },
        reportStats: function() { return {reports: reports}; },
        queueStatus: function(args) { sourceHost.emit('playbackQueueStatus', args); return {}; },
        libraries: function() {
            failing();
            return {items: (config.libraries || ['lib']).map(function(id) {
                return {id: id, title: id === 'lib' ? 'Shelf' : id, collectionType: 'movies'};
            })};
        },
        // One film per library the account sees, and one exact title on request.
        searchCalls: function() { return searchCalls; },
        search: function(args, host) {
            failing();
            const isEpisodes = Array.isArray(args.includeItemTypes) && args.includeItemTypes.length === 1
                && args.includeItemTypes[0] === 'Episode';
            const bucket = isEpisodes ? 'episodes' : 'other';
            if (++searchCalls[bucket] === 1 && config.searchFailures && config.searchFailures[bucket])
                throw new Error(config.searchFailures[bucket]);
            const answer = function() {
                if (config.searchItems) {
                    const types = config.searchItemTypes && Array.isArray(args.includeItemTypes)
                        ? args.includeItemTypes : null;
                    const pool = config.searchItems.filter(row =>
                        (!types || types.includes(row.type)) && !(args.excludeItemTypes || []).includes(row.type));
                    if (config.matchQuery && args.query !== 'Pilot')
                        return {items: [item('new')], exhausted: true};
                    if (!config.searchItemTypes)
                        return {items: pool.slice(0, args.limit), cursor: null, exhausted: true};
                    const more = Array.from(new Set(pool.slice(args.limit).map(row => row.type)));
                    return {items: pool.slice(0, args.limit), moreItemTypes: more, exhausted: true};
                }
                const rows = (config.libraries || ['lib']).map(function(id) {
                    return {id: id + '-1', title: 'Film in ' + id, type: 'Movie', year: 2020};
                });
                if (config.exact)
                    rows.push({id: 'exact', title: 'The Film', type: 'Movie'});
                return {items: rows, cursor: null, exhausted: true};
            };
            const delay = config.searchDelays && config.searchDelays[bucket] ? config.searchDelays[bucket]
                : (config.delayedReads ? 20 : 0);
            if (delay)
                return host.delay(delay).then(function() {
                    return config.searchItems ? answer() : {items: [item('delayed')], exhausted: true};
                });
            return answer();
        },
        latest: function(args) {
            ++homeFeeds.latest;
            failing();
            return {items: [item('new-1'), item('new-2'), item('new-3')].slice(0, args.limit), cursor: null,
                exhausted: true};
        },
        browse: paginated,
        seasons: paginated,
        episodes: paginated,
        personItems: paginated,
        resume: function(args) { ++homeFeeds.resume; return paginated(args); },
        nextUp: function(args) { ++homeFeeds.nextUp; return paginated(args); },
        batchStats: function() {
            return {requests: batches, maximumActive: maximumBatches, queueCalls: queueCalls, queue: queue,
                homeFeeds: homeFeeds};
        },
        groupSend: function(args) {
            ++queueCalls;
            queue = Array.from(args.itemIds);
            return {};
        },
        details: function(args, host) {
            const result = {item: item(args.itemId)};
            if (config.variants && config.variants[args.itemId])
                result.item.variants = config.variants[args.itemId];
            const delay = config.delayedReads ? 20 : (config.detailsDelays || {})[args.itemId];
            return delay ? host.delay(delay).then(function() { return result; }) : result;
        },
        items: function(args, host) {
            failing();
            if (!config.pagination)
                return {items: args.ids.map(item), cursor: null, exhausted: true};
            batches.push(Array.from(args.ids));
            ++activeBatches;
            maximumBatches = Math.max(maximumBatches, activeBatches);
            return host.delay(5).then(function() {
                --activeBatches;
                return {items: args.ids.filter(function(id) { return id !== 'missing'; }).reverse().map(item),
                    cursor: null, exhausted: true};
            });
        },
        runItemAction: function(args) {
            if (!args.name) return {pick: {kind: 'name'}};
            return {changed: true, itemId: args.itemId, message: args.action + ':' + args.name};
        },
        announce: function(args) { sourceHost.emit('changed', {itemId: args.itemId}); return {}; },
        configuration: function() { return {configuration: config}; },
        expired: function() { throw new Error('http_401'); },
        unreachable: function() { throw new Error('network_error'); },
        setFailure: function(args) { failureCode = args.code || ''; return {}; },
        bump: function() { return {calls: ++calls, label: config.label}; },
        candidates: function(args) {
            const rows = [];
            for (let i = 0; i < args.count; ++i)
                rows.push({id: String(i), title: config.label + ' ' + i, variantId: 'file-' + i});
            return {items: rows, exhausted: true};
        },
        mediaPage: function(args) {
            const rows = [];
            for (let i = 0; i < args.count; ++i)
                rows.push({id: String(i), sourceId: 'spoofed', title: config.label + ' ' + i,
                    type: 'Movie', year: 2020, externalIds: {Tmdb: String(i + 1)},
                    runtimeTicks: '12345678900'});
            return {items: rows, cursor: null, total: args.count, exhausted: true};
        },
        raw: function(args, host) {
            return host.http(config.origin + '/' + args.path, {method: args.method || 'GET', body: args.body || ''});
        },
        speedTest: function(args, host) {
            return host.speedTest({
                url: args.url || config.origin + '/' + (args.path || 'speed') + '?bytes={bytes}&nonce={nonce}',
                range: args.range || false,
                headers: args.headers || {Authorization: config.token}
            });
        },
        speedHosts: function() { return {sourceCanMeasure: typeof sourceHost.speedTest === 'function'}; },
        overlappingSpeedTests: function(args, host) {
            const options = {url: config.origin + '/speed?bytes={bytes}&nonce={nonce}'};
            const first = host.speedTest(options);
            return host.speedTest(options).then(function() {
                throw new Error('overlap_accepted');
            }, function(error) {
                return first.then(function(result) { return {error: String(error), bitrate: result.bitrate}; });
            });
        },
        delay: function(args, host) {
            return host.delay(args.milliseconds).then(function() { return {completed: true}; });
        },
        hold: function(args) {
            started.push(args.label);
            return new Promise(function(resolve) { held.push(function() { resolve({label: args.label}); }); });
        },
        releaseHeld: function() {
            const next = held.shift();
            if (next)
                next();
            return {released: Boolean(next)};
        },
        startedHeld: function() { return {started: started.slice()}; },
        busy: function(args) {
            const end = Date.now() + args.milliseconds;
            while (Date.now() < end) {}
            return {};
        },
        timerSpin: function(args, host) {
            return host.delay(10).then(function() { while (true) {} });
        },
        page: function(args, host) {
            return host.http(config.origin + '/items', {
                headers: {Authorization: config.token}
            }).then(function(response) {
                if (response.status !== 200)
                    throw new Error('HTTP failure');
                const body = JSON.parse(response.body);
                return {
                    items: body.items.map(function(item) {
                        return {id: item.id, title: config.label + ': ' + item.name};
                    }),
                    cursor: body.cursor,
                    calls: ++calls
                };
            });
        },
        // More requests than run at once: all settle, or the first refusal.
        burst: function(args, host) {
            const requests = [];
            for (let i = 0; i < args.count; ++i)
                requests.push(host.http(config.origin + '/' + args.path + '?n=' + i));
            if (args.abandon) return {};
            const refusal = new Promise(function(resolve) {
                requests.forEach(function(request) { request.catch(function(code) { resolve({error: code}); }); });
            });
            return Promise.all(requests).then(function(responses) {
                return {statuses: responses.map(function(response) { return response.status; })};
            }, function() { return refusal; });
        },
        denied: function(args, host) {
            return host.http(args.url).then(function() { return {}; });
        },
        throws: function() { throw new Error('private-token-never-log'); },
        cycle: function() { const value = {}; value.self = value; return value; },
        largeInteger: function() { return {size: 9007199254740992}; },
        never: function() { return new Promise(function() {}); },
        spin: function() { while (true) {} },
        asyncSpin: function() { return Promise.resolve().then(function() { while (true) {} }); },
        socketSpin: function(args) {
            sourceHost.socket(args.url).onmessage = function() { while (true) {} };
            return {opened: true};
        },
        state: function() { return {calls: calls}; }
    };
}
