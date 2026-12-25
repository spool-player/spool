#!/usr/bin/env python3
"""Run one of several equal parts of mpv's curl transport tests.

curl_shard.py INDEX COUNT CURL_TRANSPORT_PY [ARGUMENTS...]

Each test plays for some seconds against a server of its own, so the parts can
run side by side. Tests are dealt out in order: a new one always lands in a part.
INDEX "alone" runs those that no part has, because they need a quiet machine.
"""
import importlib.util
import os
import sys
import unittest


# On a busy machine a fast server looks slow, and the player is right to open more connections.
ALONE = {"CurlTransport.test_slow_lan_origin_keeps_one_streaming_request"}


def part(names, index, count):
    if missing := ALONE.difference(names):
        raise SystemExit(f"no such test: {', '.join(sorted(missing))}")
    if index == "alone":
        return [name for name in names if name in ALONE]
    if not 0 <= int(index) < count:
        raise SystemExit(f"part {index} of {count} does not exist")
    return [name for name in names if name not in ALONE][int(index)::count]


def main():
    index, count, script, *arguments = sys.argv[1:]
    spec = importlib.util.spec_from_file_location("curl_transport", script)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    names = [test.id().removeprefix("curl_transport.")
             for suite in unittest.defaultTestLoader.loadTestsFromModule(module) for test in suite]
    chosen = part(names, index, int(count))
    if not chosen:
        raise SystemExit("no tests in this part")
    print(f"part {index} of {count}: {len(chosen)} of {len(names)} tests", flush=True)
    os.execv(sys.executable, [sys.executable, script, *arguments, *chosen])


if __name__ == "__main__":
    main()
