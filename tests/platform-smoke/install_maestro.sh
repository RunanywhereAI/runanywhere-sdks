#!/usr/bin/env bash
# Install the pinned Maestro CLI (the UI driver for the phone apps) and put it on PATH for later steps.
set -euo pipefail
VERSION=2.14.0
SHA256=8ec4d45b57d8fe1cabac5063fba93fe8badd1b0768a01918be2c192b28b96500
DEST="${RUNNER_TEMP:-/tmp}/maestro-cli"
curl -fsSL --retry 3 -o "$DEST.zip" \
  "https://github.com/mobile-dev-inc/maestro/releases/download/cli-$VERSION/maestro.zip"
echo "$SHA256  $DEST.zip" | shasum -a 256 -c -
unzip -q -o "$DEST.zip" -d "$DEST"
echo "$DEST/maestro/bin" >> "$GITHUB_PATH"
