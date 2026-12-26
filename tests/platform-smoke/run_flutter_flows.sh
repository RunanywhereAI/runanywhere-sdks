#!/usr/bin/env bash
# run_flutter_flows.sh <app name> <output dir> <runner.sh> <runner args before the flow>...
# Run the chat flow of a Flutter app (flows/<app>.yaml), then one flow per other feature
# (flows/<app>-*.yaml). Each flow relaunches the app and gets its own output dir; models
# downloaded by an earlier flow stay on the device. Fails if any flow failed.
set -uo pipefail
NAME=$1 OUT=$2 RUNNER=$3
shift 3
HERE=$(cd "$(dirname "$0")" && pwd)
status=0
for flow in "$HERE/flows/$NAME.yaml" "$HERE/flows/$NAME"-*.yaml; do
  [ -f "$flow" ] || continue
  feature=$(basename "$flow" .yaml)
  echo "::group::$feature"
  result=passed
  bash "$RUNNER" "$@" "$flow" "$OUT/$feature" || { result=FAILED; status=1; }
  echo "::endgroup::"
  echo "$feature $result" | tee -a "$OUT/summary.txt"
done
exit "$status"
