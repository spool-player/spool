#!/usr/bin/env bash
set -euo pipefail

project="$(cd "$(dirname "$0")/../.." && pwd)"
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT

# Run the boot and lane checks without building or starting an emulator.
sed -n '/^wait_adb_online() {/,/^export SPOOL_E2E_ANDROID_TV$/p' \
  "$project/tools/android/emulator-launch-test.sh" >"$scratch/check.sh"
export ADB="$scratch/adb" ANDROID_SERIAL=emulator-test emulator_work="$scratch"
cat >"$ADB" <<'EOF'
#!/usr/bin/env bash
shift 2
case "$*" in
  get-state) echo device ;;
  'shell getprop sys.boot_completed') echo 1 ;;
  'shell settings get '*) echo null ;;
  'shell pm path android')
    if [[ -e "$emulator_work/ready" ]]; then echo package:/system/framework/framework-res.apk
    else touch "$emulator_work/ready"
    fi ;;
  'shell pm has-feature android.software.leanback'*)
    read -r answer <"$emulator_work/answers" || exit 2
    sed -i '1d' "$emulator_work/answers"
    echo "$answer"
    [[ "$answer" != false ]] ;;
  'shell pm disable-user --user 0 com.google.android.tvlauncher')
    [[ "$SPOOL_ANDROID_FORM_FACTOR" == tv ]] ;;
  'shell pm list packages -d --user 0 com.google.android.tvlauncher')
    echo "package:${disabled_launcher-com.google.android.tvlauncher}" ;;
  'shell cmd package resolve-activity --brief --user 0 -a android.intent.action.MAIN -c android.intent.category.HOME')
    echo "${home_activity-com.android.tv.settings/.system.FallbackHome}" ;;
  *) exit 2 ;;
esac
EOF
chmod +x "$ADB"

check_lane() {
  local lane=$1
  shift
  rm -f "$scratch/ready"
  printf '%s\n' "$@" >"$scratch/answers"
  SPOOL_ANDROID_FORM_FACTOR="$lane" bash -euo pipefail -c '
    sleep() { SECONDS=$((SECONDS + 10)); }
    source "$emulator_work/check.sh"
    echo "$SPOOL_E2E_ANDROID_TV"
  '
}

[[ "$(check_lane tv '' true)" == 1 ]]
[[ "$(check_lane phone 'Error: package unavailable' false)" == 0 ]]
[[ ! -s "$scratch/answers" ]]
if check_lane tv false 2>"$scratch/error"; then exit 1; fi
grep -q 'does not match' "$scratch/error"
if check_lane phone '' 2>"$scratch/error"; then exit 1; fi
grep -q 'timed out checking phone lane.*android.software.leanback' "$scratch/error"
if disabled_launcher='' check_lane tv true 2>"$scratch/error"; then exit 1; fi
grep -q 'could not disable com.google.android.tvlauncher' "$scratch/error"
if home_activity='No activity found' check_lane tv true 2>"$scratch/error"; then exit 1; fi
grep -q 'verify .*FallbackHome' "$scratch/error"
