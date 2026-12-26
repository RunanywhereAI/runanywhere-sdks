#!/usr/bin/env bash
# use_flutter_sdk_checkout.sh <app dir>
# Make a separate Flutter app use the SDK packages of this checkout instead of pub.dev.
# The example app inside the SDK already does, so it is left alone.
set -euo pipefail
APP=$1
[ "$APP" != bindings/flutter/example ] || exit 0
PACKAGES="$(cd "$(dirname "$0")/../.." && pwd)/bindings/flutter/packages"

{
  echo "dependency_overrides:"
  for package in "$PACKAGES"/*; do
    printf '  %s:\n    path: %s\n' "$(basename "$package")" "$package"
  done
} > "$APP/pubspec_overrides.yaml"

# Without this the plugins download the released Android libraries of the same version.
echo "runanywhere.useLocalNatives=true" >> "$APP/android/gradle.properties"
