/**
 * Spool current provider contract (manifest format 3).
 *
 * A provider is an ES module exporting `createSource(configuration, host)`.
 * Spool calls it once per account; the returned object's methods are the
 * operations below, each called as `operation(args, host)` and returning a
 * plain object or a Promise of one. Every operation is optional except
 * `describe`; implement what the service supports and declare it in
 * manifest.json `capabilities`.
 *
 * Runs on a worker thread in Qt's JS engine: ES2020 modules and Promises, no
 * Node or browser globals, no async/await. 500 ms of uninterrupted script
 * disables the module, and each operation must settle within 15 seconds.
 */

export type Value = null | boolean | number | string | Value[] | { [key: string]: Value };

/** Nonsecret host-approved identity for setup on one saved account/server. */
export type SetupContext = {
    accountId: string;
    serverId: string;
    serverName: string;
    serverOrigin: string;
    purpose: 'addProfile' | 'reconnect';
};

/** The complete set of current manifest and account capability names. A name in
 * the manifest's `optionalCapabilities` may be newer than the running host:
 * offer only names present in `host.capabilities`.
 */
export type Capability = 'search' | 'userState' | 'reporting' | 'segments' | 'groupPlayback'
    | 'remoteControl' | 'streamQuality' | 'trickplay' | 'speedTest' | 'downloads' | 'downloadTranscode'
    | 'discovery' | 'artworkOwners' | 'suggestions' | 'playbackPreferences' | 'settingsStorage'
    | 'itemActions' | 'collectionEditing' | 'playbackQueueReporting' | 'remoteTargets' | 'httpMetadata'
    | 'originGrants' | 'lanProbe' | 'accountActivation' | 'liveTv' | 'subtitleSearch';
/** Strict boolean flags; missing or false account offers disable the capability. */
export type Capabilities = Readonly<Partial<Record<Capability, boolean>>>;

export interface HttpOptions {
    method?: 'GET' | 'HEAD' | 'POST' | 'PUT' | 'PATCH' | 'DELETE';
    headers?: Record<string, string>;
    body?: string;
    /** httpMetadata: at most 16 response header names; never Set-Cookie. */
    responseHeaders?: string[];
}
/** Redirects are not followed: `status` is 3xx and `location` is set. */
export interface HttpResponse {
    status: number; body: string; location?: string;
    /** Requested lowercase names only, bounded to 64 KiB; absent unless requested. */
    headers?: Record<string, string>;
}

/** Authenticated generated download endpoint, or a range-capable media resource. */
export interface SpeedTestEndpoint {
    url: string; // HTTP(S); generated endpoints require {bytes} and {nonce}.
    /** Probe a media file of at least 4 MiB with native Range requests and strict HTTP 206 validation. */
    range?: boolean;
    headers?: Record<string, string>;
}
/** Conservative playback ceiling (bits/s), not raw link capacity. */
export interface SpeedTestResult { bitrate: number; parallelRequests: 1 | 2 | 4 }

export interface Socket {
    onopen: (() => void) | null;
    onmessage: ((text: string) => void) | null;
    onclose: ((code: number) => void) | null;
    send(text: string): void;
    close(): void;
}

export interface Device {
    /** Stable per install and per running instance; present it to servers. */
    id: string;
    name: string;
    app: 'Spool';
    version: string;
    platform: string;
    /** BCP 47. */
    locale: string;
}

export type LogLevel = 'trace' | 'debug' | 'info' | 'warn' | 'error';
/** Flat diagnostic metadata, never authentication, request bodies or media URLs. */
export type LogFields = Readonly<Record<string, null | boolean | number | string>>;

/**
 * The host surface shared by sources and operations, under different scopes:
 * source services outlive any one operation; operation requests are cancelled
 * with their call.
 */
export interface ProviderHost {
    device: Device;
    /** Frozen manifest declarations mapped to true; not account authorization. */
    readonly capabilities: Capabilities;
    /** Native category guard; check before constructing expensive diagnostic fields. */
    isLogEnabled(level: LogLevel): boolean;
    /** Lazy message runs only when enabled. Native redaction/bounds always apply. */
    log(level: LogLevel, message: string | (() => string), fields?: LogFields): void;
    /** Only origins the account was set up with (or manifest `origins`). */
    http(url: string, options?: HttpOptions): Promise<HttpResponse>;
    /** Push to Spool: see Events. */
    emit<K extends keyof Events>(type: K, payload: Events[K]): void;
}

/**
 * Given to createSource and lives as long as the account: use it for
 * connections that outlast an operation. Everything stops when the account
 * is removed, disabled or the provider is updated.
 */
export interface SourceHost extends ProviderHost {
    /** 0–60000 ms. */
    delay(milliseconds: number): Promise<void>;
    /** ws:// or wss:// on an allowed origin; at most four open. */
    socket(url: string, options?: { headers?: Record<string, string> }): Socket;
}

/**
 * Given to each operation; its requests are cancelled with it. Sockets are
 * source-level services only: operations cannot open them.
 */
