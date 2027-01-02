# Providers

Everything Spool plays comes from a provider: a package of JavaScript and QML that knows one kind of
source (a Jellyfin server, a service, a folder). The app itself knows none of them. This page is how
the pieces fit; `sdk/README.md` and `sdk/provider.d.ts` are the provider author's side.


## Release installation flow

Spool bundles the five provider versions pinned in `providers/lock.json`.
Saved accounts normally open Home. The provider
chooser is used to add a server or sign in as another viewer. Selecting an
uninstalled provider downloads, verifies and installs it, then opens sign-in;
selecting an available update likewise continues into sign-in.
A modal reports download progress and the verification/installation stage, then
closes automatically on success or failure. Settings retain the existing provider
update policy; background updates use the same progress display.
For a package-schema cutover, verification may bundle archives built from the
canonical provider checkouts. Release promotion must publish those exact bytes
and replace the curated catalogue entries with the real release URLs and digests;
working packages must not be described as already published releases.

## Moving parts (`src/provider/`)

| | |
| --- | --- |
| `ProviderPackage` | Reads `.szo` (ustar compressed with official libzstd), validates manifest format 3 and every path, stages inert files before registry admission and atomic activation |
| `ProviderRegistry` | Every module (bundled at `qrc:/providers/<id>/`, installed under the data directory; newest wins) and every account. Starts enabled accounts, owns setup drafts, screens (`ProviderUiContext`) and `pick()` |
| `ScriptRuntime` / `ScriptBridge` | One worker thread and QJSEngine per module; `createSource(configuration, host)` per account; host HTTP, sockets, timers, discovery, events. Only snake_case error codes cross back |
| `PortableProvider` | One running account as a `Provider`: catalogue, search, item state, playback and artwork from its operations and URL templates |
| `SourceHub` | The single `Provider` the app sees. Scopes IDs as `<8 hex of account>:<id>`, fans list requests out to every account in parallel and interleaves them, routes everything else to the owning account. Search is planned per server (below) and shown as each answer lands |
| `ProviderStore` | `official.json` and `index.json` from spool-player/spool-providers (Pages), install by link, update checks and the `providers/updates` policy |
| `app/GroupPlaybackController` | Watching together over whichever account the group is on: clock, drift, buffering, queue handoff. Providers translate their protocol into `group` events |

### Current capability contract

Format 3 is the single package schema boundary; manifests and feed entries do
not carry a separate API version or extension wire-major map. A manifest's
`capabilities` is a bounded list of known feature names. The worker exposes
those declarations as the frozen boolean map `host.capabilities`.

Each account's required `describe()` operation returns its current boolean
`capabilities` offers. Only a declared capability explicitly offered as `true`
is enabled; absent offers are disabled. Providers replace their account offers
with `host.emit('capabilitiesChanged', {capabilities})`. The registry updates
native feature flags and provider screens together, cancels affected operation
scopes, and rejects results from a withdrawn capability even if it is offered
again before completion. `callSource`, `callSourceMediaPage` and `callSourceItem`
are the single operation boundary: optional operations are guarded before
provider execution, including the validated native preferences and settings
storage paths. Unsupported operations fail with `unsupported_capability`.
Joined group playback also follows its owning account, not aggregate availability:
withdrawing that account's `groupPlayback` clears the active group, synchronization
timers and pending group handoff so playback controls return to local ownership.
Another account offering group playback cannot retain the withdrawn group's state.

Capabilities advertise behavior, not permission: per-account server policy,
private activation approval, explicit origin/LAN consent, cancellation and
conditional storage writes remain independent guards. Provider screens read
`provider.capabilities`; login drafts see declarations and live account screens
see effective offers. Closed screens see no capabilities. Providers and host are
released separately; `sdk/README.md`, "Compatibility", has the rules that keep both
working. Old package schemas are not adapted or negotiated.


`src/providers/local/LocalProvider` is the one native provider: explicitly
selected desktop folders form a library, with no implicit Movies-folder account.
The download service also supplies a dedicated **Downloads** instance on every
platform, using its durable inventory (including Android content documents)
and credential-free media metadata. That inventory remains usable offline and
after removing the originating account; local playback progress persists in
the application data directory.
Folder accounts also persist resume position, watched status, favorites and play
counts in separate account stores. Scanning and state reads run on workers;
progress writes are batched in the background and flushed on shutdown. File
watches debounce rescans, with periodic scanning when native watch limits are
reached. **Save folders and rescan** in account settings explicitly refreshes
the library. Local listings support A–Z jumps, Video/Audio and status filters.
Native modules may register a compiled QML root for setup/settings; their drafts do
not create a JavaScript runtime. Canonical-path item IDs distinguish same-named files
and deduplicate overlapping roots; the local cache scope is versioned for this cutover.
Local video artwork is extracted on demand through `ArtworkService`'s serial thumbnail
worker using libmpv software rendering and Qt image encoding.
Core never includes `src/providers/`; `tools/check-module-seam.sh` (ctest `module-seam`) enforces it.

`LiveTvSource` (capability `liveTv`) reads one account's channel lineup, guide
windows (at most 100 channels by 24 hours, decoded on the worker into
`LiveProgramme` cells), On Now and the guide range. Lineups are per account and
never merged; `SourceHub::fetchGuide` refuses channel IDs from two accounts.
`LiveTvController` holds the lineup, On Now and zapping; `LiveTvGuideModel`
loads the guide in 50-channel by 6-hour blocks, two at a time, keeping 64 for
half an hour. A resolve result with `live: true` makes a live session: no
duration, resume point, watched state or up-next, seeks only inside mpv's
buffer, one HTTP connection, and EOF reconnects to the live edge with backoff.
Session start, progress and stop reports still go to the provider, which
closes the server's live stream on stop. A host that does not know `liveTv`
refuses a package declaring it (store update or sideload) while validating,
before anything is written, and keeps the installed or bundled version.

`resolvePlayback` carries a `StreamChoice`: the tracks the viewer chose, or that the
series remembers, or else the subtitle the film marks. mpv can only select what is in the stream, so for a converted
one (`PlaybackSession::converted()`) `PlaybackTrackParser::addSourceStreams` lists
the source's tracks and marks those the server left out. A choice that needs
another stream, or comes before the film has loaded, waits in one place,
`PlayerController::awaitedTracks`. `AppController::resolveWithTracks` compares every
answer with it before playing, and `settleAwaitedTrack` ends it once the new
stream's tracks are known. Only then does the series remember it.

