#!/usr/bin/env python3
"""Run one of several equal parts of mpv's curl transport tests.

curl_shard.py INDEX COUNT CURL_TRANSPORT_PY [ARGUMENTS...]

Each test plays for some seconds against a server of its own, so the parts can
run side by side. Tests are dealt out in order: a new one always lands in a part.
"""
import importlib.util
import os
import sys
import unittest


def part(names, index, count):
    if not 0 <= index < count:
        raise SystemExit(f"part {index} of {count} does not exist")
    return names[index::count]


def main():
    index, count, script, *arguments = sys.argv[1:]
    spec = importlib.util.spec_from_file_location("curl_transport", script)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    names = [test.id().removeprefix("curl_transport.")
             for suite in unittest.defaultTestLoader.loadTestsFromModule(module) for test in suite]
    chosen = part(names, int(index), int(count))
    if not chosen:
        raise SystemExit("no tests in this part")
    print(f"part {index} of {count}: {len(chosen)} of {len(names)} tests", flush=True)
    os.execv(sys.executable, [sys.executable, script, *arguments, *chosen])


if __name__ == "__main__":
    main()
