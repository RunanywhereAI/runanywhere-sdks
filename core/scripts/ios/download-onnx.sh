#!/bin/bash
# Download the pinned ONNX Runtime iOS xcframework from onnxruntime.ai, falling
# back to the copy in Microsoft's NuGet package.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
ONNX_DIR="${ROOT_DIR}/third_party/onnxruntime-ios"

# Load versions from centralized VERSIONS file (SINGLE SOURCE OF TRUTH)
source "${SCRIPT_DIR}/../load-versions.sh"

# Use version from VERSIONS file - no hardcoded fallbacks
if [ -z "${ONNX_VERSION_IOS:-}" ]; then
    echo "ERROR: ONNX_VERSION_IOS not loaded from VERSIONS file" >&2
    exit 1
fi
if [ -z "${ONNX_IOS_SHA256:-}" ]; then
    echo "ERROR: ONNX_IOS_SHA256 not loaded from VERSIONS file" >&2
    exit 1
fi
if [ -z "${ONNX_NUGET_SHA256:-}" ] || [ -z "${ONNX_NUGET_IOS_SHA256:-}" ]; then
    echo "ERROR: ONNX Runtime NuGet checksums not loaded from VERSIONS file" >&2
    exit 1
fi
ONNX_VERSION="${ONNX_VERSION_IOS}"
DOWNLOAD_URL="https://download.onnxruntime.ai/pod-archive-onnxruntime-c-${ONNX_VERSION}.zip"
NUGET_URL="https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/${ONNX_VERSION}/microsoft.ml.onnxruntime.${ONNX_VERSION}.nupkg"

echo "Downloading ONNX Runtime iOS xcframework v${ONNX_VERSION}..."

# Create temp directory for download
TEMP_DIR=$(mktemp -d)
TEMP_ZIP="${TEMP_DIR}/onnxruntime.zip"

verify_sha256() {
    local file="$1" expected="$2" label="$3" actual
    actual="$(shasum -a 256 "${file}" | awk '{print $1}')"
    if [ "${actual}" != "${expected}" ]; then
        echo "ERROR: ${label} checksum mismatch" >&2
        echo "  expected: ${expected}" >&2
        echo "  actual:   ${actual}" >&2
        exit 1
    fi
}

# Prefer the Apple pod archive; fall back to the NuGet package when it cannot be
# downloaded. A checksum mismatch is always fatal and never triggers the fallback.
echo "Downloading from ${DOWNLOAD_URL}..."
if curl -fSL --retry 3 --connect-timeout 30 --max-time 600 --progress-bar -o "${TEMP_ZIP}" "${DOWNLOAD_URL}"; then
    verify_sha256 "${TEMP_ZIP}" "${ONNX_IOS_SHA256}" "ONNX Runtime iOS archive"
else
    echo "Pod archive unavailable; downloading from ${NUGET_URL}..."
    TEMP_NUPKG="${TEMP_DIR}/onnxruntime.nupkg"
    curl -fSL --retry 3 --connect-timeout 30 --max-time 600 --progress-bar -o "${TEMP_NUPKG}" "${NUGET_URL}"
    verify_sha256 "${TEMP_NUPKG}" "${ONNX_NUGET_SHA256}" "ONNX Runtime NuGet package"
    unzip -p "${TEMP_NUPKG}" runtimes/ios/native/onnxruntime.xcframework.zip > "${TEMP_ZIP}"
    verify_sha256 "${TEMP_ZIP}" "${ONNX_NUGET_IOS_SHA256}" "ONNX Runtime NuGet XCFramework"
fi

echo "Download complete. Size: $(du -h "${TEMP_ZIP}" | cut -f1)"

# Extract the xcframework
echo "Extracting xcframework..."
rm -rf "${ONNX_DIR}"
mkdir -p "${ONNX_DIR}"

# Unzip to temp directory first
unzip -q "${TEMP_ZIP}" -d "${TEMP_DIR}/extracted"

# Find and copy the xcframework
XCFRAMEWORK=$(find "${TEMP_DIR}/extracted" -name "onnxruntime.xcframework" -type d | head -1)
if [ -z "${XCFRAMEWORK}" ]; then
    echo "Error: onnxruntime.xcframework not found in archive"
    ls -R "${TEMP_DIR}/extracted"
    exit 1
fi

cp -R "${XCFRAMEWORK}" "${ONNX_DIR}/"

# FetchONNXRuntime.cmake reads headers from ${ONNX_DIR}/Headers. The pod archive
# has them at the top level; the NuGet copy only has them inside the framework.
if [ -d "${TEMP_DIR}/extracted/Headers" ]; then
    cp -R "${TEMP_DIR}/extracted/Headers" "${ONNX_DIR}/"
else
    cp -R "${XCFRAMEWORK}/ios-arm64/onnxruntime.framework/Headers" "${ONNX_DIR}/"
fi

# Clean up
rm -rf "${TEMP_DIR}"

echo ""
echo "✅ ONNX Runtime xcframework downloaded to ${ONNX_DIR}/onnxruntime.xcframework"
echo ""
echo "Contents:"
ls -lh "${ONNX_DIR}/onnxruntime.xcframework"