`DownloadSource` negotiates original or finite server-transcoded media independently
of playback `resolve` and reporting. Manifest `downloads` and `downloadTranscode`
capabilities gate choices per owning account; the latter is not inferred from
ordinary streaming quality. `DownloadManager` streams bounded native chunks into
incomplete files/documents, cancels requests, applies account origin/TLS policy,
rejects redirects/playlists, and commits a complete offline inventory only at EOF.
Server session cleanup is memory-only and calls `downloadRelease` after terminal
transfers. See `sdk/README.md` for the exact operation and picker contract.
Download negotiation scopes also own pending provider pickers. Cancelling a
download closes only its picker and rejects stale answers before any second
server operation; ordinary playback and concurrent download pickers are unchanged.
Closing the provider's own choice screen cancels a download that has nothing yet and
pauses any other, with what had arrived. An open question holds no place in the queue. Preparing status covers both viewer choice and negotiation.

Library grids request rendered artwork only for tiles intersecting the viewport.
Buffered and pooled delegates do not occupy the render queue; scrolling cancels
out-of-view loads so newly visible tiles can load without waiting for earlier rows.
Speculative artwork prefetch runs only while no visible render waits, and skips
images already in memory or on their way. A render whose image is already on its
way, as a prefetch or for another tile, waits for that response rather than
asking again; cancelling one tile's load keeps a response other tiles still
wait for, and cancelling prefetches keeps one a visible tile waits for.

## Accounts

An account is one sign-in on one provider: its module, a key the provider chose (`user@server`),
a group, a label, the origins it may reach and its configuration. The key is the account's
permanent identity: the same on every device, never containing a credential or an address, and a
provider release must not change how it is built. Signing in again finds the account by module and
key. The account's own ID is random and local to the device; its first eight hex digits scope every
item ID, so a new account draws again until no saved account, even one waiting for its source, has them. Metadata lives in the durable
database (`providers/accounts/2`); configuration, which holds tokens, lives in the platform credential
store and is read off the GUI thread. Accounts in the same group (users of one server) are
alternatives: using one sets the others aside. Accounts in different groups are shown together.
The app shows an account's address as its configuration's `serverAddress` when the provider sets
one (a readable name for the address in use, such as `Local · 192.168.1.5`), else as the host and
port of its `server`.

Viewers that are alternatives to one another form a **profile set**: one
provider activation family (such as a Plex Home, which spans its servers) or,
without one, one provider group (the users of one server). One person per set
watches at a time; independent sets appear on Home together. Choosing a person
in a family brings their other saved servers along, authorized by the in-memory
family proof rather than another PIN. Providers own sign-in and any PIN; the host
only groups what they describe and never assumes a Home API.

Each set has a device-local startup choice, persisted with the account metadata.
After adding any provider, select the watching profile, then choose **Always use
this profile** or **Choose a profile at startup**. This includes single-user and
account-free providers. Without a choice the last-used viewer opens. A pinned profile
opens even when another was used later, but the provider still sees the honest
last-used flag, so a protected profile stays locked rather than skipping its PIN.
Only the active, authorized viewer can be pinned. When a set asks, its viewers stay
stopped and **Who's watching?** opens at launch for those sets only; other sets
start normally. The chooser precedes recovered routes after shell close, memory
reclaim or a crash; Home cannot bypass an unanswered set. Startup activation never
opens a PIN chooser.
The preference applies to the viewer actually selected, including a previously
saved viewer chosen instead of the newly added account; finishing clears the
new account's onboarding marker.

**Accounts** lists every profile set as one card: server-type when the account
has an address (titled by the server), account-type otherwise (titled by the
provider, with the account's identity under it). A card has one labelled action,
chosen by `qml/pages/SourceActions.js`, and a More menu; a set with two or more
people shows a strip of them. Its source page (`providerDetails` with
`{moduleId, set}`) holds status, people, settings, the provider group
(`ProviderUpdateSection.qml`: installed package version, provenance, updates)
and removal, last. Without `set` it is the provider's own page. Account settings
mount the provider's existing settings surface; opening the page never activates
a locked viewer. Reconnect, profile activation and PIN approval remain explicit
provider-owned flows.
Watching-profile tiles and linked login choices carry the installed provider logo
at bottom-left and version at bottom-right, with complete provider/version text for
assistive technology. Compact login tiles retain their lock badge above the stamps.

Account health reaches the page as `Providers.accounts[].issues`, each
`{code, severity, summary, details, action, actionLabel}` with severity `info`,
`warning` or `error` and action `settings`, `signIn`, `retry` or none. The host's
own come first: `sign_in_required`, `provider_stopped`, `connection_failed`, and
`libraries_failing` while any of `libraries`, `latest`, `resume`, `nextUp` or
`browse` keeps failing for a reason other than sign-in or connection (each named
in plain words; forgotten on that operation's next success, on restart and on
**Try again**, `retryAccount`). Then the provider's, from its `status` event:
no capability needed, accepted while the account starts, at most 4 issues with
a `^[a-z][a-z0-9_]{0,47}$` code, a single-line summary of at most 120
characters and up to 8 detail lines of at most 80 (text that is not plain
words, numbers, counts such as 2/2, times and versions is dropped, so no
address, path or token can show; `UserErrorFormatter::plainWords`), cleared when
the account stops. A valid action outlives a summary that is dropped: Spool puts
its own sentence there. An `info` issue never asks for
anything; `error` and `warning` issues with an action become the card's action
and light the Accounts dot in the nav bar.

A Play the viewer asked for that cannot start becomes one play problem
(`AppController.playProblem`: `{itemId, accountId, sourceName, issue, retry,
otherSource}`) instead of a toast. The issue is, first match wins: `resolve`'s
own `{unavailable: AccountIssue}` answer (decoded like a `status` issue; an
invalid one is the code `nothing_to_play`), the account's standing issue with
the thrown code, or Spool's words for the shared codes (`nothing_to_play`,
`setup_required`, then the families `UserErrorFormatter::classify` recognises
in any wording: sign-in, permission, refused origin, not found, certificate,
timeout, unreachable, refused request, unplayable file; else the code itself, or the server's own sentence when
it is safe to show). `sourceName` is the server's own name, or its provider's
when that name is generic or has the form of an address. `otherSource` is the
first other copy `SourceHub` ranks as playable that has not refused in this
attempt and, in a group, is on the group's account; it follows the servers while
the dialog is open. When every copy has refused, one issue (`no_copy_plays`)
names them all, and Try again asks the copy that may answer differently. A
sign-in that expired stays the action whatever refused after it, with its
server's name and `accountId`, else a setting to change. The shell's `PlayProblemDialog`
shows the problem until it is answered, something else plays or the page is
left; the title page keeps it under Play (`playProblems`) until a Play of the
title starts, the account's issues change while the dialog is closed, or it
restarts. The problem
belongs to the title that was pressed, also when another item plays for it: a
programme's channel, or the file that holds a double episode. A Play the viewer
calls off says nothing. A file that resolves but never opens counts as a Play
that did not start.

