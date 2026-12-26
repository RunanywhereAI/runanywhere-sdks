#!/usr/bin/env bash
# use_react_native_sdk_of_main.sh <app dir> <log dir>
# Pack the React Native SDK of this checkout into npm tarballs, the way a release would, from the
# native libraries already unpacked into it, and point the app's @runanywhere/* packages at them.
# Needs the IDL bindings (ts, cpp) generated and proto-ts built.
set -euo pipefail
APP=$(cd "$1" && pwd)
mkdir -p "$2"; LOGS=$(cd "$2" && pwd)
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
RN="$ROOT/bindings/react-native"
VERSION=$(node -p "require('$RN/package.json').version")
TARBALLS="$RN/dist/smoke"

pack() { # <package dir> <extra npm pack args>...
  local dir=$1
  shift
  (cd "$dir" && npm pack --silent --pack-destination "$TARBALLS" "$@" >/dev/null)
}
rewrite() { # <package> <extra rewrite args>...
  local package=$1
  shift
  python3 "$ROOT/scripts/release/rewrite_npm_package.py" \
    --archive "$TARBALLS/runanywhere-$package-$VERSION.tgz" --exact-version "$VERSION" "$@"
}

# The release script packs every public package except qhexrt. It refuses to run without the
# Apple MLX frameworks, so a job holding only Android natives packs the same packages itself.
if (cd "$RN" && bash scripts/package-sdk.sh) 2>&1 | tee "$LOGS/package-sdk.log"; then
  mkdir -p "$TARBALLS"
  cp "$RN"/dist/sdk-rn/*.tgz "$TARBALLS/"
  by_hand=()
elif [ "$(uname)" = Linux ] && grep -q 'missing required MLX iOS runtime' "$LOGS/package-sdk.log"; then
  echo "::warning::package-sdk.sh needs the Apple MLX frameworks even for an Android build, packing by hand"
  mkdir -p "$TARBALLS"
  (cd "$RN" && corepack yarn install --immutable && corepack yarn build:proto && corepack yarn core:nitrogen)
  mkdir -p "$RN/packages/core/android/src/main/jniLibs/include"
  rm -rf "$RN/packages/core/android/src/main/jniLibs/include/rac"
  cp -R "$ROOT/core/include/rac" "$RN/packages/core/android/src/main/jniLibs/include/rac"
  by_hand=(core llamacpp onnx mlx)
else
  echo "::error::package-sdk.sh failed, see package-sdk.log"
  exit 1
fi

pack "$ROOT/bindings/proto-ts"
proto="$TARBALLS/runanywhere-proto-ts-$VERSION.tgz"
for package in ${by_hand[@]+"${by_hand[@]}"}; do
  if [ "$package" = mlx ]; then
    # its prepack check asks for the Apple frameworks
    pack "$RN/packages/mlx" --ignore-scripts
    rewrite mlx
  else
    pack "$RN/packages/$package"
    rewrite "$package" --bundle "@runanywhere/proto-ts=$proto"
  fi
done
# qhexrt is private to a release run; the app imports it, so pack it without NPU libraries.
pack "$RN/packages/qhexrt"
rewrite qhexrt --bundle "@runanywhere/proto-ts=$proto"
(cd "$TARBALLS" && shasum -a 256 ./*.tgz) | tee "$LOGS/tarballs.txt"

node - "$APP/package.json" "$TARBALLS" "$VERSION" <<'NODE'
const fs = require('fs');
const [file, dir, version] = process.argv.slice(2);
const manifest = JSON.parse(fs.readFileSync(file, 'utf8'));
manifest.resolutions = { ...manifest.resolutions };
for (const name of ['core', 'llamacpp', 'mlx', 'onnx', 'proto-ts', 'qhexrt']) {
  const spec = `file:${dir}/runanywhere-${name}-${version}.tgz`;
  manifest.dependencies[`@runanywhere/${name}`] = spec;
  manifest.resolutions[`@runanywhere/${name}`] = spec;
}
fs.writeFileSync(file, `${JSON.stringify(manifest, null, 2)}\n`);
NODE