export interface OperationHost extends ProviderHost {
    /** 0–10000 ms. */
    delay(milliseconds: number): Promise<void>;
    /** Requires discovery declaration. UDP broadcast; replies within `timeout` ms (100–5000). */
    discover(options: { port: number; message: string; timeout?: number }): Promise<{ address: string; text: string }[]>;
    /** lanProbe, login draft after allowLanDiscovery consent only.
     * No authentication, cookies, redirects or origin grants. Up to 32 targets,
     * four concurrent requests and 600 ms per page; bodies at most 4 KiB.
     */
    probeLocalHttp(options: { port: number; path: string; cursor?: string; limit?: number }): Promise<{
        responses: { origin: string; status: number; body: string }[];
        cursor: string | null; exhausted: boolean;
    }>;
    /**
     * Requires speedTest declaration. Measures on the native provider worker, discarding response bodies.
     * Same origin/TLS policy as http; no redirects or cookies. Cancelled with
     * this operation. Generated endpoints return exactly the requested bytes;
     * range endpoints must honor the native Range header and Content-Range.
     * Warms 512 KiB, then measures one, two and four connections with bounded
     * repeated batches. Result reserves 25% headroom from peak capacity.
     */
    speedTest(endpoint: SpeedTestEndpoint): Promise<SpeedTestResult>;
}

/**
 * `configuration` is the account's private saved configuration. A targeted login
 * draft receives `{setupContext, setupAccount}` instead: the context is public
 * identity, while setupAccount is this provider's retained private configuration.
 * New login drafts have no saved account. Keep state in the source closure, not
 * module globals; never return setupAccount or credentials to QML.
 */
export type CreateSource = (configuration: Record<string, Value>, host: SourceHost) => Source;

/** Throw `new Error('code')` with a short snake_case code; Spool shows no provider text. `http_401` marks the account as needing sign-in. */
export type Operation<A, R> = (args: A, host: OperationHost) => R | Promise<R>;

export interface Page { items: Item[]; cursor: string | null; total?: number | null; exhausted: boolean;
    /** `browse` only: this listing is positional. Spool may then ask for any row with `offset`, and `total` is exact. */
    seekable?: boolean }
export interface PageArgs { cursor?: string; limit: number;
    /** Row to start at, sent instead of `cursor` only to a listing whose first page said `seekable: true`. */
    offset?: number }

export type SortBy = 'SortName' | 'Random' | 'CommunityRating' | 'CriticRating' | 'DateCreated' | 'DateLastContentAdded'
    | 'OfficialRating' | 'PremiereDate' | 'PlayCount' | 'Runtime' | 'DatePlayed' | string;

/** The viewer's library filters; each is present only while set. */
export interface BrowseFilters {
    filters?: ('IsPlayed' | 'IsUnplayed' | 'IsFavorite' | 'IsResumable')[];
    /** Genres and discrete years match any selected value. Different keys combine with AND. */
    genres?: string[]; years?: string[]; officialRatings?: string[]; tags?: string[]; studioIds?: string[];
    /** Inclusive release year bounds; each is sent only when explicitly supported. */
    yearFrom?: number; yearTo?: number;
    /** Inclusive minimum community rating out of 10; omit unrated items. Explicit opt-in. */
    minRating?: number;
    seriesStatus?: string[]; videoTypes?: string[]; includeItemTypes?: string[];
    isHd?: boolean; is4K?: boolean; is3D?: boolean; isHdr?: boolean; hasSubtitles?: boolean; hasTrailer?: boolean;
    hasSpecialFeature?: boolean; hasThemeSong?: boolean; hasThemeVideo?: boolean; specialEpisode?: boolean;
    isMissing?: boolean; isUnaired?: boolean;
    /** Titles starting with this letter, or '#' for anything before A. */
    alphabet?: string;
}

