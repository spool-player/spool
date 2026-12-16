#!/usr/bin/env python3
"""Content-addressed store for local build prerequisites, shared by every
worktree of this repository.

An entry lives at <root>/<platform>/<component>/<key>/ and is immutable once
published. The key fingerprints every input that shapes the component: the CI
cache key for it from tools/toolchain-versions.py, the scripts that build it,
the checked-out mpv commit where mpv is part of it, and the Nix shell the
build runs in. A different input is a different key, so a worktree never
picks up a prerequisite built from other sources.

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
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
SCHEMA = 1
MARKER = ".spool-prereq.json"
REFS = Path("build") / ".prereq-refs"


class Uncacheable(Exception):
    """The inputs cannot be keyed, so the caller builds in its own tree."""


def _toolchain():
    spec = importlib.util.spec_from_file_location("toolchain_versions", ROOT / "tools" / "toolchain-versions.py")
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


TOOLCHAIN = _toolchain()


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


def mpv_revision(root):
    """The checked-out mpv commit. Local edits to tracked files make it
    uncacheable: such a build belongs to that worktree alone."""
    mpv = root / "mpv"
    if not (mpv / "meson.build").is_file():
        raise Uncacheable("the mpv submodule is not checked out")
    git = ["git", "-C", str(mpv)]
    revision = subprocess.check_output(git + ["rev-parse", "HEAD"], text=True).strip()
    if subprocess.run(git + ["diff", "--quiet", "HEAD", "--"], check=False).returncode != 0:
        raise Uncacheable("mpv/ has local changes")
    return revision


def nix_shell_identity(environ=os.environ):
    """The store paths of the Nix shell's inputs and compiler.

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
    return hashlib.sha256("\n".join(sorted(paths)).encode()).hexdigest()[:24]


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
        "nix_shell": nix_shell_identity(environ),
    }


def _webos_deps(root, environ):
    # One entry, as in CI's webos-deps cache: the SDK, whose sysroot also
    # receives OpenSSL, curl, the meson libraries and FFmpeg; host and static
    # target Qt with QCoro; and the meson cross file. They refer to each other
    # by absolute path, so they are built and kept together.
    return {
        "ci_key_webos_deps": ci_keys(root)["key_webos_deps"],
        "scripts": files(root, "tools/webos-native/pkg-config-webos.sh", "tools/lib/prereq-cache.sh"),
        "toolchain_override": environ.get("WEBOS_TOOLCHAIN_ARCHIVE_SHA256", ""),
        "nix_shell": nix_shell_identity(environ),
    }


def _android_api(root, environ):
    return environ.get("ANDROID_API") or TOOLCHAIN.load(root / TOOLCHAIN.MANIFESTS / "toolchain.json")["android"]["minimumSdk"]


def _android(abi, part):
    def inputs(root, environ):
        common = {"abi": abi, "api": _android_api(root, environ), "nix_shell": nix_shell_identity(environ),
                  "scripts": files(root, "tools/lib/prereq-cache.sh")}
        if part == "deps":
            # mpv is built into the same prefix.
            keys = ci_keys(root, mpv_revision(root))
            return {**common, "ci_key_android_deps": keys["key_android_deps"], "ci_key_mpv": keys["key_mpv"]}
        if part == "qt":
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
       for abi in ("arm64-v8a", "armeabi-v7a", "x86_64") for part in ("deps", "qt", "qcoro")},
}


def component(name):
    try:
        return COMPONENTS[name]
    except KeyError:
        raise SystemExit(f"error: unknown prerequisite '{name}' (known: {', '.join(sorted(COMPONENTS))})")


def key_for(name, root=ROOT, environ=os.environ):
    platform, label, inputs_of = component(name)
    inputs = {"schema": SCHEMA, "component": name, **inputs_of(root, environ)}
    digest = hashlib.sha256(json.dumps(inputs, sort_keys=True).encode()).hexdigest()[:24]
    return platform, label, digest, inputs


