# AGENTS.md

## Project

- Spool is a media player for webOS, Android, Apple TV, iPhone, iPad, Mac, Windows and Linux.
- Prefer a smaller, faster, easier-to-extend codebase over compatibility scaffolding or speculative abstractions.
- The app is prerelease software: bump/reset caches on schema changes instead of adding migrations or fallback readers.
- `mpv/` is a submodule. Commit mpv changes inside `mpv/`, then commit its pointer here.
- Make small conventional commits as coherent work finishes. Never push unless the user explicitly asks.
- After any push or tag, watch the Actions runs it triggers and report the first
  failure the moment it appears. A release is not delivered because it was
  tagged; it is delivered when its runs are green.
- Watch **jobs, not runs**. `gh run watch` and `gh run view --exit-status` only
  return once every job has finished, so a matrix whose Windows leg failed in
  two minutes stays silent until the slowest leg finishes an hour later. Poll
  the job list and break on the first failed job:

  ```sh
  until gh run view "$id" --json jobs \
      --jq '.jobs[] | select(.conclusion == "failure") | .name' | grep -q .; do
    gh run view "$id" --json status --jq .status | grep -q completed && break
    sleep 60
  done
  gh run view "$id" --log-failed
  ```

  Run that in the background per run id, and read `--log-failed` for the failing
  job alone rather than downloading the whole log.

## Module Seam

The app knows no media backend. Every source is a provider package (JS logic
and QML screens) run by `src/provider/`; `docs/providers.md` describes the
pieces and `sdk/` is the current format-3 provider contract. Jellyfin, Emby, Plex and
Stremio live in their `spool-player/spool-*` repositories; Open Movies lives in
`spool-player/spool-provider-example`. All five are bundled from digest-pinned
archives in `providers/lock.json`. Providers and host are released separately, so
either may be the newer one: keep format 3 to `sdk/README.md`, "Compatibility"
(what a provider can do without goes in `optionalCapabilities`; a removal or a
changed meaning is `format: 4`). Do not add aliases, version negotiation or other
compatibility shims for older provider/host builds.

- Core is everything under `src/` except `src/providers/` (native providers;
  only `LocalProvider` today) and `src/main.cpp`, the composition root. Core
  never includes `src/providers/`; `tools/check-module-seam.sh` is the
  `module-seam` ctest.
- The app sees one `Provider`, `SourceHub`, which routes to every enabled
  account. IDs leaving it are scoped (`<8 hex>:<id>`) and stay opaque to
  routes, caches and QML. Pages reach media through `Catalog`,
  `SearchSource`, `UserItemStateSink`, `ArtworkSource`, `PlaybackSource` and
  `StreamQualityControl`, never a provider type.
- Shared QML gates optional controls on the `ProviderCapabilities` singleton
  (search, userItemState, playbackReporting, segments, groupPlayback,
  remoteControl, streamQuality, trickplay, speedTest, liveTv). It reports what
  the enabled accounts can do between them. Provider-specific UI is the
  provider's own QML, mounted by `shell/ProviderSurface` with a `ProviderUiContext`.
  Item-menu entries come from the manifest's `actions`.
- Group playback and remote control are generic (`GroupPlaybackController`,
  `AppControllerRemote.cpp`); providers translate their protocol into
  `group` and `remote` events. Do not touch `src/player` or
  `qml/pages/Player*` for provider work beyond renames.
- `qml/primitives` and `qml/theme` reach exactly two singletons, `Art.url` and
  `Settings.uiScalePercent`. Keep it that way; page- and shell-level QML is
  where backend-shaped data belongs.
- Keep backend branding out of shared code. Settings copy, theme colour names
  and network user agents should read as the product, not as Jellyfin.

## Saved State

- A new store of something the user would miss carries a version. A version this
  build does not know is left alone and not written for the session, and the
  viewer is told once: another build of Spool may have written it. A store that
  cannot be read is set aside, never overwritten. A JSON file gets all of this
  from `src/common/StateFile.h`, opened again before each write. The play queue
  is a deliberate exception.
- What windows share is locked with `src/common/FileLock.h`, never a `QLockFile`:
  that leaves a file behind which can lock a sole window out for good. Where a
  folder cannot lock, Spool saves all the same.
- A format change adds a sample to `tests/fixtures/state/` and keeps loading the
  old ones (`tests/app/StateFilesTest.cpp`). Never edit a sample. Samples hold
  invented IDs and hosts only.
- A setting whose sync policy lets it leave the device never holds a local
  account ID or a scoped item ID: they mean nothing on another device. Module
  IDs and a provider's own account keys are fine.

## Pinned Versions and Generated Assets

- `tools/manifests/toolchain.json` sets the Qt and FFmpeg versions for every
  platform. Nothing else may name one; `tools/toolchain-versions.sh --check`
  is what CI runs to keep the Qt module manifests honest.
- Qt source manifests use the official-listed FAU archive mirror rather than a
  geo-selected redirect. Mirror changes must preserve version/module SHA-256 pins;
  verify the full archive digest before changing a source URL.
- webOS GCC coroutine calls use named argument maps before `co_await`; nesting
  a member expression inside a temporary argument aggregate triggered a compiler
  internal error. Keep the wire arguments unchanged when restructuring such calls.
- The launch screen carries the version, so it is rendered per build by
  `tools/generate-splash.sh` from `tools/manifests/splash.json` and is not
  committed. Configuring the app is enough to get it on every platform.

