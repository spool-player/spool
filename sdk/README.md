# Spool provider SDK (manifest format 3)

A provider teaches Spool a media source: a server, a service, a folder. It is a
small package of JavaScript (the logic) and optional QML (its own sign-in,
settings and picker screens). Spool runs every provider the same way, whether
bundled with the app, installed from the store or added from a link.

| File | What it is |
| --- | --- |
| `provider.d.ts` | The contract: `createSource`, every operation, events and the screen context |
| `spool-provider.py` | Builds, validates and describes packages (`build`, `validate`, `feed`) |
| `provider-contract-runner.cpp` | Runs a provider's `tests/contract.mjs` in Qt's JS engine, as Spool does |

`spool-player/spool-provider-example` is a complete provider to start from.

## Packages

```
manifest.json      format 3 (below)
LICENSE, NOTICE
logic/*.mjs        entry module exporting createSource(configuration, host)
ui/*.qml           optional screens named in manifest.ui
assets/            icon and anything else the screens show
```

```json
{
  "format": 3,
  "id": "publisher.name", "name": "Shown name", "version": "1.2.3",
  "summary": "One line, up to 120 characters", "publisher": "You", "homepage": "https://…",
  "icon": "assets/icon.svg", "entry": "logic/provider.mjs",
  "capabilities": ["search", "userState", "reporting", "segments", "streamQuality", "trickplay",
                   "discovery", "groupPlayback", "remoteControl", "speedTest"],
  "origins": ["https://api.example.org"],
  "ui": { "login": "ui/Login.qml", "settings": "ui/Settings.qml", "picker": "ui/Picker.qml" },
  "actions": [{ "id": "playlist", "label": "Add to playlist", "icon": "playlist_add", "types": ["Movie"] }]
}
```

- A provider with a `login` screen needs an account; one without is added straight away.
- `origins` are reachable by every account; `*` allows any HTTP(S) origin, and plays from any public
  HTTPS host (see `originGrants` for playback). Anything else an account reaches is what its login
  screen allowed with `provider.allowOrigin(url)`. During login, call and await
  `provider.allowOrigin(url)` before using HTTP or its WS equivalent, even for a declared origin or
  `*`. Spool asks before allowing an unencrypted connection outside the home network.
- `actions` appear in the item menu for the listed types and run through `runItemAction`.
- Packages use `.szo` (Spool Zstandard Object): unchanged ustar compressed with zstd,
  at most 16 MiB, 512 files, 32 MiB expanded. Paths are relative, without hidden parts,
  of the listed types; links and native binaries are refused. Published archive URLs
  remain opaque transport names; existing `.tar.zst` releases stay valid.
- `format: 3` is the only package schema gate. The manifest has no `api` or
  `extensions` fields; packages containing either are rejected.
