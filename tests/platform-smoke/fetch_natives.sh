#!/usr/bin/env bash
# fetch_natives.sh <run id> <artifact>...
# Wait for the native libraries of SDK main to be built, then unpack them into this checkout.
set -euo pipefail
RUN=$1
shift
for name in "$@"; do
  dir=$(mktemp -d)
  until gh run download "$RUN" -R "$GITHUB_REPOSITORY" -n "$name" -D "$dir" 2>/dev/null; do
    if [ "$(gh run view "$RUN" -R "$GITHUB_REPOSITORY" --json status -q .status)" = completed ]; then
      echo "::error::run $RUN finished without artifact $name"
      exit 1
    fi
    sleep 60
  done
  tar xzf "$dir"/*.tgz
  echo "unpacked $name"
done
