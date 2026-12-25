#!/usr/bin/env python3
"""Unit tests for tools/profile-native.py cards fixture, seeding and validation."""

from __future__ import annotations

import hashlib
import importlib.util
import json
from pathlib import Path
import sqlite3
import struct
import sys
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("profile_native", ROOT / "tools/profile-native.py")
PROFILE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PROFILE)


def fetch_json(url: str):
    with urllib.request.urlopen(url, timeout=5) as response:
        assert response.status == 200
        return json.loads(response.read().decode("utf-8"))


def fetch_bytes(url: str) -> tuple[bytes, str]:
    with urllib.request.urlopen(url, timeout=5) as response:
        assert response.status == 200
        return response.read(), response.headers.get("Content-Type", "")


def test_deterministic_png() -> None:
    first = PROFILE.make_png(240, 360, 3)
    second = PROFILE.make_png(240, 360, 3)
    other = PROFILE.make_png(240, 360, 4)
    assert first == second, "generated poster PNG must be deterministic"
    assert first != other, "different seeds must produce distinct posters"
    assert first.startswith(b"\x89PNG\r\n\x1a\n")
    width, height = struct.unpack(">II", first[16:24])
    assert (width, height) == (240, 360)


def test_fixture_servers_and_profile_seed() -> None:
    with PROFILE.cards_fixture_servers() as servers:
        assert len(servers) == 2, "two servers are required for multi-source badges"
        alpha_origin = servers[0][3]
        beta_origin = servers[1][3]

        views_a = fetch_json(f"{alpha_origin}/UserViews")["Items"]
        views_b = fetch_json(f"{beta_origin}/UserViews")["Items"]
        assert [v["Name"] for v in views_a] == ["Movies", "Shows"]
        assert [v["Name"] for v in views_b] == ["Docs"]

        page0 = fetch_json(f"{alpha_origin}/Items?ParentId=lib-movies&StartIndex=0&Limit=60")
        assert page0["TotalRecordCount"] == 360
        assert len(page0["Items"]) == 60
        items = page0["Items"]
        assert any(it["UserData"]["Played"] for it in items), "watched ticks missing"
        assert any(it["UserData"]["PlaybackPositionTicks"] > 0 for it in items), "progress bars missing"
        assert any(not it["UserData"]["Played"] and it["UserData"]["PlaybackPositionTicks"] == 0 for it in items)

        resume = fetch_json(f"{alpha_origin}/UserItems/Resume")["Items"]
        next_up = fetch_json(f"{alpha_origin}/Shows/NextUp")["Items"]
        latest = fetch_json(f"{alpha_origin}/Items/Latest?ParentId=lib-movies")
        assert len(resume) >= 8 and len(next_up) >= 8 and len(latest) >= 8

        search = fetch_json(f"{alpha_origin}/Items?SearchTerm=Bench&IncludeItemTypes=Movie,Series,Episode")["Items"]
        types = {it["Type"] for it in search}
        assert {"Movie", "Series", "Episode"}.issubset(types)

        img, ctype = fetch_bytes(f"{alpha_origin}/Items/m-000/Images/Primary?tag=p-m-000")
        assert ctype == "image/png" and img.startswith(b"\x89PNG\r\n\x1a\n")

        with tempfile.TemporaryDirectory(prefix="sp-test-", dir="/tmp") as tmp:
            data_dir = Path(tmp) / "d"
            cred_dir = Path(tmp) / "c"
            PROFILE.seed_cards_profile(data_dir, cred_dir, servers)
            with sqlite3.connect(data_dir / "state.sqlite") as conn:
                version = conn.execute("PRAGMA user_version").fetchone()[0]
                assert version == 3
                raw = conn.execute("SELECT value FROM kv WHERE key = 'providers/accounts/2'").fetchone()[0]
            envelope = json.loads(raw)
            assert envelope["format"] == 2
            assert len(envelope["accounts"]) == 2
            assert "spool.jellyfin" in envelope["lanApproved"]
            for acc in envelope["accounts"]:
                cred = cred_dir / hashlib.sha256(acc["id"].encode("utf-8")).hexdigest()
                assert cred.is_file()
                parsed = json.loads(cred.read_text(encoding="utf-8"))
                assert parsed["server"] == acc["origins"][0]


def test_cards_validation() -> None:
    good = {
        "samples": [
            {"routeTo": r, "fullDrawMs": 40.0, "delegatesTotal": 18}
            for r in ("home", "libraryGrid", "search")
        ],
        "rowWalk": {
            "rows": 30, "frames": 30, "medianFrameMs": 14.2, "p95FrameMs": 19.8,
            "medianActiveMs": 11.0, "p95ActiveMs": 16.0, "framesOver16_7ms": 4, "delegatesCreated": 42,
        },
    }
    PROFILE.validate_cards_report(good, cold=True, scroll_rows=30)

    # Missing delegates on eviction must fail.
    no_cards = json.loads(json.dumps(good))
    no_cards["samples"][0]["delegatesTotal"] = 0
    for case in (
        no_cards,
        {**good, "samples": good["samples"][:2]},
        {**good, "rowWalk": {**good["rowWalk"], "frames": 29}},
        {**good, "rowWalk": {**good["rowWalk"], "medianFrameMs": float("nan")}},
    ):
        try:
            PROFILE.validate_cards_report(case, cold=True, scroll_rows=30)
        except ValueError:
            pass
        else:
            raise AssertionError(f"expected ValueError for invalid cards report: {case}")


def test_load_guard_and_paired_summary() -> None:
    PROFILE.check_load(12.0, read_load=lambda: 8.5)
    PROFILE.check_load(0.0, read_load=lambda: 99.0)
    try:
        PROFILE.check_load(12.0, read_load=lambda: 18.4)
    except ValueError as err:
        assert "too busy, load 18.40" in str(err), str(err)
    else:
        raise AssertionError("expected too-busy error when load >= limit")

    # Paired comparison cancels slow drift across rounds (e.g. round 2 1.5x slower for both A and B).
    def entry(scale: float, factor_b: float = 1.0) -> dict:
        s = scale * factor_b
        return {
            "overallMs": 80.0 * s, "overallCpuMs": 70.0 * s, "overallFullDrawMs": 240.0 * s,
            "rowWalk": {"medianFrameMs": 10.0 * s, "p95FrameMs": 18.0 * s, "medianActiveMs": 7.0 * s,
                        "framesOver16_7ms": int(round(4 * factor_b)), "delegatesCreated": 111},
        }

    pairs = [(entry(1.0), entry(1.0, 1.15)), (entry(1.5), entry(1.5, 1.15)), (entry(0.9), entry(0.9, 1.15))]
    summary = PROFILE.summarise_pairs(pairs, cards=True)
    assert summary["count"] == 3
    for key in ("overallMs", "overallCpuMs", "overallFullDrawMs", "rowMedMs", "rowP95Ms", "rowActMedMs"):
        assert abs(summary["metrics"][key]["medianDeltaPct"] - 15.0) < 1e-6, key
    assert summary["metrics"]["rowDelegatesCreated"]["medianDelta"] == 0.0


def main() -> int:
    test_deterministic_png()
    test_fixture_servers_and_profile_seed()
    test_cards_validation()
    test_load_guard_and_paired_summary()
    return 0


if __name__ == "__main__":
    sys.exit(main())
