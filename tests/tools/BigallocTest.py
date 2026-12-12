#!/usr/bin/env python3
"""Live-table accounting of the webOS bigalloc tracer, on the host."""
import os
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / "tools/webos-native/bigalloc"
CHURN = ROOT / "tests/tools/bigalloc/churn.c"


def dump_sizes(path):
    sizes, summary = [], None
    for line in path.read_text().splitlines():
        if line.startswith("# live_big_allocs="):
            summary = line
        elif line:
            sizes.append(int(line.split()[0]))
    return sorted(sizes), summary


class BigallocTableTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = pathlib.Path(cls.tmp.name) / "churn"
        subprocess.run(["cc", "-O2", "-Wall", "-Werror", f"-I{SOURCE}", "-o", str(cls.binary),
                        str(CHURN), "-ldl", "-lpthread"], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def churn(self, keep):
        out = pathlib.Path(self.tmp.name) / f"dump-{keep}"
        env = dict(os.environ, BIGALLOC_OUTPUT=str(out), BIGALLOC_DUMP_SEC="3600",
                   BIGALLOC_THRESHOLD=str(1 << 20))
        run = subprocess.run([str(self.binary), str(keep)], env=env, capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)
        expected = sorted(int(line) for line in run.stdout.split())
        sizes, summary = dump_sizes(out)
        return expected, sizes, summary

    def test_everything_freed_leaves_no_live_entries(self):
        expected, sizes, summary = self.churn(0)
        self.assertEqual(expected, [])
        self.assertEqual(sizes, [])
        self.assertEqual(summary, "# live_big_allocs=0 total_bytes=0")

    def test_dump_lists_exactly_the_allocations_still_live(self):
        expected, sizes, summary = self.churn(16)
        self.assertEqual(len(expected), 16)
        self.assertEqual(sizes, expected)
        self.assertEqual(summary, f"# live_big_allocs=16 total_bytes={sum(expected)}")


if __name__ == "__main__":
    unittest.main()