export interface Item {
    id: string;
    /** Opaque occurrence identity within a collection; not a media ID. */
    entryId?: string;
    title: string;
    type: 'Movie' | 'Series' | 'Season' | 'Episode' | 'Audio' | 'MusicAlbum' | 'MusicArtist' | 'Playlist' | 'BoxSet'
        | 'Folder' | 'Video' | 'MusicVideo' | 'Book' | 'Photo' | 'PhotoAlbum' | 'TvChannel' | 'TvProgram' | string;
    sortName?: string; overview?: string; year?: number;
    /** 100 ns ticks; send as a decimal string when beyond 2^53. */
    runtimeTicks?: number | string; resumeTicks?: number | string;
    favorite?: boolean; played?: boolean; playCount?: number; childCount?: number; virtual?: boolean;
    datePlayed?: string; dateCreated?: string; dateUpdated?: string; premiereDate?: string; endDate?: string; status?: string;
    seriesId?: string; seriesName?: string; seasonId?: string; season?: number; episode?: number;
    /** Inclusive ending episode number when one file spans multiple episodes (e.g. episode 1, episodeEnd 2 for E1–E2). */
    episodeEnd?: number;
    /** Opaque account-local identity of the underlying media file; shared across split episode items backed by one file. */
    mediaFileId?: string;
    /** Optional item IDs covered by a pre-collapsed multi-episode item; scoped by the host like other item IDs. */
    coveredItemIds?: string[];
    album?: string; albumId?: string; albumArtist?: string;
    /** Passed back as `{tag}` in the artwork template, or used as-is when it is an https URL and there is no template. */
    posterTag?: string; backdropTag?: string; logoTag?: string; bannerTag?: string; thumbTag?: string;
    /** Owner of an inherited image; omitted for this item's own image. Scoped by the host like other item IDs. */
    backdropItemId?: string; thumbItemId?: string;
    seriesPosterTag?: string; albumPosterTag?: string;
    genres?: string[]; tags?: string[]; studios?: string[];
    officialRating?: string; communityRating?: number; criticRating?: number;
    externalIds?: Record<string, string>;
    links?: { name: string; url: string }[];
    people?: { id: string; name: string; type?: string; role?: string; imageTag?: string }[];
    variants?: Variant[];
    /** False when this source only describes the title and has nothing to play for it, such as a
     *  catalogue entry with no stream source behind it. Absent or true: playable. Search shows a
     *  title found on several sources from a playable copy, ranks lookups after playable answers
     *  as close to the query, and lists them last in the source menu. */
    playable?: boolean;
    /** TvChannel: the number viewers tune by, such as "7" or "7.1". */
    channelNumber?: string;
    /** TvChannel: an audio-only station. */
    radio?: boolean;
    /** TvChannel from `channels`: the programme airing now, when the source knows it. */
    airing?: Programme;
    /** TvProgram: the channel it airs on (scoped by the host like other item IDs). Playing an
     *  airing programme plays this channel. */
    channelId?: string;
    /** TvProgram: the channel's name, for cards outside the guide. */
    channelName?: string;
    /** TvProgram: half-open airing window in UTC milliseconds since the epoch. */
    startMs?: number; endMs?: number;
}

/** One guide cell. `details({itemId: id})` gives the full TvProgram item. */
export interface Programme {
    id: string; channelId: string; title: string;
    /** Half-open airing window in UTC milliseconds since the epoch. */
    startMs: number; endMs: number;
    episodeTitle?: string; season?: number; episode?: number; thumbTag?: string;
    flags?: ('live' | 'premiere' | 'repeat' | 'new' | 'hd' | 'movie' | 'series' | 'news' | 'kids' | 'sports')[];
}

export interface Variant {
    id: string; label?: string; container?: string; filename?: string;
    sizeBytes?: number | string; bitrate?: number; runtimeTicks?: number | string; streams?: Stream[];
}

export interface Stream {
    index: number; type: 'Video' | 'Audio' | 'Subtitle'; codec?: string; profile?: string; language?: string;
    title?: string; width?: number; height?: number; frameRate?: number; bitrate?: number; bitDepth?: number;
    channels?: number; sampleRate?: number; range?: string; rangeType?: string;
    default?: boolean; forced?: boolean; external?: boolean; interlaced?: boolean;
    url?: string;
    /** Subtitle only: written for deaf and hard-of-hearing viewers (SDH/CC). */
    hearingImpaired?: boolean;
    /** External subtitle only. When present, Spool downloads `url` itself with exactly these headers (none when
     *  the map is absent or empty) and never with the stream's. The URL must be absolute HTTP(S) on an origin the
     *  account may reach; a new host asks the viewer as a `resolve` URL does. `format` is the lowercase format
     *  when the service knows it (srt, ass, ssa, vtt, sub, smi, ttml, sup); Spool sniffs it otherwise.
     *  Without `fetch`, the existing rule holds for `Resolved.streams`: the URL must be on the stream's origin
     *  and the player fetches it with the stream's headers. */
    fetch?: { headers?: Record<string, string>; format?: string };
}

export interface SubtitleSearchArgs {
    itemId: string;
    /** The edition being played (`Resolved.variantId`). Absent when searching before playback: a service that
     *  needs an edition picks the item's default one. */
    variantId?: string;
    /** One to three wanted languages, most wanted first: lowercase ISO 639-2 codes, bibliographic form where the
     *  two differ (ger, fre). Map them to what the service expects, and skip a language it cannot express. */
    languages: string[];
    /** The viewer's leaning, not a filter: return the other kind too, flagged. Absent means no preference. */
    prefer?: { hearingImpaired?: boolean; forced?: boolean };
}

export interface SubtitleCandidate {
    /** Opaque, at most 1024 characters, passed back to `subtitleDownload` unchanged. Valid until the next
     *  `subtitleSearch` for the same item on this account, and for at least 10 minutes. Never a URL. */
    id: string;
    /** As the service gives it (ISO 639-1/2, BCP 47 or a service code such as pob). Spool normalises it. */
    language: string;
    /** Release or file name, shown verbatim on one line (Spool cleans it and cuts it at 200 characters).
     *  Required: when the service has none, build one, such as "English 2". */
    title: string;
    /** Where it comes from, such as "OpenSubtitles" or an add-on's name. */
    source?: string;
    format?: string;
    hearingImpaired?: boolean; forced?: boolean;
    /** Matched to this exact file (by hash), so the timing should fit. */
    exactMatch?: boolean;
    machineTranslated?: boolean;
    /** 0–10. */
    rating?: number;
    downloads?: number;
    /** ISO 8601; omit a placeholder date. */
    uploadedAt?: string;
    author?: string; comment?: string; frameRate?: number;
}

