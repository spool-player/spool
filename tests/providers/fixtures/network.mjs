export function createSource(configuration, sourceHost) {
    let calls = 0;
    const settled = [];
    return {
        http(args, host) { ++calls; return host.http(args.url, args.options || {}); },
        resolve(args, host) { return host.http(args.url); },
        items(args, host) { return host.http(args.url); },
        played(args, host) { return host.http(args.url); },
        report(args, host) { return host.http(args.url); },
        collectionMove(args, host) { return host.http(args.url); },
        sourceHttp(args) { return sourceHost.http(args.url, args.options || {}); },
        discover(args, host) {
            return host.discover(args).then(replies => ({array: Array.isArray(replies), replies: replies.map(reply => ({address: reply.address, text: reply.text}))}));
        },
        probe(args, host) { return host.probeLocalHttp(args); },
        cancelBatch(args, host) {
            const remember = code => settled.push(String(code));
            sourceHost.delay(30).then(() => remember('shared'));
            host.delay(9000).catch(remember);
            host.discover({port: 7359, message: 'spool-discovery-contract-test', timeout: 5000}).catch(remember);
            return host.probeLocalHttp(args).catch(code => {
                remember(code);
                return host.delay(9000).catch(() => remember('retired'));
            });
        },
        state() { return {calls, settled, sourceProbe: typeof sourceHost.probeLocalHttp}; }
    };
}