Every start is one `PlayAttempt` (`src/app/PlayAttempt.h`), held by
`AppController` from the press to the first picture, a failure or a cancel: the
title or list, its position, its audio and subtitle choice, where it plays, who
asked, and the copies that refused with what was asked of each. Play from, Try
again and Sign in again start it anew. The next start, Stop, Back
(`cancelPendingPlayback`) and, for a Play the viewer pressed, leaving the page
(`leavePage`) end it, and later answers for it are dropped. While it runs
(`playbackStarting`) a second press of the same Play does nothing and its
account's own notice stays quiet. A title still opening when the next start
takes over has nothing to say if it fails. In a group, `GroupPlaybackController`
keeps one entry (`SentQueue`) for each queue it sent, wanted until the viewer
asks for something else, so an answer to a stopped play starts nothing; an entry
without an answer goes after 15 seconds, with one message if it was still
wanted. `tests/app/PlaySequenceTest.cpp` runs random steps against these rules.
`AppController::startFailed` holds the one
rule for who answers a failure: a Play the viewer pressed gets the dialog;
playback that breaks later, queue steps, channel zapping, remote commands, the
group and launches from outside get one toast, with Try again when there is an
item to try.
A playable kind of item whose source sends `playable: false`
(`MovieItem.lookupOnly`) shows "{source} lists this title but has nothing to
play for it." in place of Play and Restart, then the account's first warning or
error, if any, with its fix; the item menu offers no Play and no queue entries
for it.

A card's status names one short state (Watching as …, Opening…, PIN needed,
Can't connect, Sign in needed, Removing…), and so does each person's tile. Activation
failures appear beside their profile as an accessible alert. A failed operation
on a running account also warns on Home and emits a notification: a live provider
runtime does not establish server reachability or valid credentials. A successful
library request clears a connection failure; local configuration reads do not.
Authentication failures require signing in again. A pending switch can be
cancelled with Back or the remotely focusable Cancel button, leaving the
current viewer unchanged. Every tile has a menu (Menu key, hold, right-click) with
Remove, even while its activation is pending or has failed; removal cancels the
pending activation and never requires a successful one. Selection returns Home only
after successful activation. Search uses these same selected identities, never
saved alternative profiles or a union of their permissions.
Server controls wrap below their label at narrow widths. Startup preference
buttons stay entirely visible, with Up/Down as well as Left/Right remote navigation.
Login admission opens that profile immediately, so unfinished or failed activation
can be cancelled, retried or removed without waiting behind a login spinner.
An incompatible catalogue update does not block signing in to an already installed,
validated provider; the incompatible package itself still cannot be installed.

Startup schedules saved identity/settings restoration before loading the full
QML shell; disk and network work remain asynchronous. Home distinguishes its
initial loading state from partially available content and keeps a small
**Loading more…** indicator while another account or shelf is pending. When a
later inventory adds libraries, Home refreshes again rather than treating an
earlier partial inventory as complete. Surviving Home shelves keep their native
models, while row insertions and moves update the view in place and preserve the
focused card's viewport position. Existing library-grid rows and artwork remain
visible during background refreshes.

For music, `Resolved.loudness` can supply `trackGainDb` and `albumGainDb`
(gains from −60 to +60 dB), linear `trackPeak` and `albumPeak` (1.0 is full
scale) and `referenceLufs` (default −18). Omit unknown fields. Spool adjusts
gains to −18 LUFS and limits boosts to 6 dB without a peak. With volume
levelling on, an ordered, unshuffled album uses album gain when available.
Otherwise Spool uses track gain. A missing server gain lets the file's
ReplayGain tags take over. Older hosts ignore the optional object.

Provider result objects omit properties whose JavaScript value is `undefined`,
including unknown optional playback facts such as source size or runtime. This
does not coerce explicit `null` into a valid media fact, change array entries, or
relax the bridge's node/byte limits.

Add profile and Sign in again carry the selected server into setup; the viewer
does not re-enter its address. `beginSetup(moduleId, accountId, purpose)` validates
that the selected account belongs to the provider. Login QML receives only
`arguments.setupContext` (account/server identity, public origin and purpose).
The provider factory privately receives `setupAccount`, its own retained
configuration, and decides whether household credentials can be reused. Reconnect
must return the saved account/server identity. Draft `configuration` events store
credentials privately until setup commits; they need not travel through QML.
Removal shows its state immediately and settles locally within three seconds even
if best-effort server sign-out never answers.
Approving another server extends the existing login draft in place: private
link/member selection and retained provider state survive origin approval. This
login authority does not require the optional saved-account `originGrants` offer.

Changing the browsed account set immediately removes unavailable accounts from the
library list, Continue Watching, Next Up and Recently Added while retaining the
remaining accounts' rows. Home content then refreshes with the current libraries.
Pending home/cache and library-list responses from an older account set cannot
restore removed content.

Library visibility and ordering are local presentation preferences keyed by
opaque scoped library IDs. Hiding a library does not change the retained catalog,
Continue Watching, Next Up, or all-media query scope. Ordinary mouse dragging
scrolls the library row. Right-click or hold opens Move, Hide library, and Show
hidden libraries; only explicit Move enables reordering. Hidden libraries can
be restored individually from this menu or the library heading, even when all
libraries are hidden. Direct navigation resolves IDs against the full catalog.
A library a provider places on Home (`placement: "home"`) has no card and no
place in library pickers; it appears only as a Home row named by the provider,
whose See all header and each card's menu (See all, Hide row) open or hide it.
A hidden Home-only row is not fetched, and a failing one keeps its last cards or
drops out without holding the rest of Home back.

Episode completion immediately removes the played episode from Continue Watching
and Next Up, replacing it with a known chronological successor from that same
account-scoped series when available. After the played mutation is acknowledged,
the two rows refresh from the server. Older home/cache requests and eventually
consistent responses cannot restore the completed episode or erase a newer local
resume update.

`Item.unplayedCount` (and `UserState.unplayedCount`) is an optional non-negative
integer for `Series`, `Season` and `BoxSet` giving how many playable descendants
remain unwatched (`0` shows a watched tick; omit when unknown or when the
container has no playable descendants). Local episode watched changes update
loaded parent series and seasons immediately through `ItemStateLedger`, and the
source's later read replaces the estimate.

Search dedupes same-server item IDs, then dedupes across independent sources using
database identifiers scoped to the media type. Identifier namespaces are case-insensitive;
IMDb, TMDb and TVDb values normalize whitespace, supported URL/protocol forms and numeric
padding. Matching identifiers merge translated titles, but conflicting identifiers in any
shared database keep items separate. Movies and series without a conflicting identifier
can also match an identical case-insensitive title and known year; punctuation and accents
are not removed. Episodes and seasons never merge by title alone, and unknown years do not
trigger title fallback. Results rank by how closely the title matches and then by each
server's own order. The best-ranked original item retains its source-scoped activation and
artwork; its provider icon and server label appear on every search card. A new query cancels
the last one's operations.

