#!/usr/bin/env bash
# Run under dbus-run-session with private XDG directories and pulseaudio on PATH.
set -euo pipefail
socket="$(mktemp -d)/native"
export PULSE_SERVER="unix:$socket"
start_server() {
    pulseaudio -n --daemonize=no --exit-idle-time=-1 --use-pid-file=no \
        -L "module-null-sink sink_name=$1" -L "module-native-protocol-unix socket=$socket" \
        </dev/null >"$socket.log" 2>&1 &
    server=$!
    for i in {1..100}; do
        [[ -S "$socket" ]] && return
        sleep 0.1
    done
    exit 2
}
start_server first
trap 'kill "$server" 2>/dev/null || true' EXIT
coproc ROUTES { QT_QPA_PLATFORM=offscreen timeout 50 "$1" audio; }
client=$ROUTES_PID
exec 3<&"${ROUTES[0]}"
read -r -t 20 line <&3 && [[ "$line" == ready ]] || exit 3
kill "$server"
wait "$server" || true
trap - EXIT
read -r -t 20 line <&3 && [[ "$line" == ready ]] || exit 4
start_server second
trap 'kill "$server" 2>/dev/null || true' EXIT
read -r -t 20 line <&3 && [[ "$line" == ready ]] || exit 5
wait "$client"
