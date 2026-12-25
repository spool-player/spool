#!/usr/bin/env python3
"""Build, check and describe Spool provider packages (.szo, manifest format 3).

  spool-provider.py build DIR [--output FILE]     deterministic package from a provider checkout
  spool-provider.py validate FILE                 the same checks Spool runs before installing
  spool-provider.py feed FILE --url URL           the store/feed entry for a published package
        [--notes TEXT]                            ... with one plain sentence about what changed

A package holds manifest.json, LICENSE/NOTICE, the icon, and the logic/, ui/ and
assets/ directories. Nothing in it is executed by these checks.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import pathlib
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from typing import NoReturn

MAX_ARCHIVE = 16 * 1024 * 1024
MAX_EXPANDED = 32 * 1024 * 1024
MAX_FILE = 8 * 1024 * 1024
MAX_FILES = 512
# Bound archive metadata as well as file payloads. Allow directory headers and
# ustar record padding without letting ignored members expand without a limit.
MAX_MEMBERS = 2 * MAX_FILES
MAX_TAR = MAX_EXPANDED + MAX_MEMBERS * 1024 + tarfile.RECORDSIZE
EXTENSIONS = {".mjs", ".js", ".qml", ".json", ".png", ".jpg", ".svg", ".webp", ".ttf", ".otf", ".txt", ".md", ".map"}
QML_IMPORTS = {"QtQuick", "QtQuick.Layouts", "QtQuick.Controls", "QtQml", "QtQml.Models", "Spool"}
CAPABILITIES = {"search", "userState", "reporting", "segments", "streamQuality", "trickplay", "discovery",
                "groupPlayback", "remoteControl", "speedTest", "downloads", "downloadTranscode",
                "artworkOwners", "suggestions", "playbackPreferences", "settingsStorage", "itemActions",
                "collectionEditing", "playbackQueueReporting", "remoteTargets", "httpMetadata",
                "originGrants", "lanProbe", "accountActivation", "liveTv"}
MAX_OPTIONAL_CAPABILITIES = 64
UI_ROLES = {"login", "settings", "picker"}
ROOTS = ("manifest.json", "LICENSE", "NOTICE", "logic", "ui", "assets")
NATIVE_MAGIC = (b"\x7fELF", b"MZ", b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\0asm")
ID = re.compile(r"[a-z][a-z0-9]*(?:[.-][a-z0-9]+)+")
CAPABILITY = re.compile(r"[a-z][A-Za-z0-9]{0,47}")
VERSION = re.compile(r"\d+\.\d+\.\d+(?:-[0-9A-Za-z.]+)?")
# Qt's garbage collector leaves dead entries in these, and the next lookup would
# crash all of Spool, so the engines that run providers do not have them. A page's
# WorkerScript would start an engine Spool cannot prepare.
UNAVAILABLE = re.compile(r"\b(?:WeakSet|WeakMap|WeakRef|FinalizationRegistry|WorkerScript)\b")
COMMENT_OR_STRING = re.compile(r"""//[^\n]*|/\*.*?(?:\*/|\Z)|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*'|`(?:\\.|[^`\\])*`""",
                               re.DOTALL)


def fail(message: str) -> NoReturn:
    raise ValueError(message)


def valid_path(name: str) -> bool:
    parts = name.split("/")
    suffix = pathlib.PurePosixPath(name).suffix.lower()
    return (0 < len(name) <= 200 and "\\" not in name and ":" not in name
            and all(part and not part.startswith(".") and not part.endswith(" ") for part in parts)
            and (suffix in EXTENSIONS or parts[-1] in {"LICENSE", "NOTICE"}))


def unavailable_names(name: str, data: bytes) -> list[str]:
    """Where a script or page uses something its engine lacks. Comments may name it; strings may not (global['WeakMap'])."""
    code = COMMENT_OR_STRING.sub(lambda match: re.sub(r"[^\n]", " ", match[0]) if match[0].startswith("/") else match[0],
                                 data.decode("utf-8", "replace"))
    return [f"{name}:{code.count(chr(10), 0, match.start()) + 1}: {match[0]}" for match in UNAVAILABLE.finditer(code)]


