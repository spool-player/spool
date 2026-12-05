#!/usr/bin/env python3
"""No traditional test that reaches Apple mobile code may run nowhere.

The iOS/tvOS simulator bundle builds only the selectors in
tests/platform/apple-simulator-selectors.json; the macOS host runs the rest.
A test that mentions Apple mobile code, or includes a header whose code differs
on iOS/tvOS (derived from src/, not listed by hand), must be in that simulator
list or be recorded there as host-only with a reason, and a selector the macOS
host never builds can only be a simulator selector.
"""
import json
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
POLICY = json.loads((ROOT / "tests/platform/apple-simulator-selectors.json").read_text())
CMAKE = (ROOT / "CMakeLists.txt").read_text()
MOBILE_BRANCH = re.compile(r"SPOOL_APPLE_MOBILE|Q_OS_IOS|Q_OS_TVOS")
INCLUDE = re.compile(r'^\s*#\s*(?:include|import)\s+"([^"]+\.h)"', re.MULTILINE)


def apple_mobile_headers():
    """Headers whose implementation differs on iOS/tvOS: the platform/*.h
    contracts src/platform/apple and src/platform/tvos implement, and the header
    of every production source that branches on an Apple mobile macro."""
    headers = set()
    for directory in ("src/platform/apple", "src/platform/tvos"):
        for path in (ROOT / directory).iterdir():
            headers |= {h for h in INCLUDE.findall(path.read_text()) if re.fullmatch(r"platform/[^/]+\.h", h)}
    for path in (ROOT / "src").rglob("*"):
        if path.suffix in {".h", ".cpp", ".mm"} and path.name != "main.cpp" \
                and MOBILE_BRANCH.search(path.read_text()) and path.with_suffix(".h").exists():
            headers.add(path.with_suffix(".h").relative_to(ROOT / "src").as_posix())
    return headers


HEADERS = apple_mobile_headers()
# Code that only an iOS/tvOS build compiles, or that behaves differently there.
APPLE_MOBILE = re.compile("|".join([MOBILE_BRANCH.pattern, r"platform/(?:apple|tvos)/", "AVAudioSession", "UIKit",
                                    r"Security/Security\.h"] + [f'"{re.escape(h)}"' for h in sorted(HEADERS)]))
PAIR = re.compile(r"(?:^\s+|list\(APPEND SPOOL_TESTS_\w+ )([a-z0-9-]+) (tests/\S+\.(?:cpp|mm))\)?$", re.MULTILINE)


def registers(source, name):
    text = (ROOT / source).read_text()
    return f'SPOOL_TEST_MAIN("{name}")' in text or f'registerTest("{name}"' in text


def enclosing_condition(source):
    """The `if(...)` condition the source's CMake list entry sits inside, if any."""
    lines = CMAKE[:CMAKE.index(f" {source}")].splitlines()
    depth = 0
    for line in reversed(lines):
        stripped = line.strip()
        if stripped.startswith("endif("):
            depth += 1
        elif stripped.startswith("if("):
            if depth == 0:
                return stripped
            depth -= 1
    return ""


class AppleSimulatorSelectors(unittest.TestCase):
    def test_simulator_entries_build_the_selector_they_name(self):
        names = [entry["name"] for entry in POLICY["simulator"]]
        self.assertEqual(len(names), len(set(names)))
        pairs = dict((source, name) for name, source in PAIR.findall(CMAKE))
        for entry in POLICY["simulator"]:
            with self.subTest(entry["name"]):
                self.assertTrue(entry["reaches"].strip())
                self.assertTrue(entry["platforms"] and set(entry["platforms"]) <= {"ios", "tvos"})
                self.assertTrue(registers(entry["source"], entry["name"]))
                self.assertEqual(pairs.get(entry["source"], entry["name"]), entry["name"])

    def test_apple_mobile_headers_come_from_the_code(self):
        # Both derivations must keep finding something, or the guard below is empty.
        self.assertLessEqual({"platform/CredentialStore.h", "platform/PlatformSettingsPolicy.h",
                              "app/DownloadManager.h"}, HEADERS)

    def test_every_traditional_test_reaching_apple_mobile_code_has_a_place(self):
        listed = {entry["source"] for entry in POLICY["simulator"]}
        host = POLICY["host"]
        self.assertFalse(listed & host.keys(), "a source is either simulator or host")
        sources = {source for _, source in PAIR.findall(CMAKE)} | listed
        sources |= {path.relative_to(ROOT).as_posix() for path in (ROOT / "tests/platform").glob("*.mm")}
        for source in sorted(sources):
            if APPLE_MOBILE.search((ROOT / source).read_text()):
                with self.subTest(source):
                    self.assertTrue(source in listed or host.get(source, "").strip(),
                                    "add it to the simulator list, or to host with the reason")
        for source in host:
            with self.subTest(host=source):
                self.assertIn(source, sources)

    def test_selectors_the_macos_host_never_builds_run_on_the_simulator(self):
        listed = {entry["source"] for entry in POLICY["simulator"]}
        for _, source in PAIR.findall(CMAKE):
            condition = enclosing_condition(source)
            if "SPOOL_APPLE_MOBILE" in condition and "NOT SPOOL_APPLE_MOBILE" not in condition:
                with self.subTest(source):
                    self.assertIn(source, listed)


if __name__ == "__main__":
    unittest.main()
