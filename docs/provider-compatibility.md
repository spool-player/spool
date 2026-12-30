# Provider compatibility

The bundled provider archives are pinned in `providers/lock.json`. Provider protocol tests exercise the same archives through the app's registry and `SourceHub`. The private GUI journey exercises the actual app through its QML UI and observes playback and provider requests. These are separate checks with different coverage.

| Provider | Current evidence in this repository | Authentic upstream environment |
| --- | --- | --- |
| Local | `local-provider` exercises folder setup, scans, browsing, search, item state, and playback resolution against checked-in media. | A temporary local directory is the source. The player requires no server account. |
| Jellyfin | `app-journey` uses a stateful loopback server and the shipped provider. `live-jellyfin` signs in to real Jellyfin, checks rejected credentials, browses, mutates favorites and resume state, resolves and reads media, reports playback, and exchanges remote, user-data and group events. | The upstream server starts with fresh directories, a synthetic movie, and an isolated test identity. The Linux artifact workflow uses Jellyfin 12.4 from an immutable Nixpkgs revision and checks the server-reported version. |
| Emby | `app-journey-emby` runs the GUI journey against the same loopback server speaking Emby's dialect. `emby-provider-compatibility` checks discovery, credential rejection, sign-in, browsing, search, favorites, authenticated video decoding, and playback report calls; the fake HTTP server also counts media reads and reporting requests. `live-emby` and `live-emby-settings-sync` run the shared real-server checks: catalogue, favorites, resume, playback and reports, remote messages and another client's favorite arriving over the event socket, and Settings Sync. The required playback check drives the bundled provider and libmpv over HTTP and HTTPS. | The Linux artifact workflow runs the official Emby Server 4.10.2.0 `.deb`, fetched by hash in `tests/e2e/emby-server.nix`, in a private network namespace whose only interface is loopback: Emby serves HTTP on every address, answers UDP discovery and listens for SSDP whatever its settings say. Inside it the server gets fresh directories, an administrator with credentials made for the run, and a synthetic movie, with auto-update, UPnP and DLNA off and outbound HTTP sent to a closed local port. The fixture refuses to start Emby beside any other live interface and fails if one of Emby's sockets reaches past loopback. Emby Connect and Premiere features, Live TV among them, are outside this fixture: the free server refuses to run a tuner. Emby kept 256 display-preference documents of 64 KiB and single documents of 4 MiB per client, so the provider's document budget is Spool's 64. |
| Plex | `plex-provider-compatibility` probes the server identity, loads a PMS-only profile, browses and searches the local library, rejects a missing item, updates favorites, decodes video, and reports playback. The fake server additionally counts media reads and timeline requests. | An [official Plex Media Server image](https://github.com/plexinc/pms-docker) is pinned to `1.43.5.11079-b3b13e506` by digest. The [vendor's scanner](https://support.plex.tv/articles/201242707-plex-media-scanner-via-command-line/) creates the synthetic library on an unclaimed server. The selector starts once that scan has finished, including the H.264 decoder a fresh PMS downloads from plex.tv to analyse the movie. Cloud sign-in, PINs, resource discovery, and Plex Home remain outside this local fixture. |
| Stremio | `stremio-addon-provider` covers manifest rejection, setup, catalogue, search, capability rejection, picker cancellation, HTTP decoding, and original download negotiation. CI runs it against the bundled 0.2.6 package and blocks on a failure. | The [official add-on SDK](https://github.com/Stremio/stremio-addon-sdk) is locked to 1.1.4 with integrity-pinned dependencies. A separate minimal HTTP fixture runs the same assertions. Both serve synthetic media. Coverage is limited to HTTP streams and leaves torrent-engine behavior untested. |
| Open Movies | `open-movies-provider` exercises credential-free setup, browsing, search, retry after a missing directory, media-file filtering, HTTPS playback, and original download negotiation. | The [Blender download mirror](https://download.blender.org/) exposes static directory listings. The fake HTTP fixture and the pinned Nix nginx autoindex exercise that protocol with synthetic files. A private CONNECT proxy accepts only the mirror hostname and sends traffic to the private fixture using a trust anchor scoped to the child process. |

Run the pinned Jellyfin check after `nix run .#build` on Linux.

```sh
server="$(nix build --no-link --print-out-paths \
  'github:NixOS/nixpkgs/0bb8272318b4ca41bf0edc6224df3e3e3046b70d#jellyfin')"
nix develop .#native -c env PYTHONDONTWRITEBYTECODE=1 \
  python tests/e2e/jellyfin_provider_compatibility.py \
  --jellyfin-bin "$server/bin/jellyfin" --version 12.4 \
  --spool-tests build/linux-release/app/spool-tests --report /tmp/jellyfin-compatibility.json
```

Run the pinned Emby checks the same way; `jellyfin_latency_e2e.py` and `jellyfin_settings_sync_e2e.py` take `--emby-bin` in place of `--jellyfin-bin`. Each moves itself into its own user and network namespace first, so the host must allow unprivileged user namespaces (Ubuntu's AppArmor restriction must be lifted with `sysctl kernel.apparmor_restrict_unprivileged_userns=0`, as CI does). Emby allows one server per machine, so run the Emby checks one at a time.

```sh
server="$(nix build --no-link --print-out-paths --file tests/e2e/emby-server.nix)"
nix develop .#native -c python tests/e2e/emby_provider_compatibility.py \
  --emby-bin "$server/bin/emby-server" \
  --spool-tests build/linux-release/app/spool-tests --report /tmp/emby-compatibility.json
```

The receipt contains versions, phase, and exit status. The Emby, Plex, Stremio and Open Movies wrappers retain sanitized receipts for ordinary prerequisite, media-generation, startup, selector and cleanup failures; a cleanup error preserves any earlier selector exit code. A failed selector's receipt also names its fatal signal and its first `spool-test-require` or `spool-test-crash` line, and the job log shows the selector's stderr tail; a failed Plex upstream run adds the container log, the server's warnings and errors, and its request, job and activity events. Those lines are bounded, keep only the host of a URL, and have credential values redacted. Forced process termination cannot guarantee a final receipt. Test account credentials and authenticated URLs remain private. The Linux private display can exercise the shared QML, keyboard navigation, and the actual Linux video pipeline. Apple and Android simulator checks require their dedicated runners. Physical remote gestures, platform media controls, and device video output require device validation.

Run both Stremio fixtures against the built Linux host.

```sh
npm --prefix tests/e2e/fixtures/stremio-addon ci --ignore-scripts --no-audit --no-fund
nix develop .#native -c python tests/e2e/stremio_provider_compatibility.py \
  --spool-tests build/linux-release/app/spool-tests --report /tmp/stremio-compatibility.json
```

`live_library_e2e.py` checks what a small synthetic film cannot: a collection of 130 films, random order over the whole library, playlists, albums, songs over the bitrate limit, places, play counts, film versions, downloads, a cut connection, a stopped server, and a person's page across two servers. It is not part of CI. Make its library once, then name the servers to start; Emby and Jellyfin can run together, and so can Plex and Jellyfin. `--steps` limits the run to some checks. Downloads from Plex are skipped, because a server that is not signed in at plex.tv allows none.

```sh
nix develop .#native -c python tests/e2e/make_live_library.py /tmp/live-library
nix develop .#native -c python tests/e2e/live_library_e2e.py --library /tmp/live-library \
  --jellyfin-bin "$jellyfin/bin/jellyfin" --emby-bin "$emby/bin/emby-server" \
  --spool-tests build/linux-release/app/spool-tests --report /tmp/live-library.json
```

Set `SPOOL_TEST_PROVIDER_PACKAGES` to a directory of `.szo` files to run any of the upstream selectors with those provider packages instead of the bundled ones. Their versions must be higher than the bundled versions.

## Upstream releases

The **Provider compatibility** workflow discovers upstream releases daily on the default branch. A manual run with the version and digest empty performs the same scan. The scan supports Jellyfin, Emby, and Plex and waits for an official Linux x86-64 image before dispatch. Each candidate is tested by image digest using the same app contract and synthetic media as the pinned checks. Each container publishes only a loopback port and is removed when the test finishes.

The workflow stores dispatch receipts on `ci/provider-compatibility-state`. Each receipt records a version, image digest, and Actions run ID. A repeated scan skips recorded versions. If cancellation happens after dispatch and before the receipt is pushed, the next scan checks the workflow's run history for that digest. The dispatch job can write Actions runs and the receipt branch. The compatibility job has read-only repository access. Re-run a failed candidate on its existing Actions run or dispatch the version and digest explicitly.
