"""Deterministic tests for calculations used by the routed playback harness."""

import unittest
from unittest.mock import Mock, patch

import clients
import fixture
import simulator


class SimulatorTest(unittest.TestCase):
    def test_profiles_name_a_source_and_change_rate_in_order(self):
        for name, profile in simulator.PROFILES.items():
            with self.subTest(name):
                self.assertTrue(profile["source"])
                times = [s for s, _ in profile.get("trace", [])]
                self.assertEqual(times, sorted(set(times)))
                self.assertIn(profile.get("handover_s"), [None, *times])

    def test_capacity_excludes_tunnel_and_clips_last_interval(self):
        link = [
            {"s": 0, "down_mbps": 12},
            {"s": 1, "down_mbps": 0},
            {"s": 11, "down_mbps": 3},
            {"s": 15, "down_mbps": 10},
        ]
        timeline, budget = simulator.truth({"cause": "link"}, link, [], 13)
        self.assertEqual(budget, 18 * 125000)
        self.assertEqual([e["s"] for e in timeline], [0, 1, 11])

    def test_parallel_lanes_and_competition_have_distinct_limits(self):
        link = [{"s": 0, "down_mbps": 3}]
        origin = [
            {"s": 1, "connection": 1, "action": "body"},
            {"s": 2, "connection": 2, "action": "body"},
            {"s": 3, "connection": 1, "action": "complete"},
        ]
        timeline, _ = simulator.truth({"cause": "per-connection"}, link, origin, 4)
        self.assertEqual([row["ceiling_mbps"] for row in timeline[-3:]], [2, 3, 2])
        self.assertEqual([row["limit"] for row in timeline[-3:]], ["origin", "link", "origin"])
        timeline, budget = simulator.truth(
            {"cause": "competition"}, link, [{"s": 1, "action": "competition", "mbps": 1.5}], 4
        )
        self.assertEqual(timeline[-1]["ceiling_mbps"], 1.5)
        self.assertEqual(budget, 3 * 4 * 125000)

    def test_no_start_and_incomplete_seek_remain_failures(self):
        for position, expected in [(None, "no-start"), (1, "seek-timeout")]:
            client = Mock()
            client.sample.return_value = (position, False, False, {})
            with patch("clients.time.monotonic", side_effect=[1, 2, 3]):
                result = clients.observe(client, {"seconds": 3}, 0)
            self.assertEqual(result["status"], expected)
            self.assertIsNone(result["seek_ms"])

    def test_acknowledgements_exclude_headers_and_count_overlaps_once(self):
        events = [
            {"action": "request", "connection": 1, "offset": 0, "end": 1000},
            {"action": "body", "connection": 1, "wire_offset": 90},
            {"action": "request", "connection": 1, "offset": 900, "end": 1500},
            {"action": "body", "connection": 1, "wire_offset": 1190},
            {"action": "ack", "connection": 1, "acknowledged": 1390},
            {"action": "request", "connection": 2, "offset": 900, "end": 950},
            {"action": "body", "connection": 2, "wire_offset": 100},
            {"action": "ack", "connection": 2, "acknowledged": 150},
        ]
        self.assertEqual(fixture.acknowledged_body(events), (1250, 150))

    def test_seek_during_buffering_separates_stall_and_seek(self):
        client = Mock()
        client.sample.side_effect = [
            (None, True, False, {}),
            (0.1, False, False, {"received-bytes": 500}),
            (1, True, False, {}),
            (1, True, False, {}),
            (60.1, False, False, {}),
            (61, False, False, {"consumer-delivered-bytes": 450}),
        ]
        with patch("clients.time.monotonic", side_effect=[1, 2, 3, 5, 8, 10]):
            result = clients.observe(client, {"seconds": 10}, 0)
        self.assertEqual(result["status"], "ok")
        self.assertEqual(result["first_byte_ms"], 2000)
        self.assertEqual(result["stalls"], [[3, 2]])
        self.assertEqual(result["seek_ms"], 3000)
        self.assertEqual(result["wasted_bytes"], 50)
        client.seek.assert_called_once()

    def test_screen_during_a_stall(self):
        def look(s, clock, waiting=False, sign=False, seeking=False):
            return {"s": s, "clock": clock, "waiting": waiting, "sign": sign, "seeking": seeking}

        stall = [look(0, 5), look(0.1, 5, True), look(0.7, 5, True, True), look(2, 5, True, True), look(2.1, 5)]
        self.assertIsNone(clients.screen_fault(stall))
        self.assertIsNone(clients.screen_fault(stall + [look(3, 6), look(3.1, 6, seeking=True), look(4, 2)]))
        self.assertEqual(clients.screen_fault(stall + [look(3, 4.7)]), "clock-went-back")
        self.assertEqual(clients.screen_fault([look(0, 5, True), look(0.1, 5, True, True)]), "wrong-sign")
        self.assertEqual(clients.screen_fault([look(0, 5, True), look(1.2, 5, True)]), "wrong-sign")
        self.assertEqual(clients.screen_fault([look(0, 5, False, True)]), "wrong-sign")

    def test_comparison_and_spread(self):
        def summary(*durations):
            return simulator.aggregate([{"status": "ok", "stall_s": t} for t in durations])

        base = summary(1, 2, 3)
        self.assertEqual(base["stall_s"], {"min": 1, "median": 2, "max": 3})
        for duration, expected in [(1, "better"), (2.1, "same"), (3, "worse")]:
            self.assertEqual(simulator.verdict(base, summary(duration)), expected)
        self.assertEqual(simulator.verdict(base, simulator.aggregate([{"status": "no-start"}])), "worse")
        for status in ("harness-error", "host-busy"):
            spoiled = simulator.aggregate([{"status": "ok", "stall_s": 2}, {"status": status, "stall_s": 9}])
            self.assertEqual(spoiled["stall_s"]["max"], 2)
            self.assertEqual(spoiled["failures"], 0)
            self.assertEqual(simulator.verdict(base, spoiled), "invalid")


if __name__ == "__main__":
    unittest.main()