export interface SubtitleDownloadArgs {
    itemId: string; variantId?: string;
    candidateId: string;
    /** Set on a follow-up call to the `pending` token of the previous answer. The provider must only look for
     *  the track then; it must not ask the server to download again. */
    pending?: string;
}

export type SubtitleDownloadResult =
    /** Ready. `track` is an external Subtitle stream with an absolute `url` and with `fetch` set: Spool always
     *  downloads it itself, with `fetch.headers` only. Give the account's own headers there when the file is on
     *  the account's server. `index` is the server's stream index when the server keeps the file, else -1. */
    | { track: Stream;
        /** The server now keeps this subtitle with the item: other clients and later plays list it. */
        saved?: boolean }
    /** Accepted, not readable yet. `pending` is opaque, at most 4096 characters. Spool calls again with
     *  `{pending}` after `retryAfterMs` (500–5000, default 1500), up to 12 times within 60 s. */
    | { pending: string; retryAfterMs?: number };

export interface SubtitleOperations {
    /** subtitleSearch. At most 200 candidates, best first within each language as the service ranks them.
     *  `incomplete` says a source did not answer in time or a language could not be asked, so the viewer can
     *  try again. Answer within about 10 s with what has arrived; an operation has 15 s. */
    subtitleSearch?: Operation<SubtitleSearchArgs, { candidates: SubtitleCandidate[]; incomplete?: boolean }>;
    subtitleDownload?: Operation<SubtitleDownloadArgs, SubtitleDownloadResult>;
}

/** Merged into every resolve call by Spool. */
export interface PlaybackContext {
    /** The viewer's pick in the player; 0 is automatic. */
    maxBitrate: number; maxHeight: number;
    /** The standing preference from settings. */
    preferredMaxBitrate: number; preferredMaxHeight: number; preferRemux: boolean; unlimitedLocalNetwork: boolean;
    /** What this device decodes when `restrictVideoCodecs`; otherwise anything. */
    videoCodecs: string[]; restrictVideoCodecs: boolean;
    /** This account's measured conservative ceiling; zero until a successful idle probe. */
    measuredBitrate: number;
    /** Learned starting range-request count, integer 1–16; one before measurement. The native player applies its own cap. */
    parallelRequests: number;
    /** Global seek-preview preference, default true. When false, omit preview descriptors and skip preview-only metadata requests/prefetch. */
    videoPreviews: boolean;
}

export interface Resolved {
    url: string; headers?: Record<string, string>; variantId: string; playSessionId?: string;
    playMethod?: 'DirectPlay' | 'DirectStream' | 'Transcode'; container?: string;
    /** Source ticks represented by the normalized media stream's time-pos zero; omitted means zero.
     * Playback positions, reporting and segments remain in source coordinates.
     */
    timelineOriginTicks?: string;
    /** Fresh original-edition analysis, never the negotiated output or an automatic ceiling. */
    source?: { bitrate: number; width: number; height: number;
               /** Selected edition's file size, when known; positive integer or unsigned decimal string. */
               sizeBytes?: number | string;
               /** Selected edition's duration in 100 ns ticks, when known. */
               runtimeTicks?: number | string };
    /** The representation actually resolved (not a quality ceiling). DirectPlay may repeat source;
     * remux/transcode must not assume the original's size. Omit what is unknown; bitrate 0 is unknown. */
    delivery?: { bitrate?: number; sizeBytes?: number | string; runtimeTicks?: number | string };
    streams?: Stream[]; segments?: Segment[];
    /** An unending live stream: Spool shows no duration, keeps no resume point or watched state,
     *  and seeks only within what the stream itself allows. Close server sessions on `report` stop. */
    live?: boolean;
    /** Native preview loader fetches/caches sheets or one BIF sequence using this account's headers. */
    trickplay?: { width: number; height: number; columns: number; rows: number; count: number; intervalMs: number;
        urlTemplate: string; format?: 'sprites'; headers?: Record<string, string> } |
        { format: 'bif'; url: string; width?: number; height?: number; headers?: Record<string, string> };
}
/** Answer resolve with this to show the provider's `picker` screen first; Spool calls resolve again with what it completes with merged in. */
export interface PickRequest { pick: Record<string, Value> }

/** Finite complete media file, original or encoded by the provider's server.
 * HLS/DASH manifests and live streams are not download endpoints.
 * All URLs must be approved account origins. Headers belong only to this file.
 */
export interface DownloadPlan {
    url: string;
    container: string;
    headers?: Record<string, string>;
    size?: number;
    /** Opaque server session cleanup; kept in memory, never persisted. */
    cleanup?: Record<string, Value>;
}
export interface DownloadArgs {
    itemId: string;
    mode: 'original' | 'transcoded';
    maxBitrate?: number;
    maxHeight?: number;
    variantId?: string;
}

