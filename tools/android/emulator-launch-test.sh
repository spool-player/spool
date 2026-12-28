#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
APK="${1:-$ROOT/dist/android/spool-e2e-app-x86_64.apk}"
RELEASE_APK="${ANDROID_RELEASE_TEST_APK:-$ROOT/dist/android/spool-x86_64.apk}"
SPOOL_ANDROID_FORM_FACTOR="${SPOOL_ANDROID_FORM_FACTOR:-phone}"
case "$SPOOL_ANDROID_FORM_FACTOR" in
  phone) emulator=android-emulator ;;
  tv) emulator=android-tv-emulator ;;
  *) echo 'error: SPOOL_ANDROID_FORM_FACTOR must be phone or tv' >&2; exit 2 ;;
esac
export SPOOL_ANDROID_FORM_FACTOR
BUILD_DIR="${ANDROID_TEST_BUILD_DIR:-$ROOT/build/android/app-x86_64}"
TEST_APK="${ANDROID_TRADITIONAL_TEST_APK:-$ROOT/dist/android/spool-tests-x86_64.apk}"
E2E_APK="${ANDROID_E2E_TEST_APK:-$ROOT/dist/android/spool-e2e-tests-x86_64.apk}"
EMULATOR_LOG="${ANDROID_EMULATOR_LOG:-$ROOT/build/android/emulator-$SPOOL_ANDROID_FORM_FACTOR.log}"
ARTIFACT_DIR="${ANDROID_LAUNCH_TEST_DIR:-$ROOT/build/android/launch-test/$SPOOL_ANDROID_FORM_FACTOR}"
# The app launches through its own QtActivity subclass, which owns the launch
# screen's exit. Naming it here is what catches a manifest that fell back to
# Qt's stock activity and dropped that handover.
SPOOL_ACTIVITY=com.sachk.spool.SpoolActivity
SPOOL_TV_ACTIVITY=com.sachk.spool.SpoolTvActivity
SPOOL_PACKAGE=com.sachk.spool

: "${ANDROID_HOME:?run through nix develop .#android}"
ADB="$ANDROID_HOME/platform-tools/adb"
[[ -x "$ADB" ]] || {
  echo "error: adb missing at $ADB" >&2
  exit 1
}
[[ -f "$APK" ]] || {
  echo "error: APK missing at $APK" >&2
  exit 1
}
for test_apk in "$TEST_APK" "$E2E_APK" "$RELEASE_APK"; do
  [[ -f "$test_apk" ]] || { echo "error: required APK missing: $test_apk" >&2; exit 1; }
done
host_build="${SPOOL_DEVICE_HOST_BUILD_DIR:-$ROOT/build/linux-release/app}"
if [[ -z "${SPOOL_DEVICE_HOST_E2E:-}" ]]; then
  [[ -f "$host_build/native-spool-e2e-path.txt" ]] || {
    echo "error: missing native journey controller path in $host_build" >&2
    exit 1
  }
  read -r SPOOL_DEVICE_HOST_E2E <"$host_build/native-spool-e2e-path.txt"
fi
if [[ -z "${SPOOL_E2E_SPOOLET:-}" ]]; then
  [[ -f "$host_build/native-spoolet-path.txt" ]] || {
    echo "error: missing native spoolet path in $host_build" >&2
    exit 1
  }
  read -r SPOOL_E2E_SPOOLET <"$host_build/native-spoolet-path.txt"
fi
export SPOOL_DEVICE_HOST_E2E SPOOL_E2E_SPOOLET
export SPOOL_E2E_ADB="$ADB"
export SPOOL_E2E_ISOLATED_DEVICE=1

# Realize the emulator and system image before the adb registration deadline.
# A cold CI runner may spend minutes downloading them.
nix build --no-link "$ROOT#$emulator"
emulator_work="$(mktemp -d -t "spool-android-$SPOOL_ANDROID_FORM_FACTOR.XXXXXXXX")"

