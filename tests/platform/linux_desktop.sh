#!/usr/bin/env bash
# Run from the native flake. Never activate services on the viewer's bus.
set -euo pipefail
bin=$(realpath "${1:-build/linux-release/app/spool-linux-desktop-tests}")
here=$(realpath "$(dirname "$0")")
for tool in Xvfb dbus-run-session pulseaudio python3 timeout; do
    command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 1; }
done
unset DISPLAY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS QT_PLUGIN_PATH QML2_IMPORT_PATH QML_IMPORT_PATH
unset SPOOL_RENDER_API QT_VULKAN_LIB LD_PRELOAD
for name in "${!VK_@}"; do unset "$name"; done
work=$(mktemp -d)
cd "$work"
export HOME="$work" XDG_RUNTIME_DIR="$work" XDG_CONFIG_HOME="$work/config" XDG_CACHE_HOME="$work/cache"
export XDG_DATA_HOME="$work/data" SPOOL_CREDENTIAL_STORE_DIR="$work/credentials"
export PULSE_SERVER="unix:$work/unused" PIPEWIRE_REMOTE=unused QT_QPA_PLATFORM=offscreen
session=(dbus-run-session --config-file="$here/linux_session.conf" --)
for mode in credentials restart late retry manual missing-first missing-last no-default other-locked empty duplicates undeletable dismiss slow shutdown after-quit budget; do
    echo "Secret Service $mode"
    "${session[@]}" python3 "$here/linux_secret_service.py" "$bin" "$mode"
done
"${session[@]}" "$bin" platform
"${session[@]}" "$bin" graphics
driver() (
    echo "Vulkan $1"
    mkdir "$1"
    cd "$1"
    export XDG_RUNTIME_DIR="$PWD" FAKE_DRIVER="$1"
    chmod 700 .
    shift
    for mode in "$@"; do "${session[@]}" "$bin" "$mode"; done
    [[ $(wc -l <probes) == 1 ]]
    if [[ $FAKE_DRIVER == hang ]]; then
        XDG_CONFIG_DIRS="$work/changed" FAKE_DRIVER=gpu "${session[@]}" "$bin" vulkan
        [[ $(wc -l <probes) == 2 ]]
    fi
)
driver cpu opengl
driver crash opengl
driver slow vulkan
driver mixed ignored
driver gpu cache
driver hang opengl opengl
echo "PulseAudio restart"
"${session[@]}" bash "$here/linux_audio_restart.sh" "$bin"
echo "X11 screen saver"
Xvfb -nolisten tcp -displayfd 3 3>display >xvfb.log 2>&1 </dev/null &
server=$!
trap 'kill "$server" 2>/dev/null || true' EXIT
for _ in {1..100}; do
    if [[ -s display ]]; then break; fi
    sleep 0.1
done
read -r number <display
DISPLAY=":$number" QT_QPA_PLATFORM=xcb "${session[@]}" "$bin" screen