def validate(files: dict[str, bytes]) -> dict:
    if not files or len(files) > MAX_FILES or sum(map(len, files.values())) > MAX_EXPANDED:
        fail("package is empty or too large")
    folded = set()
    for name, data in files.items():
        if not valid_path(name):
            fail(f"forbidden path: {name}")
        if name.casefold() in folded:
            fail(f"case-colliding path: {name}")
        folded.add(name.casefold())
        if len(data) > MAX_FILE or data.startswith(NATIVE_MAGIC):
            fail(f"oversized or native file: {name}")
    try:
        manifest = json.loads(files["manifest.json"])
    except (KeyError, ValueError):
        fail("manifest.json is missing or not JSON")
    if (not isinstance(manifest, dict) or type(manifest.get("format")) not in (int, float)
            or manifest["format"] != 3):
        fail("manifest must declare format 3")
    if "api" in manifest or "extensions" in manifest:
        fail("manifest.api and manifest.extensions are not part of format 3")
    for key in ("id", "name", "version", "entry"):
        if not isinstance(manifest.get(key), str) or not manifest[key].strip():
            fail(f"manifest.{key} is required")
    if not ID.fullmatch(manifest["id"]) or len(manifest["id"]) > 128:
        fail("manifest.id must look like publisher.name")
    if not VERSION.fullmatch(manifest["version"]):
        fail("manifest.version must be semantic (1.2.3 or 1.2.3-beta.1)")
    summary = manifest.get("summary", "")
    if not isinstance(summary, str):
        fail("manifest.summary must be a string")
    if len(manifest["name"]) > 64 or len(summary) > 120:
        fail("name is limited to 64 characters and summary to 120")
    if not manifest["entry"].endswith(".mjs") or manifest["entry"] not in files:
        fail("manifest.entry must name a packaged .mjs module")
    if "icon" in manifest and not isinstance(manifest["icon"], str):
        fail("manifest.icon must be a string")
    if manifest.get("icon") and manifest["icon"] not in files:
        fail("manifest.icon names a missing file")
    ui = manifest.get("ui", {})
    if not isinstance(ui, dict) or not set(ui) <= UI_ROLES:
        fail(f"manifest.ui roles are {sorted(UI_ROLES)}")
    for role, path in ui.items():
        if not isinstance(path, str) or path not in files or not path.endswith(".qml"):
            fail(f"manifest.ui.{role} names a missing QML file")
    capabilities = manifest.get("capabilities")
    if not isinstance(capabilities, list) or len(capabilities) > len(CAPABILITIES):
        fail(f"manifest.capabilities must be an array with at most {len(CAPABILITIES)} declarations")
    declared = set()
    for capability in capabilities:
        if not isinstance(capability, str) or capability not in CAPABILITIES:
            fail("manifest.capabilities must contain only known capability names")
        if capability in declared:
            fail(f"duplicate capability: {capability}")
        declared.add(capability)
    # A name only a newer Spool knows is fine here: older hosts ignore it.
    optional = manifest.get("optionalCapabilities", [])
    if not isinstance(optional, list) or len(optional) > MAX_OPTIONAL_CAPABILITIES:
        fail(f"manifest.optionalCapabilities must be an array of at most {MAX_OPTIONAL_CAPABILITIES} names")
    for capability in optional:
        if not isinstance(capability, str) or not CAPABILITY.fullmatch(capability):
            fail("manifest.optionalCapabilities names must match [a-z][A-Za-z0-9]{0,47}")
        if capability in declared:
            fail(f"duplicate capability: {capability}")
        declared.add(capability)
    origins = manifest.get("origins", [])
    if not isinstance(origins, list):
        fail("manifest.origins must be an array of strings")
    for origin in origins:
        if not isinstance(origin, str) or (origin != "*" and not re.fullmatch(r"https?://[^/\s]+", origin)):
            fail(f"origins are scheme://host[:port] or *: {origin}")
    for name, data in files.items():
        if name.endswith(".qml"):
            imports = set(re.findall(r"^\s*import\s+([A-Za-z][\w.]*)", data.decode("utf-8"), re.MULTILINE))
            if not imports <= QML_IMPORTS:
                fail(f"{name} imports modules Spool does not provide: {sorted(imports - QML_IMPORTS)}")
    unavailable = [use for name, data in sorted(files.items())
                   if name.lower().endswith((".mjs", ".js", ".qml")) for use in unavailable_names(name, data)]
    if unavailable:
        fail(f"not available to providers: {', '.join(unavailable)}")
    return manifest


def compress(data: bytes) -> bytes:
    try:
        from compression import zstd  # Python 3.14+
        return zstd.compress(data, level=19)
    except ImportError:
        pass
    if not shutil.which("zstd"):
        fail("needs Python 3.14 or the zstd command")
    return subprocess.run(["zstd", "-19", "-q", "-c", f"--stream-size={len(data)}"], input=data,
                          capture_output=True, check=True).stdout


def read_bounded(stream, maximum: int, description: str) -> bytes:
    data = stream.read(maximum + 1)
    if len(data) > maximum:
        fail(f"{description} exceeds its size limit")
    return data


