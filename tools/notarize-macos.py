"""Submit a DMG once and poll Apple's notary service within a shared deadline."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time
import uuid


def main(dmg):
    deadline = time.monotonic() + 15 * 60
    pause = int(os.environ.get("NOTARY_POLL_SECONDS", "15"))

    def remaining():
        seconds = deadline - time.monotonic()
        if seconds <= 0:
            raise SystemExit("Notarization timed out")
        return seconds

    def wait():
        time.sleep(min(pause, remaining()))

    def diagnostic(message):
        for value in (key_id, issuer, private_key, *private_key.splitlines()):
            if value:
                message = message.replace(value, "[redacted]")
        print(message.rstrip(), file=sys.stderr)
        if "403" in message and "agreement" in message.lower():
            print("The account holder must accept Apple's agreement.", file=sys.stderr)

    def run(*args):
        try:
            result = subprocess.run(args, capture_output=True, timeout=remaining())
        except subprocess.TimeoutExpired as error:
            diagnostic(((error.stderr or b"") + (error.stdout or b"")).decode(errors="replace"))
            raise SystemExit("Notarization timed out") from None
        if result.returncode:
            diagnostic((result.stderr + result.stdout).decode(errors="replace"))
        return result

    def request(action, *args):
        while True:
            result = run("xcrun", "notarytool", action, *args, *auth,
                         *([] if action == "log" else ["--output-format", "json"]))
            try:
                data = json.loads(result.stdout)
            except ValueError:
                data = {}
            if not isinstance(data, dict):
                raise SystemExit("Unexpected notary response")
            if not result.returncode:
                return data
            error = (result.stderr + result.stdout).decode(errors="replace")
            if "403" in error and "agreement" in error.lower():
                raise SystemExit(1)
            if re.search(r"\b40[13]\b|unauthorized|forbidden|credentials|authentication failed", error, re.I):
                raise SystemExit("Notary authentication failed")
            if data.get("status") in ("Invalid", "Rejected") or (action == "submit" and data.get("id")):
                return data
            if action == "log" or not re.search(r"\b5\d\d\b|timed? ?out|network|connection|NSURLErrorDomain|offline", error, re.I):
                raise SystemExit(f"Notary {action} failed")
            print(f"Temporary failure during {action}", flush=True)
            wait()
            if action == "submit":
                return {}

    with tempfile.TemporaryDirectory(dir=dmg.parent) as work:
        key = Path(work) / "key.p8"
        private_key = os.environ.pop("APPLE_NOTARY_KEY_P8")
        key_id = os.environ.pop("APPLE_NOTARY_KEY_ID")
        issuer = os.environ.pop("APPLE_NOTARY_ISSUER_ID")
        if not all((private_key, key_id, issuer)):
            raise SystemExit("Missing notary credentials")
        key.write_text(private_key)
        key.chmod(0o600)
        auth = ("--key", key, "--key-id", key_id, "--issuer", issuer)
        # A unique hard link distinguishes this upload from concurrent builds
        # and earlier releases with the same filename in the team's history.
        upload = Path(work) / f"{uuid.uuid4()}.dmg"
        os.link(dmg, upload)
        for _ in range(3):
            submission = request("submit", upload).get("id")
            if not submission:
                rows = request("history")["history"]
                submission = next((row["id"] for row in rows if row["name"] == upload.name), None)
            if submission:
                break
        else:
            raise SystemExit("No submission ID after three attempts")

        print(f"Notary submission {submission}", flush=True)
        while True:
            status = request("info", submission)["status"]
            if status == "Accepted":
                break
            if status in ("Invalid", "Rejected"):
                print(f"Notarization {status}", flush=True)
                for issue in request("log", submission).get("issues") or []:
                    diagnostic(issue["message"])
                raise SystemExit(1)
            if status != "In Progress":
                raise SystemExit("Unexpected notary status")
            wait()

    for attempt in range(4):
        if not run("xcrun", "stapler", "staple", dmg).returncode:
            break
        if attempt == 3:
            raise SystemExit("Could not staple notarization ticket")
        wait()
    if run("xcrun", "stapler", "validate", dmg).returncode:
        raise SystemExit("Ticket validation failed")
    if run("spctl", "--assess", "--type", "open", "--context", "context:primary-signature", dmg).returncode:
        raise SystemExit("Gatekeeper assessment failed")
    print("Notarization accepted and ticket validated")


if __name__ == "__main__":
    try:
        main(Path(sys.argv[1]).resolve(strict=True))
    except (OSError, KeyError, TypeError, ValueError):
        sys.exit("Check the DMG, notary configuration and command output format")