- `capabilities` is required: an array of at most 26 known names, with no
  duplicate or non-string entries. A host that does not know one refuses the
  package. Use `[]` when the provider needs none.
  Account availability is reported separately; see [Capabilities](#capabilities).
- `optionalCapabilities` names features the provider uses where the host has
  them: at most 64 names matching `[a-z][A-Za-z0-9]{0,47}`, none repeated or
  also in `capabilities`. See [Optional capabilities](#optional-capabilities).
- An unknown `ui` role is ignored, so a screen for a newer host does not stop
  an older one. Its path must still be a valid QML path.

```
python3 sdk/spool-provider.py build path/to/provider           # dist/<id>-<version>.szo
python3 sdk/spool-provider.py validate dist/<id>-<version>.szo
python3 sdk/spool-provider.py feed dist/<id>-<version>.szo --url https://…/<id>-<version>.szo
```

Building is reproducible. It needs Python 3.14, or the `zstd` command on older Pythons.

## Running

Each provider module gets one worker thread and QJSEngine; `createSource` is called once per account
with that account's configuration and a host that lives as long as the account. Keep account state in
that closure. Operations are called as `operation(args, host)` and return a plain value or a Promise.
Throw `new Error('snake_case_code')` to fail: the code reaches Spool (`http_401` asks the viewer to sign
in again), anything else becomes `provider_error`. ES2020 modules and Promises only: no `async`/`await`,
no Node or browser globals, and Qt's engine lacks some newer built-ins such as `Array.prototype.flatMap`.
`WeakSet`, `WeakMap`, `WeakRef`, `FinalizationRegistry` and a page's `WorkerScript` are not available,
because looking into a weak collection can crash Qt's engine and Spool with it. For the same reason a
generator (`function*`) cannot be resumed: `next` is missing. `validate` names a plain use with file and line.

| Limit | |
| --- | --- |
| Uninterrupted script | 500 ms of worker CPU time, socket callbacks included; I/O, descheduling and Spool's one-time TLS setup do not count. Exceeding it turns the module off until restarted |
| Operation | settles within 15 s of starting; eight run at once per account, and up to 64 more wait their turn (scopes take turns) before `operation_limit` |
| HTTP | four at once per operation and four on the source host; up to 64 more wait in order (their 10 s deadline starts when sent), past that `request_limit`; 1 MiB bodies, 8 MiB responses, redirects returned not followed, no cookies |
| Sockets | `host.socket` on the source host, four per account |
| Timers | `host.delay`: 0–60 s on the source host, 0–10 s in an operation, 16 pending |
| Results | 50,000 values, depth 20, arrays of 10,000, 4 MiB of text; ticks as decimal strings |

Since Spool 0.13, cancelling an operation rejects each pending host call once
with the string `action_cancelled`. Its deadline rejects them with
`operation_timeout`. Requests on the source host live on.

Spool 0.13 sends writes such as marks, reports and collection edits once per
request, even over GET. Spool can still retry a report or an offline play.
For a write on the source host or in a custom operation, pass `{retry: false}`
to `host.http`. Older hosts ignore the option.

This is a reviewed, in-process profile, not a sandbox: install providers you trust.

### Error codes

Throw `new Error('snake_case_code')` (`[a-z][a-z0-9_]{0,47}`) to fail an operation.
Any code is legal; Spool recognises these reserved codes (beside `http_NNN`) in one
classifier so every surface agrees on what they mean:

| Code | HTTP equivalents | What Spool does |
| --- | --- | --- |
| `auth_required` | `http_401` | Marks the account as needing sign-in again; keeps offline plays until signed in |
| `forbidden` | `http_403` | Refuses without retrying or expiring sign-in; drops queued offline plays |
| `not_found` | `http_404`, `http_410` | Treats the item as gone (authoritative lookup miss); drops queued offline plays |
| `conflict` | `http_409` | Reports a state conflict (used by conditional writes); queued offline plays are tried again |
| `rate_limited` | `http_429` | Shows "Too many requests. Try again in a moment."; defers lookups and pauses outbox rounds |
| `unavailable` | — | Marks the account's connection failed; defers lookups and keeps offline plays |
| `timeout` | `http_408`, `http_504` | Reports a slow server; defers lookups and keeps offline plays |
| `unsupported` | `http_405`, `http_501` | Treats the operation as unsupported; queued offline plays are tried again |
| `invalid_request` | `http_400`, `http_422` | Reports an unaccepted request; drops queued offline plays |
| `cancelled` | — | Ignored as a cancelled action (neutral to account health and play failures) |

Any other snake_case code stays legal and classifies as `Other`.
For `pastPlays`, any throw keeps the whole batch. See [Watch state](#watch-state).

### Provider logging

Both hosts expose `isLogEnabled(level)` and `log(level, message, fields?)` for
`trace`, `debug`, `info`, `warn`, and `error`. Messages may be strings or lazy
zero-argument functions returning strings. The native guard runs before the
function, field access, conversion, redaction, or JSON encoding. There is no
`console` shim and providers must not build a separate logger or log sink.

```js
host.log('debug', function() { return 'Catalogue request completed'; });
if (host.isLogEnabled('trace')) {
    host.log('trace', 'Catalogue page', { count: items.length, status: response.status });
}
```

Use the guard before expensive formatting or constructing `fields`; JavaScript
evaluates ordinary arguments before calling `log`. Fields are flat JSON scalars:
at most 16 identifier-like keys (48 characters), string values up to 256
characters, and a 1,536-character aggregate budget. Non-scalar fields are ignored.
Messages exceeding 2,048 UTF-16 units are replaced with a limit marker; final
native lines are limited to 4,096 units and control characters are flattened.

Logs use the same Qt filtering and application log sink as native diagnostics:
`spool.provider` maps debug/info/warn/error to Qt debug/info/warning/critical.
Info and above are enabled by default. Trace uses Qt debug severity on the
separate, default-off `spool.provider.trace` category, with a `trace:` label.
For example, `QT_LOGGING_RULES='spool.provider.debug=true;spool.provider.trace.debug=true'`
enables both diagnostic levels; `spool.provider.info=false` disables info.
Filters are checked for every call, so no per-provider cached enablement flags.
`spool.provider.budget` warns when the script limit turns a module off, naming
the operation and the CPU it spent; its debug level lists every stretch of
script work that spent 1 ms or more, to find what is close to the limit.

Spool adds the trusted provider ID and a short opaque account fingerprint, not
account labels, usernames, server addresses or configuration. URLs, recognizable
credentials and personal fields are always redacted, even with
`--unredacted-urls`. Textual Cookie, Set-Cookie and Authorization values are
redacted in both header lines and quoted JSON, including credentials acquired
after source creation. Known credentials in source configuration are also removed
when present as bare message/field text. This is defense in depth, not permission
to log secrets: never log credentials, cookies, authentication/request/response
bodies, signed stream URLs, titles or torrent hashes. Use stable event descriptions,
counts, timing and HTTP status codes instead.

## Connection speed

Declare `speedTest` and offer it in `describe().capabilities` when this account's
service offers a bounded download endpoint, then implement the operation using
the native operation host:

```js
speedTest(args, host) {
    return host.speedTest({
        url: server + "/download-test?bytes={bytes}&nonce={nonce}",
        headers: { Authorization: authorization() }
    });
}
```

Spool substitutes `{bytes}` and a unique `{nonce}` for each request. Return
exactly that many uncompressed bytes with HTTP 200. The URL must stay on an
allowed HTTP(S) origin; redirects, cookies, truncated and oversized samples
are rejected. HTTP errors remain `http_NNN`, including `http_401`.

For servers without a generated test endpoint, pass
`{url: mediaUrl, headers: authorizationHeaders, range: true}` for an accessible
static media file at least 4 MiB long. Spool supplies bounded `Range` headers,
requires HTTP 206 and an exact `Content-Range` with a valid total size, and
rejects servers that ignore ranges. URL placeholders are optional in this mode.
Each connection asks for one range from near the start of the file; a file
shorter than the test is fetched again. Cache-control
requests bypass HTTP caches. The measurement includes media-server storage
and transport overhead, without starting playback or a transcoding session.
Providers cannot supply their own `Range` or compression headers.

The test is one download over four HTTP/1.1 connections, watched in half-second
steps from the first byte. When the rate has not risen for three seconds and
held steady in them, two more connections join. If the rate stays as it was
on a path short enough for the two to have brought more in the time, the line
was the limit, and
the result says what the line carries (`about-bitrate`, with `bitrate` three
quarters of it). If it does not (a server that limits each connection, a line
that loses packets or changes, a long path or a server slow to answer),
or the test ends sooner, at 200 Mbit/s, after
256 MiB or after 20 seconds, the result only says what arrived
(`at-least-bitrate`), and `bitrate` is zero so that it cannot trigger
conversion. Generated endpoints are asked for 32 MiB at a time. Over https
one connection asks for a single byte first (`{bytes}` is 1, or a range of one
byte): how long the answer to its next request takes tells how long the path
is. An endpoint that refuses one byte loses nothing but that. The operation
that runs the test may take as long as the test does.
The result is `{bitrate, parallelRequests}` with those two rates, the time to
the first byte, the bytes received and the HTTP version; `parallelRequests` is
always one. Return it as it is.
Bodies never reach JS. The test reserves the operation's HTTP slots and shares
its cancellation. `speedTest` exists only on the operation host, not the source host.

Spool tests one server at a time, when no film plays, nothing downloads and no
lists or pictures load, and passes each account's ceiling
in `PlaybackContext.measuredBitrate`. It is zero until the line was seen at its
limit, by a test or by a film that waited for data, and zero again once anything
arrives faster than that limit. The native player finds its own number of
connections.
Use the measured ceiling only when the viewer has not chosen a session or settings
limit. Spool shows the measured speed under Quality → Auto and in Streaming settings.
Playback, downloads and loading pages cancel a test Spool started by itself, and
nothing of it is kept. A test the viewer asked for only waits for playback,
downloads and an unmetered connection.


## Quality policy

Quality limits are backend-neutral ceilings in bits/second and pixels, not
transcoder presets. Providers translate them into their service's negotiation
or source selection. Keep the same precedence across providers:

1. A nonzero player `maxBitrate` overrides automatic bitrate selection.
2. `unlimitedLocalNetwork` applies only when the media server positively
   identifies this connection as local; a failed lookup never implies local.
3. Otherwise use `preferredMaxBitrate`, then `measuredBitrate`, then a
   provider-documented fallback. An explicit choice may exceed the measurement.
4. Independently use `maxHeight`, then `preferredMaxHeight`; zero means no
   height ceiling. A local-network bitrate exemption does not remove it.

For Jellyfin and Emby, send these limits in PlaybackInfo and DeviceProfile;
for Plex, translate bits/second to the server's kbit/second bandwidth setting
and negotiate whether the selected media can direct play, remux or transcode.
Never treat a remux preference as permission to exceed a quality ceiling.
Preserve an explicitly selected edition rather than silently substituting one.
`Resolved.source` can supply fresh selected-edition bitrate and pixel dimensions
from playback negotiation. Quality menus use this original analysis rather than
a stale catalogue summary, a measured automatic limit, or transcoded output.
It may also carry the selected edition's `sizeBytes` and `runtimeTicks` (100 ns
units). `Resolved.delivery` describes the representation actually returned:
`bitrate` (bits/s, 0 unknown), `sizeBytes` and `runtimeTicks`. Direct play may
repeat the source values; remux and transcode must not assume the original
file's size, and a multipart item reports the resolved part, never one part's
bytes over the whole film's duration. Sizes and durations are positive integers
or unsigned decimal strings (for values beyond 2^53); omit what is unknown.
Spool rejects the resolve result if any of these is a boolean, fraction,
negative, null or malformed; a `pick` answer is checked on its follow-up resolve.
The player uses these facts as streaming demand priors only.

For a repackaged or converted stream, `Resolved.conversionReasons` may list
the reasons in priority order (names in `provider.d.ts`). Send `other` for an
unrecognised reason. Omit the field if the cause is unknown. Spool shows
the first specific reason in playback settings. Never send server messages
or stream addresses in this field.

`Resolved.timelineOriginTicks` identifies the source position represented by
normalized media time zero (zero when omitted). A server-started HLS stream
that already begins at the resume point must advertise that origin, so Spool
seeks only the remaining fraction instead of seeking the full resume offset
again. UI positions, reports, chapters and segment boundaries remain absolute
source positions. Seeking before the stream origin resolves a fresh stream.
Direct files and full-timeline streams keep origin zero.

A source-only service need not expose a transcoder. A future Stremio-style
provider can use the same context to select among known stream variants and
return `pick` for its provider-owned QML picker when a choice is needed.
[Stremio's stream contract](https://github.com/Stremio/stremio-addon-sdk/blob/master/docs/api/responses/stream.md)
offers descriptive names and optional `videoSize`, not a standardized numeric
bitrate, height or transcoding API. Do not infer reliable constraints from a
quality label alone; size and duration give average bitrate, not peak demand.
Unknown variants should remain visibly unknown in the picker rather than
being presented as satisfying a limit.

Only measure an endpoint on the actual media route. A generic Internet speed
test, an add-on catalogue host, or a local torrent gateway does not establish
throughput from the stream's CDN or peers. If the service has no suitable
bounded endpoint, omit `speedTest`; retain explicit quality/source choices
instead of inventing a measurement. Per-account measurements are appropriate
for a fixed media server, not interchangeable across arbitrary stream origins.

## Chosen tracks

A server that converts a video sends one audio track, and draws picture
subtitles such as PGS into the picture. `resolve` therefore says which tracks the
viewer wants: `audioStreamIndex` and `subtitleStreamIndex`, numbered like
`Stream.index`. A subtitle of `-1` is Off. An absent one is no choice yet, so the
server's own default applies.

- A provider whose server builds the stream must ask it for these tracks. One
  that always plays the file itself can ignore them.
- Say in the answer which tracks the server put in the stream, from what the
  server says and never from the request: `audioStreamIndex`, and
  `subtitleStreamIndex` for a subtitle in the stream or the picture (`-1`:
  none). Without them Spool ticks only what the stream itself shows, and does
  not remember the choice for the series.
- Naming a track must not turn a direct play into a conversion, and a direct
  play must not change anything on the server.
- Refuse a track by failing `resolve`. Spool then plays the title without it.
- Return the source's tracks in `streams`, not only those of the converted
  stream. Spool lists them all. When the viewer picks one the stream lacks, it
  resolves once more at the same position, with the new number.
- Mark a subtitle `external`, with a `url`, only when it comes as a file beside
  the stream. Spool shows and hides those without resolving again.

## Browser downloads

With `downloads`, add `browserDownload` to `optionalCapabilities` and offer it in
`describe` when granted. Desktop hosts call `browserDownload({itemId, mode: "original"}, host)`
with the same picker replies as `download`. Check download permission and return a fresh
`{url, signedIn}` for the original file on an approved HTTP(S) origin, without headers.
Set `signedIn` to true for a sign-in that works more than once, even one that expires.
Never log the link. The host asks before opening such a link for the first time per
account in this session.

## Offline downloads

Declare and offer `downloads` for original media and additionally `downloadTranscode`
only when this account's server can produce a finite, complete encoded media file. Implement
`download({itemId, mode, maxBitrate?, maxHeight?, variantId?}, host)` and return
`{url, container, headers?, size?, cleanup?}`. `mode` is `original` or `transcoded`;
encoding is performed by the server, never on the viewer's device. `container`
is a local-playable media suffix, such as `mp4`, `mkv`, or `flac`.

The endpoint must finish at EOF and contain the whole item from its beginning.
An HLS/DASH manifest, live resource, or saved online playlist is not a download.
Progressive finite server endpoints are supported, including responses without
a known length. The host streams bounded chunks to a temporary file and publishes
the copy only after success. URLs must be approved account origins; native requests
reuse account TLS trust, reject redirects, omit cookies, and use only the returned
headers. Do not put credentials in filenames or metadata.

A provider-owned release/file picker can return `PickRequest`; the host repeats
`download` with the submitted choice merged in, preserving the selected item,
mode and quality ceilings. Picks may chain, as for playback.

The host keeps the answer with the download and sends it again after a pause, a lost
connection or a restart, if the question had `variants` or says `lasting: true`. Say
that only of IDs that still name the same file in a new list. A saved answer holds only strings
of up to 512 characters without a scheme or a query, numbers, `true` and `false`; with anything
else in it Spool asks again after a restart. Name the file in `variantId`, `partId`, `stream` or `file`:
while those stay the same Spool goes on with the part it has, whatever else the answer holds.
Without any of them the whole answer has to stay the same. Fail with
`selected_variant_unavailable` when the file is gone: the host tells the viewer and asks again.
A season asks at most once. The host takes the first of a question's `variants` for each
episode; for any other question it sends the first episode's lasting answer to the
others as `follow`. Take the matching file and return it as `answer` in the plan, or
ask, which pauses that episode. All of this is optional. A `cleanup` object is opaque and lives only in memory.
Implement `downloadRelease({cleanup}, host)` when server-session cleanup is needed;
it is called on completion, cancellation and failure. Interrupted downloads are
shown as retryable failures after restart, not silently resumed with stale URLs.

## Artwork ownership

Declare and offer `artworkOwners` when returning inherited image owners.
An image tag belongs to an item, not necessarily the row that displays it.
When a thumbnail or backdrop is inherited, return `thumbItemId` or
`backdropItemId` alongside its tag. Omit the owner for the row's own image.
Spool scopes these opaque IDs to the account and preserves them in cached
media rows; home cards and details request the image from that owner.
Do not attach a parent's tag to a child without its owner ID. Series posters
and album covers retain their existing `seriesId`/`albumId` ownership.

## Artwork headers

`describe().artworkHeaders` is sent with every picture made from the `artwork`
template, so the token can leave the address:

```js
return { artwork: server + "/items/{itemId}/images/{type}?tag={tag}",
         artworkHeaders: { Authorization: "Bearer " + token }, capabilities };
```

- They go only to origins the account was granted by name; a manifest `*` does not
  count. Elsewhere the picture is fetched without them.
- They go only to addresses the template gives. IDs and tags are filled in
  percent-encoded, and one with `..` in it gets no headers. Any screen may ask for a
  picture with an ID or tag of its own, though: do not point the template at an
  endpoint that opens whatever path `{tag}` names, unless opening it is harmless.
- A redirect to another origin is refused.
- Pictures stay on disk under their address and a SHA-256 of the header lines, so
  accounts never share one and a new token fetches them again. The headers
  themselves are not written to disk. A random token cannot be found from its
  SHA-256, but a password can be guessed: do not send one here, as `Basic` does.
- Spool reads them from `describe()` when the account starts. A token that changes
  later is used from the next start.
- A host up to 0.12 ignores the field. While such hosts matter, keep the token in
  the address unless the server also serves pictures without one.

## Seek previews

Declare and offer `trickplay`. Return `resolve().trickplay` for the selected
media variant, not a global URL template in `describe()`. Sprite sheets use
`{width, height, columns, rows, count, intervalMs, urlTemplate}`; the absolute
HTTP(S) template has one `{index}` substitution. BIF sequences use
`{format: "bif", url}` with optional `width`/`height`. Pass the whole sequence
URL, not individual JPEGs: C++ parses its timestamp/offset index and decodes
the selected frame. Missing server-generated previews mean omit `trickplay`.

`PlaybackContext.videoPreviews` is the global seek-preview preference (default
true). When false, omit `trickplay` and do not request/prefetch preview-only
metadata. `details`, `remoteConnect` and `remoteState` receive the same
`videoPreviews` boolean: skip preview-only metadata and omit `preview` when
disabled. Metadata required for playback, tracks, or the ordinary catalogue remains independent.
The native loader immediately cancels active preview work and clears decoded
frames when the viewer turns previews off.

Both formats use the account's `resolve().headers`; keep tokens out of URLs.
The native loader prefetches the resume preview, caches bounded preview data
separately from posters, and uploads only the requested frame. While loading
or on failure, the player shows no preview frame or black placeholder.

## Screens

A screen is mounted with a `provider` property (`ScreenContext` in `provider.d.ts`) and may
`import QtQuick`, `QtQuick.Layouts`, `QtQuick.Controls`, `QtQml`, `QtQml.Models` and `Spool` (the
app's theme, metrics, input keys and primitives). `request()` calls an operation of this account;
`requestList()` streams `items` into the native `rows` model; `complete()` or `close()` settles the
screen once. Map error codes to your own words.

A login request that fails to reach the server still rejects with `network_error`.
For a more specific message, read the original request promise's optional `networkCause`
in its rejection handler. It can be `operation_timeout`, `host_not_found` or `tls_error`.
Keep handling `network_error` if no cause is available.

`provider.capabilities` is required read-only screen metadata. Login drafts see
manifest declarations; live account settings/pickers see effective flags;
closed contexts see an empty map. Gate optional controls with
`provider.capabilities.feature === true`. A flag never authorizes a request:
the native host and provider must still enforce account permissions and consent.
Private `activate` is never callable through `request()` or `requestList()`.

## Watch state

A `report` may be answered with `{}`. Two fields say more:

- `ended` is an `AccountIssue` for a play the server stopped, such as one over its
  stream limit. Spool stops, shows `summary` as an error and does not resolve again.
  It still sends one `stop`, so the server can free what it holds. While the play
  goes on, leave `ended` out or make it falsy.
- `userState` is what the server now holds for the item, by its own rules. Spool
  shows it unless a change of the viewer's own is still on its way.

`changed` with `userState` saves the requests a bare `changed` costs. Emit
`userStateStale` when changes may have been missed, for example when a socket
reconnects.

For plays the server missed, `pastPlays` gets up to 50 plays, oldest first.
Return one result per play in order. Use `applied` for a play you recorded,
`superseded` to keep a newer change, `rejected` for a play you will never take
and `later` to try just that play again. The other results still count.
After a throw or timeout Spool keeps that batch and offers the next one.
An answer can get lost, so count each `itemId` and `deviceAt` pair only once.

### Clocks

`at`, and every time in an event, is the server's clock. `deviceAt` is this
device's, which may be wrong by hours: use it for the time between two reports, and
correct it by the server's `Date` before comparing it with a server time. Never
store a time later than the server's now.

Since Spool 0.13, an automatic `played` mark carries the stop's `deviceAt`
through retries only if the source did not acknowledge the start. A source
may already have counted a play at its start. Marks by hand and unmarks omit
the date. To compare clocks, pair
`response.headers.date` with `response.receivedAt`, sampled when the final
response headers arrived, even after a retry. Both device times are positive
safe integers in UTC milliseconds since the epoch. Older hosts and responses
without a sample omit the field.

## Account health

Tell Spool how an account is doing with `host.emit('status', {issues})` (see
`AccountIssue` in `provider.d.ts`). Each report replaces the last; an empty list
clears it. It needs no capability, may be sent while the account starts, and
ends when the account stops. Spool keeps at most 4 issues, drops any issue with
an unknown severity or action or a code outside `^[a-z][a-z0-9_]{0,47}$`, and
drops summaries over 120 characters, detail lines over 80 (8 at most) and labels
over 24 that span lines or are not plain words. An issue whose summary is
dropped but whose action is valid stays, with a sentence of Spool's. Spool does
not look for addresses; it shows only words, short numbers, counts such as
`2/2`, times and versions with ordinary punctuation, so anything with the form of a host, address, path, file name or
token goes. `See media.example.net` and `Turn on audio/video` are dropped; `See
your server's settings` and `Needs version 1.32 or later` are not.

```js
host.emit('status', {issues: [
    {code: 'addons_blocked', severity: 'warning', summary: '1 add-on needs a streaming server',
     details: ['Example Add-on'], action: 'settings', actionLabel: 'Review add-ons'},
    {code: 'addons_unused', severity: 'info', summary: "1 add-on isn't used by Spool",
     details: ['Local Files: plays files on the other device only']},
]});
```

Use `info` for something the viewer cannot change, so it never nags; `warning`
for something degraded that they can fix; `error` when the account cannot be
used. A `warning` or `error` with an action becomes the card's button and marks
Accounts in the nav bar. Spool adds its own issues for sign-in, connection and
failing catalogue reads, so do not repeat those.

## When Play can't start

When `resolve` has nothing to play and you know why, answer
`{unavailable: AccountIssue}` instead of streams. Spool checks it exactly as it
checks `status` issues and shows it where the viewer pressed Play: a dialog
titled "Can’t play from {source}", then the same line under the title's Play
button, with your action as its button. An answer that fails the checks reads
as the bare code `nothing_to_play`. Each detail is a line of its own under the
summary, so word it to stand alone: "From Example Add-on", not the bare name.

```js
resolve(args) {
    if (onlyTorrents && !streamingServer)
        return {unavailable: {code: 'streaming_server_required', severity: 'warning',
            summary: 'These streams are torrents, which need a streaming server.',
            details: ['From Example Add-on'], action: 'settings', actionLabel: 'Set a streaming server'}};
    ...
}
```

A thrown code that equals the code of one of the account's `status` issues
shows that issue. Spool has its own words for `nothing_to_play`,
`setup_required`, and for expired sign-ins, refused permission, titles that are
gone, servers the account may not use, timeouts, unreachable servers and
certificate failures however your code or error words them; any other code reads
"{source} couldn't start this." with the code underneath.

## Testing

```
cmake -S sdk -B build/sdk && cmake --build build/sdk
build/sdk/provider-contract-runner tests/contract.mjs
QV4_FORCE_INTERPRETER=1 build/sdk/provider-contract-runner tests/contract.mjs
```

`tests/contract.mjs` exports `run()`, which returns a Promise or throws; the runner prints why a
contract failed and gives up after 10 seconds.

## Publishing

Attach the package and its `spool-provider.json` (the `feed` output) to each release. Spool can then
install it from a link to the repository: GitHub resolves to
`releases/latest/download/spool-provider.json`, GitLab to
`-/releases/permalink/latest/downloads/spool-provider.json`, and any other site to
`/spool-provider.json` at the address given. Installed providers are updated from the same place.

`feed --notes "Fixes add-on skipping."` adds what changed: one plain line of at most 300
characters, without links. Spool shows it as "What's new" after the update and beside an update
it offers; a feed without notes is normal.

An update that declares more `capabilities` or `origins` than the installed release is installed
automatically only from the official store. From the community store or a link it waits until the
viewer approves the added access.

Feed entries carry `format: 3` from the validated manifest and have no `api`
field. The same format discriminator applies to the feed and package; no
separate API-version compatibility gate is used.

To be listed in the store, open a pull request on `spool-player/spool-providers` adding
`providers/<id>.json` with that feed entry. CI downloads the package, checks its digest and validates
it; once merged, the store site is rebuilt and the provider appears in Spool.

## Pagination and collection occurrences

Pages carry opaque continuations: omit `cursor` for the first request and pass
the returned token unchanged thereafter. Only `exhausted: true` ends a listing;
short or empty nonterminal pages are valid when their cursor advances. Missing,
empty or repeated nonterminal cursors fail with `invalid_pagination`.
Collectors stop after 256 pages; collect-all also has a 10,000-row bound.
Exceeding either bound without completion reports `response_limit`.

A `browse` listing that can start at any row says so with `seekable: true` on
its pages and an exact `total`. Spool then fetches only the rows on screen,
asking with `offset` (a row number) in place of `cursor`, so a library of tens
of thousands of titles never has to be walked from the top. Optional
`browseIndex` answers how a `SortName` listing divides by first character; with
it the letter rail is exact, without it Spool estimates and corrects itself as
rows arrive.

With `sortBy: 'Random'` Spool sends a `seed`, the same for every page of a
visit and new at the next. A source that answers every page in the one order a
seed names, each title once, returns that `seed` on its pages; only then does
`seekable` count, else Spool walks the listing by cursor and drops the titles
it has already shown.

Since Spool 0.13 a short opening page continues by cursor. Spool fills later
blocks by cursor before treating them as loaded. Omit `seekable` if filtering
breaks the link between a title and its offset.

`Item.playable: false` marks a result this source can describe but not play,
such as a catalogue entry with no stream source behind it. Leave it out, or send
`true`, for anything that resolves to media. Search merges one title found on
several sources into one result: it is shown and played by default from a
playable copy, a lookup with no playable copy ranks after playable answers as
close to the query, and the source menu lists lookups last with "Nothing to
play from here". The field applies to `search` rows and `details` items alike.

`Item.entryId` identifies an occurrence within its container. It is not a media
ID and is never account-prefixed. Duplicate media IDs retain separate entry IDs
and queue occurrences. ID lookups fetch at most 50 unique IDs per request and
reconstruct the original requested order, including duplicates and omitting
missing rows.

## Capabilities

Manifest `capabilities` declares package features using these 27 names:

| Area | Names |
| --- | --- |
| Baseline account features | `search`, `searchItemTypes`, `userState`, `reporting`, `segments`, `groupPlayback`, `remoteControl`, `streamQuality`, `trickplay`, `speedTest`, `downloads`, `downloadTranscode`, `browserDownload`, `discovery` |
| Catalogue and queue | `artworkOwners`, `suggestions`, `itemActions`, `collectionEditing`, `playbackQueueReporting` |
| Preferences and storage | `playbackPreferences`, `settingsStorage` |
| Network and account | `remoteTargets`, `httpMetadata`, `originGrants`, `lanProbe`, `accountActivation` |
| Live TV | `liveTv` |

Source and operation hosts always expose the same frozen `host.capabilities`
boolean map: declared names map to `true`, and undeclared names are absent.
This is package metadata, not authorization or an account's available features.
There are no version values or application-version gates.

Return account/server availability in optional `describe().capabilities`.
Offer every available feature, including baseline features, as an actual boolean:

```js
describe() {
    return {
        artwork: server + "/items/{itemId}/images/{type}?tag={tag}",
        capabilities: {
            search: true,
            userState: canUpdateUserState,
            reporting: true,
            speedTest: hasBoundedTestEndpoint,
            playbackPreferences: canReadPreferences
        }
    };
}
```

Effective account support is **declared AND offered === true**. Missing or false
flags disable that feature; omitting the map means no offers, not baseline
defaults. Offer maps have at most 64 keys; a known key's value is a boolean, and
an unknown key is ignored. Malformed offers are rejected fail-closed. To refresh availability, emit
`host.emit('capabilitiesChanged', {capabilities: currentOffers})`. This replaces
the whole account offer map, rather than merging it. Malformed events withdraw
all offers. Losing support cancels tracked calls and updates controls; regranting
a feature cannot publish results from a call started before withdrawal.

Capability-gated operations fail with `unsupported_capability` before provider
execution when unavailable. Providers must also enforce current server/viewer
permissions inside operations and source-level background work. For example,
`userState` gates `favorite`, `played`, `progress` and `pastPlays`; `reporting` gates `report`;
`playbackPreferences` gates `preferencesRead`/`preferencesWrite`; and
`settingsStorage` gates `dataInfo`/`dataRead`/`dataWrite`/`dataDelete`.
Unrecognized custom operation names still belong to the provider's own policy.
When `artworkOwners` is unavailable, retain own artwork and ordinary series/album
fallback without inherited child tags.

### Optional capabilities

List a feature in `optionalCapabilities` when the provider works without it.
One release then serves hosts from before and after the feature:

```json
"capabilities": ["search", "reporting"], "optionalCapabilities": ["liveTv"]
```

A name this host knows is declared like one in `capabilities`; a name it does
not know is dropped. `host.capabilities` therefore says which optional features
this host has, and is the only way to ask. **Offer only names present in
`host.capabilities`**, because hosts already in the field (up to 0.12) refuse a
whole offer map with an unknown key:

```js
const offers = { search: true, reporting: true };
if (host.capabilities.liveTv) offers.liveTv = hasChannels;
```

A known name can also be absent because the viewer has not approved it. Official
providers always get the optional features the host has. A community, linked or
local-file provider gets those the viewer saw when installing it; one added by
an update, or first recognised by a newer host, stays absent until they approve
it. Approval restarts the account, so reading `host.capabilities` once is enough.

### Compatibility

Hosts and providers are released separately, so either may be the newer one.
There is no contract version, negotiation or alias. These rules keep every
release working with both:

- **New fields are optional.** A field added to an argument or a result may be
  absent, and its absence means what happened before the field existed.
- **A new argument that narrows a result is never added to an existing
  operation.** An older provider would ignore it and return the wider result,
  which looks right and is wrong. It becomes a new operation, which the host
  probes and an older provider answers with `unsupported_operation`, or a new
  capability.
- **A new event type carries only what is safe to miss.** A host that does not
  know an event ignores it.
- **IDs, tokens and cursors are stored and logged.** Whatever a provider hands
  the host to pass back (`id`, `entryId`, `variantId`, cursors) never contains a
  credential or a URL.
- **An account's `key` never changes.** See [Account keys](#account-keys).
- **Only `format` and `capabilities` fail closed.** A host refuses a package for
  another `format` or for a required capability it does not know. Everything
  else it does not recognise, it ignores.
- **A removal or a changed meaning is `format: 4`.** A field, operation, event or
  capability keeps its meaning for as long as the format is 3.

### Account keys

The `account` value a login screen passes to `complete()` is the account's
permanent identity, stored as its `key`. With the provider's `id` it is how Spool
recognises the account when its viewer signs in again, and the only name for it
that means the same on every device.

- It is the same on every device and after the account is removed and added again.
- It never contains a credential, an address or anything else that can change.
- A release must not change how it is built, not even its letter case. A
  different key is a different account: the old one keeps the sign-in, track
  choices, queue and history, and a second one appears beside it.

Pin the format with a test. Jellyfin, Emby and Plex use `userId@serverId`.

### Optional network facilities

Native facilities also enforce their package declarations before starting work:
`host.speedTest` requires `speedTest`, and UDP `host.discover` requires `discovery`.
These static checks do not replace live account operation guards or consent.

`httpMetadata` allows `host.http` to request up to 16 response-header
names. Only those lowercase names are returned, with a 64 KiB aggregate bound;
cookie-setting headers are forbidden. Redirect and cookie policy is unchanged.

`originGrants` lets account settings/pickers request an exact HTTP(S)
origin. A host-owned confirmation names the provider, account and origin,
including an unencrypted-HTTP warning. Approval updates the worker allowlist
and persists without restarting the source; denial or stale consent grants
nothing. Certificate trust remains separate.

`provider.allowOrigin(url, { domain: true })` asks instead for the URL's
registrable domain and its servers: "Allow real-debrid.com and its servers?".
Approval lets the account reach that domain and every subdomain over HTTPS and
WSS on port 443, from `host.http`, sockets and the player; another port needs
its own exact grant. The registrable
domain comes from the Public Suffix List. A host that is itself a public suffix
(`github.io`, `vercel.app`), an IP address, plain HTTP, a local-network name, a
special-use name (`.test`, `.invalid`, `.onion`, `.internal`, `example.com`) or
a wildcard-DNS or per-user namespace (`nip.io`, `sslip.io`, `xip.io`,
`traefik.me`, `localtest.me`, `lvh.me`, `plex.direct`) gets the exact-origin
prompt instead. The promise resolves `{ domain }` when a
domain was granted and `{ origin }` otherwise; without the option it resolves
`{ origin }`. Grants stay per account.

A playback `resolve` URL must be on an origin the account was granted. A
manifest `*` origin covers public HTTPS hosts. A new media host asks the viewer
the same way, for its registrable domain where it has one, and the play
continues once they allow it. The host refuses it with
`origin_denied` and does not ask when the account lacks `originGrants`, the URL
is plain HTTP and the account has no HTTP origin, or the host is on the local
network and the account has no local origin. The local-network rule reads the
literal host (loopback, private, link-local, unique-local and carrier-grade NAT
addresses, `localhost`, `.local`). Over plain HTTP it also covers a DNS name that
leads to such an address, and any question about one says so; over HTTPS a name
asks like any other. A picture on the local network is fetched over plain HTTP
only from a host the viewer allowed for an account, and a redirect from the
internet to one is not followed.

A `resolve` URL on a public host cannot lead into the home network either: if it,
a redirect or a part of its playlist leads to an address at home, that connection
is refused, and a film that cannot open without it ends with `origin_denied`.
Return the server's home address, or a name that leads there, for media that
stands at home.

A `resolve` URL that plays from the device needs no origin: a `file:` URL without
a host, or a path with no scheme. Paths are opened as local files and are never
resolved against the account's server, so return absolute HTTP(S) URLs for server
media. A network share (`//host/…`) and any other scheme are refused with
`origin_denied`.

`lanProbe` is available only to a login draft after explicit
`provider.allowLanDiscovery()` consent. `host.probeLocalHttp` probes at most
32 targets per page with four concurrent requests, a 600 ms wall deadline and
4 KiB response bodies. It scans at most two ranked private/link-local IPv4
networks (254 targets each), never public or IPv6 subnets. Opaque single-use
cursors belong to that draft's snapshot. Requests carry no credentials or
cookies and follow no redirects. Discovery does not grant authenticated access:
normal server selection still calls `allowOrigin`. Cancel/Back uses
`cancelLanDiscovery()` without disabling password or UDP login.

### Catalogue and queue contracts

A `libraries` entry with `placement: "home"` is a Home row, not a library: Spool
titles the row with its `title` verbatim and leaves it out of the library list,
navigation and library pickers. The row's header opens `browse({parentId})`, and
the viewer can hide or restore it like a library. Its cards come from `latest`
or, when the provider has no `latest`, from the first page of
`browse({parentId})` in the provider's order (one request, never paged further).
A failing row keeps its last cards or drops out without affecting the rest of
Home. Like any library, a `collectionType` of `playlists`, `livetv`, `boxsets`,
`channels` or `folders` gets no row, so such an entry is not shown at all.
A missing or unrecognised value is
`"library"`, and older Spool builds ignore the field and list the entry as a
library, so a provider can use it without a host version check.

`suggestions` provides a bounded recommendation set. No effective capability means
no suggestions section; Continue Watching is not substituted. Search remains
a bounded top-N query with progressive account delivery; offering `searchItemTypes`
says `search` honours both `includeItemTypes` and `excludeItemTypes` using
`Item.type` names. Apply exclusions after inclusions, before the limit. Omitted
inclusions allow every type. Spool requests up to 301 matches, including one
extra match to tell whether the viewer has seen the entire result. When several kinds
match, give each a place before one fills the answer. A full mixed answer
can leave any kind incomplete.

`itemActions` fetches permission-aware actions when a menu opens.
`collectionEditing` edits container-local occurrence IDs, preserving
duplicates. The host supplies both the post-removal index and preceding entry
ID for moves; the provider chooses its native move style. Unordered/read-only
containers do not offer movement. Mutations are serialized and uncertain
results trigger a refresh, not an assumed rollback.

`playbackQueueReporting` adds an immutable queue snapshot only on start,
restart or membership/order revision. Ordinary progress can carry the current
index without recopying the queue. Each account receives up to 200 of its own
entries around the current occurrence. The index is relative to this window,
and moving the window changes the snapshot revision.
Unknown exact occurrence indexes are omitted rather than guessed.
PMS queue preparation runs on the source host and emits sanitized
`playbackQueueStatus` events; failure is nonfatal to ordinary playback reports.
Mixed audio/video queues cannot be represented by one PMS queue. Bulk append
is verified against count/order and occurrence IDs, with read-back before
reconciliation after uncertain mutations; fixture success is not a live-server
compatibility guarantee.

Protected `remoteTargets` state uses the same sheet/BIF descriptor in
`preview`, with an optional `headers` map. Use the same account/device
authorization as media requests; never put tokens in preview query strings.
The host keeps headers out of QML, validates the approved HTTP(S) origin and
numeric `{index}` substitution, and decodes previews through the dedicated
native loader. Authenticated previews bypass URL-only disk caching and cookies,
reject foreign-origin redirects, and keep cached data isolated by session.

### Live TV

`liveTv` adds `channels`, `guide`, `onNow` and `guideRange`. Offer it only while the
signed-in user can watch live TV on the server. Channels are `TvChannel` items with
`channelNumber` and, when known, the `airing` programme. Programmes are `TvProgram`
items (or compact `Programme` cells from `guide`) carrying `channelId`, `startMs` and
`endMs` in UTC milliseconds. Spool pages the guide itself: at most 100 channels and 24
hours per `guide` call, never the whole lineup or horizon.

Spool plays a channel with `resolve({itemId: <channel>})`, and an airing programme by
resolving its channel. Return `live: true` for the unending stream. Spool then shows
no duration, sends no `progress` or `played` and marks nothing watched, but still
sends `report` start, progress and stop. Close any server-side stream or tuner on
stop, because Spool zaps by stopping one channel before resolving the next. A
manifest declaring `liveTv` is refused by hosts that predate it.

### Native preferences and application data

`playbackPreferences` exposes the service's own audio/subtitle defaults.
Language values use ISO-639-2 (empty means no preference); the host normalizes
two-letter codes through Qt. A writable mode must round-trip its full normalized
vocabulary. Writes merge only the four mapped fields into a freshly fetched
configuration and preserve unrelated fields and user policy.

`settingsStorage` stores application-owned JSON documents by canonical
UUID, not filesystem or service paths. Values include JSON null; `found:false`
alone means absence. Documents are bounded to 64 KiB of compact UTF-8 JSON and
depth 16, or the provider's smaller advertised limit. Malformed, oversized or
inaccessible documents are errors, never empty documents to overwrite.
`dataInfo.maxDocuments` declares how many such documents one account may keep
(at most 64; omitted means 1). Spool keeps settings, chain definitions and
per-device data in separate documents and syncs only what fits the budget.

`dataInfo.conditionalWrites` describes actual server guarantees. With CAS,
`expectedRevision:null` means create-if-absent and a stale revision is
`conflict`. Replacement-only implementations reject any expected revision with
`unsupported_condition`. Jellyfin/Emby DisplayPreferences preserve the whole
DTO and unrelated CustomPrefs while changing only `spool.data.v1` in the
signed-in user's Spool partition; they advertise no CAS. Plex advertises
neither a preference writer nor application-data storage.

### Discovery and contextual screens

`host.discover({port, message, timeout})` sends the provider's UDP discovery message
on active IPv4 broadcast interfaces and returns an ordinary JavaScript array of
`{address, text}` replies. Jellyfin/Emby discovery uses broadcast, not multicast.
The host owns sockets, reply limits and cancellation; providers parse their own
protocol. Retry broadcast discovery when the viewer chooses local search, before
the optional consented `lanProbe` HTTP fallback. HTTP continuation pages can
be short or empty when their wall deadline expires: follow each new cursor until
`exhausted`, rather than assuming every page scanned the requested target limit.

Provider QML is contextual. A playback `pick` result opens `ui.picker` over the
current details page with a dimmed background and returns its completed arguments
to resolution. Picks may chain (a stream, then a file, then origin consent): each
answer accumulates into the next resolve, and a fifth `pick` in one resolution
fails with `pick_limit`. Closing cancels the pending choice; it does not replace
the details route. Providers can compose sections within their screens (for example, an inline
Quick Connect code underneath password sign-in).

When Add profile or Sign in again targets a saved account, login QML receives
`provider.arguments.setupContext` with `accountId`, `serverId`, `serverName`,
`serverOrigin` and `purpose` (`addProfile` or `reconnect`). These are nonsecret
identity hints, not authentication or permission grants. The source factory
privately receives `{setupContext, setupAccount}`, where `setupAccount` is that
provider's retained account configuration. Decide inside provider logic whether
its owner/household session can authorize selecting another viewer; never expose
it to QML or borrow the existing viewer's media permissions. A reconnect must
complete as the original account/server. Providers may emit `configuration` from
a draft before completing with public account/label/group/detail metadata; the
host commits that private configuration only after successful activation.
`ServerLogin.setupContextOperation` can name a provider operation returning
`{server}` to skip address entry while preserving provider-owned base paths.

`describe()` may return `detail`, the line Spool shows under the account's
name. When a saved account starts, a string `detail` replaces the one sign-in
gave, cleaned the same way (one line, at most 256 characters, control and
bidi control characters removed; joiners U+200C and U+200D are kept), so a
release can correct it without the viewer signing in again. Omit it to keep
the stored line.
A sign-in or reconnect keeps the `detail` its own result gave.

`remoteTargets` supplies the shared device dropdown's target, state, command
and queue data. Set a target's `customControls` when it also needs provider-owned
QML. The host mounts `ui.picker` with `{kind: "remoteControls", targetId}` as a
section inside the dropdown; `provider.complete`/`close` returns to shared device
controls. Use layouts that adapt to the available width and height. Full-page
remote controls can also open the same component as a modal overlay. Providers
never need to navigate a shell route to add these controls.

When a target's `id` identifies a session, include an opaque `deviceId` stable
across sessions of the same device within this account. Spool can then reconnect
after a restart. Omit it if unknown. Display names do not identify devices.

### Private account activation

Declare and offer `accountActivation` for the native activation transaction.
`describe().activation` identifies its opaque `familyId` and `identityId`.
The host alone invokes `activate` with native-controlled `reason` and `lastUsed`,
an optional in-memory `grant`, and nested picker `answers`. Picker submissions
cannot replace the native fields. Grants are bounded to 16 KiB and are never
persisted or exposed to QML. Return a genuine grant or `PickRequest`, not a
fabricated success.

Prepared accounts remain locked until native approval commits. They may run only
`describe` and the private activation operation, and cannot launch authenticated
source-host background requests while locked. Cancellation, failure or stale
generation/consent cannot unlock the account or publish it. Capability flags do
not bypass this approval gate, origin consent, TLS trust or server/viewer policy.
`activationConfiguration` events may update authorized device-local boolean
family options only; they are not settings-sync data or credentials.
