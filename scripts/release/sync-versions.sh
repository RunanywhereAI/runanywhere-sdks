#!/usr/bin/env bash
# =============================================================================
# sync-versions.sh
# =============================================================================
# Single-source version bump across the monorepo. Updates every manifest that
# carries a version string so they all match the requested release version.
#
# Usage:
#   scripts/release/sync-versions.sh <new_version>
#
# Example:
#   scripts/release/sync-versions.sh 0.20.0
#   scripts/release/sync-versions.sh v0.20.0      # 'v' prefix is stripped
#
# What it touches:
#   AGENTS.md                                               (documented current version)
#   core/VERSION                        (single line)
#   core/VERSIONS                       (PROJECT_VERSION line)
#   Package.swift                                          (sdkVersion line)
#   bindings/swift/.../Generated/Versions.swift     (RAVersions.sdkVersion)
#   bindings/kotlin/gradle.properties               (runanywhere.nativeLibVersion + SDK_VERSION)
#   bindings/kotlin/src/main/.../SDKConstants.kt    (Kotlin VERSION constant)
#   bindings/proto-ts/package.json + package-lock.json   (proto-ts package version)
#   bindings/web/package.json                       (root version)
#   bindings/web/packages/*/package.json            (each package version)
#   bindings/web/.../Version.ts                     (web SDK_VERSION constant)
#   bindings/electron/package.json + package-lock.json  (Electron/Node package version)
#   bindings/electron/packages/*/package.json       (each package version + core peer range)
#   bindings/react-native/package.json              (root)
#   bindings/react-native/packages/*/package.json   (each package + first-party deps)
#   bindings/react-native backend Gradle fallbacks  (native archive version)
#   bindings/react-native/lerna.json                (fixed package train version)
#   bindings/react-native/.../SDKConstants.ts       (RN version constant)
#   bindings/flutter/packages/*/pubspec.yaml        (each version + core dep)
#   bindings/flutter package/plugin/native metadata (Dart, Gradle, Swift, Kotlin)
#   dependencies/versions.json                             (@runanywhere/proto-ts pin — first-party suite version)
#   SDK AGENTS/architecture/install docs                   (release-facing version examples)
#   README.md                                              (version line + install-command pins)
#
# Does NOT touch (intentional, documented SoT for distinct domains):
#   - package CHANGELOG prose — release notes require a reviewed, human-written
#     entry. The coherence gate still requires a heading for NEW_VERSION.
#   - bindings/swift/.../SDKConstants.swift — its `version` constant now
#     reads `rac_sdk_get_version()` from commons at runtime (single source of
#     truth = core/VERSION above), so it has no literal to
#     bump. See commons-130.
#   - SwiftPM XCFramework checksums — use sync-checksums.sh after release zips exist.
#   - core/VERSIONS dep-pin lines (ONNX/Sherpa/llama.cpp) —
#     those track UPSTREAM library versions, not OUR release version.
#   - bindings/flutter/.fvm/fvm_config.json — Flutter TOOLCHAIN pin
#     (drives `flutter pub get` host), not the SDK release version. The
#     toolchain pin is centralized in `core/VERSIONS`
#     (`FLUTTER_VERSION`); bumping the toolchain is a separate concern.
#   - dependencies/versions.json third-party pins (long, protobufjs, typescript,
#     eslint, vite, react-native, etc.) — those track upstream library
#     versions, not OUR release version. Only the first-party
#     @runanywhere/proto-ts pin (published from this repo in lockstep with
#     the SDK suite) is bumped by this script.
#   - .syncpackrc.json — derived from dependencies/versions.json; mirror by hand.
# =============================================================================

set -euo pipefail

