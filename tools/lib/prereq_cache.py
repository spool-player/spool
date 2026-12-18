#!/usr/bin/env python3
"""Content-addressed store for local build prerequisites, shared by every
worktree of this repository.

An entry lives at <root>/<platform>/<component>/<key>/ and is immutable once
published. The key fingerprints every input that shapes the component: the CI
cache key for it from tools/toolchain-versions.py, the scripts that build it,
the checked-out mpv commit where mpv is part of it, and the Nix shell the
build runs in. A different input is a different key, so a worktree never
picks up a prerequisite built from other sources. Inputs that cannot be keyed
(edited mpv sources, an environment override of a pin, flag or path) make the
component uncacheable: it is built in the worktree that asked for it and
reaches no other.

The store must be on a local filesystem, owned by the user and writable by
nobody else. Its locks are flock(2) locks held through open files, which
network filesystems do not reliably provide, and anyone who can write to it
could plant an entry under a key the build trusts.

tools/lib/prereq-cache.sh does the building; this file computes keys, locks,
publishes and maintains the store. tools/prereq-cache.sh is the command line.
"""

import argparse
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import secrets
import shutil
import stat
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
SCHEMA = 1
MARKER = ".spool-prereq.json"
REFS = Path("build") / ".prereq-refs"
ABIS = ("arm64-v8a", "armeabi-v7a", "x86_64")


class Uncacheable(Exception):
    """The inputs cannot be keyed, so the caller builds in its own tree."""


def _toolchain():
    spec = importlib.util.spec_from_file_location("toolchain_versions", ROOT / "tools" / "toolchain-versions.py")
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


TOOLCHAIN = _toolchain()

# Environment variables that the prerequisite builds honour and that change
# what they produce: another source, pin, flag, tool or install location. When
# any of them is set, that platform's components are uncacheable, so a one-off
# experiment (PGO instrumentation, an FFmpeg bump under test, a sanitizer)
# stays in its worktree. tests/tools/PrereqCacheTest.py checks that every
# variable the build scripts read is either listed here or known to leave the
# output alone.
COMPILER_FLAGS = ("CFLAGS", "CXXFLAGS", "CPPFLAGS", "LDFLAGS")
OVERRIDES = {
    "linux": COMPILER_FLAGS + ("MPV_NATIVE_MANIFEST", "MPV_SRC"),
    "webos": COMPILER_FLAGS + (
        "FFMPEG_ARCHIVE", "FFMPEG_CAPABILITY_MANIFEST", "FFMPEG_DIAG_CFLAGS", "FFMPEG_PGO_MODE",
        "FFMPEG_SHA256", "FFMPEG_SRC_DIR", "FFMPEG_URL", "FFMPEG_VERSION", "HOST_WAYLAND_SCANNER",
        "QCORO_SOURCE_DIR", "QT6_HOST_PREFIX", "QT6_PREFIX", "QT_BASE_URL", "QT_MANIFEST", "QT_STATIC",
        "QT_TARGET_PREFIX", "QT_VERSION", "STREAMING_SOURCE_DIR", "TARGET_WAYLAND_SCANNER",
        "WEBOS_CROSS_FILE", "WEBOS_FFMPEG_DESTDIR", "WEBOS_NATIVE_PREFIX", "WEBOS_NATIVE_SRC_ROOT",
        "WEBOS_PGO_MODE", "WEBOS_SDK_PARENT", "WEBOS_SDK_ROOT", "WEBOS_TARGET_PREFIX",
        "WEBOS_THIRD_PARTY_MANIFEST", "WEBOS_TOOLCHAIN_ARCHIVE_SHA256", "WEBOS_TOOLCHAIN_ARCHIVE_URL",
        "WEBOS_TOOLS_ROOT", "WEBOS_TUNE_CFLAGS"),
    "android": COMPILER_FLAGS + (
        "ANDROID_DEPS_PREFIX", "ANDROID_QCORO_PREFIX", "ANDROID_THIRD_PARTY_MANIFEST", "MPV_SRC",
        "QT_ANDROID_INSTALL_ROOT", "QT_ANDROID_MANIFEST", "QT_ANDROID_PREFIX", "QT_VERSION"),
}
# An override set to this worktree's default counts as unset: the scripts
# export these themselves for the default layout.
DEFAULTS = {"MPV_SRC": "mpv", "WEBOS_SDK_ROOT": "build/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot"}
# The Nix shell sets these to store paths, which are keyed. Any other value is
# an override.
STORE_PATHS = {"linux": (), "webos": (),
               "android": ("ANDROID_HOME", "ANDROID_NDK_ROOT", "SPOOL_ANDROID_QT_HOST")}
