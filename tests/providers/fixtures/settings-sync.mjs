// Stateful replacement/CAS storage and independent native preferences. All
// mutations, delayed snapshots and competing-client writes share server state.
export function createSource(config, sourceHost) {
    const clone = value => JSON.parse(JSON.stringify(value));
    const settingsKey = '278fca80-aaf9-4d32-8458-388836790234';
    const snapshots = {};
    let doc = config.document || {format: 1, entries: {}};
    let found = config.found !== false;
    let revision = 1;
    let native = config.native || {audioLanguage: 'eng', audioMode: 'Default', subtitleLanguage: '', subtitleMode: 'Default'};
    let writable = config.writable || ['audioLanguage', 'audioMode', 'subtitleLanguage', 'subtitleMode'];
    let options = config.options || {};
    let storageReads = 0, preferenceReads = 0, snapshotReads = 0, snapshotDeletes = 0;
    let writes = [], preferenceWrites = [];
    const keyReads = {}, keyWrites = {};
    const pendingResponses = {};
    const capabilities = config.capabilities || {playbackPreferences: true, settingsStorage: true};
    const delay = (host, ms, result) => ms ? host.delay(ms).then(() => result) : result;
    const respond = (operation, host, ms, result) => {
        if ((options.blockedOperations || []).indexOf(operation) < 0)
            return delay(host, ms, result);
        return new Promise(resolve => {
            if (!pendingResponses[operation]) pendingResponses[operation] = [];
            pendingResponses[operation].push(() => resolve(delay(host, ms, result)));
        });
    };
    const fail = () => {
        if (options.networkFailures > 0) {
            --options.networkFailures;
            throw new Error('network_error');
        }
        if (options.offline) throw new Error('source_unavailable');
    };
    return {
        describe(args, host) { return delay(host, config.describeDelay || 0, {capabilities}); },
        configure(args) {
            if (args.document !== undefined) { doc = clone(args.document); found = true; ++revision; }
            if (args.found !== undefined) found = args.found;
            if (args.native !== undefined) native = clone(args.native);
            if (args.writable !== undefined) writable = clone(args.writable);
            if (args.snapshots !== undefined) Object.assign(snapshots, clone(args.snapshots));
            options = Object.assign(options, args.options || {});
            for (const operation of Object.keys(pendingResponses)) {
                if ((options.blockedOperations || []).indexOf(operation) >= 0) continue;
                const responses = pendingResponses[operation];
                delete pendingResponses[operation];
                for (const release of responses) release();
            }
            return {};
        },
        stats() {
            const blockedResponses = {};
            for (const operation of Object.keys(pendingResponses))
                blockedResponses[operation] = pendingResponses[operation].length;
            return {document: doc, native, writes, preferenceWrites, storageReads, preferenceReads, revision,
                blockedResponses, snapshots, snapshotReads, snapshotDeletes, keyReads, keyWrites};
        },
        dataInfo() {
            return {maxBytes: config.maxBytes || 65536, conditionalWrites: !!config.cas,
                maxDocuments: config.maxDocuments || 64};
        },
        dataRead(args, host) {
            fail();
            if (args.key !== settingsKey) {
                ++snapshotReads;
                keyReads[args.key] = (keyReads[args.key] || 0) + 1;
                const snapshot = snapshots[args.key];
                const result = snapshot ? {found: true, value: clone(snapshot.value), revision: String(snapshot.revision)} : {found: false};
                return respond(args.key, host, 0, result);
            }
            ++storageReads;
            const snapshot = found ? {found: true, value: clone(doc), revision: String(revision)} : {found: false};
            if (options.blockNextRead) {
                options.blockNextRead = false;
                return new Promise(resolve => { pendingResponses.heldRead = [() => resolve(snapshot)]; });
            }
            return respond('dataRead', host, options.readDelay || 0, snapshot);
        },
        dataDelete(args) {
            fail();
            if (args.key === settingsKey) throw new Error('cannot_delete_shared_document');
            ++snapshotDeletes;
            delete snapshots[args.key];
            return {};
        },
        dataWrite(args, host) {
            fail();
            if (options.refuseWrites) throw new Error('http_503');
            if (args.key !== settingsKey) {
                const snapshot = snapshots[args.key];
                if (config.cas && (snapshot ? args.expectedRevision !== String(snapshot.revision) : args.expectedRevision !== null))
                    throw new Error('conflict');
                if (!config.cas && args.expectedRevision !== undefined) throw new Error('unsupported_condition');
                // A provider whose account is out of documents refuses a new one.
                if (!snapshot && options.documentLimit !== undefined
                    && Object.keys(snapshots).length >= options.documentLimit)
                    throw new Error('storage_full');
                const next = {revision: snapshot ? snapshot.revision + 1 : 1, value: clone(args.value)};
                keyWrites[args.key] = (keyWrites[args.key] || 0) + 1;
                snapshots[args.key] = next;
                return respond('documentWrite', host, 0, config.cas ? {revision: String(next.revision)} : {});
            }
            if (config.cas && options.conflictOnce) {
                options.conflictOnce = false;
                if (options.concurrentDocument) doc = clone(options.concurrentDocument);
                ++revision;
                throw new Error('conflict');
            }
            if (config.cas && (args.expectedRevision === null ? found : args.expectedRevision !== String(revision)))
                throw new Error('conflict');
            if (!config.cas && args.expectedRevision !== undefined) throw new Error('unsupported_condition');
            writes.push(clone(args));
            doc = clone(args.value); found = true; ++revision;
            if (options.overwriteCount) {
                --options.overwriteCount;
                doc = clone(options.concurrentDocument || {format: 1, entries: {}});
                ++revision;
            }
            return respond('dataWrite', host, options.writeDelay || 0, config.cas ? {revision: String(revision)} : {});
        },
        preferencesRead(args, host) {
            if (options.preferencesUnavailable) throw new Error('preferences_unavailable');
            fail(); ++preferenceReads;
            const snapshot = {values: clone(native), writable: clone(writable)};
            if (options.blockNextPreferenceRead) {
                options.blockNextPreferenceRead = false;
                return new Promise(resolve => { pendingResponses.heldRead = [() => resolve(snapshot)]; });
            }
            return respond('preferencesRead', host, options.nativeReadDelay || 0, snapshot);
        },
        preferencesWrite(args, host) {
            fail();
            if (options.refuseWrites) throw new Error('http_503');
            for (const key of Object.keys(args.values))
                if (writable.indexOf(key) < 0) throw new Error('permission_denied');
            preferenceWrites.push(clone(args.values));
            native = Object.assign({}, native, clone(args.values));
            return respond('preferencesWrite', host, options.nativeWriteDelay || 0, {});
        },
        dropCapabilities() { sourceHost.emit('capabilitiesChanged', {capabilities: {}}); return {}; }
    };
}