def tree_digest(path):
    """Digest of every file, link and directory under path, marker excluded."""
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
            stat = os.stat(full)
            file_hash = hashlib.sha256()
            with open(full, "rb") as handle:
                for chunk in iter(lambda: handle.read(1 << 20), b""):
                    file_hash.update(chunk)
            mode = "x" if stat.st_mode & 0o111 else "-"
            digest.update(f"F {rel} {mode} {file_hash.hexdigest()}\n".encode())
            count += 1
            size += stat.st_size
    return {"files": count, "bytes": size, "sha256": digest.hexdigest()}


def write_marker(entry, name, key, inputs, worktree):
    marker = {
        "component": name,
        "key": key,
        "inputs": inputs,
        "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "built_in": worktree,
        "contents": tree_digest(entry),
    }
    temporary = Path(entry) / f".{MARKER}.tmp"
    temporary.write_text(json.dumps(marker, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(temporary, Path(entry) / MARKER)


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


def last_used(entry):
    times = [entry.stat().st_mtime]
    users = users_dir(entry)
    if users.is_dir():
        times += [link.lstat().st_mtime for link in users.iterdir()]
    return max(times)


def in_use_by(entry, platform, label):
    """Worktrees whose current build refers to this entry."""
    users = users_dir(entry)
    worktrees = []
    for link in sorted(users.iterdir()) if users.is_dir() else ():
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
            for staging in label_dir.glob(".staging-*"):
                key = staging.name.split("-")[1]
                descriptor = try_lock(label_dir / key)
                if descriptor is not None:
                    if not args.dry_run:
                        shutil.rmtree(staging, ignore_errors=True)
                    os.close(descriptor)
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
    root = store_root()
    if root is None:
        return 3
    try:
        platform, label, key, _ = key_for(args.component)
    except Uncacheable as reason:
        print(f"prereq-cache: {args.component}: {reason}; building it in this worktree", file=sys.stderr)
        return 3
    print(root)
    print(root / platform / label / key)
    print(key)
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
    _, _, key, inputs = key_for(args.component)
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
    temporary = refs / f".{platform}-{label}.tmp"
    temporary.write_text(entry.name + "\n", encoding="utf-8")
    os.replace(temporary, refs / f"{platform}-{label}")
    users = users_dir(entry)
    users.mkdir(exist_ok=True)
    link = users / hashlib.sha256(str(worktree).encode()).hexdigest()[:16]
    temporary_link = users / f".{link.name}.tmp"
    temporary_link.unlink(missing_ok=True)
    temporary_link.symlink_to(worktree)
    os.replace(temporary_link, link)
    if args.link:
        point_link(Path(args.link), entry)
    return 0


def point_link(path, entry):
    """Make path a symlink to entry. A real directory there is this
    worktree's own earlier build output; it is replaced."""
    if path.is_symlink() and os.readlink(path) == str(entry):
        return
    if path.is_dir() and not path.is_symlink():
        shutil.rmtree(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f".{path.name}.tmp")
    temporary.unlink(missing_ok=True)
    temporary.symlink_to(entry)
    os.replace(temporary, path)


def main(argv=None):
    parser = argparse.ArgumentParser(prog="prereq-cache", description=(__doc__ or "").split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    listing = commands.add_parser("list", help="show entries, sizes and the worktrees using them")
    listing.add_argument("--json", action="store_true")
    listing.set_defaults(run=command_list)
    prune = commands.add_parser("prune", help="remove old entries no worktree uses")
    prune.add_argument("--keep", type=int, default=2, help="newest entries to keep per component (default 2)")
    prune.add_argument("--dry-run", action="store_true")
    prune.set_defaults(run=command_prune)
    verify = commands.add_parser("verify", help="check that published entries are unchanged")
    verify.add_argument("entries", nargs="*", help="platform/component/key (default: all)")
    verify.add_argument("--delete-bad", action="store_true", help="remove entries that changed")
    verify.set_defaults(run=command_verify)
    for name, run, text in (("inputs", command_inputs, "print a component's key inputs"),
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
    use.add_argument("--link", help="also point this path at the entry")
    use.set_defaults(run=command_use)
    args = parser.parse_args(argv)
    return args.run(args)


if __name__ == "__main__":
    sys.exit(main())
