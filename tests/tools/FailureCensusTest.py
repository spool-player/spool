#!/usr/bin/env python3
"""The census sorts failed jobs into families and never prints a secret."""
from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[2]
CENSUS = runpy.run_path(str(ROOT / "tools/ci/failure-census.py"), run_name="census")
analyse, redact = CENSUS["analyse"], CENSUS["redact"]

STEP = '##[group]Run bash tools/apple/smoke-ios.sh "$APPLE_BUILD/install/Spool.app"'
FAILED = "##[error]Process completed with exit code 1."
IOS = {"name": "iOS / iOS", "conclusion": "failure", "steps": [{"name": "Run tests", "conclusion": "failure"}]}


class FailureCensusTest(unittest.TestCase):
    def test_redacts_urls_hosts_and_tokens(self):
        line = ("GET https://media.example.org:8920/Items?api_key=abc123 failed; host jelly.home.lan:8096 "
                "token=s3cret ghp_ABCdef0123456789 Authorization: Bearer xyz 10.0.0.5:8096 "
                "id 0123456789abcdef0123456789abcdef")
        clean = redact(line)
        for secret in ("example.org", "abc123", "jelly.home", "s3cret", "ghp_", "xyz", "10.0.0.5", "0123456789abcdef0"):
            self.assertNotIn(secret, clean)
        # Selectors and source locations are what the census is for.
        self.assertEqual(redact("tests/e2e/AppJourneyTest.cpp:865 Spool.app"), "tests/e2e/AppJourneyTest.cpp:865 Spool.app")

    def test_simctl_stall_is_an_apple_simulator_family(self):
        log = (f"{STEP}\ndevice test infrastructure failed: TimeoutExpired (simctl launch)\n{FAILED}\n"
               "runner-health: samples=9 max_load1=580 min_free_pct=3 max_simctl_ms=31000\n")
        record = analyse(IOS, log, "")
        self.assertTrue(record["infrastructure"])
        self.assertEqual(record["family"], "Apple simulator/control plane")
        self.assertIn("TimeoutExpired (simctl launch)", record["key_lines"][0])
        self.assertEqual(record["runner_health"]["max_load1"], "580")

    def test_journey_phase_and_reason_are_kept(self):
        log = (f"{STEP}\ne2e/app-journey: failed\napp-journey: failure phase login\n"
               "app-journey: adapter rejected a mobile journey ownership operation\n{FAILED}\n")
        record = analyse(IOS, log, "")
        self.assertFalse(record["infrastructure"])
        self.assertEqual(record["family"], "iOS: test selector")
        self.assertIn("app-journey@login", record["selectors"])
        self.assertIn("ownership operation", record["key_lines"][1])


if __name__ == "__main__":
    unittest.main()
