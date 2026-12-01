# Tooling reference audit

Task C4 audit, 2026-11-27. All 179 tracked files under `tools/` were inspected
as scripts, helper code or supporting inputs. The inventory below records
textual references in `CMakeLists.txt`, `flake.nix`, `.github/workflows/`,
`docs/`, `build-ipk.sh` and `tests/`, then follows callers through `tools/`,
platform CMake, manifests, README and contributor instructions. The audit itself
is excluded from reference evidence. A cache key, comment or test mention alone
does not prove execution; the important indirect chains are explained below.

No file was proven dead, so none was removed. A manually invoked diagnostic or
asset generator does not need an automated caller. No SDK/NDK build was changed.

## Findings and retention decisions

- `tools/webos-native/` builds host/target dependencies and the app;
  `build-ipk.sh` delegates through `WEBOS_TOOLS_ROOT/build-webos.sh`, whose
  phases call the dependency builders. `tools/webos/` handles device transport,
  diagnostics and separate profiling packages. Both directories are active.
- `build-heaptrack.sh` has no caller by filename, but is the recorder producer
  for the default `build/webos-heaptrack/install` input of
  `tools/webos/package-heaptrack-profile.sh`. Removing it would strand that
  documented profiling flow. The instructions in `docs/debug/memory-profiling.md`
  still claim `BUNDLE_HEAPTRACK=1 ./build-ipk.sh` builds/bundles the recorder;
  that flag is absent from the current build pipeline. This is a documentation
  gap, not proof that the recorder builder can be deleted. No device operation
  was attempted to validate the old instructions.
- Windows is transitively active: Actions calls `build.ps1`, `stage.ps1`,
  `package.ps1` and `test.ps1`; `build.ps1` calls `build-mpv.ps1`, which calls
  the FFmpeg, shader and streaming builders. `common.ps1` calls
  `extract-archive.py`; `build-ffmpeg.ps1` calls `check-ffmpeg.py` and its shell
  builder. `stage.ps1` calls `test-runtime-closure.ps1`. The Nix Proton app
  reads `proton-build.sh`, which calls its container/bootstrap/PowerShell
  helpers. `run.ps1` is a standalone staged-app launcher, retained without
  claiming an automated caller.
- `generate-app-icons.sh` regenerates committed assets consumed by the build;
  `flash-sweep.py`/`flash-report.py`, `text-render-demo/`, and
  `webp-thread-bench/` are standalone diagnostics with CLI usage in their source.
  `bigalloc.c` supplies the optional `lib/bigalloc.so` loaded by the profiling
  shim and analyzed by `bigalloc-report.py`. These are retained rather than
  equating a missing direct caller with dead code.
- Apple TV patches are applied by the `qt-tvos-*.patch` glob in
  `tools/apple/build-qt-tvos.sh`. webOS patches use `$QT_SERIES` substitutions
  in `build-qt6.sh`; other patches are selected in source manifests or the
  flake. Cargo finds `src/main.rs` and `Cargo.lock` by convention. These
  references are easy to miss in a literal full-path search.
- The new missing-manifest regression found that `toolchain-versions.sh
  --check` returned success when either third-party manifest was absent,
  because a failed `grep` was treated as absence of an FFmpeg pin. It now
  reports a missing file and fails while preserving aggregate drift diagnostics.

## Deterministic coverage added

- `BuildMetadataTest.py`: central toolchain outputs, all Qt version/series
  drift cases, duplicate FFmpeg pins, missing manifests, aggregate diagnostics;
  manifest field/order/optional metadata, missing module and checksum handling,
  verified download cache reuse with a rejecting curl stub; splash dimensions,
  platform resources, Android XML, explicit/default version and argument errors.
  The recording ImageMagick stub checks command contracts, not rendered pixels.
- `ModuleSeamTest.py`: allowed provider interfaces and composition root, forbidden
  native-provider includes in C++/headers/Objective-C++, relative paths and
  similarly named paths that must not inherit exemptions.
