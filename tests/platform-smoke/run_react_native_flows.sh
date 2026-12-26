#!/usr/bin/env bash
# run_react_native_flows.sh android|ios <app.apk|App.app> <app id> <output dir> <flow name>...
# Run each flow of tests/platform-smoke/flows on the booted device. Every flow runs even when an
# earlier one fails, so one broken capability does not hide the others.
set -euo pipefail
PLATFORM=$1 APP=$2 APP_ID=$3 OUT=$4
shift 4
HERE=$(cd "$(dirname "$0")" && pwd)
export MAESTRO_APP_ID=$APP_ID
export MAESTRO_DRIVER_STARTUP_TIMEOUT=300000

status=0
for flow in "$@"; do
  echo "::group::$PLATFORM $flow"
  result=passed
  if [ "$PLATFORM" = android ]; then
    bash "$HERE/run_android_emulator.sh" "$APP" "$APP_ID" "$HERE/flows/$flow.yaml" "$OUT/$flow" || result=FAILED
    log="$OUT/$flow/logcat.txt"
  else
    bash "$HERE/run_ios_simulator.sh" "$APP" "$HERE/flows/$flow.yaml" "$OUT/$flow" || result=FAILED
    log="$OUT/$flow/device.log"
  fi
  # The app only logs a synthesis error; the screen looks the same as after success.
  if [ -f "$log" ] && grep -F '[TTS] Error' "$log"; then result=FAILED; fi
  echo "::endgroup::"
  echo "$flow: $result" | tee -a "$OUT/summary.txt"
  [ "$result" = passed ] || status=1
done
exit "$status"
