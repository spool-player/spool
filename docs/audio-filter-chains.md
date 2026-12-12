# Audio filter chains

## Profile and composition

An audio filter has a UUID, name, description, author, version, tags, a main
libavfilter chain and an optional finalizer chain. In a profile it also has an
enabled flag and a star. The profile's array is its playback and display order.

```json
{"format":1,"filters":[{"id":"388fab17-3659-4fbe-8cdb-32fa5ecd1ef5",
  "name":"Quiet room","description":"","author":"","version":"1","tags":["speech"],
  "chain":"acompressor=threshold=0.1:ratio=2.5","finalizer":"alimiter=limit=0.95",
  "enabled":true,"starred":false}]}
```

Compose enabled main chains in profile order, then enabled finalizers in the
same order. A single labeled mpv filter carries the result. Replacing the label
preserves unrelated mpv filters. Configured audio passthrough bypasses the
whole profile and keeps the saved selections available when PCM resumes.

Night mode contains the full legacy graph, including the room EQ. Its
finalizer contains speech normalization and the limiter. Living-room speaker
EQ contains the high-pass, seven EQ bands and treble for standalone use.
New profiles start with both disabled and Night mode starred. A stored true
`settings/nightMode` enables just Night mode when no profile has been saved,
so the quick action still switches between the full legacy graph and bypass.

## Input validation

Use a limited audio filter grammar. Each step names a supported filter and
supplies only its supported options. Numeric values and enums are checked
per option. The pan grammar accepts known layouts and channel expressions
with bounded coefficients. A comma can only start another validated step.
Graph separators, pad labels, quotes and escapes are rejected before the
chain reaches mpv. Sources, file-backed options, command filters, plugins and
metadata-producing filters are outside the grammar.

The initial allowlist covers `pan`, `dialoguenhance`, `acompressor`, `highpass`,
`lowpass`, `equalizer`, `bass`, `treble`, `speechnorm`, `alimiter` and `volume`.
Both individual definitions and the active graph allow at most 32 total
steps, including finalizers, and four speech normalization or dialogue
enhancement steps combined. Static boosts are limited to 30 dB without
credit for attenuation. Slope width is limited to 1. Octave widths can
produce non-finite coefficients near Nyquist and are excluded. Apply the
same checks to edits, persisted profiles, sync, and every sharing format.

## Storage and reinstall

Store the profile as a single SettingsSchema value so an interrupted write
cannot separate definitions, flags and order. Settings Sync already supports
validated portable values in account-owned `settingsStorage`. A complete
profile is the conflict-resolution unit. Existing offline edits and account
selection follow the Settings Sync controller's normal rules.

Device recovery is off until the user enables it for the selected account in
Settings Sync. The shared account document stores a random 128-bit salt.
The provider and account identities further scope the hash of the device
identifier. After reinstall, reconnect and opt in again. Spool reads the salt
from the account document before reading the snapshot and applies the newer
stamped profile. Turning off recovery or audio filter sync requests deletion
of that device's snapshot from the account.

Use LGUDID through Luna on webOS, `ANDROID_ID` on Android, a private Keychain
UUID on iOS and tvOS, and `QSysInfo::machineUniqueId` on desktop. Salt and hash
the identifier in the platform boundary before returning it. Keep it out of
logs and exports. When the platform supplies no identifier, local settings
and ordinary account sync still work.

## Sharing and catalog

Share one filter's definition and metadata in a versioned `.spoolfilter` JSON
file or a URL-safe `spool-af1-` code. The import field accepts both the code
and `spool://audio-filter/<code>` links pasted into Spool. Imports receive a
new local UUID and start disabled. Spool shows the chain and finalizer before
import and before enabling a filter. TVs use codes, links and account sync.
Local stars, enabled flags, account data and device identity stay in the profile.

The public catalog is [spool-player/spool-audio-chains](https://github.com/spool-player/spool-audio-chains):
one CC0 file per chain, reviewed as pull requests and served as `index.json`
from GitHub Pages. The catalog's CI checks each file with `spool-chain-check`,
which `tools/chain-check` builds from this repository's `AudioChainFile` and
`AudioFilters` sources, so it accepts exactly what Spool accepts.
**Browse the Spool catalog** caches the index for six hours and revalidates it
with its ETag; offline, it shows the cached copy. Every entry is validated
again and must match its published SHA-256, or it is skipped. A catalog chain
gets a library id derived from its slug, so adding it again replaces it, and
the list marks chains already in the library or whose local copy differs.

**Share to the Spool catalog** asks what the chain is for and checks it
locally: a description, a name that makes a slug, Spool's validator, and a
name or slug already in the catalog. It shows the exact file and a privacy
note, and asks for CC0 consent before showing anything that leaves the device.
The file travels in the `#c=` fragment of the catalog's submit page, which
opens GitHub's new-file form. Desktop opens the browser; TVs and phones show a
QR code. Real chains give links under 600 characters; above 4,000 the page
asks the user to paste the file, because a signed-out visitor's prefilled form
does not survive GitHub's login redirect beyond about 4.5 KB.

## UI and decisions

Settings exposes a remote- and keyboard-friendly list with explicit move
controls, enable, star, edit, import and export. The editor keeps invalid input
visible with an error. The player audio panel shows the enabled order and
retains the quick Night mode action. Passthrough displays a bypass state.

Open decisions for Sacha include the catalog host and publication workflow,
who reviews submissions and handles abuse, and which existing account
backends should advertise storage and recover profiles after reinstall.
