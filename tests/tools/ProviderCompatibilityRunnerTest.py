#!/usr/bin/env python3
# Offline checks: never launch an app, a container or a provider endpoint.
from contextlib import contextmanager, nullcontext, redirect_stdout
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib
import io
import json
from pathlib import Path
import runpy
import signal
import subprocess
import sys
import tempfile
from threading import Event, Thread
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).parents[1] / "e2e"))
receipt = importlib.import_module("compatibility_receipt")
modules = [importlib.import_module(name + "_provider_compatibility")
           for name in ("emby", "plex", "stremio", "open_movies")]
plex = modules[1]
CLASSIFIER = runpy.run_path(str(ROOT / "tools/ci/infra-failure.py"))["classify"]


class Receipts(unittest.TestCase):
    def run_main(self, module, directory):
        path = Path(directory) / "receipt.json"
        # Emby's real server is either the pinned package or an image digest.
        source = ["--emby-bin", "unused"] if module.__name__ == "emby_provider_compatibility" else []
        # Its real server runs in a private network namespace; these runs stub the servers.
        isolation = patch.object(module, "confine_to_loopback", lambda: None) if source else nullcontext()
        with patch.object(sys, "argv", ["runner", "--report", str(path), "--spool-tests", "unused", *source]), isolation:
            code = module.main()
        result = json.loads(path.read_text())
        self.assertNotIn("SECRET", json.dumps(result))
        return code, result

    def test_missing_and_timed_out_ffmpeg_always_leave_receipts(self):
        for module in modules:
            for error in (FileNotFoundError("SECRET"), subprocess.TimeoutExpired("SECRET", 1)):
                with self.subTest(module=module.__name__, error=type(error).__name__), tempfile.TemporaryDirectory() as directory:
                    with patch.object(module.subprocess, "run", side_effect=error):
                        code, result = self.run_main(module, directory)
                    self.assertEqual(code, 1)
                    self.assertEqual(result["phase"], "synthetic-media")
                    self.assertEqual(result["errorType"], type(error).__name__)
                    self.assertEqual(result["fixtures"], {})

    def test_openssl_failure_leaves_receipt(self):
        module = modules[-1]
        def run(command, **kwargs):
            if command[0] == "openssl":
                raise subprocess.CalledProcessError(1, "SECRET")
            return subprocess.CompletedProcess(command, 0, stderr="")
        with tempfile.TemporaryDirectory() as directory, patch.object(module.subprocess, "run", side_effect=run):
            code, result = self.run_main(module, directory)
        self.assertEqual(code, 1)
        self.assertEqual(result["errorType"], "CalledProcessError")

    def test_server_selector_and_cleanup_results_are_distinct(self):
        for module in modules[:2]:
            for failure in ("server-startup", "selector", "cleanup", None):
                with self.subTest(module=module.__name__, failure=failure), tempfile.TemporaryDirectory() as directory:
                    @contextmanager
                    def fixture(*args):
                        if failure == "server-startup":
                            raise RuntimeError("SECRET")
                        yield "http://127.0.0.1:1", None
                        if failure == "cleanup":
                            raise RuntimeError("SECRET")
                    def run(command, **kwargs):
                        if command[0] == "ffmpeg" or failure != "selector":
                            return subprocess.CompletedProcess(command, 0, stderr="")
                        # A selector killed by an uncaught rejection, with an
                        # endpoint and credential in its log.
                        return subprocess.CompletedProcess(command, -signal.SIGABRT, stderr=(
                            "ui message: GET http://127.0.0.1:1/SECRET?X-Plex-Token=SECRET failed\n"
                            "spool-test-crash: uncaught exception of type std::runtime_error: network_error\n"
                            "spool-test-crash: fatal signal SIGABRT\n"))
                    output = io.StringIO()
                    with patch.object(module, "fake_server", fixture), patch.object(module, "upstream_server", fixture), patch.object(module.subprocess, "run", side_effect=run), redirect_stdout(output):
                        code, result = self.run_main(module, directory)
                    self.assertEqual(code, 0 if failure is None else 1)
                    if failure == "selector":
                        self.assertIn("spool-test-crash: uncaught exception of type std::runtime_error: network_error",
                                      output.getvalue())
                        self.assertNotIn("SECRET", output.getvalue())
                    for row in result["fixtures"].values():
                        self.assertEqual(row["passed"], failure is None)
                        if failure == "selector":
                            self.assertEqual(row["selectorExitCode"], -signal.SIGABRT)
                            self.assertEqual(row["selectorSignal"], "SIGABRT")
                            self.assertEqual(row["selectorFailure"],
                                             "spool-test-crash: uncaught exception of type std::runtime_error: network_error")
                        if failure == "cleanup":
                            self.assertEqual(row["selectorExitCode"], 0)
                            self.assertEqual(row["cleanupErrorType"], "RuntimeError")
                        if failure in ("server-startup", "cleanup"):
                            self.assertEqual(row["phase"], failure)