cleanup() {
  if [[ "${angle_configured:-0}" == 1 ]]; then
    for setting in pkgs values; do
      local previous="$angle_packages_before"
      [[ "$setting" == pkgs ]] || previous="$angle_values_before"
      if [[ "$previous" == null ]]; then
        "$ADB" -s "$ANDROID_SERIAL" shell settings delete global "angle_gl_driver_selection_$setting" >/dev/null 2>&1 || true
      else
        "$ADB" -s "$ANDROID_SERIAL" shell settings put global "angle_gl_driver_selection_$setting" "$previous" >/dev/null 2>&1 || true
      fi
    done
  fi
  if [[ -n "${ANDROID_SERIAL:-}" ]]; then
    "$ADB" -s "$ANDROID_SERIAL" emu kill >/dev/null 2>&1 || true
  fi
  if [[ -n "${launcher_pid:-}" ]]; then
    local deadline=$((SECONDS + 15))
    while kill -0 -- "-$launcher_pid" 2>/dev/null && ((SECONDS < deadline)); do sleep 0.1; done
    if kill -0 -- "-$launcher_pid" 2>/dev/null; then
      kill -TERM -- "-$launcher_pid" 2>/dev/null || true
      deadline=$((SECONDS + 5))
      while kill -0 -- "-$launcher_pid" 2>/dev/null && ((SECONDS < deadline)); do sleep 0.1; done
      kill -KILL -- "-$launcher_pid" 2>/dev/null || true
    fi
    wait "$launcher_pid" 2>/dev/null || true
  fi
  rm -rf "$emulator_work"
}
trap cleanup EXIT

mkdir -p "$(dirname "$EMULATOR_LOG")" "$ARTIFACT_DIR"
: >"$EMULATOR_LOG"
TMPDIR="$emulator_work" setsid nix run "$ROOT#$emulator" >"$EMULATOR_LOG" 2>&1 &
launcher_pid=$!
for _ in $(seq 1 30); do
  # Nix logs the port it allocated. Never attach to somebody else's emulator.
  port="$(sed -n 's/^We have a free TCP port: \([0-9]*\)$/\1/p' "$EMULATOR_LOG")"
  ANDROID_SERIAL="${port:+emulator-$port}"
  [[ -n "$ANDROID_SERIAL" ]] && break
  sleep 1
done
[[ -n "${ANDROID_SERIAL:-}" ]] || {
  cat "$EMULATOR_LOG" >&2
  echo "error: Android emulator did not register with adb" >&2
  exit 1
}
export ANDROID_SERIAL

wait_adb_online() {
  for _ in $(seq 1 30); do
    if [[ "$("$ADB" -s "$ANDROID_SERIAL" get-state 2>/dev/null)" == device ]]; then
      return 0
    fi
    sleep 1
  done
  return 1
}

# Android TV API 36 can transiently drop adbd to offline right after
# sys.boot_completed transitions to 1 while system services settle. An install
# cut off that way fails without a reason; a refused one always names it.
adb_retry() {
  local attempt err status
  for attempt in 1 2 3; do
    wait_adb_online || return 1
    err="$(mktemp "$emulator_work/adb-err.XXXXXX")"
    status=0
    "$ADB" -s "$ANDROID_SERIAL" "$@" 2>"$err" || status=$?
    if [[ "$status" -eq 0 ]]; then
      rm -f "$err"
      return 0
    fi
    if [[ "$attempt" -lt 3 ]] &&
      { grep -qiE 'offline|closed|not found|^adb: failed to install [^:]+: *$' "$err" || [[ "$("$ADB" -s "$ANDROID_SERIAL" get-state 2>/dev/null)" != device ]]; }; then
      rm -f "$err"
      sleep 2
      continue
    fi
    cat "$err" >&2
    rm -f "$err"
    return "$status"
  done
}

boot_ready=0
for _ in $(seq 1 90); do
  if [[ "$("$ADB" -s "$ANDROID_SERIAL" get-state 2>/dev/null)" == device ]] &&
    [[ "$("$ADB" -s "$ANDROID_SERIAL" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r')" == 1 ]] &&
    "$ADB" -s "$ANDROID_SERIAL" shell settings get global angle_gl_driver_selection_pkgs >/dev/null 2>&1; then
    boot_ready=1
    break
  fi
  sleep 2
