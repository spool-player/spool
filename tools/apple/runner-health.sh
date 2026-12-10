#!/usr/bin/env bash
# Sample a macOS runner's health in the background for the whole job.
#
#   runner-health.sh start DIR     begin sampling into DIR/samples.log
#   runner-health.sh stop DIR      stop, print one `runner-health:` summary line
#                                  and the busiest processes at the worst sample
#   runner-health.sh summary LOG   print that summary for an existing samples.log
#
# Apple jobs stall and die on overloaded runners (simctl answering after tens
# of seconds, a few hundred MB free) without saying what loaded them. Each
# sample records load, free memory, swap, process count, disk space, how long
# `simctl list` took to answer, the CPU the five busiest processes use between
# them, and the processes using the most CPU and memory.
#
# The health signals are simctl latency, free memory and that summed top-5
# CPU. load1 is descriptive only: on these 3-vCPU VMs it counts threads
# blocked on Spotlight and simulator I/O and reads 9-800 while the top five
# processes use 0.3-2 cores, so it says nothing about saturation.
#
# simctl is only asked while CoreSimulatorService already runs. Asking it
# cold starts the service and mounts every simulator runtime, which cost
# build and device legs a 6-60 s first sample and the background load of a
# service they never use. Those samples record simctl_ms=- booted=0.
set -uo pipefail

action=${1:?start|stop|summary}
dir=${2:?output directory}
interval=${RUNNER_HEALTH_INTERVAL:-20}
log="$dir/samples.log"
pidfile="$dir/sampler.pid"
SLOW_SIMCTL_MS=10000 # a sample this slow raises the slow_simctl alert
LOW_FREE_PCT=10      # free memory below this raises the low_free alert

with_timeout() { # seconds command...: macOS has no timeout(1)
  perl -e 'alarm shift; exec @ARGV or exit 127' "$@"
}

sample() {
  local start end simctl_ms=- booted=0 busiest
  if pgrep -f com.apple.CoreSimulator.CoreSimulatorService >/dev/null 2>&1; then
    start=$(perl -MTime::HiRes=time -e 'printf "%d", time * 1000')
    booted=$(with_timeout 60 xcrun simctl list devices booted 2>/dev/null | grep -c '(Booted)')
    end=$(perl -MTime::HiRes=time -e 'printf "%d", time * 1000')
    simctl_ms=$((end - start))
    [ "$booted" = "" ] && booted=-1
  fi
  busiest=$(ps -Ao pcpu=,rss=,comm= | sort -rn | head -5)
  printf 'sample t=%s load1=%s free_pct=%s swap_used_mb=%s procs=%s disk_free_gb=%s simctl_ms=%s booted=%s coresim=%s top5_cpu_pct=%s\n' \
    "$(date -u +%H:%M:%S)" \
    "$(sysctl -n vm.loadavg | awk '{print $2}')" \
    "$(memory_pressure 2>/dev/null | awk -F': ' '/free percentage/ {sub(/%/, "", $2); print $2}')" \
    "$(sysctl -n vm.swapusage | awk '{for (i = 1; i <= NF; i++) if ($i == "used") {sub(/M/, "", $(i + 2)); print int($(i + 2))}}')" \
    "$(ps -A | wc -l | tr -d ' ')" \
    "$(df -g "${GITHUB_WORKSPACE:-.}" | awk 'NR == 2 {print $4}')" \
    "$simctl_ms" "$booted" \
    "$(pgrep -f CoreSimulator | wc -l | tr -d ' ')" \
    "$(printf '%s\n' "$busiest" | awk '{sum += $1} END {printf "%.0f", sum}')"
  printf '%s\n' "$busiest" | awk 'NF {printf "  cpu %s%% rss=%dMB %s\n", $1, $2 / 1024, $3}'
  ps -Ao rss=,pcpu=,comm= | sort -rn | head -3 | awk '{printf "  mem rss=%dMB %s%% %s\n", $1 / 1024, $2, $3}'
}

summary() { # samples.log
  # One parseable line for the failure census, then the worst moment: the
  # slowest simctl answer if any was slow, otherwise the least free memory.
  awk -v slow_ms="$SLOW_SIMCTL_MS" -v low_free="$LOW_FREE_PCT" '
    function value(key,   i, kv) { for (i = 2; i <= NF; i++) { split($i, kv, "="); if (kv[1] == key) return kv[2] } return "" }
    /^sample / {
      n++
      load = value("load1") + 0; free = value("free_pct"); swap = value("swap_used_mb") + 0
      disk = value("disk_free_gb"); simctl = value("simctl_ms"); cpu = value("top5_cpu_pct") + 0
      stamp[n] = value("t")
      if (load > max_load) max_load = load
      if (free != "" && (min_free == "" || free + 0 < min_free)) { min_free = free + 0; freest = n }
      if (swap > max_swap) max_swap = swap
      if (disk != "" && (min_disk == "" || disk + 0 < min_disk)) min_disk = disk + 0
      if (cpu > max_cpu) max_cpu = cpu
      if (simctl != "" && simctl != "-") {
        measured++
        if (max_simctl == "" || simctl + 0 > max_simctl) { max_simctl = simctl + 0; slowest = n }
        if (simctl + 0 >= slow_ms) slow_simctl++
      }
      tops[n] = 0
    }
    /^  / && n { top[n, ++tops[n]] = $0 }
    END {
      worst = slow_simctl ? slowest : (freest ? freest : n)
      alert = ""
      if (slow_simctl) alert = "slow_simctl"
      if (min_free != "" && min_free < low_free) alert = alert (alert ? "," : "") "low_free"
      printf "runner-health: samples=%d max_load1=%.0f min_free_pct=%s max_swap_mb=%d min_disk_free_gb=%s max_simctl_ms=%s slow_simctl=%d simctl_samples=%d max_top5_cpu_pct=%d alert=%s worst_at=%s\n",
        n, max_load, min_free, max_swap, min_disk, (measured ? max_simctl : "-"), slow_simctl, measured, max_cpu,
        (alert ? alert : "none"), stamp[worst]
      for (i = 1; i <= tops[worst]; i++) print "runner-health worst" top[worst, i]
      if (alert) printf "::warning title=Apple runner health::%s: max_simctl_ms=%s min_free_pct=%s max_top5_cpu_pct=%d at %s\n",
        alert, (measured ? max_simctl : "-"), min_free, max_cpu, stamp[worst]
    }' "$1"
}

case $action in
start)
  mkdir -p "$dir"
  : >"$log"
  (
    trap 'exit 0' TERM
    while :; do
      sample >>"$log" 2>/dev/null
      sleep "$interval" & wait $!
    done
  ) </dev/null >/dev/null 2>&1 &
  echo $! >"$pidfile"
  echo "runner health sampler started every ${interval}s into $log"
  ;;
stop)
  [ -f "$pidfile" ] && kill "$(cat "$pidfile")" 2>/dev/null
  rm -f "$pidfile"
  [ -s "$log" ] || { echo "runner-health: samples=0"; exit 0; }
  sample >>"$log" 2>/dev/null
  summary "$log"
  ;;
summary)
  summary "$dir"
  ;;
*)
  echo "usage: $0 start|stop DIR | summary LOG" >&2
  exit 2
  ;;
esac
