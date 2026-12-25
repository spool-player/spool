#!/usr/bin/env python3
"""Unit tests for tools/profile-native.py validation, load guard, and paired A/B math."""

from __future__ import annotations

import hashlib
import importlib.util
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/profile-native.py"
SPEC = importlib.util.spec_from_file_location("profile_native", SCRIPT)
PROFILE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PROFILE)


def test_profile_seeding_and_servers() -> None:
    with PROFILE.cards_fixture_servers() as servers:
        assert len(servers) == 2
        with urllib.request.urlopen(f"{servers[0][3]}/Items/m-000/Images/Primary?tag=p-m-000", timeout=5) as resp:
            assert resp.status == 200 and resp.read().startswith(b"\x89PNG\r\n\x1a\n")
        with tempfile.TemporaryDirectory(prefix="sp-test-", dir="/tmp") as tmp:
            data_dir, cred_dir = Path(tmp) / "d", Path(tmp) / "c"
            PROFILE.seed_cards_profile(data_dir, cred_dir, servers)
            with sqlite3.connect(data_dir / "state.sqlite") as conn:
                assert conn.execute("PRAGMA user_version").fetchone()[0] == 3
                envelope = json.loads(
                    conn.execute("SELECT value FROM kv WHERE key = 'providers/accounts/2'").fetchone()[0])
            assert envelope["format"] == 2 and len(envelope["accounts"]) == 2
            for acc in envelope["accounts"]:
                cred = cred_dir / hashlib.sha256(acc["id"].encode()).hexdigest()
                assert json.loads(cred.read_text())["server"] == acc["origins"][0]


def test_cards_validation_and_row_walk_summary() -> None:
    frames = [{"row": r, "first": True, "frameMs": 10.0 + r * 0.2, "keyToSwapMs": 10.0 + r * 0.2, "activeMs": 7.0}
              for r in range(1, 31)]
    # Follow-up poster-upload swaps increase total frame count past row count.
    frames.append({"row": 5, "first": False, "frameMs": 19.5, "activeMs": 14.0})
    steps = [{"row": r, "direction": "down", "indexBefore": (r - 1) * 8, "indexAfter": r * 8,
              "moved": True, "guiCpuMs": 2.0, "itemsCreated": 1, "itemsDestroyed": 0}
             for r in range(1, 31)]
    good = {
        "samples": [{"routeTo": r, "requestToSampleMs": 40.0, "delegatesTotal": 18}
                    for r in ("home", "libraryGrid", "search")],
        "rowWalk": {"rows": 30, "startIndex": 0, "endIndex": 240, "delegatesCreated": 90,
                    "frameSamples": frames, "rowSteps": steps},
    }
    PROFILE.validate_cards_report(good, cold=True, scroll_rows=30)
    walk = PROFILE.summarise_row_walk(good["rowWalk"])
    assert walk["frames"] == 31 and walk["framesOver16_7ms"] == 1
    assert walk["medianKeyToSwapMs"] < walk["p95FrameMs"]
    assert walk["totalItemsCreated"] == 30 and walk["totalRowCpuMs"] == 60.0

    # Down-and-up scroll validation: up rows must decrease currentIndex.
    up_frames = frames + [{"row": r, "first": True, "frameMs": 11.0, "keyToSwapMs": 11.0, "activeMs": 6.0}
                          for r in range(31, 36)]
    up_steps = steps + [{"row": r, "direction": "up", "indexBefore": (61 - r) * 8, "indexAfter": (60 - r) * 8,
                         "moved": True, "guiCpuMs": 1.5, "itemsCreated": 0, "itemsDestroyed": 0}
                        for r in range(31, 36)]
    good_up = {**good, "rowWalk": {**good["rowWalk"], "rows": 35, "frameSamples": up_frames, "rowSteps": up_steps}}
    PROFILE.validate_cards_report(good_up, cold=True, scroll_rows=30, scroll_up_rows=5)

    # Point 4: 60 keys on a 45-row grid where the last 16 keys sit stuck at index 352 must fail.
    stuck_frames = [{"row": r, "first": True, "frameMs": 11.0, "keyToSwapMs": 11.0, "activeMs": 7.0} for r in range(1, 61)]
    stuck_steps = [{"row": r, "direction": "down", "indexBefore": min(352, (r - 1) * 8),
                    "indexAfter": min(352, r * 8), "moved": r <= 44, "guiCpuMs": 1.0,
                    "itemsCreated": 0, "itemsDestroyed": 0} for r in range(1, 61)]
    stuck_report = {**good, "rowWalk": {**good["rowWalk"], "rows": 60, "endIndex": 352,
                                        "frameSamples": stuck_frames, "rowSteps": stuck_steps}}
    try:
        PROFILE.validate_cards_report(stuck_report, cold=True, scroll_rows=60)
    except ValueError as err:
        assert "did not move focus" in str(err), str(err)
    else:
        raise AssertionError("expected ValueError when bottom rows did not move focus")

    # Reject missing delegates, unmoved focus, missing row swaps, or zero cards on eviction.
    bad_cases = [
        {**good, "samples": good["samples"][:2]},
        {**good, "samples": [{**good["samples"][0], "delegatesTotal": 0}, *good["samples"][1:]]},
        {**good, "rowWalk": {**good["rowWalk"], "delegatesCreated": 0}},
        {**good, "rowWalk": {**good["rowWalk"], "rowSteps": steps[:29]}},
        {**good, "rowWalk": {**good["rowWalk"], "rowSteps": [*steps[:29], {**steps[29], "indexAfter": steps[29]["indexBefore"]}]}},
        {**good, "rowWalk": {**good["rowWalk"], "frameSamples": frames[:29]}},
        {**good, "rowWalk": {**good["rowWalk"], "frameSamples": [{**f, "first": False} for f in frames]}},
    ]
    for case in bad_cases:
        try:
            PROFILE.validate_cards_report(case, cold=True, scroll_rows=30)
        except ValueError:
            pass
        else:
            raise AssertionError(f"expected ValueError for invalid report: {case}")