# Every entry must come from the Nix shell, or be this worktree's own copy of
# the shared libmpv, which the #native shell puts on PKG_CONFIG_PATH.
SEARCH_PATHS = ("PKG_CONFIG_PATH", "CMAKE_PREFIX_PATH")
OWN_SEARCH_PATHS = ("build/linux-release/mpv-prefix", "build/linux-release/mpv-prefix/lib/pkgconfig")


def store_root(environ=os.environ):
    """The store directory, or None when the cache is off.

    SPOOL_PREREQ_CACHE=0 turns it off; an absolute path moves it. CI keeps its
    own Actions caches, so the store is off there unless a path is given.
    """
    value = environ.get("SPOOL_PREREQ_CACHE", "")
    if value.lower() in ("0", "off", "false", "no"):
        return None
    if value:
        if not os.path.isabs(value):
            raise SystemExit(f"error: SPOOL_PREREQ_CACHE must be an absolute path or 0, got '{value}'")
        return Path(value)
    if environ.get("CI", "").lower() in ("true", "1"):
        return None
    cache_home = environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
    return Path(cache_home) / "spool" / "prereqs"


def check_environment(platform, root, environ):
    for name in OVERRIDES[platform]:
        value = environ.get(name, "")
        if not value:
            continue
        default = DEFAULTS.get(name)
        if default and os.path.realpath(value) == os.path.realpath(root / default):
            continue
        raise Uncacheable(f"{name} is set")
    for name in STORE_PATHS[platform]:
        value = environ.get(name, "")
        if value and not value.startswith("/nix/store/"):
            raise Uncacheable(f"{name} is not a Nix store path")
    own = {os.path.join(root, path) for path in OWN_SEARCH_PATHS}
    for name in SEARCH_PATHS:
        for path in filter(None, environ.get(name, "").split(":")):
            if not path.startswith("/nix/store/") and os.path.normpath(path) not in own:
                raise Uncacheable(f"{name} includes {path}")


def mpv_revision(root):
    """The checked-out mpv commit. Local edits to tracked files make it
    uncacheable: such a build belongs to that worktree alone. So does anything
    in subprojects/, where meson finds fallback dependencies."""
    mpv = root / "mpv"
    if not (mpv / "meson.build").is_file():
        raise Uncacheable("the mpv submodule is not checked out")
    git = ["git", "-C", str(mpv)]
    revision = subprocess.check_output(git + ["rev-parse", "HEAD"], text=True).strip()
    if subprocess.run(git + ["diff", "--quiet", "HEAD", "--"], check=False).returncode != 0:
        raise Uncacheable("mpv/ has local changes")
    extra = subprocess.check_output(git + ["status", "--porcelain", "--ignored", "--untracked-files=all",
                                           "--", "subprojects"], text=True)
    if extra.strip():
        raise Uncacheable("mpv/subprojects has files git does not track")
    return revision


def _flags(value, root):
    """Setup-hook flags without the words that name the worktree: nix develop
    puts $out there, which -frandom-seed and an -rpath derive from."""
    words, kept = value.replace(str(root), "<worktree>").split(), []
    skip = False
    for index, word in enumerate(words):
        if skip:
            skip = False
        elif word.startswith("-frandom-seed="):
            pass
        elif word == "-rpath" and index + 1 < len(words) and words[index + 1].startswith("<worktree>"):
            skip = True
        else:
            kept.append(word)
    return " ".join(kept)


def nix_shell_identity(root, environ=os.environ):
    """The Nix shell: the store paths of its inputs and compiler, its hook,
    hardening and the flags its setup hooks export.

    They change exactly when flake.nix or flake.lock change what the shell
    provides, which is more precise than hashing those files: an edit to an
    unrelated app runner keeps the key. Host-built outputs link these paths,
    so they also name what the entry needs at run time.
    """
    paths = set()
    for name in ("NIX_CC", "nativeBuildInputs", "buildInputs",
                 "propagatedNativeBuildInputs", "propagatedBuildInputs"):
        paths.update(path for path in environ.get(name, "").split() if path.startswith("/nix/store/"))
    if not paths:
        raise Uncacheable("not inside the repository's Nix shell")
    lines = sorted(paths)
    lines += [f"{name}={environ.get(name, '')}" for name in ("shellHook", "NIX_HARDENING_ENABLE", "hardeningDisable")]
    lines += [f"{name}={_flags(environ.get(name, ''), root)}"
              for name in ("NIX_CFLAGS_COMPILE", "NIX_CFLAGS_LINK", "NIX_LDFLAGS")]
    return hashlib.sha256("\n".join(lines).encode()).hexdigest()[:24]


