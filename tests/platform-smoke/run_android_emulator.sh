#!/usr/bin/env bash
# run_android_emulator.sh <app.apk> <package> <flow.yaml> <output dir>
# Install the app on the running emulator, drive it with a Maestro flow, and fail if it crashed.
# Keeps logcat, the crash buffer, Maestro's report and screenshots in the output dir.
set -euo pipefail
APK=$1 PACKAGE=$2 FLOW=$(cd "$(dirname "$3")" && pwd)/$(basename "$3")
mkdir -p "$4"; OUT=$(cd "$4" && pwd)
adb wait-for-device
{ adb shell getprop ro.build.fingerprint; adb shell getprop ro.product.cpu.abilist; } | tee "$OUT/device.txt"
adb install -r -g "$APK"
adb logcat -c
adb logcat -v threadtime > "$OUT/logcat.txt" 2>&1 &
LOG_PID=$!
trap 'kill $LOG_PID 2>/dev/null || true' EXIT

status=0
(cd "$OUT" && maestro test "$FLOW" --debug-output "$OUT/maestro" --flatten-debug-output) || status=$?
adb exec-out screencap -p > "$OUT/final.png" || true
if adb shell pidof "$PACKAGE" > "$OUT/process.txt"; then
  echo "app still running: pid $(cat "$OUT/process.txt")"
else
  echo "::error::the app is not running at the end of the flow"; status=1
fi
adb shell am force-stop "$PACKAGE"
adb logcat -b crash -d > "$OUT/crash.txt"
if grep -F "$PACKAGE" "$OUT/crash.txt"; then
  echo "::error::the app crashed, see crash.txt"; status=1
fi
exit "$status"
