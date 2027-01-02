"""Deterministic tests for calculations used by the routed playback harness."""

import io
import json
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

import clients
import fixture
import netpath
import simulator


class SimulatorTest(unittest.TestCase):
    def test_router_keeps_client_namespace_until_counters_are_read(self):
        namespace = io.BytesIO()

        def route(job, server, client):
            self.assertFalse(namespace.closed)
            return 0

        with patch.object(netpath.os, "getpid", return_value=1), patch.object(netpath, "isolate"), \
                patch.object(netpath.Path, "write_text"), patch.object(netpath, "endpoint", side_effect=[2, 3]), \
                patch.object(netpath, "route", side_effect=route), \
                patch.object(netpath, "open", create=True, return_value=namespace) as opened:
            self.assertEqual(netpath.router({"profile": {}}, None, None), 0)
            opened.assert_called_once_with("/proc/3/ns/net", "rb")
            self.assertTrue(namespace.closed)

    def test_queue_report_preserves_drops_in_each_direction(self):
        def queues(*args):
            drops = 7 if args[0][-1] == "up" else 11
            return json.dumps([{"kind": "netem", "drops": drops, "packets": 100, "bytes": 4000}])

        with patch.object(netpath.subprocess, "check_output", side_effect=queues):
            report = netpath.queue_stats()
            self.assertEqual(report["up"]["drops"], 7)
            self.assertEqual(report["down"], {"drops": 11, "packets": 100})

    def test_return_path_can_hold_acks_for_the_in_flight_download(self):
        profile = dict(rtt_ms=100, queue_ms=25, down_mbps=200, up_mbps=20)
        with patch.object(netpath, "run") as run:
            netpath.shape("up", profile, 20, 1)
            args = run.call_args.args
            # Even one ACK per two full data packets takes 417 packet slots
            # over a 50 ms return trip at 200 Mbit/s.
            self.assertGreaterEqual(int(args[args.index("limit") + 1]), 417)
            self.assertEqual(args[args.index("rate") + 1], "20000kbit")
            netpath.shape("down", profile, 200, 1)
            args = run.call_args.args
            self.assertEqual(int(args[args.index("limit") + 1]), 1250)

    def test_receiver_profiles_pair_clean_and_lossy_paths(self):
        profiles = json.loads((simulator.HERE / "playback-profiles.json").read_text())
        for rtt in (1, 27, 100, 300):
            clean = profiles[f"receiver-{rtt}"]
            lossy = profiles[f"light-loss-{rtt}"]
            self.assertEqual(clean["rtt_ms"], rtt)
            self.assertEqual(lossy["loss_pct"], .01)
            self.assertEqual({**clean, "loss_pct": .01, "source": lossy["source"]}, lossy)

    def test_client_window_is_set_only_after_entering_a_private_network(self):
        with patch.object(netpath.os, "unshare", create=True) as unshare, \
                patch.object(netpath.os, "CLONE_NEWNET", 1, create=True), \
                patch("netpath.Path") as path:
            path.return_value.exists.return_value = False
            path.return_value.read_text.return_value = "4096\t131072\t6291456\n"
            netpath.isolate([4096, 131072, 6291456])
            unshare.assert_called_once()
            path.return_value.write_text.assert_called_once_with("4096 131072 6291456\n")
            path.return_value.write_text.reset_mock()
            unshare.side_effect = PermissionError
            with self.assertRaises(PermissionError):
                netpath.isolate([4096, 131072, 6291456])
            path.return_value.write_text.assert_not_called()

    def test_high_bitrate_screen_includes_twelve_and_sixteen_only_when_allowed(self):
        for limit in (8, 12, 16):
            cases = simulator.sweep({"seed": 7, "screen": True}, limit, None)
            self.assertEqual({r["requests"] for r in cases if r["requests"] > 8},
                             {n for n in (12, 16) if n <= limit})

    def test_tls_counts_player_connections_across_proxy_requests(self):
        events = []
        for request, downstream in enumerate((12, 12, 18, 12)):
            events.append(dict(action="connected", connection=request))
            events.append(dict(action="request", connection=request, downstream=downstream))
        self.assertEqual(simulator.connection_count(events, tls=True), 2)
        self.assertEqual(simulator.connection_count(events, tls=False), 4)

    def test_connection_limit_counts_idle_sockets_and_reuses_admission(self):
        for tls in (False, True):
            port = fixture.TLS_PORT if tls else fixture.PORT
            with self.subTest(tls=tls), patch.object(fixture.Path, "read_text") as table:
                table.return_value = f"heading\n 0: 00000000:{port:04X} 00000000:1234 01\n"
                origin = Mock(job={"cause": "one-socket-503", "tls": tls}, service=None,
                              lock=fixture.threading.Lock(), admitted=set())
                request = object.__new__(fixture.Request)
                request.server = origin
                request.respond = Mock()
                request.send_error = Mock()
                request.number = 1
                for remote in (0x1234, 0x1234, 0x2345):
                    request.headers = {"X-Fixture-Port": str(remote)}
                    request.client_address = ("", 0 if tls else remote)
                    request.do_GET()
                self.assertEqual(request.respond.call_count, 2)
                request.send_error.assert_called_once_with(503)
                table.return_value = "heading\n"
                request.do_GET()
                self.assertEqual(request.respond.call_count, 3)

    def test_busy_origin_refuses_only_excess_concurrent_requests(self):
        for cause, limit in (("refuse-second", 1), ("refuse-fourth", 3)):
            request = object.__new__(fixture.Request)
            request.server = Mock(job={"cause": cause}, service=fixture.service_limit(cause))
            request.number = 23
            request.respond = Mock()
            request.send_error = Mock()
            for _ in range(limit):
                self.assertTrue(request.server.service.acquire(blocking=False))
            request.do_GET()
            request.respond.assert_not_called()
            request.send_error.assert_called_once_with(403)
            request.server.service.release()
            request.do_GET()
            request.respond.assert_called_once()

    def test_serial_origin_waits_instead_of_refusing(self):
        request = object.__new__(fixture.Request)
        request.server = Mock(job={"cause": "serial"})
        request.respond = Mock()
        request.do_GET()
        request.server.service.acquire.assert_called_once_with(blocking=True)
        request.respond.assert_called_once()
        request.server.service.release.assert_called_once()

    @unittest.skipUnless(hasattr(netpath.os, "WNOWAIT"), "needs waitid without reaping")
    def test_socket_probe_may_race_a_clean_client_exit(self):
        with patch.object(netpath.Host, "waits", return_value={}), \
                patch("netpath.subprocess.run", side_effect=subprocess.CalledProcessError(1, ["nsenter"])), \
                patch("netpath.os.waitid") as exited:
            host = netpath.Host(17)
            exited.return_value = None
            with self.assertRaises(subprocess.CalledProcessError):
                host.sample()
            exited.return_value = Mock(si_status=1)
            with self.assertRaises(subprocess.CalledProcessError):
                host.sample()
            exited.return_value = Mock(si_status=0)
            host.sample()
            self.assertEqual(host.established, [])
            self.assertTrue(exited.call_args.args[2] & netpath.os.WNOWAIT)

    def test_jump_counts_only_new_ordered_bytes_until_restart(self):
        client = Mock()
        def sample(position, mib, requests):
            return (position, position is None, False, {
                "selected-requests": requests, "ordered-available-bytes": mib << 20,
                "received-bytes": 200 << 20,
            })
        client.sample.side_effect = [sample(2, 30, 4), sample(None, 31, 1), sample(None, 32, 1),
                                     sample(304, 39, 1), sample(306, 55, 4)]
        with patch("clients.time.monotonic", side_effect=[1, 1.125, 1.25, 1.75, 4]):
            result = clients.observe(client, {"seconds": 10, "played": 4, "video": True, "preroll": 1.6}, 0)
        jump = result["seeks"][0]
        # The old request delivered another MiB while mpv processed the seek.
        # The fixture did not begin sending the first new range until 150 ms.
        simulator.jump_progress(jump, 1.15)
        self.assertEqual(jump["ordered_bytes"], 8 << 20)
        self.assertEqual(jump["ordered_ms"], {"256": 250, "1024": 250, "2048": 750,
                                              "4096": 750, "8192": 750})
        self.assertEqual(jump["requests_at_restart"], 1)
        self.assertAlmostEqual(jump["decode_from"], 302.4)

    def test_next_film_reuses_only_numeric_playback_evidence(self):
        sample = {"requests": 2, "http-version": 20, "range-bytes": 256 << 10,
                  "ordered-bytes-per-second": 3000000, "ttfb-ms": 7.0, "source": 2,
                  "updated-at-ms": 1000000, "samples": 3, "demand-bps": 20000000, "winner": 1}
        metrics = {"primary-origin-match": True, "transport-samples": [
            {**sample, "unexpected": "private"}, {**sample, "source": 1}]}
        self.assertEqual(clients.playback_samples(metrics), [sample])
        metrics["primary-origin-match"] = False
        self.assertEqual(clients.playback_samples(metrics), [])

    def test_single_prior_is_a_winner_at_the_fixture_demand(self):
        helper = Mock()
        with patch("clients.importlib.util.spec_from_file_location"), \
                patch("clients.importlib.util.module_from_spec", return_value=helper):
            clients.Library(dict(helper="unused", library="unused", cause="link", requests=0, maximum=8,
                                 video=dict(bitrate=23000000, size=100000000, duration=35),
                                 tls=True, single_prior=True))
        facts = helper.Player.return_value.configure.call_args.kwargs
        self.assertEqual(facts["max_requests"], 8)
        self.assertEqual(facts["fixed_requests"], 0)
        point, = facts["transport_samples"]
        self.assertEqual((point["winner"], point["demand-bps"]), (1, 23000000))
        self.assertEqual((point["requests"], point["range-bytes"]), (1, 64 << 10))

    def test_training_does_not_use_the_evaluation_seed_or_another_origin(self):
        def row(seed, **extra):
            return dict(dict(name="far", cause="link", seed=seed, policy="auto", build="A", requests=0, tls=True,
                             status="ok", playback_samples=[{"source": 2, "samples": seed}]), **extra)
        rows = [row(11), row(12), row(13, status="host-busy"), row(14, name="near"),
                row(15, cause="ttfb"), row(16, build="B"), row(17, requests=1, policy="fixed-1")]
        self.assertEqual(simulator.first_film(rows, row(12)), [{"source": 2, "samples": 11}])
        self.assertEqual(simulator.first_film(rows, row(99, name="other")), [])
        direct = row(11, requests=0, tls=True)
        del direct["policy"]
        self.assertEqual(simulator.first_film([direct], row(12, tls=True)), [{"source": 2, "samples": 11}])
        self.assertEqual(simulator.first_film([direct], row(12, tls=False)), [])

    def video_client(self, **changes):
        helper = Mock()
        job = dict(helper="unused", library="unused", cause="link", requests=0,
                   video=dict(bitrate=23000000, size=100000000, duration=35), tls=True)
        job.update(changes)
        with patch("clients.importlib.util.spec_from_file_location"), \
                patch("clients.importlib.util.module_from_spec", return_value=helper):
            client = clients.Library(job)
        return client, helper.Player.call_args.kwargs

    def test_desktop_video_uses_the_player_options_and_explicit_grant(self):
        client, options = self.video_client(cache_mib=1024, grant_mib=0)
        self.assertEqual(int(options["demuxer-max-bytes"]), 1024 << 20)
        self.assertEqual(int(options["demuxer-max-back-bytes"]), 512 << 20)
        self.assertEqual(options["demuxer-readahead-secs"], "1")
        self.assertNotIn("cache-pause-initial", options)
        self.assertNotIn("cache-pause-wait", options)
        self.assertEqual(int(options["curl-buffer-size"]), 8 << 20)
        self.assertEqual(int(options["curl-max-request-size"]), 4 << 20)
        self.assertEqual(options["curl-parallel-requests"], "16")
        self.assertEqual(client.player.configure.call_args.kwargs["max_requests"], 16)
        self.assertTrue(client.player.configure.call_args.kwargs["explore"])
        grant, = client.player.transport_control.call_args.args
        self.assertEqual(grant["joint-extra-grant-bytes"], 0)
        client, options = self.video_client(cache_mib=64, grant_mib=32, cause="limited-cpu")
        self.assertEqual(int(options["demuxer-max-bytes"]), 64 << 20)
        self.assertEqual(int(options["curl-buffer-size"]), 4 << 20)
        grant, = client.player.transport_control.call_args.args
        self.assertEqual(grant["joint-extra-grant-bytes"], 32 << 20)

    def test_video_budgets_share_the_same_memory_as_the_player(self):
        for cause, total, grant in (("link", 1536, 64), ("limited-cpu", 192, 32)):
            client, options = self.video_client(cause=cause)
            cache = int(options["demuxer-max-bytes"]) + int(options["demuxer-max-back-bytes"])
            control, = client.player.transport_control.call_args.args
            self.assertEqual(control["joint-extra-grant-bytes"], grant << 20)
            self.assertEqual(cache, (total - grant) << 20)

    def test_video_scores_the_picture_once_output_is_confirmed(self):
        client, _ = self.video_client()
        client.load = Mock()
        client.seek = Mock()

        def sample():
            client.picture_at = next(pictures)
            return next(positions), False, False, {}

        pictures = iter((.7, .7, 3.5, 3.5))
        positions = iter((.1, 2, 304.04, 306.08))
        client.sample = sample
        with patch("clients.time.monotonic", side_effect=[1, 3, 4, 6]):
            result = clients.observe(client, {"seconds": 10, "played": 4, "video": True}, 0)
        self.assertEqual(result["first_progress_ms"], 1000)
        self.assertEqual(result["first_picture_ms"], 700)
        self.assertEqual(result["seeks"][0]["picture_ms"], 500)
        self.assertEqual(result["checkpoints"]["end"]["first_s"], .7)
        self.assertEqual(result["checkpoints"]["end"]["jumps_s"], [.5])

    def test_a_stationary_picture_does_not_end_the_wait(self):
        client, _ = self.video_client()
        client.load = client.seek = Mock()
        client.picture_at = .5

        def sample():
            client.picture_at, position, blocked = next(events)
            return position, blocked, False, {}

        events = iter([(.5, 0, True), (.5, .04, False), (.5, 2, False),
                       (4.5, 304, False), (4.5, 304, True), (4.5, 304.04, False),
                       (4.5, 306.08, False)])
        client.sample = sample
        with patch("clients.time.monotonic", side_effect=[1, 2, 4, 5, 6, 9, 11]):
            result = clients.observe(client, {"seconds": 12, "played": 4, "video": True}, 0)
        self.assertEqual(result["first_picture_ms"], 500)
        self.assertEqual(result["first_progress_ms"], 2000)
        self.assertEqual(result["seeks"][0]["picture_ms"], 500)
        self.assertEqual(result["seek_ms"], 5000)
        self.assertEqual(result["checkpoints"]["end"]["first_s"], 2)
        self.assertEqual(result["checkpoints"]["end"]["jumps_s"], [5])
        self.assertEqual(result["stall_count"], 0)

    def test_later_timeouts_preserve_earlier_points(self):
        client = Mock()
        client.sample.side_effect = [
            (1, False, False, {}), (30, False, False, {}),
            (360, False, False, {}), (390, False, False, {}), (390, True, False, {}),
        ]
        with patch("clients.time.monotonic", side_effect=[1, 30, 32, 62, 70]):
            result = clients.observe(client, {"seconds": 70, "played": 300, "video": True}, 0)
        self.assertEqual(result["status"], "playback-timeout")
        self.assertEqual(list(result["checkpoints"]), ["start", "60"])
        self.assertEqual(result["checkpoints"]["60"]["jumps_s"], [2])
        client.seek.assert_called_once_with(360)

    def test_single_jump_at_media_time_preserves_later_checkpoints(self):
        client = Mock()
        client.sample.side_effect = [
            (1, False, False, {}), (30, False, False, {}), (45, False, False, {}),
            (360, False, False, {}), (375, False, False, {}), (405, False, False, {}),
        ]
        with patch("clients.time.monotonic", side_effect=[1, 30, 45, 47, 62, 92]):
            result = clients.observe(client, {"seconds": 120, "played": 90, "video": True,
                                              "jump_at": 45}, 0)
        self.assertEqual(result["status"], "ok")
        self.assertEqual(result["seek_at_s"], 45)
        self.assertEqual(result["checkpoints"]["60"]["jumps_s"], [2])
        self.assertEqual(result["checkpoints"]["90"]["jumps_s"], [2])
        client.seek.assert_called_once_with(360)

    def test_interval_regret_chooses_the_best_fixed_for_that_interval(self):
        rows = []
        for policy, first, end in [("auto", 3, 6), ("1", 1, 5), ("2", 5, 7)]:
            rows.append(dict(name="test", cause="link", seed=1, build="A", policy=policy,
                             status="ok", checkpoints={"start": dict(loss_s=first),
                                                       "60": dict(loss_s=end)}))
        start, end = simulator.regret(rows, ["start", "60"])
        self.assertEqual(end["fixed"], "1")
        self.assertEqual(end["interval_fixed"], "2")
        self.assertEqual(end["interval_regret_s"], 1)

    def test_failed_start_cannot_win_on_an_unverified_position(self):
        client = Mock()
        client.sample.return_value = (120, False, True, {})
        with patch("clients.time.monotonic", return_value=1):
            result = clients.observe(client, {"seconds": 3}, 0)
        self.assertEqual(result["checkpoints"], {})

    def test_second_jump_cannot_finish_on_stale_position(self):
        client = Mock()
        client.sample.side_effect = [
            (30, False, False, {}), (360, False, False, {}),
            (390, False, False, {}), (600, False, False, {}), (601, False, False, {}),
        ]
        with patch("clients.time.monotonic", side_effect=[30, 32, 62, 272, 273]):
            result = clients.observe(client, {"seconds": 273, "played": 300, "video": True}, 0)
        self.assertEqual(result["status"], "seek-timeout")
        self.assertEqual(result["seeks"][-1]["target"], 900)

    def test_tls_sweep_compares_every_protocol_on_the_same_origin(self):
        cases = simulator.sweep({"seed": 7, "tls": True}, 8, [256, 1024, 4096])
        self.assertEqual(len(cases), 1 + 3 * (1 + 8 * 3 + 7))
        self.assertEqual(len({case["policy"] for case in cases}), len(cases))
        for mode in ("http1", "tcp", "prefer-h3"):
            group = [case for case in cases if case.get("mode") == mode]
            self.assertEqual(sum(case["range_cap"] == 0 for case in group), 1)
            self.assertEqual({case["requests"] for case in group}, set(range(1, 9)))

    def test_negotiated_fallback_is_missing_coverage(self):
        row = {"protocols": [20], "status": "ok"}
        simulator.check_protocol(row, "prefer-h3")
        self.assertEqual(row["status"], "protocol-fallback")
        simulator.check_protocol(row, "tcp")
        self.assertEqual(row["status"], "protocol-fallback")

    def test_no_ranges_is_sequential(self):
        client = Mock()
        client.sample.side_effect = [(1, False, False, {}), (3, False, False, {})]
        with patch("clients.time.monotonic", side_effect=[1, 3]):
            result = clients.observe(client, {"seconds": 3, "cause": "no-ranges"}, 0)
        self.assertEqual(result["status"], "ok")
        client.seek.assert_not_called()

    @unittest.skipUnless(shutil.which("ffmpeg"), "needs ffmpeg")
    def test_front_and_tail_index_decode(self):
        for tail in (True, False):
            with self.subTest(tail=tail), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                spec = fixture.video(root, 2, tail, seconds=1)
                movie = fixture.Movie((root / "header").read_bytes(), (root / "sample").read_bytes(),
                                      spec["frames"], (root / "tail").read_bytes())
                self.assertEqual(movie.size, spec["size"])
                path = root / "check.mp4"
                path.write_bytes(movie.read(0, movie.size))
                subprocess.run(["ffmpeg", "-nostdin", "-xerror", "-loglevel", "error", "-threads", "1",
                                "-i", str(path), "-f", "null", "-"], check=True, timeout=10)

    def test_played_seconds_exclude_seeks_and_buffering(self):
        client = Mock()
        client.sample.side_effect = [
            (.1, False, False, {}), (2.1, False, False, {}),
            (60, True, False, {}), (60, False, False, {}),
            (61, True, False, {}), (61, False, False, {}), (63, False, False, {}),
        ]
        with patch("clients.time.monotonic", side_effect=[1, 3, 4, 6, 7, 9, 11]):
            result = clients.observe(client, {"seconds": 15, "played": 5}, 0)
        self.assertEqual(result["status"], "ok")
        self.assertEqual(result["checkpoints"]["5"]["stopped_s"], 2)
        self.assertEqual(result["checkpoints"]["5"]["jumps_s"], [3])
        self.assertEqual(result["elapsed_s"], 11)

    def test_video_requires_restart_and_output_frame(self):
        client, _ = self.video_client()
        client.player.get.reset_mock()
        client.player.lib.mpv_get_property_async.return_value = 0
        event = client.player.lib.mpv_wait_event.return_value.contents
        event.id = 0
        client.seek(60)
        client.property_changed(b"time-pos", 60)
        client.property_changed(b"video-frame-info", {"picture-type": "I"})
        client.handle(Mock(id=21))  # a late restart from the previous position
        self.assertIsNone(client.sample()[0])
        client.handle(Mock(id=20))
        client.handle(Mock(id=21))
        client.property_changed(b"time-pos", 60)
        self.assertIsNone(client.sample()[0])
        client.property_changed(b"video-frame-info", {"picture-type": "I"})
        self.assertEqual(client.sample()[0], 60)
        client.player.get.assert_not_called()

    def test_cache_pauses_use_the_same_wait_as_the_player(self):
        client, _ = self.video_client()
        with patch("clients.time.monotonic", side_effect=[1, 60, 181]):
            for _ in range(3):
                client.property_changed(b"paused-for-cache", True)
                client.property_changed(b"paused-for-cache", False)
        calls = client.player.lib.mpv_set_property_async.call_args_list
        self.assertEqual([call.args[4]._obj.value for call in calls], [b"1", b"4", b"1"])

    def test_virtual_video_reads_across_sample_and_index_boundaries(self):
        movie = fixture.Movie(b"start", b"abc", 4, b"end")
        self.assertEqual(movie.size, 20)
        self.assertEqual(movie.read(3, 8), b"rtabcabc")
        self.assertEqual(movie.read(10, 30), b"cabcabcend")
        self.assertEqual(movie.read(18, 1), b"n")

    def test_loss_counts_interruption_once_and_excludes_live_read_ahead(self):
        sample = {
            "received-bytes": 10 << 20,
            "consumer-delivered-bytes": 5 << 20,
            "retained-bytes": 4 << 20,
            "started-requests": 10,
            "curl-thread-cpu-seconds": 2,
        }
        point = clients.checkpoint(1, [2], [[9, 3]], sample, 10, 2)
        self.assertAlmostEqual(point["loss_s"], 12 + .01 + .04 + .001 + .002 + .002)
        self.assertAlmostEqual(point["loss_half_s"], 10.5 + .5 * (.01 + .04 + .001 + .002 + .002))
        self.assertEqual(point["discarded_bytes"], 1 << 20)

    def test_lan_screen_keeps_count_and_size_separate(self):
        cases = simulator.sweep({"seed": 7, "tls": True, "screen": True}, 8, None)
        self.assertEqual({(p["requests"], p.get("range_cap")) for p in cases},
                         {(0, None), (1, 0), (1, 65536), (1, 4 << 20),
                          (2, 4 << 20), (4, 65536), (4, 4 << 20), (8, 4 << 20)})
        self.assertTrue(all(p.get("mode", "auto") == "auto" for p in cases))

    def test_screen_covers_fixed_app_settings_and_an_equal_ceiling(self):
        cases = simulator.sweep({"seed": 7, "screen": True}, 8, None)
        for count in (1, 2, 4):
            ceilings = {p["maximum"] for p in cases
                        if p["requests"] == count and p["range_cap"] == 4 << 20}
            self.assertEqual(ceilings, {count, 8})

    def test_regret_pairs_whole_blocks_and_keeps_failures(self):
        def run(seed, policy, loss, status="ok"):
            return dict(name="test", cause="link", seed=seed, build="A", policy=policy,
                        status=status, checkpoints={"start": {"loss_s": loss}} if loss else {})

        rows = [
            run(1, "auto", 3), run(1, "1", 4), run(1, "4", 2),
            run(2, "auto", 99), run(2, "1", 1), run(2, "4", None, "host-busy"),
            run(3, "auto", None, "no-start"), run(3, "1", 4), run(3, "4", 2),
        ]
        result, = simulator.regret(rows, ["start"])
        self.assertEqual(result["fixed"], "4")
        self.assertEqual(result["blocks"], 2)
        self.assertEqual(result["auto_failures"], 1)
        self.assertIsNone(result["regret_s"])
        result, = simulator.regret(rows[:6], ["start"])
        self.assertEqual(result["regret_s"], 1)

    def test_paired_uncertainty_and_weight_sensitivity(self):
        rows = []
        for seed in range(5):
            for policy, loss, half in [("auto", 3, 2), ("1", 2, 2), ("2", 2.5, 1.5)]:
                point = dict(loss_s=loss, loss_half_s=half, loss_double_s=2 * loss)
                rows.append(dict(name="test", cause="link", seed=seed, build="A", policy=policy,
                                 status="ok", checkpoints={"end": point}))
        result, = simulator.regret(rows, ["end"])
        self.assertEqual(result["regret_ci_s"], [1, 1])
        self.assertEqual(result["validation_blocks"], 10)
        self.assertEqual(result["fixed_half"], "2")
        self.assertEqual(result["fixed_double"], "1")

    def test_busy_comparison_invalidates_both_builds(self):
        rows = [dict(name="test", cause="link", seed=1, build=build, policy=policy,
                     status="ok", checkpoints={"start": {"loss_s": 1}})
                for build in ("A", "B") for policy in ("1", "auto")]
        rows[-1]["status"] = "host-busy"
        self.assertEqual([r["blocks"] for r in simulator.regret(rows, ["start"])], [0, 0])

    def test_jump_request_must_cover_the_target(self):
        events = [
            dict(s=1, action="connected", connection=1),
            dict(s=5.01, action="request", connection=1, offset=0, end=20),
            dict(s=5.25, action="request", connection=1, offset=100, end=200),
        ]
        jump = simulator.jump_request(events, 5, 150)
        self.assertTrue(jump["reused"])
        self.assertEqual(jump["arrival_ms"], 250)
        self.assertIsNone(simulator.jump_request(events, 5, 200))

    def test_preroll_offset_is_a_whole_sample(self):
        movie = dict(header=803, bitrate=23000000)
        self.assertEqual(simulator.movie_offset(movie, 302.4), 869400803)
        self.assertEqual(simulator.movie_offset(movie, 302.41), 869400803)

    def test_tls_jump_uses_downstream_identity(self):
        events = [
            dict(s=1, action="request", connection=1, downstream=9, offset=0, end=20),
            dict(s=5.1, action="request", connection=2, downstream=9, offset=100, end=200),
        ]
        self.assertTrue(simulator.jump_request(events, 5, 150)["reused"])
        events[-1]["downstream"] = 10
        self.assertFalse(simulator.jump_request(events, 5, 150)["reused"])

    def test_jump_can_reuse_the_first_connection_and_still_wait_on_a_new_one(self):
        events = [
            dict(s=1, action="request", connection=1, downstream=9, offset=0, end=20),
            dict(s=5.1, action="request", connection=2, downstream=9, offset=100, end=115),
            dict(s=5.2, action="request", connection=3, downstream=8, offset=250, end=270),
            dict(s=5.3, action="request", connection=4, downstream=7, offset=115, end=130),
            dict(s=5.4, action="request", connection=5, downstream=9, offset=130, end=250),
        ]
        self.assertTrue(simulator.jump_request(events, 5, 100)["reused"])
        self.assertEqual(simulator.cold_packets(events, 5, 100, 10), [2, 3, 16])
        self.assertEqual(simulator.cold_packets(events[:2], 5, 100, 10), [])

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