def decompress(data: bytes) -> bytes:
    try:
        from compression import zstd
    except ImportError:
        zstd = None
    if zstd is not None:
        try:
            with zstd.open(io.BytesIO(data), "rb", options={zstd.DecompressionParameter.window_log_max: 26}) as stream:
                return read_bounded(stream, MAX_TAR, "expanded archive")
        except (zstd.ZstdError, EOFError) as error:
            fail(f"invalid zstd archive: {error}")
    if not shutil.which("zstd"):
        fail("needs Python 3.14 or the zstd command")
    # A file-backed stdin avoids deadlock between a full compressed-input pipe
    # and the bounded output reader. Never collect unlimited subprocess output.
    with tempfile.TemporaryFile() as source:
        source.write(data)
        source.seek(0)
        with subprocess.Popen(["zstd", "-d", "-q", "-c", "--memory=64MB"], stdin=source,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as decoder:
            try:
                expanded = read_bounded(decoder.stdout, MAX_TAR, "expanded archive")
                if decoder.wait() != 0:
                    fail("invalid zstd archive")
                return expanded
            finally:
                if decoder.poll() is None:
                    decoder.kill()
                    decoder.wait()


def read(path: pathlib.Path) -> tuple[dict, dict[str, bytes]]:
    with path.open("rb") as source:
        data = read_bounded(source, MAX_ARCHIVE, "archive")
    files = {}
    expanded_size = 0
    folded = set()
    with tarfile.open(fileobj=io.BytesIO(decompress(data)), mode="r:") as archive:
        for count, member in enumerate(archive, 1):
            if count > MAX_MEMBERS:
                fail("archive has too many members")
            if member.isdir():
                continue
            if not member.isfile() or member.issparse():
                fail(f"links and special files are not allowed: {member.name}")
            name = member.name.removeprefix("./")
            if not valid_path(name):
                fail(f"forbidden path: {name}")
            if name.casefold() in folded:
                fail(f"duplicate or case-colliding path: {name}")
            if member.size < 0 or member.size > MAX_FILE:
                fail(f"oversized file: {name}")
            expanded_size += member.size
            if len(files) >= MAX_FILES or expanded_size > MAX_EXPANDED:
                fail("package is too large")
            folded.add(name.casefold())
            with archive.extractfile(member) as stream:
                files[name] = stream.read(member.size)
            if len(files[name]) != member.size:
                fail(f"truncated file: {name}")
    return validate(files), files


def collect(source: pathlib.Path) -> dict[str, bytes]:
    files = {}
    expanded_size = 0
    for root in ROOTS:
        path = source / root
        if path.is_symlink():
            fail(f"symlinks are not allowed: {path}")
        for entry in [path] if path.is_file() else path.rglob("*") if path.is_dir() else []:
            if entry.is_symlink():
                fail(f"symlinks are not allowed: {entry}")
            if entry.is_file():
                if len(files) >= MAX_FILES:
                    fail("package has too many files")
                with entry.open("rb") as stream:
                    data = read_bounded(stream, min(MAX_FILE, MAX_EXPANDED - expanded_size), str(entry))
                expanded_size += len(data)
                files[entry.relative_to(source).as_posix()] = data
    return files


def build(source: pathlib.Path, output: pathlib.Path | None) -> pathlib.Path:
    files = collect(source)
    manifest = validate(files)
    tar = io.BytesIO()
    with tarfile.open(fileobj=tar, mode="w:", format=tarfile.USTAR_FORMAT) as archive:
        for name, data in sorted(files.items()):
            info = tarfile.TarInfo(name)
            info.size, info.mode, info.mtime = len(data), 0o644, 0
            archive.addfile(info, io.BytesIO(data))
    output = output or source / "dist" / f"{manifest['id']}-{manifest['version']}.szo"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(compress(tar.getvalue()))
    read(output)
    return output


MAX_NOTES = 300


def release_notes(text: str) -> str:
    """Spool shows notes verbatim, so they are plain text on one line."""
    notes = text.strip()
    # The app counts UTF-16 units, so a character outside the basic plane counts twice.
    if not notes or len(notes.encode("utf-16-le")) // 2 > MAX_NOTES:
        raise ValueError(f"--notes must be 1 to {MAX_NOTES} characters")
    if any(ord(c) < 0x20 or 0x7f <= ord(c) < 0xa0 for c in notes) or "://" in notes:
        raise ValueError("--notes must be one line of plain text without links")
    return notes


def feed(path: pathlib.Path, url: str, notes: str | None = None) -> dict:
    manifest, _ = read(path)
    with path.open("rb") as source:
        data = read_bounded(source, MAX_ARCHIVE, "archive")
    entry = {key: manifest[key] for key in ("format", "id", "name", "version", "summary", "publisher", "homepage")
             if manifest.get(key)}
    entry.update(url=url, size=len(data), sha256=hashlib.sha256(data).hexdigest())
    if notes is not None:
        entry["notes"] = release_notes(notes)
    return entry


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("build", "validate", "feed"))
    parser.add_argument("path", type=pathlib.Path)
    parser.add_argument("--output", type=pathlib.Path)
    parser.add_argument("--url")
    parser.add_argument("--notes", help="feed: what changed, one plain sentence (at most 300 characters)")
    args = parser.parse_args()
    if args.command == "build":
        print(build(args.path, args.output))
    elif args.command == "validate":
        manifest, _ = read(args.path)
        print(f"{manifest['id']} {manifest['version']} ok")
    else:
        if not args.url:
            parser.error("feed needs --url, the address the package is downloaded from")
        print(json.dumps(feed(args.path, args.url, args.notes), indent=2))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError, tarfile.TarError, subprocess.CalledProcessError) as error:
        print(f"spool-provider: {error}", file=sys.stderr)
        raise SystemExit(1)