A provider's login screen completes with the account; the registry keeps the origins the viewer
allowed during setup, never ones the provider claims. Authentication and incomplete-configuration
failures (`http_401`, `auth_required`, `invalid_token`, `invalid_config`) expose an actionable
sign-in state without saving failed candidate credentials. Incorrect PIN answers stay retryable.
On first launch after upgrading, sign-ins saved by the old native Jellyfin client become Jellyfin accounts.

## Where providers come from

- **Bundled**: `providers/lock.json` pins each package by SHA-256 (Jellyfin, Emby, Plex,
  Stremio and Open Movies, from their `spool-player` repositories); CMake checks and unpacks it into
  a resource at configure time. `-DSPOOL_PROVIDER_OVERRIDES=id=/path/to/checkout` replaces matching
  pins with working trees and adds supplied provider IDs absent from the lock. Unspecified pins
  remain unchanged; empty overrides preserve release behavior. Pin published release assets.
- **Store**: spool-player/spool-providers lists reviewed releases; first-party ids (`spool.*`) follow
  their own releases automatically, community ones change through pull requests.
- **Link**: a GitHub or GitLab project, a release package link, or any site serving
  `spool-provider.json`. Updated from the same feed. Future packages use `.szo`
  (Spool Zstandard Object); existing published `.tar.zst` URLs remain valid transport names.
- **Local file** (open builds only): inspect a bounded package without executing JS/QML,
  loading candidate icons, starting accounts or changing the installation. Host confirmation
  shows supplied, unverified publisher text, installed → incoming version, provenance,
  declared capabilities/network scope and their differences, and code/credential trust.
  Cancel invalidates consent without changing installed code or saved accounts.

Every download is installed only when its SHA-256 matches the entry. Installing a newer version
restarts that module's accounts in place.

A catalogue entry's own `version`, `url` and `sha256` are what every host reads. A release that
needs a newer host goes in the entry's `releases` instead, each with its `version`, `url`,
`sha256` and the capabilities it `requires`:

```json
{ "id": "spool.jellyfin", "version": "0.2.17", "url": "…", "sha256": "…",
  "releases": [{ "version": "0.2.18", "url": "…", "sha256": "…", "requires": ["liveTv"] }] }
```

Hosts from before `releases` never look there, so they are not offered the release, download
it or report that it did not match. A host that reads it takes the newest release whose
`requires` are all capabilities it knows, falling back to the entry's own version.

`requires` is for a release that cannot work without the capability. One that can names it in the
manifest's `optionalCapabilities` instead, and the same release serves every host.

### Optional capabilities

A host uses the optional names it knows and ignores the rest. What an installed provider may use is
`ProviderRegistry::grantedCapabilities()`: everything it requires, plus the known optional names its
source or the viewer approved. `describe()` offers and `host.capabilities` never exceed it.

- Bundled providers and packages from the official catalogue get every optional name the host knows,
  including those a later version of Spool is the first to know.
- A community, linked or local-file package gets the known names it had when the viewer installed it.
  A name added by an update nobody reviewed, or first recognised after a host update, waits:
  the provider runs without it until `approveCapabilities()`, which restarts its accounts.
  `declineCapabilities()` stops asking. A capability the replaced release already had, required or
  approved, needs no new approval.

The approved and declined names are saved per package (`providers/approvals/1`) and read, with the
source in `providers/origins/1`, before any account starts. A package installed before there was a
record counts as approved for the names hosts knew then, a frozen list in
`ProviderCapabilityContract.cpp`. `Providers.modules` lists `awaitingCapabilities` and
`unknownCapabilities`; install and provider details show the latter as features this version of Spool
does not have.

### Updates

`ProviderStore` checks every installed provider against where it came from
(`ProviderUpdateSchedule`): 8 s after launch; 5 s after a return to the foreground when the last
finished check is more than an hour old; every 6 h ± 30 min while open, re-armed after each check;
and at once from `Store.checkNow()`, which joins a check already running. A check in which any
catalogue or feed did not answer is tried again after 1, 5, 15 and then every 60 minutes until one
fully succeeds, and a return to the foreground at least a minute after it checks in 5 s. Under
"Only when I check" (`providers/updates` = `manual`) nothing is checked in the background; leaving
it checks like a return to the foreground, and also when no check has run yet. A request that dies
in transport without a status (a keep-alive connection the system closed while the app was away)
is tried again like any transient failure. Catalogue and feed requests send `If-None-Match` with
the `ETag` of this process's last answer; a `304` reuses that answer. A bundled build schedules and
requests nothing.

`official.json` and `index.json` answer for their own providers and a feed for its provider
alone: one that does not answer leaves the others' offers alone and keeps what it offered before
on offer, without installing it until a check in which it answers.
A catalogue a page fetches with `Store.refresh()` rebuilds the offers that come from it exactly as
a scheduled check does, installing them under "Automatic". Installs wait while anything is
playing, since installing restarts the provider's accounts, and run once playback stops; one the
viewer asked for emits `updateWaiting(id, name)` once.

A bundled provider, or a store release replacing one, updates from the official catalogue when it
lists the id and from the community catalogue only when the official one does not and the index
row is not `official`; never from a link or a file. A package that replaced a bundled provider
any other way keeps its own origin and is not updated from a catalogue.

An update from the community store or a link whose manifest adds capabilities or origins waits
for the viewer in every policy (`review`), naming what it adds in plain sentences;
`Store.approveUpdate(id)` installs that exact release, and `Store.update(id)` on it emits
`reviewRequested` instead. Official and bundled providers never wait. A catalogue entry or a
chosen `releases[]` element may carry `notes`: one plain line of at most 300 characters without
links (`spool-provider.py feed --notes`); anything else is dropped.

`Store.updateInfo` maps each installed provider to `{ state, installedVersion, version, notes,
changes, installedAt, previousVersion, checkedAt, checkError }` with `state` one of `current`,
`available`, `review`, `waiting`, `installing`, `failed`. A source that does not answer fails only
the providers that update from it: their `checkError` says so and `checkedAt` keeps the last time
it answered. `Store.dismissUpdate(id)` remembers "Not now" for the offered version; the update
stays in `Store.updates` with `dismissed` set. When the provider was installed, what it replaced
and the dismissed version live beside its origin in `providers/origins/1`.
`updated(id, name, version, background)` follows every replaced release.

