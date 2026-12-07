Local patches for third-party source used in the webOS native toolchain.

These are applied by `tools/webos-native/build-qt6.sh` when building the
Qt host/target prefixes consumed by `build-ipk.sh`. They are named by Qt
*series* (`6.12`) rather than the exact patch release, and the build script
references them via `$QT_SERIES`, so a 6.12.x point bump (e.g. 6.12.0 ->
6.12.1) needs no rename — only `QT_VERSION` changes. Bump to a new series only
if a patch stops applying.

The source cache records each module's patch-set hash after all patches apply.
An absent or changed hash causes re-extraction from the verified archive before
patching, so revised patches cannot accumulate on top of older versions.
The target qtbase cache also requires the `SPOOL_QT_NO_CURSOR_SURFACE` marker
in its installed Wayland client library. A stale install is rebuilt by the
normal `./build-ipk.sh` pipeline; no manual shared-Qt build is needed.

`qtbase-6.12-webos-qstorageinfo-linux.patch`
- Fixes `QStorageInfo` on the webOS ARM sysroot, whose glibc `struct statfs64`
  does not expose `f_flags`.
- Keeps space reporting on `statfs64`, but falls back to `statvfs64().f_flag`
  for readonly detection.

`qtbase-6.12-webos-qelfparser.patch`
- Fixes `qelfparser_p.cpp` against the older webOS SDK `elf.h`, which lacks
  the `EM_AARCH64` constant used in a debug switch.

`qtbase-6.12-webos-qplatformwindow-private-moc.patch`
- Includes `moc_qplatformwindow_p.cpp` so the private `QPlatformWindow` moc
  output links in the static build.

`qtbase-6.12-webos-mt-tool-palm.patch`
- Defines `MT_TOOL_PALM` for the evdev touch handler: Qt 6.12 rejects palms,
  and the webOS SDK's kernel headers predate the constant.

`qtbase-6.12-regex-nametable-type.patch`
- Backports qtbase 16442559307a (QTBUG-152864): `pcre2_pattern_info` writes a
  `PCRE2_SPTR` for `PCRE2_INFO_NAMETABLE`, but Qt declared a `PCRE2_SPTR16 *`.
  Under LTCG, GCC sees through the bundled PCRE2, drops the call as a
  non-aliasing store and reads the uninitialised pointer, so every named
  capture lookup (`QRegularExpressionMatch::capturedView(u"name")`) crashes.
- The target qtbase prefix records its patch-set hash, so a cached prefix built
  before a qtbase patch changed is rebuilt rather than reused.
- Drop it once the pinned Qt release contains the upstream fix.

`qtbase-6.12-webos-wayland-no-opengl-forward-decl.patch`
- Moves the `QPlatformOpenGLContext` forward declaration out of the
  `QT_CONFIG(opengl)` guard so the non-OpenGL webOS Wayland build compiles.

`qtbase-6.12-webos-no-cursor-set.patch`
- Adds a `SPOOL_QT_NO_CURSOR_SURFACE=1` opt-out that skips client-side
  `set_cursor` in the Wayland QPA, so the app never displaces or hides the
  LSM-owned magic-remote pointer (mirrors xbmc's no-op `SetCursor`).

`qtdeclarative-6.12-qmlimportscanner-exclude-subtrees.patch`
- Makes `qmlimportscanner -exclude <directory>` ignore the complete directory
  subtree. Upstream's iterator otherwise descends into excluded in-tree build
  directories and parses Qt's intentionally invalid QML parser fixtures.

`qtwayland-6.12-webos-wayland-version.patch`
- Lowers the Wayland package version gate from `1.15` to `1.11` so QtWayland
  can target the older Wayland stack shipped in the webOS SDK sysroot.