/** Half-open source-relative bounds in 100 ns ticks. Use decimal strings for large values. */
export interface Segment {
    id?: string;
    type: 'Intro' | 'Outro' | 'Credits' | 'Recap' | 'Preview' | 'Commercial';
    startTicks: number | string;
    endTicks: number | string;
}

// Optional catalogue operations.
export interface ItemAction {
    id: string; label: string; icon?: string; enabled?: boolean; reason?: string;
}
export interface CollectionInfo {
    ordered: boolean; removable: boolean; moveMode: 'none' | 'index' | 'after';
}
export interface PlaybackQueueSnapshot {
    revision: string;
    items: { itemId: string; entryId?: string; mediaType: 'audio' | 'video' }[];
}
export interface CatalogueOperations {
    /** suggestions: bounded recommendations, not Continue Watching. */
    suggestions?: Operation<PageArgs, Page>;
    /** itemActions: load on menu opening, not per rendered row. */
    itemActions?: Operation<{ itemId: string; itemType: string; containerId?: string; entryId?: string },
        { actions: ItemAction[] }>;
    /** collectionEditing: every returned row carries its container-local entryId. */
    collectionInfo?: Operation<{ containerId: string }, CollectionInfo>;
    collectionEntries?: Operation<PageArgs & { containerId: string }, Page>;
    collectionRemove?: Operation<{ containerId: string; entryId: string }, {}>;
    /** index and afterEntryId describe the same destination after removing the moving entry. */
    collectionMove?: Operation<{ containerId: string; entryId: string; index: number; afterEntryId: string | null }, {}>;
}

// Optional Live TV operations, liveTv capability. Lineups are per account.
export interface LiveTvOperations {
    /** The lineup in the source's channel order (number unless `sort` says name), as TvChannel items
     *  with `channelNumber` and `airing`. Seekable, so the guide can ask for any row. */
    channels?: Operation<PageArgs & { favoritesOnly?: boolean; favoritesFirst?: boolean; sort?: 'number' | 'name' }, Page>;
    /** Programmes overlapping [startMs, endMs) on up to 100 channels and at most 24 hours, in start order. */
    guide?: Operation<{ channelIds: string[]; startMs: number; endMs: number }, { programmes: Programme[] }>;
    /** Programmes airing now, as TvProgram items. */
    onNow?: Operation<PageArgs, Page>;
    /** The span the guide holds data for; without it Spool assumes an hour ago to a week ahead. */
    guideRange?: Operation<{}, { startMs: number; endMs: number }>;
}

// Optional preference and application-data operations.
export interface PreferenceValues {
    /** ISO-639-2, or empty for no preference. */
    audioLanguage?: string;
    audioMode?: 'Default' | 'Smart';
    subtitleLanguage?: string;
    subtitleMode?: 'Default' | 'Smart' | 'OnlyForced' | 'Always' | 'None';
}
export interface PreferenceOperations {
    preferencesRead?: Operation<{}, { values: PreferenceValues; writable: (keyof PreferenceValues)[] }>;
    preferencesWrite?: Operation<{ values: Partial<PreferenceValues> }, {}>;
}
export interface ApplicationDataOperations {
    /**
     * settingsStorage: maxBytes is per document and cannot exceed the host's 64 KiB/depth-16 bound.
     * maxDocuments is how many documents one account may keep (host bound 64); omitted means 1.
     */
    dataInfo?: Operation<{}, { maxBytes: number; maxDocuments?: number; conditionalWrites: boolean }>;
    /** key is a canonical application-owned UUID, not a path; found distinguishes absent from null. */
    dataRead?: Operation<{ key: string }, { found: boolean; value?: Value; revision?: string }>;
    /** null expectedRevision is create-if-absent. Unsupported conditions must reject, not be ignored. */
    dataWrite?: Operation<{ key: string; value: Value; expectedRevision?: string | null }, { revision?: string }>;
    dataDelete?: Operation<{ key: string; expectedRevision?: string | null }, {}>;
}

