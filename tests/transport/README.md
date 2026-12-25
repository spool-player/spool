# Routed playback scenarios

Use the native shell on Linux with the mpv submodule checked out. Each job
creates its own user, PID and network namespaces. The only external inputs
at run time are the selected player, its local test helper and the fixture
tools. There is no need for sudo, a display, a media account or a live server.

```sh
nix develop .#native
sim=tools/test-transport-netns.sh
mpv="$PWD/build/linux-release/mpv-prefix/lib/libmpv.so"
"$sim" --list
"$sim" --check --output build/path-check.json
"$sim" --quick --libmpv "$mpv" --output build/quick.json
"$sim" --full --libmpv "$mpv" --jobs 6 --repeat 3 --output build/full.json
"$sim" --profile lte-poor --profile 5g --cause link --cause per-connection \
    --libmpv "$mpv" --compare "$candidate" --repeat 3 --output build/compare.json
"$sim" --spool "$PWD/build/linux-release/install/bin/spool" --bitrate 1800 \
    --profile train --output build/app.json
python3 tests/transport/test_simulator.py
```

Set `candidate` to a second libmpv with the same transport API. Both builds
use the same helper, media and seeds. Override `--transport-helper` for an
out-of-tree mpv checkout. Use `--requests 1` to pin a single request or
leave it at 0 for automatic selection. The full run covers each profile,
then each non-link cause in isolation. Repeat `--profile` and `--cause`
to run a different cross product. The default job limit is four, maximum six.

With `--spool`, a case is only `ok` if the screen was right as well. It is
`clock-went-back` when the clock jumped back without a seek, and `wrong-sign`
when a stall longer than a second had no Buffering sign, or a hiccup did.

The quick set watches each case for nine seconds. The full set watches for
18 seconds, extended to 26 on the train. Use `--seconds` to override this,
including cutting a trace short. Exit 77 indicates missing prerequisites,
no namespace support or a PC too busy to measure. Calibration mismatches and harness errors fail the
command. Quick playback failures also fail it. The matrix records playback
failures as measurements so even a poor baseline can be compared.

CTest runs the quick set as `transport-routed-playback`, with the other
`performance` tests (`ctest -L performance`). CI runs only the calculation
tests, `transport-simulator`. The loopback runs without these options, such as
`--lan-slow-origin` and `--auto-wan`, keep their own acceptance criteria.

## Path and calibration

The client and server each have a veth pair to a forwarding router. TSO,
GSO and GRO are disabled on all four ends. The router applies netem to
each egress independently, including the ACK path. Each packet limit
covers the one-way bandwidth-delay product plus the requested queue at
1500 bytes per packet. Smaller packets consume a slot too. Variable slot
intervals model scheduling jitter without assigning independently randomized
release times to consecutive packets. The four Gilbert-Elliott parameters
are percentages for entering and leaving the bad state, then loss in the
bad and good states. The train really renumbers the client after the long
outage. All addresses are private to the test topology.

Each entry in `profiles.json` says what it stands for. Poor LTE and 5G change
speed in plain steps of our own, chosen to exercise collapses, a one-second
hole and a recovery, and are not fitted to any real network. `--profiles FILE`
adds more profiles in the same format for `--profile` and `--list`.

`--check` uses a known 40 ms RTT, 12/4 Mbit/s, 1% independent loss and
120 ms queue. Both endpoints share the monotonic clock. Each sends 1,000
sparse packets to check delay, loss and ordering, then offers 125% load.
The receiver measures the settled rate and delay growth. Tolerances are
4 ms per leg, 12% rate, 30% queue growth and 1.5 percentage points of loss
with a nonzero lower bound. This check establishes that shaping works on
this kernel. It does not predict TCP goodput on each profile.

## Busy PC

`host` in each run says what the PC did to it. `cpu_wait_pct` adds up the
time its threads were ready but had no CPU, as a share of the run. It stays
below 55 even beside parallel compiles. Spool draws in software and starts
near 40, so give it fewer `--jobs` on a loaded PC. `clamped_samples` counts
seconds in which the kernel had cut the client's receive windows to four
segments because memory was short, which makes any link look slow. Above 60,
or from two clamped seconds, the run is `host-busy`. It counts as neither a
pass nor a failure, stays out of the medians and makes a comparison
`invalid`.

## What to compare

The library client uses timed null audio and 6.144 Mbit/s PCM over range
HTTP. The app client uses Spool's local play-url control under a private
Xvfb session with software GL and a throwaway data directory. FFmpeg
transcodes one test pattern to 600, 1800 and 4800 kbit/s MP4 variants
before timing starts. All variants are served concurrently. A run selects
one rendition. It does not force an adaptive switch or test provider negotiation.
The reader case uses quarter-speed libmpv and is omitted for Spool.

The table shows medians. JSON summaries include minima and maxima.
The second build wins first on fewer failed runs, then on lower total
median startup, stall and seek time. Differences within 100 ms or 10%
of the baseline count as the same. Two completely failed groups tie.
Treat this as a playback heuristic. Check the raw spread and CPU before
drawing conclusions from close results.

* `first_byte_ms` is the first observed libmpv body byte, or the first TCP
  response bytes visible to the offscreen app through `ss`. `first_progress_ms`
  is the first advancing, unblocked playback position, used for Spool too.
  Sampling is about 25 ms for libmpv and 80 ms for Spool. Missing values
  stay null. A seek to 60 s is issued after 45% of the observation window
  and startup. `stalls` contains start and duration pairs in seconds,
  excluding startup and the seek. A stall still open at the end is clipped.
* `capacity_pct` divides fetched body bytes by the integrated raw downstream
  budget, including outages. Normal playback may intentionally leave room.
  For libmpv, waste is received minus consumer-delivered bytes at stop,
  including pending read-ahead. For Spool's local URL path, the origin
  counts acknowledged HTTP body bytes and repeated byte ranges as waste.
  These two waste estimates should only be compared within a client type.
* `connections` counts accepted media TCP connections. `cpu_s` includes the
  library client process or the app and its isolated display processes.
  `queue_p95_ms` subtracts the base one-way delay from the 95th percentile
  of received probe delays. Radio scheduling and host jitter contribute.
  `probes` contains send time in seconds and one-way delay in milliseconds.
* Align `samples`, `truth` and `origin_events` by `s` since load. The truth
  timeline gives the configured link rate, competing load, active server
  caps, reader demand and their limiting ceiling as applicable. A reset
  is a point event. These labels describe the injected constraints. TCP
  recovery, media buffering and queued data can delay their visible effect.
  The origin logs offsets and timing only. No raw headers or player logs
  are included.