def files(root, *patterns):
    return TOOLCHAIN.fingerprint(root, files=patterns)


def ci_keys(root, revision="0" * 40):
    # The placeholder revision only feeds keys that do not involve mpv.
    return TOOLCHAIN.outputs(root, revision)


# Each component: platform, then a function of (root, environ) that returns its
# inputs. Keep the CI key in the inputs whenever CI caches the same thing, so a
# change that refreshes CI's cache refreshes this one too.
def _linux_mpv(root, environ):
    revision = mpv_revision(root)
    return {
        "ci_key_mpv": ci_keys(root, revision)["key_mpv"],
        "scripts": files(root, "tools/lib/build-common.sh", "tools/lib/prereq-cache.sh"),
        "nix_shell": nix_shell_identity(root, environ),
    }


def _webos_deps(root, environ):
    # One entry, as in CI's webos-deps cache: the SDK, whose sysroot also
    # receives OpenSSL, curl, the meson libraries and FFmpeg; host and static
    # target Qt with QCoro; and the meson cross file. They refer to each other
    # by absolute path, so they are built and kept together.
    return {
        "ci_key_webos_deps": ci_keys(root)["key_webos_deps"],
        "scripts": files(root, "tools/webos-native/pkg-config-webos.sh", "tools/lib/prereq-cache.sh"),
        "nix_shell": nix_shell_identity(root, environ),
    }


def _android_api(root, environ):
    return environ.get("ANDROID_API") or TOOLCHAIN.load(root / TOOLCHAIN.MANIFESTS / "toolchain.json")["android"]["minimumSdk"]


def _android(abi, part):
    def inputs(root, environ):
        common = {"abi": abi, "api": _android_api(root, environ), "nix_shell": nix_shell_identity(root, environ),
                  "shell_paths": {name: environ.get(name, "") for name in STORE_PATHS["android"]},
                  "scripts": files(root, "tools/lib/prereq-cache.sh")}
        if part == "deps":
            # mpv is built into the same prefix.
            keys = ci_keys(root, mpv_revision(root))
            return {**common, "ci_key_android_deps": keys["key_android_deps"], "ci_key_mpv": keys["key_mpv"]}
        if part == "qt":
            # Qt links OpenSSL and FreeType from the deps prefix. As in CI, it
            # is keyed on their sources and recipe rather than on the whole
            # prefix, so an mpv bump does not rebuild Qt.
            return {**common, "ci_key_android_qt": ci_keys(root)["key_android_qt"]}
        # QCoro: CI rebuilds it every run, so it has no CI key of its own.
        pins = TOOLCHAIN.load(root / TOOLCHAIN.MANIFESTS / "toolchain.json")
        sources = TOOLCHAIN.load(root / TOOLCHAIN.MANIFESTS / "android-third-party.json")["sources"]
        return {**common, "qt": key_for(f"android-qt-{abi}", root, environ)[2],
                "qcoro": [pins["qcoro"]["revision"], sources["qcoro"]["sha256"]],
                "recipe": files(root, "tools/android/build-apks.sh", "tools/lib/manifest-sources.sh")}
    return inputs


COMPONENTS = {
    "linux-mpv": ("linux", "mpv", _linux_mpv),
    "webos-deps": ("webos", "deps", _webos_deps),
    **{f"android-{part}-{abi}": ("android", f"{part}-{abi}", _android(abi, part))
       for abi in ABIS for part in ("deps", "qt", "qcoro")},
}
# A component built against another must use that one's store entry, which
# its key names: QCoro is cacheable only once the store's Qt is published.
REQUIRES = {f"android-qcoro-{abi}": f"android-qt-{abi}" for abi in ABIS}


def component(name):
    try:
        return COMPONENTS[name]
    except KeyError:
        raise SystemExit(f"error: unknown prerequisite '{name}' (known: {', '.join(sorted(COMPONENTS))})")