done
[[ "$boot_ready" == 1 ]] || {
  cat "$EMULATOR_LOG" >&2
  echo "error: Android emulator did not boot" >&2
  exit 1
}
# Derive the journey's input mode from the actual OS feature, not an app flag.
# A TV lane must really be a TV image; handset mode must not borrow TV proof.
# Package manager can still be starting after boot_completed. Share one
# deadline across both probes, including time spent waiting for adb.
deadline=$((SECONDS + 60))
probe_pm() {
  local remaining=$((deadline - SECONDS))
  ((remaining > 0)) || return 124
  timeout -k 1 "$remaining" "$ADB" -s "$ANDROID_SERIAL" shell pm "$@" 2>&1 | tr -d '\r'
}
SPOOL_E2E_ANDROID_TV=
leanback_feature=
android_path=
while ((SECONDS < deadline)); do
  if android_path="$(probe_pm path android)" && [[ "$android_path" == package:?* ]]; then
    # pm has-feature returns status 1 for a genuine negative answer.
    status=0
    leanback_feature="$(probe_pm has-feature android.software.leanback)" || status=$?
    case "$status:$leanback_feature" in
      0:true) SPOOL_E2E_ANDROID_TV=1; break ;;
      0:false|1:false) SPOOL_E2E_ANDROID_TV=0; break ;;
    esac
  fi
  sleep 1
done
[[ -n "$SPOOL_E2E_ANDROID_TV" ]] || {
  printf 'error: timed out checking %s lane: pm path android read %q, pm has-feature android.software.leanback read %q\n' \
    "$SPOOL_ANDROID_FORM_FACTOR" "$android_path" "$leanback_feature" >&2
  exit 1
}
expected_tv=0
[[ "$SPOOL_ANDROID_FORM_FACTOR" == phone ]] || expected_tv=1
[[ "$SPOOL_E2E_ANDROID_TV" == "$expected_tv" ]] || {
  echo "error: android.software.leanback=$leanback_feature does not match the $SPOOL_ANDROID_FORM_FACTOR lane" >&2
  exit 1
}

# On a cold Home start, TVLauncher can open ShowDialogsActivity over the
# next app and Android freezes it. This user image forbids disabling a single
# component. Use the system Home on this disposable emulator instead.
if [[ "$SPOOL_E2E_ANDROID_TV" == 1 ]]; then
  launcher=com.google.android.tvlauncher
  tv_home=com.android.tv.settings/.system.FallbackHome
  adb_retry shell pm disable-user --user 0 "$launcher" &&
    [[ "$(adb_retry shell pm list packages -d --user 0 "$launcher")" == "package:$launcher" ]] &&
    [[ "$(adb_retry shell cmd package resolve-activity --brief --user 0 -a android.intent.action.MAIN \
      -c android.intent.category.HOME | tail -n 1)" == "$tv_home" ]] || {
      echo "error: could not disable $launcher and verify $tv_home as Android TV Home" >&2
      exit 1
    }
fi
export SPOOL_E2E_ANDROID_TV

# The phone google_apis image uses guest ANGLE because its legacy GL translator
# path rejects valid SSBO operations. On Android TV API 36 (r04), guest
# libGLESv2_angle.so faults with SEGV_ACCERR in rx::BufferVk::directUpdate on
# the first QRhi glBufferSubData call; keep the emulator's default EGL_emulation
# path on TV, which routes through host ANGLE (-gpu swangle) with working
# GLES 3.1 SSBO support rather than a patched Qt/decoder or software scenegraph.
# These settings belong only to this isolated device.
if [[ "$SPOOL_E2E_ANDROID_TV" != 1 ]]; then
  adb_retry shell 'test -f /system/lib64/libGLESv2_angle.so || test -f /system/lib/libGLESv2_angle.so' || {
    echo 'error: the emulator image does not provide the required guest ANGLE driver' >&2
    exit 1
  }
  angle_packages_before="$(adb_retry shell settings get global angle_gl_driver_selection_pkgs | tr -d '\r')"
  angle_values_before="$(adb_retry shell settings get global angle_gl_driver_selection_values | tr -d '\r')"
  angle_configured=1
  adb_retry shell settings put global angle_gl_driver_selection_pkgs \
    com.sachk.spool.tests,com.sachk.spool.e2e_tests,com.sachk.spool
  adb_retry shell settings put global angle_gl_driver_selection_values angle,angle,angle
fi

# Resolves through each launcher category in turn. One package now has to
# answer to both, so a manifest that lost either entry point fails here rather
# than passing on the activity class name alone.
launcher_component() {
  local package="$1" category="$2"
  "$ADB" shell cmd package resolve-activity --brief \
    -a android.intent.action.MAIN -c "$category" "$package" |
    tr -d '\r' | sed -n "s#^\($package/[A-Za-z0-9_.\$]*\)\$#\1#p" | sed -n '1p'
}

