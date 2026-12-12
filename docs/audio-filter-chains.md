# Audio filter chains

## Output stacks

Open **Playback → Audio filters** and choose an output. Every output follows the
default stack until you edit it or use the quick Night mode control on that
output. The first change copies the default order and flags into an independent stack. An empty stack or a stack with every chain
disabled plays without the Spool graph. **Use default stack for this output**
discards the override.

The library holds chain definitions. Add a chain to a stack from the library,
then enable, disable, move, or remove it on that output. A chain edit affects
every stack that uses it. The editor accepts lavfi step text and has remote
controls for moving steps. Select a chain or step with the D-pad, then use
the on-screen move controls. The player panel shows the active order and the
quick Night mode control selects the first night preset in the stack, with
Standard available as a fallback.

An output assignment uses mpv’s device name with its description for display.
When mpv uses the system default, Linux follows the PulseAudio default sink.
PulseAudio and PipeWire aliases with the same sink name share one stored key,
including while mpv is idle. Old PipeWire-only overrides are migrated; when
both aliases already have an override, the PulseAudio entry wins. macOS and
Windows use the current CoreAudio or WASAPI default. Apple mobile uses the
AVAudioSession port type and UID, and pauses when the active output is removed.
Android uses the media output type and product
name on API 33 and newer when the system reports one route. webOS uses the
route reported by LS2. Unidentified outputs follow the default stack.
Spool swaps a single labeled mpv filter when the effective graph changes.
The graph stays out of codec passthrough and the app keeps the saved stack.

## Presets

| Preset | Processing |
| --- | --- |
| Light | Gentle, slow RMS compression with low CPU cost. |
| Standard | Independent bass and mid/treble compression at moderate cost. |
| Strong | Rumble cut, a centre-channel presence lift where FC exists, stronger two-band compression at moderate cost. |
| Maximum | Rumble cut, stronger centre-channel presence, four-band compression with slow bass release at the highest cost. Not recommended on webOS. |
| Living-room speaker EQ | Rumble cut and room correction from the original Night mode. |
| G2 speakers | Optional G2 3 speaker equalization with approximations to its bass enhancer, exciter and limiter. |

For Sacha’s G2 speakers, customize that output and place one Night mode chain
before **G2 speakers**. G2 contributes its limiter in the finalizer section,
after the EQ. The built-in G2 chain starts outside every stack.

Composition runs the main chains in stack order, then their finalizers in
the same order. Each nonempty graph runs in floating point and ends in a
lookahead limiter with headroom. The limiter catches transients from compressor
makeup gain and accumulated boosts. An active stack converts to mpv’s
negotiated speaker layout after chain finalizers and before the safety
limiter. webOS uses its fixed stereo layout. With an empty stack, mpv
handles any downmix using its normal settings.
Existing definitions with `speechnorm`
retain their edit and share text. Playback substitutes a continuous compressor
that passes audio after silent or muted intervals. Light follows slower
changes in average level. Standard, Strong and Maximum compress separate
bands. Each preset uses fixed makeup gain before the limiter to lift quiet
dialogue without adding a fast broadband gain stage.

## Import and validation

Import an EasyEffects **output** JSON file in the chain library. The preview
lists approximations and skipped plugins or settings. The importer maps
APO (DR) IIR bell, shelf, and pass bands to corresponding lavfi biquads, and
routes split EQ bands to FL and FR independently. For supported band types
with other modes or slopes, preview explains the IIR approximation. The bass
enhancer becomes a low shelf and optional high-pass. The exciter uses aexciter.
The limiter becomes a linked alimiter finalizer with the closest threshold
and timing. Unsupported plug-ins are listed by name. Nonlinear plugin transfer,
oversampling, automatic release, and advanced sidechain behaviour can differ
from EasyEffects.

