#!/usr/bin/env python3
"""spool-chain-check accepts only valid, canonical chain files named after their slug."""
import json
import pathlib
import subprocess
import sys
import tempfile

checker = sys.argv[1]
GOOD = {
    "format": 1, "slug": "quiet-evening", "use": "night", "licence": "CC0-1.0",
    "name": "Quiet evening", "description": "Gentle compression.", "tags": ["night"],
    "chain": "acompressor=threshold=0.1:ratio=2:attack=20:release=400:makeup=1.5",
    "finalizer": "alimiter=limit=0.9:attack=5:release=50",
}


def run(*args):
    return subprocess.run([checker, *map(str, args)], capture_output=True, text=True, timeout=30)


def write(directory, name, value):
    path = pathlib.Path(directory) / name
    path.write_text(value if isinstance(value, str) else json.dumps(value), newline="\n")  # as in the repository, on Windows too
    return path


with tempfile.TemporaryDirectory() as directory:
    drafts = pathlib.Path(directory) / "drafts"
    drafts.mkdir()
    draft = write(drafts, "quiet-evening.json", GOOD)
    canonical = run("--canonical", draft)
    assert canonical.returncode == 0, canonical.stderr
    good = write(directory, "quiet-evening.json", canonical.stdout)
    result = run(good)
    assert result.returncode == 0, result.stdout
    report = json.loads(result.stdout)
    assert report["ok"] and report["requires"] == ["acompressor", "alimiter"] and report["steps"] == 2, report
    assert "acompressor" in report["graphs"]["stereo"], report

    assert run(draft).returncode == 1, "a compact file is not canonical"
    renamed = write(directory, "other-name.json", canonical.stdout)
    assert "slug" in json.loads(run(renamed).stdout)["error"]

    bad = {
        "unknown key": dict(GOOD, deviceId="abc"),
        "wrong licence": dict(GOOD, licence="MIT"),
        "bad use": dict(GOOD, use="party"),
        "bad slug": dict(GOOD, slug="Quiet_Evening"),
        "file-backed filter": dict(GOOD, chain="amovie=/etc/passwd"),
        "out of range": dict(GOOD, chain="volume=volume=99"),
        "empty chain": dict(GOOD, chain=""),
        "old format": dict(GOOD, format=2),
    }
    for label, value in bad.items():
        path = write(directory, f"{value['slug']}.json", value)
        outcome = run(path)
        assert outcome.returncode == 1 and not json.loads(outcome.stdout)["ok"], label
    assert run(write(directory, "big.json", " " * 20000)).returncode == 1, "oversized files fail"
    assert run(good, renamed).returncode == 1, "one failing file fails the run"
print("spool-chain-check accepts only valid canonical chain files")