fail() {
  local package="$1"
  shift
  # The full log is the main evidence, and a loaded runner is slow to send it.
  timeout -k 1 60 "$ADB" logcat -d >"$ARTIFACT_DIR/$package-logcat.txt" 2>/dev/null || true
  timeout -k 1 20 "$ADB" exec-out screencap -p >"$ARTIFACT_DIR/$package-screen.png" 2>/dev/null || true
  # Raw logcat can contain provider credentials; archive it, never print it.
  echo "error: $*" >&2
  echo "note: full logcat and screenshot under $ARTIFACT_DIR" >&2
  exit 1
}

capture_stacks() {
  # adb's own user may not dump a release build. Use su on the emulator image.
  timeout -k 1 20 "$ADB" shell "su 0 debuggerd -b \$(pidof $1)" >"$ARTIFACT_DIR/$1-thread-stacks.txt" 2>&1 || true
}

launch_category() {
  local package="$1" category="$2" component activity expected="$SPOOL_ACTIVITY"
  [[ "$category" == *LEANBACK* ]] && expected="$SPOOL_TV_ACTIVITY"
  component="$(launcher_component "$package" "$category")"
  [[ -n "$component" ]] || fail "$package" "$package advertises no $category launcher activity"
  # resolve-activity abbreviates a class that sits under the package's own
  # namespace, so this reports .SpoolActivity rather than the full class name.
  activity="${component#*/}"
  if [[ "$activity" == .* ]]; then
    activity="$package$activity"
  fi
  [[ "$activity" == "$expected" ]] ||
    fail "$package" "$package launcher is $activity, expected $expected"

  "$ADB" shell am force-stop "$package"
  "$ADB" logcat -c
  "$ADB" shell am start -W -n "$component"
  for _ in $(seq 1 30); do
    "$ADB" logcat -d -s Spool:V | grep -qF 'startup: QML source loaded' && break
    sleep 1
  done

  [[ -n "$("$ADB" shell pidof "$package" | tr -d '\r')" ]] ||
    fail "$package" "$package exited during launch"
  "$ADB" shell dumpsys activity activities | grep -F "$component" >/dev/null ||
    fail "$package" "$package activity is not present"
  if ! "$ADB" logcat -d -s Spool:V | grep -qF 'startup: QML source loaded'; then
    capture_stacks "$package"
    # The app's own startup trail shows the phase it stopped in.
    "$ADB" logcat -d -s Spool:V | grep -F 'startup: ' | sed -E 's#https?://[^ ]+#<url>#g' | tail -n 20 >&2 || true
    fail "$package" "$package did not load its QML scene"
  fi
  if "$ADB" logcat -d -s Spool:V | grep -qE '\[qml\] |\[qt:(crit|fatal)\] '; then
    "$ADB" logcat -d -s Spool:V | grep -E '\[qml\] |\[qt:(crit|fatal)\] ' |
      sed -E 's#https?://[^ ]+#<url>#g' | head -n 40 >&2 || true
    fail "$package" "$package reported QML errors"
  fi
  ! "$ADB" logcat -d -b crash -b main | grep -qE 'FATAL EXCEPTION|Fatal signal' ||
    fail "$package" "Android reported a fatal launch failure for $package"

  local shot="$ARTIFACT_DIR/$package-${category##*.}-screen.png"
  "$ADB" exec-out screencap -p >"$shot"
  "$ADB" shell am force-stop "$package"
  printf '%s launched through %s; screenshot at %s\n' "$package" "$category" "$shot"
}

startup_trail() {
  timeout -k 1 5 "$ADB" logcat -d -s Spool:V | grep -F 'startup: ' | sed -E 's#https?://[^ ]+#<url>#g' | tail -n 8 >&2 || true
}

resumed_activity() {
  "$ADB" shell dumpsys activity activities | tr -d '\r' |
    sed -n 's/.*topResumedActivity=ActivityRecord{[^ ]* [^ ]* \([^ }]*\).*/\1/p' | sed -n '1p'
}

