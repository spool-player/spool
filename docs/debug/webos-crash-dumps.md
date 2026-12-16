# Symbolising a webOS crash dump

A TV core is only useful with the exact binaries that crashed and their debug
information. Every webOS build keeps both, without shipping either in the IPK:

- Every ELF Spool builds for webOS (the app, libmpv, FFmpeg, libcurl, OpenSSL,
  ngtcp2, nghttp2/3), and the static Qt, QCoro and meson libraries linked into
  the app, is compiled with `-g1 -funwind-tables`, and every ELF is linked with
  `-Wl,--build-id=sha1` (`webos_debug_cflags` and `webos_debug_ldflags` in
  `tools/lib/build-common.sh`). `build-ipk.sh` refuses a Qt or QCoro prefix built
  without them.
  `-g` does not change the generated code; the unwind tables (`.ARM.exidx`)
  stay in the shipped ELF so gdb can walk a stack.
- At staging, `build-ipk.sh` copies each ELF's debug sections and symbol table to
  `build/webos-debug/.build-id/<first two hex digits>/<rest>.debug`, records
  `build_id<TAB>path` in `build/webos-debug/build-ids.tsv`, and only then strips
  the ELF. For every shipped ELF built from source, `audit-arm-binaries.sh`
  fails the build if it still has debug sections (`--stripped`), or has no
  build-id, matching debug file or unwind table (`--debuggable`).
- CI uploads `build/webos-debug` as the `internal-webos-debug-symbols` artifact
  of the `webOS IPK` job, next to `spool-webos-ipk`. It is named outside the
  `spool-*` family so the release job never publishes it. It is kept for 14 days,
  or 90 days on release runs.

## 1. Get a core

Release builds disable core dumps. To get one, launch with the opt-in
(see `src/platform/CoreDumps.h`), which allows one core of at most 256 MiB in
the app's working directory:

```sh
ares-launch --device tv --params '{"SPOOL_CORE_DUMPS":"1"}' com.sachk.spool
```

Copy the `core.<pid>` file off the TV (read-only, e.g. `scp`). Expect the 256 MiB
cap to cut off some high-address mappings. Thread stacks there are lost, but
the faulting thread's registers survive.

## 2. Find the build that crashed

The core's mapped-file notes carry the build-id of every ELF it had loaded:

```sh
nix-shell -p elfutils --run 'eu-unstrip -n --core core.12345'
```

Each line is `<address> <build-id>@<address> <file> ...`. The build-id next to
`bin/spool` names the build. Download the IPK and the symbols of the CI run that
built it (the run for the IPK's version tag or commit):

```sh
gh run download <run-id> -n spool-webos-ipk -D crash/ipk
gh run download <run-id> -n internal-webos-debug-symbols -D crash/symbols
grep <build-id> crash/symbols/build-ids.tsv   # must name bin/spool
```

A local build leaves the same tree in `build/webos-debug`, and the staged app in
`build/webos/stage/app`.

## 3. Build a sysroot

gdb needs the shipped (stripped) ELFs at the paths the TV mapped them from. Unpack
the IPK:

```sh
mkdir -p crash/root && cd crash/root
ar x ../ipk/com.sachk.spool_*_arm.ipk && tar -xf data.tar.*
cd ../..
```

The app then lives in `crash/root/usr/palm/applications/com.sachk.spool`. The
system libraries (libc, libstdc++, the firmware's Wayland and GL libraries) are
not in the IPK. The SDK sysroot (`arm-webos-linux-gnueabi/sysroot` under
`webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot` in the entry that
`nix develop -c tools/prereq-cache.sh path webos-deps` prints, or under
`build/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot` when the store is off)
is close enough to name libc frames. For exact frames inside firmware libraries,
copy those libraries off the TV, read-only.

## 4. Open it

nixpkgs' gdb is built for all targets, so it reads 32-bit ARM cores:

```sh
APP=crash/root/usr/palm/applications/com.sachk.spool
SDK_SYSROOT=<deps entry>/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot/arm-webos-linux-gnueabi/sysroot
nix-shell -p gdb --run "gdb -q -batch \
  -ex 'set architecture arm' \
  -ex 'set sysroot $SDK_SYSROOT' \
  -ex 'set solib-search-path $APP/lib' \
  -ex 'set debug-file-directory crash/symbols' \
  -ex 'file $APP/bin/spool' \
  -ex 'core-file core.12345' \
  -ex 'info sharedlibrary' \
  -ex 'thread apply all bt' \
  -ex 'info registers'"
```

`set debug-file-directory` takes the directory that holds `.build-id`, not
`.build-id` itself. `info sharedlibrary` marks a library with `(*)` when gdb
found no debug information for it. That is expected for firmware libraries, but
for a library from the IPK it means the symbols are from a different build.

## Notes

- A binary from a build before build-ids existed (any IPK older than this
  change) cannot be matched this way. Match those by the `AT_ENTRY` offset in
  the core's auxv note and the size of the `bin/spool` text mapping, and expect
  no unwinding: they have no unwind tables.
- The TV runs in Thumb mode. If a frame looks wrong, check the low bit of `pc`
  and `lr` before trusting a disassembly.
