#!/usr/bin/env python3
"""The Apple runner-health sampler judges runners by simctl latency, free
memory and busy CPU rather than load average, and never starts CoreSimulator
on a leg that does not use it."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import textwrap
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
SAMPLER = ROOT / "tools/apple/runner-health.sh"

# Stand-ins for the macOS commands one sample reads.
STUBS = {
    "sysctl": """
        case "$2" in
          vm.loadavg) echo '{ 412.50 300.00 200.00 }' ;;
          vm.swapusage) echo 'total = 0.00M  used = 0.00M  free = 0.00M  (encrypted)' ;;
        esac""",
    "memory_pressure": "echo 'System-wide memory free percentage: 41%'",
    "df": "printf 'Filesystem 1G-blocks Used Available\\n/dev/disk3s5 460 400 37\\n'",
    "ps": """
        case "$2" in
          pcpu=,rss=,comm=) printf ' 70.5 204800 clang++\\n 30.0 10240 mdworker_shared\\n  9.5 1024 mds\\n' ;;
          rss=,pcpu=,comm=) printf ' 204800 70.5 clang++\\n' ;;
          *) printf 'PID\\n1\\n2\\n' ;;
        esac""",
    # The CoreSimulatorService check answers from the test; the coresim
    # process count (any other -f pattern) finds nothing.
    "pgrep": """
        [ "$2" = com.apple.CoreSimulator.CoreSimulatorService ] && exit "$SERVICE_STATUS"
        exit 1""",
    "xcrun": """
        echo "$*" >>"$XCRUN_CALLS"
        echo '    iPhone 16 (00000000-0000-0000-0000-000000000000) (Booted)'""",
}


def sample_line(t, load, free, simctl, cpu, booted=0):
    return (f"sample t={t} load1={load} free_pct={free} swap_used_mb=0 procs=500 disk_free_gb=30 "
            f"simctl_ms={simctl} booted={booted} coresim=4 top5_cpu_pct={cpu}\n"
            f"  cpu {cpu}% rss=10MB busy-at-{t}\n  mem rss=10MB 1.0% busy-at-{t}\n")


@unittest.skipUnless(os.name == "posix" and shutil.which("bash") and shutil.which("perl"),
                     "the sampler is a bash script that needs perl")
class RunnerHealthTest(unittest.TestCase):
    def setUp(self):
        self.work = Path(tempfile.mkdtemp(prefix="runner-health-test-"))
        self.addCleanup(shutil.rmtree, self.work, ignore_errors=True)

    def summary(self, samples):
        log = self.work / "samples.log"
        log.write_text("".join(samples))
        result = subprocess.run(["bash", str(SAMPLER), "summary", str(log)],
                                capture_output=True, text=True, check=True, timeout=30)
        lines = result.stdout.splitlines()
        fields = dict(pair.split("=", 1) for pair in lines[0].split()[1:])
        return fields, lines[1:]

    def test_the_slowest_simctl_answer_is_the_worst_moment_not_the_highest_load(self):
        fields, rest = self.summary([
            sample_line("10:00:00", 800.0, 40, 900, 60),
            sample_line("10:00:20", 20.0, 55, 31000, 210),
            sample_line("10:00:40", 9.0, 60, 1200, 30),
        ])
        self.assertEqual(fields["max_load1"], "800")  # still reported, as description
        self.assertEqual(fields["max_simctl_ms"], "31000")
        self.assertEqual(fields["slow_simctl"], "1")
        self.assertEqual(fields["simctl_samples"], "3")
        self.assertEqual(fields["max_top5_cpu_pct"], "210")
        self.assertEqual(fields["alert"], "slow_simctl")
        self.assertEqual(fields["worst_at"], "10:00:20")
        self.assertIn("runner-health worst  cpu 210% rss=10MB busy-at-10:00:20", rest)
        self.assertTrue(any(line.startswith("::warning title=Apple runner health::slow_simctl") for line in rest))

    def test_low_free_memory_alerts_and_load_alone_never_does(self):
        healthy, rest = self.summary([sample_line("11:00:00", 699.0, 60, "-", 50)])
        self.assertEqual(healthy["alert"], "none")
        self.assertFalse(any(line.startswith("::warning") for line in rest))

        fields, rest = self.summary([
            sample_line("11:00:00", 699.0, 60, "-", 50),
            sample_line("11:00:20", 30.0, 4, "-", 120),
        ])
        self.assertEqual(fields["max_simctl_ms"], "-")
        self.assertEqual(fields["simctl_samples"], "0")
        self.assertEqual(fields["alert"], "low_free")
        self.assertEqual(fields["worst_at"], "11:00:20")
        self.assertTrue(any(line.startswith("::warning title=Apple runner health::low_free") for line in rest))

    def sample_with_service(self, running):
        stubs = self.work / "bin"
        stubs.mkdir()
        for name, body in STUBS.items():
            (stubs / name).write_text("#!/usr/bin/env bash\n" + textwrap.dedent(body).strip() + "\n")
            (stubs / name).chmod(0o755)
        calls = self.work / "xcrun-calls"
        out = self.work / "health"
        env = dict(os.environ, PATH=f"{stubs}{os.pathsep}{os.environ['PATH']}", RUNNER_HEALTH_INTERVAL="30",
                   SERVICE_STATUS="0" if running else "1", XCRUN_CALLS=str(calls), GITHUB_WORKSPACE=str(self.work))
        subprocess.run(["bash", str(SAMPLER), "start", str(out)], env=env, check=True, timeout=30,
                       stdout=subprocess.DEVNULL)
        log = out / "samples.log"
        deadline = time.monotonic() + 20
        while "sample " not in (log.read_text() if log.exists() else "") and time.monotonic() < deadline:
            time.sleep(0.1)
        stop = subprocess.run(["bash", str(SAMPLER), "stop", str(out)], env=env, capture_output=True, text=True,
                              check=True, timeout=30)
        return log.read_text(), calls.read_text() if calls.exists() else "", stop.stdout

    def test_simctl_is_never_asked_while_coresimulator_is_not_running(self):
        samples, calls, summary = self.sample_with_service(running=False)
        self.assertEqual(calls, "")
        self.assertIn("simctl_ms=- booted=0", samples)
        self.assertIn("top5_cpu_pct=110", samples)
        self.assertIn("max_simctl_ms=- slow_simctl=0 simctl_samples=0 max_top5_cpu_pct=110", summary)

    def test_a_running_coresimulator_is_still_timed(self):
        samples, calls, summary = self.sample_with_service(running=True)
        self.assertIn("simctl list devices booted", calls)
        self.assertRegex(samples, r"simctl_ms=[0-9]+ booted=1 ")
        self.assertRegex(summary, r"simctl_samples=[1-9]")


if __name__ == "__main__":
    unittest.main()