# Cold-starts the app and presses a key from the device the moment its shell
# starts loading: a round trip through adb per poll lands after the window has
# shown, and `input` waits until the app has handled the key.
key_during_startup() {
  local package="$1" key="$2" component watcher
  local prefix="$ARTIFACT_DIR/$package-$key" trigger=no input_started=no
  component="$(launcher_component "$package" android.intent.category.LAUNCHER)"
  "$ADB" shell am force-stop "$package"
  "$ADB" logcat -b all -c
  timeout 30 "$ADB" shell \
    "logcat -s Spool:V -e 'startup: loading QML shell' -m 1 >/dev/null || exit 1
     echo trigger
     input keyevent $key &
     pid=\$!
     echo input
     wait \$pid" >"$prefix-watcher.txt" 2>"$prefix-watcher.err" &
  watcher=$!
  sleep 1
  "$ADB" shell am start -n "$component" >/dev/null
  if wait "$watcher"; then
    return 0
  else
    local status=$?
    grep -qx trigger "$prefix-watcher.txt" && trigger=yes
    grep -qx input "$prefix-watcher.txt" && input_started=yes
    echo "$key watcher exited $status, trigger seen=$trigger, input started=$input_started" >&2
    capture_stacks "$package"
    timeout -k 1 5 "$ADB" shell dumpsys input >"$prefix-input.txt" 2>&1 || true
    timeout -k 1 5 "$ADB" shell dumpsys window | grep -i focus >"$prefix-focus.txt" || true
    timeout -k 1 5 "$ADB" shell service check media.audio_policy >"$prefix-audio-policy.txt" 2>&1 || true
    startup_trail
    fail "$package" "$package did not take $key while its shell was loading"
  fi
}

# Fails unless the app finishes its first show, in the foreground, without
# Android declaring it not responding.
expect_shown() {
  local package="$1" when="$2"
  for _ in $(seq 1 20); do
    "$ADB" logcat -d -s Spool:V | grep -qF 'startup: QML source loaded' && break
    sleep 1
  done
  if ! "$ADB" logcat -d -s Spool:V | grep -qF 'startup: QML source loaded'; then
    startup_trail
    fail "$package" "$package never finished showing its window $when"
  fi
  sleep 1
  [[ "$(resumed_activity)" == "$package/"* ]] ||
    fail "$package" "$package is not in the foreground $when"
  ! "$ADB" logcat -d -b events | grep -qE "am_anr.*$package" ||
    fail "$package" "Android declared $package not responding $when"
}

# Back during startup. Qt delivered Back by parking Android's UI thread until
# the Qt GUI thread had answered, and the GUI thread's first show waits on the
# render thread, which waits on Android's UI thread to create the window's
# Surface: the app hung until Android declared it not responding. A Back that
# reaches the shell before its window is exposed must not leave the app either:
# the activity would stop before its Surface exists and the first show would
# wait for the user to come back.
back_during_startup() {
  local package="$1"
  key_during_startup "$package" KEYCODE_BACK
  expect_shown "$package" "after Back during startup"
  "$ADB" shell am force-stop "$package"
  printf '%s stayed and showed its window after Back during startup\n' "$package"
}

# Home during startup. An activity stopped before Android has created its
# Surface gets none until it is visible again, so the first show waits; it has
# to finish as soon as the app is back.
home_during_startup() {
  local package="$1" component
  component="$(launcher_component "$package" android.intent.category.LAUNCHER)"
  key_during_startup "$package" KEYCODE_HOME
  sleep 3
  if [[ "$SPOOL_E2E_ANDROID_TV" == 1 && "$(resumed_activity)" != "$tv_home" ]]; then
    fail "$package" "Android TV did not show $tv_home after Home during startup"
  fi
  "$ADB" shell am start -n "$component" >/dev/null
  expect_shown "$package" "after returning from Home during startup"
  "$ADB" shell am force-stop "$package"
  printf '%s showed its window after returning from Home during startup\n' "$package"
}