def test_load_guard_and_paired_summary() -> None:
    PROFILE.check_load(12.0, read_load=lambda: 8.5)
    PROFILE.check_load(0.0, read_load=lambda: 99.0)
    try:
        PROFILE.check_load(12.0, read_load=lambda: 18.4)
    except ValueError as err:
        assert "too busy, load 18.40" in str(err), str(err)
    else:
        raise AssertionError("expected too-busy error when load >= limit")

    # Odd repeat count must be rejected in paired mode.
    res = subprocess.run([sys.executable, str(SCRIPT), "--app", sys.executable, "--compare-app", sys.executable,
                          "--repeats", "3", "--output", "/tmp/sp-never-created"],
                         capture_output=True, text=True, check=False)
    assert res.returncode == 2 and "even" in res.stderr

    # Unequal drift across pairs where comparing raw medians gives -1.3% while paired deltas recover +10.0%.
    def run_entry(val: float, over: int) -> dict:
        return {
            "overallMs": val, "overallCpuMs": val, "overallFullDrawMs": val * 2.0,
            "rowWalk": {"medianFrameMs": val / 8.0, "p95FrameMs": val / 5.0,
                        "medianKeyToSwapMs": val / 9.0, "medianActiveMs": val / 10.0,
                        "medianRowCpuMs": val / 20.0, "totalRowCpuMs": val / 2.0,
                        "totalItemsCreated": over, "totalItemsDestroyed": over,
                        "framesOver16_7ms": over, "frames": 35, "delegatesCreated": 111},
        }

    pairs = [
        (run_entry(100.0, 0), run_entry(130.0, 17)),
        (run_entry(120.0, 2), run_entry(132.0, 19)),
        (run_entry(500.0, 0), run_entry(550.0, 17)),
        (run_entry(600.0, 1), run_entry(480.0, 18)),
    ]
    summary = PROFILE.summarise_pairs(pairs, cards=True)
    assert summary["count"] == 4
    assert summary["metrics"]["overallMs"]["medianB"] < summary["metrics"]["overallMs"]["medianA"]
    for key in ("overallMs", "overallCpuMs", "overallFullDrawMs", "rowMedMs", "rowP95Ms", "rowKeyMedMs", "rowActMedMs"):
        assert abs(summary["metrics"][key]["medianDeltaPct"] - 10.0) < 1e-6, key
    # Count metrics report plain differences even when A is 0 (0 -> 17 must not vanish).
    over = summary["metrics"]["framesOver16_7ms"]
    assert "medianDeltaPct" not in over and over["medianDelta"] == 17.0


def main() -> int:
    test_profile_seeding_and_servers()
    test_cards_validation_and_row_walk_summary()
    test_load_guard_and_paired_summary()
    return 0


if __name__ == "__main__":
    sys.exit(main())