## Local Development

- Launch the native release app with `nix run`. Clean Git revisions substitute the immutable package from Cachix; dirty tracked changes use the incremental checkout build.
- Launch the already-built native release app without rebuilding with `nix run .#run`. It fails with a build-command hint when the binary is missing.
- Build without launching with `nix run .#build`.
- Run the test suite the way CI does with `nix run .#tests` (release build, then `python tools/run-tests.py --build-dir <dir> --workers N`: traditional selectors finish before real GUI e2e; failures aggregate without GPU exclusions).
- Leave interactive UI testing to the user. Do not drive their desktop with xdotool/xdgtool or similar input automation, or launch visible smoke tests unless explicitly requested. Use builds and isolated/offscreen checks for verification.
- Use `nix develop .#native -c ...` for targeted development commands (e.g. `cmake --preset linux-dev`, then `cmake --build build/linux-dev/app --target spool`).
- The image-diagnostics equivalents remain `nix run .#image-debug-build` followed by `nix run .#image-debug`.
- Batch coherent edits, then run one build and one `qmlformat`/`clang-format` invocation over all touched files; don't build or format file-by-file.

### Shared build cache

- Prerequisites come from one content-addressed store for every worktree,
  `${SPOOL_PREREQ_CACHE:-~/.cache/spool/prereqs}/<platform>/<component>/<key>`:
  native libmpv, the webOS dependency tree (SDK with OpenSSL/curl/FFmpeg, host
  and target Qt, QCoro) and Android's deps, Qt and QCoro per ABI. The build
  scripts key each entry on CI's cache inputs (`tools/toolchain-versions.py`),
  the checked-out mpv commit and the Nix shell (its store paths, hook and
  flags). They build a missing entry once under a per-key lock (other
  worktrees wait, then reuse it), never write into a finished one, and prune
  the component's unused older entries after publishing. A different input is
  a different entry.
- Never point a build at another worktree's `build/` directories. An
  environment override of a pin, flag or prefix (`WEBOS_PGO_MODE`,
  `FFMPEG_URL`, `CFLAGS`, `QT6_PREFIX`, `ANDROID_DEPS_PREFIX`, a non-default
  `WEBOS_SDK_ROOT` and the rest of `OVERRIDES` in `tools/lib/prereq_cache.py`)
  makes that platform's prerequisites build inside the worktree instead, as
  do local edits under `mpv/` for mpv-dependent entries and
  `SPOOL_PREREQ_CACHE=0`. CI never uses the store. When a build script gains
  an override, list it there or in the test's harmless set.
- Entering `nix develop .#native` makes `build/linux-release/mpv-prefix` a copy
  of the shared libmpv for the current mpv commit (building it on first use),
  so `cmake --preset linux-dev` configures in a fresh worktree. Only changed
  files are replaced, so ninja rebuilds what includes a changed mpv header.
- The Nix shells point every worktree at one ccache (`~/.cache/ccache`, whose own
  `ccache.conf` holds the size limit) and one download directory
  (`~/.cache/spool/downloads`, archives named by their pin).
- The store must be a local filesystem owned by you and writable by nobody
  else; otherwise it is ignored. `tools/prereq-cache.sh list` shows entries and
  the worktrees using them; `prune --keep N` drops older unused ones, `verify`
  rechecks their contents, `inputs <component>` shows what a key is made of and
  `path <component>` prints this worktree's published entry (for tools that need
  the webOS SDK, say).

### Filtered preview diagnostics

- Trace is opt-in: `QT_LOGGING_RULES='spool.provider.trace.debug=true'`.
  Enable it only for the shortest necessary inspection, then unset it.
- Never print or share unfiltered app logs, diagnostics JSON, provider responses,
  credential stores, URLs, request headers, or account configuration. Restoration
  must use the real app's existing credential path, never pasted tokens.
- Always filter trace output before displaying it: select only `preview metadata`,
  `preview session`, `preview fetch failed`, and `preview load failed` messages
  from `spool.provider.trace`. Prefer an explicit field allowlist (item ID,
  enabled, availability, format, dimensions/count, numeric network/status codes,
  frame/speculative). Redact authentication, URL/query, user/account and path
  values even if upstream logging is already sanitized.
- `spoolet` may inspect restored-account library rows and drive an explicitly
  requested offscreen preview smoke. Filter JSON to the required titles, IDs,
  player/preview state and dimensions. Never dump raw provider payloads or
  support reports to discover preview availability.

## webOS

- Do not build, install, launch, deploy, or test on a TV unless the user explicitly requests it. "Deploy" means install-only; never launch unless separately asked.
- For a requested deployment, use this exact build-and-install command from the repository root:
  `TV_HOST=root@tv.local; ./build-ipk.sh && nix develop -c bash tools/webos/verify-device.sh --no-launch --host "$TV_HOST" "./build/com.sachk.spool_$(cat VERSION)_arm.ipk"`
  `build-ipk.sh` defaults to the complete fresh `all` pipeline. Never invoke the `app`, `stage`, or `package` phases separately.
- The packaged IPK is the only supported way to update the TV app. Never copy binaries or libraries to the TV manually, mutate the installed application tree, or substitute hand-written CMake/staging/install steps.
- If webOS diagnosis is requested, read current logs first and make one targeted change — no speculative deploy loops.
- Never write to TV partitions, patch package metadata, restart system services, or wipe app/user data.