# With window animations off, an activity sent away stops at once, before its
# Surface exists, as it does on a slow device; with them on, a fast emulator
# draws the first frame during the closing animation and proves nothing.
keys_during_startup() {
  local package="$1" status=0 i
  local settings=(window_animation_scale transition_animation_scale animator_duration_scale) saved=()
  for i in "${!settings[@]}"; do
    saved[i]="$("$ADB" shell settings get global "${settings[i]}" | tr -d '\r')"
    "$ADB" shell settings put global "${settings[i]}" 0
  done
  (back_during_startup "$package") || status=1
  (home_during_startup "$package") || status=1
  for i in "${!settings[@]}"; do
    if [[ "${saved[i]}" == null ]]; then
      "$ADB" shell settings delete global "${settings[i]}" >/dev/null
    else
      "$ADB" shell settings put global "${settings[i]}" "${saved[i]}"
    fi
  done
  return "$status"
}

# Waits until the app has loaded this many files since the log was cleared.
expect_loaded() {
  local package="$1" count="$2" what="$3"
  for _ in $(seq 1 40); do
    (($("$ADB" logcat -d -s Spool:V | grep -cF 'player: file loaded') >= count)) && return 0
    sleep 1
  done
  fail "$package" "$package did not play $what"
}

# How often the app has logged a line since the log was cleared.
logged() {
  "$ADB" logcat -d -s Spool:V | grep -cF "$1" || true
}

# Any app may send any address, past the manifest's filters too. The app says so
# and leaves what is playing alone.
expect_refused() {
  local package="$1" what="$2" plays refusals
  plays="$(logged 'player: play requested')"
  refusals="$(logged 'app: refused to open')"
  shift 2
  "$ADB" shell "am start -n $package/com.sachk.spool.OpenActivity $*" >/dev/null
  for _ in $(seq 1 30); do
    (($(logged 'player: play requested') == plays)) || fail "$package" "$package opened $what"
    (($(logged 'app: refused to open') > refusals)) && return 0
    sleep 1
  done
  fail "$package" "$package did not answer when sent $what"
}

# The state Android shows for the app's media controls: 3 plays, 2 is paused.
expect_media_state() {
  local package="$1" state="$2" what="$3" title="${4:-}" session
  for _ in $(seq 1 30); do
    session="$("$ADB" shell dumpsys media_session | tr -d '\r' |
      awk -v package="package=$package" '/package=/ { own = index($0, package) } own')"
    [[ "$session" == *"$title"* ]] &&
      grep -qE "state=PlaybackState \{state=([A-Z]+\()?${state}[),]" <<<"$session" && return 0
    sleep 1
  done
  fail "$package" "Android's media controls do not show $package $what"
}

# Puts a file where other apps can lend it and prints its address.
media_address() {
  local package="$1" kind="$2" file="$3" folder="$4" id
  "$ADB" push "$file" "/sdcard/$folder/" >/dev/null
  "$ADB" shell content call --uri content://media --method scan_volume --arg external_primary >/dev/null
  id="$("$ADB" shell "content query --uri content://media/external/$kind/media --projection _id \
    --where \"_display_name='$(basename "$file")'\"" | tr -d '\r' | sed -n 's/.*_id=\([0-9]*\).*/\1/p' | sed -n '1p')"
  [[ -n "$id" ]] || fail "$package" "Android did not index the test $kind"
  printf 'content://media/external/%s/media/%s\n' "$kind" "$id"
}

