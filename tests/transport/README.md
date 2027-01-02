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

## Playback against fixed settings

Run the path check first. In the native shell, a short screen for a fast
line with slow server responses and a full count comparison on a long path
look like this.

```sh
tools/test-transport-netns.sh --libmpv build/linux-release/mpv-prefix/lib/libmpv.so \
    --profiles tests/transport/playback-profiles.json \
    --profile lan-20 --profile lan-50 --profile lan-100 --cause ttfb --tls \
    --video-mbps 96 --played 6 --screen --jobs 2 --repeat 5 --output build/screen.json
tools/test-transport-netns.sh --libmpv build/linux-release/mpv-prefix/lib/libmpv.so \
    --profile transpacific --video-mbps 60 --tail-index --played 60 \
    --sweep --maximum 8 --repeat 5 --jobs 2 --output build/long-path.json
```

`--screen` tries automatic, a single open response, fixed counts 1, 2, 4
and 8 with the usual 4 MiB range cap, and 1 and 4 with a 64 KiB cap.
For the 4 MiB cap both sweeps test the fixed count with the same ceiling
as automatic (e.g. `1x4096`) and with the app's reduced ceiling (`fixed-1`).
The negotiated protocol can change. A cap is an upper bound. Inspect actual
request lengths in `origin_events`. `--sweep` instead tries every fixed count
up to the maximum, crossed with each supplied `--range-kib` (default 4096).
With `--tls`, the sweep repeats fixed settings for HTTP/1.1, TCP with H2
and preferred H3 on one nginx listener. Inspect `protocols` for fallbacks.

Use `--cause serial` to queue concurrent GETs at the server. For servers
that refuse extra work, `--cause refuse-second` accepts one GET at a time
and `--cause refuse-fourth` accepts three. Each excess request gets HTTP
403. All three causes apply the profile's header delay while serving a
request, including when the requests share one HTTP/2 connection. Check
for `refused` events before drawing conclusions about recovery.

For the open TCP connection limit use `--cause one-socket-503` (also
`one-socket-429` or `one-socket-403`). An idle connection still occupies
the slot. Use `--profiles tests/transport/playback-profiles.json --profile
receiver-27 --video-mbps 23 --played 4 --seconds 25` and repeat with
plain HTTP, `--tls --http-mode http1` and negotiated `--tls`. Compare
first picture, stops, jump completion and refused requests per play.
The TCP limit does not model QUIC.

Use `--preroll 1.6` with a played-time goal to make exact seeks decode
from 1.6 s before the target. This models the bytes between a sync point
and the desired frame. It cannot reproduce another container's index or
decoder cost. The player still decides when to resume. Each seek records
the additional ordered bytes at restart, selected requests and arrival
times for 256 KiB and 1, 2, 4 and 8 MiB. The baseline is the last client sample
before the server starts the requested body. This excludes most read-ahead
during seek dispatch, with up to one polling interval of uncertainty.
During preroll the client polls at 5 ms.
`--single-prior` seeds automatic with one synthetic 64 KiB HTTP/2 winner
at the fixture demand, 8 MiB/s and 7 ms TTFB. The request ceiling stays
in force. The player ignores this first guess when its rate cannot carry
the film. Use 23 Mbit/s for the controlled single-request reproduction.

For a second film, record the first run with `--output`, then use
`--learn-from` with that JSON and an independent seed. This reuses only
numeric primary-origin playback samples from a successful automatic run
with the same build, path, server behavior and TLS setting. The new player
starts with cold sockets. Check `prior_count`. Zero means no evidence was
available. A player that requires a confirmed winner may ignore all the
samples. Inspect `playback_samples` in the first run for a `winner` of 1.
Keep a cold automatic control with the same evaluation seed.

Server events behind nginx use `connection` for the upstream socket and
`downstream` for the numeric client connection ID. A reused jump on TLS
means this ID already carried a request before the command. Use the
client's `open-sockets` for pool size and `physical-connections` for active
connection IDs. The router independently samples established TCP connections.
QUIC uses UDP and a second player has its own pool.

For each video seek with a matching request, `cold_packets` lists which
of the first sixteen packets overlap a GET on a connection with no earlier
GET before the seek. Packet numbers start at one. The first GET can use a
spare while packet two waits for a new connection. Overlap includes races
and does not establish which copy reached the decoder first.

The video fixture repeats a single independently decodable H.264 frame with
filler in a virtual 100 GB MP4. It exercises demux, seeks, decode and null
output at a constant payload rate. It cannot represent variable bitrate,
inter-frame decoding cost, panel latency or host quality switches. A picture
requires playback restart, output frame information and the target position.
The default WAV control measures advancing audio. `--played 1200` scores
video after the first picture and at 60, 300 and 1200 media seconds.
Each interval includes an uncached seek except on `no-ranges`.
Use `--played 90 --jump-at 45` for a single midpoint jump while keeping
both the 60-second and 90-second scores.
`--seconds` sets a wall deadline. Without `--played` the end point is
wall time and can include unequal amounts of playback.

