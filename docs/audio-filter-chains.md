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

Night mode starts with the existing pans, dialogue enhancement and compressor.
Its finalizer contains speech normalization and the limiter. Living-room
speaker EQ contains the high-pass, seven bands and treble filter. The order
Night mode, then speaker EQ reconstructs the previous graph byte for byte.
New profiles start with both disabled and Night mode starred. A stored true
`settings/nightMode` seeds both enabled when no profile has been saved.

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
Bound profile bytes, metadata, steps per filter and total active steps. Apply
the same checks to edits, persisted profiles, sync, and every sharing format.

## Storage and reinstall

Store the profile as a single SettingsSchema value so an interrupted write
cannot separate definitions, flags and order. Settings Sync already supports
validated portable values in account-owned `settingsStorage`. A complete
profile is the conflict-resolution unit. Existing offline edits and account
selection follow the Settings Sync controller's normal rules.

Use an account-owned device snapshot for reinstall recovery with a hashed
device identifier as its lookup key. A fresh install reads the snapshot and
the shared profile and applies the newer stamped entry. Recovery requires
reconnecting the same storage-capable account. Account credentials continue
through the existing credential store.

Use LGUDID through Luna on webOS, `ANDROID_ID` on Android, a private Keychain
UUID on iOS and tvOS, and `QSysInfo::machineUniqueId` on desktop. Salt and hash
the identifier in the platform boundary before returning it. Keep it out of
logs and exports. When the platform supplies no identifier, local settings
and ordinary account sync still work.
webOS requires consent before accessing LGUDID. Enable device recovery in
Playback settings on a fresh TV installation to allow the Luna lookup.

## Sharing and catalog

Share one filter's definition and metadata in a versioned `.spoolfilter` JSON
file or a URL-safe `spool-af1-` code. The import field accepts both the code
and `spool://audio-filter/<code>` links pasted into Spool. Imports receive a
new local UUID and start disabled for review. TVs use codes and links.
Local stars, enabled flags, account data and device identity stay in the profile.

`FilterCatalog` exposes trusted client operations over untrusted definitions.
The first implementation reads a bounded HTTPS index with a `format` of 1
and a `filters` array containing filter definitions. Settings accepts a
catalog URL until Spool has an official catalog host. Publishing can
start with a reviewed PR to a catalog served with the Spool website. Gists
could support user-managed entries. A service could support submissions and
moderation directly in the app. This change provisions no external service.

## UI and decisions

Settings exposes a remote- and keyboard-friendly list with explicit move
controls, enable, star, edit, import and export. The editor keeps invalid input
visible with an error. The player audio panel shows the enabled order and
retains the quick Night mode action. Passthrough displays a bypass state.

Open decisions for Sacha include the catalog host and publication workflow,
who reviews submissions and handles abuse, and which existing account
backends should advertise storage and recover profiles after reinstall.