# "Open with" from a file manager starts the app on a content address it can
# only read through the grant that comes with it. A link shared from another
# app then has to play in the same, still running app, and music has to come
# with Android's media controls. What no app may send opens nothing.
open_from_other_apps() {
  local package="$1" name="spool-opened-$$" video song pid server port="" status=0
  local media="$emulator_work/shared" component private="/data/user/0/$1/cache/private.mp4"
  mkdir -p "$media"
  nix develop "$ROOT#android-journey" -c bash -c '"${SPOOL_E2E_FFMPEG:-ffmpeg}" "$@"' ffmpeg \
    -nostdin -loglevel error -y -f lavfi -i color=c=blue:s=320x180:r=10:d=120 -c:v mpeg4 "$media/$name.mp4"
  cp "$media/$name.mp4" "$media/spool-shared.mp4"
  python3 - "$media/$name-one.wav" "$media/$name-two.wav" <<'PY'
import sys, wave
for path in sys.argv[1:]:
    with wave.open(path, "wb") as song:
        song.setparams((1, 2, 8000, 0, "NONE", ""))
        song.writeframes(bytes(2 * 8000 * 120))
PY
  video="$(media_address "$package" video "$media/$name.mp4" Movies)" || return 1

  # For every video and audio file, never for web pages.
  component="$("$ADB" shell cmd package query-activities --brief -a android.intent.action.VIEW \
    -d https://example.invalid/ -t text/html | tr -d '\r')"
  [[ "$component" != *"$package/"* ]] || fail "$package" "$package offers to open web pages"

  # A cold open can succeed even when a warm one restarts Qt. Start
  # through this device's launcher first, especially Leanback on TV.
  local category=android.intent.category.LAUNCHER start
  [[ "$SPOOL_E2E_ANDROID_TV" == 1 ]] && category=android.intent.category.LEANBACK_LAUNCHER
  component="$(launcher_component "$package" "$category")"
  for start in warm cold; do
    "$ADB" shell am force-stop "$package"
    "$ADB" logcat -c
    if [[ "$start" == warm ]]; then
      "$ADB" shell am start -W -n "$component" >/dev/null
      expect_shown "$package" "before Open with"
      pid="$("$ADB" shell pidof "$package" | tr -d '\r')"
    fi
    "$ADB" shell am start -W -p "$package" -a android.intent.action.VIEW --grant-read-uri-permission \
      -d "$video" -t video/mp4 >/dev/null
    expect_loaded "$package" 1 "a video opened from another app ($start)"
    [[ "$(resumed_activity)" == "$component" ]] || fail "$package" "Open with went to the wrong activity"
    [[ "$start" == cold || "$("$ADB" shell pidof "$package" | tr -d '\r')" == "$pid" ]] ||
      fail "$package" "Open with restarted the app"
    [[ "$(logged "$name.mp4")" == 0 ]] || fail "$package" "Open with logged the file name"
  done
  pid="$("$ADB" shell pidof "$package" | tr -d '\r')"

  python3 -u -m http.server 0 --bind 127.0.0.1 --directory "$media" >"$media/server.log" 2>&1 &
  server=$!
  for _ in $(seq 1 20); do
    port="$(sed -n 's/^Serving HTTP on .* port \([0-9]*\).*/\1/p' "$media/server.log")"
    [[ -n "$port" ]] && break
    sleep 0.5
  done
  # 10.0.2.2 is the host as the emulator sees it.
  (
    for start in warm cold; do
      if [[ "$start" == cold ]]; then
        "$ADB" shell am force-stop "$package"
        "$ADB" logcat -c
      fi
      "$ADB" shell "am start -W -p $package -a android.intent.action.SEND -t text/plain \
        --es android.intent.extra.TEXT 'Watch this: http://10.0.2.2:$port/spool-shared.mp4'" >/dev/null
      local count=2
      [[ "$start" == cold ]] && count=1
      expect_loaded "$package" "$count" "a link shared from another app ($start)"
      [[ "$(resumed_activity)" == "$component" ]] || fail "$package" "Share went to the wrong activity"
      [[ "$start" == cold || "$("$ADB" shell pidof "$package" | tr -d '\r')" == "$pid" ]] ||
        fail "$package" "Share restarted the app"
    done
    grep -qF 'GET /spool-shared.mp4' "$media/server.log" || fail "$package" "the shared link was not fetched"
  ) || status=1
  kill "$server" 2>/dev/null || true
  [[ "$status" == 0 ]] || return 1

  # Android knows a lent document by its exact address, escapes included. The
  # Shell app owns this one, so the shell may lend it, once root has switched
  # its provider on. The TV image has no root.
  local count=1 lend="--grant-read-uri-permission"
  local documents=/data/user_de/0/com.android.shell/files/bugreports rooted=0
  if "$ADB" shell su 0 pm enable com.android.shell/com.android.shell.BugreportStorageProvider >/dev/null 2>&1; then
    rooted=1
    "$ADB" shell "mkdir -p $documents && cp /sdcard/Movies/$name.mp4 '$documents/Film (2010).mp4'"
    "$ADB" shell "am start -W -p $package $lend -a android.intent.action.VIEW -t video/mp4 \
      -d 'content://com.android.shell.documents/document/bugreport%3AFilm%20(2010).mp4'" >/dev/null
    count=2
    expect_loaded "$package" "$count" "a document with parentheses in its name"
    [[ "$(logged 'Film (2010).mp4')" == 0 ]] || fail "$package" "Open with logged a document name"
  else
    echo "not checked: a lent document, which takes a rooted emulator"
  fi

  # A film only this app may read, as its downloads are.
  if ((rooted)); then
    "$ADB" shell "su 0 sh -c 'cp /data/media/0/Movies/$name.mp4 $private &&
      chown \$(stat -c %u:%g /data/user/0/$package) $private && chmod 600 $private && restorecon $private'" >/dev/null || return 1
  fi
  local text="-a android.intent.action.SEND -t text/plain --es android.intent.extra.TEXT"
  local view="-a android.intent.action.VIEW -t video/mp4 -d"
  expect_refused "$package" "shared text naming a file on the device" "$text '$video'"
  expect_refused "$package" "shared text naming its own file" "$text 'file://$private'"
  expect_refused "$package" "another app's path to its own file" "$view 'file://$private'"
  expect_refused "$package" "a file that was not lent to it" "$view '$video'"
  # It may still read the first film. That was lent by somebody else, and
  # Android does not hold a sender to a scheme spelled like this.
  expect_refused "$package" "a film under an address Android did not check" "$lend $view '${video/content/Content}'"
  expect_refused "$package" "its own file with a user in the address" \
    "$lend $view 'content://0@$package.qtprovider/private.mp4'"
  expect_refused "$package" "the link in a shared file's caption" \
    "--eu android.intent.extra.STREAM '$video' $text 'From http://10.0.2.2:$port/spool-shared.mp4'"

  # Music from another app replaces music, with the controls to go with it, and
  # plays on when the app is left.
  local address
  for song in "$name-one.wav" "$name-two.wav"; do
    address="$(media_address "$package" audio "$media/$song" Music)" || return 1
    count=$((count + 1))
    "$ADB" shell am start -W -p "$package" -a android.intent.action.VIEW --grant-read-uri-permission \
      -d "$address" -t audio/x-wav >/dev/null
    expect_loaded "$package" "$count" "music opened from another app"
    # The file name belongs in the controls, never the log.
    expect_media_state "$package" 3 "playing the named song" "$song"
    [[ "$(logged "$song")" == 0 ]] || fail "$package" "Open with logged a song name"
  done
  "$ADB" shell cmd media_session dispatch pause
  expect_media_state "$package" 2 "paused after Pause"
  "$ADB" shell input keyevent KEYCODE_HOME
  "$ADB" shell cmd media_session dispatch play
  expect_media_state "$package" 3 "playing after Play from the home screen"

  # The same from a cold start.
  "$ADB" shell am force-stop "$package"
  "$ADB" logcat -c
  expect_refused "$package" "shared text naming its own file at launch" "$text 'file://$private'"
  "$ADB" shell am force-stop "$package"
  ((rooted)) && "$ADB" shell "su 0 rm -f $private; rm -f '$documents/Film (2010).mp4'"
  "$ADB" shell rm -f "/sdcard/Movies/$name.mp4" "/sdcard/Music/$name-one.wav" "/sdcard/Music/$name-two.wav"
  printf '%s played a film, a link and music from other apps and refused the rest\n' "$package"
}

