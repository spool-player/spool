#!/usr/bin/env bash
# Sample a macOS runner's health in the background for the whole job.
#
#   runner-health.sh start DIR   begin sampling into DIR/samples.log
#   runner-health.sh stop DIR    stop, print one `runner-health:` summary line
#                                and the busiest processes at the worst sample
#
# Apple jobs stall and die on overloaded runners (load averages in the
# hundreds, a few hundred MB free, simctl answering after tens of seconds)
# without saying what loaded them. Each sample records load, free memory,
# swap, process count, disk space, how long `simctl list` took to answer,
# and the processes using the most CPU and memory.
set -uo pipefail

action=${1:?start|stop}
dir=${2:?output directory}
interval=${RUNNER_HEALTH_INTERVAL:-20}
log="$dir/samples.log"
pidfile="$dir/sampler.pid"

with_timeout() { # seconds command...: macOS has no timeout(1)
  perl -e 'alarm shift; exec @ARGV or exit 127' "$@"
}

sample() {
  local start end simctl_ms booted
  start=$(perl -MTime::HiRes=time -e 'printf "%d", time * 1000')
  booted=$(with_timeout 60 xcrun simctl list devices booted 2>/dev/null | grep -c '(Booted)')
  end=$(perl -MTime::HiRes=time -e 'printf "%d", time * 1000')
  simctl_ms=$((end - start))
  [ "$booted" = "" ] && booted=-1
  printf 'sample t=%s load1=%s free_pct=%s swap_used_mb=%s procs=%s disk_free_gb=%s simctl_ms=%s booted=%s coresim=%s\n' \
    "$(date -u +%H:%M:%S)" \
    "$(sysctl -n vm.loadavg | awk '{print $2}')" \
    "$(memory_pressure 2>/dev/null | awk -F': ' '/free percentage/ {sub(/%/, "", $2); print $2}')" \
    "$(sysctl -n vm.swapusage | awk '{for (i = 1; i <= NF; i++) if ($i == "used") {sub(/M/, "", $(i + 2)); print int($(i + 2))}}')" \
    "$(ps -A | wc -l | tr -d ' ')" \
    "$(df -g "${GITHUB_WORKSPACE:-.}" | awk 'NR == 2 {print $4}')" \
    "$simctl_ms" "$booted" \
    "$(pgrep -f CoreSimulator | wc -l | tr -d ' ')"
  ps -Ao pcpu=,rss=,comm= | sort -rn | head -5 | awk '{printf "  cpu %s%% rss=%dMB %s\n", $1, $2 / 1024, $3}'
  ps -Ao rss=,pcpu=,comm= | sort -rn | head -3 | awk '{printf "  mem rss=%dMB %s%% %s\n", $1 / 1024, $2, $3}'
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
  # One parseable line for the failure census, then the worst moment.
  awk '
    function value(key,   i, kv) { for (i = 2; i <= NF; i++) { split($i, kv, "="); if (kv[1] == key) return kv[2] } return "" }
    /^sample / {
      n++
      load = value("load1") + 0; free = value("free_pct"); swap = value("swap_used_mb") + 0
      disk = value("disk_free_gb"); simctl = value("simctl_ms") + 0
      if (load > max_load) { max_load = load; worst = value("t"); worst_n = n; tops = 0 }
      if (free != "" && (min_free == "" || free + 0 < min_free)) min_free = free + 0
      if (swap > max_swap) max_swap = swap
      if (disk != "" && (min_disk == "" || disk + 0 < min_disk)) min_disk = disk + 0
      if (simctl > max_simctl) max_simctl = simctl
      if (simctl >= 10000) slow_simctl++
    }
    /^  / && n == worst_n { top[++tops] = $0 }
    END {
      printf "runner-health: samples=%d max_load1=%.0f min_free_pct=%s max_swap_mb=%d min_disk_free_gb=%s max_simctl_ms=%d slow_simctl=%d worst_at=%s\n",
        n, max_load, min_free, max_swap, min_disk, max_simctl, slow_simctl, worst
      for (i = 1; i <= tops; i++) print "runner-health worst" top[i]
    }' "$log"
  ;;
*)
  echo "usage: $0 start|stop DIR" >&2
  exit 2
  ;;
esac