// Optional outbound remote control, remoteTargets capability.
// This is independent of inbound Events.remote and remoteControl capability.
export interface RemoteTarget {
    id: string; name: string; detail?: string; origins?: string[]; commands: string[];
    queueEditing: 'none' | 'replace' | 'in-place'; customControls?: boolean;
}
export interface RemoteState {
    state: 'stopped' | 'playing' | 'paused' | 'buffering' | 'error';
    commands: string[];
    item?: Item;
    /** Decimal ticks; absence means unknown, not zero. */
    positionTicks?: string; runtimeTicks?: string;
    volume?: number; muted?: boolean; rate?: number;
    repeatMode?: 'RepeatNone' | 'RepeatAll' | 'RepeatOne'; shuffled?: boolean;
    audioTracks?: { id: string; label: string; selected: boolean }[];
    subtitleTracks?: { id: string; label: string; selected: boolean }[];
    queueRevision?: string; currentEntryId?: string;
    /** Genuine backend acknowledgment only; never a fabricated host sequence. */
    commandSequence?: number;
    /** Approved source origin; native decoding supports sprite sheets and whole BIF sequences. */
    preview?: Resolved['trickplay'];
}
export type RemoteTargetCommand =
    | { action: 'play'; itemIds: string[]; index: number; positionTicks: string;
        mode: 'now' | 'next' | 'last' | 'shuffle'; variantId?: string }
    | { action: 'pause' | 'unpause' | 'stop' | 'next' | 'previous' }
    | { action: 'seek'; positionTicks: string }
    | { action: 'volume'; value: number }
    | { action: 'mute' | 'shuffle'; value: boolean }
    /** null subtitles mean Off; null audio is invalid. IDs are provider track IDs, not indexes. */
    | { action: 'audioTrack' | 'subtitleTrack'; trackId: string | null }
    | { action: 'repeat'; mode: 'RepeatNone' | 'RepeatAll' | 'RepeatOne' }
    | { action: 'queuePlay' | 'queueRemove'; entryId: string }
    | { action: 'queueMove'; entryId: string; index: number; afterEntryId: string | null };
export interface RemoteTargetOperations {
    remoteTargets?: Operation<{}, { targets: RemoteTarget[] }>;
    /** Global preview preference is also supplied when inspecting another player. */
    remoteConnect?: Operation<{ targetId: string; videoPreviews: boolean }, RemoteState>;
    remoteState?: Operation<{ targetId: string; videoPreviews: boolean }, RemoteState>;
    remoteQueue?: Operation<PageArgs & { targetId: string }, Page>;
    remoteCommand?: Operation<{ targetId: string; command: RemoteTargetCommand }, { commandSequence?: number }>;
}

// Optional private account activation transaction, accountActivation capability.
export interface AccountActivationOperations {
    /** Native-only: provider QML cannot request this operation directly. */
    activate?: Operation<{
        reason: 'linked' | 'startup' | 'switch' | 'family';
        lastUsed: boolean;
        /** Opaque in-memory proof, at most 16 KiB; never persisted or exposed to QML. */
        grant?: Value;
        /** Picker submissions are nested and cannot replace the native-controlled fields above. */
        answers?: Record<string, Value>;
    }, { grant?: Value } | PickRequest>;
}