adb_retry install -r "$APK"
adb_retry install -r "$TEST_APK"
adb_retry install -r "$E2E_APK"
status=0
# The shared driver finishes every traditional native selector before starting
# real GUI selectors and retains both phase failures.
# The journey shell supplies the host FFmpeg CLI and English OCR; the
# controller renders nothing on the host and observes the private emulator.
nix develop "$ROOT#android-journey" -c python "$ROOT/tools/run-tests.py" \
  --build-dir "$BUILD_DIR" --workers 1 || status=1
# Replace the developer application with the exact signed release artifact.
# Uninstall only from this owned emulator to avoid signature/version conflicts
# and developer profile state making a cold shipped launch appear successful.
if "$ADB" uninstall "$SPOOL_PACKAGE" && "$ADB" install "$RELEASE_APK"; then
  (launch_category "$SPOOL_PACKAGE" android.intent.category.LAUNCHER) || status=1
  (launch_category "$SPOOL_PACKAGE" android.intent.category.LEANBACK_LAUNCHER) || status=1
  keys_during_startup "$SPOOL_PACKAGE" || status=1
  (open_from_other_apps "$SPOOL_PACKAGE") || status=1
else
  echo 'error: installing the actual signed release APK for launcher proof failed' >&2
  status=1
fi
exit "$status"
