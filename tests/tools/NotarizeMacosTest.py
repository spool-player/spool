import os
from pathlib import Path
import subprocess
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
print("private-value", file=sys.stderr)
if op == "submit":
    if mode == "down":
        sys.exit("HTTP status code: 502")
    Path("name").write_text(Path(sys.argv[3]).name)
    if mode == "auth":
        sys.exit("HTTP status code: 401")
    if mode in ("lost", "missing") and count == 1:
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
    print(json.dumps({"status": "Accepted" if mode in ("lost", "missing") else mode}))
    sys.exit(int(mode == "Invalid"))
elif op == "log":
    print(json.dumps({"issues": [{"message": "Unsigned binary private-value"}], "teamId": "private-value"}))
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
                       APPLE_NOTARY_KEY_P8="private-value", APPLE_NOTARY_KEY_ID="private-value",
                       APPLE_NOTARY_ISSUER_ID="private-value", NOTARY_POLL_SECONDS="0")
            result = subprocess.run([SCRIPT, "test.dmg"], cwd=root, env=env, timeout=10,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            self.assertEqual((root / "calls").read_text().split(), expected.split())
            self.assertEqual(result.returncode == 0, success)
            self.assertNotIn("private-value", result.stdout)
            if "log" in expected:
                self.assertIn("Unsigned binary", result.stdout)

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


if __name__ == "__main__":
    unittest.main()