- `ReleaseHelpersTest.py`: every duplicated release-version field, release tag
  checks, Git index/revision isolation; appinfo metadata preservation and invalid
  versions; reproducible source archives with both repository revisions and no
  untracked files; Windows source extraction with strip-components, hardlinks,
  symlinks, traversal/escaping-link rejection and invalid strip counts.

The three suites are registered on Unix as `build-metadata-tools`,
`module-seam-guard` and `release-helpers` in CMake; the GNU source-archive case
runs on Linux. They use disposable directories (including paths with spaces),
local Git repositories and synthetic archives. They make no network
requests, start no GUI, and never contact a TV. Existing package-audit tests
already cover final website manifests, workflow artifact naming and package
trust rules; those tests were retained and run. Signing/notarization, vendor
toolchains, live transport and image pixel fidelity remain platform/integration
checks, not claims made by these unit tests.

## Verification

Using `nix develop .#native -c ...`, all 15 `tests/tools/*.py` entry points
passed with their CMake command arguments (42.6 seconds total, including the
checks below). The three new suites contain 20 test methods plus parameterized
cases. `tools/toolchain-versions.sh --check`, `tools/check-module-seam.sh` and
`git diff --check` passed. An isolated CMake project evaluated the exact three
new registration blocks and CTest passed all three; this did not configure or
build the full app. The source-archive test used two disposable Git repositories,
not the checkout's uninitialized mpv submodule.

## Complete inventory

References show representative `path:line` evidence, preferring build/workflow,
documentation and test roots, then immediate callers. For shared basenames,
only full-path or same-directory references are admitted; constructed/glob
references are called out explicitly. Supporting files are included so that
unmentioned patch/source filenames cannot be mistaken for dead scripts.

