#!/usr/bin/env python3
"""Own the disposable simulator and the installed iOS/tvOS smoke bundles."""

import json
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import uuid

from simulator import Simulator, command, restart_service, retry_timeout, timeout_detail


ROOT = Path(__file__).resolve().parents[2]


def create_simulator(platform, output):
    runtime_name, device_name = ("iOS", "iPhone") if platform == "ios" else ("tvOS", "Apple TV 4K")

    def listing(kind):
        operation = lambda: command(["xcrun", "simctl", "list", kind, "--json"])
        return json.loads(retry_timeout(f"simctl list {kind}", operation, restart_service).stdout)[kind]

    runtime = max((row for row in listing("runtimes") if row["isAvailable"] and
                   row["identifier"].startswith(f"com.apple.CoreSimulator.SimRuntime.{runtime_name}-")),
                  key=lambda row: tuple(map(int, row["version"].split("."))))
    device_type = next(row for row in listing("devicetypes") if row["name"].startswith(device_name))
    # create is not idempotent. Keep the operation bounded without risking
    # a second creation if the device ID never makes it back to the client.
    created = command(["xcrun", "simctl", "create", f"Spool-{platform}-tests",
                       device_type["identifier"], runtime["identifier"]], timeout=60)
    return Simulator(str(uuid.UUID(created.stdout.strip())), platform, boot_log=output / "simulator-boot-status.log")


def install_bundles(simulator, app):
    bundles = (app, app.parent / "tests/spool-tests.app", app.parent / "tests/spool-e2e-tests.app")
    # The simulator linker embeds application and Keychain entitlements.
    # Re-sign with only get-task-allow to avoid AMFI rejecting the host signature.
    with tempfile.TemporaryDirectory(prefix="spool-simulator-sign-") as signing:
        entitlements = Path(signing) / "debug.plist"
        entitlements.write_bytes(plistlib.dumps({"com.apple.security.get-task-allow": True}))
        for bundle in bundles:
            command(["codesign", "--force", "--sign", "-", "--timestamp=none", "--entitlements", str(entitlements),
                     "--generate-entitlement-der", str(bundle)], timeout=90)
            simulator.install(bundle)


def run_smoke(simulator, app, output, build_dir):
    retry_timeout("simulator boot readiness", simulator.wait_ready, simulator.recover)
    print(f"{simulator.platform} simulator UI service is ready", flush=True)
    install_bundles(simulator, app)
    env = dict(os.environ, SPOOL_TVOS_DEVICE=simulator.device)
    # CTest retains fresh native receipts and runs both phases after failures.
    tests = subprocess.run([sys.executable, str(ROOT / "tools/run-tests.py"), "--build-dir", str(build_dir),
                            "--config", "Release", "--workers", "1"], env=env)

    # Retain the separate product UI launch contract after either test outcome.
    metadata = plistlib.loads((app / "Info.plist").read_bytes())
    bundle = metadata["CFBundleIdentifier"]
    passed = False
    try:
        installed = simulator.container(bundle, "app")
        process = simulator.launch(bundle, installed / metadata["CFBundleExecutable"], ["--launch-test"], 90)
        passed = process.returncode == 0 and "launch test: application UI rendered" in process.stdout
    except subprocess.TimeoutExpired as error:
        print(f"Apple simulator application UI launch failed: {timeout_detail(error)}", file=sys.stderr)
        try:
            simulator.call("terminate", bundle, check=False, timeout=10)
        except subprocess.TimeoutExpired as error:
            print(f"Apple simulator cleanup failed: {timeout_detail(error)}", file=sys.stderr)
    (output / "launch-result.json").write_text(json.dumps({"application-ui-rendered": passed}, indent=2) + "\n")
    print("application UI launch: " + ("passed" if passed else "FAILED"), flush=True)
    simulator.call("io", "screenshot", str(output / "simulator.png"))
    return int(tests.returncode != 0 or not passed)


def main(platform, app, output, build_dir):
    output.mkdir(parents=True, exist_ok=True)
    simulator = create_simulator(platform, output)
    try:
        return run_smoke(simulator, app, output, build_dir)
    finally:
        try:
            simulator.call("shutdown", check=False, timeout=30)
        finally:
            simulator.call("delete", timeout=30)


if __name__ == "__main__":
    platform, app, output, build_dir = sys.argv[1:]
    try:
        raise SystemExit(main(platform, Path(app).resolve(), Path(output).resolve(), Path(build_dir)))
    except subprocess.TimeoutExpired as error:
        print(f"Apple simulator smoke infrastructure failed: TimeoutExpired: {timeout_detail(error)}", file=sys.stderr)
        raise SystemExit(1)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        argv = getattr(error, "cmd", None)
        operation = ""
        if isinstance(argv, (list, tuple)) and len(argv) > 2 and argv[1] == "simctl":
            operation = f" (simctl {argv[2]})"
        print(f"Apple simulator smoke infrastructure failed: {type(error).__name__}{operation}", file=sys.stderr)
        raise SystemExit(1)