Every check logs one `providers: update check (<trigger>), policy <policy>, official <result>,
community <result>` line, with trigger `launch`, `foreground`, `timer`, `retry`, `policy`, `manual`
or `catalogue refresh` and result `ok`, `unchanged`, `failed (<code>)` or `not needed`. It then
logs `providers: <id> <installed version>: <outcome>` for each installed provider it considered:
`up to date`, `offered <version>`, `installing <version>`, `waiting for playback`, `waiting for
review`, `busy`, `offered <version> (source did not answer)`, or the reason it was refused
(`source not permitted`, `revision changed`, `not listed`, `id mismatch`, `not newer`, `invalid
entry`, `incompatible format`, `catalogue failed (<code>)`, `feed failed (<code>)`). A background
install that is refused logs its code, and a download that gives up logs `providers: download
failed: <why>, error <QNetworkReply error>, status <HTTP status>, <n> attempts` with why one of
`deadline`, `no reply`, `redirect refused`, `too large`, `network` or `invalid address`. The lines
carry ids, versions and codes only, never an address.


`Store.inspectFile(fileUrl)` returns a request ID and asynchronously reports
`fileInspectionFinished(requestId, preview, error)`.
The preview's opaque token binds exact validated contents and the installed-provider revision.
`installInspected(token)` consumes that approval without rereading the pathname, and reports
`fileInstallationFinished(token, moduleId, error)`. A changed pathname cannot swap approved bytes.
`cancelInspection(operationId)` cancels only its matching inspection/consent/install; omitting
the argument cancels the current operation. Still-staging cancellation prevents activation.
Staging never mounts candidate code; the registry rechecks lifetime, per-module revision and
consent immediately before activation. Local transfer rows carry `operationToken` and actual
committed staging-file byte counts. Consumers retain modal input ownership until their matching
completion, never advancing from unrelated global `problem`/`installed` signals.

A matching module ID, claimed publisher or supplied digest is not distribution authentication.
Unverified local files cannot replace native, bundled, official, community, URL or unknown
installed identities. Only an existing file-installed provider may receive a newer local-file
version, with renewed explicit consent every time. Saved accounts, their credentials,
session identity and approved origins remain registry-owned; install approval is not login,
PIN, LAN or network-origin approval. File providers are never automatically updated from
a catalogue/feed, and installation does not change the device's update policy.

`Store.classifyFiles(urls)` returns a request ID and reports
`filesClassified(requestId, packages, media, error)` after bounded worker-thread content sniffing.
Special files are rejected before opening; Unix nonblocking open and handle validation also
reject a regular-file-to-FIFO substitution. Neither package decoding nor file reads run on
the GUI thread. `isPackageCandidate(fileUrl)` is a suffix-only `.szo` naming hint, not content
validation or trust. Malformed candidates remain inspection errors, not fallback media.
`Store.installedProviders` exposes only module IDs and safe provenance channel names.

Stremio owns its add-on setup/settings and stream/torrent-file picker. It reads
trusted Stremio add-on catalogues and metadata; HTTP streams play directly,
while torrent choices require a configured external Stremio-compatible streaming
server. Spool does not embed a torrent engine. Connection origins are approved
explicitly, including discovered add-on catalogue redirects, without wildcard
grants. Stremio offers Original downloads only for finite files, not HLS/DASH
playlists or server-converted quality options. Stremio series leave `played` and
`unplayedCount` unset and carry no watched mark.

Downloaded code is interpreted JS and QML in the app's process, not a sandbox. No store forbids
the interpreter itself (Qt runs QML without a JIT on iOS), but store review decides what downloaded
code may add. `-DSPOOL_PROVIDER_SOURCES=` chooses what a build accepts:

| Value | Store catalogues | By link | Installed from disk | For |
| --- | --- | --- | --- | --- |
| `open` (default) | yes | yes | yes | Every release build: GitHub, AUR, webOS, direct APKs |
| `curated` | yes | no | yes | Reviewed catalogues where the target store accepts this model |
| `bundled` | no | no | no | A first store submission, or a store that rejects `curated` |

A bundled build never loads installed packages or their store-origin metadata, schedules no
provider update check, and makes no store/feed requests. Provider update prompts remain empty,
regardless of a saved automatic-update preference. Existing downloaded packages are left on disk
but cannot override the bundled copies; switching back to an open or curated build restores the
usual installed-package selection.

For webOS, `build-ipk.sh` accepts `SPOOL_PROVIDER_SOURCES` and `SPOOL_PROVIDER_OVERRIDES`
as environment variables and passes them to CMake on each app configure. Overrides are a
semicolon-separated list of `id=/absolute/path` pairs. With neither variable set, each configure
explicitly restores `open` and the pinned bundles, even when reusing a build directory previously
configured for local providers. Run `./build-ipk.sh` without a phase argument for the full pipeline.

A curated build also ignores `--provider-store`/`SPOOL_PROVIDER_STORE` and never follows the feed
of a provider an earlier open build added by link. Curation is not an App Store approval guarantee:
downloaded JS/QML still needs review against Apple's downloaded-software rules and the conditions
of guideline 4.7, including native-API exposure. Initial Apple submissions should use bundled
providers, with provider code changes delivered through application updates.

Apple App Store builds additionally set `-DSPOOL_APPLE_APP_STORE=ON`. This forces
`bundled` provider loading and includes only pins whose `appleAppStore` field is
explicitly `true`; missing or false approval excludes a provider. Checkout overrides
are rejected, so a local checkout cannot bypass the reviewed release pin.
The curated catalogue maintains the same required boolean independently of provider
release feeds; pin updates must copy that reviewed value into `providers/lock.json`.
Jellyfin, Emby, Plex and Open Movies are included. Stremio is excluded by default.

## Catalogue continuation and queues

Browse pages retain provider cursors verbatim through the catalogue, hub, browse session
and warm cache. The first request omits `cursor`; subsequent requests return the last opaque
token, independently of the UI row offset. Only `exhausted` ends a listing: short or empty
pages may continue, but each nonterminal page must supply a nonempty, previously unseen
cursor or fail with `invalid_pagination`. Changing account, descriptor, filters or sort resets
the continuation.

Requested-count lists collect enough pages to fill their limit. Episodes and seasons collect
all pages, with a 10,000-row ceiling. Every collector has a 256-page ceiling and reports
`response_limit` if it cannot finish within its bounds; ordinary browse appends stay incremental.
Metadata lookup requests contain at most 50 unique IDs, with at most two requests in flight
per account. Results restore the caller's order and duplicate occurrences, omitting missing IDs.
Server-bound group and remote-play queues reject foreign account IDs with `mixed_source_queue`
before invoking the provider. Media/container IDs, `mediaFileId`, and `coveredItemIds` are account-scoped; playlist entry IDs remain
opaque within their container.

