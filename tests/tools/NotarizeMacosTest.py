import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[2] / "tools/notarize-macos.sh"

FAKE = """#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

op = sys.argv[2] if sys.argv[0].endswith("xcrun") else "assess"
calls = Path("calls")
with calls.open("a") as f:
    print(op, file=f)
count = calls.read_text().splitlines().count(op)
mode = os.environ["MODE"]
print(op, "team @ issuer ABCDEFGHIJ private-value private-id private-issuer", file=sys.stderr)
if mode == "agreement":
    sys.exit("HTTP status code: 403. A required agreement is missing or has expired.")
if mode == "fail-" + op:
    sys.exit(1)
if op == "submit":
    if mode == "down":
        sys.exit("HTTP status code: 502")
    Path("name").write_text(Path(sys.argv[3]).name)
    if mode == "auth":
        sys.exit("HTTP status code: 401")
    if mode in ("lost", "missing", "fail-history") and count == 1:
        sys.exit("The request timed out.")
    print(json.dumps({"id": "current"}))
elif op == "history":
    rows = [{"name": "test.dmg", "id": "old"}]
    if mode == "lost":
        rows.append({"name": Path("name").read_text(), "id": "current"})
    print(json.dumps({"history": rows}))
elif op == "info":
    assert sys.argv[3] == "current"
    if mode == "retry":
        if count == 1:
            sys.exit("HTTP status code: 503")
        if count == 2:
            sys.exit("The network connection was lost.")
        mode = "In Progress" if count == 3 else "Accepted"
    if mode == "fail-log":
        mode = "Invalid"
    elif mode.startswith("fail-"):
        mode = "Accepted"
    print(json.dumps({"status": "Accepted" if mode in ("lost", "missing", "fail-history") else mode}))
    sys.exit(int(mode == "Invalid"))
elif op == "log":
    print(json.dumps({"issues": [{"message": "Unsigned binary for team ABCDEFGHIJ private-value"}], "teamId": "private-value"}))
elif op == "staple" and count == 1:
    sys.exit(65)
"""


class NotarizeTest(unittest.TestCase):
    def check_calls(self, mode, expected, success=True):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "test.dmg").touch()
            for name in ("xcrun", "spctl"):
                tool = root / name
                tool.write_text(FAKE)
                tool.chmod(0o755)
            env = dict(os.environ, MODE=mode, PATH=tmp + os.pathsep + os.environ["PATH"],
                       APPLE_NOTARY_KEY_P8="private-value", APPLE_NOTARY_KEY_ID="private-id",
                       APPLE_NOTARY_ISSUER_ID="private-issuer", NOTARY_POLL_SECONDS="0")
            result = subprocess.run([SCRIPT, "test.dmg"], cwd=root, env=env, timeout=10,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            self.assertEqual((root / "calls").read_text().split(), expected.split())
            self.assertEqual(result.returncode == 0, success)
            self.assertNotIn("private-value", result.stdout)
            self.assertNotIn("private-id", result.stdout)
            self.assertNotIn("private-issuer", result.stdout)
            if mode in ("Invalid", "Rejected"):
                self.assertIn("Unsigned binary for team ABCDEFGHIJ", result.stdout)
            return result.stdout

    def test_agreement(self):
        output = self.check_calls("agreement", "submit", False)
        self.assertIn("A required agreement is missing or has expired.", output)
        self.assertIn("account holder must accept", output)

    def test_diagnostics(self):
        for calls in ("submit", "submit history", "submit info", "submit info log",
                      "submit info staple staple staple staple", "submit info staple staple validate",
                      "submit info staple staple validate assess"):
            op = calls.split()[-1]
            with self.subTest(op=op):
                output = self.check_calls("fail-" + op, calls, False)
                self.assertIn(op + " team @ issuer ABCDEFGHIJ", output)

    def test_retries(self):
        self.check_calls("retry", "submit info info info info staple staple validate assess")

    def test_recovery(self):
        self.check_calls("lost", "submit history info staple staple validate assess")
        self.check_calls("missing", "submit history submit info staple staple validate assess")

    def test_bounded_uploads(self):
        self.check_calls("down", "submit history " * 3, False)

    def test_terminal_errors(self):
        self.check_calls("auth", "submit", False)
        for status in ("Invalid", "Rejected"):
            self.check_calls(status, "submit info log", False)


class ReleaseNotarizationTest(unittest.TestCase):
    workflows = SCRIPT.parents[1] / ".github/workflows"

    def test_warning_on_failed_outcome(self):
        workflow = (self.workflows / "build-artifacts.yml").read_text()
        steps = workflow.split("- name: Notarize and staple DMG")[1].split("- uses:")[0]
        self.assertIn("continue-on-error: true", steps)
        self.assertIn("id: notarize", steps)
        warning = steps.split("steps.notarize.outcome == 'failure'")[1]
        self.assertIn("::warning::", warning)
        self.assertIn('>> "$GITHUB_STEP_SUMMARY"', warning)

    def test_ticket_notice(self):
        tool = SCRIPT.with_name("dmg-ticket.py")
        with tempfile.TemporaryDirectory() as tmp:
            arm = Path(tmp) / "Spool-macOS-arm64.dmg"
            intel = Path(tmp) / "Spool-macOS-x86_64.dmg"

            def write_image(path, slot):
                signature = struct.pack(">IIIII", 0xfade0cc0, 28, 1, slot, 20) + bytes(8)
                trailer = bytearray(512)
                trailer[:4] = b"koly"
                struct.pack_into(">QQ", trailer, 0x128, 32, len(signature))
                path.write_bytes(bytes(32) + signature + trailer)

            def notice():
                return subprocess.check_output([sys.executable, tool, arm, intel], text=True)

            write_image(arm, 0x10002)
            write_image(intel, 0x10000)
            output = notice()
            self.assertIn(intel.name, output)
            self.assertNotIn(arm.name, output)
            self.assertIn("Apple has not checked", output)
            self.assertIn("System Settings > Privacy & Security", output)
            write_image(intel, 0x10002)
            self.assertEqual(notice(), "")
            arm.write_bytes(bytes(512))
            self.assertIn(arm.name, notice())
            write_image(intel, 0x10000)
            both = notice()
            self.assertIn(arm.name, both)
            self.assertIn(intel.name, both)
            self.assertEqual(len(both.splitlines()), 1)
        workflow = (self.workflows / "release.yml").read_text()
        self.assertIn("python3 tools/dmg-ticket.py release-assets/*.dmg", workflow)
        self.assertNotIn("MACOS_SIGNED", workflow)


if __name__ == "__main__":
    unittest.main()