Video uses the app's immediate start. At the first cache pause it gathers
one second. A second pause within two minutes raises the wait to four.
Outside sweeps, automatic video allows sixteen requests. The desktop
profile sets aside 64 MiB of a 1536 MiB packet and transport allowance for
curl, above its 8 MiB baseline. The `limited-cpu` client uses one CPU,
disables cache pauses and sets aside 32 of 192 MiB, with a 4 MiB baseline
and a 1 MiB request cap. These are fixed examples of Spool's dynamic
budgets. Use `--grant-mib 0` for a desktop with 1024 MiB forward and
512 MiB back. `--cache-mib` overrides the forward cache independently and
sets history to half that size.

One viewer-second pays for one second of startup or seek. Each stop costs
three seconds plus twice the stopped time. Resource prices are 0.01 per
discarded MiB, 0.02 per curl CPU second, 0.0001 per reserved MiB-second,
0.001 per extra socket-second and 0.0002 per request. The half and double
scores vary the per-stop charge and resource prices. The script reports the
lowest median fixed cost per checkpoint, automatic minus that median, and
the same comparison for the latest interval. A failed checkpoint cannot beat
a successful one. Invalid host or harness results remove the entire paired
seed across builds. Missing protocol coverage is recorded as a failure.

Five seeds give a pilot estimate of validation blocks for a 10% change,
with a minimum of ten. The paired bootstrap interval conditions on the
selected winner. Validate on new seeds and retain the pilot winner for a
separate comparison to avoid overestimating its advantage. A short screen
alone gives no evidence of convergence after several minutes.

## Path and calibration

The client and server each have a veth pair to a forwarding router. TSO,
GSO and GRO are disabled on all four ends. The router applies netem to
each egress independently, including the ACK path. Each packet limit
covers the one-way bandwidth-delay product plus the requested queue at
1500 bytes per packet. Smaller packets consume a slot too. The return
queue has room for one ACK per download packet, even on an asymmetric
path. Its upload rate stays unchanged. Set `ack_mbps` to zero for a
full-size UDP calibration without ACKs. Each client's `host.queues`
records netem's packet and drop counts in each direction. These include
queue overflow as well as configured losses. Check both before calling
a run lossless. Variable slot
intervals model scheduling jitter without assigning independently randomized
release times to consecutive packets. The four Gilbert-Elliott parameters
are percentages for entering and leaving the bad state, then loss in the
bad and good states. The train really renumbers the client after the long
outage. All addresses are private to the test topology.

Each entry in `profiles.json` says what it stands for. Poor LTE and 5G change
speed in plain steps of our own, chosen to exercise collapses, a one-second
hole and a recovery, and are not fitted to any real network. `--profiles FILE`
adds more profiles in the same format for `--profile` and `--list`.

The `receiver-*` profiles in `playback-profiles.json` reproduce the three
TCP receive buffer settings read on webOS 9.2.1 in a private Linux client
network namespace. The kernel, decoder and sender still run on the test
machine. Remove `tcp_rmem` to use the new namespace's default. A failed
write or readback invalidates the run. The clean and light-loss pairs
allow 100 ms of queue at 1 and 27 ms RTT and 1000 ms at 100 and 300 ms.
These are queue limits, not added delays. A 100 ms queue still overflowed
on the longer paths with eight concurrent requests. Use `shallow-100`
to exercise overflow separately. With `--screen --maximum 16` the
screen also includes fixed twelve and sixteen at the 4 MiB cap.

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
  For video, `first_picture_ms` and each seek's `picture_ms` clock the
  playback restart event. A frame and motion past the target must confirm
  the restart. If the picture stands still for a cache pause, the score
  includes the wait for motion. `seek_ms` always includes that confirmation.
  The libmpv client drains events and samples metrics asynchronously every
  5 ms while waiting for output and 100 ms thereafter. The Spool client
  samples about every 80 ms. Missing values
  stay null. A seek to 60 s is issued after 45% of the observation window
  and startup. `stalls` contains start and duration pairs in seconds,
  excluding startup and the seek. A stall still open at the end is clipped.
* `capacity_pct` divides fetched body bytes by the integrated raw downstream
  budget, including outages. Normal playback may intentionally leave room.
  For libmpv, waste is received minus consumer-delivered bytes at stop,
  including pending read-ahead. For Spool's local URL path, the origin
  counts acknowledged HTTP body bytes and repeated byte ranges as waste.
  These two waste estimates should only be compared within a client type.
* `connections` counts accepted media TCP connections for plain HTTP. With
  TLS it counts distinct player connections that sent a media request,
  using nginx connection IDs. Idle preconnects do not appear. `cpu_s` includes the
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