Search merges one title found on several accounts (shared IMDb/TMDb/TVDB IDs, or the same
title and year) into one result that keeps every copy. The details page and the player's
Source menu rank the copies by quality from each copy's `details`; downloads lead, and copies
that probably won't play (over the measured link, a codec this device can't decode, offline,
heavy buffering, or `playable: false`) follow with a reason.

Multi-episode files can be represented in two ways: a single `Episode` item with `episode` and an
inclusive `episodeEnd` (e.g. Jellyfin/Emby `IndexNumber` + `IndexNumberEnd`), or separate `Episode`
items sharing an opaque `mediaFileId` (e.g. Plex items backed by the same `Part.file`, hashed so
server paths never leave the provider). Spool collapses split items sharing `mediaFileId` into one
range entry for listings, playback, queues and downloads, advances past the covered range, and marks
every covered item ID watched when playback completes or is toggled.

Normal episode EOF advances the local queue unpaused. If no queued successor is
available, Spool expands that episode's account-scoped series context and selects
the next playable episode. Explicit Stop or replacement playback cancels pending
lookup and negotiation. Queue edits retain a pending lookup or immediately advance
an explicitly queued successor; a final episode ends the transition without replay.
Group playback remains server-authoritative and can deliberately start paused.

Stream metadata uses a nonnegative file index or `-1` for unindexed analysis and
sidecars; no other negative metadata integer is accepted. Providers normalize
decimal-string frame rates and ratings to finite numbers, and preserve exact
signed-64-bit ticks and byte sizes as decimal strings.

### Item menus and collection editing

Menus request `itemActions` policy only when opened, using the item's owning
account. Its current list replaces manifest actions; packages that intentionally
use only static manifest actions retain their type-filtered list. Closing a menu cancels its
request, and execution checks the current policy again. Disabled actions retain their
reason rather than claiming that server permissions require an app update.

`collectionEditing` exposes **Manage entries** on playlist/collection menus.
The shared editor reads native-order pages of at most 50 entries, retaining duplicate
media as distinct opaque entry IDs. Remove and move controls follow `collectionInfo`;
smart/read-only lists cannot gain controls from another account's capabilities.
Moving down across the loaded boundary first reads the adjacent page, not the whole
container. Both `index` and `afterEntryId` describe the destination after removing the
moving occurrence.

One mutation runs at a time. Success and uncertain errors both refresh the loaded
prefix and permissions; the host never retries an uncertain mutation. Selection stays
on its occurrence, or the nearest surviving row when removed. Refreshes obey the
256-page/10,000-entry bounds and cursor checks, and support loss or account removal
cancels the editor and clears stale entries.

## Artwork ownership

Inherited thumbnails and backdrops retain their opaque `thumbItemId` and
`backdropItemId` beside the image tag. `SourceHub` scopes these IDs to the owning
account, and `ArtworkService` selects that owner rather than the child row.
Jellyfin and Emby populate them from parent-image metadata. Home payload schema
13 discards older ownerless cached rows; no account migration or data wipe is needed.

The QML artwork boundary accepts native items, JavaScript values and materialized
item maps without dropping series/album artwork, thumbnails, backdrops, logos,
banners or their owner IDs. `artwork-integration` renders loopback images through
the real image provider before and after first population, row recreation and
card resizing, and checks the rendered pixels as well as inherited ownership.

## Screens

Generic provider forms live in the app's precompiled `Spool` module:
`ServerLogin`, `ServerIdentityRow`, `ProviderLinkScreen`, `ProviderCodePanel`,
`ProviderActionPicker` and `ProviderRemoteControls`.
Provider QML supplies protocol operation names, labels, capabilities and genuinely
service-specific flows (such as Connect membership selection and Home activation),
not duplicate form, list, navigation or PIN layouts. Providers using these forms
require the matching Spool build; there is no duplicate runtime-QML fallback.
`ServerLogin` keeps discovery, origin approval and asynchronous sign-in generations
separate; cancellation invalidates pending password/code results. Its selected
server name and address stay together above the account fields.
A failed password attempt keeps the masked field available for correction until
the viewer leaves the step. Selecting a passwordless profile signs in directly.
Code polling pauses in the background and backs off on transport failures.
A provider supplying a link should use the address where a viewer enters the code.
On TVs the shared panel encodes that address as a QR code and keeps it in plain
text too. A service with no web entry point can give instructions alone.


Every packaged `*.qml` file from the registry's selected packages (including installed overrides)
is queued for compilation on the window's own `QQmlEngine`. Warmup starts 2.5 seconds after the
first rendered frame, then schedules package enumeration and one asynchronous `QQmlComponent`
load at a time through low-priority events, with 100 ms gaps. Normal-priority foreground events
run before each queued job; Qt owns the asynchronous type-loader work. No engine or component
is moved across threads.

The cache retains compiled components, never instances: warming does not evaluate screen
bindings, run `Component.onCompleted`, start timers or authenticate. This includes every declared
UI role and nested helpers loaded dynamically, not just `manifest.ui` entries. Enumeration stays
inside selected local/resource package roots without following symlinks; validated packages
contain at most 512 files. Registry changes enqueue new packages and evict obsolete versions.
Remote URLs are not warmed, and a malformed component does not stop the remaining queue.

This is best-effort latency reduction, not a guarantee that opening a screen never compiles:
viewers may open it before warmup, and URLs outside the selected packages may still be cold.
Compilation completion still requires engine-thread work; low-priority scheduling
does not impose a real-time frame budget on Qt's compiler. Aggressive memory pressure and
shutdown cancel pending warmup and release retained components; pressure does not restart it.

Provider update prompts and toast feedback use the shared body typography and
viewport/user scale. Long feedback wraps inside content-sized panels instead
of inheriting Qt's unscaled default text size or clipping inside a fixed-height toast.

## Connection speed

Providers with a download-test endpoint declare and offer `speedTest` in
`capabilities` and implement `speedTest(args, host)` with `host.speedTest({url, headers})`.
The URL contains `{bytes}` and `{nonce}` placeholders; endpoint paths and authentication
stay inside the provider package. The native worker applies the account's
origin allowlist and TLS trust policy, never follows redirects, and drains
bounded buffers instead of decoding test data into JavaScript strings.

Jellyfin and Emby supply their authenticated `/Playback/BitrateTest` endpoints.
Plex instead selects an accessible media part of at least 4 MiB and requests
`host.speedTest({url, headers, range: true})`; the native worker sends bounded
byte ranges and requires HTTP 206 with an exact `Content-Range`. No stream is
played or transcoded, and a missing eligible file leaves speed unavailable.
Range mode also supports future fixed-origin file services without requiring
an artificial download endpoint. It never falls back to downloading a whole
file when a server ignores Range.