def key_for(name, root=ROOT, environ=os.environ):
    platform, label, inputs_of = component(name)
    check_environment(platform, root, environ)
    inputs = {"schema": SCHEMA, "component": name, **inputs_of(root, environ)}
    digest = hashlib.sha256(json.dumps(inputs, sort_keys=True).encode()).hexdigest()[:24]
    return platform, label, digest, inputs


def check_store(root, base):
    """Refuse a store that cannot be written or that others could write."""
    try:
        root.mkdir(mode=0o755, parents=True, exist_ok=True)
        (base / ".locks").mkdir(mode=0o755, parents=True, exist_ok=True)
        status = root.stat()
    except OSError as error:
        raise Uncacheable(f"cannot write the store at {root} ({error.strerror})")
    if status.st_uid != os.getuid() or status.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
        raise Uncacheable(f"{root} must belong to you and be writable by nobody else")
    if not (os.access(base, os.W_OK) and os.access(base / ".locks", os.W_OK)):
        raise Uncacheable(f"cannot write the store at {root}")


def locate(name, environ=os.environ):
    """(root, entry, key) for name, or None when the store is off. Raises
    Uncacheable when this worktree must build name itself."""
    root = store_root(environ)
    if root is None:
        return None
    platform, label, key, _ = key_for(name, environ=environ)
    required = REQUIRES.get(name)
    if required:
        required_platform, required_label, required_key, _ = key_for(required, environ=environ)
        if not (root / required_platform / required_label / required_key / MARKER).is_file():
            raise Uncacheable(f"{required} is not in the store")
    check_store(root, root / platform / label)
    return root, root / platform / label / key, key


def tree_digest(path):
    """Digest of every file and link under path, marker excluded. Empty
    directories are not recorded."""
    digest = hashlib.sha256()
    count = size = 0
    for current, dirs, names in os.walk(path):
        dirs.sort()
        rel_dir = os.path.relpath(current, path)
        for name in sorted(names + [d for d in dirs if os.path.islink(os.path.join(current, d))]):
            full = os.path.join(current, name)
            rel = os.path.normpath(os.path.join(rel_dir, name))
            if rel == MARKER:
                continue
            if os.path.islink(full):
                digest.update(f"L {rel} {os.readlink(full)}\n".encode())
                continue
            status = os.stat(full)
            file_hash = hashlib.sha256()
            with open(full, "rb") as handle:
                for chunk in iter(lambda: handle.read(1 << 20), b""):
                    file_hash.update(chunk)
            mode = "x" if status.st_mode & 0o111 else "-"
            digest.update(f"F {rel} {mode} {file_hash.hexdigest()}\n".encode())
            count += 1
            size += status.st_size
    return {"files": count, "bytes": size, "sha256": digest.hexdigest()}


def temporary_name(path):
    return path.with_name(f".{path.name}.{os.getpid()}.{secrets.token_hex(4)}.tmp")


def write_text(path, text):
    temporary = temporary_name(path)
    temporary.write_text(text, encoding="utf-8")
    os.replace(temporary, path)


def write_marker(entry, name, key, inputs, worktree):
    marker = {
        "component": name,
        "key": key,
        "inputs": inputs,
        "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "built_in": worktree,
        "contents": tree_digest(entry),
    }
    # The contents reach the disk before the marker that vouches for them.
    os.sync()
    write_text(Path(entry) / MARKER, json.dumps(marker, indent=2, sort_keys=True) + "\n")