The initial G2 source is `G2 3.json`, the file with the requested preset name and
bass enhancer, equalizer, exciter and limiter sequence. Its EQ is verified
independently of the nonlinear effects. The test checks both channels at every
band centre, including a fixture with deliberately different left and right EQ.
It also renders stereo, 5.1 and 7.1 test signals through each bundled chain,
checks 4× true peak, including 5.1 and 7.1 folded to stereo, and reports
loudness range, latency and processing time. The tests compare bypass output
sample for sample with the original downmix, and verify that each Night preset
lifts quiet dialogue and maintains dialogue-band integrated loudness. Night
presets must also keep gain modulation at or below 1 dB on a steady 1 kHz
pad over a repeating 60 Hz kick.

The validator bounds numeric options, step count, gain and total store size
for edits, sync, shares and EasyEffects files. It permits one quoted
`mcompand` option with ordered crossover frequencies and bounded attenuating
curves. Other steps keep the existing plain option grammar. File-backed
filters, external plugins, labels and arbitrary graph expressions are rejected.

## Storage and portability

The format-2 store saves library definitions, default stack, and output
assignments in one atomic local setting. Format 1 profiles keep their chain
order and enabled flags in the default stack. Migration of the bundled legacy
Night mode separates room EQ from dynamics. The original standalone Night mode
switch also migrates into the default stack. Stock Night mode processing is
updated on load; customized processing stays as saved.

Settings Sync carries the library when the audio filter setting is enabled for
sync and the account's `settingsStorage` keeps at least two documents
(`dataInfo.maxDocuments`). Jellyfin and Emby declare it; Plex, Stremio, Open
Movies and Local do not, and an account that keeps one document leaves the
library on the device. Chains and the default stack travel in one library
document as separately stamped entries, so edits to different chains on two
devices both survive and the newest edit to the same chain wins. A deleted
chain leaves a stamped tombstone (the newest 256 are kept) so a device that
still has it cannot bring it back. A chain this device rejects, such as one
using a filter it does not allow, is never applied and never deleted for others.

The first time a device with saved chains meets an account whose chains differ,
Settings Sync asks: use the account's chains, replace them with this device's,
or merge both (the account's version wins where both have a chain).

Output stacks stay on the device unless **Keep this device's output stacks in
the account** is on. That stores them in a document of their own under an
account-salted device key, so a reinstall recovers them after the same consent
and other devices never apply them. Turning it off, or turning off audio filter
sync, deletes that document when reachable.

The sync controller reads and writes opaque versioned JSON documents through
`SettingsStorage`. The provider implementation translates those operations
into the four capability-gated SDK calls and preserves revision semantics.
A future encrypted service can carry the same stamped document through another
implementation and encrypt it on the client. ProviderRegistry already
serializes account metadata separately from configuration, which it loads
through CredentialStore before handing it to the provider runtime. A future
account sync path can serialize those records and credential values into the
encrypted document without changing provider packages. It needs to supply
credentials through the same boundary and define cross-device identity and
consent rules. The existing provider-backed sync reserves account and credential
keys for separate handling.

## Sharing and catalog

Share individual definitions as a `.spoolfilter` file, a URL-safe `spool-af1-`
code, or a `spool://audio-filter/<code>` link. Imported chains get a new library ID
and can be added to any output after preview. Local stars, output assignments
and account information are excluded from exports.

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
**Try it now** plays a catalog chain after the current output's stack until
the preview closes, for a quick A/B. Nothing is saved or synced.

**Share to the Spool catalog** asks what the chain is for and checks it
locally: a description, a name that makes a slug, Spool's validator, and a
name or slug already in the catalog. It shows the exact file and a privacy
note, and asks for CC0 consent before showing anything that leaves the device.
The file travels in the `#c=` fragment of the catalog's submit page, which
opens GitHub's new-file form. Desktop opens the browser; TVs and phones show a
QR code. Real chains give links under 600 characters; above 4,000 the page
asks the user to paste the file, because a signed-out visitor's prefilled form
does not survive GitHub's login redirect beyond about 4.5 KB.