What is known of the line to a server is kept in one place, `LinkEstimate`, per
media origin and network medium, as two facts. *At least*: the best rate anything
brought, whether a test, a film or a download. It is never a reason to convert a
film, because a transfer is slowed by many things that are not the line. *About*:
a rate measured while the line was the limit, by a test whose rate stopped rising
or by a film that waited for data. Only this holds a film back, to three quarters
of it. Anything that arrives more than a quarter faster refutes it at once (a
film's rate is what four seconds brought); both facts are gone after a day or on
another medium. A waiting film counts only if it is the file itself (not
converted or repacked by the server, not live), if nothing of Spool's downloads
beside it, and if what arrived was steady for four seconds (a server that was
silent and then sends again is no slow line). Nothing counts that arrived in
the twenty seconds after the film or a jump started to load: it begins to play
with little in its buffer, over connections that are still coming up.
A film that keeps stopping goes under the ceiling, or with none under three
quarters of *at least* (the best of the last day there, so it only helps when
that is small); with neither, under half the film. Three stops lower a film only
when its first twenty seconds are over, for the same reason.

`SourceHub` tests enabled accounts one at a time, when no film plays, nothing
downloads and no lists or pictures have loaded for five seconds. Any of these
cancels a running test, and nothing of it is kept. Until there is a quiet moment
Settings says that the line is not measured yet, and films play as they are.
**Measure again** does not wait for a quiet moment. Spool measures by itself only
when the answer could change what a film gets: no number at all, or a number
below what a film from that server asked for. By itself it starts a test of one
server on one kind of network once an hour at most, whatever became of the last
one: finished, cancelled or failed. A change of network starts none; the other
kind of network has numbers of its own and asks when it has none. A test's
result belongs to the address it measured, which is the account's from then on.
An account set up again at another address has no number until a film or a
test comes from there.
Failure leaves playback usable and keeps what was known.

Native optimized playback installs its per-playback transport facts before loading
the media. Only a successful asynchronous configuration acknowledgement for the
current core, play request and epoch releases that load; stop/replacement discards
pending loads. Policy rejection reports a playback error rather than starting
with another session's facts. Trickplay and artwork HTTP activity jointly mark
capacity windows as contaminated; either source remaining active keeps that flag
set. Memory-cache artwork hits and local-file decoding do not set it.

The test is one download over four HTTP/1.1 connections, one request each where
the server serves ranges, watched in half-second steps from the first byte, so
that connecting and the server's thinking are no part of the rate. When the
rate has not risen for three seconds and held steady in them, two more
connections join. If the rate then stays as it was, and the path is short
enough for the two to have brought a tenth more in the time had there been
room, the rate is the line's. How short is reckoned from the shortest time
a request waited for its answer to begin (one round trip and the server's
thinking, whether the connection was new, open already or encrypted) and from
the slowest a connection grows, a packet every other round trip: an answer
within 30 ms covers any line a film needs, within 60 ms lines up to
100 Mbit/s, within 150 ms up to about 15, within 280 ms up to about 4. A
request that follows the handshake of an encrypted connection waits up to a
round trip longer than that, so over https the first connection asks for one
byte before its share, and its second request goes over a connection that is
open. If the rate rises, if the path is longer, or if the test ends sooner
(200 Mbit/s reached, 256 MiB fetched, 20 seconds over), it says only what
arrived. A flat rate proves nothing on a long path: connections that lost
packets early lie flat for many seconds far below what the line carries, and
one that joins takes as long to come up. So a test over a long path to a fast
line says "at least", as does one of a server that takes long to answer, and a
film that really waits for data there says so itself.
Providers receive the ceiling as `measuredBitrate`. The test teaches the player
nothing about its number of connections: it keeps what it learned of its own
requests while films played, and gets that back before the next film.
The player reselects within **Maximum concurrent requests** (default 32), using
the current file's bitrate. Forced counts bypass adaptation; disabling
**Optimized streaming** uses stock mpv networking. Explicit quality choices
still override the measurement.

During playback, upward trials require a measured throughput gain, not merely
meeting demand; downward trials can recover from negative scaling even when
demand is unattainable. **Log streaming performance** optionally logs numeric
input/wire/capacity rates, buffers, CPU and waits once per second. Wire rates
include cache backpressure; capacity samples exclude it. Curl CPU is measured
worker CPU time, not elapsed network time. `ring-wait-seconds` sums producer
backpressure across streams; `consumer-wait-seconds` sums completed empty-ring
waits. These counters and actual throughput are available through spoolet.

The player's Quality → Auto detail shows the active account's speed.
Settings → Streaming → Connection speed shows each enabled account and offers
“Measure again”. Tests wait during playback and on metered connections. Providers without the
capability do not acquire a speed-test control or a measured ceiling.

Quality ceilings remain provider-neutral: explicit player bitrate, then
server-proven unlimited LAN, then the settings preference, then measured
throughput and a documented fallback. Height limits are independent. Providers
translate those ceilings into server negotiation or variant selection; remux
preferences never authorize serving an original above the ceiling. See
[`sdk/README.md`](../sdk/README.md#quality-policy) for Plex's unit conversion and
the source-selection policy for future Stremio-style providers. A catalogue
host speed test cannot stand in for an unrelated CDN or torrent route.

## Settings synchronization

Sync defaults on and selects the first eligible active account in persistent
connection order, waiting for earlier starting accounts. The chosen account is
independent of playback and is never replaced automatically on failure,
disablement, locking or removal. A source change requires confirmation because
it discards unsent intent and starts a fresh remote-first bootstrap.

Writable native audio/subtitle preferences take precedence. Other eligible
settings use the provider's optional Spool-specific document storage, never both
channels for one key. Plex has no such writer/store. Interface scale, credentials,
trust, device identity, paths, playback sessions, caches and sync controls never
leave the device. Portable settings default on; device-specific scalar settings
require per-account opt-in. System subtitle fonts require opt-in in both directions.

The Spool document uses decimal logical counters and random per-edit nonces,
not clocks or device identifiers. Retained per-key maxima repair replacement-store
races when clients reconnect, including edits overwritten after acknowledgment.
Providers declare a document budget with `dataInfo.maxDocuments` (default 1,
host bound 64); each document stays within `maxBytes`. DisplayPreferences provides eventual convergence, not atomic distributed writes
or a durability guarantee for a permanently disconnected client. Real CAS stores
use their revisions; unsupported conditions are never simulated.

Local values and intent commit transactionally. Edits during bootstrap remain
provisional until a remote read establishes the counter baseline. Excluding a
setting or pausing sync preserves local edits and the last observed account
stamp (the last value for native preferences). When you turn sync back on or
stop excluding a setting, a change on one side applies automatically. Spool
asks which value to keep if both sides changed and now differ, or if a local
edit conflicts with an account value this device has never seen. You can
answer for one setting or all remaining settings. Deferring the choice leaves
both copies untouched and other settings continue syncing. Rejoining the
audio library uses the account, device or merge choice when the libraries differ. Offline intent
remains durable. Malformed or future documents stop writes and preserve cloud
data. Locale/latency retain their canonical stores and recover only unfinished
application journals, never old replicas merely because local values differ.

Changes debounce for 500 ms; one cycle runs at a time. Foreground refresh is
bounded to once per minute, failures have a 30-second automatic retry floor, and
suspended/off/locked sources do not poll. Editing rows defer remote applications;
active playback defers the four track defaults until idle or the next explicit
new-item handoff. Existing session and remembered-series selections remain prior.

Settings presents one **Settings sync** entry in Accounts rather than repeating
connection badges beside each preference. Its dedicated page shows the selected
account, one overall status, and an appropriate sign-in, profile switch, account
selection or retry action. Switching profiles explicitly warns that it changes
who is watching on that server; account changes retain the existing confirmation.
The account picker includes inactive capable accounts using their manifest
declarations, with a state label, without pretending retry can reconnect them.

The **Recommended** preset includes portable preferences. Streaming limits, like
other device-specific settings, require opt-in. **What syncs** discloses category
toggles only on request; category updates invalidate and persist once, retaining
per-account consent. **Use recommended settings** clears that account's overrides
and follows the same rules when settings resume syncing. Hidden/playback
preferences are included by category without duplicate value editors.

Normal settings and subtitle appearance retain one vertical navigation stop per
value. Horizontal keys edit values rather than entering a sync badge. OK/Back
enter/leave slider or text editing; edit locks still defer remote applications.
The sync page's recovery buttons support D-pad traversal into and out of its
settings list. Buttons and setting/toggle rows expose accessible names, state
and activation. Host login uses one primary action with local feedback and
secondary alternatives. Account/provider removal requires a Cancel-first
confirmation; destructive provider action pickers also start on Cancel.


## Outbound playback devices

`remoteTargets` is independent of inbound `remoteControl` and the local
“Allow remote control” preference. The chooser lists This device first and
loads enabled accounts progressively. Selecting a peer never starts or transfers
media. Transfer is explicit; failed remote starts leave the local queue intact.
Incoming commands, Watch together, automatic local advancement and CLI
`--play` stay local.

Only the selected peer is polled: one second while controls are visible, three
seconds while attached but hidden, never while suspended. Queue pages are read
on demand/revision changes, or at most every five seconds for an open unversioned
queue. Optimistic commands reject older snapshots. Target IDs are account-scoped;
entry IDs remain opaque, and mixed-account remote play is rejected before dispatch.

Jellyfin/Emby queue editing replaces the target queue and therefore restarts
playback while preserving the current occurrence/position and paused state where
possible. Plex uses verified Companion identity, exact-origin consent and PMS
entry IDs. Peer playback receives only a transient delegation token, never
account/Home/PMS credentials. Missing play support leaves available transport
controls intact. Ambiguous duplicate selection is not advertised on key-only peers.
Advanced navigation/text commands remain provider-owned operations; their thin
picker adapters configure the shared, precompiled `ProviderRemoteControls` surface.

Library pictures of a source with `artworkHeaders` use account-scoped
`spool-artwork://account-<prefix>/image/<request>` resources. The request says which
picture (item, slot, tag and size), never an address, so QML cannot send the headers
anywhere the source's template does not lead. `SourceHub` adds them natively, and QML
never holds them. Only the artwork service loads such a resource: give an `Image` its
address through `Artwork.source()`. A `DiskCachePartition` per fingerprint of
those headers keeps such pictures in the shared artwork cache, apart from everyone
else's at the same address.

Protected playback previews use account-scoped `spool-artwork://` resources,
resolved privately by `SourceHub`. `TrickplayService` loads local and remote
sprite sheets or whole BIF sequences on a dedicated worker. Sheets fitting
the 50,000,000-byte decoded RGB32 budget expose stable sheet `image://` URLs
and per-thumbnail crop offsets; larger JPEGs and BIF use single-frame URLs.
Local descriptors use the owning account's playback headers; remote descriptors
may supply their account/device `headers`.
Remote previews do not require starting local playback. Requests stay on the
approved origin, reject foreign-origin redirects, disable cookies and bypass
Qt's URL-only disk cache. Encoded and decoded texture caches are bounded and
session-isolated; removed accounts cannot resolve old resources, even from memory.
Directional prefetch is limited to one neighbouring sheet or two BIF frames
and yields to foreground requests. Both preview surfaces consume the latest
selection once per rendered frame and clip resident sheets to the selected tile.

Raw JPEG decoding links the codec selected by the Qt toolchain. Official SDKs
using Qt's bundled libjpeg expose its C API at `QtJpeg/jpeglib.h`, through
`Qt6::BundledLibjpeg` and `Qt6::JpegPrivate`; system-codec builds use `jpeglib.h`
and `JPEG::JPEG`. Keep the headers paired with their selected library—do not
copy unrelated JPEG headers or disable planar decoding for a platform.

These adapters do not implement Plex watch-together or native SpoolLink peer
enhancements. Protocol/loopback verification does not imply live-device support
for an unadvertised backend command.

## Testing

- `spool-tests --child <selector>` drives native provider contracts for package
  format, registry, hub, store (against a local HTTP server) and the fixtures in
  `tests/providers/fixtures/`. `spool-e2e-tests` owns GUI/provider-screen contracts.
  Run the common supervisor with
  `python3 tools/run-tests.py --build-dir <dir> --workers N`; all traditional
  selectors settle before the GUI e2e phase begins.
- `bundled-jellyfin` runs a small contract against the pinned package in this Qt; each provider
  repository carries its full `tests/contract.mjs`.
- `live-jellyfin` and `live-emby` run sign-in to playback against a real server when
  `SPOOL_LIVE_JELLYFIN` or `SPOOL_LIVE_EMBY`, `SPOOL_LIVE_USER` and `SPOOL_LIVE_PASSWORD`
  are set; otherwise they skip. `live-jellyfin-settings-sync` and `live-emby-settings-sync`
  check Settings Sync the same way.

The top-right playback-device menu consumes `remoteTargets` data and can
mount provider QML for advanced controls in place. `ProviderSurface.embedded`
omits shell page chrome for those sections; `overlay` retains the underlying page
and adds a modal scrim for playback choices and item actions. Successful login
waits for account activation before revealing the library, avoiding a return to
the provider chooser between authentication and activation.