def read_marker(entry):
    try:
        return json.loads((Path(entry) / MARKER).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def entries(root):
    """Published and unfinished entries: (platform, label, key, path)."""
    for platform in sorted(p for p in root.iterdir() if p.is_dir()) if root.is_dir() else ():
        for label in sorted(p for p in platform.iterdir() if p.is_dir()):
            for entry in sorted(label.iterdir()):
                if entry.is_dir() and not entry.is_symlink() and "." not in entry.name:
                    yield platform.name, label.name, entry.name, entry


def users_dir(entry):
    return entry.parent / f"{entry.name}.users"


def user_links(entry):
    users = users_dir(entry)
    return sorted(link for link in users.iterdir() if not link.name.startswith(".")) if users.is_dir() else []


def last_used(entry):
    return max([entry.stat().st_mtime] + [link.lstat().st_mtime for link in user_links(entry)])


def in_use_by(entry, platform, label):
    """Worktrees whose current build refers to this entry."""
    worktrees = []
    for link in user_links(entry):
        worktree = Path(os.readlink(link))
        ref = worktree / REFS / f"{platform}-{label}"
        try:
            if ref.read_text(encoding="utf-8").strip() == entry.name:
                worktrees.append(str(worktree))
        except OSError:
            continue
    return worktrees


def lock_path(entry):
    # Lock files are never removed: unlinking one that another process holds
    # open would let a third process lock a fresh file at the same path.
    return entry.parent / ".locks" / entry.name


def try_lock(entry, shared=False):
    lock_path(entry).parent.mkdir(parents=True, exist_ok=True)
    descriptor = os.open(lock_path(entry), os.O_RDWR | os.O_CREAT, 0o644)
    try:
        fcntl.flock(descriptor, (fcntl.LOCK_SH if shared else fcntl.LOCK_EX) | fcntl.LOCK_NB)
    except BlockingIOError:
        os.close(descriptor)
        return None
    return descriptor


def remove_entry(entry):
    shutil.rmtree(entry)
    shutil.rmtree(users_dir(entry), ignore_errors=True)


def human(size):
    for unit in ("B", "KiB", "MiB", "GiB"):
        if size < 1024 or unit == "GiB":
            return f"{size:.1f} {unit}" if unit != "B" else f"{size} B"
        size /= 1024


def command_list(args):
    root = store_root()
    if root is None:
        print("prerequisite cache is off", file=sys.stderr)
        return 0
    rows = []
    for platform, label, key, entry in entries(root):
        marker = read_marker(entry)
        rows.append({
            "entry": f"{platform}/{label}/{key}",
            "state": "ready" if marker else "unfinished",
            "bytes": marker["contents"]["bytes"] if marker else None,
            "created": marker["created"] if marker else None,
            "last_used": time.strftime("%Y-%m-%d %H:%M", time.localtime(last_used(entry))),
            "in_use_by": in_use_by(entry, platform, label),
        })
    if args.json:
        print(json.dumps(rows, indent=2))
        return 0
    print(f"store: {root}")
    for row in rows:
        size = human(row["bytes"]) if row["bytes"] is not None else "-"
        users = len(row["in_use_by"])
        print(f"{row['entry']:<48} {row['state']:<10} {size:>10}  used {row['last_used']}  worktrees {users}")
    return 0


def command_prune(args):
    """Keep the newest --keep entries of each component, plus every entry a
    worktree still uses or another process holds; remove the rest. Unfinished
    entries nobody is building are always removed."""
    root = store_root()
    if root is None:
        print("prerequisite cache is off", file=sys.stderr)
        return 0
    groups = {}
    for platform, label, key, entry in entries(root):
        if not args.only or f"{platform}/{label}" == args.only:
            groups.setdefault((platform, label), []).append(entry)
    for (platform, label), group in sorted(groups.items()):
        ready = sorted((e for e in group if read_marker(e)), key=last_used, reverse=True)
        doomed = [e for e in group if not read_marker(e)] + ready[args.keep:]
        for entry in doomed:
            name = f"{platform}/{label}/{entry.name}"
            descriptor = try_lock(entry)
            if descriptor is None:
                print(f"keep   {name} (busy)")
                continue
            try:
                users = in_use_by(entry, platform, label)
                if users:
                    print(f"keep   {name} (used by {', '.join(users)})")
                elif args.dry_run:
                    print(f"would remove {name}")
                else:
                    remove_entry(entry)
                    print(f"remove {name}")
            finally:
                os.close(descriptor)
    for platform_dir in root.iterdir() if root.is_dir() else ():
        for label_dir in platform_dir.iterdir() if platform_dir.is_dir() else ():
            if args.only and f"{platform_dir.name}/{label_dir.name}" != args.only:
                continue
            for staging in label_dir.glob(".staging-*"):
                key = staging.name.split("-")[1]
                descriptor = try_lock(label_dir / key)
                if descriptor is not None:
                    if not args.dry_run:
                        shutil.rmtree(staging, ignore_errors=True)
                    os.close(descriptor)
    ready = [marker for _, _, _, entry in entries(root) if (marker := read_marker(entry))]
    total = sum(marker["contents"]["bytes"] for marker in ready)
    print(f"store: {len(ready)} entries, {human(total)} in {root}")
    return 0


def command_verify(args):
    """Recompute each ready entry's contents digest. An entry that changed
    after it was published was written by something that should only read it."""
    root = store_root()
    if root is None:
        print("prerequisite cache is off", file=sys.stderr)
        return 0
    bad = 0
    for platform, label, key, entry in entries(root):
        name = f"{platform}/{label}/{key}"
        if args.entries and name not in args.entries:
            continue
        marker = read_marker(entry)
        if marker is None:
            print(f"unfinished {name}")
            continue
        if tree_digest(entry) == marker["contents"]:
            print(f"ok         {name}")
            continue
        bad += 1
        print(f"MODIFIED   {name}")
        if args.delete_bad:
            descriptor = try_lock(entry)
            if descriptor is None:
                print("           left in place: busy")
                continue
            remove_entry(entry)
            os.close(descriptor)
            print("           removed")
    return 1 if bad and not args.delete_bad else 0


def command_locate(args):
    """Print root, entry and key on three lines; exit 3 with the reason on
    stderr when the store is off or the inputs cannot be keyed."""
    try:
        found = locate(args.component)
    except Uncacheable as reason:
        print(f"prereq-cache: {args.component}: {reason}; building it in this worktree", file=sys.stderr)
        return 3
    if found is None:
        return 3
    print("\n".join(map(str, found)))
    return 0


def command_path(args):
    """Print the published entry for the current inputs; exit 3 without one."""
    try:
        found = locate(args.component)
    except Uncacheable as reason:
        print(f"prereq-cache: {args.component}: {reason}", file=sys.stderr)
        return 3
    if found is None or not (found[1] / MARKER).is_file():
        return 3
    print(found[1])
    return 0


def command_inputs(args):
    try:
        platform, label, key, inputs = key_for(args.component)
    except Uncacheable as reason:
        print(f"uncacheable: {reason}", file=sys.stderr)
        return 3
    print(json.dumps({"entry": f"{platform}/{label}/{key}", "inputs": inputs}, indent=2, sort_keys=True))
    return 0


def command_flock(args):
    """Lock a descriptor the calling shell opened. flock(2) locks belong to
    the open file, so the shell keeps holding the lock after this exits."""
    flags = fcntl.LOCK_SH if args.shared else fcntl.LOCK_EX
    try:
        fcntl.flock(args.fd, flags | fcntl.LOCK_NB)
        return 0
    except BlockingIOError:
        if args.try_only:
            return 1
    print(f"prereq-cache: waiting for {args.what or 'another build'} to finish", file=sys.stderr)
    fcntl.flock(args.fd, flags)
    return 0


def command_mark(args):
    """Seal a finished build. With --publish, the build sits in a staging
    directory and one rename moves it, marker and all, to its entry."""
    try:
        _, _, key, inputs = key_for(args.component)
    except Uncacheable as reason:
        raise SystemExit(f"error: {args.component} became uncacheable during its build ({reason}); "
                         "not publishing it")
    if key != args.key:
        raise SystemExit(f"error: {args.component} inputs changed during its build ({args.key} -> {key}); "
                         "not publishing it")
    write_marker(args.dir, args.component, key, inputs, args.worktree)
    if args.publish:
        os.rename(args.dir, args.publish)
    return 0


def command_use(args):
    """Record that a worktree now builds against an entry: prune keeps it
    while that worktree's ref still names it."""
    entry = Path(args.entry)
    worktree = Path(args.worktree).resolve()
    platform, label = entry.parent.parent.name, entry.parent.name
    refs = worktree / REFS
    refs.mkdir(parents=True, exist_ok=True)
    # One at a time per worktree: a shell hook and a build can both get here.
    with open(refs / ".lock", "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        write_text(refs / f"{platform}-{label}", entry.name + "\n")
        users = users_dir(entry)
        users.mkdir(exist_ok=True)
        link = users / hashlib.sha256(str(worktree).encode()).hexdigest()[:16]
        temporary = temporary_name(link)
        temporary.symlink_to(worktree)
        os.replace(temporary, link)
        if args.sync:
            sync_tree(entry, Path(args.sync))
    return 0


def same_contents(first, second):
    if first.stat().st_size != second.stat().st_size:
        return False
    with open(first, "rb") as a, open(second, "rb") as b:
        while True:
            chunk = a.read(1 << 20)
            if chunk != b.read(1 << 20):
                return False
            if not chunk:
                return True


def sync_tree(entry, dest):
    """Make dest a private copy of entry. A file whose contents differ is
    replaced, and so gets a fresh mtime; an identical file keeps its own. Build
    tools compare mtimes, so they rebuild exactly what includes or links a
    changed header or library, as when mpv installed into the tree itself."""
    if dest.is_symlink() or dest.is_file():
        dest.unlink()
    dest.mkdir(parents=True, exist_ok=True)
    wanted = set()
    for current, dirs, names in os.walk(entry):
        rel_dir = Path(current).relative_to(entry)
        for name in sorted(dirs):
            source = Path(current) / name
            if source.is_symlink():
                names.append(name)
                continue
            target = dest / rel_dir / name
            if target.is_symlink() or target.is_file():
                target.unlink()
            target.mkdir(exist_ok=True)
            wanted.add(rel_dir / name)
        dirs[:] = [d for d in dirs if not (Path(current) / d).is_symlink()]
        for name in names:
            rel = rel_dir / name
            if rel == Path(MARKER):
                continue
            wanted.add(rel)
            source, target = entry / rel, dest / rel
            if target.is_dir() and not target.is_symlink():
                shutil.rmtree(target)
            if source.is_symlink():
                if target.is_symlink() and os.readlink(target) == os.readlink(source):
                    continue
                temporary = temporary_name(target)
                temporary.symlink_to(os.readlink(source))
            else:
                if target.is_file() and not target.is_symlink() and same_contents(source, target):
                    continue
                temporary = temporary_name(target)
                shutil.copyfile(source, temporary)
                os.chmod(temporary, stat.S_IMODE(source.stat().st_mode))
            os.replace(temporary, target)
    for current, dirs, names in os.walk(dest, topdown=False):
        rel_dir = Path(current).relative_to(dest)
        for name in names + [d for d in dirs if (Path(current) / d).is_symlink()]:
            if rel_dir / name not in wanted:
                (Path(current) / name).unlink()
        for name in dirs:
            path = Path(current) / name
            if not path.is_symlink() and rel_dir / name not in wanted:
                shutil.rmtree(path)


def non_negative(value):
    number = int(value)
    if number < 0:
        raise argparse.ArgumentTypeError("must be 0 or more")
    return number


def main(argv=None):
    parser = argparse.ArgumentParser(prog="prereq-cache", description=(__doc__ or "").split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    listing = commands.add_parser("list", help="show entries, sizes and the worktrees using them")
    listing.add_argument("--json", action="store_true")
    listing.set_defaults(run=command_list)
    prune = commands.add_parser("prune", help="remove old entries no worktree uses")
    prune.add_argument("--keep", type=non_negative, default=2,
                       help="newest entries to keep per component (default 2)")
    prune.add_argument("--only", metavar="PLATFORM/COMPONENT", help="prune one component's entries")
    prune.add_argument("--dry-run", action="store_true")
    prune.set_defaults(run=command_prune)
    verify = commands.add_parser("verify", help="check that published entries are unchanged")
    verify.add_argument("entries", nargs="*", help="platform/component/key (default: all)")
    verify.add_argument("--delete-bad", action="store_true", help="remove entries that changed")
    verify.set_defaults(run=command_verify)
    for name, run, text in (("inputs", command_inputs, "print a component's key inputs"),
                            ("path", command_path, "print a component's published entry for this worktree"),
                            ("locate", command_locate, argparse.SUPPRESS)):
        sub = commands.add_parser(name, help=text)
        sub.add_argument("component", choices=sorted(COMPONENTS))
        sub.set_defaults(run=run)
    lock = commands.add_parser("flock")
    lock.add_argument("fd", type=int)
    lock.add_argument("--shared", action="store_true")
    lock.add_argument("--try", dest="try_only", action="store_true")
    lock.add_argument("--what", default="")
    lock.set_defaults(run=command_flock)
    mark = commands.add_parser("mark")
    mark.add_argument("component")
    mark.add_argument("key")
    mark.add_argument("dir")
    mark.add_argument("worktree")
    mark.add_argument("--publish", metavar="ENTRY")
    mark.set_defaults(run=command_mark)
    use = commands.add_parser("use")
    use.add_argument("entry")
    use.add_argument("worktree")
    use.add_argument("--sync", metavar="PATH", help="also make PATH a copy of the entry")
    use.set_defaults(run=command_use)
    args = parser.parse_args(argv)
    return args.run(args)


if __name__ == "__main__":
    sys.exit(main())