export interface Source extends CatalogueOperations, PreferenceOperations, ApplicationDataOperations,
    RemoteTargetOperations, AccountActivationOperations, LiveTvOperations, SubtitleOperations {
    /** Required. Artwork templates take {itemId} {type} {tag} {width} {height} {quality} {format}.
     * Offer every available capability in `host.capabilities`, including baseline features.
     * Missing capabilities means no offers; undeclared flags cannot enable features.
     */
    describe(): { artwork?: string; capabilities?: Capabilities;
        /** Replaces the line sign-in gave; omit to keep it. */
        detail?: string;
        activation?: { familyId: string; identityId: string } };

    libraries?: Operation<{}, { items: { id: string; title: string; collectionType?: string; posterTag?: string;
        /** 'home': shown only as a Home row titled with `title` verbatim, never in the library list, nav or
         *  library pickers; its header still opens `browse({ parentId })`. The row comes from `latest`, or without
         *  it from the first page only of `browse({ parentId })` in the provider's order. Collection types that
         *  get no Latest row (playlists, livetv, boxsets, channels, folders) are not shown. Default 'library';
         *  any other value means 'library'. */
        placement?: 'library' | 'home' }[] }>;
    browse?: Operation<PageArgs & { parentId?: string; collectionType?: string; recursive?: boolean; genre?: string;
        studio?: string; sortBy?: SortBy; sortOrder?: 'Ascending' | 'Descending'; filters?: BrowseFilters }, Page>;
    items?: Operation<PageArgs & { ids: string[] }, Page>;
    search?: Operation<PageArgs & { query: string }, Page>;
    /** Omit preview-only metadata fields/prefetch when videoPreviews is false. */
    details?: Operation<{ itemId: string; videoPreviews: boolean }, { item: Item }>;
    seasons?: Operation<PageArgs & { seriesId: string }, Page>;
    episodes?: Operation<PageArgs & { seriesId: string; seasonId?: string }, Page>;
    resume?: Operation<PageArgs, Page>;
    nextUp?: Operation<PageArgs, Page>;
    latest?: Operation<PageArgs & { parentId?: string }, Page>;
    similar?: Operation<PageArgs & { itemId: string }, Page>;
    personItems?: Operation<PageArgs & { personId: string }, Page>;
    /** How a `SortName` listing divides by leading character, so a long library can show and jump to letters
     *  before those rows are loaded. Takes the same arguments as `browse` without paging; `entries` run in
     *  ascending order with '#' first for anything before A. Optional: Spool estimates without it. */
    browseIndex?: Operation<{ parentId?: string; collectionType?: string; genre?: string; studio?: string;
        filters?: BrowseFilters }, { entries: { label: string; count: number }[] }>;
    /** `supported` names the BrowseFilters this library honours, as a key or `key:value`
     *  (`filters:IsPlayed`). When omitted from a facet response, Spool assumes support for
     *  the original filters except `isHdr`. If this operation is absent, or the source does
     *  not support a genre, year, rating or watched-state constraint, Spool can match it
     *  on the browse items; populate their genres, year, communityRating, played and resumeTicks.
     *  A watched state uses only one of IsPlayed/IsUnplayed/IsResumable; IsUnplayed may include
     *  in-progress titles, which Spool excludes using their resumeTicks. */
    filterOptions?: Operation<{ parentId: string; collectionType?: string },
        { genres?: string[]; years?: number[]; officialRatings?: string[]; tags?: string[]; supported?: string[] }>;

    /** itemType is the item's own type, such as TvChannel. */
    resolve?: Operation<PlaybackContext & { itemId: string; itemType?: string; variantId?: string; positionTicks: string; forceTranscode: boolean }, Resolved | PickRequest>;
    /** Capability downloads; downloadTranscode additionally allows mode=transcoded.
     * Negotiate only; native code streams the finite file without buffering it.
     * A PickRequest repeats this call with picker answers merged into the arguments.
     */
    download?: Operation<DownloadArgs, DownloadPlan | PickRequest>;
    /** Called on completion, cancellation or failure when a plan supplied cleanup. */
    downloadRelease?: Operation<{ cleanup: Record<string, Value> }, {}>;
    segments?: Operation<{ itemId: string }, { segments: Segment[] }>;
    /** Requires the declared and account-offered speedTest capability. */
    speedTest?: Operation<{}, SpeedTestResult>;
    report?: Operation<{ event: 'start' | 'progress' | 'stop'; itemId: string; variantId: string; playSessionId: string;
        playMethod: string; positionTicks: string; paused?: boolean; rate: number; volume?: number; muted?: boolean;
        failed?: boolean; audioStreamIndex: number; subtitleStreamIndex: number;
        /** playbackQueueReporting: immutable membership/order revision, omitted on unchanged progress. */
        queue?: PlaybackQueueSnapshot; queueIndex?: number }, {}>;

    favorite?: Operation<{ itemId: string; value: boolean }, {}>;
    /** Marking unplayed also clears the resume position on the server. */
    played?: Operation<{ itemId: string; value: boolean }, {}>;
    /**
     * Saves the resume position. `"0"` clears it on the server, taking the item out of the server's
     * continue-watching list, and must leave its played state unchanged. Spool's Clear progress and
     * Continue Watching's Mark unwatched send exactly this; a server that ignores a zero position
     * needs another way to reset it.
     */
    progress?: Operation<{ itemId: string; positionTicks: string }, {}>;

    /** Manifest `actions` are run here; `pick` shows the picker, then runs again with its result merged in. */
    runItemAction?: Operation<{ action: string; itemId: string; itemType: string; [choice: string]: Value },
        { changed?: boolean; itemId?: string; message?: string } | PickRequest>;

    /** Watching together (capability `groupPlayback`); state arrives as `group` events. */
    groups?: Operation<{}, { items: { id: string; name: string; participants: string[] }[] }>;
    groupCreate?: Operation<{ name: string }, {}>;
    groupJoin?: Operation<{ groupId: string }, {}>;
    groupLeave?: Operation<{}, {}>;
    groupSend?: Operation<GroupAction, {}>;
    /** Server clock for sync: when it received and when it answered, in ms since the epoch. */
    clock?: Operation<{}, { received: number; sent: number }>;

    /** Called before an account is removed. */
    signOut?: Operation<{}, {}>;

    /** Anything else is callable from the provider's own QML through `provider.request()`. */
    [operation: string]: unknown;
}

export type GroupAction =
    | { action: 'pause' | 'unpause' }
    | { action: 'seek'; positionTicks: string }
    | { action: 'next' | 'previous' | 'play'; entryId: string }
    | { action: 'setQueue'; itemIds: string[]; index: number; positionTicks: string }
    | { action: 'queue'; itemIds: string[]; next: boolean }
    | { action: 'move'; entryId: string; index: number }
    | { action: 'remove'; entryIds: string[] }
    | { action: 'buffering'; buffering: boolean; playing: boolean; positionTicks: string; entryId: string; at: number }
    | { action: 'ping'; ms: number }
    /** The group's repeat and shuffle policy, for every member. */
    | { action: 'repeat'; mode: 'RepeatNone' | 'RepeatAll' | 'RepeatOne' }
    | { action: 'shuffle'; value: boolean }
    /** This member only: the group stops waiting for it while it buffers. */
    | { action: 'ignoreWait'; value: boolean };