class PlexUpstreamStartup(unittest.TestCase):
    @contextmanager
    def stub_pms(self, behaviors):
        """Serve PMS endpoints with per-attempt behavior dicts."""
        state = {"attempt": 0, "identity_calls": 0}
        stop_event = Event()

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def reply(self, status, value=None):
                data = b"" if value is None else json.dumps({"MediaContainer": value}).encode()
                try:
                    self.send_response(status)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    if data:
                        self.wfile.write(data)
                except (BrokenPipeError, ConnectionResetError):
                    pass

            def do_GET(self):
                attempt_index = max(state["attempt"] - 1, 0)
                cfg = behaviors[min(attempt_index, len(behaviors) - 1)]
                if self.path == "/identity":
                    state["identity_calls"] += 1
                    if state["identity_calls"] <= cfg.get("identity_503s", 0):
                        return self.reply(503)
                    return self.reply(200, {
                        "version": cfg.get("version", plex.VERSION),
                        "claimed": cfg.get("claimed", False),
                    })
                if self.path == "/library/sections":
                    return self.reply(200, {"Directory": [{"key": "1", "type": "movie", "title": "Movies"},
                                                          {"key": "2", "type": "show", "title": "Shows"}]})
                if self.path in ("/library/sections/1/refresh", "/library/sections/2/refresh"):
                    return self.reply(200, {})
                if self.path == "/library/sections/1/all":
                    return self.reply(200, {"Metadata": [{"ratingKey": "1", "Media": [{"videoCodec": "h264"}]}]})
                if self.path == "/library/sections/2/all?type=4":
                    return self.reply(200, {"Metadata": [{"ratingKey": key, "Media": [{"videoCodec": "h264"}]}
                                                         for key in ("101", "102", "103")]})
                if self.path == "/activities":
                    return self.reply(200, {"Activity": []})
                if self.path.startswith("/library/metadata/1"):
                    if cfg.get("metadata_timeout"):
                        stop_event.wait()
                        return
                    return self.reply(200, {"Metadata": [{"ratingKey": "1"}]})
                return self.reply(404)

        with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
            thread = Thread(target=server.serve_forever, kwargs={"poll_interval": 0.02}, daemon=True)
            thread.start()
            try:
                yield server.server_port, state
            finally:
                stop_event.set()
                server.shutdown()
                thread.join(timeout=5)

    def fake_engine(self, port, behaviors, state, selector_returncode=0):
        events = []

        def run(command, **kwargs):
            if command[0] == "ffmpeg":
                return subprocess.CompletedProcess(command, 0, stdout="", stderr="")
            if command[0] != "docker":
                return subprocess.CompletedProcess(command, selector_returncode, stdout="", stderr="")
            sub = command[1]
            events.append(sub)
            if sub == "run":
                state["attempt"] += 1
                state["identity_calls"] = 0
                return subprocess.CompletedProcess(command, 0, stdout="", stderr="")
            cfg = behaviors[min(max(state["attempt"] - 1, 0), len(behaviors) - 1)]
            if sub == "inspect":
                running = "true" if cfg.get("running", True) else "false"
                return subprocess.CompletedProcess(command, 0, stdout=running + "\n", stderr="")
            if sub == "logs":
                restarts = cfg.get("pms_starts", 1)
                text = "".join("Starting Plex Media Server.\n" for _ in range(restarts))
                return subprocess.CompletedProcess(command, 0, stdout=text, stderr="")
            if sub == "exec":
                if "grep" in command:
                    return subprocess.CompletedProcess(
                        command, 0, stdout="PluginRepository::setStartState: 3, complete\n", stderr="")
                return subprocess.CompletedProcess(command, 0, stdout="", stderr="")
            return subprocess.CompletedProcess(command, 0, stdout="", stderr="")

        def check_output(command, **kwargs):
            if command[:2] == ["docker", "port"]:
                return f"127.0.0.1:{port}\n"
            raise AssertionError(f"unexpected check_output: {command}")

        return run, check_output, events

    def run_plex(self, behaviors, selector_returncode=0):
        with self.stub_pms(behaviors) as (port, state), tempfile.TemporaryDirectory() as directory:
            run, check_output, events = self.fake_engine(port, behaviors, state, selector_returncode)
            report = Path(directory) / "plex.json"
            output = io.StringIO()

            @contextmanager
            def ok_fake(*_args):
                yield "http://127.0.0.1:1", {"starts": 1, "stops": 1, "mediaReads": 1}

            with patch.object(plex, "fake_server", ok_fake), \
                 patch.object(plex.os, "getuid", lambda: 1000, create=True), \
                 patch.object(plex.os, "getgid", lambda: 1000, create=True), \
                 patch.object(plex.subprocess, "run", side_effect=run), \
                 patch.object(plex.subprocess, "check_output", side_effect=check_output), \
                 patch.object(plex, "IDENTITY_TIMEOUT_SECONDS", 2.0), \
                 patch.object(plex, "SCAN_TIMEOUT_SECONDS", 2.0), \
                 patch.object(plex, "PLUGIN_STARTUP_TIMEOUT_SECONDS", 2.0), \
                 patch.object(plex, "WARMUP_TIMEOUT_SECONDS", 0.05), \
                 patch.object(plex, "POLL_INTERVAL_SECONDS", 0.01), \
                 patch.object(plex, "PLUGIN_POLL_INTERVAL_SECONDS", 0.01), \
                 patch.object(plex, "HEALTH_CHECK_INTERVAL_SECONDS", 0.02), \
                 patch.object(sys, "argv", ["runner", "--report", str(report), "--spool-tests", "unused"]), \
                 redirect_stdout(output):
                code = plex.main()
            return code, json.loads(report.read_text()), output.getvalue(), events, state

    def test_slow_identity_start_succeeds_without_restart(self):
        code, result, text, events, state = self.run_plex([{"identity_503s": 4}])
        self.assertEqual(code, 0, text)
        self.assertEqual(state["attempt"], 1)
        self.assertEqual(events.count("run"), 1)
        self.assertTrue(result["fixtures"]["upstream"]["passed"])
        self.assertNotIn("server never became ready", text)

    def test_exited_container_restarts_once_and_recovers(self):
        code, result, text, events, state = self.run_plex([
            {"identity_503s": 100, "running": False},
            {"identity_503s": 1, "running": True},
        ])
        self.assertEqual(code, 0, text)
        self.assertEqual(state["attempt"], 2)
        self.assertEqual(events.count("run"), 2)
        self.assertIn("restarting container once", text)
        self.assertNotIn("server never became ready", text)
        self.assertTrue(result["fixtures"]["upstream"]["passed"])

    def test_in_container_pms_restart_restarts_container_once_and_recovers(self):
        code, result, text, events, state = self.run_plex([
            {"identity_503s": 100, "running": True, "pms_starts": 2},
            {"identity_503s": 0, "running": True, "pms_starts": 1},
        ])
        self.assertEqual(code, 0, text)
        self.assertEqual(state["attempt"], 2)
        self.assertIn("restarting container once", text)
        self.assertTrue(result["fixtures"]["upstream"]["passed"])

    def test_warmup_timeout_restarts_once_and_recovers(self):
        code, result, text, events, state = self.run_plex([
            {"metadata_timeout": True},
            {"metadata_timeout": False},
        ])
        self.assertEqual(code, 0, text)
        self.assertEqual(state["attempt"], 2)
        self.assertIn("restarting container once", text)
        self.assertTrue(result["fixtures"]["upstream"]["passed"])

    def test_persistent_startup_timeout_emits_infra_signature_and_keeps_receipt(self):
        code, result, text, events, state = self.run_plex([
            {"metadata_timeout": True},
            {"metadata_timeout": True},
        ])
        self.assertEqual(code, 1, text)
        self.assertEqual(state["attempt"], 2)
        self.assertIn("Plex upstream: server never became ready (infrastructure)", text)
        self.assertIn("Plex upstream: failed", text)
        self.assertEqual(result["status"], "failed")
        self.assertTrue(result["fixtures"]["fake"]["passed"])
        self.assertEqual(result["fixtures"]["upstream"], {
            "passed": False,
            "errorType": "TimeoutError",
            "phase": "server-startup",
        })
        ci_log = (
            "##[group]Run nix develop .#native -c python tests/e2e/plex_provider_compatibility.py\n"
            + text
            + "##[error]Process completed with exit code 1.\n"
        )
        self.assertEqual(CLASSIFIER(ci_log), (True, "plex-upstream-startup"))

    def test_post_ready_selector_failure_is_not_infrastructure(self):
        code, result, text, events, state = self.run_plex([{}], selector_returncode=1)
        self.assertEqual(code, 1, text)
        self.assertEqual(state["attempt"], 1)
        self.assertNotIn("server never became ready", text)
        self.assertIn("upstream: selector exited 1", text)
        self.assertEqual(result["fixtures"]["upstream"]["selectorExitCode"], 1)
        self.assertFalse(result["fixtures"]["upstream"]["passed"])
        ci_log = (
            "##[group]Run nix develop .#native -c python tests/e2e/plex_provider_compatibility.py\n"
            + text
            + "##[error]Process completed with exit code 1.\n"
        )
        infrastructure, detail = CLASSIFIER(ci_log)
        self.assertFalse(infrastructure, detail)

    def test_pinned_version_mismatch_is_neither_retried_nor_infrastructure(self):
        code, result, text, events, state = self.run_plex([{"version": "0.0.0.0-000000000"}])
        self.assertEqual(code, 1, text)
        self.assertEqual(state["attempt"], 1)
        self.assertEqual(events.count("run"), 1)
        self.assertNotIn("restarting container once", text)
        self.assertNotIn("server never became ready", text)
        self.assertEqual(result["fixtures"]["upstream"]["phase"], "server-startup")
        self.assertFalse(result["fixtures"]["upstream"]["passed"])


if __name__ == "__main__":
    unittest.main()
