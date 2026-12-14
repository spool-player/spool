#!/usr/bin/env python3
"""Required CI must fail with a receipt when its real-server tools are absent."""
import importlib.util
import itertools
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("latency", Path(__file__).parents[1] / "e2e/jellyfin_latency_e2e.py")
latency = importlib.util.module_from_spec(spec)
spec.loader.exec_module(latency)
sys.path.insert(0, str(Path(__file__).parents[1] / "e2e"))
import emby_server  # noqa: E402


class Prerequisites(unittest.TestCase):
    def test_missing_tools_produce_optional_skip_and_required_failure(self):
        servers = (("jellyfin", []), ("emby", ["--emby-bin", "/nonexistent/emby-server"]))
        for (server, server_arguments), (required, expected) in itertools.product(servers, ((False, 77), (True, 1))):
            with self.subTest(server=server, required=required), tempfile.TemporaryDirectory() as directory:
                report = Path(directory) / "receipt.json"
                arguments = ["latency", "--libmpv", "unused", "--transport-helper", "unused",
                             "--shaper-script", "unused", "--output", str(report), *server_arguments]
                if required:
                    arguments.append("--required")
                with patch.object(sys, "argv", arguments), patch.object(latency.shutil, "which", return_value=None):
                    self.assertEqual(latency.main(), expected)
                result = json.loads(report.read_text())
                self.assertEqual(result["status"], "failed" if required else "skipped")
                self.assertIn(server, result["missing"])
                self.assertEqual(result["scenarios"], {})

    def test_emby_without_a_private_network_namespace_leaves_a_receipt(self):
        refused = RuntimeError("this host refuses unprivileged user and network namespaces")
        for required, expected in ((False, 77), (True, 1)):
            with self.subTest(required=required), tempfile.TemporaryDirectory() as directory:
                report = Path(directory) / "receipt.json"
                arguments = ["latency", "--libmpv", "unused", "--transport-helper", "unused", "--shaper-script",
                             "unused", "--output", str(report), "--emby-bin", "/nonexistent/emby-server"]
                if required:
                    arguments.append("--required")
                with patch.object(sys, "argv", arguments), patch.object(latency, "prerequisites", return_value=[]), \
                        patch.object(emby_server, "confine_to_loopback", side_effect=refused):
                    self.assertEqual(latency.main(), expected)
                result = json.loads(report.read_text())
                self.assertEqual(result["status"], "failed" if required else "skipped")
                self.assertEqual(result["missing"], ["network-namespace"])

    def test_required_https_and_provider_prerequisites(self):
        with tempfile.TemporaryDirectory() as directory:
            native = Path(directory) / "spool-tests"
            native.touch()
            with patch.object(latency.shutil, "which", side_effect=lambda name: None if name == "nginx" else name):
                self.assertEqual(latency.prerequisites("jellyfin", "ffmpeg", required=True,
                                                     spool_tests=native), ["nginx"])
            with patch.object(latency.shutil, "which", return_value="tool"):
                self.assertEqual(latency.prerequisites("jellyfin", "ffmpeg", required=True,
                                                     spool_tests=native), [])


class EmbySockets(unittest.TestCase):
    """Emby listens on every address, so a listener counts as reachable unless
    loopback is the namespace's only live interface."""

    HEADER = "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"

    def row(self, local, remote, state, inode):
        return f"   0: {local} {remote} {state} 00000000:00000000 00:00000000 00000000  1000        0 {inode} 1\n"

    def tables(self):
        return {
            "tcp": self.HEADER + self.row("0100007F:1F90", "00000000:0000", "0A", 1)
            + self.row("0100007F:9C40", "01010101:01BB", "01", 2) + self.row("00000000:0050", "00000000:0000", "0A", 9),
            "tcp6": self.HEADER + self.row("00000000000000000000000000000000:8CE5",
                                           "00000000000000000000000000000000:0000", "0A", 3)
            + self.row("0000000000000000FFFF00000100007F:1F91", "00000000000000000000000001000000:D431", "01", 4),
            "udp": self.HEADER + self.row("00000000:076C", "00000000:0000", "07", 5),
            "udp6": self.HEADER + self.row("00000000000000000000000000000000:1CBF",
                                           "00000000000000000000000000000000:0000", "07", 6),
        }

    def test_wildcard_listeners_are_exposed_only_beside_an_outside_interface(self):
        inodes = {1, 2, 3, 4, 5, 6}
        self.assertEqual(emby_server.exposed_sockets(self.tables(), inodes, outside=True), [
            "tcp 127.0.0.1:40000 -> 1.1.1.1:443",
            "tcp6 :::36069 -> :::0",
            "udp 0.0.0.0:1900 -> 0.0.0.0:0",
            "udp6 :::7359 -> :::0",
        ])
        # Loopback alone: only the connection to another host still leaves.
        self.assertEqual(emby_server.exposed_sockets(self.tables(), inodes, outside=False),
                         ["tcp 127.0.0.1:40000 -> 1.1.1.1:443"])

    def test_other_processes_sockets_are_ignored(self):
        self.assertEqual(emby_server.exposed_sockets(self.tables(), {1, 4}, outside=True), [])


if __name__ == "__main__":
    unittest.main()