| Tool or input | Reference evidence / retention reason |
| --- | --- |
| `tools/analyze-release-artifacts.sh` | `.github/workflows/release.yml:87` |
| `tools/android/build-apks.sh` | `.github/workflows/build-artifacts.yml:1258`; `README.md:890`; `tools/android/build-qt6.sh:19` |
| `tools/android/build-dependencies.sh` | `.github/workflows/build-artifacts.yml:1226`; `tools/android/build-qt6.sh:19`; `tools/android/build.sh:13` |
| `tools/android/build-qt6.sh` | `.github/workflows/build-artifacts.yml:1226`; `tools/android/build.sh:14` |
| `tools/android/build-universal-apk.sh` | `.github/workflows/build-artifacts.yml:1448`; `README.md:940` |
| `tools/android/build.sh` | `README.md:886` |
| `tools/android/emulator-launch-test.sh` | `.github/workflows/build-artifacts.yml:1342`; `README.md:966` |
| `tools/android/gradle-mirror.sh` | `.github/workflows/build-artifacts.yml:1226`; `tools/android/build-apks.sh:7`; `tools/android/build-qt6.sh:7` |
| `tools/android/patches/qt-android-early-recreation.patch` | `tools/android/build-qt6.sh:87` |
| `tools/android/patches/qt-android-live-density.patch` | `tools/android/build-qt6.sh:86` |
| `tools/android/patches/qt-android-tv-keyboard.patch` | `tools/android/build-qt6.sh:85` |
| `tools/android/signing.sh` | `README.md:892`; `tools/android/build-apks.sh:62`; `tools/android/build-universal-apk.sh:23` |
| `tools/android/universal_project.py` | `tools/android/build-universal-apk.sh:56` |
| `tools/apple/altstore-source.py` | `.github/workflows/release.yml:269`; `CMakeLists.txt:1175` |
| `tools/apple/build-dependencies.sh` | `README.md:821`; `tools/build-ios.sh:38`; `tools/build-tvos.sh:29` |
| `tools/apple/build-ios-scanner.sh` | `tools/build-ios.sh:35` |
| `tools/apple/build-qt-tvos.sh` | `tools/build-tvos.sh:28` |
| `tools/apple/patches/qt-tvos-cmake-templates.patch` | `tools/apple/build-qt-tvos.sh:47` (`qt-tvos-*.patch` glob) |
| `tools/apple/patches/qt-tvos-edr.patch` | `tools/apple/build-qt-tvos.sh:47` (`qt-tvos-*.patch` glob) |
| `tools/apple/patches/qt-tvos-fileicons.patch` | `tools/apple/build-qt-tvos.sh:47` (`qt-tvos-*.patch` glob) |
| `tools/apple/patches/qt-tvos-filesystem.patch` | `tools/apple/build-qt-tvos.sh:47` (`qt-tvos-*.patch` glob) |
| `tools/apple/patches/qt-tvos-iokit.patch` | `tools/apple/build-qt-tvos.sh:47` (`qt-tvos-*.patch` glob) |
| `tools/apple/patches/qt-tvos-machine-id.patch` | `tools/apple/build-qt-tvos.sh:47` (`qt-tvos-*.patch` glob) |
| `tools/apple/patches/qt-tvos-orientation.patch` | `tools/apple/build-qt-tvos.sh:47` (`qt-tvos-*.patch` glob) |
| `tools/apple/patches/qt-tvos-proxy.patch` | `tools/apple/build-qt-tvos.sh:47` (`qt-tvos-*.patch` glob) |
| `tools/apple/patches/qt-tvos-sbom.patch` | `tools/apple/build-qt-tvos.sh:47` (`qt-tvos-*.patch` glob) |
| `tools/apple/patches/qt-tvos-theme-input.patch` | `tools/apple/build-qt-tvos.sh:47` (`qt-tvos-*.patch` glob) |
| `tools/apple/qmlimportscanner/CMakeLists.txt` | `tools/apple/build-ios-scanner.sh` (CMake source directory) |
| `tools/apple/smoke-ios.sh` | `.github/workflows/ios-review.yml:102` |
| `tools/apple/smoke-tvos.sh` | `.github/workflows/build-artifacts.yml:931`; `.github/workflows/tvos.yml:61`; `README.md:748` |
| `tools/apple/tvos-assets.py` | `tools/build-tvos.sh:34` |
| `tools/build-ios.sh` | `.github/workflows/ios-review.yml:72`; `README.md:812`; `docs/install/ios.md:46` |
| `tools/build-linux-release.sh` | `.github/workflows/build-artifacts.yml:270`; `flake.nix:777`; `README.md:964` |
| `tools/build-local-providers.sh` | `flake.nix:1049` |
| `tools/build-macos.sh` | `.github/workflows/build-artifacts.yml:645`; `.github/workflows/tvos.yml:58`; `flake.nix:773` |
| `tools/build-tvos.sh` | `.github/workflows/build-artifacts.yml:894`; `.github/workflows/tvos.yml:45`; `CMakeLists.txt:115` |
| `tools/check-module-seam.sh` | `CMakeLists.txt:169`; `docs/providers.md:77`; `tests/tools/ModuleSeamTest.py:19` |
| `tools/check-qml-imports.sh` | `.github/workflows/build-artifacts.yml:234` |
| `tools/check-release-artifacts.sh` | `.github/workflows/build-artifacts.yml:220`; `tests/tools/PackageAuditTest.py:406` |
| `tools/check-release-version.sh` | `.github/workflows/release.yml:34` |
| `tools/check-streaming-dependencies.py` | `.github/workflows/build-artifacts.yml:894`; `tools/android/build-dependencies.sh:211`; `tools/apple/build-dependencies.sh:123` |
| `tools/check-submodule-flake-sync.sh` | `tools/git-hooks/pre-commit:5` |
| `tools/check-submodule-remote-refs.sh` | `tools/git-hooks/pre-push:23` |
| `tools/check-version-sync.sh` | `tests/tools/ReleaseHelpersTest.py:53`; `tools/git-hooks/pre-commit:6`; `tools/git-hooks/pre-push:20` |
| `tools/cmake/QuicBatchingProbe/CMakeLists.txt` | `tools/lib/streaming-build.sh:15` (CMake source directory) |
| `tools/cmake/Spoolet.cmake` | `CMakeLists.txt:406`; `tests/e2e/host/CMakeLists.txt:8` |
| `tools/cmake/StreamingDependencies.cmake` | `.github/workflows/build-artifacts.yml:894`; `tests/tools/StreamingDependenciesTest.py:25`; `tools/lib/streaming-build.sh:10` |
| `tools/compare-render-benchmark.py` | `.github/workflows/build-artifacts.yml:449`; `CMakeLists.txt:1170`; `README.md:538` |
| `tools/detach-dmg.sh` | `.github/workflows/build-artifacts.yml:768` |
| `tools/ffmpeg-capabilities.py` | `.github/workflows/build-artifacts.yml:228`; `CMakeLists.txt:1093`; `build-ipk.sh:427` |
| `tools/find-streaming-candidates.py` | `tests/tools/StreamingCandidatesTest.py:13` |
| `tools/flash-report.py` | `tools/flash-sweep.py:143` |
| `tools/flash-sweep.py` | Manual spoolet capture entry point; usage in its docstring; calls flash-report.py. |
| `tools/format-staged.sh` | `tools/git-hooks/pre-commit:7` |
| `tools/generate-app-icons.sh` | Manual asset generator; produces committed app/icons/png and spool.ico used by packaging. |
| `tools/generate-splash.sh` | `CMakeLists.txt:134`; `tests/tools/BuildMetadataTest.py:182`; `AGENTS.md:77` |
| `tools/generate-website-manifest.py` | `.github/workflows/release.yml:95`; `tests/tools/PackageAuditTest.py:405` |
| `tools/git-hooks/pre-commit` | `CONTRIBUTING.md:18`; `tools/check-version-sync.sh:18`; `tools/install-git-hooks.sh:7` |
| `tools/git-hooks/pre-push` | `CONTRIBUTING.md:19`; `tools/check-version-sync.sh:20`; `tools/install-git-hooks.sh:7` |
| `tools/install-git-hooks.sh` | `flake.nix:596`; `CONTRIBUTING.md:23` |
| `tools/install-intel-darwin-cachix.sh` | `.github/workflows/build-artifacts.yml:604`; `.github/workflows/ios-review.yml:80` |
| `tools/install-release-scanners.sh` | `.github/workflows/release.yml:81`; `.github/workflows/rescan-release-sboms.yml:18` |
| `tools/launch-native-app.sh` | `.github/workflows/build-artifacts.yml:435`; `tools/profile-native.py:96` |
| `tools/lib/arch-container.sh` | `tools/package-arch.sh:13`; `tools/update-aur-checksums.sh:12` |
| `tools/lib/build-common.sh` | `.github/workflows/build-artifacts.yml:238`; `.github/workflows/ios-review.yml:40`; `build-ipk.sh:45` |
| `tools/lib/manifest-sources.sh` | `.github/workflows/build-artifacts.yml:894`; `build-ipk.sh:47`; `tests/tools/BuildMetadataTest.py:47` |
| `tools/lib/qt-deploy.sh` | `.github/workflows/build-artifacts.yml:364`; `flake.nix:662`; `tools/build-macos.sh:8` |
| `tools/lib/streaming-build.sh` | `.github/workflows/build-artifacts.yml:894`; `tests/tools/StreamingDependenciesTest.py:130`; `tools/android/build-dependencies.sh:200` |
| `tools/local-provider-overrides.py` | `tests/tools/LocalProviderOverridesTest.py:10`; `tools/build-local-providers.sh:39` |
| `tools/manifests/android-third-party.json` | `.github/workflows/build-artifacts.yml:894`; `flake.nix:433`; `tests/tools/BuildMetadataTest.py:118` |
| `tools/manifests/ffmpeg-capabilities.json` | `.github/workflows/build-artifacts.yml:228`; `CMakeLists.txt:1094`; `build-ipk.sh:67` |
| `tools/manifests/ffmpeg-vex.json` | `.github/workflows/rescan-release-sboms.yml:27`; `SECURITY.md:29`; `tools/analyze-release-artifacts.sh:25` |
| `tools/manifests/linuxdeploy.json` | `.github/workflows/build-artifacts.yml:364`; `tools/package-appimage.sh:12` |
| `tools/manifests/mpv-native.json` | `.github/workflows/build-artifacts.yml:364`; `tools/android/build-dependencies.sh:317`; `tools/lib/build-common.sh:353` |
| `tools/manifests/qt-android.json` | `.github/workflows/build-artifacts.yml:1226`; `flake.nix:33`; `tools/android/build-qt6.sh:12` |
| `tools/manifests/qt-webos.json` | `.github/workflows/build-artifacts.yml:1013`; `build-ipk.sh:68`; `tests/tools/BuildMetadataTest.py:116` |
| `tools/manifests/qt-windows.json` | `.github/workflows/build-artifacts.yml:1528`; `tests/tools/BuildMetadataTest.py:58`; `tools/toolchain-versions.sh:32` |
| `tools/manifests/splash.json` | `CMakeLists.txt:149`; `tests/tools/BuildMetadataTest.py:184`; `AGENTS.md:77` |
| `tools/manifests/streaming-third-party.json` | `.github/workflows/build-artifacts.yml:894`; `tests/tools/StreamingDependenciesTest.py:35`; `tools/android/build-dependencies.sh:211` |
| `tools/manifests/toolchain.json` | `.github/workflows/build-artifacts.yml:364`; `.github/workflows/ios-review.yml:56`; `.github/workflows/tvos.yml:35` |
| `tools/manifests/webos-third-party.json` | `.github/workflows/build-artifacts.yml:1013`; `tools/webos-native/build-qcoro.sh:20`; `tools/webos-native/build-third-party.sh:19` |
| `tools/manifests/windows-proton.json` | `tools/windows/proton-bootstrap.py:16`; `tools/windows/proton-build.sh:10` |
| `tools/manifests/windows-test-runtime.json` | `tools/windows/install-test-runtime.ps1:3`; `tools/windows/test.ps1:9` |
| `tools/network-shaper.py` | `CMakeLists.txt:1164`; `tests/e2e/jellyfin_latency_e2e.py:5`; `tests/transport/protocols.py:286` |
| `tools/notarize-macos.sh` | `.github/workflows/build-artifacts.yml:795` |
| `tools/package-appimage.sh` | `.github/workflows/build-artifacts.yml:364`; `flake.nix:662`; `tools/check-release-version.sh:22` |
| `tools/package-arch.sh` | `.github/workflows/build-artifacts.yml:524` |
| `tools/package-audit.py` | `.github/workflows/build-artifacts.yml:364`; `CMakeLists.txt:1149`; `build-ipk.sh:426` |
| `tools/package-ios.sh` | `.github/workflows/ios-review.yml:106`; `README.md:857` |
| `tools/package-linux-bundle.sh` | `.github/workflows/build-artifacts.yml:364`; `flake.nix:530`; `tools/package-arch.sh:9` |
| `tools/package-macos-dmg.sh` | `.github/workflows/build-artifacts.yml:645`; `tools/check-release-version.sh:23` |
| `tools/package-release-source.sh` | `.github/workflows/release.yml:36`; `tests/tools/ReleaseHelpersTest.py:125` |
| `tools/package-tvos.sh` | `.github/workflows/build-artifacts.yml:935`; `README.md:679` |
| `tools/patches/curl-apple-mobile-sectrust.patch` | `tools/manifests/streaming-third-party.json:14`; `tools/windows/common.ps1:164` |
| `tools/patches/mesa-wayland-fifo-presentation-clock.patch` | `flake.nix:142`; `README.md:1100` |
| `tools/patches/qt-cocoa-pending-fullscreen-state.patch` | `flake.nix:276` |
| `tools/patches/qt6-nixpkgs/macdeployqt-fixes.patch` | `flake.nix:244` |
| `tools/patches/qt6-nixpkgs/use-versioned-import-path.patch` | `flake.nix:259` |
| `tools/prepare-streaming-sources.sh` | `.github/workflows/build-artifacts.yml:894`; `tests/tools/StreamingDependenciesTest.py:24`; `tools/android/build-dependencies.sh:78` |
| `tools/profile-native.py` | `docs/debug/memory-profiling.md:5` |
| `tools/profile-streaming.py` | `docs/debug/lifecycle-diagnostics.md:89` |
| `tools/publish-website-metadata.py` | `.github/workflows/release.yml:385`; `tests/tools/PackageAuditTest.py:214` |
| `tools/render-appinfo.py` | `build-ipk.sh:283`; `tests/tools/ReleaseHelpersTest.py:104` |
| `tools/report-player-setup.py` | `.github/workflows/build-artifacts.yml:388`; `CMakeLists.txt:1180` |
| `tools/run-device-tests.py` | `CMakeLists.txt:1036`; `README.md:1198`; `tests/tools/TestDriverTest.py:74` |
| `tools/run-tests.py` | `.github/workflows/build-artifacts.yml:375`; `flake.nix:959`; `README.md:618` |
| `tools/sign-macos.sh` | `.github/workflows/build-artifacts.yml:645` |
| `tools/streaming-fingerprint.py` | `.github/workflows/build-artifacts.yml:894`; `tests/tools/StreamingDependenciesTest.py:25`; `tools/android/build-dependencies.sh:124` |
| `tools/test-gpu-session.sh` | `CMakeLists.txt:1322`; `README.md:1079`; `docs/debug/lifecycle-diagnostics.md:200` |
| `tools/test-transport-netns.sh` | `CMakeLists.txt:1392` |
| `tools/text-render-demo/TextModes.qml` | `tools/text-render-demo/render.sh:81` |
| `tools/text-render-demo/render.sh` | `tools/text-render-demo/TextModes.qml:16` |
| `tools/toolchain-versions.sh` | `.github/workflows/build-artifacts.yml:161`; `tests/tools/BuildMetadataTest.py:46`; `AGENTS.md:68` |
| `tools/update-aur-checksums.sh` | `.github/workflows/release.yml:318`; `packaging/aur/PKGBUILD:21`; `tools/check-version-sync.sh:114` |
| `tools/webos-native/audit-arm-binaries.sh` | `build-ipk.sh:378` |
| `tools/webos-native/bigalloc/bigalloc.c` | Artifact dependency: heaptrack-launch-shim.sh loads lib/bigalloc.so; source names bigalloc-report.py. |
| `tools/webos-native/build-curl.sh` | `build-ipk.sh:150`; `tests/tools/WebosToolingTest.py:96`; `tools/webos-native/build-webos.sh:38` |
| `tools/webos-native/build-ffmpeg.sh` | `tests/tools/WebosToolingTest.py:97`; `tools/webos-native/build-webos.sh:55` |
| `tools/webos-native/build-heaptrack.sh` | Artifact dependency: package-heaptrack-profile.sh consumes build/webos-heaptrack/install (see findings). |
| `tools/webos-native/build-qcoro.sh` | `build-ipk.sh:133`; `tests/tools/WebosToolingTest.py:97`; `tools/webos-native/build-webos.sh:39` |
| `tools/webos-native/build-qt6.sh` | `flake.nix:550`; `tools/webos-native/build-webos.sh:36`; `tools/webos-native/patches/README.md:3` |
| `tools/webos-native/build-third-party.sh` | `build-ipk.sh:144`; `tests/tools/WebosToolingTest.py:96`; `tools/webos-native/build-webos.sh:37` |
| `tools/webos-native/build-webos.sh` | `.github/workflows/build-artifacts.yml:1029`; `build-ipk.sh:42`; `tests/tools/WebosToolingTest.py:95` |
| `tools/webos-native/nixos-sdk-compat.sh` | `build-ipk.sh:49`; `tools/webos-native/build-curl.sh:12`; `tools/webos-native/build-qcoro.sh:17` |
| `tools/webos-native/patches/README.md` | `docs/providers.md:5`; `tests/tools/ModuleSeamTest.py:34`; `tests/tools/provider_package_test.py:103` |
| `tools/webos-native/patches/dovi-tool-staticlib.patch` | `tools/manifests/webos-third-party.json:66` |
| `tools/webos-native/patches/qtbase-6.12-webos-mt-tool-palm.patch` | `tools/webos-native/build-qt6.sh:269` (`$QT_SERIES` patch selection) |
| `tools/webos-native/patches/qtbase-6.12-webos-no-cursor-set.patch` | `tools/webos-native/build-qt6.sh:269` (`$QT_SERIES` patch selection) |
| `tools/webos-native/patches/qtbase-6.12-webos-qelfparser.patch` | `tools/webos-native/build-qt6.sh:269` (`$QT_SERIES` patch selection) |
| `tools/webos-native/patches/qtbase-6.12-webos-qplatformwindow-private-moc.patch` | `tools/webos-native/build-qt6.sh:269` (`$QT_SERIES` patch selection) |
| `tools/webos-native/patches/qtbase-6.12-webos-qstorageinfo-linux.patch` | `tools/webos-native/build-qt6.sh:269` (`$QT_SERIES` patch selection) |
| `tools/webos-native/patches/qtbase-6.12-webos-wayland-no-opengl-forward-decl.patch` | `tools/webos-native/build-qt6.sh:269` (`$QT_SERIES` patch selection) |
| `tools/webos-native/patches/qtdeclarative-6.12-qmlimportscanner-exclude-subtrees.patch` | `tools/webos-native/build-qt6.sh:269` (`$QT_SERIES` patch selection) |
| `tools/webos-native/patches/qtwayland-6.12-webos-wayland-version.patch` | `tools/webos-native/build-qt6.sh:269` (`$QT_SERIES` patch selection) |
| `tools/webos-native/pkg-config-webos.sh` | `tools/webos-native/build-qt6.sh:81`; `tools/webos-native/qt6-webos-toolchain.cmake:55` |
| `tools/webos-native/qt6-webos-toolchain.cmake` | `build-ipk.sh:265`; `tools/webos-native/build-curl.sh:43`; `tools/webos-native/build-heaptrack.sh:22` |
| `tools/webos-native/restore-toolchain.sh` | `.github/workflows/build-artifacts.yml:1026`; `build-ipk.sh:101`; `tools/webos-native/build-webos.sh:46` |
| `tools/webos/bench-device.sh` | `docs/debug/lifecycle-diagnostics.md:146`; `tests/tools/WebosToolingTest.py:99` |
| `tools/webos/bigalloc-report.py` | `tools/webos-native/bigalloc/bigalloc.c:10`; `tools/webos/heaptrack-launch-shim.sh:51` |
| `tools/webos/capture-memory.sh` | `docs/debug/memory-profiling.md:204`; `tests/tools/WebosToolingTest.py:98` |
| `tools/webos/collect-diagnostics-bundle.sh` | `docs/debug/lifecycle-diagnostics.md:29` |
| `tools/webos/device-common.sh` | `tests/tools/WebosToolingTest.py:171`; `tools/webos/bench-device.sh:5`; `tools/webos/capture-memory.sh:5` |
| `tools/webos/diagnose.sh` | `docs/debug/lifecycle-diagnostics.md:21` |
| `tools/webos/heaptrack-launch-shim.sh` | `tests/tools/WebosToolingTest.py:225`; `tools/webos/package-heaptrack-profile.sh:39` |
| `tools/webos/kill-stale.sh` | `docs/debug/lifecycle-diagnostics.md:32` |
| `tools/webos/luna-response.py` | `tests/tools/WebosToolingTest.py:171`; `tools/webos/bench-device.sh:77`; `tools/webos/device-common.sh:40` |
| `tools/webos/package-heaptrack-profile.sh` | `docs/debug/lifecycle-diagnostics.md:144`; `docs/debug/memory-profiling.md:156`; `tests/tools/WebosToolingTest.py:100` |
| `tools/webos/profile-memory.sh` | `docs/debug/memory-profiling.md:170`; `tests/tools/WebosToolingTest.py:99`; `tools/webos/heaptrack-launch-shim.sh:13` |
| `tools/webos/summarise-device-benchmark.py` | `tools/webos/bench-device.sh:120` |
| `tools/webos/verify-device.sh` | `docs/debug/lifecycle-diagnostics.md:133`; `docs/debug/memory-profiling.md:148`; `docs/debug/webos-selfupdate-probe.md:32` |
| `tools/webp-thread-bench/.gitignore` | Cargo build-output exclusion for the manual benchmark crate. |
| `tools/webp-thread-bench/Cargo.lock` | Cargo lockfile for the manual benchmark crate. |
| `tools/webp-thread-bench/Cargo.toml` | Manual WebP decoding benchmark crate; src/main.rs has CLI usage. |
| `tools/webp-thread-bench/src/main.rs` | Cargo implicit binary target from tools/webp-thread-bench/Cargo.toml. |
| `tools/windows/build-ffmpeg.ps1` | `.github/workflows/build-artifacts.yml:1560`; `tools/windows/build-mpv.ps1:89`; `tools/windows/build-shader-tools.ps1:128` |
| `tools/windows/build-ffmpeg.sh` | `.github/workflows/build-artifacts.yml:1560`; `tools/windows/build-ffmpeg.ps1:17`; `tools/windows/common.ps1:158` |
| `tools/windows/build-mpv.ps1` | `.github/workflows/build-artifacts.yml:1560`; `cmake/platform/Windows.cmake:13`; `tools/windows/build.ps1:18` |
| `tools/windows/build-shader-tools.ps1` | `.github/workflows/build-artifacts.yml:1560`; `tools/windows/build-mpv.ps1:96`; `tools/windows/common.ps1:159` |
| `tools/windows/build-streaming-dependencies.ps1` | `.github/workflows/build-artifacts.yml:894`; `tools/windows/build-mpv.ps1:82`; `tools/windows/common.ps1:160` |
| `tools/windows/build.ps1` | `.github/workflows/build-artifacts.yml:1581`; `README.md:1020`; `tools/windows/build-mpv.ps1:236` |
| `tools/windows/check-ffmpeg.py` | `.github/workflows/build-artifacts.yml:1560`; `tools/windows/build-ffmpeg.ps1:19`; `tools/windows/common.ps1:159` |
| `tools/windows/common.ps1` | `.github/workflows/build-artifacts.yml:1560`; `tools/manifests/toolchain.json:61`; `tools/windows/build-ffmpeg.ps1:3` |
| `tools/windows/extract-archive.py` | `tests/tools/ReleaseHelpersTest.py:171`; `tools/windows/build-ffmpeg.ps1:18`; `tools/windows/build-shader-tools.ps1:26` |
| `tools/windows/install-build-tools.ps1` | `.github/workflows/build-artifacts.yml:1519`; `tools/windows/build-streaming-dependencies.ps1:7` |
| `tools/windows/install-qcoro.ps1` | `.github/workflows/build-artifacts.yml:1538`; `tools/manifests/toolchain.json:59`; `tools/windows/proton-build.ps1:47` |
| `tools/windows/install-qt.ps1` | `.github/workflows/build-artifacts.yml:1533`; `tools/windows/install-qcoro.ps1:28`; `tools/windows/proton-build.ps1:46` |
| `tools/windows/install-test-runtime.ps1` | `.github/workflows/build-artifacts.yml:1587`; `README.md:1022` |
| `tools/windows/installer.nsi` | `tools/check-release-version.sh:20`; `tools/windows/package.ps1:80` |
| `tools/windows/package.ps1` | `.github/workflows/build-artifacts.yml:1600`; `tools/check-release-version.sh:24` |
| `tools/windows/portable.nsi` | `tools/check-release-version.sh:21`; `tools/windows/package.ps1:79` |
| `tools/windows/proton-bootstrap.py` | `tools/windows/proton-build.sh:9` |
| `tools/windows/proton-build.ps1` | `tools/windows/proton-build.sh:20` |
| `tools/windows/proton-build.sh` | `flake.nix:1289` |
| `tools/windows/proton-container-build.sh` | `tools/windows/proton-build.sh:40` |
| `tools/windows/proton-run.sh` | `flake.nix:1297` |
| `tools/windows/run.ps1` | Manual launcher for build/windows-release/stage/spool.exe; see findings. |
| `tools/windows/stage.ps1` | `.github/workflows/build-artifacts.yml:1595`; `tools/package-appimage.sh:175`; `tools/windows/proton-build.ps1:49` |
| `tools/windows/test-runtime-closure.ps1` | `tools/windows/stage.ps1:182` |
| `tools/windows/test.ps1` | `.github/workflows/build-artifacts.yml:1591`; `README.md:1023` |