/** `host.emit(type, payload)`. Times are server ms since the epoch. */
export interface Events {
    /** Something on the server changed; `itemId` narrows it. */
    changed: { itemId?: string };
    /** Private credential update. Drafts retain it until successful setup; live
     * accounts persist it. Never forwarded to QML/account events or support reports. */
    configuration: Record<string, Value>;
    /** Replaces all account offers; true enables only declared flags.
     * A non-boolean value withdraws offers fail-closed; unknown keys are ignored,
     * but hosts up to 0.12 withdraw every offer for one.
     */
    capabilitiesChanged: { capabilities: Capabilities };
    /** Nonfatal playbackQueueReporting status; never credentials or raw server errors. */
    playbackQueueStatus: { revision: string; state: 'preparing' | 'ready' | 'unavailable' };
    /** Invalidates only this source/target; never an inbound remote command. */
    remoteChanged: { targetId: string };
    /** Account-activation-only device-local family options; never settings-sync input.
     * Providers must enforce who may change them. Values are booleans, not credentials or grants.
     */
    activationConfiguration: { configuration: Record<string, boolean> };
    group:
        | { type: 'connected' }
        | { type: 'joined' | 'update'; groupId: string; name: string; state: string; reason?: string; participants: string[]; at?: number }
        | { type: 'participants'; participants: string[] }
        | { type: 'participantJoined' | 'participantLeft'; name: string }
        | { type: 'state'; state: 'Idle' | 'Waiting' | 'Paused' | 'Playing'; reason?: string }
        | { type: 'queue'; items: { itemId: string; entryId: string }[]; index: number; positionTicks: string; at?: number; reason?: string;
            repeatMode?: 'RepeatNone' | 'RepeatAll' | 'RepeatOne'; shuffled?: boolean }
        | { type: 'command'; command: 'pause' | 'unpause' | 'seek' | 'stop'; at: number; positionTicks: string; entryId?: string; emittedAt?: number }
        | { type: 'left' }
        | { type: 'error'; code: 'group_missing' | 'access_denied' | 'create_denied' | 'join_denied' | 'disabled' | string };
    remote: RemoteCommand;
}

/** Another client asking this one to do something. */
export type RemoteCommand =
    | { command: 'play'; itemIds: string[]; index?: number; positionTicks?: string; mode?: 'now' | 'next' | 'last' | 'shuffle' }
    | { command: 'pause' | 'unpause' | 'playPause' | 'stop' | 'next' | 'previous' | 'rewind' | 'fastForward' | 'toggleMute' | 'stats'
        | 'channelUp' | 'channelDown' }
    | { command: 'seek'; positionTicks: string }
    | { command: 'volume'; value: number } | { command: 'volumeStep'; delta: number } | { command: 'mute'; value: boolean }
    | { command: 'audioTrack' | 'subtitleTrack'; index: number }
    | { command: 'repeat'; mode: 'RepeatNone' | 'RepeatAll' | 'RepeatOne' } | { command: 'shuffle'; value: boolean }
    | { command: 'quality'; bitrate: number; height?: number }
    | { command: 'navigate'; to: 'home' | 'search' | 'settings' | 'toggle-osd' | 'context-menu' | 'fullscreen' | 'guide' }
    | { command: 'show'; itemId: string; itemType?: string; title?: string }
    | { command: 'message'; text: string } | { command: 'text'; value: string }
    | { command: 'key'; name: 'up' | 'down' | 'left' | 'right' | 'pageUp' | 'pageDown' | 'select' | 'back' | 'home' | 'end' | 'space' };

/**
 * The object a provider screen (manifest `ui`) receives as its `provider`
 * property. Screens `import Spool` for Theme, Metrics, InputKeys and the
 * app's primitives (ActionButton, TextFieldRow, MenuRow, BusySpinner,
 * AppText, SecondaryText, MaterialIcon, IconButton, ProviderIcon, ...).
 */
export interface ScreenContext {
    role: 'login' | 'settings' | 'picker';
    /** PickRequest arguments, or login {setupContext:{accountId,serverId,serverName,serverOrigin,purpose}}.
     * Login hints never contain credentials; private setupAccount is factory-only. */
    arguments: Record<string, Value> & { setupContext?: SetupContext };
    /** Login draft declarations; live account effective flags; empty when closed. */
    readonly capabilities: Capabilities;
    /** Notifying, device-local boolean options for this activation family; no credentials/grants. */
    readonly activationConfiguration?: Readonly<Record<string, boolean>>;
    request(operation: string, args?: Record<string, Value>): Promise<Record<string, Value>>;
    /** Moves `items` into `rows` (a list model with `record` and `title` roles, up to 10,000 rows). */
    requestList(operation: string, args?: Record<string, Value>, append?: boolean): Promise<Record<string, Value>>;
    rows: unknown;
    /** Login server selection; existing accounts require originGrants and host consent. */
    allowOrigin(url: string): Promise<void>;
    /** lanProbe: explicit login-draft consent; does not authorize an origin. */
    allowLanDiscovery(): Promise<void>;
    /** Cancel this draft's pending discovery/consent without closing password login. */
    cancelLanDiscovery(): void;
    /** login: { account, label, detail?, group?, configuration? }; private credentials may arrive via draft configuration events.
     * settings: { configuration? }; picker: the choice. */
    complete(result: Record<string, Value>): void;
    close(): void;
}