if [ $# -ne 1 ]; then
    echo "Usage: $0 <new_version>" >&2
    echo "Example: $0 0.20.0" >&2
    exit 1
fi

# Strip leading 'v' if present
NEW_VERSION="${1#v}"

# Validate semver-ish format
if ! [[ "$NEW_VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.-]+)?$ ]]; then
    echo "ERROR: '$NEW_VERSION' does not look like a semver version" >&2
    exit 1
fi

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CURRENT_VERSION="$(tr -d '[:space:]' < "${REPO_ROOT}/core/VERSION")"
CURRENT_VERSION_REGEX="${CURRENT_VERSION//./\\.}"

# --- Two-phase bump: validate everything, then write everything ------------
#
# Every edit is VALIDATED as it is reached but QUEUED rather than applied. The
# queue is flushed only after the last one validates, which makes the bump
# atomic with respect to a stale anchor.
#
# Without this, `set -euo pipefail` plus ~32 bump_line calls means a pattern
# that stopped matching (a file reformatted, a literal reworded) aborts partway
# with the earlier files, including core/VERSION, already rewritten. The
# checkout is then left claiming two different versions at once, which is worse
# than not bumping at all: the next gate reports a confusing mismatch instead of
# the real cause.
_BUMP_FILES=()
_BUMP_PATTERNS=()
_BUMP_REPLACEMENTS=()
_WRITE_FILES=()
_WRITE_CONTENTS=()
_WRITE_MODES=()
_LOCK_FILES=()
_GBUMP_FILES=()
_GBUMP_PATTERNS=()
_GBUMP_REPLACEMENTS=()
_GBUMP_SKIPS=()

bump_line() {
    # Validates now; the edit is applied by flush_pending_edits.
    local file="$1" pattern="$2" replacement="$3"
    if [ ! -f "$file" ]; then
        echo "ERROR: target path missing (sync-versions configuration is stale): $file" >&2
        return 1
    fi
    if ! grep -Eq "${pattern}" "$file"; then
        echo "ERROR: version pattern not found (sync-versions configuration is stale): $file" >&2
        echo "       pattern: $pattern" >&2
        return 1
    fi
    _BUMP_FILES+=("$file")
    _BUMP_PATTERNS+=("$pattern")
    _BUMP_REPLACEMENTS+=("$replacement")
    echo "  bumped: $file"
}

bump_all_on_line() {
    # Like bump_line but replaces EVERY match on a line, not just the first.
    # Release docs put the version in prose, so one line can legitimately carry
    # it several times: bindings/swift/README.md line 35 says
    #   Select version **`X`** (or `from: "X"`) ... if `X` binary assets ...
    # bump_line's sed has no /g, so that line kept two stale versions and the
    # coherence gate then failed on a file the bump had "already handled".
    # An optional fourth argument is an ERE; lines matching it are left alone.
    local file="$1" pattern="$2" replacement="$3" skip="${4:-}"
    if [ ! -f "$file" ]; then
        echo "ERROR: target path missing (sync-versions configuration is stale): $file" >&2
        return 1
    fi
    if ! grep -Eq "${pattern}" "$file"; then
        echo "ERROR: version pattern not found (sync-versions configuration is stale): $file" >&2
        echo "       pattern: $pattern" >&2
        return 1
    fi
    _GBUMP_FILES+=("$file")
    _GBUMP_PATTERNS+=("$pattern")
    _GBUMP_REPLACEMENTS+=("$replacement")
    _GBUMP_SKIPS+=("$skip")
    echo "  bumped: $file"
}

queue_write() {
    # Deferred counterpart to `echo x > file` / `>>`, so a later validation
    # failure cannot leave these written while the sed edits never happen.
    local file="$1" content="$2" mode="${3:-truncate}"
    _WRITE_FILES+=("$file")
    _WRITE_CONTENTS+=("$content")
    _WRITE_MODES+=("$mode")
}

flush_pending_edits() {
    local i
    for i in "${!_BUMP_FILES[@]}"; do
        if [[ "$OSTYPE" == "darwin"* ]]; then
            sed -i '' -E "s|${_BUMP_PATTERNS[$i]}|${_BUMP_REPLACEMENTS[$i]}|" "${_BUMP_FILES[$i]}"
        else
            sed -i -E "s|${_BUMP_PATTERNS[$i]}|${_BUMP_REPLACEMENTS[$i]}|" "${_BUMP_FILES[$i]}"
        fi
    done
    for i in "${!_GBUMP_FILES[@]}"; do
        local address=""
        [ -n "${_GBUMP_SKIPS[$i]}" ] && address="/${_GBUMP_SKIPS[$i]}/!"
        if [[ "$OSTYPE" == "darwin"* ]]; then
            sed -i '' -E "${address}s|${_GBUMP_PATTERNS[$i]}|${_GBUMP_REPLACEMENTS[$i]}|g" "${_GBUMP_FILES[$i]}"
        else
            sed -i -E "${address}s|${_GBUMP_PATTERNS[$i]}|${_GBUMP_REPLACEMENTS[$i]}|g" "${_GBUMP_FILES[$i]}"
        fi
    done
    for i in "${!_LOCK_FILES[@]}"; do
        apply_npm_lock_root_version "${_LOCK_FILES[$i]}"
    done
    for i in "${!_WRITE_FILES[@]}"; do
        if [ "${_WRITE_MODES[$i]}" = "append" ]; then
            printf '%s\n' "${_WRITE_CONTENTS[$i]}" >> "${_WRITE_FILES[$i]}"
        else
            printf '%s\n' "${_WRITE_CONTENTS[$i]}" > "${_WRITE_FILES[$i]}"
        fi
    done
}

bump_json_version() {
    local file="$1"
    bump_line "$file" '^  "version": "[^"]+"' "  \"version\": \"${NEW_VERSION}\""
}

bump_npm_lock_root_version() {
    # Validates now, rewrites in flush_pending_edits, so a stale anchor later in
    # the run cannot leave a lockfile bumped while everything else is not.
    local file="$1"
    if [ ! -f "$file" ]; then
        echo "ERROR: target path missing (sync-versions configuration is stale): $file" >&2
        return 1
    fi
    node - "$file" <<'NODE'
const fs = require('node:fs');
const [file] = process.argv.slice(2);
const lock = JSON.parse(fs.readFileSync(file, 'utf8'));
if (typeof lock.version !== 'string' || typeof lock.packages?.['']?.version !== 'string') {
  throw new Error(`package-lock root version fields are missing: ${file}`);
}
NODE
    _LOCK_FILES+=("$file")
    echo "  bumped: $file"
}

apply_npm_lock_root_version() {
    local file="$1"
    node - "$file" "$NEW_VERSION" <<'NODE'
const fs = require('node:fs');
const [file, version] = process.argv.slice(2);
const lock = JSON.parse(fs.readFileSync(file, 'utf8'));
if (typeof lock.version !== 'string' || typeof lock.packages?.['']?.version !== 'string') {
  throw new Error(`package-lock root version fields are missing: ${file}`);
}
lock.version = version;
lock.packages[''].version = version;
// proto-ts is taken from its folder in this repo. npm never renews the version of such an entry.
const protoTs = lock.packages['node_modules/@runanywhere/proto-ts'];
if (protoTs?.resolved?.startsWith('file:')) protoTs.version = version;
fs.writeFileSync(file, `${JSON.stringify(lock, null, 2)}\n`);
NODE
    echo "  bumped: $file"
}

bump_pubspec_version() {
    local file="$1"
    bump_line "$file" '^version: .+' "version: ${NEW_VERSION}"
}

# Flutter sub-packages (llamacpp/mlx/onnx/qhexrt) depend on the core `runanywhere`
# package via a caret constraint like `runanywhere: ^0.19.13`. When we bump
# the suite, that constraint must track the FULL NEW_VERSION (patch included)
# because backend packages ship native binaries that lockstep with the core
# release; resolving an older same-minor core (e.g. 0.19.0) against a newer
# backend (0.19.13) would create a hard-to-debug native ABI mismatch in apps
# outside the monorepo workspace.
bump_pubspec_runanywhere_dep() {
    local file="$1"
    # Match the entire value (including any `-test` / `-rc.1` / etc. pre-release
    # suffix) up to end-of-line / inline-comment so the replacement does not
    # accidentally preserve a stale suffix when bumping past a pre-release.
    bump_line "$file" '^  runanywhere: \^[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.-]+)?[[:space:]]*(#.*)?$' \
        "  runanywhere: ^${NEW_VERSION}"
}

# Update `"@runanywhere/proto-ts": "^x.y.z"` lines (dependencies / peer ranges)
# across npm package.json files. The published proto-ts package versions are
# kept in lockstep with the SDK suite by sync-versions, so all consumers
# advance to `^${NEW_VERSION}` in the same commit.
bump_npm_proto_ts_dep() {
    local file="$1"
    grep -Eq '"@runanywhere/proto-ts": "\^[0-9]' "$file" || return 0
    bump_line "$file" \
        '"@runanywhere/proto-ts": "\^[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.-]+)?"' \
        "\"@runanywhere/proto-ts\": \"^${NEW_VERSION}\""
}

# RN backend packages are released in lockstep with @runanywhere/core. Keep
# their peer floor on the same full suite version so a newer native backend
# cannot resolve an older core with a different C ABI.
bump_npm_core_dep() {
    local file="$1"
    grep -Eq '"@runanywhere/core": ">=[0-9]' "$file" || return 0
    bump_line "$file" \
        '"@runanywhere/core": ">=[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.-]+)?"' \
        "\"@runanywhere/core\": \">=${NEW_VERSION}\""
}

# Web and Electron backend packages publish against the same core build. Preserve
# the open upper bound while advancing the minimum to this train's exact version.
bump_npm_backend_peer() {
    local file="$1" core="$2"
    grep -Eq "\"${core}\": \">=[0-9]" "$file" || return 0
    bump_line "$file" \
        "\"${core}\": \">=[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.-]+)? <1\"" \
        "\"${core}\": \">=${NEW_VERSION} <1\""
}

# Update the first-party `@runanywhere/proto-ts` pin inside
# `dependencies/versions.json`. While that file is otherwise a third-party
# library registry, `@runanywhere/proto-ts` is published from THIS repo in
# lockstep with the SDK suite — leaving the pin behind ships a stale
# version every release. See pass3-syn-015.
bump_versions_json_proto_ts_pin() {
    local file="$1"
    bump_line "$file" \
        '"@runanywhere/proto-ts": "\^[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.-]+)?"' \
        "\"@runanywhere/proto-ts\": \"^${NEW_VERSION}\""
}

bump_gradle_version() {
    local file="$1"
    bump_line "$file" \
        "^version = '[0-9]+\\.[0-9]+\\.[0-9]+([.-][A-Za-z0-9.-]+)?'" \
        "version = '${NEW_VERSION}'"
}

echo ">> Syncing versions to ${NEW_VERSION}"
echo ">> Repo root: ${REPO_ROOT}"
echo ""

# 1. Contributor guidance + commons VERSION + VERSIONS
# Regex is intentionally literal; capture groups are expanded by sed, not bash.
# shellcheck disable=SC2016
bump_line "${REPO_ROOT}/AGENTS.md" \
    '(\*\*Current version\*\*: `)[^`]+(` \(canonical source: `core/VERSION`\))' \
    "\\1${NEW_VERSION}\\2"
echo ">> commons:"
queue_write "${REPO_ROOT}/core/VERSION" "$NEW_VERSION"
echo "  bumped: core/VERSION"
bump_line "${REPO_ROOT}/core/VERSIONS" \
    '^PROJECT_VERSION=.*' "PROJECT_VERSION=${NEW_VERSION}"

# 2. Swift Package.swift (root) + per-SDK VERSION + SDKConstants.version
echo ""
echo ">> Swift SDK:"
bump_line "${REPO_ROOT}/Package.swift" \
    'let sdkVersion = "[^"]+"' "let sdkVersion = \"${NEW_VERSION}\""
# The external-consumer example points at the Swift distribution repo, not this
# monorepo. bump_line returns 1 on a missing pattern and the script runs under
# `set -euo pipefail`, so an anchor that stops matching aborts the bump midway
# with core/VERSION already written.
bump_line "${REPO_ROOT}/Package.swift" \
    '(\.package\(url: "https://github\.com/RunanywhereAI/runanywhere-swift\.git", from: ")[^"]+("\))' \
    "\\1${NEW_VERSION}\\2"
# Swift SDK VERSION file (read by release tooling)
SWIFT_VERSION_FILE="${REPO_ROOT}/bindings/swift/VERSION"
if [ -f "$SWIFT_VERSION_FILE" ]; then
    queue_write "$SWIFT_VERSION_FILE" "$NEW_VERSION"
    echo "  bumped: bindings/swift/VERSION"
fi
# SDKConstants.swift is intentionally NOT bumped here: its `version` constant
# now reads `rac_sdk_get_version()` from commons at runtime (single source of
# truth = core/VERSION above), so there is no string literal
# to rewrite. See commons-130.
# Versions.swift — RAVersions.sdkVersion (centralized version constant whose
# file header explicitly states `Do not hand-edit; run scripts/release/sync-versions.sh
# to refresh.`). The other RAVersions literals (swiftToolsVersion, dep floors)
# track Package.swift's `.upToNextMinor(from:)` constraints and are managed
# alongside dep bumps in the same commit — not by this release-version script.
bump_line "${REPO_ROOT}/bindings/swift/Sources/RunAnywhere/Generated/Versions.swift" \
    'public static let sdkVersion = "[^"]+"' \
    "public static let sdkVersion = \"${NEW_VERSION}\""

# 3. Kotlin gradle.properties + SDKConstants.kt
echo ""
echo ">> Kotlin SDK:"
KOTLIN_PROPS="${REPO_ROOT}/bindings/kotlin/gradle.properties"
if [ -f "$KOTLIN_PROPS" ]; then
    if grep -q '^runanywhere\.nativeLibVersion=' "$KOTLIN_PROPS"; then
        bump_line "$KOTLIN_PROPS" \
            '^runanywhere\.nativeLibVersion=.*' "runanywhere.nativeLibVersion=${NEW_VERSION}"
    else
        queue_write "$KOTLIN_PROPS" "runanywhere.nativeLibVersion=${NEW_VERSION}" append
        echo "  appended: runanywhere.nativeLibVersion to $KOTLIN_PROPS"
    fi
    if grep -q '^SDK_VERSION=' "$KOTLIN_PROPS"; then
        bump_line "$KOTLIN_PROPS" \
            '^SDK_VERSION=.*' "SDK_VERSION=${NEW_VERSION}"
    fi
fi
# Kotlin public `RunAnywhere.version` surface (mirrors Swift SDKConstants.version).
bump_line "${REPO_ROOT}/bindings/kotlin/src/main/kotlin/com/runanywhere/sdk/foundation/constants/SDKConstants.kt" \
    'const val VERSION = "[^"]+"' \
    "const val VERSION = \"${NEW_VERSION}\""

# 3a. Shared proto-ts package — pinned to suite version so RN/Web @runanywhere/*
# packages can use `^${NEW_VERSION}` as a single moving target.
echo ""
echo ">> Shared proto-ts:"
bump_json_version "${REPO_ROOT}/bindings/proto-ts/package.json"
bump_npm_lock_root_version "${REPO_ROOT}/bindings/proto-ts/package-lock.json"
# Also bump the first-party `@runanywhere/proto-ts` pin in
# `dependencies/versions.json` (the central TS-deps registry that
# renovate.json's customManager and syncpack read). The proto-ts package is
# published from this repo in lockstep with the SDK suite, so its pin must
# advance with every release — otherwise downstream consumers (and any tool
# reading versions.json as source-of-truth) resolve to the prior release's
# proto-ts. See pass3-syn-015.
bump_versions_json_proto_ts_pin "${REPO_ROOT}/dependencies/versions.json"

# 4. Web SDK packages
echo ""
echo ">> Web SDK:"
for pkg in \
    "${REPO_ROOT}/bindings/web/package.json" \
    "${REPO_ROOT}/bindings/web/packages/core/package.json" \
    "${REPO_ROOT}/bindings/web/packages/llamacpp/package.json" \
    "${REPO_ROOT}/bindings/web/packages/onnx/package.json"; do
    bump_json_version "$pkg"
    bump_npm_proto_ts_dep "$pkg"
    bump_npm_backend_peer "$pkg" "@runanywhere/web"
done
# Web SDK public `RunAnywhere.version` surface — keeps the TS constant in
# sync with the commons VERSION file and the package.json versions above.
bump_line "${REPO_ROOT}/bindings/web/packages/core/src/Foundation/Version.ts" \
    "export const SDK_VERSION = '[^']+'" \
    "export const SDK_VERSION = '${NEW_VERSION}'"

# 4a. Electron SDK packages
# The root manifest, the native addon, and the five thin backend packages all
# publish as a fixed train, so every one of them has to move together. Before
# 0.20.15 only the root was listed here and the other four stayed stranded on
# 0.1.0, which is why none of them was ever part of a release. `neurt` was
# added after this list was last touched (electron#734) and got missed the
# same way — stayed on a stale version until release.yml's real Electron
# packaging (this release) actually exercised `npm pack` against it and
# failed on the filename mismatch. Add every new backend package here the
# same day it's created, not after it silently drifts.
echo ""
echo ">> Electron SDK:"
for pkg in \
    "${REPO_ROOT}/bindings/electron/package.json" \
    "${REPO_ROOT}/bindings/electron/native/package.json" \
    "${REPO_ROOT}/bindings/electron/packages/llamacpp/package.json" \
    "${REPO_ROOT}/bindings/electron/packages/onnx/package.json" \
    "${REPO_ROOT}/bindings/electron/packages/qhexrt/package.json" \
    "${REPO_ROOT}/bindings/electron/packages/sherpa/package.json" \
    "${REPO_ROOT}/bindings/electron/packages/neurt/package.json"; do
    bump_json_version "$pkg"
    bump_npm_proto_ts_dep "$pkg"
    bump_npm_backend_peer "$pkg" "@runanywhere/electron"
done
bump_npm_lock_root_version "${REPO_ROOT}/bindings/electron/package-lock.json"

# 5. React Native SDK packages
echo ""
echo ">> React Native SDK:"
for pkg in \
    "${REPO_ROOT}/bindings/react-native/package.json" \
    "${REPO_ROOT}/bindings/react-native/packages/core/package.json" \
    "${REPO_ROOT}/bindings/react-native/packages/llamacpp/package.json" \
    "${REPO_ROOT}/bindings/react-native/packages/mlx/package.json" \
    "${REPO_ROOT}/bindings/react-native/packages/onnx/package.json" \
    "${REPO_ROOT}/bindings/react-native/packages/qhexrt/package.json"; do
    bump_json_version "$pkg"
    bump_npm_proto_ts_dep "$pkg"
    bump_npm_core_dep "$pkg"
done
bump_line "${REPO_ROOT}/bindings/react-native/lerna.json" \
    '^  "version": "[^"]+"' \
    "  \"version\": \"${NEW_VERSION}\""
# React Native public `RunAnywhere.version` surface — keeps the TS constant
# (consumed by Public/RunAnywhere.ts during initialize) aligned with commons.
bump_line "${REPO_ROOT}/bindings/react-native/packages/core/src/Foundation/Constants/SDKConstants.ts" \
    "version: '[^']+'" \
    "version: '${NEW_VERSION}'"
bump_line "${REPO_ROOT}/bindings/react-native/packages/qhexrt/src/QHexRTProvider.ts" \
    "static readonly version = '[^']+'" \
    "static readonly version = '${NEW_VERSION}'"
for gradle_file in \
    "${REPO_ROOT}/bindings/react-native/packages/llamacpp/android/build.gradle" \
    "${REPO_ROOT}/bindings/react-native/packages/onnx/android/build.gradle"; do
    bump_line "$gradle_file" \
        'def coreVersion = coreVersionFile\.exists\(\) \? coreVersionFile\.text\.trim\(\) : "[^"]+"' \
        "def coreVersion = coreVersionFile.exists() ? coreVersionFile.text.trim() : \"${NEW_VERSION}\""
done

# CocoaPods fetches package sources from the immutable suite tag. Keep these
# explicit fallbacks aligned even though s.version is derived from package.json.
for podspec in \
    "${REPO_ROOT}/bindings/react-native/packages/core/RunAnywhereCore.podspec" \
    "${REPO_ROOT}/bindings/react-native/packages/llamacpp/RunAnywhereLlama.podspec" \
    "${REPO_ROOT}/bindings/react-native/packages/mlx/RunAnywhereMLX.podspec" \
    "${REPO_ROOT}/bindings/react-native/packages/onnx/RunAnywhereONNX.podspec"; do
    bump_line "$podspec" \
        "source_tag_version[[:space:]]*=[[:space:]]*'[^']+'" \
        "source_tag_version = '${NEW_VERSION}'"
done

# 6. Flutter SDK packages
echo ""
echo ">> Flutter SDK:"
for pkg in \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere/pubspec.yaml" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_llamacpp/pubspec.yaml" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_mlx/pubspec.yaml" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_onnx/pubspec.yaml" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_qhexrt/pubspec.yaml"; do
    bump_pubspec_version "$pkg"
done

# Sub-packages depend on the core `runanywhere` package; align their
# dependency floor to match the bumped suite version.
for pkg in \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_llamacpp/pubspec.yaml" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_mlx/pubspec.yaml" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_onnx/pubspec.yaml" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_qhexrt/pubspec.yaml"; do
    bump_pubspec_runanywhere_dep "$pkg"
done

# Flutter public `RunAnywhere.version` surface — Dart constant consumed by
# `RunAnywhere.version` getter and by the native init payload.

# Flutter's SwiftPM-enabled iOS packages construct checksum-pinned release URLs
# for clean pub.dev consumers, so their archive version must remain in lockstep.
# MLX is CocoaPods-only and its version is updated with the podspecs below.
for package_manifest in \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere/ios/runanywhere/Package.swift" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_llamacpp/ios/runanywhere_llamacpp/Package.swift" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_onnx/ios/runanywhere_onnx/Package.swift"; do
    bump_line "$package_manifest" \
        'let sdkVersion = "[^"]+"' \
        "let sdkVersion = \"${NEW_VERSION}\""
done

# Flutter Gradle package versions follow the package release train.
for gradle_file in \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere/android/build.gradle" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_llamacpp/android/build.gradle" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_onnx/android/build.gradle" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_qhexrt/android/build.gradle"; do
    bump_gradle_version "$gradle_file"
done
for binary_config in \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere/android/binary_config.gradle" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_llamacpp/android/binary_config.gradle" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_onnx/android/binary_config.gradle"; do
    bump_line "$binary_config" \
        'fallbackCoreVersion = "[^"]+"' \
        "fallbackCoreVersion = \"${NEW_VERSION}\""
done
bump_line "${REPO_ROOT}/bindings/flutter/packages/runanywhere/android/src/main/kotlin/ai/runanywhere/sdk/RunAnywherePlugin.kt" \
    'private const val SDK_VERSION = "[^"]+"' \
    "private const val SDK_VERSION = \"${NEW_VERSION}\""
bump_line "${REPO_ROOT}/bindings/flutter/packages/runanywhere/android/src/main/kotlin/ai/runanywhere/sdk/RunAnywherePlugin.kt" \
    'private const val COMMONS_VERSION = "[^"]+"' \
    "private const val COMMONS_VERSION = \"${NEW_VERSION}\""
bump_line "${REPO_ROOT}/bindings/flutter/packages/runanywhere/ios/runanywhere/Sources/runanywhere/RunAnywherePlugin.swift" \
    'result\("[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.-]+)?"\)' \
    "result(\"${NEW_VERSION}\")"

# Flutter QHexRT carries native metadata outside pubspec.yaml.
bump_line "${REPO_ROOT}/bindings/flutter/packages/runanywhere_qhexrt/lib/qhexrt.dart" \
    "static const String version = '[^']+'" \
    "static const String version = '${NEW_VERSION}'"
bump_line "${REPO_ROOT}/bindings/flutter/packages/runanywhere_qhexrt/android/src/main/kotlin/ai/runanywhere/sdk/qhexrt/QhexrtPlugin.kt" \
    'private const val BACKEND_VERSION = "[^"]+"' \
    "private const val BACKEND_VERSION = \"${NEW_VERSION}\""

# Flutter iOS podspecs — must be bumped in lockstep with pubspec.yaml.
# Unlike RN podspecs (which derive s.version from package.json at eval time),
# Flutter podspecs hardcode s.version and require an explicit bump here.
for podspec in \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere/ios/runanywhere.podspec" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_llamacpp/ios/runanywhere_llamacpp.podspec" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_mlx/ios/runanywhere_mlx.podspec" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_onnx/ios/runanywhere_onnx.podspec"; do
    bump_line "$podspec" \
        "s\.version[[:space:]]*=[[:space:]]*'[^']+'" \
        "s.version          = '${NEW_VERSION}'"
    bump_line "$podspec" \
        "asset_version[[:space:]]*=[[:space:]]*'[^']+'" \
        "asset_version      = '${NEW_VERSION}'"
done

echo ""
echo ">> Python SDK:"
bump_line "${REPO_ROOT}/bindings/python/pyproject.toml" \
    '^version = "[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.-]+)?"' \
    "version = \"${NEW_VERSION}\""
bump_line "${REPO_ROOT}/bindings/python/runanywhere/__init__.py" \
    '^__version__ = "[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.-]+)?"' \
    "__version__ = \"${NEW_VERSION}\""

# Release-facing current-version statements and installation examples. Replace
# only the previous canonical suite version so unrelated tool/native versions
# and historical changelogs remain untouched.
echo ""
echo ">> Release-facing documentation:"
# The per-SDK READMEs that carry install pins are bumped pin by pin below.
for release_doc in \
    "${REPO_ROOT}/bindings/react-native/AGENTS.md" \
    "${REPO_ROOT}/bindings/flutter/AGENTS.md" \
    "${REPO_ROOT}/bindings/flutter/docs/ARCHITECTURE.md" \
    "${REPO_ROOT}/bindings/flutter/docs/Documentation.md" \
    "${REPO_ROOT}/bindings/swift/ARCHITECTURE.md" \
    "${REPO_ROOT}/bindings/swift/README.md" \
    "${REPO_ROOT}/bindings/swift/Sources/LlamaCPPRuntime/README.md" \
    "${REPO_ROOT}/bindings/swift/Sources/ONNXRuntime/README.md" \
    "${REPO_ROOT}/bindings/python/README.md" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_qhexrt/README.md" \
    "${REPO_ROOT}/bindings/kotlin/modules/runanywhere-core-qhexrt/README.md" \
    "${REPO_ROOT}/bindings/react-native/packages/qhexrt/README.md"; do
    bump_all_on_line "$release_doc" "$CURRENT_VERSION_REGEX" "$NEW_VERSION"
done
# The root README pins every registry install command. Match each pin by its shape rather
# than CURRENT_VERSION, so a bump also heals a pin that is already stale. While a
# TEMP marker holds the install commands on the last version the registries have
# (see check_release_version_coherence.sh), a bump moves only the marker; delete
# the marker and rerun this script once the new version is published.
# Two installs carry no pin on purpose, because their packages are not on the
# registry at the train version: the Python SDK (not on PyPI; the README says to
# install from source) and runanywhere_qhexrt (published on its own, older version
# line; the README points to its package README). Put a shape back in this list and in the gate when each is
# published at the version line.
README_TEMP_MARKER_REGEX='(TEMP: install pins stay on [0-9]+\.[0-9]+\.[0-9]+ until v)[^ ]+( is on the package registries\.)'
if grep -Eq "${README_TEMP_MARKER_REGEX}" "${REPO_ROOT}/README.md"; then
    bump_line "${REPO_ROOT}/README.md" "${README_TEMP_MARKER_REGEX}" "\\1${NEW_VERSION}\\2"
else
    for readme_pin in \
        'io\.github\.sanchitmonga22:runanywhere-[a-z-]+:' \
        'runanywhere[a-z_]*: \^' \
        '@runanywhere/[a-z-]+@'; do
        bump_all_on_line "${REPO_ROOT}/README.md" \
            "(${readme_pin})[0-9]+\.[0-9]+\.[0-9]+([.-]?[A-Za-z0-9]+([.-][A-Za-z0-9]+)*)?" \
            "\\1${NEW_VERSION}"
    done
fi
bump_all_on_line "${REPO_ROOT}/README.md" \
    "(version line, currently \*\*)[0-9]+\.[0-9]+\.[0-9]+([.-]?[A-Za-z0-9]+([.-][A-Za-z0-9]+)*)?" \
    "\\1${NEW_VERSION}"

# The per-SDK READMEs (and the core docs) repeat the same install pins, in more
# shapes than the root README: pip extras (runanywhere[rag]==), the plain
# "Current release" line, and a few prose sentences. Same rule as above, match the
# shape rather than CURRENT_VERSION so a stale pin heals. Each file has to carry at
# least one pin, so a reworded README aborts the bump instead of silently dropping
# out of the sync. While the root README's TEMP marker holds the install pins on
# the last published version, these install pins stay with it and are left alone;
# once the marker is gone they move with the release. "currently **x**" describes
# the repo VERSION file, so it always moves. Keep this list and shape set
# identical to the gate's.
README_TEMP_PINNED=0
grep -Eq "${README_TEMP_MARKER_REGEX}" "${REPO_ROOT}/README.md" && README_TEMP_PINNED=1
README_PIN_SHAPES=(
    'io\.github\.sanchitmonga22:runanywhere-[a-z-]+:' \
    'runanywhere[a-z_]*: \^?' \
    '@runanywhere/[a-z-]+@' \
    'runanywhere(\[[a-z,]+\])?==' \
    'Current release:\*\* `' \
    'currently \*\*' \
    'Pin to \*\*' \
    'Use `'
)
for readme in \
    "${REPO_ROOT}/bindings/web/README.md" \
    "${REPO_ROOT}/bindings/web/packages/core/README.md" \
    "${REPO_ROOT}/bindings/web/packages/llamacpp/README.md" \
    "${REPO_ROOT}/bindings/web/packages/onnx/README.md" \
    "${REPO_ROOT}/bindings/react-native/README.md" \
    "${REPO_ROOT}/bindings/react-native/packages/core/README.md" \
    "${REPO_ROOT}/bindings/react-native/packages/llamacpp/README.md" \
    "${REPO_ROOT}/bindings/react-native/packages/mlx/README.md" \
    "${REPO_ROOT}/bindings/react-native/packages/onnx/README.md" \
    "${REPO_ROOT}/bindings/kotlin/README.md" \
    "${REPO_ROOT}/bindings/kotlin/docs/Documentation.md" \
    "${REPO_ROOT}/bindings/kotlin/docs/KOTLIN_MAVEN_CENTRAL_PUBLISHING.md" \
    "${REPO_ROOT}/bindings/kotlin/modules/runanywhere-core-llamacpp/README.md" \
    "${REPO_ROOT}/bindings/kotlin/modules/runanywhere-core-onnx/README.md" \
    "${REPO_ROOT}/bindings/flutter/README.md" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere/README.md" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_llamacpp/README.md" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_mlx/README.md" \
    "${REPO_ROOT}/bindings/flutter/packages/runanywhere_onnx/README.md" \
    "${REPO_ROOT}/core/README.md" \
    "${REPO_ROOT}/core/docs/DEVELOPMENT.md"; do
    readme_pinned=0
    for readme_pin in "${README_PIN_SHAPES[@]}"; do
        # Take the whole pin value, as the gate reads it, so a pin that is not a
        # plain x.y.z (`@latest`, `0.20.27+build.1`) is replaced in full too. A
        # closing full stop stays outside the value. The prose shapes (ending in
        # a backtick or bold marker) start at a digit, as in the gate.
        readme_value="[^][:space:]\"'\`(),*]*[^][:space:]\"'\`(),*.]"
        case "${readme_pin}" in *'`' | *'\*\*') readme_value="[0-9]([^][:space:]\"'\`(),*]*[^][:space:]\"'\`(),*.])?" ;; esac
        if grep -Eq "(${readme_pin})${readme_value}" "$readme"; then
            readme_pinned=1
            if [ "$README_TEMP_PINNED" -eq 1 ] && [ "$readme_pin" != 'currently \*\*' ]; then
                continue
            fi
            # qhexrt is published on its own, older version line, so its pins
            # (each on a line of its own) are left where they are, as the gate
            # leaves them out of its check. A core pin shown with qhexrt is held
            # the same way, by a comment naming qhexrt on its line.
            bump_all_on_line "$readme" \
                "(${readme_pin})${readme_value}" \
                "\1${NEW_VERSION}" \
                'qhexrt'
        fi
    done
    if [ "$readme_pinned" -eq 0 ]; then
        echo "ERROR: no version pin found (sync-versions configuration is stale): $readme" >&2
        exit 1
    fi
done

# Every anchor above validated. Only now does anything on disk change, so a
# stale pattern aborts with the working tree untouched rather than half-bumped.
flush_pending_edits

echo ""
echo ">> Done. Verify with:"
echo "    git diff -- core/ bindings/ apps/ Package.swift"
echo "    corepack yarn install --mode=skip-build"
echo "    (cd bindings/react-native && corepack yarn install --mode=skip-build)"
echo "    (cd bindings/web && npm install --package-lock-only --ignore-scripts)"
echo "    for d in bindings/electron bindings/electron/native bindings/electron/packages/*/; do"
echo "      (cd \"\$d\" && npm install --package-lock-only --ignore-scripts)"
echo "    done"
echo "    bash scripts/validation/gates/check_release_version_coherence.sh"
echo ""
echo ">> Then prepare and validate every release artifact before tagging:"
echo "    - build the native archives"
echo "    - verify Package.swift defaults to remote binaries (local use requires RUNANYWHERE_USE_LOCAL_NATIVES=1)"
echo "    - sync and commit the real XCFramework checksums"
echo "    - rerun the release gates"
echo ""
echo ">> Commit the reviewed release-preparation changes:"
echo "    git add -u"
echo "    git commit -m \"chore: release ${NEW_VERSION}\""
echo ""
echo ">> After v${NEW_VERSION} is tagged, cut the Swift SPM distribution repo."
echo "   Swift consumers depend on RunanywhereAI/runanywhere-swift, not this repo;"
echo "   leave it stale and 'from: \"${NEW_VERSION}\"' resolves to nothing for them."
echo "    git clone https://github.com/RunanywhereAI/runanywhere-swift.git /tmp/ra-swift"
echo "    bindings/swift/scripts/sync-dist-repo.sh --zips <zip_dir> --tag /tmp/ra-swift"
echo "    git -C /tmp/ra-swift push origin main --follow-tags"
echo "   (scripts/validation/gates/check_swift_dist_repo_sync.sh fails every PR"
echo "    once v${NEW_VERSION} exists until that repo carries the ${NEW_VERSION} tag.)"
