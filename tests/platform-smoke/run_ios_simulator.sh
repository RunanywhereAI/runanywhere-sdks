#!/usr/bin/env bash
# run_ios_simulator.sh <App.app> <flow.yaml> <output dir>
# Install the app on an iPhone simulator, drive it with a Maestro flow, and fail if it crashed.
# Keeps the device log, Maestro's report and screenshots, and any crash report in the output dir.
set -euo pipefail
APP=$1 FLOW=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
mkdir -p "$3"; OUT=$(cd "$3" && pwd)
plist() { /usr/libexec/PlistBuddy -c "Print :$1" "$APP/Info.plist"; }
BUNDLE_ID=$(plist CFBundleIdentifier) EXECUTABLE=$(plist CFBundleExecutable)
CRASHES="$HOME/Library/Logs/DiagnosticReports"

UDID=$(xcrun simctl list devices available --json | python3 -c '
import json, sys
runtimes = json.load(sys.stdin)["devices"]
phones = [(runtime, d["udid"]) for runtime, ds in runtimes.items() if "iOS" in runtime
          for d in ds if d["name"].startswith("iPhone") and "Pro" in d["name"]]
print(max(phones)[1])')
xcrun simctl boot "$UDID" 2>/dev/null || true
xcrun simctl bootstatus "$UDID" -b
xcrun simctl list devices booted | tee "$OUT/device.txt"
xcrun simctl install "$UDID" "$APP"

touch "$OUT/.started"
xcrun simctl spawn "$UDID" log stream --level debug --style compact \
  --predicate "process == \"$EXECUTABLE\"" > "$OUT/device.log" 2>&1 &
LOG_PID=$!
trap 'kill $LOG_PID 2>/dev/null || true' EXIT

status=0
(cd "$OUT" && maestro --device "$UDID" test "$FLOW" --debug-output "$OUT/maestro" --flatten-debug-output) || status=$?
xcrun simctl io "$UDID" screenshot "$OUT/final.png" || true
if xcrun simctl spawn "$UDID" launchctl list | grep -F "$BUNDLE_ID" > "$OUT/process.txt"; then
  echo "app still running: $(cat "$OUT/process.txt")"
else
  echo "::error::the app is not running at the end of the flow"; status=1
fi
xcrun simctl terminate "$UDID" "$BUNDLE_ID" || true
sleep 5
while IFS= read -r report; do
  cp "$report" "$OUT/"; echo "::error::crash report: $(basename "$report")"; status=1
done < <(find "$CRASHES" -name "$EXECUTABLE*.ips" -newer "$OUT/.started" 2>/dev/null)
exit "$status"
